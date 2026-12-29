// Copyright 2026 Google LLC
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

#include "internal/platform/implementation/windows/ble_socket.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/ble_packet.h"
#include "connections/implementation/mediums/utils.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/weave/connection.h"
#include "proto/mediums/ble_frames.pb.h"

namespace nearby {
namespace windows {
namespace {

constexpr absl::string_view kServiceId = "com.google.nearby.sharing.test";

// In-memory bidirectional weave::Connection pair simulating a BLE GATT link
// with configurable MTU/packet size.
class InMemoryWeaveLink {
 public:
  InMemoryWeaveLink(int client_max_packet_size, int server_max_packet_size)
      : state_(std::make_shared<SharedState>(client_max_packet_size,
                                             server_max_packet_size)) {}

  ~InMemoryWeaveLink() {
    {
      absl::MutexLock lock(state_->mutex);
      state_->closed = true;
    }
    state_->executor.Shutdown();
  }

  struct SharedState {
    SharedState(int client_mtu, int server_mtu)
        : client_max_packet_size(client_mtu),
          server_max_packet_size(server_mtu) {}

    int client_max_packet_size;
    int server_max_packet_size;
    SingleThreadExecutor executor;
    absl::Mutex mutex;
    absl::CondVar callbacks_drained;
    bool closed ABSL_GUARDED_BY(mutex) = false;
    int in_flight_callbacks ABSL_GUARDED_BY(mutex) = 0;
    std::shared_ptr<weave::ConnectionCallback> client_cb ABSL_GUARDED_BY(mutex);
    std::shared_ptr<weave::ConnectionCallback> server_cb ABSL_GUARDED_BY(mutex);
  };

  class Endpoint : public weave::Connection {
   public:
    Endpoint(std::shared_ptr<SharedState> state, bool is_client)
        : state_(std::move(state)), is_client_(is_client) {}

    void Initialize(weave::ConnectionCallback callback) override {
      absl::MutexLock lock(state_->mutex);
      auto shared_cb =
          std::make_shared<weave::ConnectionCallback>(std::move(callback));
      if (is_client_) {
        state_->client_cb = std::move(shared_cb);
      } else {
        state_->server_cb = std::move(shared_cb);
      }
    }

    int GetMaxPacketSize() const override {
      return is_client_ ? state_->client_max_packet_size
                        : state_->server_max_packet_size;
    }

    void Transmit(std::string packet) override {
      std::shared_ptr<SharedState> state = state_;
      bool is_client = is_client_;
      // Deliver asynchronously like a real BLE GATT write/indication.
      state_->executor.Execute([state = std::move(state), is_client,
                                packet = std::move(packet)]() mutable {
        bool closed = false;
        std::shared_ptr<weave::ConnectionCallback> self_cb;
        {
          absl::MutexLock lock(state->mutex);
          closed = state->closed;
          self_cb = is_client ? state->client_cb : state->server_cb;
          if (self_cb != nullptr) {
            ++state->in_flight_callbacks;
          }
        }
        if (self_cb != nullptr) {
          if (self_cb->on_transmit_cb) {
            self_cb->on_transmit_cb(
                closed ? absl::AbortedError("Link closed") : absl::OkStatus());
          }
          absl::MutexLock lock(state->mutex);
          if (--state->in_flight_callbacks == 0) {
            state->callbacks_drained.SignalAll();
          }
        }
        if (closed) {
          return;
        }
        std::shared_ptr<weave::ConnectionCallback> peer_cb;
        {
          absl::MutexLock lock(state->mutex);
          if (!state->closed) {
            peer_cb = is_client ? state->server_cb : state->client_cb;
            if (peer_cb != nullptr) {
              ++state->in_flight_callbacks;
            }
          }
        }
        if (peer_cb != nullptr) {
          if (peer_cb->on_remote_transmit_cb) {
            peer_cb->on_remote_transmit_cb(std::move(packet));
          }
          absl::MutexLock lock(state->mutex);
          if (--state->in_flight_callbacks == 0) {
            state->callbacks_drained.SignalAll();
          }
        }
      });
    }

