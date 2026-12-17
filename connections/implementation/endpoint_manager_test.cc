// Copyright 2021 Google LLC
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

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "testing/fuzzing/fuzztest.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/connection_options.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mock_endpoint_channel.h"
#include "connections/implementation/offline_frames.h"
#include "connections/listeners.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby::connections {
namespace {

using ::fuzztest::Filter;
using ::fuzztest::Map;
using ::fuzztest::String;
using ::location::nearby::connections::KeepAliveFrame;
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::PayloadTransferFrame;
using ::location::nearby::connections::V1Frame;
using ::location::nearby::proto::connections::DisconnectionReason;
using ::location::nearby::proto::connections::Medium;
using ::testing::_;
using ::testing::Eq;
using ::testing::MockFunction;
using ::testing::Return;
using ::testing::StrictMock;

class MockFrameProcessor : public EndpointManager::FrameProcessor {
 public:
  MOCK_METHOD(void, OnIncomingFrame,
              (OfflineFrame & offline_frame,
               const std::string& from_endpoint_id, ClientProxy* to_client,
               Medium current_medium),
              (override));

  MOCK_METHOD(void, OnEndpointDisconnect,
              (ClientProxy * client, const std::string& service_id,
               const std::string& endpoint_id,
               std::shared_ptr<absl::Notification> barrier,
               DisconnectionReason reason),
              (override));
};

class SetSafeToDisconnect {
 public:
  SetSafeToDisconnect(bool safe_to_disconnect,
                      std::int32_t safe_to_disconnect_version) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::
            kEnableSafeToDisconnect,
        safe_to_disconnect);
    NearbyFlags::GetInstance().OverrideInt64FlagValue(
        config_package_nearby::nearby_connections_feature::
            kSafeToDisconnectVersion,
        safe_to_disconnect_version);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::
            kFilterUnconfirmedEndpointFrames,
        false);
  }
};

class TestEndpointManager : public EndpointManager {
 public:
  TestEndpointManager(EndpointChannelManager* manager,
                      std::unique_ptr<SingleThreadExecutor> serial_executor)
      : EndpointManager(manager, std::move(serial_executor)) {}
};

// A real SingleThreadExecutor whose worker thread can be paused until a named
// task (such as "bring-down-endpoints" during ~EndpointManager) is posted.
class PausableSingleThreadExecutor final : public SingleThreadExecutor {
 public:
  ~PausableSingleThreadExecutor() override {
    Resume();
    SingleThreadExecutor::Shutdown();
  }

  void Shutdown() override {
    Resume();
    SingleThreadExecutor::Shutdown();
  }

  void Pause() {
    absl::Notification paused;
    if (Execute("pause", [&paused, this]() {
          paused.Notify();
          resume_.WaitForNotification();
        })) {
      paused.WaitForNotification();
    }
  }

  void ResumeOnTask(absl::string_view task_name) {
    absl::MutexLock lock(mutex_);
    resume_on_task_ = std::string(task_name);
  }

  using SingleThreadExecutor::Execute;
  bool Execute(const std::string& name, Runnable&& runnable) override {
    bool queued = SingleThreadExecutor::Execute(name, std::move(runnable));
    bool should_resume = false;
    {
      absl::MutexLock lock(mutex_);
      if (!resumed_ && !resume_on_task_.empty() && name == resume_on_task_) {
        resumed_ = true;
        resume_on_task_.clear();
        should_resume = true;
      }
    }
    if (should_resume) {
      resume_.Notify();
    }
    return queued;
  }

 private:
  void Resume() {
    bool should_resume = false;
    {
      absl::MutexLock lock(mutex_);
      if (!resumed_) {
        resumed_ = true;
        should_resume = true;
      }
    }
    if (should_resume) {
      resume_.Notify();
    }
  }

  absl::Mutex mutex_;
  bool resumed_ ABSL_GUARDED_BY(mutex_) = false;
  std::string resume_on_task_ ABSL_GUARDED_BY(mutex_);
  absl::Notification resume_;
};

class EndpointManagerTest : public ::testing::Test {
 protected:
  void RegisterEndpoint(std::unique_ptr<MockEndpointChannel> channel,
                        bool should_close = true) {
    auto done = std::make_shared<absl::Notification>();
    if (should_close) {
      ON_CALL(*channel, Close(_))
          .WillByDefault([done](DisconnectionReason reason) {
            if (!done->HasBeenNotified()) {
              done->Notify();
            }
          });
    }
    EXPECT_CALL(*channel, GetMedium()).WillRepeatedly(Return(Medium::BLE));
    EXPECT_CALL(*channel, GetLastReadTimestamp())
        .WillRepeatedly(Return(start_time_));
    EXPECT_CALL(*channel, GetLastWriteTimestamp())
        .WillRepeatedly(Return(start_time_));
    EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
    em_.RegisterEndpoint(client_.get(), endpoint_id_, info_,
                         connection_options_, std::move(channel), listener_,
                         connection_token_);
    if (should_close) {
      EXPECT_TRUE(
          done->WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
    }
  }

  std::unique_ptr<MockEndpointChannel> MakeBlockingMockChannel(
      absl::Notification& read_started, absl::Notification& channel_closed,
      absl::Notification* keep_alive_started = nullptr) {
    auto channel = std::make_unique<MockEndpointChannel>();
    EXPECT_CALL(*channel, GetMedium()).WillRepeatedly(Return(Medium::BLE));
    EXPECT_CALL(*channel, GetLastReadTimestamp())
        .WillRepeatedly(Return(start_time_));
    EXPECT_CALL(*channel, GetLastWriteTimestamp())
        .WillRepeatedly([start_time = start_time_, keep_alive_started]() {
          if (keep_alive_started != nullptr &&
              !keep_alive_started->HasBeenNotified()) {
            keep_alive_started->Notify();
          }
          return start_time;
        });
    EXPECT_CALL(*channel, Read())
        .WillOnce([&read_started, &channel_closed]() {
          read_started.Notify();
          channel_closed.WaitForNotification();
          return ExceptionOr<ByteArray>(Exception::kIo);
        })
        .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
    EXPECT_CALL(*channel, Write(_))
        .WillRepeatedly(Return(Exception{Exception::kSuccess}));
    EXPECT_CALL(*channel, Close(_))
        .WillRepeatedly([&channel_closed](DisconnectionReason /*reason*/) {
          if (!channel_closed.HasBeenNotified()) {
            channel_closed.Notify();
          }
        });
    return channel;
  }

  SetSafeToDisconnect set_safe_to_disconnect_{true, 5};
  std::unique_ptr<ClientProxy> client_ = std::make_unique<ClientProxy>();
  ConnectionOptions connection_options_{
      .keep_alive_interval_millis = 5000,
      .keep_alive_timeout_millis = 30000,
  };
  std::vector<std::unique_ptr<EndpointManager::FrameProcessor>> processors_;
  EndpointChannelManager ecm_;
  EndpointManager em_{&ecm_};
  std::string endpoint_id_ = "endpoint_id";
  ConnectionResponseInfo info_ = {
      .remote_endpoint_info = ByteArray{"info"},
      .authentication_token = "auth_token",
      .raw_authentication_token = ByteArray{"auth_token"},
      .is_incoming_connection = true,
  };
  struct MockConnectionListener {
    StrictMock<MockFunction<void(const std::string& endpoint_id,
                                 const ConnectionResponseInfo& info)>>
        initiated_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id)>> accepted_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id,
                                 const Status& status)>>
        rejected_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id)>>
        disconnected_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id,
                                 std::int32_t quality)>>
        bandwidth_changed_cb;
  } mock_listener_;
  ConnectionListener listener_{
      .initiated_cb = mock_listener_.initiated_cb.AsStdFunction(),
      .accepted_cb = mock_listener_.accepted_cb.AsStdFunction(),
      .rejected_cb = mock_listener_.rejected_cb.AsStdFunction(),
      .disconnected_cb = mock_listener_.disconnected_cb.AsStdFunction(),
      .bandwidth_changed_cb =
          mock_listener_.bandwidth_changed_cb.AsStdFunction(),
  };
  std::string connection_token_ = "conntokn";
  absl::Time start_time_{absl::Now()};
};

