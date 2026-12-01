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

#import "internal/platform/implementation/apple/wifi_aware.h"

#import <Foundation/Foundation.h>
#import <TargetConditionals.h>
#import <dispatch/dispatch.h>

#include <memory>
#include <string>
#include <utility>

#include "internal/platform/cancellation_flag_listener.h"

#import "internal/platform/implementation/apple/Log/GNCLogger.h"
#import "internal/platform/implementation/apple/Mediums/WiFiCommon/GNCNWFramework.h"

#import "internal/platform/implementation/apple/network_utils.h"
#import "internal/platform/implementation/apple/utils.h"

#if TARGET_OS_IOS && !defined(GITHUB_BUILD)
#import "internal/platform/implementation/apple/Mediums/Aware/GNCWiFiAwarePairingUIState.h"
#import "internal/platform/implementation/apple/Mediums/Aware/WiFiAwareMedium-Swift.h"
#endif

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"

#if TARGET_OS_IOS && !defined(GITHUB_BUILD)

/**
 * How long a pairing UI dismissal may take before it is treated as finished anyway.
 *
 * A dismissal normally completes within about a second, even when it first has to wait for the
 * presentation to finish. The margin on top of that is for a user who keeps the sheet half pulled
 * down for a while.
 */
static const int64_t kPairingUIDismissalWatchdogSeconds = 5;

/**
 * Returns a block that runs `finish` the first time it is called and does nothing afterwards, and
 * arms a watchdog that calls it if nobody else has within `kPairingUIDismissalWatchdogSeconds`.
 *
 * UIKit can drop a dismissal requested while another transition is in flight, and then never runs
 * its completion. Without the watchdog the pending dismissal count of that role would stay above
 * zero, and no later pairing UI for it would ever be presented on this medium.
 *
 * Must be called on the main queue, which is also where the returned block must be called.
 */
static dispatch_block_t _Nonnull FinishDismissalOnceWithWatchdog(NSString* _Nonnull role,
                                                                 dispatch_block_t _Nonnull finish) {
  __block BOOL finished = NO;
  dispatch_block_t finishOnce = ^{
    if (finished) {
      return;
    }
    finished = YES;
    finish();
  };
  dispatch_after(
      dispatch_time(DISPATCH_TIME_NOW, kPairingUIDismissalWatchdogSeconds * NSEC_PER_SEC),
      dispatch_get_main_queue(), ^{
        if (!finished) {
          GNCLoggerError(@"[NEARBY] WifiAwareMedium %@ pairing UI dismissal did not complete "
                         @"within %lld s; treating it as finished",
                         role, (long long)kPairingUIDismissalWatchdogSeconds);
        }
        finishOnce();
      });
  return finishOnce;
}

#endif  // TARGET_OS_IOS && !defined(GITHUB_BUILD)

