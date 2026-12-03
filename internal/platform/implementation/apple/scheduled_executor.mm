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

#import "internal/platform/implementation/apple/scheduled_executor.h"

#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>

#include <cstdint>
#include <memory>
#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#import "internal/platform/implementation/apple/Log/GNCLogger.h"
#include "internal/platform/runnable.h"

// Defines the state of a scheduled task. This enum is at global scope
// to be accessible by the global Objective-C++ classes below.
enum class GNCScheduledTaskState {
  kScheduled,
  kRunning,
  kDone,
  kCanceled,
};

// An Objective-C object to hold the shared state between the cancelable handle,
// the tracked dispatch timer source, and the scheduled block. Its lifetime is
// managed by ARC.
@interface GNCScheduledTask : NSObject {
 @public
  absl::Mutex _mutex;
  // The user-provided runnable to execute. Cleared once claimed for execution or
  // canceled so captured state is released eagerly.
  nearby::Runnable _runnable ABSL_GUARDED_BY(_mutex);
  // One-shot GCD timer source firing this task. Cleared once fired or canceled.
  dispatch_source_t _timer ABSL_GUARDED_BY(_mutex);
  // The state machine for the task's lifecycle.
  GNCScheduledTaskState _state ABSL_GUARDED_BY(_mutex);
}
- (instancetype)initWithRunnable:(nearby::Runnable &&)runnable;
- (BOOL)cancel;
@end

@implementation GNCScheduledTask

- (instancetype)initWithRunnable:(nearby::Runnable &&)runnable {
  if ((self = [super init])) {
    absl::MutexLock lock(_mutex);
    _runnable = std::move(runnable);
    _state = GNCScheduledTaskState::kScheduled;
  }
  return self;
}

- (BOOL)cancel {
  nearby::Runnable canceledRunnable;
  dispatch_source_t timerToCancel = nil;
  BOOL canceled = NO;
  {
    absl::MutexLock lock(_mutex);
    if (_state == GNCScheduledTaskState::kCanceled) {
      return YES;
    }
    if (_state == GNCScheduledTaskState::kScheduled) {
      _state = GNCScheduledTaskState::kCanceled;
      canceledRunnable = std::move(_runnable);
      timerToCancel = _timer;
      _timer = nil;
      canceled = YES;
    }
  }
  if (timerToCancel != nil) {
    dispatch_source_cancel(timerToCancel);
  }
  return canceled;
}

@end

/** Thread-safe wrapper around `NSOperationQueue` coordinating submission with shutdown. */
@interface GNCOperationQueueImpl : NSObject
/** Creates an instance with the given `maxConcurrency`. */
+ (instancetype)implWithMaxConcurrency:(int)maxConcurrency;
/** Enqueues `block` unless shutdown has started; returns `YES` if queued. */
- (BOOL)submitWithBlock:(dispatch_block_t)block;
/** Atomically stops tracking `task` and enqueues `block` unless shutdown has started. */
- (void)submitPendingTask:(GNCScheduledTask *)task withBlock:(dispatch_block_t)block;
/** Tracks and starts a one-shot timer for `task` unless shutdown has started. */
- (BOOL)scheduleTask:(GNCScheduledTask *)task
               delay:(absl::Duration)duration
               block:(dispatch_block_t)block;
/** Stops tracking `task` once it has fired or been canceled. */
- (void)unregisterPendingTask:(GNCScheduledTask *)task;
/** Returns `YES` if shutdown has started. */
- (BOOL)isShuttingDown;
/** Returns `YES` if the calling thread is currently executing an operation on this queue. */
- (BOOL)isRunningOnQueue;
/** Marks the queue as shutting down and returns tracked pending tasks on the first call only. */
- (NSSet<GNCScheduledTask *> *)beginShutdownAndTakePendingTasks;
/** Blocks until all queued operations finish without holding the internal mutex. */
- (void)waitUntilAllOperationsAreFinished;
@end

@implementation GNCOperationQueueImpl {
  NSOperationQueue *_queue;
  absl::Mutex _mutex;
  BOOL _shuttingDown ABSL_GUARDED_BY(_mutex);
  NSMutableSet<GNCScheduledTask *> *_pendingTasks ABSL_GUARDED_BY(_mutex);
}

