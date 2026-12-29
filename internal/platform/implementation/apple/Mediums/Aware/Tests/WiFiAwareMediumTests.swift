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

import Foundation
import XCTest
import os

#if canImport(UIKit)
  import UIKit
#endif

@testable import third_party_nearby_internal_platform_implementation_apple_Mediums_Aware_WiFiAwareMedium

@available(iOS 26.0, *)
final class WiFiAwareMediumTests: XCTestCase {
  override func setUp() {
    super.setUp()
    UserDefaults.standard.removeObject(forKey: PairedPeerRegistry.defaultsKey)
  }

  override func tearDown() {
    UserDefaults.standard.removeObject(forKey: PairedPeerRegistry.defaultsKey)
    super.tearDown()
  }

  // MARK: - isTerminalWiFiAwareDataPathError Tests

  func testIsTerminalWiFiAwareDataPathError_directNSErrorCode() {
    let error = NSError(domain: NSPOSIXErrorDomain, code: kWiFiAwareDataPathError)
    XCTAssertTrue(isTerminalWiFiAwareDataPathError(error))
  }

  func testIsTerminalWiFiAwareDataPathError_underlyingNSErrorCode() {
    let underlying = NSError(domain: NSPOSIXErrorDomain, code: kWiFiAwareDataPathError)
    let wrapped = NSError(
      domain: "TestDomain",
      code: -1,
      userInfo: [NSUnderlyingErrorKey: underlying]
    )
    XCTAssertTrue(isTerminalWiFiAwareDataPathError(wrapped))
  }

  func testIsTerminalWiFiAwareDataPathError_textualFallback() {
    struct CustomTextError: Error, CustomStringConvertible {
      var description: String { "POSIXErrorCode(rawValue: \(kWiFiAwareDataPathError))" }
    }
    XCTAssertTrue(isTerminalWiFiAwareDataPathError(CustomTextError()))
  }

  func testIsTerminalWiFiAwareDataPathError_returnsFalseForOtherErrors() {
    let nonTerminalError = NSError(domain: NSPOSIXErrorDomain, code: -11992)
    XCTAssertFalse(isTerminalWiFiAwareDataPathError(nonTerminalError))
  }

  // MARK: - PairedPeerRegistry Persistence Tests

  func testPairedPeerRegistry_saveLoadAndForget() {
    let peerA = "8c983c575d361dbb"
    let peerB = "1122334455667788"
    let entryA = PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL")
    let entryB = PairedPeerRegistry.Entry(deviceId: 3, fingerprint: "Pixel 10 Pro")

    PairedPeerRegistry.save([peerA: entryA, peerB: entryB])

    let loaded = PairedPeerRegistry.load()
    XCTAssertEqual(loaded[peerA], entryA)
    XCTAssertEqual(loaded[peerB], entryB)

    PairedPeerRegistry.forget(peerId: peerA)
    let afterForget = PairedPeerRegistry.load()
    XCTAssertNil(afterForget[peerA])
    XCTAssertEqual(afterForget[peerB], entryB)
  }

  func testPairedPeerRegistry_dropsMalformedLegacyEntriesWithoutSeparator() {
    UserDefaults.standard.set(
      [
        "legacyPeer": "2",
        "validPeer": "2|Pixel 11 Pro XL",
      ],
      forKey: PairedPeerRegistry.defaultsKey
    )

    let loaded = PairedPeerRegistry.load()
    XCTAssertNil(loaded["legacyPeer"])
    XCTAssertEqual(
      loaded["validPeer"],
      PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL")
    )
  }

  // MARK: - AwareManager.browse Retry & Registry Preservation Tests

  /// Any Wi-Fi Aware service name will do: `browseHookForTesting` short-circuits the browse before
  /// the name is resolved against the Info.plist.
  private let testServiceName = "_test-aware._tcp"

  private func runBrowse(
    manager: AwareManager,
    port: Int,
    peerId: String
  ) async -> NSError? {
    await withCheckedContinuation { continuation in
      manager.browse(serviceName: testServiceName, port: port, peerId: peerId) { error in
        continuation.resume(returning: error)
      }
    }
  }

