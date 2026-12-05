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

#include "absl/base/attributes.h"
#include "internal/platform/implementation/single_thread_executor.h"
#include "internal/platform/logging.h"

#if defined(NEARBY_CHROMIUM)
#define NEARBY_DCHECK_IS_ON() DCHECK_IS_ON()
#elif !defined(NDEBUG)
#define NEARBY_DCHECK_IS_ON() 1
#else
#define NEARBY_DCHECK_IS_ON() 0
#endif

namespace nearby {

// Verifies at runtime (when `DCHECK` is enabled) that code is currently
// executing on a given `SingleThreadExecutor`.
//
// Stores a non-owning reference to the executor; the `ThreadChecker` must not
// outlive the `SingleThreadExecutor` passed to its constructor.
//
// When `DCHECK` is enabled, a failed check terminates the process and logs the
// callsite file and line number. When `DCHECK` is disabled, all checks compile
// to no-ops and do not evaluate `IsRunningOnExecutor()` or macro arguments.
//
// Prefer using the `NEARBY_DCHECK_ON_THREAD` or `NEARBY_DCHECK_ON_EXECUTOR`
// macros so that the callsite's `__FILE__` and `__LINE__` are captured
// automatically and arguments are not evaluated when `DCHECK` is disabled.
class ThreadChecker {
 public:
  explicit ThreadChecker(
      const api::SingleThreadExecutor& executor ABSL_ATTRIBUTE_LIFETIME_BOUND)
      : executor_(executor) {}
  ThreadChecker(const ThreadChecker&) = delete;
  ThreadChecker& operator=(const ThreadChecker&) = delete;

  // Verifies that the calling thread is currently running on the bound
  // executor, logging `file` and `line` on failure.
  void Check(const char* file, int line) const { Check(executor_, file, line); }

  // Verifies that the calling thread is currently running on `executor`,
  // logging `file` and `line` on failure.
  static void Check(const api::SingleThreadExecutor& executor, const char* file,
                    int line) {
    DCHECK(executor.IsRunningOnExecutor())
        << "Not running on expected SingleThreadExecutor (called from "
        << (file != nullptr ? file : "<unknown>") << ":" << line << ")";
  }

 private:
  const api::SingleThreadExecutor& executor_;
};

}  // namespace nearby

// Verifies when `DCHECK` is enabled that the current thread is executing on the
// `SingleThreadExecutor` bound to `checker`, logging the callsite file and
// line number on failure. No-op when `DCHECK` is disabled.
#if NEARBY_DCHECK_IS_ON()
#define NEARBY_DCHECK_ON_THREAD(checker) (checker).Check(__FILE__, __LINE__)
#else
#define NEARBY_DCHECK_ON_THREAD(checker)       \
  do {                                         \
    if (false) {                               \
      (checker).Check(__FILE__, __LINE__);     \
    }                                          \
  } while (false)
#endif

// Verifies when `DCHECK` is enabled that the current thread is executing on
// `executor` (a `nearby::SingleThreadExecutor` or
// `nearby::api::SingleThreadExecutor`), logging the callsite file and line
// number on failure. No-op when `DCHECK` is disabled.
#if NEARBY_DCHECK_IS_ON()
#define NEARBY_DCHECK_ON_EXECUTOR(executor) \
  ::nearby::ThreadChecker::Check((executor), __FILE__, __LINE__)
#else
#define NEARBY_DCHECK_ON_EXECUTOR(executor)                        \
  do {                                                             \
    if (false) {                                                   \
      ::nearby::ThreadChecker::Check((executor), __FILE__, __LINE__); \
    }                                                              \
  } while (false)
#endif

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_THREAD_CHECKER_H_
