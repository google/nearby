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

#include "internal/platform/implementation/windows/single_thread_executor.h"

#include <atomic>
#include <optional>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace nearby::windows {
namespace {

using ::testing::ElementsAre;

constexpr absl::Duration kWaitTimeout = absl::Seconds(5);

bool WaitUntilStopped(SingleThreadExecutor& executor, absl::Duration timeout) {
  absl::Time deadline = absl::Now() + timeout;
  while (executor.Execute([]() {})) {
    if (absl::Now() >= deadline) {
      return false;
    }
    absl::SleepFor(absl::Milliseconds(1));
  }
  return true;
}

TEST(WindowsSingleThreadExecutorTest, IsRunningOnExecutorMatchesActiveWorker) {
  absl::Notification execute_done;
  absl::Notification delayed_done;
  std::atomic<bool> on_executor_in_execute = false;
  std::atomic<bool> on_other_in_execute = true;
  std::atomic<bool> on_executor_in_delayed = false;
  std::atomic<bool> on_other_in_delayed = true;
  SingleThreadExecutor other_executor;
  SingleThreadExecutor executor;

  EXPECT_FALSE(executor.IsRunningOnExecutor());

  EXPECT_TRUE(executor.Execute([&]() {
    on_executor_in_execute.store(executor.IsRunningOnExecutor(),
                                 std::memory_order_relaxed);
    on_other_in_execute.store(other_executor.IsRunningOnExecutor(),
                              std::memory_order_relaxed);
    execute_done.Notify();
  }));
  ASSERT_TRUE(execute_done.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_TRUE(on_executor_in_execute.load(std::memory_order_relaxed));
  EXPECT_FALSE(on_other_in_execute.load(std::memory_order_relaxed));

  EXPECT_TRUE(executor.DelayedExecute(absl::Milliseconds(20), [&]() {
    on_executor_in_delayed.store(executor.IsRunningOnExecutor(),
                                 std::memory_order_relaxed);
    on_other_in_delayed.store(other_executor.IsRunningOnExecutor(),
                              std::memory_order_relaxed);
    delayed_done.Notify();
  }));
  ASSERT_TRUE(delayed_done.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_TRUE(on_executor_in_delayed.load(std::memory_order_relaxed));
  EXPECT_FALSE(on_other_in_delayed.load(std::memory_order_relaxed));

  executor.Shutdown();
  EXPECT_FALSE(executor.IsRunningOnExecutor());
}

TEST(WindowsSingleThreadExecutorTest,
     DelayedExecuteHandlesZeroNegativeClampedEmptyAndShutdown) {
  absl::Notification immediate_done;
  std::vector<int> immediate_order;
  absl::Notification sub_ms_done;
  absl::Notification fence_done;
  std::atomic<bool> canceled_task_ran = false;
  std::atomic<bool> large_delay_ran = false;
  std::atomic<bool> infinite_delay_ran = false;
  SingleThreadExecutor executor;

  EXPECT_FALSE(executor.DelayedExecute(absl::ZeroDuration(), nullptr));
  EXPECT_FALSE(executor.DelayedExecute(absl::Milliseconds(50), nullptr));
  EXPECT_TRUE(executor.Execute([&]() {
    immediate_order.push_back(1);
    if (immediate_order.size() == 3) {
      immediate_done.Notify();
    }
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::ZeroDuration(), [&]() {
    immediate_order.push_back(2);
    if (immediate_order.size() == 3) {
      immediate_done.Notify();
    }
  }));
  EXPECT_TRUE(executor.DelayedExecute(-absl::Seconds(1), [&]() {
    immediate_order.push_back(3);
    if (immediate_order.size() == 3) {
      immediate_done.Notify();
    }
  }));
  ASSERT_TRUE(immediate_done.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_THAT(immediate_order, ElementsAre(1, 2, 3));

  EXPECT_TRUE(executor.DelayedExecute(absl::Microseconds(500),
                                      [&]() { sub_ms_done.Notify(); }));
  ASSERT_TRUE(sub_ms_done.WaitForNotificationWithTimeout(kWaitTimeout));

  EXPECT_TRUE(executor.DelayedExecute(absl::Seconds(10), [&]() {
    canceled_task_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Hours(24 * 30), [&]() {
    large_delay_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::InfiniteDuration(), [&]() {
    infinite_delay_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.Execute([&]() { fence_done.Notify(); }));
  ASSERT_TRUE(fence_done.WaitForNotificationWithTimeout(kWaitTimeout));
  executor.Shutdown();

  EXPECT_FALSE(executor.DelayedExecute(absl::ZeroDuration(), []() {}));
  EXPECT_FALSE(executor.DelayedExecute(-absl::Seconds(1), []() {}));
  EXPECT_FALSE(executor.DelayedExecute(absl::Milliseconds(10), []() {}));
  EXPECT_FALSE(executor.DelayedExecute(absl::ZeroDuration(), nullptr));
  EXPECT_FALSE(canceled_task_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(large_delay_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(infinite_delay_ran.load(std::memory_order_relaxed));
}

TEST(WindowsSingleThreadExecutorTest,
     DelayedExecuteOrdersShorterDelayBeforeLongerDelay) {
  absl::Notification all_done;
  std::vector<int> executed;
  SingleThreadExecutor executor;

  EXPECT_TRUE(executor.DelayedExecute(absl::Milliseconds(250), [&]() {
    executed.push_back(2);
    if (executed.size() == 2) {
      all_done.Notify();
    }
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Milliseconds(20), [&]() {
    executed.push_back(1);
    if (executed.size() == 2) {
      all_done.Notify();
    }
  }));

  ASSERT_TRUE(all_done.WaitForNotificationWithTimeout(kWaitTimeout));
  executor.Shutdown();
  EXPECT_THAT(executed, ElementsAre(1, 2));
}

TEST(WindowsSingleThreadExecutorTest,
     ShutdownDrainsQueuedImmediateTasksAndRejectsPostShutdownExecute) {
  absl::Notification first_started;
  absl::Notification release_first;
  absl::Notification shutdown_returned;
  std::vector<int> executed;
  std::atomic<bool> canceled_delayed_ran = false;
  SingleThreadExecutor executor;
  SingleThreadExecutor shutdown_runner;

  EXPECT_FALSE(executor.Execute(nullptr));
  EXPECT_TRUE(executor.Execute([&]() {
    first_started.Notify();
    release_first.WaitForNotificationWithTimeout(kWaitTimeout);
    executed.push_back(1);
  }));
  ASSERT_TRUE(first_started.WaitForNotificationWithTimeout(kWaitTimeout));

  EXPECT_TRUE(executor.Execute([&]() { executed.push_back(2); }));
  EXPECT_TRUE(executor.DelayedExecute(absl::ZeroDuration(),
                                      [&]() { executed.push_back(3); }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Seconds(10), [&]() {
    canceled_delayed_ran.store(true, std::memory_order_relaxed);
  }));

  ASSERT_TRUE(shutdown_runner.Execute([&]() {
    executor.Shutdown();
    shutdown_returned.Notify();
  }));
  ASSERT_TRUE(WaitUntilStopped(executor, kWaitTimeout));
  EXPECT_FALSE(shutdown_returned.HasBeenNotified());

  release_first.Notify();
  ASSERT_TRUE(shutdown_returned.WaitForNotificationWithTimeout(kWaitTimeout));
  // Repeated Shutdown() calls should be a safe no-op.
  executor.Shutdown();
  shutdown_runner.Shutdown();

  EXPECT_THAT(executed, ElementsAre(1, 2, 3));
  EXPECT_FALSE(canceled_delayed_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(executor.Execute([]() {}));
}

TEST(WindowsSingleThreadExecutorTest,
     DestructorDrainsQueuedImmediateTasksAndCancelsDelayedTasks) {
  absl::Notification first_started;
  absl::Notification release_first;
  absl::Notification destroy_started;
  absl::Notification destroy_returned;
  std::vector<int> executed;
  std::atomic<bool> canceled_delayed_ran = false;
  std::optional<SingleThreadExecutor> executor;
  SingleThreadExecutor destroy_runner;
  executor.emplace();

  EXPECT_TRUE(executor->Execute([&]() {
    first_started.Notify();
    release_first.WaitForNotificationWithTimeout(kWaitTimeout);
    executed.push_back(1);
  }));
  ASSERT_TRUE(first_started.WaitForNotificationWithTimeout(kWaitTimeout));

  EXPECT_TRUE(executor->Execute([&]() { executed.push_back(2); }));
  EXPECT_TRUE(executor->DelayedExecute(absl::ZeroDuration(),
                                       [&]() { executed.push_back(3); }));
  EXPECT_TRUE(executor->DelayedExecute(absl::Seconds(10), [&]() {
    canceled_delayed_ran.store(true, std::memory_order_relaxed);
  }));

  ASSERT_TRUE(destroy_runner.Execute([&]() {
    destroy_started.Notify();
    executor.reset();
    destroy_returned.Notify();
  }));
  ASSERT_TRUE(destroy_started.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_FALSE(destroy_returned.WaitForNotificationWithTimeout(
      absl::Milliseconds(20)));

  release_first.Notify();
  ASSERT_TRUE(destroy_returned.WaitForNotificationWithTimeout(kWaitTimeout));
  destroy_runner.Shutdown();

  EXPECT_THAT(executed, ElementsAre(1, 2, 3));
  EXPECT_FALSE(canceled_delayed_ran.load(std::memory_order_relaxed));
}

}  // namespace
}  // namespace nearby::windows
