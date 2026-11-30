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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_TIMER_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_TIMER_H_

#include <cstdint>
#include <memory>
#include <string>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {

// A one-shot timer that runs a task on the `task_runner` thread on expiration.
//
// The timer is started when the object is created. The timer can be cancelled
// by calling `Cancel()` or destroying the `ThreadTimer`. If `Cancel()` or
// `~ThreadTimer()` is called from the `task_runner` thread before expiration,
// `task` will not be run. If `Cancel()` or `~ThreadTimer()` is called from a
// different thread while `task_runner` is still active, neither call blocks
// waiting for an already in-flight `task` on `task_runner`; owners capturing
// `this` must therefore destroy themselves on `task_runner`, shut down
// `task_runner` first (`SingleThreadExecutor::Shutdown()` blocks until
// in-flight tasks complete), or guard `this` with a weak pointer.
//
// This class is thread-safe.
class ThreadTimer {
 public:
  explicit ThreadTimer(SingleThreadExecutor& task_runner, std::string name,
                       absl::Duration delay, absl::AnyInvocable<void()> task);
  ThreadTimer(const ThreadTimer&) = delete;
  ThreadTimer& operator=(const ThreadTimer&) = delete;
  ~ThreadTimer();

  // Cancels the timer if it has not yet fired, releasing the scheduled `task`.
  void Cancel();

  // Returns true if the timer is still pending (neither expired nor cancelled).
  bool IsRunning() const;

 private:
  enum class Status : uint8_t {
    kPending,
    kFired,
    kCancelled,
  };

  struct State {
    absl::Mutex mutex;
    Status status ABSL_GUARDED_BY(mutex) = Status::kCancelled;
    absl::AnyInvocable<void()> task ABSL_GUARDED_BY(mutex);
  };

  const std::string name_;
  const std::shared_ptr<State> state_;
};

}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_TIMER_H_
