// Copyright 2020 Google LLC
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

#include "connections/implementation/endpoint_channel_manager.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "securegcm/ukey2_handshake.h"
#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/base_endpoint_channel.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/encryption_runner.h"
#include "connections/implementation/endpoint_channel.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/multi_thread_executor.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/pipe.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

using ::location::nearby::proto::connections::DisconnectionReason;
using ::location::nearby::proto::connections::Medium;
using ::nearby::analytics::SafeDisconnectionResult;
using EncryptionContext = BaseEndpointChannel::EncryptionContext;

constexpr size_t kChunkSize = 64 * 1024;
constexpr std::int64_t kClientIdA = 1;
constexpr std::int64_t kClientIdB = 2;
constexpr absl::string_view kEndpointId = "EndpointId";
constexpr absl::string_view kMonitorA = "MonitorA";
constexpr absl::string_view kMonitorB = "MonitorB";
constexpr absl::string_view kPumpA = "PumpA";
constexpr absl::string_view kPumpB = "PumpB";

class MockEndpointChannel : public BaseEndpointChannel {
 public:
  explicit MockEndpointChannel(InputStream* input, OutputStream* output)
      : BaseEndpointChannel("service_id", "channel", input, output) {}

  MOCK_METHOD(Medium, GetMedium, (), (const, override));
  MOCK_METHOD(void, CloseImpl, (), (override));
};

std::function<void()> MakeDataPump(
    absl::string_view label, InputStream* input, OutputStream* output,
    std::function<void(const ByteArray&)> monitor = nullptr) {
  return [label, input, output, monitor]() {
    LOG(INFO) << "streaming data through '" << label << "'";
    while (true) {
      auto read_response = input->Read(kChunkSize);
      if (!read_response.ok()) {
        LOG(INFO) << "Peer reader closed on '" << label << "'";
        output->Close();
        break;
      }
      if (monitor) {
        monitor(read_response.result());
      }
      auto write_response =
          output->Write(read_response.result().AsStringView());
      if (write_response.Raised()) {
        LOG(INFO) << "Peer writer closed on '" << label << "'";
        input->Close();
        break;
      }
    }
    LOG(INFO) << "streaming terminated on '" << label << "'";
  };
}

std::function<void(const ByteArray&)> MakeDataMonitor(absl::string_view label,
                                                      std::string* capture,
                                                      absl::Mutex* mutex) {
  return [label, capture, mutex](const ByteArray& input) mutable {
    std::string s = std::string(input);
    {
      absl::MutexLock lock(*mutex);
      *capture += s;
    }
    LOG(INFO) << "source='" << label << "'"
              << "; message='" << s << "'";
  };
}

std::pair<std::unique_ptr<EncryptionContext>,
          std::unique_ptr<EncryptionContext>>
DoDhKeyExchange(std::shared_ptr<EndpointChannel> channel_a,
                std::shared_ptr<EndpointChannel> channel_b) {
  std::unique_ptr<EncryptionContext> context_a;
  std::unique_ptr<EncryptionContext> context_b;
  EncryptionRunner crypto_a;
  EncryptionRunner crypto_b;
  auto latch_a = std::make_shared<absl::Notification>();
  auto latch_b = std::make_shared<absl::Notification>();
  crypto_a.StartClient(
      kClientIdA, std::string(kEndpointId), channel_a,
      {
          .on_success_cb = [latch_a, &context_a](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            LOG(INFO) << "client-A side key negotiation done";
            EXPECT_TRUE(ukey2->VerifyHandshake());
            auto context = ukey2->ToConnectionContext();
            EXPECT_NE(context, nullptr);
            context_a = std::move(context);
            latch_a->Notify();
          },
          .on_failure_cb = [latch_a](const std::string& endpoint_id) {
            LOG(INFO) << "client-A side key negotiation failed";
            latch_a->Notify();
          },
      });
  crypto_b.StartServer(
      kClientIdB, std::string(kEndpointId), channel_b,
      {
          .on_success_cb = [latch_b, &context_b](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            LOG(INFO) << "client-B side key negotiation done";
            EXPECT_TRUE(ukey2->VerifyHandshake());
            auto context = ukey2->ToConnectionContext();
            EXPECT_NE(context, nullptr);
            context_b = std::move(context);
            latch_b->Notify();
          },
          .on_failure_cb = [latch_b](const std::string& endpoint_id) {
            LOG(INFO) << "client-B side key negotiation failed";
            latch_b->Notify();
          },
      });
  EXPECT_TRUE(
      latch_a->WaitForNotificationWithTimeout(absl::Milliseconds(5000)));
  EXPECT_TRUE(
      latch_b->WaitForNotificationWithTimeout(absl::Milliseconds(5000)));

  return std::make_pair(std::move(context_a), std::move(context_b));
}

