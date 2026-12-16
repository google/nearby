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

#include "connections/implementation/encryption_runner.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/base_endpoint_channel.h"
#include "connections/implementation/fake_endpoint_channel.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/pipe.h"
#include "proto/connections_enums.pb.h"
#include "third_party/ukey2/src/main/cpp/include/securegcm/ukey2_handshake.h"

namespace nearby::connections {
namespace {

using ::location::nearby::proto::connections::Medium;
constexpr size_t kChunkSize = 64 * 1024;
constexpr std::int64_t kClientIdA = 1;
constexpr std::int64_t kClientIdB = 2;
constexpr securegcm::UKey2Handshake::HandshakeCipher kCipher =
    securegcm::UKey2Handshake::HandshakeCipher::P256_SHA512;

class PipeEndpointChannel : public FakeEndpointChannel {
 public:
  PipeEndpointChannel(InputStream* in, OutputStream* out)
      : FakeEndpointChannel(Medium::BLE, "fake-service-id"),
        in_(in),
        out_(out) {}

  ExceptionOr<ByteArray> Read() override {
    return in_ ? in_->Read(kChunkSize) : ExceptionOr<ByteArray>{Exception::kIo};
  }

  Exception Write(absl::string_view data) override {
    return out_ ? out_->Write(data) : Exception{Exception::kIo};
  }

  void Close() override {
    FakeEndpointChannel::Close();
    if (in_) in_->Close();
    if (out_) out_->Close();
  }

 private:
  InputStream* in_ = nullptr;
  OutputStream* out_ = nullptr;
};

struct User {
  User(InputStream* reader, OutputStream* writer)
      : channel(std::make_shared<PipeEndpointChannel>(reader, writer)) {}

  std::shared_ptr<PipeEndpointChannel> channel;
  EncryptionRunner crypto;
};

struct Response {
  enum class Status {
    kUnknown = 0,
    kDone = 1,
    kFailed = 2,
  };

  absl::Notification server_done;
  absl::Notification client_done;
  Status server_status = Status::kUnknown;
  Status client_status = Status::kUnknown;
};

TEST(EncryptionRunnerTest, ConstructorDestructorWorks) { EncryptionRunner enc; }

TEST(EncryptionRunnerTest, ReadWrite) {
  auto from_a_to_b = CreatePipe();
  auto from_b_to_a = CreatePipe();
  User user_a(/*reader=*/from_b_to_a.first.get(),
              /*writer=*/from_a_to_b.second.get());
  User user_b(/*reader=*/from_a_to_b.first.get(),
              /*writer=*/from_b_to_a.second.get());
  Response response;

  user_a.crypto.StartServer(
      kClientIdA, "endpoint_id", user_a.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_a](const std::string& endpoint_id) {
            user_a.channel->Close();
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });
  user_b.crypto.StartClient(
      kClientIdB, "endpoint_id", user_b.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_b](const std::string& endpoint_id) {
            user_b.channel->Close();
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });
  ASSERT_TRUE(response.server_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  ASSERT_TRUE(response.client_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.server_status, Response::Status::kDone);
  EXPECT_EQ(response.client_status, Response::Status::kDone);
}

TEST(EncryptionRunnerTest, ClientWriteFails) {
  auto from_a_to_b = CreatePipe();
  auto from_b_to_a = CreatePipe();
  User user_a(/*reader=*/from_b_to_a.first.get(),
              /*writer=*/from_a_to_b.second.get());
  User user_b(/*reader=*/from_a_to_b.first.get(),
              /*writer=*/from_b_to_a.second.get());
  Response response;

  // Close server's input stream, so client can't write to it.
  from_b_to_a.first->Close();

  user_b.crypto.StartClient(
      kClientIdB, "endpoint_id", user_b.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_a](const std::string& endpoint_id) {
            user_a.channel->Close();
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });
  ASSERT_TRUE(response.client_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.client_status, Response::Status::kFailed);
}

