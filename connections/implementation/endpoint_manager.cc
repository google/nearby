// Copyright 2023 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "connections/implementation/endpoint_manager.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/connection_options.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/proto/offline_wire_formats.pb.h"
#include "connections/implementation/service_id_constants.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_checker.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

namespace {
using ::location::nearby::connections::KeepAliveFrame;
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::PayloadTransferFrame;
using ::location::nearby::connections::V1Frame;
using ::location::nearby::proto::connections::DisconnectionReason;
using ::nearby::analytics::SafeDisconnectionResult;

// We set this to 11s to provide sufficient time for an in-progress WebRTC
// bandwidth upgrade to resolve. This is chosen to be slightly longer than the
// 10s timeout in WebRtc::AttemptToConnect().
constexpr absl::Duration kProcessEndpointDisconnectionTimeout =
    absl::Seconds(11);
constexpr absl::Time kInvalidTimestamp = absl::InfinitePast();
// The maximum time we will wait for the encryption setup during negotiating a
// connection.
constexpr absl::Duration kDecryptRetryTimeout = absl::Seconds(3);

// Returns true if the given `frame_type` is allowed before the connection to
// the endpoint is confirmed (i.e., KEEP_ALIVE, CONNECTION_RESPONSE, and
// DISCONNECTION frames).
bool IsAllowedPreConfirmationFrameType(V1Frame::FrameType frame_type) {
  return frame_type == V1Frame::KEEP_ALIVE ||
         frame_type == V1Frame::CONNECTION_RESPONSE ||
         frame_type == V1Frame::DISCONNECTION;
}
}  // namespace

class EndpointManager::ScopedFrameProcessor {
 public:
  ScopedFrameProcessor() = default;
  ScopedFrameProcessor(EndpointManager* endpoint_manager,
                       V1Frame::FrameType frame_type, FrameProcessor* processor)
      : endpoint_manager_(endpoint_manager),
        frame_type_(frame_type),
        processor_(processor) {}

  ScopedFrameProcessor(const ScopedFrameProcessor&) = delete;
  ScopedFrameProcessor& operator=(const ScopedFrameProcessor&) = delete;

  ~ScopedFrameProcessor()
      ABSL_LOCKS_EXCLUDED(endpoint_manager_->frame_processors_lock_) {
    if (processor_ != nullptr) {
      endpoint_manager_->ReleaseFrameProcessor(frame_type_, processor_);
    }
  }

  explicit operator bool() const { return processor_ != nullptr; }

  FrameProcessor* operator->() const { return processor_; }

  FrameProcessor* get() const { return processor_; }

 private:
  EndpointManager* const endpoint_manager_ = nullptr;
  const V1Frame::FrameType frame_type_ = V1Frame::UNKNOWN_FRAME_TYPE;
  FrameProcessor* const processor_ = nullptr;
};

// A Runnable that continuously grabs the most recent EndpointChannel available
// for an endpoint.
//
// handler - Called whenever an EndpointChannel is available for endpointId.
//           Implementations are expected to read/write freely to the
//           EndpointChannel until an Exception::IO is thrown. Once an
//           Exception::IO occurs, a check will be performed to see if another
//           EndpointChannel is available for the given endpoint and, if so,
//           handler(EndpointChannel) will be called again.
void EndpointManager::EndpointChannelLoopRunnable(
    const std::string& runnable_name, ClientProxy* client,
    const std::string& endpoint_id,
    absl::AnyInvocable<ExceptionOr<bool>(std::shared_ptr<EndpointChannel>)>
        handler) {
  // EndpointChannelManager will not let multiple channels exist simultaneously
  // for the same endpoint_id; it will be closing "old" channels as new ones
  // come.
  // Closed channel will return Exception::kIo for any Read, and loop (below)
  // will retry and attempt to pick another channel.
  // If channel is deleted (no mapping), or it is still the same channel
  // (same Medium) on which we got the Exception::kIo, we terminate the loop.
  LOG(INFO) << "Started worker loop name=" << runnable_name
            << ", endpoint=" << endpoint_id;
  Medium last_failed_medium = Medium::UNKNOWN_MEDIUM;
  while (true) {
    // It's important to keep re-fetching the EndpointChannel for an endpoint
    // because it can be changed out from under us (for example, when we
    // upgrade from Bluetooth to Wifi).
    std::shared_ptr<EndpointChannel> channel =
        channel_manager_->GetChannelForEndpoint(endpoint_id);
    if (channel == nullptr) {
      LOG(INFO) << "Endpoint channel is nullptr, bail out.";
      break;
    }

    // If we're looping back around after a failure, and there's not a new
    // EndpointChannel for this endpoint, there's nothing more to do here.
    if ((last_failed_medium != Medium::UNKNOWN_MEDIUM) &&
        (channel->GetMedium() == last_failed_medium)) {
      LOG(INFO)
          << "No new endpoint channel is found after a failure, exit loop.";
      break;
    }

    ExceptionOr<bool> keep_using_channel = handler(channel);

    if (!keep_using_channel.ok()) {
      Exception exception = keep_using_channel.GetException();
      // An "invalid proto" may be a final payload on a channel we're about to
      // close, so we'll loop back around once. We set |last_failed_medium| to
      // ensure we don't loop indefinitely. See crbug.com/1182031 for more
      // detail.
      if (exception.Raised(Exception::kInvalidProtocolBuffer)) {
        last_failed_medium = channel->GetMedium();
        LOG(INFO) << "Received invalid protobuf message, re-fetching endpoint "
                     "channel; last_failed_medium="
                  << location::nearby::proto::connections::Medium_Name(
                         last_failed_medium);
        continue;
      }
      if (exception.Raised(Exception::kIo)) {
        last_failed_medium = channel->GetMedium();
        LOG(INFO) << "Endpoint channel IO exception; last_failed_medium="
                  << location::nearby::proto::connections::Medium_Name(
                         last_failed_medium);
        continue;
      }
      if (exception.Raised(Exception::kInterrupted)) {
        break;
      }
    }

    if (!keep_using_channel.result()) {
      LOG(INFO) << "Dropping current channel: last medium="
                << location::nearby::proto::connections::Medium_Name(
                       last_failed_medium);
      if (client->IsSafeToDisconnectEnabled(endpoint_id)) {
        channel_manager_->MarkEndpointStopWaitToDisconnect(
            endpoint_id, /* is_safe_to_disconnect */ false,
            /* notify_stop_waiting */ true);
      }
      break;
    }
  }
  // Indicate we're out of the loop and it is ok to schedule another instance
  // if needed.
  LOG(INFO) << "Worker going down; worker name=" << runnable_name
            << "; endpoint_id=" << endpoint_id;
  // Always clear out all state related to this endpoint before terminating
  // this thread.
  DiscardEndpoint(client, endpoint_id, DisconnectionReason::IO_ERROR);
  LOG(INFO) << "Worker done; worker name=" << runnable_name
            << "; endpoint_id=" << endpoint_id;
}

