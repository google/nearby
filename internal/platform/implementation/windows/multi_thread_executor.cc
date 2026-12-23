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

#include "internal/platform/implementation/windows/multi_thread_executor.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

#include "internal/platform/implementation/windows/thread_pool.h"
#include "internal/platform/logging.h"
#include "internal/platform/runnable.h"

namespace nearby {
namespace windows {

MultiThreadExecutor::MultiThreadExecutor(int32_t max_concurrency)
    : thread_pool_(ThreadPool::Create(
          max_concurrency > 0 ? static_cast<uint32_t>(max_concurrency) : 1)) {
  DCHECK_GE(max_concurrency, 1);
  DCHECK(thread_pool_ != nullptr);
}

MultiThreadExecutor::~MultiThreadExecutor() { Shutdown(); }

bool MultiThreadExecutor::Execute(Runnable&& runnable) {
  if (shut_down_.load(std::memory_order_acquire)) {
    VLOG(1) << __func__ << ": Attempt to Execute on a shut down executor.";
    return false;
  }

  if (runnable == nullptr) {
    LOG(ERROR) << __func__ << ": Runnable was null.";
    return false;
  }

  if (thread_pool_ == nullptr) {
    return false;
  }

  return thread_pool_->Run(std::move(runnable));
}

void MultiThreadExecutor::Shutdown() {
  if (!shut_down_.exchange(true, std::memory_order_acq_rel)) {
    if (thread_pool_ != nullptr) {
      thread_pool_->ShutDown();
    }
    return;
  }
  VLOG(1) << __func__ << ": Attempt to Shutdown on a shut down executor.";
}

}  // namespace windows
}  // namespace nearby