TEST_F(EndpointManagerTest, ConstructorDestructorWorks) { SUCCEED(); }

TEST_F(EndpointManagerTest, RegisterEndpointCallsOnConnectionInitiated) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, Read())
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Close(_)).Times(1);
  RegisterEndpoint(std::move(endpoint_channel));
}

TEST_F(EndpointManagerTest, UnregisterEndpointCallsOnDisconnected) {
  //  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  //  EXPECT_CALL(*endpoint_channel, Read())
  //      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  RegisterEndpoint(std::make_unique<MockEndpointChannel>());
  // NOTE: disconnect_cb is not called, because we did not reach fully connected
  // state. On top of that, UnregisterEndpoint is suppressing this notification.
  // (IMO, it should be called as long as any connection callback was called
  // before. (in this case initiated_cb is called)).
  // Test captures current protocol behavior.
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest,
       UnregisterEndpointCallsOnDisconnectedSafeToDisconnect) {
  RegisterEndpoint(std::make_unique<MockEndpointChannel>());
  // NOTE: disconnect_cb is not called, because we did not reach fully connected
  // state. On top of that, UnregisterEndpoint is suppressing this notification.
  // (IMO, it should be called as long as any connection callback was called
  // before. (in this case initiated_cb is called)).
  // Test captures current protocol behavior.
  client_->SetRemoteSafeToDisconnectVersion(endpoint_id_, 5);
  ecm_.UpdateSafeToDisconnectForEndpoint(endpoint_id_, true);
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest, RegisterFrameProcessorWorks) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto connect_request = std::make_unique<MockFrameProcessor>();
  ByteArray endpoint_info{"endpoint_name"};
  ConnectionInfo connection_info{
      "endpoint_id",
      endpoint_info,
      1234 /*nonce*/,
      false /*supports_5_ghz*/,
      "" /*bssid*/,
      2412 /*ap_frequency*/,
      std::vector<Medium>{Medium::BLE} /*supported_mediums*/,
      0 /*keep_alive_interval_millis*/,
      0 /*keep_alive_timeout_millis*/};

  std::string read_data =
      parser::ForConnectionRequestConnections({}, connection_info);
  EXPECT_CALL(*connect_request, OnIncomingFrame);
  EXPECT_CALL(*connect_request, OnEndpointDisconnect);
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  // Register frame processor, then register endpoint.
  // Endpoint will read one frame, then fail to read more and terminate.
  // On disconnection, it will notify frame processor and we verify that.
  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                             connect_request.get());
  processors_.emplace_back(std::move(connect_request));
  RegisterEndpoint(std::move(endpoint_channel));
}

TEST_F(EndpointManagerTest, UnregisterFrameProcessorWorks) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, Read())
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));

  // We should not receive any notifications to frame processor.
  auto connect_request = std::make_unique<StrictMock<MockFrameProcessor>>();

  // Register frame processor and immediately unregister it.
  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                             connect_request.get());
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                               connect_request.get());

  processors_.emplace_back(std::move(connect_request));
  // Endpoint will not send OnDisconnect notification to frame processor.
  RegisterEndpoint(std::move(endpoint_channel), false);
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest, SendControlMessageAndPayloadAckWorks) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  absl::Mutex close_mutex;
  bool closed = false;
  PayloadTransferFrame::PayloadHeader header;
  PayloadTransferFrame::ControlMessage control;
  header.set_id(12345);
  header.set_type(PayloadTransferFrame::PayloadHeader::BYTES);
  header.set_total_size(1024);
  control.set_offset(150);
  control.set_event(PayloadTransferFrame::ControlMessage::PAYLOAD_CANCELED);

  ON_CALL(*endpoint_channel, Read())
      .WillByDefault([&, channel = endpoint_channel.get()]() {
        absl::MutexLock lock(close_mutex);
        if (closed) return ExceptionOr<ByteArray>(Exception::kIo);
        LOG(INFO) << "Simulate read delay: wait";
        absl::SleepFor(absl::Milliseconds(100));
        LOG(INFO) << "Simulate read delay: done";
        if (closed) return ExceptionOr<ByteArray>(Exception::kIo);
        return ExceptionOr<ByteArray>(ByteArray{});
      });
  ON_CALL(*endpoint_channel, Close(_))
      .WillByDefault(
          [&, channel = endpoint_channel.get()](DisconnectionReason reason) {
            absl::MutexLock lock(close_mutex);
            closed = true;
            LOG(INFO) << "Channel closed";
          });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));

  RegisterEndpoint(std::move(endpoint_channel), false);
  auto failed_ids_1 =
      em_.SendControlMessage(header, control, std::vector{endpoint_id_});
  EXPECT_EQ(failed_ids_1, std::vector<std::string>{});
  auto failed_ids_2 =
      em_.SendPayloadAck(header.id(), std::vector<std::string>{endpoint_id_});
  EXPECT_EQ(failed_ids_2, std::vector<std::string>{});
  LOG(INFO) << "Will unregister endpoint now";
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
  LOG(INFO) << "Will call destructors now";
}

TEST_F(EndpointManagerTest, SingleReadOnReadError) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(
          Return(ExceptionOr<ByteArray>(Exception::kInvalidProtocolBuffer)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_)).Times(1);
  RegisterEndpoint(std::move(endpoint_channel));
}

TEST_F(EndpointManagerTest, ReadInvalidUnencryptedPayloadIgnoresFrame) {
  // 1. EndpointChannel is unencrypted.
  // 2. EndpointManager receives an invalid unencrypted frame.
  // 3. EndpointManager calls EndpointChannel::TryDecrypt(), which keeps failing
  // because the channel is not encrypted.
  // 4. Invalid frame is ignored. No bad side effects.
  absl::Notification latch;
  const ByteArray payload("not a valid frame");
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(payload)))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, TryDecrypt(Eq(payload)))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kFailed)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillOnce([&](DisconnectionReason reason) { latch.Notify(); });
  RegisterEndpoint(std::move(endpoint_channel), false);
  latch.WaitForNotification();
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

class EndpointManagerFuzzTest
    : public fuzztest::PerIterationFixtureAdapter<EndpointManagerTest> {
 public:
  void ReadInvalidEncryptedPayloadIgnoresFrame(const ByteArray payload) {
    // 1. EndpointChannel is unencrypted.
    // 2. EndpointManager receives an invalid encrypted frame.
    // 3. EndpointManager calls EndpointChannel::TryDecrypt(), decryption fails
    // too.
    // 4. Invalid frame is ignored. No bad side effects.
    auto endpoint_channel = std::make_unique<MockEndpointChannel>();
    EXPECT_CALL(*endpoint_channel, Read())
        .WillOnce(Return(ExceptionOr<ByteArray>(payload)))
        .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
    EXPECT_CALL(*endpoint_channel, TryDecrypt(Eq(payload)))
        .WillOnce(Return(ExceptionOr<ByteArray>(Exception::kFailed)))
        .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kExecution)));
    // Only write once when disconnecting
    EXPECT_CALL(*endpoint_channel, Write(_)).Times(1);
    RegisterEndpoint(std::move(endpoint_channel));
  }

  void ReadInvalidPayloadFromEncryptedChannelIgnoresFrame(ByteArray payload) {
    // 1. EndpointChannel is encrypted.
    // 2. EndpointManager receives an invalid encrypted frame.
    // 3. No calls to TryDecrypt.
    auto endpoint_channel = std::make_unique<MockEndpointChannel>();
    EXPECT_CALL(*endpoint_channel, Read())
        .WillOnce(Return(ExceptionOr<ByteArray>(payload)))
        .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
    EXPECT_CALL(*endpoint_channel, IsEncrypted()).WillRepeatedly(Return(true));
    EXPECT_CALL(*endpoint_channel, TryDecrypt(Eq(payload))).Times(0);
    // Only write once when disconnecting
    EXPECT_CALL(*endpoint_channel, Write(_)).Times(1);
    RegisterEndpoint(std::move(endpoint_channel));
  }
};