ExceptionOr<OfflineFrame> EndpointManager::TryDecryptFrame(
    const ByteArray& data, std::shared_ptr<EndpointChannel> endpoint_channel) {
  auto start_time = SystemClock::ElapsedRealtime();
  while (true) {
    ExceptionOr<ByteArray> decrypted = endpoint_channel->TryDecrypt(data);
    if (decrypted.ok()) {
      VLOG(1) << "Message decrypted after "
              << SystemClock::ElapsedRealtime() - start_time;
      return parser::FromBytes(decrypted.result().AsStringView());
    }
    if (decrypted.exception() == Exception::kExecution) {
      return decrypted.exception();
    }
    auto elapsed = SystemClock::ElapsedRealtime() - start_time;
    if (elapsed > kDecryptRetryTimeout) {
      LOG(WARNING) << "Can't decrypt the message with size = " << data.size()
                   << " from "
                   << location::nearby::proto::connections::Medium_Name(
                          endpoint_channel->GetMedium())
                   << ". Timeout after " << elapsed;
      return Exception::kTimeout;
    }
    SystemClock::Sleep(absl::Milliseconds(10));
  }
}

ExceptionOr<bool> EndpointManager::HandleData(
    const std::string& endpoint_id, ClientProxy* client,
    std::shared_ptr<EndpointChannel> endpoint_channel) {
  bool try_decrypting = !endpoint_channel->IsEncrypted();
  // Read as much as we can from the healthy EndpointChannel - when it is no
  // longer in good shape (i.e. our read from it throws an Exception), our
  // super class will loop back around and try our luck in case there's been
  // a replacement for this endpoint since we last checked with the
  // EndpointChannelManager.
  while (true) {
    ExceptionOr<ByteArray> bytes = endpoint_channel->Read();
    if (!bytes.ok()) {
      LOG(INFO) << "Stop reading on read-time exception: " << bytes.exception();
      // Treat kNoData as kIo.
      if (bytes.exception() == Exception::kNoData) {
        return ExceptionOr<bool>(Exception::kIo);
      }
      return ExceptionOr<bool>(bytes.exception());
    }
    ExceptionOr<OfflineFrame> wrapped_frame =
        parser::FromBytes(bytes.result().AsStringView());
    if (!wrapped_frame.ok() && try_decrypting) {
      // Workaround for a race condition where the remote party has sent an
      // encrypted message but our end was still configured as unencrypted when
      // the message was received. The workaround is to wait until the
      // encryption set-up has completed on another thread. We run this
      // workaround if:
      // - the connection was unencrypted when we started reading from the
      // channel
      // - the received frame looks wrong (corrupted)
      // - it's the first invalid frame.
      try_decrypting = false;
      ExceptionOr<OfflineFrame> decrypted =
          TryDecryptFrame(bytes.result(), endpoint_channel);
      if (decrypted.ok()) {
        wrapped_frame = std::move(decrypted);
      }
    }
    if (!wrapped_frame.ok()) {
      if (wrapped_frame.GetException().Raised(
              Exception::kInvalidProtocolBuffer)) {
        LOG(INFO) << "Failed to decode; endpoint=" << endpoint_id
                  << "; channel=" << endpoint_channel->GetType() << "; skip";
        continue;
      } else {
        LOG(INFO) << "Stop reading on parse-time exception: "
                  << wrapped_frame.exception();
        return ExceptionOr<bool>(wrapped_frame.exception());
      }
    }
    OfflineFrame& frame = wrapped_frame.result();

    // Route the incoming offlineFrame to its registered processor.
    V1Frame::FrameType frame_type = parser::GetFrameType(frame);
    if (NearbyFlags::GetInstance().GetBoolFlag(
            config_package_nearby::nearby_connections_feature::
                kFilterUnconfirmedEndpointFrames) &&
        client->HasPendingConnectionToEndpoint(endpoint_id) &&
        !IsAllowedPreConfirmationFrameType(frame_type)) {
      LOG(WARNING) << "EndpointManager discarded unauthorized frame ("
                   << V1Frame::FrameType_Name(frame_type)
                   << ") from unconfirmed endpoint " << endpoint_id << ".";
      continue;
    }

    ScopedFrameProcessor frame_processor = AcquireFrameProcessor(frame_type);
    if (!frame_processor) {
      // report messages without handlers, except KEEP_ALIVE, which has
      // no explicit handler.
      if (frame_type == V1Frame::KEEP_ALIVE) {
        KeepAliveFrame keep_alive_frame = frame.v1().keep_alive();
        bool ack = keep_alive_frame.has_ack() ? keep_alive_frame.ack() : false;
        uint32_t seq_num =
            keep_alive_frame.has_seq_num() ? keep_alive_frame.seq_num() : 0;

        LOG(INFO) << "Received a KEEP_ALIVE frame (ack:" << ack
                  << ",seq:" << seq_num << ") from endpoint " << endpoint_id
                  << " on channel " << endpoint_channel->GetType()
                  << (ack ? "" : " and reply a KEEP_ALIVE ACK frame.");
        if (!ack && !endpoint_channel->IsPaused()) {
          Exception write_exception = endpoint_channel->Write(
              parser::ForKeepAlive(/*ack=*/true, /*seq_num=*/seq_num));
          if (!write_exception.Ok()) {
            LOG(ERROR)
                << "Failed to reply KEEP_ALIVE  ack frame (ack:true, seq_num:"
                << seq_num << ") to endpoint " << endpoint_id << " on channel "
                << endpoint_channel->GetType();
            return ExceptionOr<bool>(write_exception);
          }
        }
      } else if (frame_type == V1Frame::DISCONNECTION) {
        LOG(INFO) << "Disconnect message from endpoint " << endpoint_id
                  << " on channel " << endpoint_channel->GetType();
        ProcessDisconnectionFrame(client, endpoint_id, endpoint_channel, frame);
      } else {
        LOG(ERROR) << "Unhandled message: endpoint_id=" << endpoint_id
                   << ", frame type=" << V1Frame::FrameType_Name(frame_type);
      }
      continue;
    }

    frame_processor->OnIncomingFrame(frame, endpoint_id, client,
                                     endpoint_channel->GetMedium());
  }
}