    void Close() override {
      bool should_notify_peer = false;
      std::shared_ptr<weave::ConnectionCallback> old_cb;
      {
        absl::MutexLock lock(state_->mutex);
        auto& self_cb = is_client_ ? state_->client_cb : state_->server_cb;
        old_cb = std::move(self_cb);
        if (!state_->closed) {
          state_->closed = true;
          should_notify_peer = true;
        }
        while (state_->in_flight_callbacks > 0 &&
               !state_->executor.IsRunningOnExecutor()) {
          state_->callbacks_drained.Wait(&state_->mutex);
        }
      }
      if (should_notify_peer) {
        std::shared_ptr<SharedState> state = state_;
        bool is_client = is_client_;
        state_->executor.Execute([state = std::move(state), is_client]() {
          std::shared_ptr<weave::ConnectionCallback> peer_cb;
          {
            absl::MutexLock lock(state->mutex);
            peer_cb = is_client ? state->server_cb : state->client_cb;
            if (peer_cb != nullptr) {
              ++state->in_flight_callbacks;
            }
          }
          if (peer_cb != nullptr) {
            if (peer_cb->on_disconnected_cb) {
              peer_cb->on_disconnected_cb();
            }
            absl::MutexLock lock(state->mutex);
            if (--state->in_flight_callbacks == 0) {
              state->callbacks_drained.SignalAll();
            }
          }
        });
      }
    }

   private:
    std::shared_ptr<SharedState> state_;
    bool is_client_;
  };

  std::unique_ptr<weave::Connection> CreateClientEndpoint() {
    return std::make_unique<Endpoint>(state_, /*is_client=*/true);
  }

  std::unique_ptr<weave::Connection> CreateServerEndpoint() {
    return std::make_unique<Endpoint>(state_, /*is_client=*/false);
  }

 private:
  std::shared_ptr<SharedState> state_;
};

// Direct weave::Connection fake for injecting raw Weave packets and observing
// Close() calls.
class FakeWeaveConnection : public weave::Connection {
 public:
  struct Observer {
    std::atomic<int> close_count{0};
    std::atomic<bool> fail_transmit{false};
    absl::Notification closed;
    absl::Mutex mutex;
    weave::ConnectionCallback callback ABSL_GUARDED_BY(mutex);
  };

  explicit FakeWeaveConnection(std::shared_ptr<Observer> observer)
      : observer_(std::move(observer)) {}

  void Initialize(weave::ConnectionCallback callback) override {
    absl::MutexLock lock(observer_->mutex);
    observer_->callback = std::move(callback);
  }

  int GetMaxPacketSize() const override { return 64; }

  void Transmit(std::string packet) override {
    absl::MutexLock lock(observer_->mutex);
    if (observer_->callback.on_transmit_cb) {
      observer_->callback.on_transmit_cb(
          observer_->fail_transmit.load() ? absl::InternalError("Transmit failed")
                                          : absl::OkStatus());
    }
  }

  void Close() override {
    if (observer_->close_count.fetch_add(1) == 0) {
      observer_->closed.Notify();
    }
  }

 private:
  std::shared_ptr<Observer> observer_;
};

class BleSocketTest : public ::testing::Test {
 protected:
  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
  }
};

TEST_F(BleSocketTest, ClientServerRoundTripFragmentedLegacyFraming) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      false);

