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

#include "internal/platform/implementation/g3/single_thread_executor.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

#include "absl/container/btree_map.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/runnable.h"

namespace nearby::g3 {

SingleThreadExecutor::SingleThreadExecutor()
    : name_(absl::StrFormat("G3 single thread executor %p", this)),
      clock_state_(std::make_shared<SimulatedClockState>()) {
  absl::MutexLock lock(clock_state_->mutex);
  clock_state_->executor = &executor_;
}

SingleThreadExecutor::~SingleThreadExecutor() { Shutdown(); }

bool SingleThreadExecutor::Execute(Runnable&& runnable) {
  return executor_.Execute(std::move(runnable));
}

bool SingleThreadExecutor::DelayedExecute(absl::Duration delay,
                                          Runnable&& runnable) {
  if (delay <= absl::ZeroDuration()) {
    return Execute(std::move(runnable));
  }
  if (!runnable || executor_.InShutdown()) {
    return false;
  }
  constexpr absl::Duration kMaxDelay =
      absl::Milliseconds(std::numeric_limits<int>::max());
  absl::Duration clamped_delay = std::min(delay, kMaxDelay);
  if (!MediumEnvironment::Instance()
           .GetEnvironmentConfig()
           .use_simulated_clock) {
    return executor_.DelayedExecute(clamped_delay, std::move(runnable));
  }

  MediumEnvironment::Instance().AddSimulatedClockObserver(
      name_, [state = clock_state_]() { RunReadyTasks(state); });
  absl::Time trigger_time = MediumEnvironment::Instance().Now() + clamped_delay;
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
    MediumEnvironment::Instance().RemoveSimulatedClockObserver(name_);
    return false;
  }
  return true;
}

void SingleThreadExecutor::Shutdown() {
  absl::btree_multimap<absl::Time, Runnable> canceled_tasks;
  bool should_remove_observer = false;
  {
    absl::MutexLock lock(clock_state_->mutex);
    clock_state_->closed = true;
    clock_state_->executor = nullptr;
    should_remove_observer = clock_state_->observer_registered;
    clock_state_->observer_registered = false;
    canceled_tasks.swap(clock_state_->tasks);
  }
  if (should_remove_observer) {
    MediumEnvironment::Instance().RemoveSimulatedClockObserver(name_);
  }
  executor_.Shutdown();
}

bool SingleThreadExecutor::IsRunningOnExecutor() const {
  return executor_.IsRunningOnExecutor();
}

void SingleThreadExecutor::RunReadyTasks(
    const std::shared_ptr<SimulatedClockState>& state) {
  if (!MediumEnvironment::Instance()
           .GetEnvironmentConfig()
           .use_simulated_clock) {
    return;
  }
  absl::Time current_time = MediumEnvironment::Instance().Now();
  absl::MutexLock lock(state->mutex);
  if (state->closed || state->executor == nullptr) {
    return;
  }
  for (auto it = state->tasks.begin(); it != state->tasks.end();) {
    if (it->first <= current_time) {
      state->executor->Execute(std::move(it->second));
      it = state->tasks.erase(it);
    } else {
      break;
    }
  }
}

}  // namespace nearby::g3