void EndpointManager::ProcessDisconnectionFrame(
    ClientProxy* client, const std::string& endpoint_id,
    std::shared_ptr<EndpointChannel> endpoint_channel, OfflineFrame& frame) {
  if (!client->IsSafeToDisconnectEnabled(endpoint_id)) {
    LOG(INFO) << "EndpointManager received a DISCONNECTION frame from endpoint "
              << endpoint_id << " on channel " << endpoint_channel->GetType()
              << ", disconnecting...";
    endpoint_channel->Close(DisconnectionReason::REMOTE_DISCONNECTION);
    return;
  }

  if (!frame.v1().has_disconnection() ||
      !frame.v1().disconnection().has_request_safe_to_disconnect() ||
      !frame.v1().disconnection().request_safe_to_disconnect()) {
    LOG(INFO) << "[safe-to-disconnect] no need to apply "
                 "safe-to-disconnect protocol for endpoint "
              << endpoint_id << " on channel " << endpoint_channel->GetType()
              << ", disconnecting...";
    endpoint_channel->Close(DisconnectionReason::REMOTE_DISCONNECTION);
    return;
  }
  LOG(INFO)
      << "[safe-to-disconnect] received a "
         "DISCONNECTION frame with request safe to disconnect = true and ack = "
      << frame.v1().disconnection().ack_safe_to_disconnect()
      << " from endpoint " << endpoint_id << " on channel "
      << endpoint_channel->GetType()
      << ", disconnecting with safe-to-disconnect protocol ...";
  if (frame.v1().disconnection().ack_safe_to_disconnect()) {
    channel_manager_->MarkEndpointStopWaitToDisconnect(
        endpoint_id, /* is_safe_to_disconnect */ true,
        /* notify_stop_waiting */ true);
  } else {
    channel_manager_->MarkEndpointStopWaitToDisconnect(
        endpoint_id, /* is_safe_to_disconnect */ true,
        /* notify_stop_waiting */ false);
    RunOnEndpointManagerThread(
        "safe-to-disconnect", [this, client, endpoint_id]() {
          NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
          // `ClientProxy` is destroyed before `EndpointManager` in
          // `~NearbyConnections`, which means "safe-to-disconnect" needs to
          // check if this task is being executed during `~EndpointManager` to
          // prevent accessing an invalid `ClientProxy` pointer.
          {
            absl::MutexLock lock(mutex_);
            if (is_shutdown_) {
              VLOG(1) << "safe-to-disconnect called during destruction, "
                      << "returning early.";
              return;
            }
          }
          RemoveEndpoint(client, endpoint_id, /*notify=*/true,
                         DisconnectionReason::REMOTE_DISCONNECTION);
        });
    endpoint_channel->Resume();
    LOG(INFO) << "[safe-to-disconnect] Sending "
                 "DISCONNECTION frame with request 1, ack 1";
    Exception write_exception = endpoint_channel->Write(
        parser::ForDisconnection(/* request_safe_to_disconnect= */ true,
                                 /* ack_safe_to_disconnect= */ true));
    if (!write_exception.Ok()) {
      LOG(INFO) << "[safe-to-disconnect] Failed to send "
                   "DISCONNECTION frame with ack to endpoint"
                << endpoint_id;
    }
  }
}

ExceptionOr<bool> EndpointManager::HandleKeepAlive(
    std::shared_ptr<EndpointChannel> endpoint_channel,
    absl::Duration keep_alive_interval, absl::Duration keep_alive_timeout,
    EndpointState* endpoint_state) {
  // Check if it has been too long since we received a frame from our endpoint.
  absl::Time last_read_time = endpoint_channel->GetLastReadTimestamp();
  absl::Duration duration_until_timeout =
      last_read_time == kInvalidTimestamp
          ? keep_alive_timeout
          : last_read_time + keep_alive_timeout -
                SystemClock::ElapsedRealtime();
  if (duration_until_timeout <= absl::ZeroDuration()) {
    return ExceptionOr<bool>(false);
  }

  // If we haven't written anything to the endpoint for a while, attempt to
  // send the KeepAlive frame over the endpoint channel. If the write fails,
  // our super class will loop back around and try our luck again in case
  // there's been a replacement for this endpoint.
  absl::Time last_write_time = endpoint_channel->GetLastWriteTimestamp();
  absl::Duration duration_until_write_keep_alive =
      last_write_time == kInvalidTimestamp
          ? keep_alive_interval
          : last_write_time + keep_alive_interval -
                SystemClock::ElapsedRealtime();
  if (duration_until_write_keep_alive <= absl::ZeroDuration()) {
    uint32_t seq_num = endpoint_channel->GetNextKeepAliveSeqNo();
    Exception write_exception = endpoint_channel->Write(
        parser::ForKeepAlive(/*ack=*/false, /*seq_num=*/seq_num));
    if (!write_exception.Ok()) {
      LOG(ERROR) << "Failed to send KEEP_ALIVE frame (ack:false, seq_num:"
                 << seq_num << ") on channel " << endpoint_channel->GetType();
      return ExceptionOr<bool>(write_exception);
    }
    duration_until_write_keep_alive = keep_alive_interval;
    LOG(INFO) << "Sent a KEEP_ALIVE frame (ack:false, seq_num:" << seq_num
              << ") on channel " << endpoint_channel->GetType();
  }

  absl::Duration wait_for =
      std::min(duration_until_timeout, duration_until_write_keep_alive);
  endpoint_state->WaitForKeepAlive(wait_for);

  return ExceptionOr<bool>(true);
}