namespace nearby {
namespace apple {

#if TARGET_OS_IOS && !defined(GITHUB_BUILD)

#pragma mark - WifiAwareInputStream

WifiAwareInputStream::WifiAwareInputStream(GNCWiFiAwareConnectionWrapper* socket)
    : socket_(socket) {}

ExceptionOr<ByteArray> WifiAwareInputStream::Read(std::int64_t size) {
  // Nearby's endpoint reader calls Read() in a loop inside a single executor task (one
  // NSOperation) for the lifetime of the connection, so that task's autorelease pool is only
  // drained when the connection ends. Drain any Objective-C objects autoreleased on this thread by
  // this read on every call so they cannot accumulate in proportion to the bytes received
  // (b/572710164). (The returned NSData itself is bridged on the Swift callback thread and is
  // retained by `blockData`, not autoreleased here.)
  @autoreleasepool {
    NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");
    GNCWiFiAwareConnectionWrapper* socket = socket_;
    if (socket == nil) {
      return ExceptionOr<ByteArray>{ByteArray()};
    }
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block NSData* blockData = nil;

    [socket readMaxLength:size
        completionHandler:^(NSData* _Nullable data) {
          blockData = data;
          dispatch_semaphore_signal(semaphore);
        }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);

    if (blockData == nil) {
      return ExceptionOr<ByteArray>{ByteArray()};
    }

    return ExceptionOr<ByteArray>{ByteArray((const char*)blockData.bytes, blockData.length)};
  }
}

Exception WifiAwareInputStream::Close() {
  GNCWiFiAwareConnectionWrapper* socket = socket_;
  socket_ = nil;
  [socket close];
  return {Exception::kSuccess};
}

#pragma mark - WifiAwareOutputStream

WifiAwareOutputStream::WifiAwareOutputStream(GNCWiFiAwareConnectionWrapper* socket)
    : socket_(socket) {}

Exception WifiAwareOutputStream::Write(absl::string_view data) {
  // Like Read(), Write() is called repeatedly from long-lived executor tasks whose autorelease
  // pools are not drained per call. `+[NSData dataWithBytes:length:]` returns an autoreleased,
  // payload-sized copy, so drain per call to release it immediately (b/572710164).
  @autoreleasepool {
    NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");
    GNCWiFiAwareConnectionWrapper* socket = socket_;
    if (socket == nil) {
      return {Exception::kIo};
    }
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block NSError* blockError = nil;

    NSData* nsData = [NSData dataWithBytes:data.data() length:data.size()];
    [socket write:nsData
        completionHandler:^(NSError* _Nullable error) {
          blockError = error;
          dispatch_semaphore_signal(semaphore);
        }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);

    if (blockError != nil) {
      GNCLoggerError(@"[NEARBY] WifiAwareOutputStream Write error: %@", blockError);
      return {Exception::kIo};
    }
    return {Exception::kSuccess};
  }
}

Exception WifiAwareOutputStream::Flush() { return {Exception::kSuccess}; }

Exception WifiAwareOutputStream::Close() {
  socket_ = nil;
  return {Exception::kSuccess};
}

#pragma mark - WifiAwareSocket

WifiAwareSocket::WifiAwareSocket(GNCWiFiAwareConnectionWrapper* socket)
    : socket_(socket),
      input_stream_(std::make_unique<WifiAwareInputStream>(socket)),
      output_stream_(std::make_unique<WifiAwareOutputStream>(socket)) {}

WifiAwareSocket::~WifiAwareSocket() { Close(); }

InputStream& WifiAwareSocket::GetInputStream() { return *input_stream_; }

OutputStream& WifiAwareSocket::GetOutputStream() { return *output_stream_; }

Exception WifiAwareSocket::Close() {
  if (input_stream_ != nullptr) {
    input_stream_->Close();
  }
  if (output_stream_ != nullptr) {
    output_stream_->Close();
  }
  GNCWiFiAwareConnectionWrapper* socket = socket_;
  socket_ = nil;
  [socket close];
  return {Exception::kSuccess};
}

#pragma mark - WifiAwareServerSocket

class WifiAwareServerSocket : public api::WifiAwareServerSocket {
 public:
  WifiAwareServerSocket(GNCWiFiAwareConnectionWrapper* listener_wrapper,
                        GNCAwareManager* aware_manager, dispatch_semaphore_t pairing_semaphore,
                        NSString* service_name)
      : listener_wrapper_(listener_wrapper),
        aware_manager_(aware_manager),
        pairing_semaphore_(pairing_semaphore),
        service_name_(service_name) {}
  ~WifiAwareServerSocket() override = default;

  std::unique_ptr<api::WifiAwareSocket> Accept() override {
    if (listener_wrapper_ == nil) {
      return nullptr;
    }
    NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");

    if (pairing_semaphore_ != nil) {
      GNCLoggerInfo(@"[NEARBY] WifiAwareServerSocket Accept: waiting for pairing UI...");
      dispatch_semaphore_wait(pairing_semaphore_, DISPATCH_TIME_FOREVER);
      GNCLoggerInfo(@"[NEARBY] WifiAwareServerSocket Accept: pairing UI dismissed, proceeding.");
      pairing_semaphore_ = nil;
    }

    if (!listen_started_) {
      dispatch_semaphore_t listen_semaphore = dispatch_semaphore_create(0);
      __block NSError* listen_error = nil;
      [aware_manager_ listenWithServiceName:service_name_
                          completionHandler:^(NSError* _Nullable error) {
                            listen_error = error;
                            dispatch_semaphore_signal(listen_semaphore);
                          }];
      dispatch_semaphore_wait(listen_semaphore, DISPATCH_TIME_FOREVER);
      if (listen_error != nil) {
        GNCLoggerError(@"[NEARBY] WifiAwareServerSocket Accept: listen failed: %@", listen_error);
        return nullptr;
      }
      listen_started_ = true;
    }

    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block GNCWiFiAwareConnectionWrapper* accepted_wrapper = nil;

    [listener_wrapper_
        acceptConnectionWithCompletionHandler:^(GNCWiFiAwareConnectionWrapper* _Nullable wrapper) {
          accepted_wrapper = wrapper;
          dispatch_semaphore_signal(semaphore);
        }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);

    if (accepted_wrapper == nil) {
      GNCLoggerError(@"[NEARBY] WifiAwareServerSocket Accept failed or listener closed");
      return nullptr;
    }

    return std::make_unique<WifiAwareSocket>(accepted_wrapper);
  }

  Exception Close() override {
    GNCLoggerInfo(@"[NEARBY] WifiAwareServerSocket Close");
    if (pairing_semaphore_ != nil) {
      dispatch_semaphore_signal(pairing_semaphore_);
      pairing_semaphore_ = nil;
    }
    [aware_manager_ cancelListenTask];
    [listener_wrapper_ close];
    return {Exception::kSuccess};
  }