  func testBrowse_retriesOnTerminalDataPathErrorAndSucceedsWithoutEvictingPeer() async {
    let peerId = "8c983c575d361dbb"
    let seededEntry = PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL")
    PairedPeerRegistry.save([peerId: seededEntry])

    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000  // 1ms for fast unit tests
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { port, _, requestedPeerId in
      XCTAssertEqual(port, 33349)
      XCTAssertEqual(requestedPeerId, peerId)
      let attempt = attemptCounter.withLock { count -> Int in
        count += 1
        return count
      }
      if attempt < 3 {
        throw NSError(
          domain: "InternalConnectionWrapper",
          code: -1,
          userInfo: [NSLocalizedDescriptionKey: kTerminalDataPathFailureReason]
        )
      }
      return WiFiAwareConnectionWrapper(asListener: false)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: peerId)
    XCTAssertNil(browseError)

    XCTAssertEqual(attemptCounter.withLock { $0 }, 3)
    XCTAssertNotNil(manager.getLatestConnectionWrapper())
    // Verify getLatestConnectionWrapper consumes the reference so it is not retained across sessions.
    XCTAssertNil(manager.getLatestConnectionWrapper())
    // Verify the pairing record in PairedPeerRegistry was NOT evicted by transient -11987 errors.
    XCTAssertEqual(PairedPeerRegistry.load()[peerId], seededEntry)
  }

  func testBrowse_stopsAfterMaxAttemptsOnRepeatedTerminalDataPathErrorAndPreservesPeer() async {
    let peerId = "8c983c575d361dbb"
    let seededEntry = PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL")
    PairedPeerRegistry.save([peerId: seededEntry])

    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000  // 1ms for fast unit tests
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw NSError(domain: NSPOSIXErrorDomain, code: kWiFiAwareDataPathError)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: peerId)
    XCTAssertNotNil(browseError)
    XCTAssertEqual(browseError?.code, kWiFiAwareDataPathError)