bool operator==(const EndpointManager::FrameProcessor& lhs,
                const EndpointManager::FrameProcessor& rhs) {
  // We're comparing addresses because these objects are callbacks which need
  // to be matched by exact instances.
  return &lhs == &rhs;
}

bool operator<(const EndpointManager::FrameProcessor& lhs,
               const EndpointManager::FrameProcessor& rhs) {
  // We're comparing addresses because these objects are callbacks which need
  // to be matched by exact instances.
  return &lhs < &rhs;
}

EndpointManager::EndpointManager(EndpointChannelManager* manager)
    : EndpointManager(manager, std::make_unique<SingleThreadExecutor>()) {}

EndpointManager::EndpointManager(
    EndpointChannelManager* manager,
    std::unique_ptr<SingleThreadExecutor> serial_executor)
    : channel_manager_(manager), serial_executor_(std::move(serial_executor)) {}

EndpointManager::~EndpointManager() {
  LOG(INFO) << "Initiating shutdown of EndpointManager.";
  {
    absl::MutexLock lock(mutex_);
    is_shutdown_ = true;
  }
  absl::Notification notification;
  bool scheduled = serial_executor_->Execute(
      "bring-down-endpoints", [this, &notification]() {
        NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
        LOG(INFO) << "Bringing down endpoints";
        endpoints_.clear();
        notification.Notify();
      });
  if (scheduled) {
    notification.WaitForNotification();
  }

  LOG(INFO) << "Bringing down control thread";
  serial_executor_->Shutdown();
  if (!scheduled) {
    LOG(ERROR) << "Failed to schedule bring-down-endpoints; clearing endpoints "
                  "directly.";
    endpoints_.clear();
  }
  LOG(INFO) << "EndpointManager is down";
}

void EndpointManager::RegisterFrameProcessor(
    V1Frame::FrameType frame_type,
    EndpointManager::FrameProcessor* absl_nonnull processor) {
  absl::MutexLock lock(frame_processors_lock_);
  bool inserted =
      frame_processors_.insert_or_assign(frame_type, processor).second;
  if (inserted) {
    VLOG(1) << "EndpointManager received request to add registration "
               "of frame processor "
            << processor << " for frame type "
            << V1Frame::FrameType_Name(frame_type) << ", self=" << this;
  } else {
    LOG(INFO) << "EndpointManager received request to update "
                 "registration of frame processor "
              << processor << " for frame type "
              << V1Frame::FrameType_Name(frame_type) << ", self=" << this;
  }
}

void EndpointManager::UnregisterFrameProcessor(
    V1Frame::FrameType frame_type,
    const EndpointManager::FrameProcessor* absl_nullable processor) {
  LOG(INFO) << "UnregisterFrameProcessor [enter]: processor =" << processor;
  if (processor == nullptr) return;
  absl::MutexLock lock(frame_processors_lock_);
  auto it = frame_processors_.find(frame_type);
  if (it != frame_processors_.end()) {
    if (it->second == processor) {
      frame_processors_.erase(it);
      LOG(INFO) << "EndpointManager unregister frame processor " << processor
                << " for frame type " << V1Frame::FrameType_Name(frame_type)
                << ", self=" << this;
    } else {
      LOG(INFO) << "EndpointManager cannot unregister frame processor "
                << processor << " because it is not registered for frame type "
                << V1Frame::FrameType_Name(frame_type)
                << ", expected=" << it->second;
    }
  } else {
    LOG(INFO) << "UnregisterFrameProcessor [not found]: processor="
              << processor;
  }
  auto no_active_calls = [this, frame_type, processor]() {
    frame_processors_lock_.AssertReaderHeld();
    return !active_frame_processors_.contains({frame_type, processor});
  };
  frame_processors_lock_.Await(absl::Condition(&no_active_calls));
}

EndpointManager::ScopedFrameProcessor EndpointManager::AcquireFrameProcessor(
    V1Frame::FrameType frame_type) {
  absl::MutexLock lock(frame_processors_lock_);
  auto it = frame_processors_.find(frame_type);
  if (it == frame_processors_.end()) {
    return ScopedFrameProcessor();
  }
  FrameProcessor* processor = it->second;
  ++active_frame_processors_[{frame_type, processor}];
  return ScopedFrameProcessor(this, frame_type, processor);
}

void EndpointManager::ReleaseFrameProcessor(V1Frame::FrameType frame_type,
                                            const FrameProcessor* processor) {
  absl::MutexLock lock(frame_processors_lock_);
  auto it = active_frame_processors_.find({frame_type, processor});
  if (it != active_frame_processors_.end() && --it->second == 0) {
    active_frame_processors_.erase(it);
  }
}

void EndpointManager::RemoveEndpointState(const std::string& endpoint_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
  VLOG(1) << "EnsureWorkersTerminated for endpoint " << endpoint_id;
  auto item = endpoints_.find(endpoint_id);
  if (item != endpoints_.end()) {
    LOG(INFO) << "EndpointState found for endpoint " << endpoint_id;
    // If another instance of data and keep-alive handlers is running, it will
    // terminate soon. Removing EndpointState waits for workers to complete.
    endpoints_.erase(item);
    VLOG(1) << "Workers terminated for endpoint " << endpoint_id;
  } else {
    LOG(INFO) << "EndpointState not found for endpoint " << endpoint_id;
  }
}

