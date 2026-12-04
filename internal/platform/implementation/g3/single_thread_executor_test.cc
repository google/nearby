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

#include "internal/platform/implementation/g3/single_thread_executor.h"

#include <atomic>
#include <memory>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/medium_environment.h"

namespace nearby::g3 {
namespace {

using ::testing::ElementsAre;

constexpr absl::Duration kShortDelay = absl::Milliseconds(200);
constexpr absl::Duration kLongDelay = absl::Seconds(2);
constexpr absl::Duration kWaitTimeout = absl::Seconds(5);

TEST(G3SingleThreadExecutorTest, SimulatedClockDelayedExecuteOrdersByDelay) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  absl::Cleanup stop_env = []() { MediumEnvironment::Instance().Stop(); };

  std::vector<int> executed;
  std::atomic<bool> on_executor_in_delayed = false;
  absl::Notification short_done;
  absl::Notification long_done;
  SingleThreadExecutor executor;

  EXPECT_TRUE(executor.DelayedExecute(kLongDelay, [&]() {
    executed.push_back(2);
    long_done.Notify();
  }));
  EXPECT_TRUE(executor.DelayedExecute(kShortDelay, [&]() {
    on_executor_in_delayed.store(executor.IsRunningOnExecutor(),
                                 std::memory_order_relaxed);
    executed.push_back(1);
    short_done.Notify();
  }));

  MediumEnvironment::Instance().FastForward(kShortDelay -
                                            absl::Milliseconds(1));
  EXPECT_FALSE(short_done.HasBeenNotified());
  EXPECT_FALSE(long_done.HasBeenNotified());

  MediumEnvironment::Instance().FastForward(absl::Milliseconds(1));
  ASSERT_TRUE(short_done.WaitForNotificationWithTimeout(kWaitTimeout));
  EXPECT_TRUE(on_executor_in_delayed.load(std::memory_order_relaxed));
  EXPECT_FALSE(long_done.HasBeenNotified());

  MediumEnvironment::Instance().FastForward(kLongDelay - kShortDelay);
  ASSERT_TRUE(long_done.WaitForNotificationWithTimeout(kWaitTimeout));

  executor.Shutdown();
  EXPECT_THAT(executed, ElementsAre(1, 2));
}

TEST(G3SingleThreadExecutorTest,
     SimulatedClockZeroAndNegativeDelayRunImmediately) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  absl::Cleanup stop_env = []() { MediumEnvironment::Instance().Stop(); };

  std::vector<int> executed;
  absl::Notification done;
  SingleThreadExecutor executor;

  EXPECT_TRUE(executor.DelayedExecute(absl::ZeroDuration(), [&]() {
    executed.push_back(1);
    if (executed.size() == 2) {
      done.Notify();
    }
  }));
  EXPECT_TRUE(executor.DelayedExecute(-absl::Seconds(1), [&]() {
    executed.push_back(2);
    if (executed.size() == 2) {
      done.Notify();
    }
  }));

  ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
  executor.Shutdown();
  EXPECT_THAT(executed, ElementsAre(1, 2));
}

TEST(G3SingleThreadExecutorTest,
     SimulatedClockShutdownCancelsPendingTasksAndReleasesCaptures) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  absl::Cleanup stop_env = []() { MediumEnvironment::Instance().Stop(); };

  std::atomic<bool> task_ran = false;
  auto sentinel = std::make_shared<int>(42);
  std::weak_ptr<int> weak_sentinel = sentinel;
  SingleThreadExecutor executor;

  EXPECT_FALSE(executor.DelayedExecute(kShortDelay, nullptr));
  EXPECT_TRUE(executor.DelayedExecute(
      kShortDelay, [sentinel = std::move(sentinel), &task_ran]() {
        task_ran.store(true, std::memory_order_relaxed);
      }));
  EXPECT_FALSE(weak_sentinel.expired());

  executor.Shutdown();
  EXPECT_TRUE(weak_sentinel.expired());
  EXPECT_FALSE(executor.DelayedExecute(kShortDelay, []() {}));

  MediumEnvironment::Instance().FastForward(absl::Minutes(30));
  EXPECT_FALSE(task_ran.load(std::memory_order_relaxed));
}

TEST(G3SingleThreadExecutorTest, SimulatedClockDestructionCancelsPendingTasks) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  absl::Cleanup stop_env = []() { MediumEnvironment::Instance().Stop(); };

  std::atomic<bool> task_ran = false;
  {
    SingleThreadExecutor executor;
    EXPECT_TRUE(executor.DelayedExecute(kShortDelay, [&]() {
      task_ran.store(true, std::memory_order_relaxed);
    }));
  }

  MediumEnvironment::Instance().FastForward(absl::Minutes(30));
  EXPECT_FALSE(task_ran.load(std::memory_order_relaxed));
}

TEST(G3SingleThreadExecutorTest, SimulatedClockFiresAfterEnvironmentRestart) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  absl::Cleanup stop_env = []() { MediumEnvironment::Instance().Stop(); };

  absl::Notification done;
  SingleThreadExecutor executor;

  MediumEnvironment::Instance().Stop();
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});

  EXPECT_TRUE(executor.DelayedExecute(kShortDelay, [&]() { done.Notify(); }));
  MediumEnvironment::Instance().FastForward(kShortDelay);
  ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
}

TEST(G3SingleThreadExecutorTest,
     SimulatedClockClampsInfiniteDelayToIntMaxMilliseconds) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  absl::Cleanup stop_env = []() { MediumEnvironment::Instance().Stop(); };

  absl::Notification done;
  SingleThreadExecutor executor;

  EXPECT_TRUE(executor.DelayedExecute(absl::InfiniteDuration(),
                                      [&]() { done.Notify(); }));

  // INT_MAX ms is ~24.855 days.
  MediumEnvironment::Instance().FastForward(absl::Hours(24 * 24));
  EXPECT_FALSE(done.HasBeenNotified());

  MediumEnvironment::Instance().FastForward(absl::Hours(24));
  ASSERT_TRUE(done.WaitForNotificationWithTimeout(kWaitTimeout));
}

}  // namespace
}  // namespace nearby::g3