+ (instancetype)implWithMaxConcurrency:(int)maxConcurrency {
  GNCOperationQueueImpl *impl = [[GNCOperationQueueImpl alloc] init];
  if (impl) {
    impl->_queue = [[NSOperationQueue alloc] init];
    impl->_queue.maxConcurrentOperationCount = maxConcurrency;
    absl::MutexLock lock(impl->_mutex);
    impl->_pendingTasks = [NSMutableSet set];
  }
  return impl;
}

- (BOOL)submitWithBlock:(dispatch_block_t)block {
  absl::MutexLock lock(_mutex);
  if (_shuttingDown) {
    return NO;
  }
  [_queue addOperationWithBlock:block];
  return YES;
}

- (void)submitPendingTask:(GNCScheduledTask *)task withBlock:(dispatch_block_t)block {
  absl::MutexLock lock(_mutex);
  [_pendingTasks removeObject:task];
  if (_shuttingDown) {
    return;
  }
  [_queue addOperationWithBlock:block];
}

- (BOOL)scheduleTask:(GNCScheduledTask *)task
               delay:(absl::Duration)duration
               block:(dispatch_block_t)block {
  absl::MutexLock lock(_mutex);
  if (_shuttingDown) {
    return NO;
  }
  dispatch_source_t timer =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, /*handle=*/0, /*mask=*/0,
                             dispatch_get_global_queue(DISPATCH_TARGET_QUEUE_DEFAULT, 0));
  if (timer == nil) {
    return NO;
  }
  [_pendingTasks addObject:task];
  {
    absl::MutexLock taskLock(task->_mutex);
    task->_timer = timer;
  }
  dispatch_time_t startTime = DISPATCH_TIME_FOREVER;
  if (duration <= absl::ZeroDuration()) {
    startTime = dispatch_time(DISPATCH_TIME_NOW, 0);
  } else if (duration != absl::InfiniteDuration()) {
    int64_t delayNanos = absl::ToInt64Nanoseconds(duration);
    startTime = dispatch_time(DISPATCH_TIME_NOW, delayNanos);
  }
  dispatch_source_set_event_handler(timer, block);
  dispatch_source_set_timer(timer, startTime, DISPATCH_TIME_FOREVER, /*leeway=*/0);
  dispatch_resume(timer);
  return YES;
}

- (void)unregisterPendingTask:(GNCScheduledTask *)task {
  absl::MutexLock lock(_mutex);
  [_pendingTasks removeObject:task];
}

- (BOOL)isShuttingDown {
  absl::MutexLock lock(_mutex);
  return _shuttingDown;
}

- (BOOL)isRunningOnQueue {
  return [NSOperationQueue currentQueue] == _queue;
}

- (NSSet<GNCScheduledTask *> *)beginShutdownAndTakePendingTasks {
  absl::MutexLock lock(_mutex);
  if (_shuttingDown) {
    return nil;
  }
  _shuttingDown = YES;
  NSSet<GNCScheduledTask *> *pending = [_pendingTasks copy];
  [_pendingTasks removeAllObjects];
  return pending;
}

- (void)waitUntilAllOperationsAreFinished {
  [_queue waitUntilAllOperationsAreFinished];
}

@end

// An implementation of api::Cancelable that controls a GNCScheduledTask.
// This is an Objective-C++ class to allow for ARC-managed ivars.
class ExecutorCancelable : public nearby::api::Cancelable {
 public:
  ExecutorCancelable(GNCOperationQueueImpl *impl, GNCScheduledTask *task)
      : impl_(impl), task_(task) {}
  ~ExecutorCancelable() override = default;
  ExecutorCancelable(const ExecutorCancelable &) = delete;
  ExecutorCancelable &operator=(const ExecutorCancelable &) = delete;

  bool Cancel() override {
    BOOL canceled = [task_ cancel];
    if (canceled) {
      __strong __typeof__(impl_) strongImpl = impl_;
      [strongImpl unregisterPendingTask:task_];
    }
    return canceled;
  }

 private:
  __weak GNCOperationQueueImpl *impl_;
  // ARC-managed strong reference to the shared task state.
  __strong GNCScheduledTask *task_;
};