TEST(BaseEndpointChannelManagerTest, RegisterChannelEncryptedReadwrite) {
  // Setup test communication environment.
  absl::Mutex mutex;
  std::string capture_a;
  std::string capture_b;
  ClientProxy proxy_a;
  ClientProxy proxy_b;
  auto client_a =
      CreatePipe();  // Channel "a" writes to client "a", reads from server "a".
  auto client_b =
      CreatePipe();  // Channel "b" writes to client "b", reads from server "b".
  auto server_a = CreatePipe();  // Data pump "a" reads from client "a", writes
                                 // to server "b".
  auto server_b = CreatePipe();  // Data pump "b" reads from client "b", writes
                                 // to server "a".
  auto channel_a = std::make_shared<MockEndpointChannel>(server_a.first.get(),
                                                         client_a.second.get());
  auto channel_b = std::make_shared<MockEndpointChannel>(server_b.first.get(),
                                                         client_b.second.get());
  auto channel_a_raw = channel_a.get();
  auto channel_b_raw = channel_b.get();

  ON_CALL(*channel_a_raw, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });
  ON_CALL(*channel_b_raw, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });

  MultiThreadExecutor executor(2);
  executor.Execute(
      MakeDataPump(kPumpA, client_a.first.get(), server_b.second.get(),
                   MakeDataMonitor(kMonitorA, &capture_a, &mutex)));
  executor.Execute(
      MakeDataPump(kPumpB, client_b.first.get(), server_a.second.get(),
                   MakeDataMonitor(kMonitorB, &capture_b, &mutex)));

  // Run DH key exchange; setup encryption contexts for channels.
  auto context = DoDhKeyExchange(channel_a, channel_b);
  ASSERT_NE(context.first, nullptr);
  ASSERT_NE(context.second, nullptr);

  EndpointChannelManager ecm_a;
  ecm_a.RegisterChannelForEndpoint(&proxy_a, std::string(kEndpointId),
                                   std::move(channel_a));
  ecm_a.EncryptChannelForEndpoint(std::string(kEndpointId),
                                  std::move(context.first));

  EndpointChannelManager ecm_b;
  ecm_b.RegisterChannelForEndpoint(&proxy_b, std::string(kEndpointId),
                                   std::move(channel_b));
  ecm_b.EncryptChannelForEndpoint(std::string(kEndpointId),
                                  std::move(context.second));

  EXPECT_EQ(channel_a_raw->GetType(), "ENCRYPTED_BLUETOOTH");
  EXPECT_EQ(channel_b_raw->GetType(), "ENCRYPTED_BLUETOOTH");

  absl::string_view tx_message = "data message";
  channel_a_raw->Write(tx_message);
  ByteArray rx_message = std::move(channel_b_raw->Read().result());

  // Verify expectations.
  EXPECT_EQ(rx_message.AsStringView(), tx_message);
  {
    absl::MutexLock lock(mutex);
    std::string message{tx_message};
    EXPECT_TRUE(capture_a.find(message) == std::string::npos &&
                capture_b.find(message) == std::string::npos);
  }

  // Shutdown test environment.
  channel_a_raw->Close(DisconnectionReason::LOCAL_DISCONNECTION);
  channel_b_raw->Close(DisconnectionReason::REMOTE_DISCONNECTION);
  ecm_a.UnregisterChannelForEndpoint(
      kEndpointId, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);
  ecm_b.UnregisterChannelForEndpoint(
      kEndpointId, DisconnectionReason::REMOTE_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);
}

