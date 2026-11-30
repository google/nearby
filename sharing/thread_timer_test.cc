// Copyright 2024 Google LLC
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

#include "sharing/thread_timer.h"

#include <atomic>
#include <memory>
#include <type_traits>
#include <utility>

#include "gtest/gtest.h"
#include "absl/synchronization/barrier.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/test/fake_clock.h"
#include "internal/test/test_single_thread_executor.h"

namespace nearby::sharing {
namespace {

static_assert(!std::is_copy_constructible_v<ThreadTimer>);
static_assert(!std::is_copy_assignable_v<ThreadTimer>);
static_assert(!std::is_move_constructible_v<ThreadTimer>);
static_assert(!std::is_move_assignable_v<ThreadTimer>);

class ThreadTimerTest : public ::testing::Test {
 public:
  ThreadTimerTest() : task_runner_(&fake_clock_) {}

  void Sync(absl::Duration timeout) {
    EXPECT_TRUE(task_runner_.SyncWithTimeout(timeout));
  }

 protected:
  FakeClock fake_clock_;
  TestSingleThreadExecutor task_runner_;
};

TEST_F(ThreadTimerTest, TimerFires) {
  bool fired = false;
  ThreadTimer timer(task_runner_, "test", absl::Milliseconds(100),
                    [&fired]() { fired = true; });
  const ThreadTimer& const_timer = timer;
  EXPECT_TRUE(const_timer.IsRunning());
  fake_clock_.FastForward(absl::Milliseconds(100));
  Sync(absl::Milliseconds(100));
  EXPECT_FALSE(const_timer.IsRunning());
  EXPECT_TRUE(fired);
}

TEST_F(ThreadTimerTest, CancelBeforeFires) {
  bool fired = false;
  ThreadTimer timer(task_runner_, "test", absl::Milliseconds(100),
                    [&fired]() { fired = true; });
  EXPECT_TRUE(timer.IsRunning());
  timer.Cancel();
  EXPECT_FALSE(timer.IsRunning());
  fake_clock_.FastForward(absl::Milliseconds(100));
  Sync(absl::Milliseconds(100));
  EXPECT_FALSE(fired);
}

TEST_F(ThreadTimerTest, DeleteBeforeFires) {
  bool fired = false;
  auto timer = std::make_unique<ThreadTimer>(task_runner_, "test",
                                             absl::Milliseconds(100),
                                             [&fired]() { fired = true; });
  timer.reset();
  fake_clock_.FastForward(absl::Milliseconds(100));
  Sync(absl::Milliseconds(100));
  EXPECT_FALSE(fired);
}

TEST_F(ThreadTimerTest, CancelInCallback) {
  bool fired = false;
  ThreadTimer timer(task_runner_, "test", absl::Milliseconds(100),
                    [&fired, &timer]() {
                      EXPECT_FALSE(timer.IsRunning());
                      fired = true;
                      timer.Cancel();
                    });
  fake_clock_.FastForward(absl::Milliseconds(100));
  Sync(absl::Milliseconds(100));
  EXPECT_TRUE(fired);
}

TEST_F(ThreadTimerTest, DeleteInCallback) {
  bool fired = false;
  std::unique_ptr<ThreadTimer> timer;
  timer = std::make_unique<ThreadTimer>(
      task_runner_, "test", absl::Milliseconds(100),
      [&fired, &timer]() {
        fired = true;
        timer.reset();
      });
  fake_clock_.FastForward(absl::Milliseconds(100));
  Sync(absl::Milliseconds(100));
  EXPECT_TRUE(fired);
  EXPECT_EQ(timer, nullptr);
}

TEST_F(ThreadTimerTest, EmptyTaskIsNotRunningAndDoesNotCrash) {
  ThreadTimer timer(task_runner_, "empty", absl::Milliseconds(100), nullptr);
  EXPECT_FALSE(timer.IsRunning());
  fake_clock_.FastForward(absl::Milliseconds(100));
  Sync(absl::Milliseconds(100));
  EXPECT_FALSE(timer.IsRunning());
}

TEST_F(ThreadTimerTest, ShutDownExecutorDoesNotScheduleAndReleasesTask) {
  task_runner_.Shutdown();
  auto token = std::make_shared<int>(42);
  std::weak_ptr<int> weak_token = token;
  bool fired = false;

  ThreadTimer timer(
      task_runner_, "shutdown", absl::Milliseconds(100),
      [token = std::move(token), &fired]() { fired = true; });

  EXPECT_FALSE(timer.IsRunning());
  EXPECT_TRUE(weak_token.expired());
  EXPECT_FALSE(fired);
}

TEST_F(ThreadTimerTest, CancelReleasesCapturedStateBeforeExpiration) {
  auto token = std::make_shared<int>(7);
  std::weak_ptr<int> weak_token = token;

  ThreadTimer timer(task_runner_, "release_on_cancel", absl::Hours(1),
                    [token = std::move(token)]() {});
  EXPECT_TRUE(timer.IsRunning());
  EXPECT_FALSE(weak_token.expired());

  timer.Cancel();
  EXPECT_FALSE(timer.IsRunning());
  EXPECT_TRUE(weak_token.expired());
}

TEST_F(ThreadTimerTest, ShutdownWithPendingAndCancelledTimersDoesNotLeak) {
  bool pending_fired = false;
  bool cancelled_fired = false;
  auto pending_timer = std::make_unique<ThreadTimer>(
      task_runner_, "pending", absl::Hours(1),
      [&pending_fired]() { pending_fired = true; });
  auto cancelled_timer = std::make_unique<ThreadTimer>(
      task_runner_, "cancelled", absl::Hours(1),
      [&cancelled_fired]() { cancelled_fired = true; });

  cancelled_timer->Cancel();
  task_runner_.Shutdown();
  pending_timer.reset();
  cancelled_timer.reset();

  EXPECT_FALSE(pending_fired);
  EXPECT_FALSE(cancelled_fired);
}

TEST(ThreadTimerConcurrencyTest, ZeroDelayReentrantCancelIsRaceFree) {
  SingleThreadExecutor real_executor;
  for (int i = 0; i < 50; ++i) {
    absl::Notification done;
    ThreadTimer timer(real_executor, "zero_delay", absl::ZeroDuration(),
                      [&timer, &done]() {
                        EXPECT_FALSE(timer.IsRunning());
                        timer.Cancel();
                        done.Notify();
                      });
    if (!done.WaitForNotificationWithTimeout(absl::Seconds(5))) {
      real_executor.Shutdown();
      FAIL() << "Timed out waiting for zero-delay timer callback";
    }
    EXPECT_FALSE(timer.IsRunning());
  }
  real_executor.Shutdown();
}

TEST_F(ThreadTimerTest, ConcurrentCancelAndIsRunningIsThreadSafe) {
  SingleThreadExecutor worker_a;
  SingleThreadExecutor worker_b;

  for (int i = 0; i < 100; ++i) {
    std::atomic<int> fire_count = 0;
    ThreadTimer timer(task_runner_, "concurrent", absl::Milliseconds(10),
                      [&fire_count]() {
                        fire_count.fetch_add(1, std::memory_order_seq_cst);
                      });

    absl::Barrier start_barrier(3);
    absl::Notification a_done;
    absl::Notification b_done;

    worker_a.Execute([&]() {
      start_barrier.Block();
      (void)timer.IsRunning();
      timer.Cancel();
      (void)timer.IsRunning();
      a_done.Notify();
    });
    worker_b.Execute([&]() {
      start_barrier.Block();
      timer.Cancel();
      (void)timer.IsRunning();
      b_done.Notify();
    });

    start_barrier.Block();
    fake_clock_.FastForward(absl::Milliseconds(10));

    bool workers_finished =
        a_done.WaitForNotificationWithTimeout(absl::Seconds(5)) &&
        b_done.WaitForNotificationWithTimeout(absl::Seconds(5));
    bool synced = task_runner_.SyncWithTimeout(absl::Seconds(5));
    if (!workers_finished || !synced) {
      worker_a.Shutdown();
      worker_b.Shutdown();
      task_runner_.Shutdown();
      FAIL() << "Timed out waiting for concurrent workers";
    }
    EXPECT_FALSE(timer.IsRunning());
    EXPECT_LE(fire_count.load(std::memory_order_seq_cst), 1);
  }

  worker_a.Shutdown();
  worker_b.Shutdown();
}

}  // namespace
}  // namespace nearby::sharing
