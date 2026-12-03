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

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "testing/fuzzing/fuzztest.h"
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
#include "internal/platform/logging.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/test/fake_single_thread_executor.h"

namespace nearby::connections {
namespace {

using ::fuzztest::Filter;
using ::fuzztest::Map;
using ::fuzztest::String;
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
  // This test uses a `FakeSingleThreadExecutor` in order to control when
  // tasks are executed in order to simulate the scenario where
  // `DiscardEndpoint` is posted to the executor before the EndpointManager
  // is destructed, and executed during it's destruction.
  std::unique_ptr<SingleThreadExecutor> serial_executor =
      std::make_unique<FakeSingleThreadExecutor>();
  FakeSingleThreadExecutor* fake_serial_executor =
      static_cast<FakeSingleThreadExecutor*>(serial_executor.get());
  std::unique_ptr<EndpointManager> endpoint_manager =
      std::make_unique<TestEndpointManager>(&ecm_, std::move(serial_executor));

  // DiscardEndpoint posts a task to the executor to run "discard-endpoint",
  // however the `FakeSingleThreadExecutor` will not run this task
  // immediately.
  fake_serial_executor->SetRunExecutablesImmediately(
      /*run_executables_immediately=*/false);
  endpoint_manager->DiscardEndpoint(client_.get(), endpoint_id_,
                                    DisconnectionReason::IO_ERROR);

  // Simulate Core destruction of ClientProxy by destroying `client_`.
  client_.reset();