  // Use MTU 244 (low byte 0xF4) on client and 20 (BLE default) on server so
  // large payloads require multi-packet Weave fragmentation.
  InMemoryWeaveLink link(/*client_max_packet_size=*/244,
                         /*server_max_packet_size=*/20);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/42, kServiceId,
      [&server_connected]() { server_connected.Notify(); });
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/99, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(client->GetRemotePeripheralId(), 99);
  EXPECT_EQ(server->GetRemotePeripheralId(), 42);

  // Send a payload much larger than 20 bytes in both directions.
  std::string client_payload(128, 'A');
  for (size_t i = 0; i < client_payload.size(); ++i) {
    client_payload[i] = static_cast<char>('a' + (i % 26));
  }
  ASSERT_TRUE(client->GetOutputStream().Write(client_payload).Ok());

  std::string server_received;
  while (server_received.size() < client_payload.size()) {
    ExceptionOr<ByteArray> chunk = server->GetInputStream().Read(32);
    ASSERT_TRUE(chunk.ok());
    server_received.append(chunk.result().AsStringView());
  }
  EXPECT_EQ(server_received, client_payload);

  std::string server_payload(95, 'Z');
  ASSERT_TRUE(server->GetOutputStream().Write(server_payload).Ok());

  std::string client_received;
  while (client_received.size() < server_payload.size()) {
    ExceptionOr<ByteArray> chunk = client->GetInputStream().Read(17);
    ASSERT_TRUE(chunk.ok());
    client_received.append(chunk.result().AsStringView());
  }
  EXPECT_EQ(client_received, server_payload);

  EXPECT_TRUE(client->Close().Ok());
  EXPECT_TRUE(server->Close().Ok());
}

TEST_F(BleSocketTest, ClientServerRoundTripRefactoredFraming) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      true);

  InMemoryWeaveLink link(/*client_max_packet_size=*/509,
                         /*server_max_packet_size=*/244);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); });
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  std::string raw_frame(600, 'R');
  ASSERT_TRUE(client->GetOutputStream().Write(raw_frame).Ok());

  std::string received;
  while (received.size() < raw_frame.size()) {
    ExceptionOr<ByteArray> chunk = server->GetInputStream().Read(200);
    ASSERT_TRUE(chunk.ok());
    received.append(chunk.result().AsStringView());
  }
  EXPECT_EQ(received, raw_frame);

  EXPECT_TRUE(client->Close().Ok());
  EXPECT_TRUE(server->Close().Ok());
}

TEST_F(BleSocketTest, RemoteCloseUnblocksRead) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      false);

  InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                         /*server_max_packet_size=*/64);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); });
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  absl::Notification read_done;
  ExceptionOr<ByteArray> read_result;
  SingleThreadExecutor reader_executor;
  reader_executor.Execute([&]() {
    read_result = server->GetInputStream().Read(16);
    read_done.Notify();
  });

  // Closing the client triggers disconnect on the server and unblocks Read().
  EXPECT_TRUE(client->Close().Ok());
  ASSERT_TRUE(read_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(read_result.ok());
  EXPECT_EQ(read_result.exception(), Exception::kIo);

  reader_executor.Shutdown();
  EXPECT_TRUE(server->Close().Ok());
}

TEST_F(BleSocketTest, ConnectFailsWhenRemoteNeverResponds) {
  InMemoryWeaveLink link(/*client_max_packet_size=*/20,
                         /*server_max_packet_size=*/20);
  // No server socket attached, so ConnectionConfirm never arrives.
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);
  EXPECT_FALSE(client->Connect(absl::Milliseconds(100)));
  EXPECT_FALSE(client->IsConnected());
}

TEST_F(BleSocketTest, ClosesSocketWhenReadBufferLimitExceededRefactoredFraming) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      true);

  InMemoryWeaveLink link(/*client_max_packet_size=*/244,
                         /*server_max_packet_size=*/244);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); },
      /*max_read_buffer_size=*/64);
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Send more bytes than `max_read_buffer_size` without reading on server.
  std::string oversized_payload(100, 'X');
  ASSERT_TRUE(client->GetOutputStream().Write(oversized_payload).Ok());

  // Server closes itself once the buffered limit is exceeded, so Read fails.
  ExceptionOr<ByteArray> result = server->GetInputStream().Read(16);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
  EXPECT_FALSE(server->IsConnected());

  EXPECT_TRUE(client->Close().Ok());
}

TEST_F(BleSocketTest, ClosesSocketWhenReadBufferLimitExceededLegacyFraming) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      false);

  InMemoryWeaveLink link(/*client_max_packet_size=*/244,
                         /*server_max_packet_size=*/244);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); },
      /*max_read_buffer_size=*/64);
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  std::string oversized_payload(100, 'Y');
  ASSERT_TRUE(client->GetOutputStream().Write(oversized_payload).Ok());

  ExceptionOr<ByteArray> result = server->GetInputStream().Read(16);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
  EXPECT_FALSE(server->IsConnected());

  EXPECT_TRUE(client->Close().Ok());
}