auto InvalidPayloadDomain() {
  return Filter(
      [](ByteArray payload) {
        return !parser::FromBytes(payload.AsStringView()).ok();
      },
      Map([](std::string payloadString) { return ByteArray(payloadString); },
          String()));
}

FUZZ_TEST_F(EndpointManagerFuzzTest, ReadInvalidEncryptedPayloadIgnoresFrame)
    .WithDomains(InvalidPayloadDomain());

FUZZ_TEST_F(EndpointManagerFuzzTest,
            ReadInvalidPayloadFromEncryptedChannelIgnoresFrame)
    .WithDomains(InvalidPayloadDomain());

TEST_F(EndpointManagerTest, TryDecrypt) {
  // 1. EndpointChannel is unencrypted.
  // 2. EndpointManager receives a valid encrypted frame alas it's interpreted
  // as unencrypted at first.
  // 3. EndpointManager calls EndpointChannel::TryDecrypt(), decryption works.
  // 4. Frame is processed.
  const ByteArray payload("valid encrypted frame");
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto connect_request = std::make_unique<MockFrameProcessor>();
  ByteArray endpoint_info{"endpoint_name"};
  ConnectionInfo connection_info{
      "endpoint_id",
      endpoint_info,
      1234 /*nonce*/,
      false /*supports_5_ghz*/,
      "" /*bssid*/,
      2412 /*ap_frequency*/,
      std::vector<Medium>{Medium::BLE} /*supported_mediums*/,
      0 /*keep_alive_interval_millis*/,
      0 /*keep_alive_timeout_millis*/};
  std::string decrypted_data =
      parser::ForConnectionRequestConnections({}, connection_info);
  EXPECT_CALL(*connect_request, OnIncomingFrame);
  EXPECT_CALL(*connect_request, OnEndpointDisconnect);
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(payload)))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, TryDecrypt(Eq(payload)))
      .WillOnce(Return(ExceptionOr<ByteArray>(Exception::kFailed)))
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(decrypted_data))));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                             connect_request.get());
  processors_.emplace_back(std::move(connect_request));
  RegisterEndpoint(std::move(endpoint_channel));
}

TEST_F(EndpointManagerTest,
       FilterUnconfirmedFrames_DiscardsPayloadBeforeConfirmation) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kFilterUnconfirmedEndpointFrames,
      true);
  PayloadTransferFrame::PayloadHeader header;
  header.set_id(12345);
  header.set_type(PayloadTransferFrame::PayloadHeader::BYTES);
  header.set_total_size(1024);
  PayloadTransferFrame::PayloadChunk chunk;
  chunk.set_body("payload data");
  chunk.set_offset(150);
  chunk.set_flags(1);
  std::string payload_bytes = parser::ForDataPayloadTransfer(header, chunk);
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto payload_processor = std::make_unique<MockFrameProcessor>();
  EXPECT_CALL(*payload_processor, OnIncomingFrame).Times(0);
  EXPECT_CALL(*payload_processor, OnEndpointDisconnect);
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(payload_bytes))))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  em_.RegisterFrameProcessor(V1Frame::PAYLOAD_TRANSFER,
                             payload_processor.get());
  processors_.emplace_back(std::move(payload_processor));
  RegisterEndpoint(std::move(endpoint_channel));
}

TEST_F(EndpointManagerTest,
       FilterUnconfirmedFrames_AllowsPayloadAfterConfirmation) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kFilterUnconfirmedEndpointFrames,
      true);
  PayloadTransferFrame::PayloadHeader header;
  header.set_id(12345);
  header.set_type(PayloadTransferFrame::PayloadHeader::BYTES);
  header.set_total_size(1024);
  PayloadTransferFrame::PayloadChunk chunk;
  chunk.set_body("payload data");
  chunk.set_offset(150);
  chunk.set_flags(1);
  std::string payload_bytes = parser::ForDataPayloadTransfer(header, chunk);
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto payload_processor = std::make_unique<MockFrameProcessor>();
  EXPECT_CALL(mock_listener_.accepted_cb, Call).Times(1);
  EXPECT_CALL(*payload_processor, OnIncomingFrame).Times(1);
  EXPECT_CALL(*payload_processor, OnEndpointDisconnect);
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce([this, payload_bytes]() {
        client_->OnConnectionAccepted(endpoint_id_);
        return ExceptionOr<ByteArray>(ByteArray(payload_bytes));
      })
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  em_.RegisterFrameProcessor(V1Frame::PAYLOAD_TRANSFER,
                             payload_processor.get());
  processors_.emplace_back(std::move(payload_processor));
  RegisterEndpoint(std::move(endpoint_channel));
}

// Regression test for b/278729669.
//
// During the destruction of NearbyConnections, Core (which owns ClientProxy)
// is destructed before ServiceController (which owns EndpointManager), which
// means any pending tasks on the EndpointManager than use ClientProxy will
// be using garbage memory, and cause crashes. This test enforces the fix.
TEST_F(EndpointManagerTest, DisconnectEndpointDuringDestruction) {
  // Pause the serial executor so `DiscardEndpoint`'s queued task remains
  // pending until `~EndpointManager()` sets `is_shutdown_` and posts
  // `"bring-down-endpoints"`.
  auto serial_executor = std::make_unique<PausableSingleThreadExecutor>();
  PausableSingleThreadExecutor* pausable_executor = serial_executor.get();
  std::unique_ptr<EndpointManager> endpoint_manager =
      std::make_unique<TestEndpointManager>(&ecm_, std::move(serial_executor));

  pausable_executor->Pause();
  endpoint_manager->DiscardEndpoint(client_.get(), endpoint_id_,
                                    DisconnectionReason::IO_ERROR);

  // Simulate Core destruction of ClientProxy by destroying `client_`.
  client_.reset();

  // Simulate ServiceController destruction of EndpointManager by destroying
  // `endpoint_manager`, resuming the executor once `~EndpointManager()` posts
  // "bring-down-endpoints" so the queued "discard-endpoint" task runs during
  // destruction with a destroyed ClientProxy.
  //
  // Expect no crash when "discard-endpoint" is executed during the destruction.
  pausable_executor->ResumeOnTask("bring-down-endpoints");
  endpoint_manager.reset();
}

