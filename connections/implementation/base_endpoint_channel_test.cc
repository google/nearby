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

#include "connections/implementation/base_endpoint_channel.h"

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
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/implementation/encryption_runner.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/offline_frames.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/multi_thread_executor.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/pipe.h"
#include "internal/platform/single_thread_executor.h"
#include "proto/connections_enums.pb.h"

namespace nearby {
namespace connections {
namespace {

using ::location::nearby::proto::connections::DisconnectionReason;
using ::location::nearby::proto::connections::Medium;
using EncryptionContext = BaseEndpointChannel::EncryptionContext;
constexpr size_t kChunkSize = 64 * 1024;
constexpr std::int64_t kClientIdA = 1;
constexpr std::int64_t kClientIdB = 2;

class TestEndpointChannel : public BaseEndpointChannel {
 public:
  explicit TestEndpointChannel(InputStream* input, OutputStream* output)
      : BaseEndpointChannel("service_id", "channel", input, output) {}

  using BaseEndpointChannel::EncodeMessageForTests;

  MOCK_METHOD(ExceptionOr<ByteArray>, DispatchPacket, (), (override));
  MOCK_METHOD(Medium, GetMedium, (), (const, override));
  MOCK_METHOD(void, CloseImpl, (), (override));
};

std::function<void()> MakeDataPump(
    std::string label, InputStream* input, OutputStream* output,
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

std::function<void(const ByteArray&)> MakeDataMonitor(const std::string& label,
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

std::pair<std::shared_ptr<EncryptionContext>,
          std::shared_ptr<EncryptionContext>>
DoDhKeyExchange(std::shared_ptr<TestEndpointChannel> channel_a,
                std::shared_ptr<TestEndpointChannel> channel_b) {
  std::shared_ptr<EncryptionContext> context_a;
  std::shared_ptr<EncryptionContext> context_b;
  EncryptionRunner crypto_a;
  EncryptionRunner crypto_b;
  std::shared_ptr<EndpointChannel> shared_channel_a = channel_a;
  std::shared_ptr<EndpointChannel> shared_channel_b = channel_b;

  // Create shared_ptrs for the notifications to prevent Use-After-Free if the
  // negotiation times out and this function returns early.
  auto latch_a = std::make_shared<absl::Notification>();
  auto latch_b = std::make_shared<absl::Notification>();

  crypto_a.StartClient(
      kClientIdA, "endpoint_id", shared_channel_a,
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
      kClientIdB, "endpoint_id", shared_channel_b,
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

class BaseEndpointChannelTest : public ::testing::Test {
 protected:
  void TearDown() override {
    // Restore any overridden flags after each test to ensure test isolation.
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

  const absl::string_view kTestData = "test_data";
};

TEST_F(BaseEndpointChannelTest, ReadSucceedsWhenFlagDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      false);

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  channel_a.Write(kTestData);
  ByteArray rx_message = std::move(channel_b.Read().result());
  EXPECT_EQ(rx_message.AsStringView(), kTestData);
}

TEST_F(BaseEndpointChannelTest, ReadCallsDispatchPacketWhenFlagEnabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  EXPECT_CALL(channel_b, DispatchPacket)
      .WillOnce(::testing::Return(
          ExceptionOr<ByteArray>(ByteArray(std::string(kTestData)))));

  channel_a.Write(kTestData);

  auto read_byte = channel_b.Read();
  EXPECT_TRUE(read_byte.ok());
  EXPECT_EQ(read_byte.result().AsStringView(), kTestData);
}

TEST_F(BaseEndpointChannelTest,
       ReadPropagatesFailureFromDispatchPacketWhenFlagEnabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  EXPECT_CALL(channel_b, DispatchPacket)
      .WillOnce(::testing::Return(ExceptionOr<ByteArray>(Exception::kIo)));

  auto read_byte = channel_b.Read();
  EXPECT_FALSE(read_byte.ok());
  EXPECT_EQ(read_byte.GetException().value, Exception::kIo);
}

TEST_F(BaseEndpointChannelTest, ConstructorDestructorWorks) {
  auto [input, output] = CreatePipe();

  TestEndpointChannel test_channel(input.get(), output.get());
}

TEST_F(BaseEndpointChannelTest, ReadWrite) {
  // Direct not-encrypted IO.
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());
  absl::string_view tx_message = "data message";
  channel_a.Write(tx_message);
  ByteArray rx_message = std::move(channel_b.Read().result());
  EXPECT_EQ(rx_message.AsStringView(), tx_message);
}

TEST_F(BaseEndpointChannelTest, ChannelUnencryptedByDefault) {
  auto pipe = CreatePipe();
  TestEndpointChannel channel(pipe.first.get(), pipe.second.get());

  ExceptionOr<ByteArray> result = channel.TryDecrypt(ByteArray("message"));

  EXPECT_FALSE(channel.IsEncrypted());
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
}

TEST_F(BaseEndpointChannelTest, TryDecrypt) {
  absl::string_view kMessage = "message";
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  auto channel_a = std::make_shared<TestEndpointChannel>(pipe_b.first.get(),
                                                         pipe_a.second.get());
  auto channel_b = std::make_shared<TestEndpointChannel>(pipe_a.first.get(),
                                                         pipe_b.second.get());
  auto [context_a, context_b] = DoDhKeyExchange(channel_a, channel_b);
  ASSERT_NE(context_a, nullptr);
  ASSERT_NE(context_b, nullptr);
  channel_a->EnableEncryption(context_a);
  channel_b->EnableEncryption(context_b);
  std::unique_ptr<std::string> encrypted_message =
      channel_a->EncodeMessageForTests(kMessage);

  ExceptionOr<ByteArray> decrypted_message =
      channel_b->TryDecrypt(ByteArray(*encrypted_message));

  EXPECT_TRUE(channel_b->IsEncrypted());
  EXPECT_TRUE(decrypted_message.ok());
  EXPECT_EQ(decrypted_message.result().AsStringView(), kMessage);
}

TEST_F(BaseEndpointChannelTest, TryDecryptFailsWhenDecryptionFails) {
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  auto channel_a = std::make_shared<TestEndpointChannel>(pipe_b.first.get(),
                                                         pipe_a.second.get());
  auto channel_b = std::make_shared<TestEndpointChannel>(pipe_a.first.get(),
                                                         pipe_b.second.get());
  auto [context_a, context_b] = DoDhKeyExchange(channel_a, channel_b);
  ASSERT_NE(context_a, nullptr);
  channel_a->EnableEncryption(context_a);

  ExceptionOr<ByteArray> result =
      channel_a->TryDecrypt(ByteArray("invalid message"));

  EXPECT_TRUE(channel_a->IsEncrypted());
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kExecution);
}

TEST_F(BaseEndpointChannelTest, NotEncryptedReadWriteCanBeIntercepted) {
  // Not encrypted IO; MITM scenario.

  // Setup test communication environment.
  absl::Mutex mutex;
  std::string capture_a;
  std::string capture_b;
  auto client_a =
      CreatePipe();  // Channel "a" writes to client "a", reads from server "a".
  auto client_b =
      CreatePipe();  // Channel "b" writes to client "b", reads from server "b".
  auto server_a = CreatePipe();  // Data pump "a" reads from client "a", writes
                                 // to server "b".
  auto server_b = CreatePipe();  // Data pump "b" reads from client "b", writes
                                 // to server "a".
  TestEndpointChannel channel_a(server_a.first.get(), client_a.second.get());
  TestEndpointChannel channel_b(server_b.first.get(), client_b.second.get());

  ON_CALL(channel_a, GetMedium).WillByDefault([]() { return Medium::BLE; });
  ON_CALL(channel_b, GetMedium).WillByDefault([]() { return Medium::BLE; });

  MultiThreadExecutor executor(2);
  executor.Execute(
      MakeDataPump("pump_a", client_a.first.get(), server_b.second.get(),
                   MakeDataMonitor("monitor_a", &capture_a, &mutex)));
  executor.Execute(
      MakeDataPump("pump_b", client_b.first.get(), server_a.second.get(),
                   MakeDataMonitor("monitor_b", &capture_b, &mutex)));

  EXPECT_EQ(channel_a.GetType(), "BLE");
  EXPECT_EQ(channel_b.GetType(), "BLE");

  // Start data transfer
  absl::string_view tx_message = "data message";
  channel_a.Write(tx_message);
  ByteArray rx_message = std::move(channel_b.Read().result());

  // Verify expectations.
  EXPECT_EQ(rx_message.AsStringView(), tx_message);
  {
    absl::MutexLock lock(mutex);
    std::string message{tx_message};
    EXPECT_TRUE(capture_a.find(message) != std::string::npos ||
                capture_b.find(message) != std::string::npos);
  }

  // Shutdown test environment.
  channel_a.Close(DisconnectionReason::LOCAL_DISCONNECTION);
  channel_b.Close(DisconnectionReason::REMOTE_DISCONNECTION);
}

TEST_F(BaseEndpointChannelTest, EncryptedReadWriteCanNotBeIntercepted) {
  // Encrypted IO; MITM scenario.

  // Setup test communication environment.
  absl::Mutex mutex;
  std::string capture_a;
  std::string capture_b;
  auto client_a =
      CreatePipe();  // Channel "a" writes to client "a", reads from server "a".
  auto client_b =
      CreatePipe();  // Channel "b" writes to client "b", reads from server "b".
  auto server_a = CreatePipe();  // Data pump "a" reads from client "a", writes
                                 // to server "b".
  auto server_b = CreatePipe();  // Data pump "b" reads from client "b", writes
                                 // to server "a".
  auto channel_a = std::make_shared<TestEndpointChannel>(server_a.first.get(),
                                                         client_a.second.get());
  auto channel_b = std::make_shared<TestEndpointChannel>(server_b.first.get(),
                                                         client_b.second.get());

  ON_CALL(*channel_a, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });
  ON_CALL(*channel_b, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });

  MultiThreadExecutor executor(2);
  executor.Execute(
      MakeDataPump("pump_a", client_a.first.get(), server_b.second.get(),
                   MakeDataMonitor("monitor_a", &capture_a, &mutex)));
  executor.Execute(
      MakeDataPump("pump_b", client_b.first.get(), server_a.second.get(),
                   MakeDataMonitor("monitor_b", &capture_b, &mutex)));

  // Run DH key exchange; setup encryption contexts for channels.
  auto [context_a, context_b] = DoDhKeyExchange(channel_a, channel_b);
  ASSERT_NE(context_a, nullptr);
  ASSERT_NE(context_b, nullptr);
  channel_a->EnableEncryption(context_a);
  channel_b->EnableEncryption(context_b);

  EXPECT_EQ(channel_a->GetType(), "ENCRYPTED_BLUETOOTH");
  EXPECT_EQ(channel_b->GetType(), "ENCRYPTED_BLUETOOTH");
  EXPECT_TRUE(channel_a->IsEncrypted());
  EXPECT_TRUE(channel_b->IsEncrypted());

  // Start data transfer
  absl::string_view tx_message = "data message";
  channel_a->Write(tx_message);
  ByteArray rx_message = std::move(channel_b->Read().result());

  // Verify expectations.
  EXPECT_EQ(rx_message.AsStringView(), tx_message);
  {
    absl::MutexLock lock(mutex);
    std::string message{tx_message};
    EXPECT_TRUE(capture_a.find(message) == std::string::npos &&
                capture_b.find(message) == std::string::npos);
  }

  // Shutdown test environment.
  channel_a->Close(DisconnectionReason::LOCAL_DISCONNECTION);
  channel_b->Close(DisconnectionReason::REMOTE_DISCONNECTION);
}

TEST_F(BaseEndpointChannelTest, CanBesuspendedAndResumed) {
  // Setup test communication environment.
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  ON_CALL(channel_a, GetMedium).WillByDefault([]() {
    return Medium::WIFI_LAN;
  });
  ON_CALL(channel_b, GetMedium).WillByDefault([]() {
    return Medium::WIFI_LAN;
  });

  EXPECT_EQ(channel_a.GetType(), "WIFI_LAN");
  EXPECT_EQ(channel_b.GetType(), "WIFI_LAN");

  // Start data transfer
  absl::string_view tx_message = "data message";
  absl::string_view more_message = "more data";
  channel_a.Write(tx_message);
  ByteArray rx_message = std::move(channel_b.Read().result());

  // Pause and make sure reader blocks.
  MultiThreadExecutor pause_resume_executor(2);
  channel_a.Pause();
  pause_resume_executor.Execute([&channel_a, &more_message]() {
    // Write will block until channel is resumed, or closed.
    EXPECT_TRUE(channel_a.Write(more_message).Ok());
  });
  absl::Notification latch;
  ByteArray read_more;
  pause_resume_executor.Execute([&channel_b, &read_more, &latch]() {
    // Read will block until channel is resumed, or closed.
    auto response = channel_b.Read();
    EXPECT_TRUE(response.ok());
    read_more = std::move(response.result());
    latch.Notify();
  });
  absl::SleepFor(absl::Milliseconds(500));
  EXPECT_TRUE(read_more.Empty());

  // Resume; verify that data transfer comepleted.
  channel_a.Resume();
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(read_more.AsStringView(), more_message);

  // Shutdown test environment.
  channel_a.Close(DisconnectionReason::LOCAL_DISCONNECTION);
  channel_b.Close(DisconnectionReason::REMOTE_DISCONNECTION);
}

TEST_F(BaseEndpointChannelTest, ReadAfterInputStreamClosed) {
  auto [input, output] = CreatePipe();

  TestEndpointChannel test_channel(input.get(), output.get());

  // Close the output stream before trying to read from the input.
  output->Close();

  // Trying to read should fail gracefully with an kNoData error.
  ExceptionOr<ByteArray> read_data = test_channel.Read();

  ASSERT_FALSE(read_data.ok());
  EXPECT_EQ(read_data.exception(), Exception::kNoData);
}

TEST_F(BaseEndpointChannelTest, ReadUnencryptedFrameOnEncryptedChannel) {
  // Setup test communication environment.
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  auto channel_a = std::make_shared<TestEndpointChannel>(pipe_b.first.get(),
                                                         pipe_a.second.get());
  auto channel_b = std::make_shared<TestEndpointChannel>(pipe_a.first.get(),
                                                         pipe_b.second.get());

  ON_CALL(*channel_a, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });
  ON_CALL(*channel_b, GetMedium).WillByDefault([]() {
    return Medium::BLUETOOTH;
  });