TEST_F(BleSocketTest, DestructorClosesConnectionAfterRemoteDisconnect) {
  auto observer = std::make_shared<FakeWeaveConnection::Observer>();
  absl::Notification server_connected;
  {
    std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
        std::make_unique<FakeWeaveConnection>(observer),
        /*remote_peripheral_id=*/1, kServiceId,
        [&server_connected]() { server_connected.Notify(); });
    // Complete Weave handshake so `OnWeaveDisconnected()` runs on remote
    // disconnect (ConnectionRequest: header=0x80, min_v=1, max_v=1, mtu=64).
    {
      absl::MutexLock lock(observer->mutex);
      ASSERT_TRUE(observer->callback.on_remote_transmit_cb != nullptr);
      observer->callback.on_remote_transmit_cb(
          std::string("\x80\x00\x01\x00\x01\x00\x40", 7));
    }
    ASSERT_TRUE(
        server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));
    ASSERT_TRUE(server->IsConnected());

    // Simulate a remote disconnect before the BleSocket is destroyed.
    {
      absl::MutexLock lock(observer->mutex);
      ASSERT_TRUE(observer->callback.on_disconnected_cb != nullptr);
      observer->callback.on_disconnected_cb();
    }
    ASSERT_TRUE(observer->closed.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_FALSE(server->IsConnected());
    ASSERT_EQ(observer->close_count.load(), 1);
  }
  // Destructor must still close the underlying weave::Connection even when
  // `closed_` was already set by `OnWeaveDisconnected()`.
  EXPECT_EQ(observer->close_count.load(), 2);
}

TEST_F(BleSocketTest, ProtocolErrorClosesSocketAndConnection) {
  auto observer = std::make_shared<FakeWeaveConnection::Observer>();
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      std::make_unique<FakeWeaveConnection>(observer),
      /*remote_peripheral_id=*/1, kServiceId, nullptr);

  // Deliver a truncated Weave ConnectionRequest control packet (header 0x80,
  // 1 payload byte instead of the required 6).
  {
    absl::MutexLock lock(observer->mutex);
    ASSERT_TRUE(observer->callback.on_remote_transmit_cb != nullptr);
    observer->callback.on_remote_transmit_cb(std::string("\x80\x01", 2));
  }

  ASSERT_TRUE(observer->closed.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_GE(observer->close_count.load(), 1);
  EXPECT_FALSE(server->IsConnected());
}

TEST_F(BleSocketTest, ConnectAfterCloseAndDoubleConnectReturnFalse) {
  InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                         /*server_max_packet_size=*/64);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); });
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(client->Connect(absl::Seconds(1)));

  EXPECT_TRUE(client->Close().Ok());
  EXPECT_FALSE(client->Connect(absl::Seconds(1)));
  EXPECT_TRUE(server->Close().Ok());
}

TEST_F(BleSocketTest, ReadZeroDoesNotBlockAndStreamCloseClearsBuffer) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      true);

  InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                         /*server_max_packet_size=*/64);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); });
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Read(0) on an open empty buffer returns immediately without blocking.
  ExceptionOr<ByteArray> zero_read = server->GetInputStream().Read(0);
  ASSERT_TRUE(zero_read.ok());
  EXPECT_TRUE(zero_read.result().Empty());

  // Buffer bytes on server, then close the input stream and verify buffered
  // bytes are cleared and subsequent reads fail with kIo.
  ASSERT_TRUE(client->GetOutputStream().Write("hello").Ok());
  ExceptionOr<ByteArray> first_byte = server->GetInputStream().Read(1);
  ASSERT_TRUE(first_byte.ok());
  EXPECT_EQ(first_byte.result().AsStringView(), "h");

  EXPECT_TRUE(server->GetInputStream().Close().Ok());
  ExceptionOr<ByteArray> after_close = server->GetInputStream().Read(4);
  EXPECT_FALSE(after_close.ok());
  EXPECT_EQ(after_close.exception(), Exception::kIo);
  EXPECT_FALSE(server->GetInputStream().Read(0).ok());

  EXPECT_TRUE(client->GetOutputStream().Close().Ok());
  EXPECT_EQ(client->GetOutputStream().Write("more").value, Exception::kIo);

  EXPECT_TRUE(client->Close().Ok());
  EXPECT_TRUE(server->Close().Ok());
}