 private:
  GNCWiFiAwareConnectionWrapper* listener_wrapper_;
  GNCAwareManager* aware_manager_;
  dispatch_semaphore_t pairing_semaphore_;
  NSString* service_name_;
  bool listen_started_ = false;
};

#pragma mark - WifiAwareMedium

WifiAwareMedium::WifiAwareMedium()
    : medium_([[GNCNWFramework alloc] initWithPeerToPeer:YES]),
      aware_swift_wrapper_([[GNCWiFiAwareSwiftWrapper alloc] init]),
      pairing_ui_state_([[GNCWiFiAwarePairingUIState alloc] init]) {
  if (@available(iOS 26.0, *)) {
    aware_manager_ = [[GNCAwareManager alloc] init];
  } else {
    aware_manager_ = nil;
  }
}

WifiAwareMedium::WifiAwareMedium(GNCNWFramework* medium)
    : medium_(medium),
      aware_swift_wrapper_([[GNCWiFiAwareSwiftWrapper alloc] init]),
      pairing_ui_state_([[GNCWiFiAwarePairingUIState alloc] init]) {}

WifiAwareMedium::~WifiAwareMedium() {
  // Blocks already queued only hold ARC references to `pairing_ui_state_` and the wrappers, never
  // to `this`, so they are safe to outlive us. Bump both generations (via the dismissals) so any
  // pending show attempt bails out instead of presenting a pairing UI with nothing behind it, and
  // take down any UI that is still up.
  DismissPublishingPairingUi("~WifiAwareMedium");
  DismissSubscribingPairingUi("~WifiAwareMedium");
}

void WifiAwareMedium::DismissPublishingPairingUi(absl::string_view reason) {
  GNCWiFiAwareSwiftWrapper* awareSwiftWrapper = aware_swift_wrapper_;
  GNCWiFiAwarePairingUIState* uiState = pairing_ui_state_;
  NSString* reasonString = ObjCStringFromCppString(reason);
  dispatch_async(dispatch_get_main_queue(), ^{
    uiState.publishGeneration++;
    [uiState publishDismissalStarted];
    dispatch_block_t finish = FinishDismissalOnceWithWatchdog(@"publishing", ^{
      [uiState publishDismissalFinished];
    });
    [awareSwiftWrapper dismissAwarePublishingViewWithCompletion:^{
      GNCLoggerInfo(@"[NEARBY] WifiAwareMedium publishing pairing UI cleared (%@)", reasonString);
      // Only now, once UIKit has finished the (animated) dismissal, may a newer publishing attempt
      // that was waiting present its own pairing UI.
      finish();
    }];
  });
}

void WifiAwareMedium::DismissSubscribingPairingUi(absl::string_view reason) {
  GNCWiFiAwareSwiftWrapper* awareSwiftWrapper = aware_swift_wrapper_;
  GNCWiFiAwarePairingUIState* uiState = pairing_ui_state_;
  NSString* reasonString = ObjCStringFromCppString(reason);
  dispatch_async(dispatch_get_main_queue(), ^{
    uiState.subscribeGeneration++;
    [uiState subscribeDismissalStarted];
    dispatch_block_t finish = FinishDismissalOnceWithWatchdog(@"subscribing", ^{
      [uiState subscribeDismissalFinished];
    });
    [awareSwiftWrapper dismissAwareSubscribingViewWithCompletion:^{
      GNCLoggerInfo(@"[NEARBY] WifiAwareMedium subscribing pairing UI cleared (%@)", reasonString);
      // Finished only once UIKit has completed the (animated) dismissal, not before it starts: a
      // new upgrade attempt that arrived during the animation is waiting on this to present its
      // own UI. This is still earlier than the dismissal tracker (1.5 s after the UI is gone), so
      // an attempt arriving in between gets to show its own UI too.
      finish();
    }];
  });
}

bool WifiAwareMedium::StartAdvertising(const WifiAwareServiceInfo& wifi_aware_service_info) {
  return network_utils::StartAdvertising(medium_,
                                         static_cast<NsdServiceInfo>(wifi_aware_service_info));
}

bool WifiAwareMedium::StopAdvertising(const WifiAwareServiceInfo& wifi_aware_service_info) {
  return network_utils::StopAdvertising(medium_,
                                        static_cast<NsdServiceInfo>(wifi_aware_service_info));
}

bool WifiAwareMedium::StartDiscovery(const std::string& service_type,
                                     DiscoveredServiceCallback callback) {
  service_callback_ = std::move(callback);
  network_utils::NetworkDiscoveredServiceCallback network_callback = {
      .network_service_discovered_cb =
          [this](const NsdServiceInfo& nsd_info) {
            service_callback_.service_discovered_cb(WifiAwareServiceInfo(nsd_info));
          },
      .network_service_lost_cb =
          [this](const NsdServiceInfo& nsd_info) {
            service_callback_.service_lost_cb(WifiAwareServiceInfo(nsd_info));
          }};

  return network_utils::StartDiscovery(medium_, service_type, std::move(network_callback));
}

bool WifiAwareMedium::StopDiscovery(const std::string& service_type) {
  return network_utils::StopDiscovery(medium_, service_type);
}

bool WifiAwareMedium::IsPublishing() { return is_publishing_; }

bool WifiAwareMedium::StartPublishing(const std::string& service_name) {
  GNCLoggerInfo(@"[NEARBY] WifiAwareMedium StartPublishing: %s", service_name.c_str());
  if (is_publishing_) {
    return true;
  }

  if (@available(iOS 26.0, *)) {
    NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");
    publish_service_name_ = service_name;
    publish_pairing_semaphore_ = dispatch_semaphore_create(0);
    dispatch_semaphore_t sem = publish_pairing_semaphore_;
    NSString* serviceName = [NSString stringWithUTF8String:service_name.c_str()];
    GNCWiFiAwareSwiftWrapper* awareSwiftWrapper = aware_swift_wrapper_;
    GNCWiFiAwarePairingUIState* uiState = pairing_ui_state_;

    dispatch_async(dispatch_get_main_queue(), ^{
      // Captured on the main queue, ahead of any StopPublishing() issued after this call.
      uint64_t generation = uiState.publishGeneration;
      [awareSwiftWrapper getPairedDeviceCountWithCompletionHandler:^(NSInteger pairedDeviceCount) {
        GNCLoggerInfo(@"[NEARBY] Aware paired devices count: %@", @(pairedDeviceCount));
        if (pairedDeviceCount == 0) {
          dispatch_async(dispatch_get_main_queue(), ^{
            // A pairing UI from a publishing attempt that was just stopped may still be animating
            // away. Presenting on top of it would be dropped by UIKit without ever running the
            // completion, leaving Accept() blocked on the semaphore, so wait for it to be gone.
            [uiState performAfterPublishDismissals:^{
              if (generation != uiState.publishGeneration) {
                // Publishing stopped while we were checking the paired-device store or waiting
                // for the previous UI to go away; showing the UI now would leave it up with
                // nothing behind it.
                GNCLoggerInfo(@"[NEARBY] Publishing stopped before the pairing View was shown, "
                              @"not showing it");
                dispatch_semaphore_signal(sem);
                return;
              }
              [awareSwiftWrapper
                  showAwarePublishingViewAtTopWithServiceName:serviceName
                                                   completion:^{
                                                     GNCLoggerInfo(
                                                         @"[NEARBY] showAwarePublishingViewAtTop "
                                                         @"dismissed, signaling semaphore");
                                                     dispatch_semaphore_signal(sem);
                                                   }];
            }];
          });
        } else {
          GNCLoggerInfo(@"[NEARBY] Skipping publishing View, already have Aware paired devices %@",
                        @(pairedDeviceCount));
          dispatch_semaphore_signal(sem);
        }
      }];
    });

  } else {
    GNCLoggerError(@"[NEARBY] Wi-Fi Aware publishing not supported on this iOS version");
    return false;
  }

  is_publishing_ = true;
  return true;
}

bool WifiAwareMedium::StopPublishing() {
  GNCLoggerInfo(@"[NEARBY] WifiAwareMedium StopPublishing");
  is_publishing_ = false;
  [aware_manager_ cancelListenTask];
  DismissPublishingPairingUi("StopPublishing");
  if (publish_pairing_semaphore_ != nil) {
    dispatch_semaphore_signal(publish_pairing_semaphore_);
    publish_pairing_semaphore_ = nil;
  }
  return true;
}

bool WifiAwareMedium::IsSubscribing() { return is_subscribing_; }

bool WifiAwareMedium::StartSubscribing(const std::string& service_name) {
  GNCLoggerInfo(@"[NEARBY] WifiAwareMedium StartSubscribing: %s", service_name.c_str());
  if (is_subscribing_) {
    return true;
  }

  if (@available(iOS 26.0, *)) {
    NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");
    subscribe_service_name_ = service_name;
    subscribe_pairing_semaphore_ = dispatch_semaphore_create(0);
    dispatch_semaphore_t sem = subscribe_pairing_semaphore_;
    GNCAwareManager* awareManager = aware_manager_;
    NSString* serviceName = [NSString stringWithUTF8String:service_name.c_str()];

    // Nothing downstream of this gate needs the pairing UI to be *gone*; it only needs the pairing
    // to *exist* (browse() re-checks the paired-device store before it does anything). So release
    // on whichever arrives first. Guarded by `gateReleased` and funnelled through the main queue so
    // the two racing callbacks cannot both signal.
    __block BOOL gateReleased = NO;
    void (^releaseGate)(NSString*) = ^(NSString* source) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (gateReleased) {
          return;
        }
        gateReleased = YES;
        GNCLoggerInfo(@"[NEARBY] WifiAwareMedium Subscribing pairing gate released by: %@", source);
        dispatch_semaphore_signal(sem);
      });
    };

