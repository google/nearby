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

#ifndef PLATFORM_IMPL_G3_SINGLE_THREAD_EXECUTOR_H_
#define PLATFORM_IMPL_G3_SINGLE_THREAD_EXECUTOR_H_

#include <memory>
#include <string>

#include "absl/base/thread_annotations.h"
#include "absl/container/btree_map.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/shared/single_thread_executor.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/runnable.h"

namespace nearby::g3 {

// An api::SingleThreadExecutor backed by shared::SingleThreadExecutor that
// honors MediumEnvironment's simulated clock for DelayedExecute() when enabled.
class SingleThreadExecutor final : public api::SingleThreadExecutor {
 public:
  SingleThreadExecutor();
  ~SingleThreadExecutor() override;

  SingleThreadExecutor(const SingleThreadExecutor&) = delete;
  SingleThreadExecutor& operator=(const SingleThreadExecutor&) = delete;

  bool Execute(Runnable&& runnable) override;
  bool DelayedExecute(absl::Duration delay, Runnable&& runnable) override;
  void Shutdown() override;
  bool IsRunningOnExecutor() const override;

 private:
  struct SimulatedClockState {
    absl::Mutex mutex;
    bool closed ABSL_GUARDED_BY(mutex) = false;
    bool observer_registered ABSL_GUARDED_BY(mutex) = false;
    shared::SingleThreadExecutor* executor ABSL_GUARDED_BY(mutex) = nullptr;
    absl::btree_multimap<absl::Time, Runnable> tasks ABSL_GUARDED_BY(mutex);
  };

  static void RunReadyTasks(const std::shared_ptr<SimulatedClockState>& state);

  shared::SingleThreadExecutor executor_;
  std::string name_;
  std::shared_ptr<SimulatedClockState> clock_state_;
};

}  // namespace nearby::g3

#endif  // PLATFORM_IMPL_G3_SINGLE_THREAD_EXECUTOR_H_