TEST(BaseEndpointChannelManagerTest, ReplaceChannelNoEncrypted) {
  // Setup test communication environment.
  absl::Mutex mutex;
  std::string capture_a;
  std::string capture_b;
  ClientProxy proxy_a;
  ClientProxy proxy_b;
  auto client_a =
      CreatePipe();  // Channel "a" writes to client "a", reads from server "a".
  auto client_b =
      CreatePipe();  // Channel "b" writes to client "b", reads from server "b".
  auto server_a = CreatePipe();  // Data pump "a" reads from client "a", writes
                                 // to server "b".
  auto server_b = CreatePipe();  // Data pump "b" reads from client "b", writes
                                 // to server "a".
  auto channel_a = std::make_shared<MockEndpointChannel>(server_a.first.get(),
                                                         client_a.second.get());
  auto channel_b = std::make_shared<MockEndpointChannel>(server_b.first.get(),
                                                         client_b.second.get());
  auto channel_a_raw = channel_a.get();
  auto channel_b_raw = channel_b.get();

  ON_CALL(*channel_a_raw, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });
  ON_CALL(*channel_b_raw, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });

  MultiThreadExecutor executor(2);
  executor.Execute(
      MakeDataPump(kPumpA, client_a.first.get(), server_b.second.get(),
                   MakeDataMonitor(kMonitorA, &capture_a, &mutex)));
  executor.Execute(
      MakeDataPump(kPumpB, client_b.first.get(), server_a.second.get(),
                   MakeDataMonitor(kMonitorB, &capture_b, &mutex)));

  // Run DH key exchange; setup encryption contexts for channels.
  auto context = DoDhKeyExchange(channel_a, channel_b);
  ASSERT_NE(context.first, nullptr);
  ASSERT_NE(context.second, nullptr);

  auto client_a_dummy = CreatePipe();
  auto server_a_dummy = CreatePipe();
  auto channel_a_init = std::make_shared<MockEndpointChannel>(
      server_a_dummy.first.get(), client_a_dummy.second.get());
  auto client_b_dummy = CreatePipe();
  auto server_b_dummy = CreatePipe();
  auto channel_b_init = std::make_shared<MockEndpointChannel>(
      server_b_dummy.first.get(), client_b_dummy.second.get());

  EndpointChannelManager ecm_a;
  ecm_a.RegisterChannelForEndpoint(&proxy_a, std::string(kEndpointId),
                                   std::move(channel_a_init));
  ecm_a.EncryptChannelForEndpoint(std::string(kEndpointId),
                                  std::move(context.first));
  ecm_a.ReplaceChannelForEndpoint(&proxy_a, std::string(kEndpointId),
                                  std::move(channel_a), false);

  EndpointChannelManager ecm_b;
  ecm_b.RegisterChannelForEndpoint(&proxy_b, std::string(kEndpointId),
                                   std::move(channel_b_init));
  ecm_b.EncryptChannelForEndpoint(std::string(kEndpointId),
                                  std::move(context.second));
  ecm_b.ReplaceChannelForEndpoint(&proxy_b, std::string(kEndpointId),
                                  std::move(channel_b), false);

  EXPECT_EQ(channel_a_raw->GetType(), "BLUETOOTH");
  EXPECT_EQ(channel_b_raw->GetType(), "BLUETOOTH");

  // Shutdown test environment.
  channel_a_raw->Close(DisconnectionReason::LOCAL_DISCONNECTION);
  channel_b_raw->Close(DisconnectionReason::REMOTE_DISCONNECTION);
  ecm_a.UnregisterChannelForEndpoint(
      kEndpointId, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);
  ecm_b.UnregisterChannelForEndpoint(
      kEndpointId, DisconnectionReason::REMOTE_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);
}