    NSString* peerId = [NSString stringWithUTF8String:expected_peer_id_.c_str()];
    BOOL peerIdKnown = expected_peer_id_.empty() ? NO : YES;
    GNCWiFiAwareSwiftWrapper* awareSwiftWrapper = aware_swift_wrapper_;
    // Everything below runs asynchronously (the dismissal completion as late as 1.5 s after the UI
    // goes away), possibly after this medium is destroyed, so only ARC-retained locals are captured
    // and never `this`.
    GNCWiFiAwarePairingUIState* uiState = pairing_ui_state_;

    dispatch_async(dispatch_get_main_queue(), ^{
      // Captured on the main queue, ahead of any StopSubscribing() issued after this call, so that
      // a dismissal for this attempt is visible below as a generation mismatch.
      uint64_t generation = uiState.subscribeGeneration;

      // Presents Apple's pairing UI and releases the gate once a pairing for `peerId` exists or the
      // sheet goes away, whichever happens first.
      void (^pairWithPeer)() = ^{
        // Callers reach this from Swift completion handlers on arbitrary threads; hop to the main
        // queue, which owns `uiState`.
        dispatch_async(dispatch_get_main_queue(), ^{
          // Android re-sends UPGRADE_PATH_AVAILABLE every few seconds, and each retry stops the
          // previous attempt first, so the previous attempt's sheet may still be animating away.
          // That sheet is not staying up for PIN entry, and UIKit would silently drop a
          // presentation issued on top of it, so wait until it is gone before showing ours.
          [uiState performAfterSubscribeDismissals:^{
            if (generation != uiState.subscribeGeneration) {
              // Subscribing stopped (e.g. the transfer finished over BLE and the endpoint went
              // away) before the UI got shown. Showing it now would leave a PIN entry sheet on
              // screen with nothing behind it until Apple's pairing session times out.
              GNCLoggerInfo(@"[NEARBY] WifiAwareMedium Subscribing stopped before the pairing "
                            @"View was shown, not showing it");
              releaseGate(@"subscribing stopped");
              return;
            }
            [awareManager awaitNewPairedDeviceForPeerId:peerId
                                      completionHandler:^{
                                        releaseGate(@"new pairing recorded");
                                      }];
            if (uiState.showingSubscribingPairingUI) {
              // No dismissal is in flight, so this is a sheet that is genuinely staying up.
              // Presenting a second one silently fails and its completion never runs, which
              // would wedge this attempt on the gate forever.
              GNCLoggerInfo(@"[NEARBY] WifiAwareMedium  Already showing subscribing pairing View, "
                            @"not stacking another");
              releaseGate(@"pairing UI already showing");
              return;
            }
            uiState.showingSubscribingPairingUI = YES;
            [awareSwiftWrapper
                showAwareSubscribingViewAtTopWithServiceName:serviceName
                                                  completion:^{
                                                    releaseGate(@"pairing UI dismissal");
                                                    if (generation != uiState.subscribeGeneration) {
                                                      // Dismissed by DismissSubscribingPairingUi(),
                                                      // which already cleaned up. A newer attempt
                                                      // may own the flag and the pairing watch by
                                                      // now, so leave both alone.
                                                      return;
                                                    }
                                                    // Backstop: also covers the user cancelling
                                                    // without ever pairing.
                                                    uiState.showingSubscribingPairingUI = NO;
                                                    // The attempt is over either way. A successful
                                                    // pairing has already been bound by now (the
                                                    // store updates well before the sheet's
                                                    // success animation ends); an abandoned one
                                                    // must not leave a watch behind to bind
                                                    // whatever gets paired next to this `peerId`.
                                                    [awareManager cancelPairingWatch];
                                                  }];
          }];
        });
      };

      if (!peerIdKnown) {
        // The peer sent no identifier, so we cannot tell which device it is. Nothing better is
        // available than the old global check: pair if we have no pairings at all, otherwise hope
        // the one we have is the right one. This is the path that fails for a second device, and
        // it only remains for peers running a build that predates the identifier.
        GNCLoggerInfo(@"[NEARBY] WifiAwareMedium Subscribing gate: peer sent no identifier, using "
                      @"paired-device count");
        [awareSwiftWrapper
            getPairedDeviceCountWithCompletionHandler:^(NSInteger pairedDeviceCount) {
              GNCLoggerInfo(@"[NEARBY] WifiAwareMedium Aware paired devices count: %@",
                            @(pairedDeviceCount));
              if (pairedDeviceCount == 0) {
                [awareManager awaitPairedDeviceWithCompletionHandler:^{
                  releaseGate(@"paired-device store");
                }];
                pairWithPeer();
              } else {
                GNCLoggerInfo(@"[NEARBY] WifiAwareMedium Skipping subscribing View, already have "
                              @"Aware paired devices %@",
                              @(pairedDeviceCount));
                releaseGate(@"cached pairing");
              }
            }];
        return;
      }

      [awareManager
          hasPairingForPeerId:peerId
            completionHandler:^(BOOL alreadyPaired) {
              GNCLoggerInfo(
                  @"[NEARBY] WifiAwareMedium Subscribing gate: peerId=%@ alreadyPaired=%@", peerId,
                  alreadyPaired ? @"YES" : @"NO");
              if (alreadyPaired) {
                // We have a pairing with *this* device. No UI needed, and browse() will
                // narrow the subscribe to it.
                releaseGate(@"known peer");
                return;
              }
              pairWithPeer();
            }];
    });
  } else {
    GNCLoggerError(@"[NEARBY] Wi-Fi Aware subscribing not supported on this iOS version");
    return false;
  }

  is_subscribing_ = true;
  return true;
}

