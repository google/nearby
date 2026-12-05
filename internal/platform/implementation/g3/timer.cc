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

#include <memory>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/cancelable.h"
#include "internal/platform/implementation/scheduled_executor.h"

namespace nearby::g3 {

namespace {

// Tracks which `Timer::State` callbacks are currently executing on the calling
// thread so re-entrant `Stop()` / `~Timer()` calls do not deadlock waiting on
// themselves.
class ActiveCallbackScope {
 public:
  explicit ActiveCallbackScope(const void* state)
      : state_(state), prev_(Head()) {
    Head() = this;
  }
  ~ActiveCallbackScope() { Head() = prev_; }

  ActiveCallbackScope(const ActiveCallbackScope&) = delete;
  ActiveCallbackScope& operator=(const ActiveCallbackScope&) = delete;

  static bool IsCurrentThreadRunning(const void* state) {
    for (const ActiveCallbackScope* cur = Head(); cur != nullptr;
         cur = cur->prev_) {
      if (cur->state_ == state) {
        return true;
      }
    }
    return false;
  }

 private:
  static ActiveCallbackScope*& Head() {
    static thread_local ActiveCallbackScope* head = nullptr;
    return head;
  }

  const void* const state_;
  ActiveCallbackScope* const prev_;
};

}  // namespace

struct Timer::State {
  explicit State(absl::AnyInvocable<void()> callback)
      : callback(std::move(callback)) {}

  static bool IsCallbackIdle(State* state)
      ABSL_SHARED_LOCKS_REQUIRED(state->mutex) {
    return !state->callback_running;
  }

  static void TriggerCallback(const std::weak_ptr<State>& weak_state) {
    std::shared_ptr<State> state = weak_state.lock();
    if (state == nullptr) {
      return;
    }

    absl::AnyInvocable<void()> callback_to_run;
    {
      absl::MutexLock lock(state->mutex);
      if (state->stopped || state->callback == nullptr) {
        return;
      }
      state->callback_running = true;
      callback_to_run = std::move(state->callback);
    }

    {
      ActiveCallbackScope scope(state.get());
      callback_to_run();
      // Destroy callback outside `state->mutex` before clearing
      // `callback_running` so `Stop()` waits for capture destructors too.
      callback_to_run = nullptr;
      absl::MutexLock lock(state->mutex);
      state->callback_running = false;
    }
  }

  absl::Mutex mutex;
  bool stopped ABSL_GUARDED_BY(mutex) = false;
  bool callback_running ABSL_GUARDED_BY(mutex) = false;
  absl::AnyInvocable<void()> callback ABSL_GUARDED_BY(mutex);
  std::shared_ptr<api::Cancelable> task ABSL_GUARDED_BY(mutex);
};

Timer::Timer(api::ScheduledExecutor* absl_nonnull executor)
    : executor_(executor) {}

Timer::~Timer() { Stop(); }

bool Timer::Create(int delay, int /*interval*/,
                   absl::AnyInvocable<void()> callback) {
  if (delay < 0 || callback == nullptr) {
    return false;
  }
  std::shared_ptr<State> state;
  {
    absl::MutexLock lock(mutex_);
    if (stopped_ || state_ != nullptr) {
      return false;
    }
    state = std::make_shared<State>(std::move(callback));
    state_ = state;
  }
  {
    absl::MutexLock state_lock(state->mutex);
    if (state->stopped) {
      return true;
    }
    state->task = executor_->Schedule(
        [weak_state = std::weak_ptr<State>(state)]() {
          State::TriggerCallback(weak_state);
        },
        absl::Milliseconds(delay));
  }
  return true;
}

bool Timer::Stop() {
  std::shared_ptr<State> state;
  {
    absl::MutexLock lock(mutex_);
    stopped_ = true;
    state = state_;
  }
  if (state == nullptr) {
    return true;
  }

  bool result = true;
  absl::AnyInvocable<void()> cancelled_callback;
  {
    absl::MutexLock lock(state->mutex);
    state->stopped = true;
    if (state->task != nullptr) {
      result = state->task->Cancel();
      state->task.reset();
    }
    cancelled_callback = std::move(state->callback);
    if (state->callback_running &&
        !ActiveCallbackScope::IsCurrentThreadRunning(state.get())) {
      state->mutex.Await(absl::Condition(&State::IsCallbackIdle, state.get()));
    }
  }
  // Destroy any cancelled callback outside all locks.
  cancelled_callback = nullptr;
  return result;
}

}  // namespace nearby::g3
