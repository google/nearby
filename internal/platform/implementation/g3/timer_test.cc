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

#include "internal/platform/implementation/g3/timer.h"

#include <atomic>
#include <memory>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/cancelable.h"
#include "internal/platform/implementation/g3/scheduled_executor.h"
#include "internal/platform/implementation/scheduled_executor.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/runnable.h"

namespace nearby::g3 {
namespace {

class ScopedSimulatedClock {
 public:
  ScopedSimulatedClock() {
    MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  }
  ~ScopedSimulatedClock() { MediumEnvironment::Instance().Stop(); }
};

void DrainExecutor(ScheduledExecutor& executor) {
  absl::Notification drained;
  ASSERT_TRUE(executor.Execute([&drained]() { drained.Notify(); }));
  ASSERT_TRUE(drained.WaitForNotificationWithTimeout(absl::Seconds(5)));
}

class DestroyTracker {
 public:
  explicit DestroyTracker(std::atomic<bool>* destroyed)
      : destroyed_(destroyed) {}
  DestroyTracker(DestroyTracker&& other) noexcept
      : destroyed_(std::exchange(other.destroyed_, nullptr)) {}
  DestroyTracker& operator=(DestroyTracker&&) = delete;
  ~DestroyTracker() {
    if (destroyed_ != nullptr) {
      destroyed_->store(true, std::memory_order_seq_cst);
    }
  }

