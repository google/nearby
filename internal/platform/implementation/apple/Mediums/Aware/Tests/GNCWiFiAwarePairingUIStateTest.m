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
#import <XCTest/XCTest.h>

@interface GNCWiFiAwarePairingUIStateTest : XCTestCase
@end

@implementation GNCWiFiAwarePairingUIStateTest

#pragma mark - Nothing pending

- (void)testPerformAfterPublishDismissals_withNothingPending_runsBlockSynchronously {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger runCount = 0;

  [state performAfterPublishDismissals:^{
    runCount++;
  }];

  XCTAssertEqual(runCount, 1);
}

- (void)testPerformAfterSubscribeDismissals_withNothingPending_runsBlockSynchronously {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger runCount = 0;

  [state performAfterSubscribeDismissals:^{
    runCount++;
  }];

  XCTAssertEqual(runCount, 1);
}

#pragma mark - Deferral until the last dismissal

- (void)testPerformAfterPublishDismissals_defersBlockUntilLastOfTwoDismissalsFinishes {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger runCount = 0;
  [state publishDismissalStarted];
  [state publishDismissalStarted];

  [state performAfterPublishDismissals:^{
    runCount++;
  }];
  XCTAssertEqual(runCount, 0);

  [state publishDismissalFinished];
  XCTAssertEqual(runCount, 0);

  [state publishDismissalFinished];
  XCTAssertEqual(runCount, 1);
}

- (void)testPerformAfterSubscribeDismissals_defersBlockUntilLastOfTwoDismissalsFinishes {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger runCount = 0;
  [state subscribeDismissalStarted];
  [state subscribeDismissalStarted];

  [state performAfterSubscribeDismissals:^{
    runCount++;
  }];
  XCTAssertEqual(runCount, 0);

  [state subscribeDismissalFinished];
  XCTAssertEqual(runCount, 0);

  [state subscribeDismissalFinished];
  XCTAssertEqual(runCount, 1);
}

- (void)testPerformAfterSubscribeDismissals_runsWaitersInOrderAndOnlyOnce {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  NSMutableArray<NSString *> *order = [NSMutableArray array];
  [state subscribeDismissalStarted];
  [state performAfterSubscribeDismissals:^{
    [order addObject:@"first"];
  }];
  [state performAfterSubscribeDismissals:^{
    [order addObject:@"second"];
  }];

  [state subscribeDismissalFinished];
  // A later dismissal cycle must not run the already drained waiters again.
  [state subscribeDismissalStarted];
  [state subscribeDismissalFinished];

  XCTAssertEqualObjects(order, (@[ @"first", @"second" ]));
}

#pragma mark - Waiters added while draining

- (void)testPublishDismissalFinished_runsWaiterEnqueuedWhileDraining {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger lateRunCount = 0;
  [state publishDismissalStarted];
  [state performAfterPublishDismissals:^{
    // A waiter that starts another dismissal (e.g. its attempt is stopped right away) and queues
    // a block behind it.
    [state publishDismissalStarted];
    [state performAfterPublishDismissals:^{
      lateRunCount++;
    }];
    XCTAssertEqual(lateRunCount, 0);
    [state publishDismissalFinished];
  }];

  [state publishDismissalFinished];

  XCTAssertEqual(lateRunCount, 1);
}

- (void)testSubscribeDismissalFinished_runsWaiterEnqueuedWhileDraining {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger lateRunCount = 0;
  [state subscribeDismissalStarted];
  [state performAfterSubscribeDismissals:^{
    [state subscribeDismissalStarted];
    [state performAfterSubscribeDismissals:^{
      lateRunCount++;
    }];
    XCTAssertEqual(lateRunCount, 0);
    [state subscribeDismissalFinished];
  }];

  [state subscribeDismissalFinished];

  XCTAssertEqual(lateRunCount, 1);
}

#pragma mark - Subscribing flag

- (void)testSubscribeDismissalFinished_clearsShowingFlagOnlyAfterLastDismissal {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  state.showingSubscribingPairingUI = YES;
  [state subscribeDismissalStarted];
  [state subscribeDismissalStarted];

  [state subscribeDismissalFinished];
  XCTAssertTrue(state.showingSubscribingPairingUI);

  [state subscribeDismissalFinished];
  XCTAssertFalse(state.showingSubscribingPairingUI);
}

- (void)testSubscribeDismissalFinished_clearsShowingFlagBeforeRunningWaiters {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  state.showingSubscribingPairingUI = YES;
  __block BOOL flagSeenByWaiter = YES;
  [state subscribeDismissalStarted];
  [state performAfterSubscribeDismissals:^{
    flagSeenByWaiter = state.showingSubscribingPairingUI;
  }];

  [state subscribeDismissalFinished];

  XCTAssertFalse(flagSeenByWaiter);
}

#pragma mark - Role independence

- (void)testPendingPublishDismissal_doesNotDeferSubscribeBlockOrClearShowingFlag {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  state.showingSubscribingPairingUI = YES;
  __block NSInteger subscribeRunCount = 0;
  [state publishDismissalStarted];

  [state performAfterSubscribeDismissals:^{
    subscribeRunCount++;
  }];
  [state publishDismissalFinished];

  XCTAssertEqual(subscribeRunCount, 1);
  XCTAssertTrue(state.showingSubscribingPairingUI);
}

- (void)testPendingSubscribeDismissal_doesNotDeferPublishBlock {
  GNCWiFiAwarePairingUIState *state = [[GNCWiFiAwarePairingUIState alloc] init];
  __block NSInteger publishRunCount = 0;
  [state subscribeDismissalStarted];

  [state performAfterPublishDismissals:^{
    publishRunCount++;
  }];

  XCTAssertEqual(publishRunCount, 1);
}

@end
