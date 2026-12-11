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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_CHECKER_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_CHECKER_H_

#include "absl/base/thread_annotations.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/logging.h"

#if defined(NEARBY_CHROMIUM)
#define NEARBY_DCHECK_IS_ON() DCHECK_IS_ON()
#elif !defined(NDEBUG)
#define NEARBY_DCHECK_IS_ON() 1
#else
#define NEARBY_DCHECK_IS_ON() 0
#endif

namespace nearby::thread_checker_internal {

// Implementation detail of `NEARBY_DCHECK_ON_EXECUTOR`.
//
// Verifies at runtime (when `DCHECK` is enabled) that the calling thread is
// currently running on `executor`, logging `file` and `line` on failure, and
// asserts `executor` for Clang thread-safety analysis
// (`ABSL_ASSERT_EXCLUSIVE_LOCK`).
inline void CheckOnExecutor(const api::SingleThreadExecutor& executor,
                            const char* file, int line)
    ABSL_ASSERT_EXCLUSIVE_LOCK(executor) {
#if NEARBY_DCHECK_IS_ON()
  DCHECK(executor.IsRunningOnExecutor())
      << "Not running on expected SingleThreadExecutor (called from "
      << (file != nullptr ? file : "<unknown>") << ":" << line << ")";
#else
  (void)executor;
  (void)file;
  (void)line;
#endif
}

}  // namespace nearby::thread_checker_internal

// Verifies when `DCHECK` is enabled that the current thread is executing on
// `executor` (a `nearby::SingleThreadExecutor` or
// `nearby::api::SingleThreadExecutor`), logging the callsite file and line
// number on failure. No-op at runtime when `DCHECK` is disabled while still
// asserting `executor` for Clang thread-safety analysis.
#define NEARBY_DCHECK_ON_EXECUTOR(executor)                                \
  ::nearby::thread_checker_internal::CheckOnExecutor((executor), __FILE__, \
                                                     __LINE__)

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_CHECKER_H_
