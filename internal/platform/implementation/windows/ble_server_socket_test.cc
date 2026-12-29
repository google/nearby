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

#include "internal/platform/implementation/windows/ble_server_socket.h"

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/ble_socket.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/weave/connection.h"

namespace nearby {
namespace windows {
namespace {

constexpr absl::string_view kServiceId = "com.google.nearby.sharing.test";

class FakeBluetoothAdapter : public api::BluetoothAdapter {
 public:
  bool SetStatus(Status status) override { return true; }
  bool IsEnabled() const override { return true; }
  ScanMode GetScanMode() const override { return ScanMode::kUnknown; }
  bool SetScanMode(ScanMode scan_mode) override { return true; }
  std::string GetName() const override { return "FakeAdapter"; }
  bool SetName(absl::string_view name, bool persist) override { return true; }
  MacAddress GetMacAddress() const override { return MacAddress(); }
};

class TrackingWeaveConnection : public weave::Connection {
 public:
  explicit TrackingWeaveConnection(std::shared_ptr<std::atomic<int>> closes)
      : closes_(std::move(closes)) {}

  void Initialize(weave::ConnectionCallback callback) override {}
  int GetMaxPacketSize() const override { return 64; }
  void Transmit(std::string packet) override {}
  void Close() override { closes_->fetch_add(1); }

 private:
  std::shared_ptr<std::atomic<int>> closes_;
};

std::unique_ptr<BleSocket> CreateTestSocket(
    api::ble::BlePeripheral::UniqueId peripheral_id,
    std::shared_ptr<std::atomic<int>> closes =
        std::make_shared<std::atomic<int>>(0)) {
  return BleSocket::CreateServer(
      std::make_unique<TrackingWeaveConnection>(std::move(closes)),
      peripheral_id, kServiceId, nullptr);
}

TEST(BleServerSocketTest, AcceptReturnsEnqueuedSocketsInFifoOrder) {
  FakeBluetoothAdapter adapter;
  BleServerSocket server_socket(&adapter);
  std::shared_ptr<BleServerSocket::AcceptQueue> queue =
      server_socket.GetAcceptQueue();

  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/101));
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/202));

  std::unique_ptr<api::ble::BleSocket> first = server_socket.Accept();
  std::unique_ptr<api::ble::BleSocket> second = server_socket.Accept();
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(first->GetRemotePeripheralId(), 101);
  EXPECT_EQ(second->GetRemotePeripheralId(), 202);
}

TEST(BleServerSocketTest, CloseUnblocksAcceptAndReturnsNullptr) {
  FakeBluetoothAdapter adapter;
  BleServerSocket server_socket(&adapter);

  absl::Notification accept_returned;
  std::unique_ptr<api::ble::BleSocket> accepted;
  SingleThreadExecutor accept_executor;
  accept_executor.Execute([&]() {
    accepted = server_socket.Accept();
    accept_returned.Notify();
  });

  EXPECT_TRUE(server_socket.Close().Ok());
  ASSERT_TRUE(accept_returned.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(accepted, nullptr);
  accept_executor.Shutdown();
}

TEST(BleServerSocketTest, EnqueueAfterCloseClosesIncomingSocket) {
  FakeBluetoothAdapter adapter;
  BleServerSocket server_socket(&adapter);
  std::shared_ptr<BleServerSocket::AcceptQueue> queue =
      server_socket.GetAcceptQueue();

  EXPECT_TRUE(server_socket.Close().Ok());

  auto closes = std::make_shared<std::atomic<int>>(0);
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/303, closes));
  EXPECT_GE(closes->load(), 1);
}

TEST(BleServerSocketTest, EnqueueBeyondMaxPendingSocketsClosesExcessSocket) {
  FakeBluetoothAdapter adapter;
  BleServerSocket server_socket(&adapter, /*max_pending_sockets=*/2);
  std::shared_ptr<BleServerSocket::AcceptQueue> queue =
      server_socket.GetAcceptQueue();

  auto closes_1 = std::make_shared<std::atomic<int>>(0);
  auto closes_2 = std::make_shared<std::atomic<int>>(0);
  auto closes_3 = std::make_shared<std::atomic<int>>(0);
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/1, closes_1));
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/2, closes_2));
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/3, closes_3));

  EXPECT_EQ(closes_1->load(), 0);
  EXPECT_EQ(closes_2->load(), 0);
  EXPECT_GE(closes_3->load(), 1);

  std::unique_ptr<api::ble::BleSocket> first = server_socket.Accept();
  std::unique_ptr<api::ble::BleSocket> second = server_socket.Accept();
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(first->GetRemotePeripheralId(), 1);
  EXPECT_EQ(second->GetRemotePeripheralId(), 2);
}

TEST(BleServerSocketTest, CloseDrainsPendingSocketsAndInvokesNotifierOnce) {
  FakeBluetoothAdapter adapter;
  BleServerSocket server_socket(&adapter);
  std::shared_ptr<BleServerSocket::AcceptQueue> queue =
      server_socket.GetAcceptQueue();

  std::atomic<int> notifier_calls{0};
  server_socket.SetCloseNotifier([&]() { notifier_calls.fetch_add(1); });

  auto closes_1 = std::make_shared<std::atomic<int>>(0);
  auto closes_2 = std::make_shared<std::atomic<int>>(0);
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/10, closes_1));
  queue->Enqueue(CreateTestSocket(/*peripheral_id=*/20, closes_2));

  EXPECT_TRUE(server_socket.Close().Ok());
  EXPECT_TRUE(server_socket.Close().Ok());

  EXPECT_GE(closes_1->load(), 1);
  EXPECT_GE(closes_2->load(), 1);
  EXPECT_EQ(notifier_calls.load(), 1);
}

}  // namespace
}  // namespace windows
}  // namespace nearby