TEST(EncryptionRunnerTest, ServerWriteFails) {
  auto from_a_to_b = CreatePipe();
  auto from_b_to_a = CreatePipe();
  User user_a(/*reader=*/from_b_to_a.first.get(),
              /*writer=*/from_a_to_b.second.get());
  User user_b(/*reader=*/from_a_to_b.first.get(),
              /*writer=*/from_b_to_a.second.get());
  Response response;

  // Close client's input stream, so server can't write to it.
  from_a_to_b.first->Close();

  user_a.crypto.StartServer(
      kClientIdA, "endpoint_id", user_a.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_a](const std::string& endpoint_id) {
            user_a.channel->Close();
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });
  user_b.crypto.StartClient(
      kClientIdB, "endpoint_id", user_b.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_b](const std::string& endpoint_id) {
            user_b.channel->Close();
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });
  ASSERT_TRUE(response.server_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  ASSERT_TRUE(response.client_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.server_status, Response::Status::kFailed);
  EXPECT_EQ(response.client_status, Response::Status::kFailed);
}

TEST(EncryptionRunnerTest, ClientSendsGarbageMessage1) {
  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  User user_a(/*reader=*/from_client_to_server.first.get(),
              /*writer=*/from_server_to_client.second.get());
  Response response;

  user_a.crypto.StartServer(
      kClientIdA, "endpoint_id", user_a.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_a](const std::string& endpoint_id) {
            user_a.channel->Close();
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });

  // Client writes garbage instead of message 1
  from_client_to_server.second->Write("Garbage");

  ASSERT_TRUE(response.server_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.server_status, Response::Status::kFailed);

  // Check if server sent alert message.
  // The alert message should be readable from from_server_to_client.first.
  auto alert = from_server_to_client.first->Read(kChunkSize);
  EXPECT_TRUE(alert.ok());
  EXPECT_FALSE(alert.result().Empty());
}

TEST(EncryptionRunnerTest, ServerSendsGarbageMessage2) {
  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  User user_b(/*reader=*/from_server_to_client.first.get(),
              /*writer=*/from_client_to_server.second.get());
  Response response;

  user_b.crypto.StartClient(
      kClientIdB, "endpoint_id", user_b.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_b](const std::string& endpoint_id) {
            user_b.channel->Close();
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });

  // Client sends message 1.
  auto client_init = from_client_to_server.first->Read(kChunkSize);
  EXPECT_TRUE(client_init.ok());

  // Server writes garbage instead of message 2.
  from_server_to_client.second->Write("Garbage");

  ASSERT_TRUE(response.client_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.client_status, Response::Status::kFailed);

  // Check if client sent alert message.
  auto alert = from_client_to_server.first->Read(kChunkSize);
  EXPECT_TRUE(alert.ok());
  EXPECT_FALSE(alert.result().Empty());
}

TEST(EncryptionRunnerTest, ClientSendsGarbageMessage3) {
  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  User user_a(/*reader=*/from_client_to_server.first.get(),
              /*writer=*/from_server_to_client.second.get());
  User user_b(/*reader=*/from_server_to_client.first.get(),
              /*writer=*/from_client_to_server.second.get());
  Response response;

  user_a.crypto.StartServer(
      kClientIdA, "endpoint_id", user_a.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_a](const std::string& endpoint_id) {
            user_a.channel->Close();
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });

  // Client starts, sends message 1
  std::unique_ptr<securegcm::UKey2Handshake> client_crypto =
      securegcm::UKey2Handshake::ForInitiator(kCipher);
  std::unique_ptr<std::string> client_init_str =
      client_crypto->GetNextHandshakeMessage();
  from_client_to_server.second->Write(
      ByteArray(*client_init_str).AsStringView());

  // Server reads message 1, sends message 2.
  // Read message 2 from server
  auto server_init = from_server_to_client.first->Read(kChunkSize);
  EXPECT_TRUE(server_init.ok());

  // Client crypto parses message 2.
  client_crypto->ParseHandshakeMessage(
      std::string(server_init.result().data(), server_init.result().size()));

  // Client sends garbage instead of message 3
  from_client_to_server.second->Write("Garbage");

  ASSERT_TRUE(response.server_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.server_status, Response::Status::kFailed);

  // Check if server sent alert message.
  // Message 3 doesn't send alert in current UKEY2 implementation.
  auto alert = from_server_to_client.first->Read(kChunkSize);
  EXPECT_TRUE(alert.ok());
  EXPECT_TRUE(alert.result().Empty());
}

class TestBaseEndpointChannel : public BaseEndpointChannel {
 public:
  TestBaseEndpointChannel(
      InputStream* input, OutputStream* output,
      std::vector<absl::Notification*> read_notifications = {},
      absl::Notification* write_started = nullptr)
      : BaseEndpointChannel("fake-service-id", "test-channel", input, output),
        read_notifications_(std::move(read_notifications)),
        write_started_(write_started) {}

