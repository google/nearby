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

#ifndef CORE_INTERNAL_ENDPOINT_MANAGER_H_
#define CORE_INTERNAL_ENDPOINT_MANAGER_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/connection_options.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/proto/offline_wire_formats.pb.h"
#include "connections/listeners.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {
namespace connections {

// Manages all operations related to the remote endpoints with which we are
// interacting.
//
// All processing of incoming and outgoing payloads is spread across this and
// the PayloadManager as described below.
//
// The sending of outgoing payloads originates in
// PayloadManager::SendPayload() before control is transferred over to
// EndpointManager::SendPayloadChunk(). This work happens on one of three
// dedicated writer threads belonging to the PayloadManager. The writer thread
// that is used depends on the PayloadType.
//
// The EndpointManager has one dedicated reader thread for each registered
// endpoint, and the receiving of every incoming payload (and its subsequent
// chunks) originates on one of those threads before control is transferred over
// to PayloadManager::ProcessFrame() (still running on that
// same dedicated reader thread).

class EndpointManager {
 public:
  using OfflineFrame = ::location::nearby::connections::OfflineFrame;

  class FrameProcessor {
   public:
    virtual ~FrameProcessor() = default;

    // @EndpointManagerReaderThread
    // Called for every incoming frame of registered type.
    // NOTE(OfflineFrame& frame):
    // For large payload in data phase, resources may be saved if data is moved,
    // rather than copied (if passing data by reference is not an option).
    // To achieve that, OfflineFrame needs to be either mutabe lvalue reference,
    // or rvalue reference. Rvalue references are discouraged by go/cstyle,
    // and that leaves us with mutable lvalue reference.
    virtual void OnIncomingFrame(
        location::nearby::connections::OfflineFrame& offline_frame,
        const std::string& from_endpoint_id, ClientProxy* to_client,
        location::nearby::proto::connections::Medium current_medium) = 0;

    // Implementations must call barrier->Notify() once
    // they're done. This parallelizes the disconnection event across all frame
    // processors.
    //
    // @EndpointManagerThread
    virtual void OnEndpointDisconnect(
        ClientProxy* client, const std::string& service_id,
        const std::string& endpoint_id,
        std::shared_ptr<absl::Notification> barrier,
        DisconnectionReason reason) = 0;
  };

  explicit EndpointManager(EndpointChannelManager* manager);
  ~EndpointManager() ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);