  // Run DH key exchange; setup encryption contexts for channels. But only
  // encrypt |channel_b|.
  auto [context_a, context_b] = DoDhKeyExchange(channel_a, channel_b);
  ASSERT_NE(context_a, nullptr);
  ASSERT_NE(context_b, nullptr);
  channel_b->EnableEncryption(context_b);

  EXPECT_EQ(channel_a->GetType(), "BLUETOOTH");
  EXPECT_EQ(channel_b->GetType(), "ENCRYPTED_BLUETOOTH");

  // An unencrypted KeepAlive should succeed.
  std::string keep_alive_message = parser::ForKeepAlive();
  channel_a->Write(keep_alive_message);
  ExceptionOr<ByteArray> result = channel_b->Read();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result().AsStringView(), keep_alive_message);

  // An unencrypted data frame should fail.
  absl::string_view tx_message = "data message";
  channel_a->Write(tx_message);
  result = channel_b->Read();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kInvalidProtocolBuffer);

  // Shutdown test environment.
  channel_a->Close(DisconnectionReason::LOCAL_DISCONNECTION);
  channel_b->Close(DisconnectionReason::REMOTE_DISCONNECTION);
}

class NotifyingInputStream : public InputStream {
 public:
  explicit NotifyingInputStream(InputStream* delegate,
                                absl::Notification* read_started = nullptr)
      : delegate_(delegate), read_started_(read_started) {}

