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

#include "internal/platform/implementation/shared/single_thread_executor.h"

#include <atomic>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "internal/platform/runnable.h"

namespace nearby::shared {
namespace {

using ::testing::ElementsAre;

constexpr absl::Duration kWaitTimeout = absl::Seconds(5);

bool WaitUntilInShutdown(const SingleThreadExecutor& executor,
                         absl::Duration timeout) {
  absl::Time deadline = absl::Now() + timeout;
  while (!executor.InShutdown()) {
    if (absl::Now() >= deadline) {
      return false;
    }
    absl::SleepFor(absl::Milliseconds(1));
  }
  return true;
}

TEST(SingleThreadExecutorTest, InitialStateIsNotInShutdown) {
  SingleThreadExecutor single_executor;

  EXPECT_FALSE(single_executor.InShutdown());
}

TEST(SingleThreadExecutorTest, ExecutesTasksSequentiallyAndShutsDown) {
  std::vector<int> executed_order;
  absl::Notification all_done;
  SingleThreadExecutor executor;

  executor.Execute([&]() { executed_order.push_back(0); });
  executor.Execute([&]() { executed_order.push_back(1); });
  executor.Execute([&]() {
    executed_order.push_back(2);
    all_done.Notify();
  });
  ASSERT_TRUE(all_done.WaitForNotificationWithTimeout(kWaitTimeout));
  executor.Shutdown();

  EXPECT_TRUE(executor.InShutdown());
  EXPECT_THAT(executed_order, ElementsAre(0, 1, 2));
}

TEST(SingleThreadExecutorTest, DelayedExecuteAndIsRunningOnExecutor) {
  SingleThreadExecutor executor;
  SingleThreadExecutor other_executor;
  absl::Notification delayed_done;
  std::atomic<bool> on_executor_in_execute = false;
  std::atomic<bool> on_other_in_execute = true;
  std::atomic<bool> on_executor_in_delayed = false;
  std::atomic<bool> on_other_in_delayed = true;
  std::vector<int> immediate_order;

  EXPECT_FALSE(executor.IsRunningOnExecutor());
  EXPECT_FALSE(executor.DelayedExecute(absl::ZeroDuration(), nullptr));
  EXPECT_FALSE(executor.DelayedExecute(absl::Milliseconds(10), nullptr));
  EXPECT_TRUE(executor.Execute([&]() {
    on_executor_in_execute.store(executor.IsRunningOnExecutor(),
                                 std::memory_order_relaxed);
    on_other_in_execute.store(other_executor.IsRunningOnExecutor(),
                              std::memory_order_relaxed);
    immediate_order.push_back(1);
  }));
  EXPECT_TRUE(executor.DelayedExecute(
      absl::ZeroDuration(), [&]() { immediate_order.push_back(2); }));
  EXPECT_TRUE(executor.DelayedExecute(
      -absl::Seconds(1), [&]() { immediate_order.push_back(3); }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Milliseconds(10), [&]() {
    on_executor_in_delayed.store(executor.IsRunningOnExecutor(),
                                 std::memory_order_relaxed);
    on_other_in_delayed.store(other_executor.IsRunningOnExecutor(),
                              std::memory_order_relaxed);
    delayed_done.Notify();
  }));
  ASSERT_TRUE(delayed_done.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_THAT(immediate_order, ElementsAre(1, 2, 3));
  EXPECT_TRUE(on_executor_in_execute.load(std::memory_order_relaxed));
  EXPECT_FALSE(on_other_in_execute.load(std::memory_order_relaxed));
  EXPECT_TRUE(on_executor_in_delayed.load(std::memory_order_relaxed));
  EXPECT_FALSE(on_other_in_delayed.load(std::memory_order_relaxed));

  executor.Shutdown();
  EXPECT_FALSE(executor.DelayedExecute(absl::ZeroDuration(), []() {}));
  EXPECT_FALSE(executor.DelayedExecute(absl::Milliseconds(10), []() {}));
  EXPECT_FALSE(executor.IsRunningOnExecutor());
}

TEST(SingleThreadExecutorTest,
     DelayedExecuteDrainsNonPositiveAndCancelsPositiveAndClampedOnShutdown) {
  SingleThreadExecutor executor;
  absl::Notification task_started;
  absl::Notification allow_finish;
  std::atomic<bool> zero_delay_ran = false;
  std::atomic<bool> negative_delay_ran = false;
  std::atomic<bool> positive_delay_ran = false;
  std::atomic<bool> large_delay_ran = false;
  std::atomic<bool> infinite_delay_ran = false;

  ASSERT_TRUE(executor.Execute([&]() {
    task_started.Notify();
    allow_finish.WaitForNotificationWithTimeout(kWaitTimeout);
  }));
  ASSERT_TRUE(task_started.WaitForNotificationWithTimeout(kWaitTimeout));

  EXPECT_TRUE(executor.DelayedExecute(absl::ZeroDuration(), [&]() {
    zero_delay_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.DelayedExecute(-absl::Milliseconds(5), [&]() {
    negative_delay_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Seconds(10), [&]() {
    positive_delay_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Hours(24 * 30), [&]() {
    large_delay_ran.store(true, std::memory_order_relaxed);
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::InfiniteDuration(), [&]() {
    infinite_delay_ran.store(true, std::memory_order_relaxed);
  }));

  allow_finish.Notify();
  executor.Shutdown();

  EXPECT_TRUE(zero_delay_ran.load(std::memory_order_relaxed));
  EXPECT_TRUE(negative_delay_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(positive_delay_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(large_delay_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(infinite_delay_ran.load(std::memory_order_relaxed));
}

TEST(SingleThreadExecutorTest,
     ReentrantSubmissionsAndIsRunningOnExecutorDuringShutdown) {
  absl::Notification task_started;
  absl::Notification shutdown_entered;
  std::atomic<bool> on_executor_during_shutdown = false;
  std::atomic<bool> reentrant_execute_result = true;
  std::atomic<bool> reentrant_delayed_result = true;
  std::atomic<bool> reentrant_ran = false;
  SingleThreadExecutor executor;
  SingleThreadExecutor shutdown_runner;

  ASSERT_TRUE(executor.Execute([&]() {
    task_started.Notify();
    shutdown_entered.WaitForNotificationWithTimeout(kWaitTimeout);
    on_executor_during_shutdown.store(executor.IsRunningOnExecutor(),
                                      std::memory_order_relaxed);
    reentrant_execute_result.store(
        executor.Execute(
            [&]() { reentrant_ran.store(true, std::memory_order_relaxed); }),
        std::memory_order_relaxed);
    reentrant_delayed_result.store(
        executor.DelayedExecute(
            absl::Milliseconds(10),
            [&]() { reentrant_ran.store(true, std::memory_order_relaxed); }),
        std::memory_order_relaxed);
  }));
  ASSERT_TRUE(task_started.WaitForNotificationWithTimeout(kWaitTimeout));

  shutdown_runner.Execute([&]() { executor.Shutdown(); });
  ASSERT_TRUE(WaitUntilInShutdown(executor, kWaitTimeout));

  shutdown_entered.Notify();
  shutdown_runner.Shutdown();
  executor.Shutdown();

  EXPECT_TRUE(on_executor_during_shutdown.load(std::memory_order_relaxed));
  EXPECT_FALSE(reentrant_execute_result.load(std::memory_order_relaxed));
  EXPECT_FALSE(reentrant_delayed_result.load(std::memory_order_relaxed));
  EXPECT_FALSE(reentrant_ran.load(std::memory_order_relaxed));
  EXPECT_FALSE(executor.IsRunningOnExecutor());
}

}  // namespace
}  // namespace nearby::shared
