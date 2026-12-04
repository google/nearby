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

#include "internal/platform/thread_checker.h"

#include <atomic>

#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {
namespace {

class CountingFakeExecutor final : public api::SingleThreadExecutor {
 public:
  explicit CountingFakeExecutor(bool is_running) : is_running_(is_running) {}

  bool Execute(Runnable&& runnable) override { return false; }
  bool DelayedExecute(absl::Duration delay, Runnable&& runnable) override {
    return false;
  }
  void Shutdown() override {}

  bool IsRunningOnExecutor() const override {
    call_count_.fetch_add(1, std::memory_order_relaxed);
    return is_running_;
  }

  int call_count() const { return call_count_.load(std::memory_order_relaxed); }

 private:
  const bool is_running_;
  mutable std::atomic<int> call_count_{0};
};

TEST(ThreadCheckerTest, SucceedsWhenRunningOnExecutor) {
  SingleThreadExecutor executor;
  ThreadChecker checker(executor);
  absl::Notification done;

  ASSERT_TRUE(executor.Execute([&]() {
    NEARBY_DCHECK_ON_THREAD(checker);
    NEARBY_DCHECK_ON_EXECUTOR(executor);
    done.Notify();
  }));

  EXPECT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  executor.Shutdown();
}

TEST(ThreadCheckerTest, SucceedsInsideDelayedExecute) {
  SingleThreadExecutor executor;
  ThreadChecker checker(executor);
  absl::Notification done;

  ASSERT_TRUE(executor.DelayedExecute(absl::Milliseconds(10), [&]() {
    NEARBY_DCHECK_ON_THREAD(checker);
    NEARBY_DCHECK_ON_EXECUTOR(executor);
    done.Notify();
  }));

  EXPECT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  executor.Shutdown();
}

#if NEARBY_DCHECK_IS_ON()
TEST(ThreadCheckerDeathTest, FailsWhenNotRunningOnExecutor) {
  const int expected_line = __LINE__ + 4;
  auto call_check = []() {
    SingleThreadExecutor executor;
    ThreadChecker checker(executor);
    NEARBY_DCHECK_ON_THREAD(checker);
  };

  EXPECT_DEATH(call_check(),
               absl::StrCat("thread_checker_test\\.cc:", expected_line));
}

TEST(ThreadCheckerDeathTest, FailsOnDifferentExecutor) {
  EXPECT_DEATH(
      {
        SingleThreadExecutor expected_executor;
        SingleThreadExecutor other_executor;
        absl::Notification done;
        other_executor.Execute([&]() {
          NEARBY_DCHECK_ON_EXECUTOR(expected_executor);
          done.Notify();
        });
        done.WaitForNotification();
        other_executor.Shutdown();
      },
      "thread_checker_test\\.cc:");
}

TEST(ThreadCheckerDeathTest, DirectCheckLogsProvidedFileAndLine) {
  CountingFakeExecutor fake_executor(/*is_running=*/false);
  EXPECT_DEATH(ThreadChecker::Check(fake_executor, "custom_caller.cc", 4242),
               "custom_caller\\.cc:4242");
}

TEST(ThreadCheckerDeathTest, HandlesNullFileName) {
  CountingFakeExecutor fake_executor(/*is_running=*/false);
  EXPECT_DEATH(ThreadChecker::Check(fake_executor, nullptr, 123),
               "<unknown>:123");
}
#else
TEST(ThreadCheckerTest, IsNoOpWhenDcheckDisabled) {
  CountingFakeExecutor fake_executor(/*is_running=*/false);
  ThreadChecker checker(fake_executor);
  int checker_eval_count = 0;
  int executor_eval_count = 0;
  auto get_checker = [&]() -> const ThreadChecker& {
    ++checker_eval_count;
    return checker;
  };
  auto get_executor = [&]() -> const api::SingleThreadExecutor& {
    ++executor_eval_count;
    return fake_executor;
  };

  NEARBY_DCHECK_ON_THREAD(get_checker());
  NEARBY_DCHECK_ON_EXECUTOR(get_executor());

  EXPECT_EQ(checker_eval_count, 0);
  EXPECT_EQ(executor_eval_count, 0);
  EXPECT_EQ(fake_executor.call_count(), 0);
}
#endif

}  // namespace
}  // namespace nearby