  void SetNotification(absl::Notification* read_started) {
    read_started_ = read_started;
  }

  ExceptionOr<ByteArray> Read(std::int64_t size) override {
    if (read_started_ != nullptr && !read_started_->HasBeenNotified()) {
      read_started_->Notify();
    }
    return delegate_->Read(size);
  }

  Exception Close() override { return delegate_->Close(); }

 private:
  InputStream* delegate_;
  absl::Notification* read_started_;
};

TEST_F(BaseEndpointChannelTest, ReadWithTimeoutSucceedsBeforeTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  EXPECT_CALL(channel_b, CloseImpl()).Times(0);

  channel_a.Write(kTestData);
  ExceptionOr<ByteArray> result = channel_b.ReadWithTimeout(absl::Seconds(5));
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.result().AsStringView(), kTestData);
  EXPECT_FALSE(channel_b.IsClosed());
}

TEST_F(BaseEndpointChannelTest, ReadWithTimeoutClosesChannelOnTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe = CreatePipe();
  absl::Notification read_started;
  NotifyingInputStream notifying_input(pipe.first.get(), &read_started);
  TestEndpointChannel channel(&notifying_input, pipe.second.get());

  EXPECT_CALL(channel, CloseImpl()).Times(1);

  ExceptionOr<ByteArray> result;
  absl::Notification read_done;
  SingleThreadExecutor reader_executor;
  reader_executor.Execute([&]() {
    result = channel.ReadWithTimeout(absl::Seconds(5));
    read_done.Notify();
  });

  ASSERT_TRUE(read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(read_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kTimeout);
  EXPECT_TRUE(channel.IsClosed());
}

TEST_F(BaseEndpointChannelTest,
       ReadWithTimeoutPropagatesErrorWhenStreamClosedBeforeTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto [input, output] = CreatePipe();
  TestEndpointChannel channel(input.get(), output.get());

  EXPECT_CALL(channel, CloseImpl()).Times(0);

  output->Close();

  ExceptionOr<ByteArray> result = channel.ReadWithTimeout(absl::Seconds(5));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kNoData);
  EXPECT_FALSE(channel.IsClosed());
}