void EndpointManager::RegisterEndpoint(
    ClientProxy* client, const std::string& endpoint_id,
    const ConnectionResponseInfo& info,
    const ConnectionOptions& connection_options,
    std::shared_ptr<EndpointChannel> channel,
    const ConnectionListener& listener, const std::string& connection_token) {
  absl::Notification notification;

  RunOnEndpointManagerThread(
      "register-endpoint",
      [this, client, channel, &endpoint_id, &info, &connection_options,
       &listener, &connection_token, &notification]() {
        NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
        if (endpoints_.contains(endpoint_id)) {
          LOG(WARNING) << "Registering duplicate endpoint " << endpoint_id;
          // We must remove old endpoint state before registering a new one
          // for the same endpoint_id.
          RemoveEndpointState(endpoint_id);
        }

        absl::Duration keep_alive_interval =
            absl::Milliseconds(connection_options.keep_alive_interval_millis);
        absl::Duration keep_alive_timeout =
            absl::Milliseconds(connection_options.keep_alive_timeout_millis);
        LOG(INFO) << "Registering endpoint " << endpoint_id << " for client "
                  << client->GetClientId()
                  << " with keep-alive frame as interval="
                  << absl::FormatDuration(keep_alive_interval)
                  << ", timeout=" << absl::FormatDuration(keep_alive_timeout);

        // Pass ownership of channel to EndpointChannelManager
        LOG(INFO) << "Registering endpoint with channel manager: endpoint "
                  << endpoint_id;
        channel_manager_->RegisterChannelForEndpoint(client, endpoint_id,
                                                     channel);

        EndpointState& endpoint_state =
            *endpoints_
                 .emplace(endpoint_id, std::make_unique<EndpointState>(
                                           endpoint_id, client->GetClientId(),
                                           channel_manager_))
                 .first->second;

        LOG(INFO) << "Starting workers: endpoint " << endpoint_id;
        // For every endpoint, there's normally only one Read handler instance
        // running on a dedicated thread. This instance reads data from the
        // endpoint and delegates incoming frames to various FrameProcessors.
        // Once the frame has been properly handled, it starts reading again
        // for the next frame. If the handler fails its read and no other
        // EndpointChannels are available for this endpoint, a disconnection
        // will be initiated.
        endpoint_state.StartEndpointReader([this, client, endpoint_id]() {
          EndpointChannelLoopRunnable(
              "Read", client, endpoint_id,
              [this, client,
               endpoint_id](std::shared_ptr<EndpointChannel> channel) {
                return HandleData(endpoint_id, client, channel);
              });
        });

        // For every endpoint, there's only one KeepAliveManager instance
        // running on a dedicated thread. This instance will periodically send
        // out a ping* to the endpoint while listening for an incoming pong**.
        // If it fails to send the ping, or if no pong is heard within
        // keep_alive_timeout, it initiates a disconnection.
        //
        // (*) Bluetooth requires a constant outgoing stream of messages. If
        // there's silence, Android will break the socket. This is why we
        // ping.
        // (**) Wifi Hotspots can fail to notice a connection has been lost,
        // and they will happily keep writing to /dev/null. This is why we
        // listen for the pong.
        VLOG(1) << "EndpointManager enabling KeepAlive for endpoint "
                << endpoint_id;
        endpoint_state.StartEndpointKeepAliveManager(
            [this, client, endpoint_id, keep_alive_interval,
             keep_alive_timeout](EndpointState* state) {
              EndpointChannelLoopRunnable(
                  "KeepAliveManager", client, endpoint_id,
                  [this, keep_alive_interval, keep_alive_timeout,
                   state](std::shared_ptr<EndpointChannel> channel) {
                    return HandleKeepAlive(channel, keep_alive_interval,
                                           keep_alive_timeout, state);
                  });
            });
        LOG(INFO) << "Registering endpoint " << endpoint_id
                  << ", workers started and notifying client.";

        // It's now time to let the client know of this new connection so that
        // they can accept or reject it.
        client->OnConnectionInitiated(endpoint_id, info, connection_options,
                                      listener, connection_token);
        notification.Notify();
      });
  notification.WaitForNotification();
}

void EndpointManager::UnregisterEndpoint(ClientProxy* client,
                                         const std::string& endpoint_id) {
  LOG(INFO) << "UnregisterEndpoint for endpoint " << endpoint_id;
  absl::Notification notification;
  RunOnEndpointManagerThread(
      "unregister-endpoint", [this, client, endpoint_id, &notification]() {
        NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
        RemoveEndpoint(client, endpoint_id,
                       /*notify=*/client->IsConnectedToEndpoint(endpoint_id),
                       DisconnectionReason::LOCAL_DISCONNECTION);
        notification.Notify();
      });
  notification.WaitForNotification();
}

int EndpointManager::GetMaxTransmitPacketSize(const std::string& endpoint_id) {
  std::shared_ptr<EndpointChannel> channel =
      channel_manager_->GetChannelForEndpoint(endpoint_id);
  if (channel == nullptr) {
    return 0;
  }

  return channel->GetMaxTransmitPacketSize();
}

std::vector<std::string> EndpointManager::SendPayloadChunk(
    const PayloadTransferFrame::PayloadHeader& payload_header,
    const PayloadTransferFrame::PayloadChunk& payload_chunk,
    const std::vector<std::string>& endpoint_ids) {
  std::string bytes =
      parser::ForDataPayloadTransfer(payload_header, payload_chunk);

  return SendTransferFrameBytes(
      endpoint_ids, bytes, payload_header.id(),
      /*offset=*/payload_chunk.offset(),
      /*packet_type=*/
      PayloadTransferFrame::PacketType_Name(PayloadTransferFrame::DATA));
}