 private:
  std::atomic<bool>* destroyed_;
};

TEST(TimerTest, InvalidArgumentsFail) {
  ScheduledExecutor executor;
  Timer timer(&executor);

  EXPECT_FALSE(timer.Create(-1, 0, []() {}));
  EXPECT_FALSE(timer.Create(0, 0, nullptr));
  EXPECT_TRUE(timer.Stop());
}

TEST(TimerTest, CreateWhileRunningFails) {
  ScheduledExecutor executor;
  Timer timer(&executor);

  EXPECT_TRUE(timer.Create(10000, 0, []() {}));
  EXPECT_FALSE(timer.Create(10000, 0, []() {}));
  EXPECT_TRUE(timer.Stop());
}

TEST(TimerTest, CreateAfterStopFails) {
  ScheduledExecutor executor;
  Timer timer(&executor);

  EXPECT_TRUE(timer.Create(10000, 0, []() {}));
  EXPECT_TRUE(timer.Stop());
  EXPECT_FALSE(timer.Create(0, 0, []() {}));

  Timer stopped_before_create(&executor);
  EXPECT_TRUE(stopped_before_create.Stop());
  EXPECT_FALSE(stopped_before_create.Create(0, 0, []() {}));
}

TEST(TimerTest, IgnoresIntervalAndFiresOnceWithSimulatedClock) {
  ScopedSimulatedClock simulated_clock;
  absl::Notification fired;
  std::atomic<int> call_count{0};
  ScheduledExecutor executor;
  Timer timer(&executor);

  ASSERT_TRUE(timer.Create(200, 200, [&]() {
    call_count.fetch_add(1, std::memory_order_seq_cst);
    fired.Notify();
  }));

  MediumEnvironment::Instance().FastForward(absl::Milliseconds(199));
  DrainExecutor(executor);
  EXPECT_EQ(call_count.load(std::memory_order_seq_cst), 0);

  MediumEnvironment::Instance().FastForward(absl::Milliseconds(1));
  ASSERT_TRUE(fired.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(call_count.load(std::memory_order_seq_cst), 1);

  MediumEnvironment::Instance().FastForward(absl::Seconds(1));
  DrainExecutor(executor);
  EXPECT_EQ(call_count.load(std::memory_order_seq_cst), 1);
  EXPECT_FALSE(timer.Stop());
}

TEST(TimerTest, StopCancelsPendingTimerAndDestroysCaptures) {
  ScopedSimulatedClock simulated_clock;
  std::atomic<int> call_count{0};
  std::atomic<bool> capture_destroyed{false};
  ScheduledExecutor executor;
  Timer timer(&executor);

  DestroyTracker tracker(&capture_destroyed);
  ASSERT_TRUE(timer.Create(200, 0, [&, tracker = std::move(tracker)]() {
    call_count.fetch_add(1, std::memory_order_seq_cst);
  }));

  EXPECT_FALSE(capture_destroyed.load(std::memory_order_seq_cst));
  EXPECT_TRUE(timer.Stop());
  EXPECT_TRUE(capture_destroyed.load(std::memory_order_seq_cst));

  MediumEnvironment::Instance().FastForward(absl::Seconds(1));
  DrainExecutor(executor);
  EXPECT_EQ(call_count.load(std::memory_order_seq_cst), 0);
}

TEST(TimerTest, StopWaitsForInFlightCallbackAndCaptureDestruction) {
  absl::Notification callback_started;
  absl::Notification allow_finish;
  absl::Notification stop_started;
  absl::Notification stop_finished;
  std::atomic<int> completed{0};
  std::atomic<bool> capture_destroyed{false};
  ScheduledExecutor executor;
  ScheduledExecutor stopper;

  Timer timer(&executor);
  DestroyTracker tracker(&capture_destroyed);
  ASSERT_TRUE(timer.Create(
      0, 0,
      [&, tracker = std::move(tracker)]() {
        callback_started.Notify();
        allow_finish.WaitForNotification();
        completed.fetch_add(1, std::memory_order_seq_cst);
      }));

  ASSERT_TRUE(
      callback_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  stopper.Execute([&]() {
    stop_started.Notify();
    EXPECT_FALSE(timer.Stop());
    stop_finished.Notify();
  });

  ASSERT_TRUE(stop_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(
      stop_finished.WaitForNotificationWithTimeout(absl::Milliseconds(50)));
  EXPECT_FALSE(capture_destroyed.load(std::memory_order_seq_cst));

  allow_finish.Notify();
  EXPECT_TRUE(stop_finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(completed.load(std::memory_order_seq_cst), 1);
  EXPECT_TRUE(capture_destroyed.load(std::memory_order_seq_cst));
}

TEST(TimerTest, ConcurrentStopCallsBothWaitForInFlightCallback) {
  absl::Notification callback_started;
  absl::Notification allow_finish;
  absl::Notification stop1_started;
  absl::Notification stop2_started;
  absl::Notification stop1_finished;
  absl::Notification stop2_finished;
  std::atomic<int> completed{0};
  ScheduledExecutor executor;
  ScheduledExecutor stopper1;
  ScheduledExecutor stopper2;

  Timer timer(&executor);
  ASSERT_TRUE(timer.Create(0, 0, [&]() {
    callback_started.Notify();
    allow_finish.WaitForNotification();
    completed.fetch_add(1, std::memory_order_seq_cst);
  }));

  ASSERT_TRUE(
      callback_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  stopper1.Execute([&]() {
    stop1_started.Notify();
    timer.Stop();
    stop1_finished.Notify();
  });
  stopper2.Execute([&]() {
    stop2_started.Notify();
    timer.Stop();
    stop2_finished.Notify();
  });

  ASSERT_TRUE(stop1_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  ASSERT_TRUE(stop2_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(
      stop1_finished.WaitForNotificationWithTimeout(absl::Milliseconds(50)));
  EXPECT_FALSE(stop2_finished.HasBeenNotified());

  allow_finish.Notify();
  EXPECT_TRUE(stop1_finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(stop2_finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(completed.load(std::memory_order_seq_cst), 1);
}

TEST(TimerTest, ReentrantStopFromCallbackDoesNotDeadlock) {
  absl::Notification stopped_in_callback;
  std::atomic<int> call_count{0};
  ScheduledExecutor executor;
  Timer timer(&executor);

  ASSERT_TRUE(timer.Create(0, 0, [&]() {
    call_count.fetch_add(1, std::memory_order_seq_cst);
    EXPECT_FALSE(timer.Stop());
    stopped_in_callback.Notify();
  }));

  EXPECT_TRUE(
      stopped_in_callback.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(call_count.load(std::memory_order_seq_cst), 1);
}

TEST(TimerTest, ConcurrentStopWaitsForCallbackAfterReentrantStop) {
  absl::Notification reentrant_stop_done;
  absl::Notification allow_finish;
  absl::Notification external_stop_started;
  absl::Notification external_stop_finished;
  std::atomic<int> completed{0};
  std::atomic<bool> capture_destroyed{false};
  ScheduledExecutor executor;
  ScheduledExecutor stopper;

  Timer timer(&executor);
  DestroyTracker tracker(&capture_destroyed);
  ASSERT_TRUE(timer.Create(
      0, 0,
      [&, tracker = std::move(tracker)]() {
        EXPECT_FALSE(timer.Stop());
        reentrant_stop_done.Notify();
        allow_finish.WaitForNotification();
        completed.fetch_add(1, std::memory_order_seq_cst);
      }));

  ASSERT_TRUE(
      reentrant_stop_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  stopper.Execute([&]() {
    external_stop_started.Notify();
    EXPECT_TRUE(timer.Stop());
    external_stop_finished.Notify();
  });

  ASSERT_TRUE(
      external_stop_started.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(external_stop_finished.WaitForNotificationWithTimeout(
      absl::Milliseconds(50)));
  EXPECT_FALSE(capture_destroyed.load(std::memory_order_seq_cst));

  allow_finish.Notify();
  EXPECT_TRUE(
      external_stop_finished.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(completed.load(std::memory_order_seq_cst), 1);
  EXPECT_TRUE(capture_destroyed.load(std::memory_order_seq_cst));
}

TEST(TimerTest, DestroyTimerFromCallbackDoesNotDeadlockOrUseAfterFree) {
  absl::Notification done;
  ScheduledExecutor executor;
  auto timer = std::make_unique<Timer>(&executor);

  ASSERT_TRUE(timer->Create(0, 0, [&]() {
    timer.reset();
    done.Notify();
  }));

  ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(timer, nullptr);
}

class FakeCancelable : public api::Cancelable {
 public:
  bool Cancel() override { return false; }
};

class FakeScheduledExecutor : public api::ScheduledExecutor {
 public:
  bool Execute(Runnable&& runnable) override { return false; }
  void Shutdown() override {}
  std::shared_ptr<api::Cancelable> Schedule(
      Runnable&& runnable, absl::Duration duration) override {
    scheduled_task_ = std::move(runnable);
    return std::make_shared<FakeCancelable>();
  }

  void RunScheduledTask() {
    if (scheduled_task_ != nullptr) {
      Runnable task = std::move(scheduled_task_);
      task();
    }
  }

 private:
  Runnable scheduled_task_;
};

TEST(TimerTest, ScheduledTaskAfterStopDoesNotInvokeCallback) {
  FakeScheduledExecutor executor;
  Timer timer(&executor);
  bool called = false;

  ASSERT_TRUE(timer.Create(200, 0, [&]() { called = true; }));
  EXPECT_FALSE(timer.Stop());

  executor.RunScheduledTask();
  EXPECT_FALSE(called);
}

TEST(TimerTest, ScheduledTaskAfterDestroyDoesNotInvokeCallback) {
  FakeScheduledExecutor executor;
  bool called = false;

  {
    Timer timer(&executor);
    ASSERT_TRUE(timer.Create(200, 0, [&]() { called = true; }));
  }

  executor.RunScheduledTask();
  EXPECT_FALSE(called);
}

TEST(TimerTest, ConcurrentDestroyAndCallbackStress) {
  ScheduledExecutor executor;
  constexpr int kIterations = 100;
  constexpr int kTimersPerIteration = 20;

  for (int iter = 0; iter < kIterations; ++iter) {
    // Scoped inside the loop so ASan/TSan catch any callback accessing caller
    // state after `~Timer()` returns.
    int local_counter = 0;
    {
      std::vector<std::unique_ptr<Timer>> timers;
      timers.reserve(kTimersPerIteration);
      for (int i = 0; i < kTimersPerIteration; ++i) {
        auto timer = std::make_unique<Timer>(&executor);
        ASSERT_TRUE(timer->Create(i % 3, 0, [&local_counter]() {
          // Only accessed from `executor`'s single worker thread while any
          // timer is live; `~Timer()` must wait before `local_counter` goes out
          // of scope.
          ++local_counter;
        })) << "iter=" << iter << " i=" << i;
        timers.push_back(std::move(timer));
      }
      absl::SleepFor(absl::Milliseconds(1));
    }
    EXPECT_GE(local_counter, 0) << "iter=" << iter;
    EXPECT_LE(local_counter, kTimersPerIteration) << "iter=" << iter;
  }
}

}  // namespace
}  // namespace nearby::g3
