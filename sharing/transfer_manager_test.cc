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

#include "sharing/transfer_manager.h"

#include <memory>
#include <string>

#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/test/fake_clock.h"
#include "internal/test/test_single_thread_executor.h"
#include "sharing/nearby_connections_types.h"

namespace nearby {
namespace sharing {
namespace {

constexpr absl::string_view kEndpointId = "endpoint";
constexpr absl::Duration kNotificationTimeout = absl::Milliseconds(200);

TEST(TransferManager, MediumUpgradeSuccess) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  ASSERT_FALSE(transfer_manager.StartTransfer());
  transfer_manager.OnMediumQualityChanged(Medium::kWifiLan);
  ASSERT_TRUE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_TRUE(is_called);
  ASSERT_FALSE(transfer_manager.StartTransfer());
  executor.Shutdown();
}

TEST(TransferManager, MediumUpgradeSuccessWifiAwareR4) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  transfer_manager.OnMediumQualityChanged(Medium::kWifiAwareR4);
  ASSERT_TRUE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  EXPECT_TRUE(is_called);
  EXPECT_FALSE(transfer_manager.StartTransfer());
  executor.Shutdown();
}

TEST(TransferManager, SendAfterMediumUpgradeSuccess) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  transfer_manager.OnMediumQualityChanged(Medium::kWebRtc);
  ASSERT_TRUE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_TRUE(is_called);
  is_called = false;
  transfer_manager.Send(std::make_unique<Payload>());
  ASSERT_TRUE(is_called);
  executor.Shutdown();
}

TEST(TransferManager, MediumUpgradeFailed) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  transfer_manager.OnMediumQualityChanged(Medium::kBluetooth);
  ASSERT_FALSE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_FALSE(is_called);
  executor.Shutdown();
}

TEST(TransferManager, MediumUpgradeTimeout) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  fake_clock.FastForward(TransferManager::kMediumUpgradeTimeout);

  ASSERT_TRUE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_TRUE(is_called);
  executor.Shutdown();
}

TEST(TransferManager, CancelStartedTransfer) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  fake_clock.FastForward(absl::Seconds(5));
  ASSERT_TRUE(transfer_manager.CancelTransfer());

  ASSERT_FALSE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_FALSE(is_called);
  executor.Shutdown();
}

TEST(TransferManager, CancelTimedOutMediumUpgrade) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  ASSERT_FALSE(is_called);
  ASSERT_TRUE(transfer_manager.StartTransfer());
  fake_clock.FastForward(TransferManager::kMediumUpgradeTimeout);

  ASSERT_TRUE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_TRUE(is_called);
  ASSERT_FALSE(transfer_manager.CancelTransfer());
  executor.Shutdown();
}

TEST(TransferManager, MediumUpgradeBeforeStartTransfer) {
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  absl::Notification notification;
  bool is_called = false;

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
        if (!notification.HasBeenNotified()) {
          notification.Notify();
        }
      }};
  transfer_manager.Send(std::make_unique<Payload>());

  transfer_manager.OnMediumQualityChanged(Medium::kWifiLan);

  ASSERT_TRUE(
      notification.WaitForNotificationWithTimeout(kNotificationTimeout));
  ASSERT_TRUE(is_called);
  executor.Shutdown();
}

TEST(TransferManager, ExecutorShutdownDrainsInFlightTimeoutBeforeDestruction) {
  absl::Notification blocker_started;
  absl::Notification release_blocker;
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  bool is_called = false;

  executor.Execute([&]() {
    blocker_started.Notify();
    release_blocker.WaitForNotification();
  });
  if (!blocker_started.WaitForNotificationWithTimeout(absl::Seconds(5))) {
    release_blocker.Notify();
    executor.Shutdown();
    FAIL() << "Timed out waiting for blocker task to start";
  }

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        is_called = true;
      }};
  transfer_manager.Send(std::make_unique<Payload>());
  if (!transfer_manager.StartTransfer()) {
    release_blocker.Notify();
    executor.Shutdown();
    FAIL() << "StartTransfer failed unexpectedly";
  }

  fake_clock.FastForward(TransferManager::kMediumUpgradeTimeout);
  release_blocker.Notify();
  executor.Shutdown();
  EXPECT_TRUE(is_called);
}

TEST(TransferManager, StaleExpiredTimeoutDoesNotCancelReplacementTransfer) {
  absl::Notification blocker_started;
  absl::Notification release_blocker;
  FakeClock fake_clock;
  TestSingleThreadExecutor executor(&fake_clock);
  int send_count = 0;

  executor.Execute([&]() {
    blocker_started.Notify();
    release_blocker.WaitForNotification();
  });
  if (!blocker_started.WaitForNotificationWithTimeout(absl::Seconds(5))) {
    release_blocker.Notify();
    executor.Shutdown();
    FAIL() << "Timed out waiting for blocker task to start";
  }

  TransferManager transfer_manager{
      &executor, kEndpointId,
      [&](absl::string_view endpoint_id, std::unique_ptr<Payload> payload) {
        ++send_count;
      }};
  transfer_manager.Send(std::make_unique<Payload>());
  if (!transfer_manager.StartTransfer()) {
    release_blocker.Notify();
    executor.Shutdown();
    FAIL() << "StartTransfer failed unexpectedly";
  }

  // Expire Timer 1 while `executor` is blocked, then restart the transfer with
  // a fresh timeout window before Timer 1's queued callback executes.
  fake_clock.FastForward(TransferManager::kMediumUpgradeTimeout);
  EXPECT_TRUE(transfer_manager.CancelTransfer());
  if (!transfer_manager.StartTransfer()) {
    release_blocker.Notify();
    executor.Shutdown();
    FAIL() << "Second StartTransfer failed unexpectedly";
  }

  release_blocker.Notify();
  EXPECT_TRUE(executor.SyncWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(send_count, 0);

  fake_clock.FastForward(TransferManager::kMediumUpgradeTimeout);
  EXPECT_TRUE(executor.SyncWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(send_count, 1);
  executor.Shutdown();
}

}  // namespace
}  // namespace sharing
}  // namespace nearby