TEST_F(EndpointManagerTest, ProcessDisconnectionFrameDuringDestruction) {
  // Pause the serial executor after registration so "safe-to-disconnect" is
  // queued before `EndpointManager` is destructed and runs during destruction.
  auto serial_executor = std::make_unique<PausableSingleThreadExecutor>();
  PausableSingleThreadExecutor* pausable_executor = serial_executor.get();
  std::unique_ptr<EndpointManager> endpoint_manager =
      std::make_unique<TestEndpointManager>(&ecm_, std::move(serial_executor));

  absl::Notification read_latch;
  absl::Notification write_latch;
  absl::Notification read_exit_latch;
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, GetType()).WillRepeatedly(Return(""));
  EXPECT_CALL(*endpoint_channel, GetMedium())
      .WillRepeatedly(Return(Medium::BLE));
  EXPECT_CALL(*endpoint_channel, GetLastReadTimestamp())
      .WillRepeatedly(Return(start_time_));
  EXPECT_CALL(*endpoint_channel, GetLastWriteTimestamp())
      .WillRepeatedly(Return(start_time_));
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce([&read_latch]() {
        read_latch.WaitForNotification();
        return ExceptionOr<ByteArray>(ByteArray(
            parser::ForDisconnection(/*request_safe_to_disconnect=*/true,
                                     /*ack_safe_to_disconnect=*/false)));
      })
      .WillRepeatedly([&read_exit_latch]() {
        if (!read_exit_latch.HasBeenNotified()) {
          read_exit_latch.Notify();
        }
        return ExceptionOr<ByteArray>(Exception::kIo);
      });
  std::string disconnection_ack =
      parser::ForDisconnection(/*request_safe_to_disconnect=*/true,
                               /*ack_safe_to_disconnect=*/true);
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(
          [&write_latch, disconnection_ack](absl::string_view data) {
            if (data == disconnection_ack) {
              if (!write_latch.HasBeenNotified()) {
                write_latch.Notify();
              }
              return Exception{Exception::kSuccess};
            }
            return Exception{Exception::kIo};
          });
  EXPECT_CALL(*endpoint_channel, Close(_)).WillRepeatedly(Return());

  SetSafeToDisconnect set_safe_to_disconnect_{true, 5};

  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
  endpoint_manager->RegisterEndpoint(
      client_.get(), endpoint_id_, info_, connection_options_,
      std::move(endpoint_channel), listener_, connection_token_);

  client_->SetRemoteSafeToDisconnectVersion(endpoint_id_, 5);
  ecm_.UpdateSafeToDisconnectForEndpoint(endpoint_id_, true);

  // Pause the serial executor so when ProcessDisconnectionFrame runs on the
  // reader thread and posts "safe-to-disconnect", the task stays queued.
  pausable_executor->Pause();
  read_latch.Notify();

  // Wait until ProcessDisconnectionFrame has processed the DISCONNECTION frame,
  // posted "safe-to-disconnect" to serial_executor, and written the ACK.
  EXPECT_TRUE(
      write_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(
      read_exit_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  absl::SleepFor(absl::Milliseconds(100));

  // Simulate Core destruction of ClientProxy by destroying `client_`.
  client_.reset();

  // Simulate ServiceController destruction of EndpointManager by destroying
  // `endpoint_manager`, resuming the executor once `~EndpointManager()` posts
  // "bring-down-endpoints" so the queued "safe-to-disconnect" task runs during
  // destruction with a destroyed ClientProxy.
  //
  // Expect no crash when "safe-to-disconnect" is executed during the
  // destruction.
  pausable_executor->ResumeOnTask("bring-down-endpoints");
  endpoint_manager.reset();
}

TEST_F(EndpointManagerTest,
       RemoveEndpointCancelsEndpointBeforeNotifyingFrameProcessors) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, Read())
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));

  auto frame_processor = std::make_unique<MockFrameProcessor>();
  bool cancelled_when_notified = false;
  EXPECT_CALL(*frame_processor, OnEndpointDisconnect)
      .WillOnce([&cancelled_when_notified](
                    ClientProxy* client, const std::string& /*service_id*/,
                    const std::string& endpoint_id,
                    std::shared_ptr<absl::Notification> barrier,
                    DisconnectionReason /*reason*/) {
        cancelled_when_notified =
            client->GetCancellationFlag(endpoint_id)->Cancelled();
        barrier->Notify();
      });

  em_.RegisterFrameProcessor(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION,
                             frame_processor.get());
  processors_.emplace_back(std::move(frame_processor));

  RegisterEndpoint(std::move(endpoint_channel), /*should_close=*/false);
  client_->AddCancellationFlag(endpoint_id_);
  ASSERT_FALSE(client_->GetCancellationFlag(endpoint_id_)->Cancelled());

  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
  EXPECT_TRUE(cancelled_when_notified);
}

std::string MakeConnectionRequestFrameBytes() {
  ByteArray endpoint_info{"endpoint_name"};
  ConnectionInfo connection_info{
      "endpoint_id",
      endpoint_info,
      1234 /*nonce*/,
      false /*supports_5_ghz*/,
      "" /*bssid*/,
      2412 /*ap_frequency*/,
      std::vector<Medium>{Medium::BLE} /*supported_mediums*/,
      0 /*keep_alive_interval_millis*/,
      0 /*keep_alive_timeout_millis*/};
  return parser::ForConnectionRequestConnections({}, connection_info);
}

TEST_F(EndpointManagerTest, ReRegisterFrameProcessorAfterUnregisterWorks) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor1 = std::make_unique<StrictMock<MockFrameProcessor>>();
  auto processor2 = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification incoming_done;
  absl::Notification disconnect_done;
  EXPECT_CALL(*processor2, OnIncomingFrame)
      .WillOnce([&incoming_done](OfflineFrame& /*offline_frame*/,
                                 const std::string& /*from_endpoint_id*/,
                                 ClientProxy* /*to_client*/,
                                 Medium /*current_medium*/) {
        incoming_done.Notify();
      });
  EXPECT_CALL(*processor2, OnEndpointDisconnect)
      .WillOnce([&disconnect_done](ClientProxy* /*client*/,
                                   const std::string& /*service_id*/,
                                   const std::string& /*endpoint_id*/,
                                   std::shared_ptr<absl::Notification> barrier,
                                   DisconnectionReason /*reason*/) {
        barrier->Notify();
        disconnect_done.Notify();
      });
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor2.get());
  processors_.emplace_back(std::move(processor1));
  processors_.emplace_back(std::move(processor2));

  RegisterEndpoint(std::move(endpoint_channel));
  EXPECT_TRUE(incoming_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(disconnect_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest, RegisterFrameProcessorReplacesExistingProcessor) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor1 = std::make_unique<StrictMock<MockFrameProcessor>>();
  auto processor2 = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification incoming_done;
  absl::Notification disconnect_done;
  EXPECT_CALL(*processor2, OnIncomingFrame)
      .WillOnce([&incoming_done](OfflineFrame& /*offline_frame*/,
                                 const std::string& /*from_endpoint_id*/,
                                 ClientProxy* /*to_client*/,
                                 Medium /*current_medium*/) {
        incoming_done.Notify();
      });
  EXPECT_CALL(*processor2, OnEndpointDisconnect)
      .WillOnce([&disconnect_done](ClientProxy* /*client*/,
                                   const std::string& /*service_id*/,
                                   const std::string& /*endpoint_id*/,
                                   std::shared_ptr<absl::Notification> barrier,
                                   DisconnectionReason /*reason*/) {
        barrier->Notify();
        disconnect_done.Notify();
      });
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor2.get());
  // Unregistering the previously replaced processor must not remove processor2.
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  processors_.emplace_back(std::move(processor1));
  processors_.emplace_back(std::move(processor2));

  RegisterEndpoint(std::move(endpoint_channel));
  EXPECT_TRUE(incoming_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(disconnect_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest, UnregisterNullFrameProcessorIsNoOp) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification incoming_done;
  absl::Notification disconnect_done;
  EXPECT_CALL(*processor, OnIncomingFrame)
      .WillOnce([&incoming_done](OfflineFrame& /*offline_frame*/,
                                 const std::string& /*from_endpoint_id*/,
                                 ClientProxy* /*to_client*/,
                                 Medium /*current_medium*/) {
        incoming_done.Notify();
      });
  EXPECT_CALL(*processor, OnEndpointDisconnect)
      .WillOnce([&disconnect_done](ClientProxy* /*client*/,
                                   const std::string& /*service_id*/,
                                   const std::string& /*endpoint_id*/,
                                   std::shared_ptr<absl::Notification> barrier,
                                   DisconnectionReason /*reason*/) {
        barrier->Notify();
        disconnect_done.Notify();
      });
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, nullptr);
  processors_.emplace_back(std::move(processor));

  RegisterEndpoint(std::move(endpoint_channel));
  EXPECT_TRUE(incoming_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(disconnect_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest,
       UnregisterFrameProcessorWaitsForInFlightOnIncomingFrame) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification entered_callback;
  absl::Notification allow_return;
  absl::Notification unregistered;
  absl::Notification channel_closed;

  EXPECT_CALL(*processor, OnIncomingFrame)
      .WillOnce([&](OfflineFrame& /*offline_frame*/,
                    const std::string& /*from_endpoint_id*/,
                    ClientProxy* /*to_client*/, Medium /*current_medium*/) {
        entered_callback.Notify();
        allow_return.WaitForNotification();
      });
  EXPECT_CALL(*processor, OnEndpointDisconnect).Times(0);
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly([&channel_closed]() {
        channel_closed.WaitForNotification();
        return ExceptionOr<ByteArray>(Exception::kIo);
      });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillRepeatedly([&channel_closed](DisconnectionReason /*reason*/) {
        if (!channel_closed.HasBeenNotified()) {
          channel_closed.Notify();
        }
      });

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
  RegisterEndpoint(std::move(endpoint_channel), /*should_close=*/false);
  absl::Cleanup cleanup = [&]() {
    if (!allow_return.HasBeenNotified()) allow_return.Notify();
    if (!channel_closed.HasBeenNotified()) channel_closed.Notify();
    em_.UnregisterEndpoint(client_.get(), endpoint_id_);
    if (processor != nullptr) {
      em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                                   processor.get());
    }
  };

  ASSERT_TRUE(
      entered_callback.WaitForNotificationWithTimeout(absl::Seconds(5)));

  SingleThreadExecutor unregister_executor;
  unregister_executor.Execute([this, processor_ptr = processor.get(),
                               &unregistered]() {
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor_ptr);
    unregistered.Notify();
  });

  EXPECT_FALSE(
      unregistered.WaitForNotificationWithTimeout(absl::Milliseconds(50)));

  allow_return.Notify();
  EXPECT_TRUE(unregistered.WaitForNotificationWithTimeout(absl::Seconds(5)));
  unregister_executor.Shutdown();

  // Destroying the processor immediately after UnregisterFrameProcessor returns
  // must be safe while the endpoint is still active.
  processor.reset();
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
  std::move(cleanup).Cancel();
}

