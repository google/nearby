// Copyright 2021 Google LLC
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

#ifndef PLATFORM_IMPL_G3_TIMER_H_
#define PLATFORM_IMPL_G3_TIMER_H_

#include <memory>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/implementation/scheduled_executor.h"
#include "internal/platform/implementation/timer.h"

namespace nearby::g3 {

class Timer : public api::Timer {
 public:
  explicit Timer(api::ScheduledExecutor* absl_nonnull executor);
  Timer(const Timer&) = delete;
  Timer& operator=(const Timer&) = delete;
  ~Timer() override;

  // Single-use: `Create()` may succeed at most once and cannot be called after
  // `Stop()`.
  bool Create(int delay, int interval,
              absl::AnyInvocable<void()> callback) override
      ABSL_LOCKS_EXCLUDED(mutex_);
  bool Stop() override ABSL_LOCKS_EXCLUDED(mutex_);

 private:
  struct State;

  absl::Mutex mutex_;
  bool stopped_ ABSL_GUARDED_BY(mutex_) = false;
  std::shared_ptr<State> state_ ABSL_GUARDED_BY(mutex_);
  api::ScheduledExecutor* absl_nonnull const executor_;
};

}  // namespace nearby::g3

#endif  // PLATFORM_IMPL_G3_TIMER_H_
