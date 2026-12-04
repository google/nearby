// Copyright 2023 Google LLC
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

#include "internal/test/fake_single_thread_executor.h"

#include <memory>
#include <thread>  // NOLINT(build/c++11)
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/runnable.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {

class FakeSingleThreadExecutor::Impl final : public api::SingleThreadExecutor {
 public:
  ~Impl() override { Shutdown(); }

  bool Execute(Runnable&& runnable) override {
    if (!runnable) {
      return false;
    }
    bool run_immediately = false;
    {
      absl::MutexLock lock(mutex_);
      if (shut_down_) {
        return false;
      }
      runnables_.push_back(std::move(runnable));
      run_immediately = run_executables_immediately_;
    }
    if (run_immediately) {
      RunAllExecutables();
    }
    return true;
  }

  bool DelayedExecute(absl::Duration delay, Runnable&& runnable) override {
    return Execute(std::move(runnable));
  }

  void Shutdown() override {
    {
      absl::MutexLock lock(mutex_);
      shut_down_ = true;
    }
    RunAllExecutables();
  }

  bool IsRunningOnExecutor() const override {
    absl::MutexLock lock(mutex_);
    return active_depth_ > 0 &&
           running_thread_id_ == std::this_thread::get_id();
  }

  void SetRunExecutablesImmediately(bool run_executables_immediately) {
    absl::MutexLock lock(mutex_);
    run_executables_immediately_ = run_executables_immediately;
  }

  void RunAllExecutables() {
    std::vector<Runnable> pending;
    const std::thread::id current_thread = std::this_thread::get_id();
    {
      absl::MutexLock lock(mutex_);
      if (active_depth_ > 0 && running_thread_id_ != current_thread) {
        auto is_idle = [this]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
          return active_depth_ == 0;
        };
        mutex_.Await(absl::Condition(&is_idle));
      }
      if (runnables_.empty()) {
        return;
      }
      pending.swap(runnables_);
      ++active_depth_;
      running_thread_id_ = current_thread;
    }

    while (true) {
      // Because `SingleThreadExecutor` ensures sequencing, run all pending
      // executables in order they were added to the vector.
      for (Runnable& runnable : pending) {
        runnable();
      }
      pending.clear();
      {
        absl::MutexLock lock(mutex_);
        if (runnables_.empty()) {
          if (--active_depth_ == 0) {
            running_thread_id_ = std::thread::id();
          }
          return;
        }
        pending.swap(runnables_);
      }
    }
  }

 private:
  mutable absl::Mutex mutex_;
  bool run_executables_immediately_ ABSL_GUARDED_BY(mutex_) = false;
  bool shut_down_ ABSL_GUARDED_BY(mutex_) = false;
  int active_depth_ ABSL_GUARDED_BY(mutex_) = 0;
  std::thread::id running_thread_id_ ABSL_GUARDED_BY(mutex_);
  std::vector<Runnable> runnables_ ABSL_GUARDED_BY(mutex_);
};

FakeSingleThreadExecutor::ImplPair FakeSingleThreadExecutor::MakeImpl() {
  auto impl = std::make_unique<Impl>();
  Impl* raw = impl.get();
  return {raw, std::move(impl)};
}

FakeSingleThreadExecutor::FakeSingleThreadExecutor()
    : FakeSingleThreadExecutor(MakeImpl()) {}

FakeSingleThreadExecutor::FakeSingleThreadExecutor(ImplPair impl_pair)
    : SingleThreadExecutor(std::move(impl_pair.owned)), impl_(impl_pair.raw) {}

FakeSingleThreadExecutor::~FakeSingleThreadExecutor() { impl_->Shutdown(); }

void FakeSingleThreadExecutor::SetRunExecutablesImmediately(
    bool run_executables_immediately) {
  impl_->SetRunExecutablesImmediately(run_executables_immediately);
}

void FakeSingleThreadExecutor::RunAllExecutables() {
  impl_->RunAllExecutables();
}

}  // namespace nearby