TEST_F(EndpointManagerTest,
       UnregisterFrameProcessorWaitsForInFlightCallbackAfterReplacement) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor1 = std::make_unique<MockFrameProcessor>();
  auto processor2 = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification entered_p1;
  absl::Notification allow_p1_return;
  absl::Notification p1_unregistered;
  absl::Notification allow_second_frame;
  absl::Notification p2_received;
  absl::Notification channel_closed;

  EXPECT_CALL(*processor1, OnIncomingFrame)
      .WillOnce([&](OfflineFrame& /*offline_frame*/,
                    const std::string& /*from_endpoint_id*/,
                    ClientProxy* /*to_client*/, Medium /*current_medium*/) {
        entered_p1.Notify();
        allow_p1_return.WaitForNotification();
      });
  EXPECT_CALL(*processor1, OnEndpointDisconnect).Times(0);
  EXPECT_CALL(*processor2, OnIncomingFrame)
      .WillOnce(
          [&p2_received](OfflineFrame& /*offline_frame*/,
                         const std::string& /*from_endpoint_id*/,
                         ClientProxy* /*to_client*/,
                         Medium /*current_medium*/) { p2_received.Notify(); });
  EXPECT_CALL(*processor2, OnEndpointDisconnect)
      .WillOnce([](ClientProxy* /*client*/, const std::string& /*service_id*/,
                   const std::string& /*endpoint_id*/,
                   std::shared_ptr<absl::Notification> barrier,
                   DisconnectionReason /*reason*/) { barrier->Notify(); });
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillOnce([&allow_second_frame, read_data]() {
        allow_second_frame.WaitForNotification();
        return ExceptionOr<ByteArray>(ByteArray(read_data));
      })
      .WillRepeatedly([&channel_closed]() {
        channel_closed.WaitForNotification();
        return ExceptionOr<ByteArray>(Exception::kIo);
      });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillRepeatedly([&channel_closed](DisconnectionReason /*reason*/) {
        if (!channel_closed.HasBeenNotified()) {
          channel_closed.Notify();
        }
      });

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  RegisterEndpoint(std::move(endpoint_channel), /*should_close=*/false);
  absl::Cleanup cleanup = [&]() {
    if (!allow_p1_return.HasBeenNotified()) allow_p1_return.Notify();
    if (!allow_second_frame.HasBeenNotified()) allow_second_frame.Notify();
    if (!channel_closed.HasBeenNotified()) channel_closed.Notify();
    em_.UnregisterEndpoint(client_.get(), endpoint_id_);
    if (processor1 != nullptr) {
      em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                                   processor1.get());
    }
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor2.get());
  };

  ASSERT_TRUE(entered_p1.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Replacing processor1 while its callback is in flight must not block.
  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor2.get());

  // Unregistering the replaced processor1 must still wait for its in-flight
  // callback to finish before returning.
  SingleThreadExecutor unregister_executor;
  unregister_executor.Execute([this, processor1_ptr = processor1.get(),
                               &p1_unregistered]() {
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1_ptr);
    p1_unregistered.Notify();
  });

  EXPECT_FALSE(
      p1_unregistered.WaitForNotificationWithTimeout(absl::Milliseconds(50)));

  allow_p1_return.Notify();
  EXPECT_TRUE(p1_unregistered.WaitForNotificationWithTimeout(absl::Seconds(5)));
  unregister_executor.Shutdown();
  processor1.reset();

  allow_second_frame.Notify();
  EXPECT_TRUE(p2_received.WaitForNotificationWithTimeout(absl::Seconds(5)));

  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor2.get());
  std::move(cleanup).Cancel();
}

TEST_F(EndpointManagerTest,
       UnregisterFrameProcessorWaitsForInFlightOnEndpointDisconnect) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor = std::make_unique<MockFrameProcessor>();

  absl::Notification entered_disconnect;
  absl::Notification allow_return;
  absl::Notification unregistered;
  absl::Notification disconnect_done;
  absl::Notification channel_closed;

  EXPECT_CALL(*processor, OnEndpointDisconnect)
      .WillOnce([&](ClientProxy* /*client*/, const std::string& /*service_id*/,
                    const std::string& /*endpoint_id*/,
                    std::shared_ptr<absl::Notification> barrier,
                    DisconnectionReason /*reason*/) {
        entered_disconnect.Notify();
        allow_return.WaitForNotification();
        barrier->Notify();
      });
  EXPECT_CALL(*endpoint_channel, Read()).WillRepeatedly([&channel_closed]() {
    channel_closed.WaitForNotification();
    return ExceptionOr<ByteArray>(Exception::kIo);
  });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillRepeatedly([&channel_closed](DisconnectionReason /*reason*/) {
        if (!channel_closed.HasBeenNotified()) {
          channel_closed.Notify();
        }
      });

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
  RegisterEndpoint(std::move(endpoint_channel), /*should_close=*/false);

  SingleThreadExecutor disconnect_executor;
  disconnect_executor.Execute([this, &disconnect_done]() {
    em_.UnregisterEndpoint(client_.get(), endpoint_id_);
    disconnect_done.Notify();
  });
  absl::Cleanup cleanup = [&]() {
    if (!allow_return.HasBeenNotified()) allow_return.Notify();
    if (!channel_closed.HasBeenNotified()) channel_closed.Notify();
    disconnect_executor.Shutdown();
    if (processor != nullptr) {
      em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST,
                                   processor.get());
    }
  };

  ASSERT_TRUE(
      entered_disconnect.WaitForNotificationWithTimeout(absl::Seconds(5)));

  SingleThreadExecutor unregister_executor;
  unregister_executor.Execute([this, processor_ptr = processor.get(),
                               &unregistered]() {
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor_ptr);
    unregistered.Notify();
  });

  EXPECT_FALSE(
      unregistered.WaitForNotificationWithTimeout(absl::Milliseconds(50)));

  allow_return.Notify();
  EXPECT_TRUE(unregistered.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(disconnect_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  unregister_executor.Shutdown();
  disconnect_executor.Shutdown();
  processor.reset();
  std::move(cleanup).Cancel();
}

TEST_F(EndpointManagerTest,
       ReentrantRegisterFrameProcessorFromCallbacksDoesNotDeadlock) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto processor1 = std::make_unique<MockFrameProcessor>();
  auto processor2 = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification incoming_done;
  absl::Notification disconnect_done;
  absl::Notification channel_closed;

  EXPECT_CALL(*processor1, OnIncomingFrame)
      .WillOnce([this, p1 = processor1.get(), p2 = processor2.get(),
                 &incoming_done](OfflineFrame& /*offline_frame*/,
                                 const std::string& /*from_endpoint_id*/,
                                 ClientProxy* /*to_client*/,
                                 Medium /*current_medium*/) {
        em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, p1);
        em_.RegisterFrameProcessor(V1Frame::CONNECTION_RESPONSE, p2);
        incoming_done.Notify();
      });
  EXPECT_CALL(*processor1, OnEndpointDisconnect)
      .WillOnce([this, p2 = processor2.get(), &disconnect_done](
                    ClientProxy* /*client*/, const std::string& /*service_id*/,
                    const std::string& /*endpoint_id*/,
                    std::shared_ptr<absl::Notification> barrier,
                    DisconnectionReason /*reason*/) {
        em_.RegisterFrameProcessor(V1Frame::PAYLOAD_TRANSFER, p2);
        em_.UnregisterFrameProcessor(V1Frame::PAYLOAD_TRANSFER, p2);
        barrier->Notify();
        disconnect_done.Notify();
      });
  EXPECT_CALL(*processor2, OnEndpointDisconnect)
      .WillRepeatedly(
          [](ClientProxy* /*client*/, const std::string& /*service_id*/,
             const std::string& /*endpoint_id*/,
             std::shared_ptr<absl::Notification> barrier,
             DisconnectionReason /*reason*/) { barrier->Notify(); });
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly([&channel_closed]() {
        channel_closed.WaitForNotification();
        return ExceptionOr<ByteArray>(Exception::kIo);
      });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillRepeatedly([&channel_closed](DisconnectionReason /*reason*/) {
        if (!channel_closed.HasBeenNotified()) {
          channel_closed.Notify();
        }
      });

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  RegisterEndpoint(std::move(endpoint_channel), /*should_close=*/false);
  absl::Cleanup cleanup = [&]() {
    if (!channel_closed.HasBeenNotified()) channel_closed.Notify();
    em_.UnregisterEndpoint(client_.get(), endpoint_id_);
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_RESPONSE,
                                 processor2.get());
  };

  ASSERT_TRUE(incoming_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
  EXPECT_TRUE(disconnect_done.WaitForNotificationWithTimeout(absl::Seconds(5)));

  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor1.get());
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_RESPONSE, processor2.get());
  std::move(cleanup).Cancel();
}

