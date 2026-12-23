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

#include "internal/platform/implementation/windows/multi_thread_executor.h"

#include <windows.h>

#include <atomic>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/windows/test_data.h"

namespace nearby {
namespace windows {
namespace {

constexpr absl::Duration kWaitTimeout = absl::Seconds(2);

TEST(MultiThreadExecutorTest, ExecuteSucceeds) {
  absl::Notification notification;
  std::string expected(RUNNABLE_0_TEXT.c_str());
  std::string output;
  std::vector<DWORD> thread_ids;
  thread_ids.push_back(GetCurrentThreadId());

  MultiThreadExecutor executor(2);

  EXPECT_TRUE(executor.Execute([&]() {
    thread_ids.push_back(GetCurrentThreadId());
    output.append(RUNNABLE_0_TEXT.c_str());
    notification.Notify();
  }));

  ASSERT_TRUE(notification.WaitForNotificationWithTimeout(kWaitTimeout));
  executor.Shutdown();

  ASSERT_EQ(thread_ids.size(), 2);
  EXPECT_EQ(GetCurrentThreadId(), thread_ids[0]);
  EXPECT_NE(thread_ids[0], thread_ids[1]);
  EXPECT_EQ(output, expected);
}

TEST(MultiThreadExecutorTest, ExecuteMultipleConcurrentTasksSucceeds) {
  absl::Notification task1_started;
  absl::Notification task2_started;
  absl::Notification release_tasks;
  std::atomic<int> completed_count{0};

  MultiThreadExecutor executor(2);

  EXPECT_TRUE(executor.Execute([&]() {
    task1_started.Notify();
    release_tasks.WaitForNotificationWithTimeout(kWaitTimeout);
    completed_count.fetch_add(1);
  }));
  EXPECT_TRUE(executor.Execute([&]() {
    task2_started.Notify();
    release_tasks.WaitForNotificationWithTimeout(kWaitTimeout);
    completed_count.fetch_add(1);
  }));

  ASSERT_TRUE(task1_started.WaitForNotificationWithTimeout(kWaitTimeout));
  ASSERT_TRUE(task2_started.WaitForNotificationWithTimeout(kWaitTimeout));
  release_tasks.Notify();
  executor.Shutdown();

  EXPECT_EQ(completed_count.load(), 2);
}

TEST(MultiThreadExecutorTest, ShutdownWaitsForInFlightTaskAndIsIdempotent) {
  absl::Notification started;
  std::atomic<bool> completed{false};

  MultiThreadExecutor executor(2);

  EXPECT_TRUE(executor.Execute([&]() {
    started.Notify();
    Sleep(50);
    completed.store(true);
  }));

  ASSERT_TRUE(started.WaitForNotificationWithTimeout(kWaitTimeout));
  executor.Shutdown();
  EXPECT_TRUE(completed.load());

  // Repeated Shutdown() calls are safe no-ops.
  executor.Shutdown();
}

TEST(MultiThreadExecutorTest, ExecuteAfterShutdownReturnsFalse) {
  MultiThreadExecutor executor(2);
  executor.Shutdown();
  EXPECT_FALSE(executor.Execute([]() {}));
}

TEST(MultiThreadExecutorTest, ReentrantExecuteDuringShutdownReturnsFalse) {
  absl::Notification started;
  absl::Notification release_task;
  absl::Notification shutdown_finished;
  std::atomic<bool> reentrant_result{true};

  MultiThreadExecutor executor(2);
  MultiThreadExecutor shutdown_executor(1);

  EXPECT_TRUE(executor.Execute([&]() {
    started.Notify();
    release_task.WaitForNotificationWithTimeout(kWaitTimeout);
    reentrant_result.store(executor.Execute([]() {}));
  }));

  ASSERT_TRUE(started.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_TRUE(shutdown_executor.Execute([&]() {
    executor.Shutdown();
    shutdown_finished.Notify();
  }));

  // Wait until Shutdown() has set shut_down_ while still blocked on the
  // in-flight task, then release it.
  absl::Time deadline = absl::Now() + kWaitTimeout;
  while (executor.Execute([]() {})) {
    if (absl::Now() >= deadline) {
      release_task.Notify();
      FAIL() << "Timed out waiting for Shutdown() to begin.";
    }
    Sleep(1);
  }
  release_task.Notify();

  ASSERT_TRUE(shutdown_finished.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_FALSE(reentrant_result.load());
}

TEST(MultiThreadExecutorTest, ExecuteNullRunnableReturnsFalse) {
  MultiThreadExecutor executor(2);
  EXPECT_FALSE(executor.Execute(nullptr));
  executor.Shutdown();
}

}  // namespace
}  // namespace windows
}  // namespace nearby