    XCTAssertEqual(attemptCounter.withLock { $0 }, kMaxDataPathBrowseAttempts)
    XCTAssertNil(manager.getLatestConnectionWrapper())
    // Even if all data-path attempts fail, the valid pairing record must remain intact.
    XCTAssertEqual(PairedPeerRegistry.load()[peerId], seededEntry)
  }

  func testBrowse_nonTerminalErrorDoesNotLoopDataPathRetries() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw NSError(domain: NSPOSIXErrorDomain, code: -11992)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "")
    XCTAssertNotNil(browseError)
    XCTAssertEqual(browseError?.code, -11992)

    XCTAssertEqual(attemptCounter.withLock { $0 }, 1)
  }

  func testBrowse_retriesOnHandshakeTimeoutAndSucceeds() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      let attempt = attemptCounter.withLock { count -> Int in
        count += 1
        return count
      }
      if attempt == 1 {
        // What InternalConnectionWrapper.awaitReady(timeoutSeconds:) throws on timeout.
        throw NSError(
          domain: "InternalConnectionWrapper",
          code: -2,
          userInfo: [
            NSLocalizedDescriptionKey:
              "Handshake timed out waiting for ready state (\(kConnectionReadyTimeoutSeconds)s)"
          ]
        )
      }
      return WiFiAwareConnectionWrapper(asListener: false)
    }

    let browseError = await runBrowse(manager: manager, port: 46319, peerId: "")
    XCTAssertNil(browseError)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 2)
    XCTAssertNotNil(manager.getLatestConnectionWrapper())
  }

  func testBrowse_retriesWhenConnectionEntersWaitingAndSucceeds() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      let attempt = attemptCounter.withLock { count -> Int in
        count += 1
        return count
      }
      if attempt == 1 {
        // What awaitReady() throws after ConnectionManager closes a connection stuck in .waiting.
        throw NSError(
          domain: "InternalConnectionWrapper",
          code: -1,
          userInfo: [
            NSLocalizedDescriptionKey:
              "\(kWaitingConnectionFailureReason) Error: POSIXErrorCode(rawValue: 60)"
          ]
        )
      }
      return WiFiAwareConnectionWrapper(asListener: false)
    }

    let browseError = await runBrowse(manager: manager, port: 46319, peerId: "")
    XCTAssertNil(browseError)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 2)
    XCTAssertNotNil(manager.getLatestConnectionWrapper())
  }

  func testBrowse_stopsAfterMaxAttemptsOnRepeatedHandshakeTimeouts() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw NSError(domain: "InternalConnectionWrapper", code: -2)
    }

    let browseError = await runBrowse(manager: manager, port: 46319, peerId: "")
    XCTAssertEqual(browseError?.code, -2)
    XCTAssertEqual(attemptCounter.withLock { $0 }, kMaxDataPathBrowseAttempts)
    XCTAssertNil(manager.getLatestConnectionWrapper())
  }

  func testBrowse_discoveryTimeoutForgetsPairingRecordOfPeer() async {
    let peerId = "8c983c575d361dbb"
    let otherPeerId = "1122334455667788"
    let otherEntry = PairedPeerRegistry.Entry(deviceId: 3, fingerprint: "Pixel 10 Pro")
    PairedPeerRegistry.save([
      peerId: PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL"),
      otherPeerId: otherEntry,
    ])

    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: kDiscoveryTimeoutSeconds)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: peerId)

    XCTAssertEqual(browseError?.domain, kWiFiAwareDiscoveryErrorDomain)
    XCTAssertEqual(browseError?.code, kWiFiAwareDiscoveryTimeoutErrorCode)
    // A peer that was never discovered is not retried with a fresh browser.
    XCTAssertEqual(attemptCounter.withLock { $0 }, 1)
    // The record is dropped so the next upgrade presents the pairing UI; other peers keep theirs.
    XCTAssertNil(PairedPeerRegistry.load()[peerId])
    XCTAssertEqual(PairedPeerRegistry.load()[otherPeerId], otherEntry)
  }

  func testBrowse_discoveryTimeoutAfterPeerWasDiscoveredPreservesPeer() async {
    let peerId = "8c983c575d361dbb"
    let seededEntry = PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL")
    PairedPeerRegistry.save([peerId: seededEntry])

    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      let attempt = attemptCounter.withLock { count -> Int in
        count += 1
        return count
      }
      if attempt == 1 {
        // The peer was discovered, but the handshake timed out.
        throw NSError(domain: "InternalConnectionWrapper", code: -2)
      }
      throw makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: kDiscoveryTimeoutSeconds)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: peerId)

    XCTAssertEqual(browseError?.code, kWiFiAwareDiscoveryTimeoutErrorCode)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 2)
    // The first attempt discovered the peer, so its pairing is still valid.
    XCTAssertEqual(PairedPeerRegistry.load()[peerId], seededEntry)
  }

  func testIsWiFiAwareDiscoveryTimeoutError() {
    XCTAssertTrue(
      isWiFiAwareDiscoveryTimeoutError(
        makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: kDiscoveryTimeoutSeconds)))

    XCTAssertFalse(
      isWiFiAwareDiscoveryTimeoutError(NSError(domain: "InternalConnectionWrapper", code: -1)))
    XCTAssertFalse(
      isWiFiAwareDiscoveryTimeoutError(NSError(domain: kWiFiAwareDiscoveryErrorDomain, code: -2)))
  }

  func testIsRetriableWiFiAwareBrowseError() {
    XCTAssertTrue(
      isRetriableWiFiAwareBrowseError(NSError(domain: "InternalConnectionWrapper", code: -2)))
    XCTAssertTrue(
      isRetriableWiFiAwareBrowseError(
        NSError(
          domain: "InternalConnectionWrapper", code: -1,
          userInfo: [NSLocalizedDescriptionKey: kWaitingConnectionFailureReason])))
    XCTAssertTrue(
      isRetriableWiFiAwareBrowseError(
        NSError(
          domain: "InternalConnectionWrapper", code: -1,
          userInfo: [NSLocalizedDescriptionKey: kTerminalDataPathFailureReason])))
    XCTAssertTrue(
      isRetriableWiFiAwareBrowseError(
        NSError(domain: NSPOSIXErrorDomain, code: kWiFiAwareDataPathError)))

    // Discovery failures and other closes are not retried with a fresh browser.
    XCTAssertFalse(
      isRetriableWiFiAwareBrowseError(NSError(domain: NSPOSIXErrorDomain, code: -11992)))
    XCTAssertFalse(
      isRetriableWiFiAwareBrowseError(
        NSError(
          domain: "InternalConnectionWrapper", code: -1,
          userInfo: [NSLocalizedDescriptionKey: "Connection closed during handshake"])))
    XCTAssertFalse(isRetriableWiFiAwareBrowseError(NSError(domain: "AwareManager", code: -2)))
    XCTAssertFalse(
      isRetriableWiFiAwareBrowseError(
        makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: kDiscoveryTimeoutSeconds)))
  }

  func testShouldFallbackToAllPairedDevices() {
    let preDiscoveryError = NSError(domain: NSPOSIXErrorDomain, code: -11992)
    let discoveryTimeout = makeWiFiAwareDiscoveryTimeoutError(
      timeoutSeconds: kDiscoveryTimeoutSeconds)
    let handshakeTimeout = NSError(domain: "InternalConnectionWrapper", code: -2)
    let handshakeClosed = NSError(
      domain: "InternalConnectionWrapper", code: -1,
      userInfo: [NSLocalizedDescriptionKey: "Connection closed during handshake"])
    let dataPathError = NSError(domain: NSPOSIXErrorDomain, code: kWiFiAwareDataPathError)
    let browserCancelled = NSError(domain: "NetworkManager", code: -1)
    let missingService = NSError(domain: "WiFiAwareMedium", code: -1)

    XCTAssertTrue(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [preDiscoveryError]))
    XCTAssertTrue(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [discoveryTimeout]))

    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: false, isCancelled: false, browseErrors: [preDiscoveryError]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: true, browseErrors: [preDiscoveryError]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: []))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [handshakeClosed]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [handshakeTimeout]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [dataPathError]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [browserCancelled]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [missingService]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false, browseErrors: [CancellationError()]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false,
        browseErrors: [handshakeTimeout, discoveryTimeout]))
    XCTAssertFalse(
      shouldFallbackToAllPairedDevices(
        hadPeerDevice: true, isCancelled: false,
        browseErrors: [discoveryTimeout, handshakeClosed]))
  }

  func testBrowse_narrowedPostDiscoveryFailure_skipsUnrestrictedFallback() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw NSError(domain: NSPOSIXErrorDomain, code: kWiFiAwareDataPathError)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "peer-1")
    XCTAssertEqual(browseError?.code, kWiFiAwareDataPathError)
    XCTAssertEqual(attemptCounter.withLock { $0 }, kMaxDataPathBrowseAttempts)
  }

  func testBrowse_narrowedHandshakeTimeoutThenDiscoveryTimeout_skipsUnrestrictedFallback() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      let attempt = attemptCounter.withLock { count -> Int in
        count += 1
        return count
      }
      if attempt == 1 {
        throw NSError(domain: "InternalConnectionWrapper", code: -2)
      }
      throw makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: kDiscoveryTimeoutSeconds)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "peer-1")
    XCTAssertEqual(browseError?.code, kWiFiAwareDiscoveryTimeoutErrorCode)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 2)
  }

  func testBrowse_narrowedNonRetriablePostDiscoveryFailure_skipsUnrestrictedFallback() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw NSError(
        domain: "InternalConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: "Connection closed during handshake"])
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "peer-1")
    XCTAssertEqual(browseError?.domain, "InternalConnectionWrapper")
    XCTAssertEqual(browseError?.code, -1)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 1)
  }

  func testBrowse_narrowedBrowserCancelled_skipsUnrestrictedFallback() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw NSError(domain: "NetworkManager", code: -1)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "peer-1")
    XCTAssertEqual(browseError?.domain, "NetworkManager")
    XCTAssertEqual(browseError?.code, -1)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 1)
  }

  func testBrowse_narrowedCancellationError_skipsUnrestrictedFallback() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw CancellationError()
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "peer-1")
    XCTAssertNotNil(browseError)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 1)
  }

  func testBrowse_narrowedPreDiscoveryError_retriesUnrestrictedAndSucceeds() async {
    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      let attempt = attemptCounter.withLock { count -> Int in
        count += 1
        return count
      }
      if attempt == 1 {
        throw NSError(domain: NSPOSIXErrorDomain, code: -11992)
      }
      return WiFiAwareConnectionWrapper(asListener: false)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: "peer-1")
    XCTAssertNil(browseError)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 2)
    XCTAssertNotNil(manager.getLatestConnectionWrapper())
  }

  func testBrowse_narrowedDiscoveryTimeout_retriesUnrestrictedAndForgetsOnSecondTimeout() async {
    let peerId = "8c983c575d361dbb"
    PairedPeerRegistry.save([
      peerId: PairedPeerRegistry.Entry(deviceId: 2, fingerprint: "Pixel 11 Pro XL")
    ])

    let manager = AwareManager()
    manager.retryDelayNanoseconds = 1_000_000
    manager.hasNarrowedPeerDeviceForTesting = true
    let attemptCounter = OSAllocatedUnfairLock(initialState: 0)

    manager.browseHookForTesting = { _, _, _ in
      attemptCounter.withLock { $0 += 1 }
      throw makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: kDiscoveryTimeoutSeconds)
    }

    let browseError = await runBrowse(manager: manager, port: 33349, peerId: peerId)
    XCTAssertEqual(browseError?.code, kWiFiAwareDiscoveryTimeoutErrorCode)
    XCTAssertEqual(attemptCounter.withLock { $0 }, 2)
    XCTAssertNil(PairedPeerRegistry.load()[peerId])
  }

  // MARK: - WiFiAwareConnectionWrapper Listener Tests

  func testListenerWrapper_buffersAndAcceptsIncomingConnection() async {
    let closedFlag = OSAllocatedUnfairLock(initialState: false)
    let listener = WiFiAwareConnectionWrapper(asListener: true) {
      closedFlag.withLock { $0 = true }
    }
    let incoming = WiFiAwareConnectionWrapper(asListener: false)

    listener.addIncomingConnection(incoming)
    let accepted = await listener.acceptConnection()
    XCTAssertTrue(accepted === incoming)

    listener.close()
    try? await Task.sleep(nanoseconds: 50_000_000)
    let afterClose = await listener.acceptConnection()
    XCTAssertNil(afterClose)
    XCTAssertTrue(closedFlag.withLock { $0 })
  }

  // MARK: - Pairing UI Dismissal Tests

  #if canImport(UIKit)
    // Hostless unit tests cannot complete a view controller presentation, so the dismissal of a
    // live pairing UI itself is covered by on-device verification. These cover the bookkeeping
    // around it, which StopSubscribing() / StopPublishing() rely on.

    @MainActor
    private func dismissSubscribing(_ medium: GNCWiFiAwareMedium) async {
      let dismissed = expectation(description: "subscribing dismissal completion")
      medium.dismissAwareSubscribingView { dismissed.fulfill() }
      await fulfillment(of: [dismissed], timeout: 5)
    }

    @MainActor
    private func dismissPublishing(_ medium: GNCWiFiAwareMedium) async {
      let dismissed = expectation(description: "publishing dismissal completion")
      medium.dismissAwarePublishingView { dismissed.fulfill() }
      await fulfillment(of: [dismissed], timeout: 5)
    }

    @MainActor
    func testDismissAwareSubscribingView_withNothingPresented_callsCompletion() async {
      let medium = GNCWiFiAwareMedium()
      await dismissSubscribing(medium)
      XCTAssertNil(medium.presentedSubscribingViewController)
    }

    @MainActor
    func testDismissAwarePublishingView_withNothingPresented_callsCompletion() async {
      let medium = GNCWiFiAwareMedium()
      await dismissPublishing(medium)
      XCTAssertNil(medium.presentedPublishingViewController)
    }

    @MainActor
    func testDismissAwareSubscribingView_untracksViewNoLongerPresentedAndIsIdempotent() async {
      // E.g. the user already closed the sheet but it has not been deallocated yet.
      let pairingView = UIViewController()
      let medium = GNCWiFiAwareMedium()
      medium.presentedSubscribingViewController = pairingView

      await dismissSubscribing(medium)
      XCTAssertNil(medium.presentedSubscribingViewController)

      // A second stop for the same attempt (e.g. cancellation followed by StopSubscribing) must
      // still complete.
      await dismissSubscribing(medium)
      XCTAssertNil(medium.presentedSubscribingViewController)
    }

    @MainActor
    func testDismissAwarePublishingView_leavesSubscribingViewTracked() async {
      let subscribingView = UIViewController()
      let publishingView = UIViewController()
      let medium = GNCWiFiAwareMedium()
      medium.presentedSubscribingViewController = subscribingView
      medium.presentedPublishingViewController = publishingView

      await dismissPublishing(medium)

      XCTAssertNil(medium.presentedPublishingViewController)
      XCTAssertTrue(medium.presentedSubscribingViewController === subscribingView)
    }
  #endif
}