bool WifiAwareMedium::StopSubscribing() {
  GNCLoggerInfo(@"[NEARBY] WifiAwareMedium StopSubscribing");
  is_subscribing_ = false;
  [aware_manager_ cancelBrowseTask];
  [aware_manager_ cancelPairingWatch];
  // The attempt is over, successful or not. On success the pairing is already in the store by
  // the time we get here, so cutting the sheet's success animation short loses nothing.
  DismissSubscribingPairingUi("StopSubscribing");
  if (subscribe_pairing_semaphore_ != nil) {
    dispatch_semaphore_signal(subscribe_pairing_semaphore_);
    subscribe_pairing_semaphore_ = nil;
  }
  return true;
}

void WifiAwareMedium::SetExpectedPeerId(const std::string& peer_id) {
  GNCLoggerInfo(@"[NEARBY] WifiAwareMedium SetExpectedPeerId: %s",
                peer_id.empty() ? "(none)" : peer_id.c_str());
  expected_peer_id_ = peer_id;
}

std::unique_ptr<api::WifiAwareSocket> WifiAwareMedium::ConnectToService(
    const WifiAwareServiceInfo& remote_service_info, CancellationFlag* cancellation_flag) {
  NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");
  int targetPort = remote_service_info.GetPort();
  GNCLoggerInfo(
      @"[NEARBY] ConnectToService start, serviceName: %s, serviceType: %s, targetPort: %d",
      remote_service_info.GetServiceName().c_str(), remote_service_info.GetServiceType().c_str(),
      targetPort);

  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    GNCLoggerInfo(@"[NEARBY] ConnectToService: already cancelled");
    return nullptr;
  }

  if (aware_manager_ == nil) {
    GNCLoggerError(@"[NEARBY] ConnectToService: aware_manager_ is nil");
    return nullptr;
  }

  // Captured by value: the cancel listener runs on whichever thread calls
  // `CancellationFlag::Cancel()`, so it must not read `subscribe_pairing_semaphore_`.
  dispatch_semaphore_t pairing_semaphore = subscribe_pairing_semaphore_;
  if (pairing_semaphore != nil) {
    GNCLoggerInfo(@"[NEARBY] ConnectToService: waiting for subscription pairing UI...");
    {
      std::unique_ptr<CancellationFlagListener> pairing_cancellation_listener;
      if (cancellation_flag != nullptr) {
        auto cancel_pairing = [this, pairing_semaphore]() {
          GNCLoggerInfo(@"[NEARBY] ConnectToService: cancellation requested during pairing UI");
          [aware_manager_ cancelPairingWatch];
          DismissSubscribingPairingUi("ConnectToService cancelled");
          dispatch_semaphore_signal(pairing_semaphore);
        };
        pairing_cancellation_listener =
            std::make_unique<CancellationFlagListener>(cancellation_flag, cancel_pairing);
        // Registering does not invoke the listener if the flag was cancelled between the check
        // above and the registration, so re-check to avoid waiting forever on an orphaned sheet.
        if (cancellation_flag->Cancelled()) {
          cancel_pairing();
        }
      }
      dispatch_semaphore_wait(pairing_semaphore, DISPATCH_TIME_FOREVER);
    }  // Unregisters the listener and waits for any in-flight callback.
    GNCLoggerInfo(@"[NEARBY] ConnectToService: subscription pairing UI dismissed, proceeding.");
    subscribe_pairing_semaphore_ = nil;
  }

  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    GNCLoggerInfo(@"[NEARBY] ConnectToService: cancelled after pairing UI");
    return nullptr;
  }

  dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
  __block NSError* browseError = nil;

  std::unique_ptr<CancellationFlagListener> cancellation_flag_listener;
  if (cancellation_flag != nullptr) {
    cancellation_flag_listener =
        std::make_unique<CancellationFlagListener>(cancellation_flag, [this, semaphore]() {
          GNCLoggerInfo(
              @"[NEARBY] ConnectToService: cancellation requested, cancelling browse task");
          [aware_manager_ cancelBrowseTask];
          dispatch_semaphore_signal(semaphore);
        });
  }

  // Narrows the subscribe to the paired device for `expected_peer_id_`. An empty ID (peer sent
  // none) falls back to browsing across all paired devices.
  NSString* peerId = [NSString stringWithUTF8String:expected_peer_id_.c_str()];
  [aware_manager_
      browseWithServiceName:[NSString stringWithUTF8String:subscribe_service_name_.c_str()]
                       port:targetPort
                     peerId:peerId
          completionHandler:^(NSError* _Nullable error) {
            if (error != nil) {
              GNCLoggerError(@"[NEARBY] ConnectToService: browseWithPort completed with error: %@",
                             error);
            }
            browseError = error;
            dispatch_semaphore_signal(semaphore);
          }];

  dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC);
  if (dispatch_semaphore_wait(semaphore, timeout) != 0) {
    GNCLoggerError(@"[NEARBY] ConnectToService: browseWithPort timed out (40s)");
    [aware_manager_ cancelBrowseTask];
    return nullptr;
  }

  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    GNCLoggerInfo(@"[NEARBY] ConnectToService: cancelled during browse");
    [aware_manager_ cancelBrowseTask];
    return nullptr;
  }

  if (browseError != nil) {
    GNCLoggerError(@"[NEARBY] Error during GNCAwareManager browse: %@", browseError);
    return nullptr;
  }

  GNCWiFiAwareConnectionWrapper* connectionWrapper = [aware_manager_ getLatestConnectionWrapper];
  if (connectionWrapper == nil) {
    GNCLoggerError(
        @"[NEARBY] Error: GNCAwareManager browse succeeded but latestConnectionWrapper is nil");
    return nullptr;
  }

  GNCLoggerInfo(@"[NEARBY] ConnectToService completed successfully.");
  return std::make_unique<WifiAwareSocket>(connectionWrapper);
}