TEST_F(BleSocketTest, ServerWithEmptyServiceIdAdoptsValidHash) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      false);

  InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                         /*server_max_packet_size=*/64);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1,
      /*service_id=*/"",
      [&server_connected]() { server_connected.Notify(); });
  std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, kServiceId);

  ASSERT_TRUE(client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  ASSERT_TRUE(client->GetOutputStream().Write("ping").Ok());
  ExceptionOr<ByteArray> server_read = server->GetInputStream().Read(4);
  ASSERT_TRUE(server_read.ok());
  EXPECT_EQ(server_read.result().AsStringView(), "ping");

  // Server echoes back using the adopted service ID hash.
  ASSERT_TRUE(server->GetOutputStream().Write("pong").Ok());
  ExceptionOr<ByteArray> client_read = client->GetInputStream().Read(4);
  ASSERT_TRUE(client_read.ok());
  EXPECT_EQ(client_read.result().AsStringView(), "pong");

  EXPECT_TRUE(client->Close().Ok());
  EXPECT_TRUE(server->Close().Ok());
}

TEST_F(BleSocketTest, ServerWithEmptyServiceIdRejectsInvalidIntroHash) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      false);

  InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                         /*server_max_packet_size=*/64);
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      link.CreateServerEndpoint(), /*remote_peripheral_id=*/1,
      /*service_id=*/"",
      [&server_connected]() { server_connected.Notify(); });

  // Use a raw refactored-mode client to send a control INTRODUCTION frame with
  // the reserved 0x000000 hash.
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      true);
  std::unique_ptr<BleSocket> raw_client = BleSocket::CreateClient(
      link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, "");
  ASSERT_TRUE(raw_client->Connect(absl::Seconds(5)));
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  ::location::nearby::mediums::SocketControlFrame intro_frame;
  intro_frame.set_type(
      ::location::nearby::mediums::SocketControlFrame::INTRODUCTION);
  intro_frame.mutable_introduction()->set_service_id_hash(
      std::string("\x00\x00\x00", 3));
  intro_frame.mutable_introduction()->set_socket_version(
      ::location::nearby::mediums::SocketVersion::V2);
  ASSERT_OK_AND_ASSIGN(
      connections::mediums::BlePacket control_packet,
      connections::mediums::BlePacket::CreateControlPacket(
          ByteArray(intro_frame.SerializeAsString())));

  ASSERT_TRUE(
      raw_client->GetOutputStream()
          .Write(ByteArray(control_packet).AsStringView())
          .Ok());
  ExceptionOr<ByteArray> result = server->GetInputStream().Read(1);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
  EXPECT_FALSE(server->IsConnected());

  EXPECT_TRUE(raw_client->Close().Ok());
}