  ExceptionOr<ByteArray> Read() override {
    if (read_count_ < read_notifications_.size() &&
        read_notifications_[read_count_] != nullptr &&
        !read_notifications_[read_count_]->HasBeenNotified()) {
      read_notifications_[read_count_]->Notify();
    }
    ++read_count_;
    return BaseEndpointChannel::Read();
  }

  Exception Write(absl::string_view data) override {
    if (write_started_ != nullptr && !write_started_->HasBeenNotified()) {
      write_started_->Notify();
    }
    return BaseEndpointChannel::Write(data);
  }

  Medium GetMedium() const override { return Medium::BLUETOOTH; }
  void CloseImpl() override {}

 private:
  std::vector<absl::Notification*> read_notifications_;
  size_t read_count_ = 0;
  absl::Notification* write_started_;
};

TEST(EncryptionRunnerTest, ServerTimesOut) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  Response response;
  absl::Notification read_started;
  auto channel = std::make_shared<TestBaseEndpointChannel>(
      from_client_to_server.first.get(), from_server_to_client.second.get(),
      std::vector<absl::Notification*>{&read_started});
  EncryptionRunner crypto;
  absl::Cleanup close_pipes = [&]() {
    from_server_to_client.first->Close();
    from_server_to_client.second->Close();
    from_client_to_server.first->Close();
    from_client_to_server.second->Close();
  };

  crypto.StartServer(
      kClientIdA, "endpoint_id", channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response](const std::string& endpoint_id) {
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });

  ASSERT_TRUE(
      read_started.WaitForNotificationWithTimeout(absl::Milliseconds(5000)));
  env.FastForward(absl::Seconds(15));

  ASSERT_TRUE(response.server_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.server_status, Response::Status::kFailed);
  EXPECT_TRUE(channel->IsClosed());
}

TEST(EncryptionRunnerTest, ClientTimesOut) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  Response response;
  absl::Notification read_started;
  auto channel = std::make_shared<TestBaseEndpointChannel>(
      from_server_to_client.first.get(), from_client_to_server.second.get(),
      std::vector<absl::Notification*>{&read_started});
  EncryptionRunner crypto;
  absl::Cleanup close_pipes = [&]() {
    from_server_to_client.first->Close();
    from_server_to_client.second->Close();
    from_client_to_server.first->Close();
    from_client_to_server.second->Close();
  };

  crypto.StartClient(
      kClientIdB, "endpoint_id", channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response](const std::string& endpoint_id) {
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });

  ASSERT_TRUE(
      read_started.WaitForNotificationWithTimeout(absl::Milliseconds(5000)));
  env.FastForward(absl::Seconds(15));

  ASSERT_TRUE(response.client_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(5000)));
  EXPECT_EQ(response.client_status, Response::Status::kFailed);
  EXPECT_TRUE(channel->IsClosed());
}

TEST(EncryptionRunnerTest, ClientWriteTimesOut) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  Response response;
  absl::Notification write_started;
  auto channel = std::make_shared<TestBaseEndpointChannel>(
      from_server_to_client.first.get(), from_client_to_server.second.get(),
      /*read_notifications=*/std::vector<absl::Notification*>{},
      &write_started);
  channel->Pause();
  EncryptionRunner crypto;
  absl::Cleanup close_channel = [&]() {
    channel->Close();
    from_server_to_client.first->Close();
    from_server_to_client.second->Close();
    from_client_to_server.first->Close();
    from_client_to_server.second->Close();
  };

  crypto.StartClient(
      kClientIdB, "endpoint_id", channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response](const std::string& endpoint_id) {
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });

  ASSERT_TRUE(write_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(15));

  ASSERT_TRUE(
      response.client_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(response.client_status, Response::Status::kFailed);
  EXPECT_TRUE(channel->IsClosed());
}

