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

#include "internal/test/fake_single_thread_executor.h"

#include <atomic>
#include <memory>
#include <thread>  // NOLINT(build/c++11)
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

namespace nearby {
namespace {

using ::testing::ElementsAre;

TEST(FakeSingleThreadExecutorTest, ExecuteDefersUntilRunAllExecutables) {
  int count = 0;
  bool on_executor_in_named = false;
  bool on_executor_in_unnamed = false;
  bool on_executor_in_delayed = false;
  FakeSingleThreadExecutor executor;

  EXPECT_FALSE(executor.IsRunningOnExecutor());
  EXPECT_FALSE(executor.Execute(nullptr));
  EXPECT_FALSE(executor.Execute("empty", nullptr));
  EXPECT_FALSE(executor.DelayedExecute(absl::Seconds(1), nullptr));
  EXPECT_TRUE(executor.Execute("first", [&]() {
    on_executor_in_named = executor.IsRunningOnExecutor();
    count += 1;
  }));
  EXPECT_TRUE(executor.Execute([&]() {
    on_executor_in_unnamed = executor.IsRunningOnExecutor();
    count *= 10;
  }));
  EXPECT_TRUE(executor.DelayedExecute(absl::Seconds(1), [&]() {
    on_executor_in_delayed = executor.IsRunningOnExecutor();
    count += 5;
  }));
  EXPECT_EQ(count, 0);
  EXPECT_FALSE(executor.IsRunningOnExecutor());

  executor.RunAllExecutables();
  EXPECT_EQ(count, 15);
  EXPECT_TRUE(on_executor_in_named);
  EXPECT_TRUE(on_executor_in_unnamed);
  EXPECT_TRUE(on_executor_in_delayed);
  EXPECT_FALSE(executor.IsRunningOnExecutor());
}

TEST(FakeSingleThreadExecutorTest, ExecuteImmediatelyRunsNonEmptyTasks) {
  int count = 0;
  FakeSingleThreadExecutor executor;
  executor.SetRunExecutablesImmediately(true);

  EXPECT_FALSE(executor.Execute(nullptr));
  EXPECT_FALSE(executor.Execute("empty", nullptr));
  EXPECT_TRUE(executor.Execute("immediate", [&count]() { count = 42; }));
  EXPECT_EQ(count, 42);
}

TEST(FakeSingleThreadExecutorTest, ShutdownRunsPendingTasksAndRejectsNewWork) {
  int count = 0;
  FakeSingleThreadExecutor executor;

  EXPECT_TRUE(executor.Execute([&count]() { count += 1; }));
  EXPECT_TRUE(
      executor.DelayedExecute(absl::Seconds(5), [&count]() { count += 2; }));
  EXPECT_EQ(count, 0);

  executor.Shutdown();
  EXPECT_EQ(count, 3);
  EXPECT_FALSE(executor.Execute([]() {}));
  EXPECT_FALSE(executor.Execute("post", []() {}));
  EXPECT_FALSE(executor.DelayedExecute(absl::Seconds(1), []() {}));
}

TEST(FakeSingleThreadExecutorTest, ReentrantExecuteAndRunAllExecutables) {
  FakeSingleThreadExecutor executor;
  executor.SetRunExecutablesImmediately(true);
  std::vector<int> order;
  bool on_executor_before_nested = false;
  bool on_executor_in_nested = false;
  bool on_executor_after_nested = false;

  EXPECT_TRUE(executor.Execute([&]() {
    on_executor_before_nested = executor.IsRunningOnExecutor();
    order.push_back(1);
    EXPECT_TRUE(executor.Execute([&]() {
      on_executor_in_nested = executor.IsRunningOnExecutor();
      order.push_back(2);
    }));
    on_executor_after_nested = executor.IsRunningOnExecutor();
    order.push_back(3);
  }));

  EXPECT_THAT(order, ElementsAre(1, 2, 3));
  EXPECT_TRUE(on_executor_before_nested);
  EXPECT_TRUE(on_executor_in_nested);
  EXPECT_TRUE(on_executor_after_nested);
  EXPECT_FALSE(executor.IsRunningOnExecutor());
}

TEST(FakeSingleThreadExecutorTest,
     ShutdownAndDestroyWaitForInFlightTaskOnAnotherThread) {
  auto executor = std::make_unique<FakeSingleThreadExecutor>();
  FakeSingleThreadExecutor* raw_executor = executor.get();
  absl::Notification task_started;
  absl::Notification check_on_executor;
  absl::Notification checked_on_executor;
  absl::Notification allow_finish;
  absl::Notification shutdown_started;
  absl::Notification shutdown_finished;
  std::atomic<bool> task_finished = false;
  std::atomic<bool> on_executor_before_wait = false;
  std::atomic<bool> on_executor_while_shutdown_waiting = false;

  EXPECT_TRUE(raw_executor->Execute([&]() {
    on_executor_before_wait.store(raw_executor->IsRunningOnExecutor(),
                                  std::memory_order_relaxed);
    task_started.Notify();
    check_on_executor.WaitForNotification();
    // Acquiring and releasing the internal mutex on the active thread must not
    // spuriously wake the thread blocked in Shutdown().
    on_executor_while_shutdown_waiting.store(
        raw_executor->IsRunningOnExecutor(), std::memory_order_relaxed);
    checked_on_executor.Notify();
    allow_finish.WaitForNotification();
    task_finished.store(true, std::memory_order_release);
  }));

  std::thread runner([&]() { raw_executor->RunAllExecutables(); });
  ASSERT_TRUE(task_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(raw_executor->IsRunningOnExecutor());

  std::thread destroyer([&]() {
    shutdown_started.Notify();
    executor->Shutdown();
    executor.reset();
    shutdown_finished.Notify();
  });
  ASSERT_TRUE(
      shutdown_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(
      shutdown_finished.WaitForNotificationWithTimeout(absl::Milliseconds(20)));

  check_on_executor.Notify();
  ASSERT_TRUE(
      checked_on_executor.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(
      shutdown_finished.WaitForNotificationWithTimeout(absl::Milliseconds(20)));

  allow_finish.Notify();
  EXPECT_TRUE(
      shutdown_finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
  runner.join();
  destroyer.join();

  EXPECT_TRUE(task_finished.load(std::memory_order_acquire));
  EXPECT_TRUE(on_executor_before_wait.load(std::memory_order_relaxed));
  EXPECT_TRUE(
      on_executor_while_shutdown_waiting.load(std::memory_order_relaxed));
}

TEST(FakeSingleThreadExecutorTest,
     ConcurrentRunAllExecutablesSerializesAcrossThreads) {
  FakeSingleThreadExecutor executor;
  absl::Notification task1_started;
  absl::Notification allow_task1_finish;
  absl::Notification task2_enqueued;
  absl::Notification task2_started;
  absl::Notification thread2_done;
  std::atomic<int> in_flight = 0;
  std::atomic<int> max_in_flight = 0;
  std::atomic<bool> task1_on_executor_after_wait = false;
  std::atomic<bool> task2_on_executor = false;

  auto enter_task = [&]() {
    int current = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev_max = max_in_flight.load(std::memory_order_relaxed);
    while (current > prev_max &&
           !max_in_flight.compare_exchange_weak(prev_max, current,
                                                std::memory_order_relaxed)) {
    }
  };

  EXPECT_TRUE(executor.Execute([&]() {
    enter_task();
    task1_started.Notify();
    allow_task1_finish.WaitForNotification();
    task1_on_executor_after_wait.store(executor.IsRunningOnExecutor(),
                                       std::memory_order_relaxed);
    in_flight.fetch_sub(1, std::memory_order_acq_rel);
  }));

  std::thread runner1([&]() { executor.RunAllExecutables(); });
  ASSERT_TRUE(task1_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

  std::thread runner2([&]() {
    executor.SetRunExecutablesImmediately(true);
    task2_enqueued.Notify();
    EXPECT_TRUE(executor.Execute([&]() {
      enter_task();
      task2_on_executor.store(executor.IsRunningOnExecutor(),
                              std::memory_order_relaxed);
      task2_started.Notify();
      in_flight.fetch_sub(1, std::memory_order_acq_rel);
    }));
    thread2_done.Notify();
  });

  ASSERT_TRUE(task2_enqueued.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(
      task2_started.WaitForNotificationWithTimeout(absl::Milliseconds(20)));
  EXPECT_FALSE(executor.IsRunningOnExecutor());

  allow_task1_finish.Notify();
  EXPECT_TRUE(task2_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(thread2_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  runner1.join();
  runner2.join();

  EXPECT_EQ(max_in_flight.load(std::memory_order_relaxed), 1);
  EXPECT_TRUE(task1_on_executor_after_wait.load(std::memory_order_relaxed));
  EXPECT_TRUE(task2_on_executor.load(std::memory_order_relaxed));
  EXPECT_FALSE(executor.IsRunningOnExecutor());
}

}  // namespace
}  // namespace nearby