// Designed to run asynchronously. It is called from IO thread pools, and
// jobs in these pools may be waited for from the EndpointManager thread. If
// we allow synchronous behavior here it will cause a live lock.
void EndpointManager::DiscardEndpoint(ClientProxy* client,
                                      const std::string& endpoint_id,
                                      DisconnectionReason reason) {
  LOG(INFO) << "DiscardEndpoint for endpoint " << endpoint_id;
  if (reason == DisconnectionReason::IO_ERROR) {
    channel_manager_->MarkEndpointStopWaitToDisconnect(
        endpoint_id, /* is_safe_to_disconnect */ false,
        /* notify_stop_waiting */ true);
  }
  RunOnEndpointManagerThread("discard-endpoint", [this, client, endpoint_id,
                                                  reason]() {
    NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
    // `ClientProxy` is destroyed before `EndpointManager` in
    // `~NearbyConnections`, which means "discard-endpoint" needs to check
    // if this task is being executing during `~EndpointManager` to
    // prevent accessing an invalid `ClientProxy` pointer. There are two
    // cases where "discard-endpoint" can be executed during destruction,
    // both of which can safely use `is_shutdown_` to check if this is being
    // executed during the destruction of the object:
    //
    // Case 1: "discard-endpoints" is posted to the thread before
    // destruction, but not executed yet: `~EndpointManager` blocks on
    // "bring-down-endpoints" and because the executor is a single thread
    // executor, tasks are guaranteed to execute sequentially
    // (see
    // https://docs.oracle.com/javase/8/docs/api/java/util/concurrent/Executors.html#newSingleThreadExecutor--)
    // and this means that the "discard-endpoints" will be executed before
    // "bring-down-endpoints", blocking the destruction of `is_shutdown_`
    // and therefore `is_shutdown_` is not garbage memory.
    //
    // Case 2: "discard-endpoints" is posted to the thread during
    // destruction, after "bring-down-endpoints" is called: the executor
    // will be destructed before `is_shutdown_` because of the ordering of
    // `EndpointManager`'s member variables, and the executor's destructor
    // blocks on running all pending tasks
    // (see
    // https://source.chromium.org/chromium/chromium/src/+/refs/heads/main:chrome/services/sharing/nearby/platform/scheduled_executor.cc;l=67;drc=e0e0d24aaa54727dc0a8bc4b159ccdf80d3f5d8d),
    // which means that "discard-endpoints" will run during the destruction
    // of `serial_executor_` and will still have access to a valid
    // `is_shutdown_`.
    //
    // TODO(b/280653613): Develop a more robust solution to prevent
    // accessing an already destroyed `ClientProxy` during destruction.
    {
      absl::MutexLock lock(mutex_);
      if (is_shutdown_) {
        VLOG(1)
            << "DiscardEndpoint called during destruction, returning early.";
        return;
      }
    }

    RemoveEndpoint(client, endpoint_id,
                   /* notify */ client->IsConnectedToEndpoint(endpoint_id),
                   reason);
  });
}

void EndpointManager::UnregisterEndpointsForClient(
    ClientProxy* absl_nonnull client) {
  const std::int64_t client_id = client->GetClientId();

  // Pass 1: Run after any previously queued RegisterEndpoint /
  // UnregisterEndpoint / DiscardEndpoint / safe-to-disconnect tasks, and
  // remove every EndpointState still owned by `client`. Each RemoveEndpoint
  // call closes the channel, notifies FrameProcessors, and synchronously
  // destroys EndpointState (joining both `reader_thread_` and
  // `keep_alive_thread_` that captured `client`). Callers must ensure
  // `EndpointManager` outlives this call (must not run concurrently with
  // `~EndpointManager()`).
  absl::Notification remove_done;
  if (!serial_executor_->Execute(
          "unregister-client-endpoints",
          [this, client, client_id, &remove_done]() {
            NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
            std::vector<std::string> endpoints_to_remove;
            for (const auto& [endpoint_id, state] : endpoints_) {
              // Filter before calling RemoveEndpoint() to avoid redundant
              // lookups and spurious "not owned by client" logs.
              // NOMUTANTS(LCR): RemoveEndpoint() also enforces client_id.
              if (state->client_id() == client_id) {
                endpoints_to_remove.push_back(endpoint_id);
              }
            }
            for (const std::string& endpoint_id : endpoints_to_remove) {
              RemoveEndpoint(
                  client, endpoint_id,
                  /*notify=*/client->IsConnectedToEndpoint(endpoint_id),
                  DisconnectionReason::LOCAL_DISCONNECTION);
            }
            remove_done.Notify();
          })) {
    return;
  }
  remove_done.WaitForNotification();

  // Pass 2: Drain any trailing worker-exit `DiscardEndpoint(..., IO_ERROR)` or
  // `safe-to-disconnect` tasks that `reader_thread_` or `keep_alive_thread_`
  // enqueued right before Pass 1 (or an earlier RemoveEndpoint) joined them.
  absl::Notification drain_done;
  if (!serial_executor_->Execute("flush-endpoint-manager",
                                 [&drain_done]() { drain_done.Notify(); })) {
    return;
  }
  drain_done.WaitForNotification();
}

std::vector<std::string> EndpointManager::SendControlMessage(
    const PayloadTransferFrame::PayloadHeader& header,
    const PayloadTransferFrame::ControlMessage& control,
    const std::vector<std::string>& endpoint_ids) {
  std::string bytes = parser::ForControlPayloadTransfer(header, control);

  return SendTransferFrameBytes(
      endpoint_ids, bytes, header.id(),
      /*offset=*/control.offset(),
      /*packet_type=*/
      PayloadTransferFrame::PacketType_Name(PayloadTransferFrame::CONTROL));
}

