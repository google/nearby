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

#include "internal/test/test_single_thread_executor.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/monitored_runnable.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/test/fake_clock.h"

namespace nearby {

class TestSingleThreadExecutor::Impl final : public api::SingleThreadExecutor {
 public:
  explicit Impl(FakeClock* absl_nonnull clock)
      : clock_(clock),
        observer_name_(absl::StrCat(
            "TestSingleThreadExecutor_",
            next_observer_id_.fetch_add(1, std::memory_order_relaxed))),
        clock_state_(std::make_shared<ClockState>()) {
    absl::MutexLock lock(clock_state_->mutex);
    clock_state_->executor = executor_.get();
    clock_state_->clock = clock_;
  }
  ~Impl() override { Shutdown(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  bool Execute(Runnable&& runnable) override {
    return executor_->Execute(std::move(runnable));
  }

  bool DelayedExecute(absl::Duration delay, Runnable&& runnable) override {
    if (!runnable) {
      return false;
    }
    int delay_ms = delay <= absl::ZeroDuration()
                       ? 0
                       : static_cast<int>(std::clamp<int64_t>(
                             absl::ToInt64Milliseconds(delay), 1,
                             std::numeric_limits<int>::max()));
    {
      absl::MutexLock lock(clock_state_->mutex);
      if (clock_state_->closed) {
        return false;
      }
    }
    clock_->AddObserver(observer_name_,
                        [state = clock_state_]() { RunReadyTasks(state); });
    absl::Time trigger_time = clock_->Now() + absl::Milliseconds(delay_ms);
    bool scheduled = false;
    {
      absl::MutexLock lock(clock_state_->mutex);
      if (!clock_state_->closed) {
        clock_state_->observer_registered = true;
        clock_state_->tasks.emplace(trigger_time, std::move(runnable));
        scheduled = true;
      }
    }
    if (!scheduled) {
      clock_->RemoveObserver(observer_name_);
      return false;
    }
    return true;
  }

  void Shutdown() override {
    std::multimap<absl::Time, Runnable> canceled_tasks;
    bool should_remove_observer = false;
    {
      absl::MutexLock lock(clock_state_->mutex);
      clock_state_->closed = true;
      clock_state_->executor = nullptr;
      clock_state_->clock = nullptr;
      should_remove_observer = clock_state_->observer_registered;
      clock_state_->observer_registered = false;
      canceled_tasks.swap(clock_state_->tasks);
    }
    if (should_remove_observer) {
      clock_->RemoveObserver(observer_name_);
    }
    executor_->Shutdown();
  }

  bool IsRunningOnExecutor() const override {
    return executor_->IsRunningOnExecutor();
  }

 private:
  struct ClockState {
    absl::Mutex mutex;
    // Non-owning pointers cleared under `mutex` in `Shutdown()` before
    // `executor_` is shut down or `Impl` is destroyed.
    api::SingleThreadExecutor* executor ABSL_GUARDED_BY(mutex) = nullptr;
    FakeClock* clock ABSL_GUARDED_BY(mutex) = nullptr;
    std::multimap<absl::Time, Runnable> tasks ABSL_GUARDED_BY(mutex);
    bool observer_registered ABSL_GUARDED_BY(mutex) = false;
    bool closed ABSL_GUARDED_BY(mutex) = false;
  };

  static void RunReadyTasks(const std::shared_ptr<ClockState>& state) {
    absl::MutexLock lock(state->mutex);
    if (state->closed || state->executor == nullptr ||
        state->clock == nullptr) {
      return;
    }
    absl::Time current_time = state->clock->Now();
    for (auto it = state->tasks.begin(); it != state->tasks.end();) {
      if (it->first <= current_time) {
        state->executor->Execute(MakeMonitoredRunnable(std::move(it->second)));
        it = state->tasks.erase(it);
      } else {
        break;
      }
    }
  }

  static inline std::atomic<uint64_t> next_observer_id_{0};

  FakeClock* const clock_;
  const std::string observer_name_;
  const absl_nonnull std::unique_ptr<api::SingleThreadExecutor> executor_ =
      api::ImplementationPlatform::CreateSingleThreadExecutor();
  const std::shared_ptr<ClockState> clock_state_;
};

TestSingleThreadExecutor::TestSingleThreadExecutor(
    FakeClock* absl_nonnull clock)
    : SingleThreadExecutor(std::make_unique<Impl>(clock)) {}

TestSingleThreadExecutor::~TestSingleThreadExecutor() { Shutdown(); }

void TestSingleThreadExecutor::Shutdown() {
  closed_.store(true, std::memory_order_seq_cst);
  SingleThreadExecutor::Shutdown();
}

void TestSingleThreadExecutor::Sync() {
  if (closed_.load(std::memory_order_seq_cst)) {
    return;
  }
  absl::Notification notification;
  Execute([&notification] { notification.Notify(); });
  notification.WaitForNotification();
}

bool TestSingleThreadExecutor::SyncWithTimeout(absl::Duration timeout) {
  if (closed_.load(std::memory_order_seq_cst)) {
    return true;
  }
  auto notification = std::make_shared<absl::Notification>();
  Execute([notification] { notification->Notify(); });
  return notification->WaitForNotificationWithTimeout(timeout);
}

}  // namespace nearby