TEST_F(BleSocketTest, MismatchedIntroHashAndDisconnectionControlCloseSocket) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      false);

  // Case 1: Mismatched service ID in INTRODUCTION closes the server socket.
  {
    InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                           /*server_max_packet_size=*/64);
    absl::Notification server_connected;
    std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
        link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
        [&server_connected]() { server_connected.Notify(); });
    std::unique_ptr<BleSocket> client = BleSocket::CreateClient(
        link.CreateClientEndpoint(), /*remote_peripheral_id=*/2,
        "com.google.nearby.other.service");

    ASSERT_TRUE(client->Connect(absl::Seconds(5)));
    ASSERT_TRUE(
        server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

    ExceptionOr<ByteArray> result = server->GetInputStream().Read(1);
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.exception(), Exception::kIo);
    EXPECT_FALSE(server->IsConnected());
    EXPECT_TRUE(client->Close().Ok());
  }

  // Case 2: Mismatched data packet is discarded; DISCONNECTION control frame
  // closes the socket.
  {
    InMemoryWeaveLink link(/*client_max_packet_size=*/64,
                           /*server_max_packet_size=*/64);
    absl::Notification server_connected;
    std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
        link.CreateServerEndpoint(), /*remote_peripheral_id=*/1, kServiceId,
        [&server_connected]() { server_connected.Notify(); });

    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        connections::config_package_nearby::nearby_connections_feature::
            kRefactorBleL2cap,
        true);
    std::unique_ptr<BleSocket> raw_client = BleSocket::CreateClient(
        link.CreateClientEndpoint(), /*remote_peripheral_id=*/2, "");
    ASSERT_TRUE(raw_client->Connect(absl::Seconds(5)));
    ASSERT_TRUE(
        server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

    ByteArray expected_hash = connections::Utils::Sha256Hash(
        std::string(kServiceId),
        connections::mediums::BlePacket::kServiceIdHashLength);
    ByteArray other_hash = connections::Utils::Sha256Hash(
        "com.google.nearby.other.service",
        connections::mediums::BlePacket::kServiceIdHashLength);

    ASSERT_OK_AND_ASSIGN(
        connections::mediums::BlePacket intro,
        connections::mediums::BlePacket::CreateControlIntroductionPacket(
            expected_hash));
    ASSERT_TRUE(
        raw_client->GetOutputStream().Write(ByteArray(intro).AsStringView()).Ok());

    ASSERT_OK_AND_ASSIGN(
        connections::mediums::BlePacket wrong_data,
        connections::mediums::BlePacket::CreateDataPacket(other_hash,
                                                          ByteArray("drop")));
    ASSERT_TRUE(raw_client->GetOutputStream()
                    .Write(ByteArray(wrong_data).AsStringView())
                    .Ok());

    ASSERT_OK_AND_ASSIGN(
        connections::mediums::BlePacket good_data,
        connections::mediums::BlePacket::CreateDataPacket(expected_hash,
                                                          ByteArray("keep")));
    ASSERT_TRUE(raw_client->GetOutputStream()
                    .Write(ByteArray(good_data).AsStringView())
                    .Ok());

    ExceptionOr<ByteArray> read_data = server->GetInputStream().Read(4);
    ASSERT_TRUE(read_data.ok());
    EXPECT_EQ(read_data.result().AsStringView(), "keep");

    ASSERT_OK_AND_ASSIGN(
        connections::mediums::BlePacket disconnect,
        connections::mediums::BlePacket::CreateControlDisconnectionPacket(
            expected_hash));
    ASSERT_TRUE(raw_client->GetOutputStream()
                    .Write(ByteArray(disconnect).AsStringView())
                    .Ok());

    ExceptionOr<ByteArray> after_disconnect = server->GetInputStream().Read(1);
    EXPECT_FALSE(after_disconnect.ok());
    EXPECT_EQ(after_disconnect.exception(), Exception::kIo);
    EXPECT_FALSE(server->IsConnected());
    EXPECT_TRUE(raw_client->Close().Ok());
  }
}

TEST_F(BleSocketTest, FailedWeaveWriteClosesSocket) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      connections::config_package_nearby::nearby_connections_feature::
          kRefactorBleL2cap,
      true);

  auto observer = std::make_shared<FakeWeaveConnection::Observer>();
  absl::Notification server_connected;
  std::unique_ptr<BleSocket> server = BleSocket::CreateServer(
      std::make_unique<FakeWeaveConnection>(observer),
      /*remote_peripheral_id=*/1, kServiceId,
      [&server_connected]() { server_connected.Notify(); });
  {
    absl::MutexLock lock(observer->mutex);
    ASSERT_TRUE(observer->callback.on_remote_transmit_cb != nullptr);
    observer->callback.on_remote_transmit_cb(
        std::string("\x80\x00\x01\x00\x01\x00\x40", 7));
  }
  ASSERT_TRUE(server_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

  observer->fail_transmit.store(true);
  EXPECT_EQ(server->GetOutputStream().Write("fail").value, Exception::kIo);
  ASSERT_TRUE(observer->closed.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(server->IsConnected());
  EXPECT_GE(observer->close_count.load(), 1);
}

}  // namespace
}  // namespace windows
}  // namespace nearby
