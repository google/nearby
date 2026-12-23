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

#ifndef PLATFORM_IMPL_WINDOWS_MULTI_THREAD_EXECUTOR_H_
#define PLATFORM_IMPL_WINDOWS_MULTI_THREAD_EXECUTOR_H_

#include <atomic>
#include <cstdint>
#include <memory>

#include "internal/platform/implementation/executor.h"
#include "internal/platform/implementation/windows/thread_pool.h"
#include "internal/platform/runnable.h"

namespace nearby {
namespace windows {

// A multi-threaded executor backed by a Windows ThreadPool.
// `max_concurrency` must be >= 1 (clamped to 1 in release builds).
// `Execute()` is safe to call concurrently from multiple threads; `Shutdown()`
// is idempotent and waits for in-flight tasks to finish.
class MultiThreadExecutor final : public api::Executor {
 public:
  explicit MultiThreadExecutor(int32_t max_concurrency);
  MultiThreadExecutor(const MultiThreadExecutor&) = delete;
  MultiThreadExecutor& operator=(const MultiThreadExecutor&) = delete;
  ~MultiThreadExecutor() override;

  bool Execute(Runnable&& runnable) override;
  void Shutdown() override;

 private:
  const std::unique_ptr<ThreadPool> thread_pool_;
  std::atomic_bool shut_down_ = false;
};

}  // namespace windows
}  // namespace nearby

#endif  // PLATFORM_IMPL_WINDOWS_MULTI_THREAD_EXECUTOR_H_