  // Simulate ServiceController destruction of EndpointManager by destroying
  // `endpoint_manager`, and set the `FakeSingleThreadExecutor` to run
  // executables on calls `Execute`. When `endpoint_manager` is destructed, it
  // will block on calls to `Execute` to run all pending executables, notably
  // "discard-endpoint" from above. However, "discard-endpoint" will have a
  // reference to a destroyed ClientProxy.
  //
  // Expect no crash when "discard-endpoints" is executed during the
  // destruction.
  fake_serial_executor->SetRunExecutablesImmediately(
      /*run_executables_immediately=*/true);
  endpoint_manager.reset();
}

TEST_F(EndpointManagerTest, ProcessDisconnectionFrameDuringDestruction) {
  // This test uses a `FakeSingleThreadExecutor` in order to control when
  // tasks are executed in order to simulate the scenario where
  // "safe-to-disconnect" is posted to the executor before the EndpointManager
  // is destructed, and executed during its destruction.
  std::unique_ptr<SingleThreadExecutor> serial_executor =
      std::make_unique<FakeSingleThreadExecutor>();
  FakeSingleThreadExecutor* fake_serial_executor =
      static_cast<FakeSingleThreadExecutor*>(serial_executor.get());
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

  fake_serial_executor->SetRunExecutablesImmediately(
      /*run_executables_immediately=*/true);
  EXPECT_CALL(mock_listener_.initiated_cb, Call).Times(1);
  ConnectionOptions connection_options{
      .keep_alive_interval_millis = 0,
      .keep_alive_timeout_millis = 0,
  };
  endpoint_manager->RegisterEndpoint(
      client_.get(), endpoint_id_, info_, connection_options,
      std::move(endpoint_channel), listener_, connection_token_);

  client_->SetRemoteSafeToDisconnectVersion(endpoint_id_, 5);
  ecm_.UpdateSafeToDisconnectForEndpoint(endpoint_id_, true);

  // When ProcessDisconnectionFrame runs on the reader thread, it will post
  // "safe-to-disconnect" to serial_executor. Because
  // SetRunExecutablesImmediately is set to false after RegisterEndpoint
  // completes, the task will remain queued on fake_serial_executor.
  fake_serial_executor->SetRunExecutablesImmediately(
      /*run_executables_immediately=*/false);
  read_latch.Notify();

  // Wait until ProcessDisconnectionFrame has processed the DISCONNECTION frame,
  // posted "safe-to-disconnect" to fake_serial_executor, and written the ACK.
  EXPECT_TRUE(
      write_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(
      read_exit_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  absl::SleepFor(absl::Milliseconds(100));

  // Simulate Core destruction of ClientProxy by destroying `client_`.
  client_.reset();

  // Simulate ServiceController destruction of EndpointManager by destroying
  // `endpoint_manager`, and set the `FakeSingleThreadExecutor` to run
  // executables on calls `Execute`. When `endpoint_manager` is destructed, it
  // will block on calls to `Execute` to run all pending executables, notably
  // "safe-to-disconnect" from above. However, "safe-to-disconnect" will have a
  // reference to a destroyed ClientProxy.
  //
  // Expect no crash when "safe-to-disconnect" is executed during the
  // destruction.
  fake_serial_executor->SetRunExecutablesImmediately(
      /*run_executables_immediately=*/true);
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

TEST_F(
    EndpointManagerTest,
    FlushDrainsDiscardEndpointAndTrailingWorkerExitDiscardBeforeClientReset) {
  class NotifyingSingleThreadExecutor : public SingleThreadExecutor {
   public:
    using SingleThreadExecutor::Execute;

    explicit NotifyingSingleThreadExecutor(absl::Notification* on_flush_queued)
        : on_flush_queued_(on_flush_queued) {}

    bool Execute(const std::string& name, Runnable&& runnable) override {
      bool result = SingleThreadExecutor::Execute(name, std::move(runnable));
      if (name == "flush-endpoint-manager" && on_flush_queued_ != nullptr &&
          !on_flush_queued_->HasBeenNotified()) {
        on_flush_queued_->Notify();
      }
      return result;
    }

   private:
    absl::Notification* on_flush_queued_;
  };

  absl::Notification read_started;
  absl::Notification channel_closed;
  absl::Notification in_disconnect_processor;
  absl::Notification allow_disconnect_finish;
  absl::Notification flush_barrier_queued;

  EndpointChannelManager ecm;
  MockFrameProcessor frame_processor;
  TestEndpointManager em(&ecm, std::make_unique<NotifyingSingleThreadExecutor>(
                                   &flush_barrier_queued));

  auto endpoint_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*endpoint_channel, GetMedium())
      .WillRepeatedly(Return(Medium::BLE));
  EXPECT_CALL(*endpoint_channel, GetLastReadTimestamp())
      .WillRepeatedly(Return(start_time_));
  EXPECT_CALL(*endpoint_channel, GetLastWriteTimestamp())
      .WillRepeatedly(Return(start_time_));
  EXPECT_CALL(*endpoint_channel, Read())
      .WillOnce([&read_started, &channel_closed]() {
        read_started.Notify();
        channel_closed.WaitForNotification();
        return ExceptionOr<ByteArray>(Exception::kIo);
      })
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kIo)));
  EXPECT_CALL(*endpoint_channel, Write(_))
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*endpoint_channel, Close(_))
      .WillRepeatedly([&channel_closed](DisconnectionReason /*reason*/) {
        if (!channel_closed.HasBeenNotified()) {
          channel_closed.Notify();
        }
      });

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
  em.RegisterEndpoint(client_.get(), endpoint_id_, info_, connection_options_,
                      std::move(endpoint_channel), listener_,
                      connection_token_);
  ASSERT_TRUE(read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Queue an async DiscardEndpoint and wait until RemoveEndpoint is mid-flight
  // (after closing the channel and before RemoveEndpointState joins
  // reader_thread_ and keep_alive_thread_).
  em.DiscardEndpoint(client_.get(), endpoint_id_,
                     DisconnectionReason::UNFINISHED);
  ASSERT_TRUE(
      in_disconnect_processor.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Start Flush() from another thread while RemoveEndpoint is blocked so the
  // first barrier is queued BEFORE keep_alive_thread_ / reader_thread_ exit and
  // enqueue trailing DiscardEndpoint(..., IO_ERROR) tasks.
  absl::Notification flush_done;
  SingleThreadExecutor flush_caller;
  flush_caller.Execute("call-flush", [&em, &flush_done]() {
    em.Flush();
    flush_done.Notify();
  });
  ASSERT_TRUE(
      flush_barrier_queued.WaitForNotificationWithTimeout(absl::Seconds(5)));
  allow_disconnect_finish.Notify();

  ASSERT_TRUE(flush_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  flush_caller.Shutdown();

  // Destroying ClientProxy immediately after Flush() must not UAF on any
  // trailing worker-exit DiscardEndpoint(..., IO_ERROR) task.
  client_.reset();
  em.UnregisterFrameProcessor(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION,
                              &frame_processor);
}

}  // namespace
}  // namespace nearby::connections