TEST(EncryptionRunnerTest, ServerCumulativeTimeoutAcrossMessages) {
  auto& env = MediumEnvironment::Instance();
  env.Start({.use_simulated_clock = true});
  absl::Cleanup env_stop = [&env] { env.Stop(); };

  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  Response response;
  absl::Notification read_1_started;
  absl::Notification read_3_started;
  auto server_channel = std::make_shared<TestBaseEndpointChannel>(
      from_client_to_server.first.get(), from_server_to_client.second.get(),
      std::vector<absl::Notification*>{&read_1_started, &read_3_started});
  auto client_channel = std::make_shared<TestBaseEndpointChannel>(
      from_server_to_client.first.get(), from_client_to_server.second.get());
  EncryptionRunner crypto;
  absl::Cleanup close_pipes = [&]() {
    from_server_to_client.first->Close();
    from_server_to_client.second->Close();
    from_client_to_server.first->Close();
    from_client_to_server.second->Close();
  };

  crypto.StartServer(
      kClientIdA, "endpoint_id", server_channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response](const std::string& endpoint_id) {
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });

  // Spend 10s waiting for Message 1.
  ASSERT_TRUE(
      read_1_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(10));
  EXPECT_FALSE(response.server_done.HasBeenNotified());

  // Send a valid UKEY2 Message 1 and wait for Server Init (Message 2).
  std::unique_ptr<securegcm::UKey2Handshake> client_handshake =
      securegcm::UKey2Handshake::ForInitiator(kCipher);
  ASSERT_NE(client_handshake, nullptr);
  std::unique_ptr<std::string> client_init =
      client_handshake->GetNextHandshakeMessage();
  ASSERT_NE(client_init, nullptr);
  ASSERT_TRUE(client_channel->Write(*client_init).Ok());

  ExceptionOr<ByteArray> server_init = client_channel->Read();
  ASSERT_TRUE(server_init.ok());

  // Wait for Message 3's ReadWithTimeout to arm its timer before advancing the
  // remaining 5s budget (15s total - 10s elapsed).
  ASSERT_TRUE(
      read_3_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  env.FastForward(absl::Seconds(5));

  ASSERT_TRUE(response.server_done.WaitForNotificationWithTimeout(
      absl::Seconds(5)));
  EXPECT_EQ(response.server_status, Response::Status::kFailed);
  EXPECT_TRUE(server_channel->IsClosed());
}

TEST(EncryptionRunnerTest, ServerAlertWriteFailsOnGarbageMessage1) {
  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  Response response;
  User user_a(/*reader=*/from_client_to_server.first.get(),
              /*writer=*/from_server_to_client.second.get());
  absl::Cleanup close_pipes = [&]() {
    from_server_to_client.first->Close();
    from_server_to_client.second->Close();
    from_client_to_server.first->Close();
    from_client_to_server.second->Close();
  };

  // Close the peer's read end so sending the UKEY2 alert fails.
  from_server_to_client.first->Close();

  user_a.crypto.StartServer(
      kClientIdA, "endpoint_id", user_a.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.server_status = Response::Status::kDone;
            response.server_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_a](const std::string& endpoint_id) {
            user_a.channel->Close();
            response.server_status = Response::Status::kFailed;
            response.server_done.Notify();
          },
      });

  // Client writes garbage instead of message 1.
  EXPECT_TRUE(from_client_to_server.second->Write("Garbage").Ok());

  ASSERT_TRUE(
      response.server_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(response.server_status, Response::Status::kFailed);
}

TEST(EncryptionRunnerTest, ClientAlertWriteFailsOnGarbageMessage2) {
  auto from_server_to_client = CreatePipe();
  auto from_client_to_server = CreatePipe();
  Response response;
  User user_b(/*reader=*/from_server_to_client.first.get(),
              /*writer=*/from_client_to_server.second.get());
  absl::Cleanup close_pipes = [&]() {
    from_server_to_client.first->Close();
    from_server_to_client.second->Close();
    from_client_to_server.first->Close();
    from_client_to_server.second->Close();
  };

  user_b.crypto.StartClient(
      kClientIdB, "endpoint_id", user_b.channel,
      {
          .on_success_cb = [&response](
                               const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            response.client_status = Response::Status::kDone;
            response.client_done.Notify();
          },
          .on_failure_cb = [&response,
                            &user_b](const std::string& endpoint_id) {
            user_b.channel->Close();
            response.client_status = Response::Status::kFailed;
            response.client_done.Notify();
          },
      });

  // Client sends message 1.
  auto client_init = from_client_to_server.first->Read(kChunkSize);
  ASSERT_TRUE(client_init.ok());

  // Close the peer's read end so sending the UKEY2 alert fails.
  from_client_to_server.first->Close();

  // Server writes garbage instead of message 2.
  EXPECT_TRUE(from_server_to_client.second->Write("Garbage").Ok());

  ASSERT_TRUE(
      response.client_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(response.client_status, Response::Status::kFailed);
}
}  // namespace
}  // namespace nearby::connections