// @EndpointManagerThread
void EndpointManager::RemoveEndpoint(ClientProxy* client,
                                     const std::string& endpoint_id,
                                     bool notify, DisconnectionReason reason) {
  NEARBY_DCHECK_ON_EXECUTOR(*serial_executor_);
  auto it = endpoints_.find(endpoint_id);
  if (it == endpoints_.end()) {
    VLOG(1) << "RemoveEndpoint skipped for endpoint: " << endpoint_id
            << " (already removed)";
    return;
  }
  if (it->second->client_id() != client->GetClientId()) {
    LOG(INFO) << "RemoveEndpoint skipped for endpoint: " << endpoint_id
              << " (not owned by client " << client->GetClientId() << ")";
    return;
  }

  LOG(INFO) << "RemoveEndpoint for endpoint: " << endpoint_id
            << ", reason: " << reason;

  SafeDisconnectionResult safe_disconnect_result =
      SafeDisconnectionResult::kSafeDisconnection;

  // Grab the service ID before we destroy the channel.
  std::shared_ptr<EndpointChannel> channel =
      channel_manager_->GetChannelForEndpoint(endpoint_id);
  std::string service_id =
      channel ? channel->GetServiceId() : std::string(kUnknownServiceId);

  if (client->IsSafeToDisconnectEnabled(endpoint_id)) {
    if (channel != nullptr) {
      bool is_safe_disconnection =
          ApplySafeToDisconnect(endpoint_id, channel, reason);
      safe_disconnect_result =
          is_safe_disconnection ? SafeDisconnectionResult::kSafeDisconnection
                                : SafeDisconnectionResult::kUnsafeDisconnection;
      LOG(INFO) << "[safe-to-disconnect] safe_disconnect_result:"
                << (safe_disconnect_result ==
                            SafeDisconnectionResult::kSafeDisconnection
                        ? "true"
                        : "false");
    }
  }

  // Unregistering from channel_manager_ will also serve to terminate
  // the dedicated handler and KeepAlive threads we started when we registered
  // this endpoint.
  if (channel_manager_->UnregisterChannelForEndpoint(endpoint_id, reason,
                                                     safe_disconnect_result)) {
    // Cancel any in-flight connection or bandwidth upgrade attempts for this
    // endpoint before waiting on frame processors, so single-threaded
    // processors (such as BwuManager) are not blocked by an in-flight medium
    // ConnectToService call while processing the disconnection barrier.
    client->CancelEndpoint(endpoint_id);

    // Notify all frame processors of the disconnection immediately and wait
    // for them to clean up state. Only once all processors are done cleaning
    // up, we can remove the endpoint from ClientProxy after which there
    // should be no further interactions with the endpoint.
    // (See b/37352254 for history)
    WaitForEndpointDisconnectionProcessing(client, service_id, endpoint_id,
                                           reason);

    client->OnDisconnected(endpoint_id, notify);
    LOG(INFO) << "Removed endpoint for endpoint " << endpoint_id;
  }
  RemoveEndpointState(endpoint_id);
}

bool EndpointManager::ApplySafeToDisconnect(
    const std::string& endpoint_id,
    std::shared_ptr<EndpointChannel> endpoint_channel,
    DisconnectionReason reason) {
  LOG(INFO) << "[safe-to-disconnect] ApplySafeToDisconnect reason: " << reason;
  // TODO(b/303544913): clean up the safe-to-disconnect logic
  bool is_safe_disconnection = false;
  bool send_disconnection_frame = true;
  FeatureFlags::Flags flags = FeatureFlags::GetInstance().GetFlags();
  absl::Duration timeout_millis = flags.safe_to_disconnect_ack_delay_millis;
  bool is_wait_for_ack = true;
  switch (reason) {
    case DisconnectionReason::UPGRADED:
    case DisconnectionReason::SHUTDOWN:
    case DisconnectionReason::PREV_CHANNEL_DISCONNECTION_IN_RECONNECT:
    case DisconnectionReason::UNFINISHED:
      return true;  // safe disconnection
    case DisconnectionReason::IO_ERROR:
      return false;  // unsafe disconnection
    case DisconnectionReason::LOCAL_DISCONNECTION:
      is_safe_disconnection = true;
      send_disconnection_frame = true;
      break;
    case DisconnectionReason::REMOTE_DISCONNECTION:
      is_safe_disconnection = true;
      send_disconnection_frame = false;
      timeout_millis = flags.safe_to_disconnect_remote_disc_delay_millis;
      is_wait_for_ack = false;
      break;
    default:
      is_safe_disconnection = false;
      send_disconnection_frame = true;
  }

  if (send_disconnection_frame) {
    // If the channel was paused (i.e. during a bandwidth upgrade negotiation)
    // we resume to ensure the thread won't hang when trying to write to it.
    endpoint_channel->Resume();
    LOG(INFO) << "[safe-to-disconnect] Sending "
                 "DISCONNECTION frame with request 1, ack 0";
    Exception write_exception = endpoint_channel->Write(
        parser::ForDisconnection(/* request_safe_to_disconnect= */ true,
                                 /* ack_safe_to_disconnect= */ false));

    if (!write_exception.Ok()) {
      LOG(WARNING) << "[safe-to-disconnect] Failed to send "
                      "DISCONNECTION frame to endpoint"
                   << endpoint_id << " for reason: " << reason;
      return is_safe_disconnection;
    }
  }

  LOG(WARNING) << "[safe-to-disconnect] Wait for "
               << (is_wait_for_ack ? "ack" : "disconnection")
               << " from endpoint: " << endpoint_id << " for reason: " << reason
               << ", timeout in " << timeout_millis;
  bool state = channel_manager_->CreateNewTimeoutDisconnectedState(
      endpoint_id, timeout_millis);
  if (!state) return is_safe_disconnection;

  return is_safe_disconnection ||
         channel_manager_->IsSafeToDisconnect(endpoint_id);
}