TEST(BaseEndpointChannelManagerTest,
     CreateNewTimeoutDisconnectedStateUnregisterDuringWait) {
  ClientProxy proxy;
  EndpointChannelManager ecm;
  auto client = CreatePipe();
  auto server = CreatePipe();
  auto channel = std::make_shared<MockEndpointChannel>(server.first.get(),
                                                       client.second.get());
  auto channel_raw = channel.get();

  ON_CALL(*channel_raw, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });

  ecm.RegisterChannelForEndpoint(&proxy, std::string(kEndpointId),
                                 std::move(channel));

  EXPECT_EQ(ecm.GetConnectedEndpointsCount(), 1);

  MultiThreadExecutor executor(1);
  absl::Notification start_latch;
  absl::Notification finish_latch;
  bool wait_result = false;

  executor.Execute([&]() {
    start_latch.Notify();
    wait_result =
        ecm.CreateNewTimeoutDisconnectedState(kEndpointId, absl::Seconds(5));
    finish_latch.Notify();
  });

  ASSERT_TRUE(start_latch.WaitForNotificationWithTimeout(absl::Seconds(1)));

  // Wait for the endpoint to enter the waiting state.
  absl::Time deadline = absl::Now() + absl::Seconds(1);
  while (!ecm.IsWaitingForSafeToDisconnectTimeoutForTesting(kEndpointId)) {
    ASSERT_TRUE(absl::Now() < deadline)
        << "Timed out waiting for endpoint to enter wait state.";
    absl::SleepFor(absl::Milliseconds(10));
  }

  // Close the channel first to prevent UnregisterChannelForEndpoint from
  // attempting to write disconnection frames to it, bypassing the 500ms data
  // transfer delay and potential segfaults.
  channel_raw->Close(DisconnectionReason::LOCAL_DISCONNECTION);

  bool unregister_result = ecm.UnregisterChannelForEndpoint(
      kEndpointId, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);
  EXPECT_TRUE(unregister_result);

  EXPECT_TRUE(finish_latch.WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_TRUE(wait_result);
  EXPECT_EQ(ecm.GetConnectedEndpointsCount(), 0);
}

TEST(BaseEndpointChannelManagerTest,
     CreateNewTimeoutDisconnectedStateReturnsFalseForNonexistentEndpoint) {
  EndpointChannelManager ecm;
  EXPECT_FALSE(ecm.CreateNewTimeoutDisconnectedState("NonexistentEndpoint",
                                                     absl::Seconds(1)));
}

TEST(BaseEndpointChannelManagerTest, IsWifiAwareConnected) {
  ClientProxy proxy;
  EndpointChannelManager ecm;

  EXPECT_FALSE(ecm.isWifiAwareConnected());

  auto pipe = CreatePipe();
  auto channel = std::make_shared<MockEndpointChannel>(pipe.first.get(),
                                                       pipe.second.get());
  ON_CALL(*channel, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });

  ecm.RegisterChannelForEndpoint(&proxy, std::string(kEndpointId), channel);
  EXPECT_FALSE(ecm.isWifiAwareConnected());

  auto aware_pipe = CreatePipe();
  auto aware_channel = std::make_shared<MockEndpointChannel>(
      aware_pipe.first.get(), aware_pipe.second.get());
  ON_CALL(*aware_channel, GetMedium).WillByDefault([]() {
    return Medium::WIFI_AWARE;
  });

  ecm.RegisterChannelForEndpoint(&proxy, "aware_endpoint", aware_channel);
  EXPECT_TRUE(ecm.isWifiAwareConnected());

  channel->Close(DisconnectionReason::LOCAL_DISCONNECTION);
  aware_channel->Close(DisconnectionReason::LOCAL_DISCONNECTION);

  ecm.UnregisterChannelForEndpoint("aware_endpoint",
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  EXPECT_FALSE(ecm.isWifiAwareConnected());
}

}  // namespace
}  // namespace nearby::connections
