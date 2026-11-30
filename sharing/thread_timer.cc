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

#include <memory>
#include <string>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/single_thread_executor.h"
#include "sharing/internal/public/logging.h"

namespace nearby::sharing {

ThreadTimer::ThreadTimer(SingleThreadExecutor& task_runner, std::string name,
                         absl::Duration delay, absl::AnyInvocable<void()> task)
    : name_(std::move(name)), state_(std::make_shared<State>()) {
  if (!task) {
    return;
  }
  {
    absl::MutexLock lock(state_->mutex);
    state_->status = Status::kPending;
    state_->task = std::move(task);
  }
  // Do not capture any member variables by reference in the lambda, as the
  // object may be deleted before the task is run.
  if (!task_runner.DelayedExecute(delay, [state = state_, name = name_]() {
        absl::AnyInvocable<void()> task_to_run;
        {
          absl::MutexLock lock(state->mutex);
          if (state->status == Status::kPending) {
            state->status = Status::kFired;
            task_to_run = std::move(state->task);
          }
        }
        if (task_to_run) {
          LOG(INFO) << "Timer " << name << " fired.";
          std::move(task_to_run)();
        } else {
          VLOG(1) << "Timer " << name << " expired but was cancelled.";
        }
      })) {
    absl::AnyInvocable<void()> unscheduled_task;
    {
      absl::MutexLock lock(state_->mutex);
      state_->status = Status::kCancelled;
      unscheduled_task = std::move(state_->task);
    }
  }
}

ThreadTimer::~ThreadTimer() { Cancel(); }

void ThreadTimer::Cancel() {
  absl::AnyInvocable<void()> cancelled_task;
  Status prev_status;
  {
    absl::MutexLock lock(state_->mutex);
    prev_status = state_->status;
    if (prev_status == Status::kPending) {
      state_->status = Status::kCancelled;
      cancelled_task = std::move(state_->task);
    }
  }
  if (prev_status == Status::kPending) {
    LOG(INFO) << "Timer " << name_ << " cancelled.";
  } else {
    VLOG(1) << "Trying to cancel Timer " << name_ << ", but it was already "
            << (prev_status == Status::kFired ? "fired" : "cancelled");
  }
}

bool ThreadTimer::IsRunning() const {
  absl::MutexLock lock(state_->mutex);
  return state_->status == Status::kPending;
}

}  // namespace nearby::sharing