// @EndpointManagerThread
void EndpointManager::WaitForEndpointDisconnectionProcessing(
    ClientProxy* client, const std::string& service_id,
    const std::string& endpoint_id, DisconnectionReason reason) {
  LOG(INFO) << "Wait: client=" << client << "; service_id=" << service_id
            << "; endpoint_id=" << endpoint_id;
  std::vector<std::shared_ptr<absl::Notification>> barriers =
      NotifyFrameProcessorsOnEndpointDisconnect(client, service_id, endpoint_id,
                                                reason);

  LOG(INFO) << "Waiting for frame processors to disconnect from endpoint "
            << endpoint_id;
  absl::Time deadline = absl::Now() + kProcessEndpointDisconnectionTimeout;
  bool all_disconnected = true;
  for (const std::shared_ptr<absl::Notification>& barrier : barriers) {
    if (!barrier->WaitForNotificationWithDeadline(deadline)) {
      all_disconnected = false;
      break;
    }
  }
  if (!all_disconnected) {
    LOG(INFO) << "Failed to disconnect frame processors from endpoint "
              << endpoint_id;
  } else {
    LOG(INFO) << "Finished waiting for frame processors to "
                 "disconnect from endpoint "
              << endpoint_id;
  }
}

std::vector<std::shared_ptr<absl::Notification>>
EndpointManager::NotifyFrameProcessorsOnEndpointDisconnect(
    ClientProxy* client, const std::string& service_id,
    const std::string& endpoint_id, DisconnectionReason reason) {
  LOG(INFO) << "NotifyFrameProcessorsOnEndpointDisconnect: client=" << client
            << "; service_id=" << service_id << "; endpoint_id=" << endpoint_id;
  std::vector<V1Frame::FrameType> frame_types;
  {
    absl::MutexLock lock(frame_processors_lock_);
    auto total_size = frame_processors_.size();
    LOG(INFO) << "Total frame processors: " << total_size;
    frame_types.reserve(total_size);
    for (const auto& [frame_type, processor] : frame_processors_) {
      frame_types.push_back(frame_type);
    }
  }
  std::vector<std::shared_ptr<absl::Notification>> barriers;
  barriers.reserve(frame_types.size());

  int valid = 0;
  for (V1Frame::FrameType frame_type : frame_types) {
    ScopedFrameProcessor processor = AcquireFrameProcessor(frame_type);
    LOG(INFO) << "processor=" << processor.get()
              << "; frame type=" << V1Frame::FrameType_Name(frame_type);
    if (processor) {
      valid++;
      auto barrier = std::make_shared<absl::Notification>();
      processor->OnEndpointDisconnect(client, service_id, endpoint_id, barrier,
                                      reason);
      barriers.push_back(std::move(barrier));
    }
  }

  if (!valid) {
    LOG(INFO) << "No valid frame processors.";
  } else {
    LOG(INFO) << "Valid frame processors: " << valid;
  }
  return barriers;
}

std::vector<std::string> EndpointManager::SendPayloadAck(
    std::int64_t payload_id, const std::vector<std::string>& endpoint_ids) {
  std::string bytes = parser::ForPayloadAckPayloadTransfer(payload_id);

  return SendTransferFrameBytes(
      endpoint_ids, bytes, payload_id,
      /* offset= */ -1,
      /*packet_type=*/
      PayloadTransferFrame::PacketType_Name(PayloadTransferFrame::PAYLOAD_ACK));
}

std::vector<std::string> EndpointManager::SendTransferFrameBytes(
    const std::vector<std::string>& endpoint_ids, const std::string& bytes,
    std::int64_t payload_id, std::int64_t offset,
    const std::string& packet_type) {
  std::vector<std::string> failed_endpoint_ids;
  for (const std::string& endpoint_id : endpoint_ids) {
    std::shared_ptr<EndpointChannel> channel =
        channel_manager_->GetChannelForEndpoint(endpoint_id);

    if (channel == nullptr) {
      // We no longer know about this endpoint (it was either explicitly
      // unregistered, or a read/write error made us unregister it
      // internally).
      LOG(ERROR) << "EndpointManager failed to find EndpointChannel "
                    "over which to write "
                 << packet_type << " at offset " << offset << " of Payload "
                 << payload_id << " to endpoint " << endpoint_id;

      failed_endpoint_ids.push_back(endpoint_id);
      continue;
    }

    Exception write_exception = channel->Write(bytes);
    if (!write_exception.Ok()) {
      failed_endpoint_ids.push_back(endpoint_id);
      LOG(INFO) << "Failed to send packet; endpoint_id=" << endpoint_id;
      continue;
    }
  }

  return failed_endpoint_ids;
}

EndpointManager::EndpointState::~EndpointState() {
  // We must unregister the endpoint first to signal the runnables that they
  // should exit their loops. SingleThreadExecutor destructors will wait for
  // the workers to finish.
  if (channel_manager_) {
    VLOG(1) << "EndpointState destructor " << endpoint_id_;
    channel_manager_->UnregisterChannelForEndpoint(
        endpoint_id_, DisconnectionReason::SHUTDOWN,
        SafeDisconnectionResult::kSafeDisconnection);
  }

  // Make sure the KeepAlive thread isn't blocking shutdown.
  {
    absl::MutexLock lock(keep_alive_waiter_mutex_);
    keep_alive_shutdown_ = true;
  }
}

void EndpointManager::EndpointState::StartEndpointReader(Runnable&& runnable) {
  reader_thread_.Execute("reader", std::move(runnable));
}

void EndpointManager::EndpointState::StartEndpointKeepAliveManager(
    absl::AnyInvocable<void(EndpointState*)> runnable) {
  keep_alive_thread_.Execute(
      "keep-alive",
      [this, runnable = std::move(runnable)]() mutable { runnable(this); });
}

void EndpointManager::EndpointState::WaitForKeepAlive(absl::Duration wait_for) {
  absl::MutexLock lock(keep_alive_waiter_mutex_);
  keep_alive_waiter_mutex_.AwaitWithTimeout(
      absl::Condition(&keep_alive_shutdown_), wait_for);
}

void EndpointManager::RunOnEndpointManagerThread(const std::string& name,
                                                 Runnable runnable) {
  serial_executor_->Execute(name, std::move(runnable));
}

}  // namespace nearby::connections