  // Invoked from the constructors of the various *Manager components that make
  // up the OfflineServiceController implementation.
  // FrameProcessor* instances are of dynamic duration and survive all sessions.
  // Blocks until registration is complete.
  void RegisterFrameProcessor(
      location::nearby::connections::V1Frame::FrameType frame_type,
      FrameProcessor* absl_nonnull processor)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_);
  // Unregisters `processor` for `frame_type` and blocks until any in-flight
  // `OnIncomingFrame` or `OnEndpointDisconnect` callbacks for `(frame_type,
  // processor)` complete. Must not be called synchronously from within
  // `processor`'s own callback for the same `frame_type`.
  void UnregisterFrameProcessor(
      location::nearby::connections::V1Frame::FrameType frame_type,
      const FrameProcessor* absl_nullable processor)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_);

  // Invoked from the different PcpHandler implementations (of which there can
  // be only one at a time).
  // Blocks until registration is complete.
  void RegisterEndpoint(ClientProxy* client, const std::string& endpoint_id,
                        const ConnectionResponseInfo& info,
                        const ConnectionOptions& connection_options,
                        std::shared_ptr<EndpointChannel> channel,
                        const ConnectionListener& listener,
                        const std::string& connection_token)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);
  // Called when a client explicitly asks to disconnect from this endpoint. In
  // this case, we do not notify the client of onDisconnected().
  void UnregisterEndpoint(ClientProxy* client, const std::string& endpoint_id)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);

  // Returns the maximum supported transmit packet size(MTU) for the underlying
  // transport.
  int GetMaxTransmitPacketSize(const std::string& endpoint_id);

  // Returns the list of endpoints to which sending this chunk failed.
  //
  // Invoked from the PayloadManager's sendPayload() method.
  std::vector<std::string> SendPayloadChunk(
      const location::nearby::connections::PayloadTransferFrame::PayloadHeader&
          payload_header,
      const location::nearby::connections::PayloadTransferFrame::PayloadChunk&
          payload_chunk,
      const std::vector<std::string>& endpoint_ids);
  std::vector<std::string> SendControlMessage(
      const location::nearby::connections::PayloadTransferFrame::PayloadHeader&
          payload_header,
      const location::nearby::connections::PayloadTransferFrame::ControlMessage&
          control_message,
      const std::vector<std::string>& endpoint_ids);
  // Receiver sends this frame when all the packets are received. Returns the
  // list of endpoints to which sending this frame failed.
  std::vector<std::string> SendPayloadAck(
      std::int64_t payload_id, const std::vector<std::string>& endpoint_ids);
  // Called when we internally want to get rid of the endpoint, without the
  // client directly telling us to. For example...
  //    a) We failed to read from the endpoint in its dedicated reader thread.
  //    b) We failed to write to the endpoint in PayloadManager.
  //    c) The connection was rejected in PCPHandler.
  //    d) The dedicated KeepAlive thread exceeded its period of inactivity.
  // Or in the numerous other cases where a failure occurred and we no longer
  // believe the endpoint is in a healthy state.
  //
  // Note: This must not block. Otherwise we can get into a deadlock where we
  // ask everyone who's registered an FrameProcessor to
  // processEndpointDisconnection() while the caller of DiscardEndpoint() is
  // blocked here.
  void DiscardEndpoint(ClientProxy* client, const std::string& endpoint_id,
                       DisconnectionReason reason)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);

  // Unregisters every endpoint currently tracked by EndpointManager for
  // `client` (synchronously joining each endpoint's `reader_thread_` and
  // `keep_alive_thread_` workers) and blocks until all previously queued tasks
  // on EndpointManager's serial executor and any trailing worker-exit
  // `DiscardEndpoint` / `safe-to-disconnect` tasks have completed. Returns
  // immediately if the serial executor has already shut down.
  //
  // Precondition: callers must ensure `EndpointManager` outlives this call
  // (must not run concurrently with `~EndpointManager()`), and callers tearing
  // down `client` must ensure no new calls to `RegisterEndpoint`,
  // `UnregisterEndpoint`, or `DiscardEndpoint` for `client` are issued
  // concurrently or after this call returns (or call again after stopping
  // external producers such as `PayloadManager`).
  //
  // Note: `RemoveEndpoint()` bounds `FrameProcessor::OnEndpointDisconnect()`
  // waits by `kProcessEndpointDisconnectionTimeout` (11s), so callers
  // destroying `client` immediately after this returns must also drain
  // registered `FrameProcessor`s (e.g.,
  // `OfflineServiceController::FinishClientSession()`).
  //
  // Must not be called from EndpointManager's serial_executor_ or from a
  // FrameProcessor callback (to avoid self-deadlock).
  void UnregisterEndpointsForClient(ClientProxy* absl_nonnull client);

 protected:
  // For unit tests only to control executing tasks on the executor.
  EndpointManager(EndpointChannelManager* manager,
                  std::unique_ptr<SingleThreadExecutor> serial_executor);

 private:
  class EndpointState {
   public:
    EndpointState(const std::string& endpoint_id, std::int64_t client_id,
                  EndpointChannelManager* channel_manager)
        : endpoint_id_{endpoint_id},
          client_id_{client_id},
          channel_manager_{channel_manager} {}

    EndpointState(const EndpointState&) = delete;
    EndpointState& operator=(const EndpointState&) = delete;
    ~EndpointState() ABSL_LOCKS_EXCLUDED(keep_alive_waiter_mutex_);

    std::int64_t client_id() const { return client_id_; }
    void StartEndpointReader(Runnable&& runnable);
    void StartEndpointKeepAliveManager(
        absl::AnyInvocable<void(EndpointState*)> runnable);
    void WaitForKeepAlive(absl::Duration wait_for)
        ABSL_LOCKS_EXCLUDED(keep_alive_waiter_mutex_);

   private:
    const std::string endpoint_id_;
    const std::int64_t client_id_;
    EndpointChannelManager* channel_manager_;
    SingleThreadExecutor reader_thread_;

    // Use a mutex with a shutdown flag so we can wait on the keep-alive thread
    // with a timeout while still reliably waking it up before shutting down
    // without risking a lost wakeup or blocking shutdown.
    absl::Mutex keep_alive_waiter_mutex_;
    bool keep_alive_shutdown_ ABSL_GUARDED_BY(keep_alive_waiter_mutex_) = false;
    SingleThreadExecutor keep_alive_thread_;
  };

  // RAII guard that tracks an active invocation of a FrameProcessor so
  // UnregisterFrameProcessor can wait for in-flight callbacks without holding
  // frame_processors_lock_ across callbacks.
  class ScopedFrameProcessor;

  ScopedFrameProcessor AcquireFrameProcessor(
      location::nearby::connections::V1Frame::FrameType frame_type)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_);
  void ReleaseFrameProcessor(
      location::nearby::connections::V1Frame::FrameType frame_type,
      const FrameProcessor* processor)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_);

  ExceptionOr<bool> HandleData(
      const std::string& endpoint_id, ClientProxy* client_proxy,
      std::shared_ptr<EndpointChannel> endpoint_channel)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);

  ExceptionOr<bool> HandleKeepAlive(
      std::shared_ptr<EndpointChannel> endpoint_channel,
      absl::Duration keep_alive_interval, absl::Duration keep_alive_timeout,
      EndpointState* endpoint_state);

  // Waits for a given endpoint EndpointChannelLoopRunnable() workers to
  // terminate.
  // Is called from RegisterEndpoint to avoid races; also called from
  // RemoveEndpoint as part of proper endpoint shutdown sequence.
  // @EndpointManagerThread
  void RemoveEndpointState(const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(*serial_executor_);

  void EndpointChannelLoopRunnable(
      const std::string& runnable_name, ClientProxy* client_proxy,
      const std::string& endpoint_id,
      absl::AnyInvocable<ExceptionOr<bool>(std::shared_ptr<EndpointChannel>)>
          handler) ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);

  // It should be noted that this method may be called multiple times (because
  // invoking this method closes the endpoint channel, which causes the
  // dedicated reader and KeepAlive threads to terminate, which in turn leads to
  // this method being called), but that's alright because the implementation of
  // this method is idempotent.
  // @EndpointManagerThread
  void RemoveEndpoint(ClientProxy* client, const std::string& endpoint_id,
                      bool notify, DisconnectionReason reason)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(*serial_executor_)
          ABSL_LOCKS_EXCLUDED(frame_processors_lock_);
  bool ApplySafeToDisconnect(const std::string& endpoint_id,
                             std::shared_ptr<EndpointChannel> endpoint_channel,
                             DisconnectionReason reason);
  void WaitForEndpointDisconnectionProcessing(ClientProxy* client,
                                              const std::string& service_id,
                                              const std::string& endpoint_id,
                                              DisconnectionReason reason)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_);
  void ProcessDisconnectionFrame(
      ClientProxy* client, const std::string& endpoint_id,
      std::shared_ptr<EndpointChannel> endpoint_channel,
      location::nearby::connections::OfflineFrame& frame)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_, mutex_);
  std::vector<std::shared_ptr<absl::Notification>>
  NotifyFrameProcessorsOnEndpointDisconnect(ClientProxy* client,
                                            const std::string& service_id,
                                            const std::string& endpoint_id,
                                            DisconnectionReason reason)
      ABSL_LOCKS_EXCLUDED(frame_processors_lock_);

  std::vector<std::string> SendTransferFrameBytes(
      const std::vector<std::string>& endpoint_ids,
      const std::string& payload_transfer_frame_bytes, std::int64_t payload_id,
      std::int64_t offset, const std::string& packet_type);

  // Executes all jobs sequentially, on a serial_executor_.
  void RunOnEndpointManagerThread(const std::string& name, Runnable runnable);

  ExceptionOr<OfflineFrame> TryDecryptFrame(
      const ByteArray& data, std::shared_ptr<EndpointChannel> endpoint_channel);
  EndpointChannelManager* channel_manager_;

  absl::Mutex frame_processors_lock_;
  absl::flat_hash_map<location::nearby::connections::V1Frame::FrameType,
                      FrameProcessor* absl_nonnull>
      frame_processors_ ABSL_GUARDED_BY(frame_processors_lock_);
  // Tracks the number of in-flight callbacks per `(FrameType, FrameProcessor*)`
  // so `UnregisterFrameProcessor` waits for active callbacks to finish before
  // returning without holding `frame_processors_lock_` across callbacks.
  absl::flat_hash_map<
      std::pair<location::nearby::connections::V1Frame::FrameType,
                const FrameProcessor*>,
      int>
      active_frame_processors_ ABSL_GUARDED_BY(frame_processors_lock_);

  // We keep track of all registered channel endpoints here.
  absl::flat_hash_map<std::string, std::unique_ptr<EndpointState>> endpoints_
      ABSL_GUARDED_BY(*serial_executor_);

  // Indicates whether the destructor has been called yet. If `is_shutdown_`
  // is true, assume any `ClientProxy` pointers are invalid, and should not
  // be used.
  //
  // The ordering of these objects is important: `serial_executor_` must be
  // destroyed before `is_shutdown_` because `serial_executor_` runs all
  // pending tasks during it's destruction, and the "discard-endpoints"
  // task checks `is_shutdown_` to prevent accessing an invalid `ClientProxy`
  // pointer.
  absl::Mutex mutex_;
  bool is_shutdown_ ABSL_GUARDED_BY(mutex_) = false;

  std::unique_ptr<SingleThreadExecutor> serial_executor_;
};

// Operator overloads when comparing FrameProcessor*.
bool operator==(const EndpointManager::FrameProcessor& lhs,
                const EndpointManager::FrameProcessor& rhs);
bool operator<(const EndpointManager::FrameProcessor& lhs,
               const EndpointManager::FrameProcessor& rhs);

}  // namespace connections
}  // namespace nearby

#endif  // CORE_INTERNAL_ENDPOINT_MANAGER_H_