TEST_F(BaseEndpointChannelTest, ReadWithTimeoutSucceedsThenTimesOut) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  NotifyingInputStream notifying_input(pipe_a.first.get());
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(&notifying_input, pipe_b.second.get());

  // First read succeeds before timeout.
  channel_a.Write(kTestData);
  ExceptionOr<ByteArray> first_result =
      channel_b.ReadWithTimeout(absl::Seconds(5));
  ASSERT_TRUE(first_result.ok());
  EXPECT_EQ(first_result.result().AsStringView(), kTestData);
  EXPECT_FALSE(channel_b.IsClosed());

  // Second read on the same channel blocks and times out.
  absl::Notification second_read_started;
  notifying_input.SetNotification(&second_read_started);
  EXPECT_CALL(channel_b, CloseImpl()).Times(1);
  ExceptionOr<ByteArray> second_result;
  absl::Notification read_done;
  SingleThreadExecutor reader_executor;
  reader_executor.Execute([&]() {
    second_result = channel_b.ReadWithTimeout(absl::Seconds(5));
    read_done.Notify();
  });

  ASSERT_TRUE(
      second_read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(read_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(second_result.ok());
  EXPECT_EQ(second_result.exception(), Exception::kTimeout);
  EXPECT_TRUE(channel_b.IsClosed());
}

TEST_F(BaseEndpointChannelTest,
       ReadWithTimeoutNonPositiveTimeoutClosesChannelImmediately) {
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  // Even when data is already available, a zero timeout closes immediately.
  channel_a.Write(kTestData);
  EXPECT_CALL(channel_b, CloseImpl()).Times(1);

  ExceptionOr<ByteArray> result =
      channel_b.ReadWithTimeout(absl::ZeroDuration());
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kTimeout);
  EXPECT_TRUE(channel_b.IsClosed());
}

