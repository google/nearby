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

#import "internal/platform/implementation/apple/Mediums/Aware/GNCWiFiAwarePairingUIState.h"

#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>

NS_ASSUME_NONNULL_BEGIN

/** Runs and removes every block in `waiters`, including any added while draining. */
static void DrainWaiters(NSMutableArray<dispatch_block_t> *waiters) {
  while (waiters.count > 0) {
    NSArray<dispatch_block_t> *ready = [waiters copy];
    [waiters removeAllObjects];
    for (dispatch_block_t block in ready) {
      block();
    }
  }
}

@implementation GNCWiFiAwarePairingUIState {
  NSInteger _pendingPublishDismissals;
  NSInteger _pendingSubscribeDismissals;
  NSMutableArray<dispatch_block_t> *_publishDismissalWaiters;
  NSMutableArray<dispatch_block_t> *_subscribeDismissalWaiters;
}

- (instancetype)init {
  self = [super init];
  if (self) {
    _publishDismissalWaiters = [NSMutableArray array];
    _subscribeDismissalWaiters = [NSMutableArray array];
  }
  return self;
}

- (void)publishDismissalStarted {
  _pendingPublishDismissals++;
}

- (void)publishDismissalFinished {
  if (--_pendingPublishDismissals > 0) {
    return;
  }
  DrainWaiters(_publishDismissalWaiters);
}

- (void)performAfterPublishDismissals:(dispatch_block_t)block {
  if (_pendingPublishDismissals > 0) {
    [_publishDismissalWaiters addObject:block];
    return;
  }
  block();
}

- (void)subscribeDismissalStarted {
  _pendingSubscribeDismissals++;
}

- (void)subscribeDismissalFinished {
  if (--_pendingSubscribeDismissals > 0) {
    return;
  }
  _showingSubscribingPairingUI = NO;
  DrainWaiters(_subscribeDismissalWaiters);
}

- (void)performAfterSubscribeDismissals:(dispatch_block_t)block {
  if (_pendingSubscribeDismissals > 0) {
    [_subscribeDismissalWaiters addObject:block];
    return;
  }
  block();
}

@end

NS_ASSUME_NONNULL_END