TEST_F(EndpointManagerTest, ConcurrentOnIncomingFrameSameTypeRunsInParallel) {
  auto channel1 = std::make_unique<MockEndpointChannel>();
  auto channel2 = std::make_unique<MockEndpointChannel>();
  auto processor = std::make_unique<MockFrameProcessor>();
  std::string read_data = MakeConnectionRequestFrameBytes();

  absl::Notification ep1_entered;
  absl::Notification ep2_entered;
  absl::Notification channel1_closed;
  absl::Notification channel2_closed;

  EXPECT_CALL(*processor, OnIncomingFrame)
      .Times(2)
      .WillRepeatedly([&](OfflineFrame& /*offline_frame*/,
                          const std::string& from_endpoint_id,
                          ClientProxy* /*to_client*/,
                          Medium /*current_medium*/) {
        if (from_endpoint_id == "endpoint_1") {
          ep1_entered.Notify();
          EXPECT_TRUE(
              ep2_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
        } else {
          ep2_entered.Notify();
          EXPECT_TRUE(
              ep1_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
        }
      });
  EXPECT_CALL(*processor, OnEndpointDisconnect)
      .WillRepeatedly(
          [](ClientProxy* /*client*/, const std::string& /*service_id*/,
             const std::string& /*endpoint_id*/,
             std::shared_ptr<absl::Notification> barrier,
             DisconnectionReason /*reason*/) { barrier->Notify(); });

  for (MockEndpointChannel* channel : {channel1.get(), channel2.get()}) {
    EXPECT_CALL(*channel, GetMedium()).WillRepeatedly(Return(Medium::BLE));
    EXPECT_CALL(*channel, GetLastReadTimestamp())
        .WillRepeatedly(Return(start_time_));
    EXPECT_CALL(*channel, GetLastWriteTimestamp())
        .WillRepeatedly(Return(start_time_));
    EXPECT_CALL(*channel, Write(_))
        .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  }
  EXPECT_CALL(*channel1, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly([&channel1_closed]() {
        channel1_closed.WaitForNotification();
        return ExceptionOr<ByteArray>(Exception::kIo);
      });
  EXPECT_CALL(*channel1, Close(_))
      .WillRepeatedly([&channel1_closed](DisconnectionReason /*reason*/) {
        if (!channel1_closed.HasBeenNotified()) {
          channel1_closed.Notify();
        }
      });
  EXPECT_CALL(*channel2, Read())
      .WillOnce(Return(ExceptionOr<ByteArray>(ByteArray(read_data))))
      .WillRepeatedly([&channel2_closed]() {
        channel2_closed.WaitForNotification();
        return ExceptionOr<ByteArray>(Exception::kIo);
      });
  EXPECT_CALL(*channel2, Close(_))
      .WillRepeatedly([&channel2_closed](DisconnectionReason /*reason*/) {
        if (!channel2_closed.HasBeenNotified()) {
          channel2_closed.Notify();
        }
      });
  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(2);

  em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
  em_.RegisterEndpoint(client_.get(), "endpoint_1", info_, connection_options_,
                       std::move(channel1), listener_, connection_token_);
  em_.RegisterEndpoint(client_.get(), "endpoint_2", info_, connection_options_,
                       std::move(channel2), listener_, connection_token_);

  EXPECT_TRUE(ep1_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(ep2_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));

  em_.UnregisterEndpoint(client_.get(), "endpoint_1");
  em_.UnregisterEndpoint(client_.get(), "endpoint_2");
  em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
}

TEST_F(EndpointManagerTest,
       ConcurrentFrameProcessorLifecycleAndIncomingFrames) {
  class CountingFrameProcessor : public EndpointManager::FrameProcessor {
   public:
    explicit CountingFrameProcessor(absl::Notification* first_frame = nullptr)
        : first_frame_(first_frame) {}

    void OnIncomingFrame(OfflineFrame& /*offline_frame*/,
                         const std::string& /*from_endpoint_id*/,
                         ClientProxy* /*to_client*/,
                         Medium /*current_medium*/) override {
      if (incoming_count_.fetch_add(1, std::memory_order_relaxed) == 0 &&
          first_frame_ != nullptr) {
        first_frame_->Notify();
      }
    }

    void OnEndpointDisconnect(ClientProxy* /*client*/,
                              const std::string& /*service_id*/,
                              const std::string& /*endpoint_id*/,
                              std::shared_ptr<absl::Notification> barrier,
                              DisconnectionReason /*reason*/) override {
      barrier->Notify();
    }

    int incoming_count() const {
      return incoming_count_.load(std::memory_order_relaxed);
    }

   private:
    absl::Notification* first_frame_;
    std::atomic<int> incoming_count_{0};
  };

  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  std::string read_data = MakeConnectionRequestFrameBytes();
  std::atomic<bool> stop_reading{false};

  EXPECT_CALL(*endpoint_channel, Read())
      .WillRepeatedly([&stop_reading, read_data]() {
        if (stop_reading.load(std::memory_order_acquire)) {
          return ExceptionOr<ByteArray>(Exception::kIo);
        }
        return ExceptionOr<ByteArray>(ByteArray(read_data));
      });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillRepeatedly([&stop_reading](DisconnectionReason /*reason*/) {
        stop_reading.store(true, std::memory_order_release);
      });

  RegisterEndpoint(std::move(endpoint_channel), /*should_close=*/false);

  int total_handled = 0;
  for (int i = 0; i < 50; ++i) {
    absl::Notification first_frame;
    auto processor = std::make_unique<CountingFrameProcessor>(
        i == 0 ? &first_frame : nullptr);
    em_.RegisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
    if (i == 0) {
      EXPECT_TRUE(first_frame.WaitForNotificationWithTimeout(absl::Seconds(5)));
    } else {
      absl::SleepFor(absl::Milliseconds(1));
    }
    em_.UnregisterFrameProcessor(V1Frame::CONNECTION_REQUEST, processor.get());
    total_handled += processor->incoming_count();
    // Destroy immediately after UnregisterFrameProcessor returns to verify no
    // in-flight callback accesses freed memory.
    processor.reset();
  }
  EXPECT_GT(total_handled, 0);

  stop_reading.store(true, std::memory_order_release);
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
}

TEST_F(EndpointManagerTest, KeepAliveSendsFrameAndWaitsUntilNextInterval) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto channel_closed = std::make_shared<absl::Notification>();
  absl::Notification first_keep_alive_sent;
  absl::Notification second_keep_alive_sent;
  std::atomic<int> keep_alive_write_count{0};

  auto notify_closed = [channel_closed]() {
    if (!channel_closed->HasBeenNotified()) {
      channel_closed->Notify();
    }
  };

  EXPECT_CALL(*endpoint_channel, GetMedium())
      .WillRepeatedly(Return(Medium::BLE));
  EXPECT_CALL(*endpoint_channel, GetType()).WillRepeatedly(Return("BLE"));
  EXPECT_CALL(*endpoint_channel, GetNextKeepAliveSeqNo())
      .WillRepeatedly(Return(1));
  EXPECT_CALL(*endpoint_channel, GetLastReadTimestamp()).WillRepeatedly([]() {
    return SystemClock::ElapsedRealtime();
  });
  EXPECT_CALL(*endpoint_channel, GetLastWriteTimestamp()).WillRepeatedly([]() {
    return SystemClock::ElapsedRealtime() - absl::Seconds(10);
  });
  EXPECT_CALL(*endpoint_channel, Read()).WillRepeatedly([channel_closed]() {
    channel_closed->WaitForNotification();
    return ExceptionOr<ByteArray>(Exception::kIo);
  });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly([&](absl::string_view data) {
        ExceptionOr<OfflineFrame> frame = parser::FromBytes(data);
        if (frame.ok() &&
            parser::GetFrameType(frame.result()) == V1Frame::KEEP_ALIVE) {
          const KeepAliveFrame& keep_alive = frame.result().v1().keep_alive();
          EXPECT_FALSE(keep_alive.ack());
          EXPECT_EQ(keep_alive.seq_num(), 1);
          int count =
              keep_alive_write_count.fetch_add(1, std::memory_order_relaxed) +
              1;
          if (count == 1) {
            first_keep_alive_sent.Notify();
          } else if (count == 2) {
            second_keep_alive_sent.Notify();
          }
        }
        return Exception{Exception::kSuccess};
      });
  ON_CALL(*endpoint_channel, Close(_)).WillByDefault(notify_closed);
  ON_CALL(*endpoint_channel, Close(_, _)).WillByDefault(notify_closed);
  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);

  em_.RegisterEndpoint(client_.get(), endpoint_id_, info_, connection_options_,
                       std::move(endpoint_channel), listener_,
                       connection_token_);

  EXPECT_TRUE(
      first_keep_alive_sent.WaitForNotificationWithTimeout(absl::Seconds(5)));
  // KeepAlive should wait for keep_alive_interval (5s) before sending again,
  // rather than spinning in a tight loop.
  EXPECT_FALSE(second_keep_alive_sent.WaitForNotificationWithTimeout(
      absl::Milliseconds(100)));
  EXPECT_EQ(keep_alive_write_count.load(std::memory_order_relaxed), 1);

  // UnregisterEndpoint should wake WaitForKeepAlive promptly instead of waiting
  // for the 5s keep-alive interval.
  absl::Time unregister_start = SystemClock::ElapsedRealtime();
  em_.UnregisterEndpoint(client_.get(), endpoint_id_);
  EXPECT_LT(SystemClock::ElapsedRealtime() - unregister_start,
            absl::Seconds(2));
}

TEST_F(EndpointManagerTest, KeepAliveTimeoutDisconnectsEndpoint) {
  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  auto channel_closed = std::make_shared<absl::Notification>();

  auto notify_closed = [channel_closed]() {
    if (!channel_closed->HasBeenNotified()) {
      channel_closed->Notify();
    }
  };

  EXPECT_CALL(*endpoint_channel, GetMedium())
      .WillRepeatedly(Return(Medium::BLE));
  EXPECT_CALL(*endpoint_channel, GetLastReadTimestamp()).WillRepeatedly([]() {
    return SystemClock::ElapsedRealtime() - absl::Seconds(60);
  });
  EXPECT_CALL(*endpoint_channel, GetLastWriteTimestamp()).WillRepeatedly([]() {
    return SystemClock::ElapsedRealtime();
  });
  EXPECT_CALL(*endpoint_channel, Read()).WillRepeatedly([channel_closed]() {
    channel_closed->WaitForNotification();
    return ExceptionOr<ByteArray>(Exception::kIo);
  });
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  ON_CALL(*endpoint_channel, Close(_)).WillByDefault(notify_closed);
  ON_CALL(*endpoint_channel, Close(_, _)).WillByDefault(notify_closed);
  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);

  em_.RegisterEndpoint(client_.get(), endpoint_id_, info_, connection_options_,
                       std::move(endpoint_channel), listener_,
                       connection_token_);

  EXPECT_TRUE(channel_closed->WaitForNotificationWithTimeout(absl::Seconds(5)));
}