TEST_F(BaseEndpointChannelTest, ReadWithTimeoutInfiniteDurationReadsNormally) {
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  EXPECT_CALL(channel_b, CloseImpl()).Times(0);

  channel_a.Write(kTestData);
  ExceptionOr<ByteArray> result =
      channel_b.ReadWithTimeout(absl::InfiniteDuration());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.result().AsStringView(), kTestData);
  EXPECT_FALSE(channel_b.IsClosed());
}

TEST_F(BaseEndpointChannelTest,
       ReadWithTimeoutWaitsForCloseImplBeforeReturning) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe = CreatePipe();
  absl::Notification read_started;
  NotifyingInputStream notifying_input(pipe.first.get(), &read_started);
  TestEndpointChannel channel(&notifying_input, pipe.second.get());

  absl::Notification close_started;
  absl::Notification allow_close_finish;
  EXPECT_CALL(channel, CloseImpl()).WillOnce([&]() {
    close_started.Notify();
    allow_close_finish.WaitForNotification();
  });

  ExceptionOr<ByteArray> result;
  absl::Notification read_done;
  SingleThreadExecutor reader_executor;
  reader_executor.Execute([&]() {
    result = channel.ReadWithTimeout(absl::Seconds(5));
    read_done.Notify();
  });

  ASSERT_TRUE(read_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(close_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  // CloseIo() has already unblocked Read(), but ReadWithTimeout() must wait
  // until CloseImpl() completes before returning.
  EXPECT_FALSE(read_done.WaitForNotificationWithTimeout(absl::Milliseconds(50)));

  allow_close_finish.Notify();
  ASSERT_TRUE(read_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kTimeout);
  EXPECT_TRUE(channel.IsClosed());
}

class BlockingOutputStream : public OutputStream {
 public:
  explicit BlockingOutputStream(OutputStream* delegate,
                                absl::Notification* write_started = nullptr)
      : delegate_(delegate), write_started_(write_started) {}

  void SetBlocking(bool block, absl::Notification* write_started = nullptr) {
    absl::MutexLock lock(mutex_);
    block_writes_ = block;
    write_started_ = write_started;
  }

  Exception Write(absl::string_view data) override {
    {
      absl::MutexLock lock(mutex_);
      if (write_started_ != nullptr && !write_started_->HasBeenNotified()) {
        write_started_->Notify();
      }
      if (block_writes_) {
        mutex_.Await(absl::Condition(&closed_));
        return {Exception::kIo};
      }
    }
    return delegate_->Write(data);
  }

  Exception Flush() override { return delegate_->Flush(); }

  Exception Close() override {
    {
      absl::MutexLock lock(mutex_);
      closed_ = true;
    }
    return delegate_->Close();
  }

 private:
  OutputStream* delegate_;
  absl::Mutex mutex_;
  bool block_writes_ ABSL_GUARDED_BY(mutex_) = true;
  bool closed_ ABSL_GUARDED_BY(mutex_) = false;
  absl::Notification* write_started_ ABSL_GUARDED_BY(mutex_);
};

TEST_F(BaseEndpointChannelTest, WriteWithTimeoutSucceedsBeforeTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  EXPECT_CALL(channel_a, CloseImpl()).Times(0);

  EXPECT_TRUE(channel_a.WriteWithTimeout(kTestData, absl::Seconds(5)).Ok());
  EXPECT_FALSE(channel_a.IsClosed());

  ExceptionOr<ByteArray> read_result = channel_b.Read();
  ASSERT_TRUE(read_result.ok());
  EXPECT_EQ(read_result.result().AsStringView(), kTestData);
}

TEST_F(BaseEndpointChannelTest, WriteWithTimeoutClosesChannelOnTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe = CreatePipe();
  absl::Notification write_started;
  BlockingOutputStream blocking_output(pipe.second.get(), &write_started);
  TestEndpointChannel channel(pipe.first.get(), &blocking_output);

  EXPECT_CALL(channel, CloseImpl()).Times(1);

  Exception result{Exception::kSuccess};
  absl::Notification write_done;
  SingleThreadExecutor writer_executor;
  absl::Cleanup close_channel = [&channel] { channel.Close(); };
  writer_executor.Execute([&]() {
    result = channel.WriteWithTimeout(kTestData, absl::Seconds(5));
    write_done.Notify();
  });

  ASSERT_TRUE(write_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(write_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(result.value, Exception::kTimeout);
  EXPECT_TRUE(channel.IsClosed());
}

TEST_F(BaseEndpointChannelTest, WriteWithTimeoutClosesPausedChannelOnTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  class NotifyingWriteChannel : public TestEndpointChannel {
   public:
    NotifyingWriteChannel(InputStream* input, OutputStream* output,
                          absl::Notification* write_entered)
        : TestEndpointChannel(input, output), write_entered_(write_entered) {}

    Exception Write(absl::string_view data) override {
      if (write_entered_ != nullptr && !write_entered_->HasBeenNotified()) {
        write_entered_->Notify();
      }
      return BaseEndpointChannel::Write(data);
    }

   private:
    absl::Notification* write_entered_;
  };

  auto pipe = CreatePipe();
  absl::Notification write_entered;
  NotifyingWriteChannel channel(pipe.first.get(), pipe.second.get(),
                                &write_entered);
  channel.Pause();

  EXPECT_CALL(channel, CloseImpl()).Times(1);

  Exception result{Exception::kSuccess};
  absl::Notification write_done;
  SingleThreadExecutor writer_executor;
  absl::Cleanup close_channel = [&channel] { channel.Close(); };
  writer_executor.Execute([&]() {
    result = channel.WriteWithTimeout(kTestData, absl::Seconds(5));
    write_done.Notify();
  });

  ASSERT_TRUE(write_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(write_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(result.value, Exception::kTimeout);
  EXPECT_TRUE(channel.IsClosed());
  ExceptionOr<ByteArray> read_after_close = pipe.first->Read(kChunkSize);
  ASSERT_TRUE(read_after_close.ok());
  EXPECT_TRUE(read_after_close.result().Empty());
}

TEST_F(BaseEndpointChannelTest,
       WriteWithTimeoutPropagatesErrorWhenStreamClosedBeforeTimeout) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto [input, output] = CreatePipe();
  TestEndpointChannel channel(input.get(), output.get());

  EXPECT_CALL(channel, CloseImpl()).Times(0);

  output->Close();

  EXPECT_EQ(channel.WriteWithTimeout(kTestData, absl::Seconds(5)).value,
            Exception::kIo);
  EXPECT_FALSE(channel.IsClosed());
}

TEST_F(BaseEndpointChannelTest, WriteWithTimeoutSucceedsThenTimesOut) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  BlockingOutputStream blocking_output(pipe_a.second.get());
  blocking_output.SetBlocking(false);
  TestEndpointChannel channel_a(pipe_b.first.get(), &blocking_output);
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  // First write succeeds before timeout.
  ASSERT_TRUE(channel_a.WriteWithTimeout(kTestData, absl::Seconds(5)).Ok());
  EXPECT_FALSE(channel_a.IsClosed());
  ExceptionOr<ByteArray> read_result = channel_b.Read();
  ASSERT_TRUE(read_result.ok());
  EXPECT_EQ(read_result.result().AsStringView(), kTestData);

  // Second write on the same channel blocks and times out.
  absl::Notification second_write_started;
  blocking_output.SetBlocking(true, &second_write_started);
  EXPECT_CALL(channel_a, CloseImpl()).Times(1);
  Exception second_result{Exception::kSuccess};
  absl::Notification write_done;
  SingleThreadExecutor writer_executor;
  absl::Cleanup close_channel = [&channel_a] { channel_a.Close(); };
  writer_executor.Execute([&]() {
    second_result = channel_a.WriteWithTimeout(kTestData, absl::Seconds(5));
    write_done.Notify();
  });

  ASSERT_TRUE(
      second_write_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(write_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(second_result.value, Exception::kTimeout);
  EXPECT_TRUE(channel_a.IsClosed());
}

TEST_F(BaseEndpointChannelTest,
       WriteWithTimeoutNonPositiveTimeoutClosesChannelImmediately) {
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());

  EXPECT_CALL(channel_a, CloseImpl()).Times(1);

  EXPECT_EQ(channel_a.WriteWithTimeout(kTestData, absl::ZeroDuration()).value,
            Exception::kTimeout);
  EXPECT_TRUE(channel_a.IsClosed());
}

TEST_F(BaseEndpointChannelTest,
       WriteWithTimeoutInfiniteDurationWritesNormally) {
  auto pipe_a = CreatePipe();  // channel_a writes to pipe_a, reads from pipe_b.
  auto pipe_b = CreatePipe();  // channel_b writes to pipe_b, reads from pipe_a.
  TestEndpointChannel channel_a(pipe_b.first.get(), pipe_a.second.get());
  TestEndpointChannel channel_b(pipe_a.first.get(), pipe_b.second.get());

  EXPECT_CALL(channel_a, CloseImpl()).Times(0);

  EXPECT_TRUE(
      channel_a.WriteWithTimeout(kTestData, absl::InfiniteDuration()).Ok());
  EXPECT_FALSE(channel_a.IsClosed());

  ExceptionOr<ByteArray> read_result = channel_b.Read();
  ASSERT_TRUE(read_result.ok());
  EXPECT_EQ(read_result.result().AsStringView(), kTestData);
}

TEST_F(BaseEndpointChannelTest,
       WriteWithTimeoutWaitsForCloseImplBeforeReturning) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto pipe = CreatePipe();
  absl::Notification write_started;
  BlockingOutputStream blocking_output(pipe.second.get(), &write_started);
  TestEndpointChannel channel(pipe.first.get(), &blocking_output);

  absl::Notification close_started;
  absl::Notification allow_close_finish;
  EXPECT_CALL(channel, CloseImpl()).WillOnce([&]() {
    close_started.Notify();
    allow_close_finish.WaitForNotification();
  });

  Exception result{Exception::kSuccess};
  absl::Notification write_done;
  SingleThreadExecutor writer_executor;
  absl::Cleanup unblock_and_close = [&]() {
    if (!allow_close_finish.HasBeenNotified()) {
      allow_close_finish.Notify();
    }
    channel.Close();
  };
  writer_executor.Execute([&]() {
    result = channel.WriteWithTimeout(kTestData, absl::Seconds(5));
    write_done.Notify();
  });

  ASSERT_TRUE(write_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(close_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  // CloseIo() has already unblocked Write(), but WriteWithTimeout() must wait
  // until CloseImpl() completes before returning.
  EXPECT_FALSE(
      write_done.WaitForNotificationWithTimeout(absl::Milliseconds(50)));

  allow_close_finish.Notify();
  ASSERT_TRUE(write_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(result.value, Exception::kTimeout);
  EXPECT_TRUE(channel.IsClosed());
}

TEST_F(BaseEndpointChannelTest,
       WriteWithTimeoutDoesNotBlockWhenPausedAfterClose) {
  auto pipe = CreatePipe();
  TestEndpointChannel channel(pipe.first.get(), pipe.second.get());

  EXPECT_CALL(channel, CloseImpl()).Times(1);

  channel.Close();
  channel.Pause();
  EXPECT_FALSE(channel.IsPaused());

  EXPECT_EQ(channel.WriteWithTimeout(kTestData, absl::Seconds(5)).value,
            Exception::kIo);
  EXPECT_TRUE(channel.IsClosed());
}

}  // namespace
}  // namespace connections
}  // namespace nearby
