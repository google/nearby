// Copyright 2020 Google LLC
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

#ifndef PLATFORM_IMPL_SHARED_SINGLE_THREAD_EXECUTOR_H_
#define PLATFORM_IMPL_SHARED_SINGLE_THREAD_EXECUTOR_H_

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "gloop/thread/executor.h"
#include "gloop/thread/threadpool.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/runnable.h"

namespace nearby::shared {

// An Executor that uses a single worker thread operating off an unbounded
// queue.
class SingleThreadExecutor final : public api::SingleThreadExecutor {
 public:
  SingleThreadExecutor()
      : thread_pool_(std::make_unique<ThreadPool>(1)),
        executor_ptr_(thread_pool_.get()) {}
  ~SingleThreadExecutor() override { DoShutdown(); }

  SingleThreadExecutor(const SingleThreadExecutor&) = delete;
  SingleThreadExecutor& operator=(const SingleThreadExecutor&) = delete;

  bool Execute(Runnable&& runnable) ABSL_LOCKS_EXCLUDED(mutex_) override {
    if (!runnable) {
      return false;
    }
    absl::MutexLock lock(mutex_);
    // `thread_pool_` is null once shutdown begins.
    if (!thread_pool_) {
      return false;
    }
    thread_pool_->Schedule(std::move(runnable));
    return true;
  }

  bool DelayedExecute(absl::Duration delay, Runnable&& runnable)
      ABSL_LOCKS_EXCLUDED(mutex_) override {
    if (delay <= absl::ZeroDuration()) {
      return Execute(std::move(runnable));
    }
    if (!runnable) {
      return false;
    }
    constexpr absl::Duration kMaxDelay =
        absl::Milliseconds(std::numeric_limits<int>::max());
    absl::Duration clamped_delay = std::min(delay, kMaxDelay);
    absl::MutexLock lock(mutex_);
    // `thread_pool_` is null once shutdown begins.
    if (!thread_pool_) {
      return false;
    }
    thread_pool_->ScheduleAt(
        absl::Now() + clamped_delay,
        [this, runnable = std::move(runnable)]() mutable {
          if (shutting_down_.load(std::memory_order_acquire)) {
            return;
          }
          runnable();
        });
    return true;
  }

  // Shuts down the executor. Sequential calls are idempotent, but callers must
  // not invoke `Shutdown()` concurrently from multiple threads (see
  // `api::Executor::Shutdown()`).
  void Shutdown() ABSL_LOCKS_EXCLUDED(mutex_) override { DoShutdown(); }

  bool IsRunningOnExecutor() const override {
    const thread::Executor* current = thread::Executor::CurrentExecutor();
    return current != nullptr &&
           current == executor_ptr_.load(std::memory_order_acquire);
  }

  bool InShutdown() const {
    return shutting_down_.load(std::memory_order_acquire);
  }

 private:
  // Must not be invoked concurrently from multiple threads.
  void DoShutdown() ABSL_LOCKS_EXCLUDED(mutex_) {
    std::unique_ptr<ThreadPool> thread_pool;
    {
      absl::MutexLock lock(mutex_);
      shutting_down_.store(true, std::memory_order_release);
      thread_pool = std::move(thread_pool_);
    }
    // Destroy `thread_pool` outside `mutex_` so worker threads are joined
    // without deadlocking re-entrant `Execute()`/`DelayedExecute()` calls.
    thread_pool.reset();
    executor_ptr_.store(nullptr, std::memory_order_release);
  }

  mutable absl::Mutex mutex_;
  std::atomic<bool> shutting_down_{false};
  std::unique_ptr<ThreadPool> thread_pool_ ABSL_GUARDED_BY(mutex_);
  std::atomic<const thread::Executor*> executor_ptr_{nullptr};
};

}  // namespace nearby::shared

#endif  // PLATFORM_IMPL_SHARED_SINGLE_THREAD_EXECUTOR_H_