TEST_F(EndpointManagerTest,
       UnregisterEndpointsForClientDrainsTrailingWorkerExitBeforeReset) {
  class NotifyingSingleThreadExecutor : public SingleThreadExecutor {
   public:
    using SingleThreadExecutor::Execute;

    NotifyingSingleThreadExecutor(absl::Notification* on_unregister_queued,
                                  absl::Notification* trailing_discard_started,
                                  absl::Notification* allow_trailing_discard)
        : on_unregister_queued_(on_unregister_queued),
          trailing_discard_started_(trailing_discard_started),
          allow_trailing_discard_(allow_trailing_discard) {}

    bool Execute(const std::string& name, Runnable&& runnable) override {
      if (name == "discard-endpoint" &&
          unregister_queued_.load(std::memory_order_acquire) &&
          !gated_trailing_discard_.exchange(true, std::memory_order_acq_rel)) {
        Runnable original = std::move(runnable);
        runnable = [original = std::move(original),
                    started = trailing_discard_started_,
                    allow = allow_trailing_discard_]() mutable {
          started->Notify();
          allow->WaitForNotification();
          original();
        };
      }
      bool result = SingleThreadExecutor::Execute(name, std::move(runnable));
      if (name == "unregister-client-endpoints") {
        unregister_queued_.store(true, std::memory_order_release);
        if (on_unregister_queued_ != nullptr &&
            !on_unregister_queued_->HasBeenNotified()) {
          on_unregister_queued_->Notify();
        }
      }
      return result;
    }

   private:
    absl::Notification* on_unregister_queued_;
    absl::Notification* trailing_discard_started_;
    absl::Notification* allow_trailing_discard_;
    std::atomic<bool> unregister_queued_{false};
    std::atomic<bool> gated_trailing_discard_{false};
  };

  absl::Notification read_started;
  absl::Notification keep_alive_started;
  absl::Notification channel_closed;
  absl::Notification in_disconnect_processor;
  absl::Notification allow_disconnect_finish;
  absl::Notification unregister_queued;
  absl::Notification trailing_discard_started;
  absl::Notification allow_trailing_discard;

  EndpointChannelManager ecm;
  MockFrameProcessor frame_processor;
  TestEndpointManager em(&ecm, std::make_unique<NotifyingSingleThreadExecutor>(
                                   &unregister_queued,
                                   &trailing_discard_started,
                                   &allow_trailing_discard));
  absl::Notification unregister_done;
  SingleThreadExecutor unregister_caller;
  absl::Cleanup unblock_disconnect = [&]() {
    if (!allow_disconnect_finish.HasBeenNotified()) {
      allow_disconnect_finish.Notify();
    }
    if (!allow_trailing_discard.HasBeenNotified()) {
      allow_trailing_discard.Notify();
    }
    em.UnregisterFrameProcessor(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION,
                                &frame_processor);
  };

  EXPECT_CALL(frame_processor, OnEndpointDisconnect)
      .WillOnce([&in_disconnect_processor, &allow_disconnect_finish](
                    ClientProxy* /*client*/, const std::string& /*service_id*/,
                    const std::string& /*endpoint_id*/,
                    std::shared_ptr<absl::Notification> barrier,
                    DisconnectionReason /*reason*/) {
        in_disconnect_processor.Notify();
        allow_disconnect_finish.WaitForNotification();
        barrier->Notify();
      });
  em.RegisterFrameProcessor(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION,
                            &frame_processor);

  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
  em.RegisterEndpoint(
      client_.get(), endpoint_id_, info_, connection_options_,
      MakeBlockingMockChannel(read_started, channel_closed,
                              &keep_alive_started),
      listener_, connection_token_);
  ASSERT_TRUE(read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  ASSERT_TRUE(
      keep_alive_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Queue an async DiscardEndpoint and wait until RemoveEndpoint is mid-flight
  // (after closing the channel and before RemoveEndpointState joins
  // reader_thread_ and keep_alive_thread_).
  em.DiscardEndpoint(client_.get(), endpoint_id_,
                     DisconnectionReason::UNFINISHED);
  ASSERT_TRUE(
      in_disconnect_processor.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Start UnregisterEndpointsForClient() from another thread while
  // RemoveEndpoint is blocked so Pass 1 is queued BEFORE keep_alive_thread_
  // exits and enqueues a trailing DiscardEndpoint(..., IO_ERROR) task.
  unregister_caller.Execute(
      "call-unregister-client",
      [&em, client = client_.get(), &unregister_done]() {
        em.UnregisterEndpointsForClient(client);
        unregister_done.Notify();
      });
  ASSERT_TRUE(
      unregister_queued.WaitForNotificationWithTimeout(absl::Seconds(5)));
  allow_disconnect_finish.Notify();

  // Pass 2 ("flush-endpoint-manager") must block until the trailing
  // worker-exit "discard-endpoint" task finishes.
  ASSERT_TRUE(trailing_discard_started.WaitForNotificationWithTimeout(
      absl::Seconds(5)));
  EXPECT_FALSE(unregister_done.HasBeenNotified());
  allow_trailing_discard.Notify();

  ASSERT_TRUE(unregister_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  unregister_caller.Shutdown();

  // Destroying ClientProxy immediately after UnregisterEndpointsForClient()
  // must not UAF on any trailing worker-exit DiscardEndpoint(..., IO_ERROR)
  // task.
  client_.reset();
}

TEST_F(EndpointManagerTest,
       UnregisterEndpointsForClientJoinsActiveReaderAndKeepAliveWorkers) {
  absl::Notification read_started;
  absl::Notification channel_closed;
  absl::Cleanup cleanup = [&]() {
    if (client_ != nullptr) {
      em_.UnregisterEndpointsForClient(client_.get());
    }
  };

  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
  em_.RegisterEndpoint(client_.get(), endpoint_id_, info_, connection_options_,
                       MakeBlockingMockChannel(read_started, channel_closed),
                       listener_, connection_token_);
  ASSERT_TRUE(read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Simulate ClientProxy no longer tracking `endpoint_id_` (e.g. after
  // OnConnectionRejected) while EndpointManager's reader_thread_ and
  // keep_alive_thread_ are still running with a captured `ClientProxy*`.
  EXPECT_CALL(mock_listener_.rejected_cb, Call).Times(1);
  client_->OnConnectionRejected(endpoint_id_, {Status::kConnectionRejected});
  ASSERT_TRUE(client_->GetPendingConnectedEndpoints().empty());
  ASSERT_TRUE(client_->GetConnectedEndpoints().empty());

  em_.UnregisterEndpointsForClient(client_.get());
  EXPECT_TRUE(channel_closed.HasBeenNotified());
  EXPECT_EQ(ecm_.GetChannelForEndpoint(endpoint_id_), nullptr);

  // Destroying ClientProxy immediately must not UAF in reader_thread_,
  // keep_alive_thread_, or any trailing DiscardEndpoint task.
  client_.reset();
}

TEST_F(EndpointManagerTest, UnregisterEndpointsForClientIsolatesOtherClients) {
  auto client_b = std::make_unique<ClientProxy>();
  const std::string endpoint_a = "EP_A";
  const std::string endpoint_b = "EP_B";

  absl::Notification read_a_started;
  absl::Notification read_b_started;
  absl::Notification channel_a_closed;
  absl::Notification channel_b_closed;
  absl::Cleanup cleanup = [&]() {
    if (client_ != nullptr) {
      em_.UnregisterEndpointsForClient(client_.get());
    }
    if (client_b != nullptr) {
      em_.UnregisterEndpointsForClient(client_b.get());
    }
  };

  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
  em_.RegisterEndpoint(
      client_.get(), endpoint_a, info_, connection_options_,
      MakeBlockingMockChannel(read_a_started, channel_a_closed), listener_,
      connection_token_);
  em_.RegisterEndpoint(
      client_b.get(), endpoint_b, info_, connection_options_,
      MakeBlockingMockChannel(read_b_started, channel_b_closed),
      ConnectionListener{}, connection_token_);
  ASSERT_TRUE(read_a_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  ASSERT_TRUE(read_b_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Calling UnregisterEndpoint with a non-owning client must skip removal and
  // leave client_b's endpoint_b intact.
  em_.UnregisterEndpoint(client_.get(), endpoint_b);
  EXPECT_FALSE(channel_b_closed.HasBeenNotified());
  EXPECT_NE(ecm_.GetChannelForEndpoint(endpoint_b), nullptr);

  // Unregistering client_ must tear down endpoint_a and allow freeing client_
  // without affecting client_b's endpoint_b.
  em_.UnregisterEndpointsForClient(client_.get());
  client_.reset();

  EXPECT_TRUE(channel_a_closed.HasBeenNotified());
  EXPECT_EQ(ecm_.GetChannelForEndpoint(endpoint_a), nullptr);
  EXPECT_FALSE(channel_b_closed.HasBeenNotified());
  EXPECT_NE(ecm_.GetChannelForEndpoint(endpoint_b), nullptr);

  em_.UnregisterEndpointsForClient(client_b.get());
  EXPECT_TRUE(channel_b_closed.HasBeenNotified());
  client_b.reset();
}

TEST_F(EndpointManagerTest,
       UnregisterEndpointsForClientReturnsImmediatelyWhenExecutorRejectsTask) {
  class RejectingSingleThreadExecutor : public SingleThreadExecutor {
   public:
    using SingleThreadExecutor::Execute;

    bool Execute(const std::string& name, Runnable&& runnable) override {
      if (name == "unregister-client-endpoints") {
        ++rejected_calls_;
        return false;
      }
      return SingleThreadExecutor::Execute(name, std::move(runnable));
    }

    int rejected_calls() const { return rejected_calls_; }

   private:
    int rejected_calls_ = 0;
  };

  EndpointChannelManager ecm;
  auto executor = std::make_unique<RejectingSingleThreadExecutor>();
  const RejectingSingleThreadExecutor* executor_ptr = executor.get();
  TestEndpointManager em(&ecm, std::move(executor));

  em.UnregisterEndpointsForClient(client_.get());

  EXPECT_EQ(executor_ptr->rejected_calls(), 1);
}

TEST_F(EndpointManagerTest,
       DestructorDoesNotHangAndClosesEndpointsWhenExecutorRejectsBringDown) {
  class RejectingBringDownExecutor : public SingleThreadExecutor {
   public:
    using SingleThreadExecutor::Execute;

    explicit RejectingBringDownExecutor(std::atomic<int>* rejected_calls)
        : rejected_calls_(rejected_calls) {}

    bool Execute(const std::string& name, Runnable&& runnable) override {
      if (name == "bring-down-endpoints") {
        rejected_calls_->fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      return SingleThreadExecutor::Execute(name, std::move(runnable));
    }

   private:
    std::atomic<int>* rejected_calls_;
  };

  std::atomic<int> rejected_calls{0};
  absl::Notification read_started;
  absl::Notification channel_closed;
  EndpointChannelManager ecm;
  {
    TestEndpointManager em(
        &ecm, std::make_unique<RejectingBringDownExecutor>(&rejected_calls));

    EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
    em.RegisterEndpoint(client_.get(), endpoint_id_, info_, connection_options_,
                        MakeBlockingMockChannel(read_started, channel_closed),
                        listener_, connection_token_);
    ASSERT_TRUE(read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  }

  EXPECT_EQ(rejected_calls.load(std::memory_order_relaxed), 1);
  EXPECT_TRUE(channel_closed.HasBeenNotified());
  EXPECT_EQ(ecm.GetChannelForEndpoint(endpoint_id_), nullptr);
}

}  // namespace
}  // namespace nearby::connections