std::unique_ptr<api::WifiAwareSocket> WifiAwareMedium::ConnectToService(
    const std::string& service_name, const ByteArray& service_info, const std::string& passphrase,
    int port, CancellationFlag* cancellation_flag) {
  NSCAssert(![NSThread isMainThread], @"This method must not be called on the main thread");
  NSLog(@"QS_AWARE ConnectToService start, serviceName: %s, serviceInfo size: %zu, "
        @"passphrase size: %zu, port: %d",
        service_name.c_str(), service_info.size(), passphrase.size(), port);

  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    NSLog(@"QS_AWARE ConnectToService: already cancelled");
    return nullptr;
  }

  if (aware_manager_ == nil) {
    NSLog(@"QS_AWARE ConnectToService: aware_manager_ is nil");
    return nullptr;
  }

  // Captured by value: the cancel listener runs on whichever thread calls
  // `CancellationFlag::Cancel()`, so it must not read `subscribe_pairing_semaphore_`.
  dispatch_semaphore_t pairing_semaphore = subscribe_pairing_semaphore_;
  if (pairing_semaphore != nil) {
    NSLog(@"QS_AWARE ConnectToService: waiting for subscription pairing UI...");
    {
      std::unique_ptr<CancellationFlagListener> pairing_cancellation_listener;
      if (cancellation_flag != nullptr) {
        auto cancel_pairing = [this, pairing_semaphore]() {
          NSLog(@"QS_AWARE ConnectToService: cancellation requested during pairing UI");
          [aware_manager_ cancelPairingWatch];
          DismissSubscribingPairingUi("ConnectToService cancelled");
          dispatch_semaphore_signal(pairing_semaphore);
        };
        pairing_cancellation_listener =
            std::make_unique<CancellationFlagListener>(cancellation_flag, cancel_pairing);
        // Registering does not invoke the listener if the flag was cancelled between the check
        // above and the registration, so re-check to avoid waiting forever on an orphaned sheet.
        if (cancellation_flag->Cancelled()) {
          cancel_pairing();
        }
      }
      dispatch_semaphore_wait(pairing_semaphore, DISPATCH_TIME_FOREVER);
    }  // Unregisters the listener and waits for any in-flight callback.
    NSLog(@"QS_AWARE ConnectToService: subscription pairing UI dismissed, proceeding.");
    subscribe_pairing_semaphore_ = nil;
  }

  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    NSLog(@"QS_AWARE ConnectToService: cancelled after pairing UI");
    return nullptr;
  }

  NSLog(@"QS_AWARE ConnectToService: aware_manager_ is %@", aware_manager_);
  dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
  __block NSError* browseError = nil;

  std::unique_ptr<CancellationFlagListener> cancellation_flag_listener;
  if (cancellation_flag != nullptr) {
    cancellation_flag_listener =
        std::make_unique<CancellationFlagListener>(cancellation_flag, [this, semaphore]() {
          NSLog(@"QS_AWARE ConnectToService: cancellation requested, cancelling browse task");
          [aware_manager_ cancelBrowseTask];
          dispatch_semaphore_signal(semaphore);
        });
  }

  NSString* peerId = [NSString stringWithUTF8String:expected_peer_id_.c_str()];
  NSLog(@"QS_AWARE ConnectToService: calling browseWithServiceName:%s port:%d peerId:%@",
        service_name.c_str(), port, peerId);
  [aware_manager_
      browseWithServiceName:[NSString stringWithUTF8String:service_name.c_str()]
                       port:port
                     peerId:peerId
          completionHandler:^(NSError* _Nullable error) {
            NSLog(@"QS_AWARE ConnectToService: browseWithPort completed with error: %@", error);
            browseError = error;
            dispatch_semaphore_signal(semaphore);
          }];

  dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC);
  if (dispatch_semaphore_wait(semaphore, timeout) != 0) {
    NSLog(@"QS_AWARE ConnectToService: browseWithPort timed out (40s)");
    [aware_manager_ cancelBrowseTask];
    return nullptr;
  }

  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    NSLog(@"QS_AWARE ConnectToService: cancelled during browse");
    [aware_manager_ cancelBrowseTask];
    return nullptr;
  }

  if (browseError != nil) {
    NSLog(@"QS_AWARE Error during GNCAwareManager browse: %@", browseError);
    return nullptr;
  }

  GNCWiFiAwareConnectionWrapper* connectionWrapper = [aware_manager_ getLatestConnectionWrapper];
  NSLog(@"QS_AWARE ConnectToService: connectionWrapper is %@", connectionWrapper);
  if (connectionWrapper == nil) {
    NSLog(@"QS_AWARE Error: GNCAwareManager browse succeeded but latestConnectionWrapper is nil");
    return nullptr;
  }

  NSLog(@"QS_AWARE ConnectToService completed successfully.");
  return std::make_unique<WifiAwareSocket>(connectionWrapper);
}

