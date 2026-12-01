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

#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>

NS_ASSUME_NONNULL_BEGIN

/**
 * Pairing UI state shared between `WifiAwareMedium` and the main-queue blocks / UI completion
 * handlers it schedules. All properties and methods must only be used on the main queue.
 *
 * Blocks capture this object (retained by ARC) rather than the C++ `this`, so they stay safe to run
 * after the owning `WifiAwareMedium` has been destroyed.
 */
@interface GNCWiFiAwarePairingUIState : NSObject
/** Bumped whenever publishing's pairing UI is dismissed, invalidating pending show attempts. */
@property(nonatomic) uint64_t publishGeneration;
/** Bumped whenever subscribing's pairing UI is dismissed, invalidating pending show attempts. */
@property(nonatomic) uint64_t subscribeGeneration;
/** Whether a subscribing pairing UI is currently presented (or being presented). */
@property(nonatomic, getter=isShowingSubscribingPairingUI) BOOL showingSubscribingPairingUI;

/**
 * Dismissal bookkeeping, one set per role.
 *
 * UIKit silently drops a presentation issued while a dismissal is still animating (about 350 ms),
 * and the dropped UI's completion never runs. A Start*() that follows a Stop*() closely must
 * therefore wait for the dismissal to finish before presenting its own pairing UI.
 *
 * Call `-*DismissalStarted` before asking for a dismissal and `-*DismissalFinished` from its
 * completion, exactly once per start. Present through `-performAfter*Dismissals:`, which runs the
 * block right away if no dismissal is in flight and otherwise once the last one has finished. The
 * block must re-check its generation, since the attempt it belongs to may have been stopped while
 * it waited.
 */
- (void)publishDismissalStarted;
- (void)publishDismissalFinished;
- (void)performAfterPublishDismissals:(dispatch_block_t)block;

- (void)subscribeDismissalStarted;
/**
 * Also clears `showingSubscribingPairingUI` once the last dismissal has finished, and not before,
 * so that a call that finds nothing to dismiss cannot clear it while an earlier call's animated
 * dismissal is still running.
 */
- (void)subscribeDismissalFinished;
- (void)performAfterSubscribeDismissals:(dispatch_block_t)block;
@end

NS_ASSUME_NONNULL_END