namespace nearby {
namespace apple {
namespace {

#if defined(__APPLE__) && !defined(GITHUB_BUILD) && defined(__cpp_exceptions)
static_assert(false, "Nearby Apple platform implementation must be compiled with "
                     "-fno-exceptions");
#endif

void ExecuteRunnable(Runnable &runnable) {
  @try {
#if defined(__cpp_exceptions)
    try {
      runnable();
    } catch (const std::exception &e) {
      GNCLoggerError(@"Runnable threw C++ exception: %s", e.what());
    } catch (...) {
      GNCLoggerError(@"Runnable threw unknown C++ exception");
    }
#else
    runnable();
#endif
  } @catch (NSException *e) {
    GNCLoggerError(@"Runnable threw ObjC exception: %@: %@", e.name, e.reason);
  }
}

}  // namespace

ScheduledExecutor::ScheduledExecutor() { impl_ = [GNCOperationQueueImpl implWithMaxConcurrency:1]; }

ScheduledExecutor::ScheduledExecutor(int max_concurrency) {
  impl_ = [GNCOperationQueueImpl implWithMaxConcurrency:max_concurrency];
}

ScheduledExecutor::~ScheduledExecutor() {
  Shutdown();
  impl_ = nil;
}

std::shared_ptr<api::Cancelable> ScheduledExecutor::Schedule(Runnable &&runnable,
                                                             absl::Duration duration) {
  if (!runnable || [impl_ isShuttingDown]) {
    return std::shared_ptr<api::Cancelable>(nullptr);
  }

  // Create the shared task object. ARC will manage its lifetime.
  GNCScheduledTask *task = [[GNCScheduledTask alloc] initWithRunnable:std::move(runnable)];

  __weak __typeof__(impl_) weakImpl = impl_;
  dispatch_block_t timerHandler = ^{
    dispatch_source_t timerToCancel = nil;
    BOOL shouldRun = NO;
    {
      absl::MutexLock taskLock(task->_mutex);
      timerToCancel = task->_timer;
      task->_timer = nil;
      shouldRun = (task->_state == GNCScheduledTaskState::kScheduled);
    }
    if (timerToCancel != nil) {
      dispatch_source_cancel(timerToCancel);
    }
    if (!shouldRun) {
      return;
    }

    __strong __typeof__(weakImpl) strongImpl = weakImpl;
    if (!strongImpl) {
      return;
    }
    // If shutdown has started, `Shutdown()` already claimed `task` from `_pendingTasks` and
    // cancels it synchronously (or `Cancel()` already canceled it). Avoid calling `[task cancel]`
    // on this GCD thread so it cannot race with `Shutdown()` and destroy the runnable afterward.
    [strongImpl submitPendingTask:task
                        withBlock:^{
      if ([strongImpl isShuttingDown]) {
        [task cancel];
        return;
      }
      nearby::Runnable runnableToRun;
      {
        absl::MutexLock taskLock(task->_mutex);
        if (task->_state != GNCScheduledTaskState::kScheduled) {
          return;
        }
        task->_state = GNCScheduledTaskState::kRunning;
        runnableToRun = std::move(task->_runnable);
      }
      if (runnableToRun) {
        ExecuteRunnable(runnableToRun);
      }
      {
        absl::MutexLock taskLock(task->_mutex);
        task->_state = GNCScheduledTaskState::kDone;
      }
    }];
  };

  if (![impl_ scheduleTask:task delay:duration block:timerHandler]) {
    return std::shared_ptr<api::Cancelable>(nullptr);
  }

  return std::make_shared<ExecutorCancelable>(impl_, task);
}

bool ScheduledExecutor::Execute(Runnable &&runnable) {
  if (!runnable) {
    return false;
  }
  // Submit the runnable to the queue if not shutting down.
  __block Runnable local_runnable = std::move(runnable);
  return [impl_ submitWithBlock:^{
    ExecuteRunnable(local_runnable);
  }];
}

bool ScheduledExecutor::IsRunningOnExecutor() const { return [impl_ isRunningOnQueue]; }

void ScheduledExecutor::Shutdown() {
  // Prevent new/delayed operations from being queued/executed and cancel pending timers.
  NSSet<GNCScheduledTask *> *pendingTasks = [impl_ beginShutdownAndTakePendingTasks];
  if (pendingTasks == nil) {
    return;
  }
  for (GNCScheduledTask *task in pendingTasks) {
    [task cancel];
  }

  // Block until all currently executing operations finish.
  dispatch_group_t group = dispatch_group_create();
  dispatch_group_async(group, dispatch_get_global_queue(DISPATCH_TARGET_QUEUE_DEFAULT, 0), ^{
    [impl_ waitUntilAllOperationsAreFinished];
  });
  dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
}

}  // namespace apple
}  // namespace nearby