std::unique_ptr<api::WifiAwareServerSocket> WifiAwareMedium::ListenForService(int port) {
  GNCLoggerInfo(@"[NEARBY] WifiAwareMedium ListenForService start on port %d", port);
  if (aware_manager_ == nil) {
    GNCLoggerError(@"[NEARBY] WifiAwareMedium ListenForService: aware_manager_ is nil");
    return nullptr;
  }
  GNCWiFiAwareConnectionWrapper* listener_wrapper = aware_manager_.latestListenerWrapper;
  auto server_socket_ptr = std::make_unique<WifiAwareServerSocket>(
      listener_wrapper, aware_manager_, publish_pairing_semaphore_,
      [NSString stringWithUTF8String:publish_service_name_.c_str()]);

  return server_socket_ptr;
}

#else  // !(TARGET_OS_IOS && !defined(GITHUB_BUILD))

WifiAwareInputStream::WifiAwareInputStream(GNCWiFiAwareConnectionWrapper* socket)
    : socket_(socket) {}

ExceptionOr<ByteArray> WifiAwareInputStream::Read(std::int64_t size) {
  return ExceptionOr<ByteArray>{ByteArray()};
}

Exception WifiAwareInputStream::Close() { return {Exception::kSuccess}; }

WifiAwareOutputStream::WifiAwareOutputStream(GNCWiFiAwareConnectionWrapper* socket)
    : socket_(socket) {}

Exception WifiAwareOutputStream::Write(absl::string_view data) { return {Exception::kIo}; }

Exception WifiAwareOutputStream::Flush() { return {Exception::kSuccess}; }

Exception WifiAwareOutputStream::Close() { return {Exception::kSuccess}; }

WifiAwareSocket::WifiAwareSocket(GNCWiFiAwareConnectionWrapper* socket)
    : socket_(socket),
      input_stream_(std::make_unique<WifiAwareInputStream>(socket)),
      output_stream_(std::make_unique<WifiAwareOutputStream>(socket)) {}

WifiAwareSocket::~WifiAwareSocket() = default;

InputStream& WifiAwareSocket::GetInputStream() { return *input_stream_; }

OutputStream& WifiAwareSocket::GetOutputStream() { return *output_stream_; }

Exception WifiAwareSocket::Close() { return {Exception::kSuccess}; }

WifiAwareMedium::WifiAwareMedium() : medium_(nil), aware_manager_(nil) {}

WifiAwareMedium::WifiAwareMedium(GNCNWFramework* medium) : medium_(medium), aware_manager_(nil) {}

WifiAwareMedium::~WifiAwareMedium() = default;

void WifiAwareMedium::DismissPublishingPairingUi(absl::string_view reason) {}

void WifiAwareMedium::DismissSubscribingPairingUi(absl::string_view reason) {}

bool WifiAwareMedium::StartAdvertising(const WifiAwareServiceInfo& wifi_aware_service_info) {
  return false;
}

bool WifiAwareMedium::StopAdvertising(const WifiAwareServiceInfo& wifi_aware_service_info) {
  return false;
}

bool WifiAwareMedium::StartDiscovery(const std::string& service_type,
                                     DiscoveredServiceCallback callback) {
  return false;
}

bool WifiAwareMedium::StopDiscovery(const std::string& service_type) { return false; }

bool WifiAwareMedium::IsPublishing() { return false; }

bool WifiAwareMedium::StartPublishing(const std::string& service_name) { return false; }

bool WifiAwareMedium::StopPublishing() { return false; }

bool WifiAwareMedium::IsSubscribing() { return false; }

bool WifiAwareMedium::StartSubscribing(const std::string& service_name) { return false; }

bool WifiAwareMedium::StopSubscribing() { return false; }

void WifiAwareMedium::SetExpectedPeerId(const std::string& peer_id) {}

std::unique_ptr<api::WifiAwareSocket> WifiAwareMedium::ConnectToService(
    const WifiAwareServiceInfo& remote_service_info, CancellationFlag* cancellation_flag) {
  return nullptr;
}

std::unique_ptr<api::WifiAwareSocket> WifiAwareMedium::ConnectToService(
    const std::string& service_name, const ByteArray& service_info, const std::string& passphrase,
    int port, CancellationFlag* cancellation_flag) {
  return nullptr;
}

std::unique_ptr<api::WifiAwareServerSocket> WifiAwareMedium::ListenForService(int port) {
  return nullptr;
}

#endif  // TARGET_OS_IOS && !defined(GITHUB_BUILD)

}  // namespace apple
}  // namespace nearby

#pragma clang diagnostic pop
