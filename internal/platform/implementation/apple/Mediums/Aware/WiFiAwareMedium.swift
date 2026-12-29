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

import DeviceDiscoveryUI  // Private
import Foundation
import Network
import WiFiAware
import os

#if canImport(UIKit)
  import UIKit  // UIHostingController is in UIKit
#endif

struct LocalLogger {
  private let osLogger: os.Logger

  init(component: String) {
    self.osLogger = os.Logger(subsystem: "com.google.nearby", category: "WiFiAware.\(component)")
  }

  func info(_ message: String) {
    osLogger.info("\(message)")
  }

  func warning(_ message: String) {
    osLogger.warning("\(message)")
  }

  func error(_ message: String) {
    osLogger.error("\(message)")
  }
}
typealias Logger = LocalLogger

/// Builds the error thrown when a Wi-Fi Aware service is not declared in the app's Info.plist.
private func missingWiFiAwareServiceError(_ name: String, role: String) -> NSError {
  return NSError(
    domain: "WiFiAwareMedium", code: -1,
    userInfo: [
      NSLocalizedDescriptionKey:
        "Missing Wi-Fi Aware \(role) service \(name); declare it under WiFiAwareServices in the "
        + "app's Info.plist"
    ])
}

@available(iOS 26.0, *)
extension WAPublishableService {
  /// Returns the publishable service called `name`, as declared in the app's Info.plist.
  public static func named(_ name: String) throws -> WAPublishableService {
    guard let service = allServices[name] else {
      throw missingWiFiAwareServiceError(name, role: "publishable")
    }
    return service
  }
}

@available(iOS 26.0, *)
extension WASubscribableService {
  /// Returns the subscribable service called `name`, as declared in the app's Info.plist.
  public static func named(_ name: String) throws -> WASubscribableService {
    guard let service = allServices[name] else {
      throw missingWiFiAwareServiceError(name, role: "subscribable")
    }
    return service
  }
}

@available(iOS 26.0, *)
extension WAAccessCategory {
  var serviceClass: NWParameters.ServiceClass {
    switch self {
    case .bestEffort:
      return .bestEffort
    case .background:
      return .background
    case .interactiveVideo:
      return .interactiveVideo
    case .interactiveVoice:
      return .interactiveVoice
    @unknown default:
      return .bestEffort
    }
  }
}

@available(iOS 26.0, *)
extension WAPairedDevice {
  var displayName: String {
    let displayName = self.name ?? self.pairingInfo?.pairingName ?? ""
    return "\(displayName) (\(self.pairingInfo?.vendorName ?? ""))"
  }
}

@available(iOS 26.0, *)
func logPairedDevices() async -> Int {
  let logger = Logger(component: "WiFiAware")
  do {
    guard let devices = try await WAPairedDevice.allDevices.current() else {
      logger.info("logPairedDevices: Failed to get paired devices.")
      return 0
    }
    logger.info("logPairedDevices: \(devices.count) devices.")
    for (id, device) in devices {
      let pairingName = device.pairingInfo?.pairingName ?? "nil"
      let vendorName = device.pairingInfo?.vendorName ?? "nil"
      let modelName = device.pairingInfo?.modelName ?? "nil"
      logger.info(
        "Paired Device: id=\(id), displayName=\(device.displayName), pairingName=\(pairingName), vendor=\(vendorName), model=\(modelName)"
      )
    }
    return devices.count
  } catch {
    logger.error("logPairedDevices: exception: \(error)")
    return 0
  }
}

/// Remembers which `WAPairedDevice` belongs to which remote peer.
///
/// A peer identifies itself with a stable string in its bandwidth-upgrade frame
/// (`WifiAwareR4Credentials.advertised_name`). Everything else it sends is per-session — endpoint
/// IDs are regenerated from `SecureRandom` and rotate, service IDs are per transfer — so this
/// string is the only durable handle we have on "which device is this".
///
/// Without it the only question we can answer is *"is anything at all paired?"*, which is the wrong
/// question and the direct cause of the second-device failure: with one Android already paired, a
/// request from a second, unpaired Android answered "yes", the pairing UI was skipped, and the
/// browse that followed was filtered by `wifip2pd` to the first device's allow-list. The second
/// device was then dropped during discovery with no error surfaced anywhere.
///
/// ## Why an entry is more than a `WAPairedDevice.ID`
///
/// `WAPairedDevice.ID` is a small integer that the system **reuses**: unpair everything, pair a
/// different device, and it is handed the same `1` the previous one had. A persisted entry is
/// therefore not safe to trust just because *something* still holds its ID — that produced the
/// exact bug this guards against, where a stale entry for one phone silently aliased onto a
/// different phone's new pairing and we skipped the pairing UI for a device we had never paired
/// with.
///
/// Nothing in `WAPairedDevice` is durable and unique (`pairingInfo` is only name/vendor/model; the
/// stable `PairingKeyStoreID` that `wifip2pd` keeps internally is not exposed), so entries are
/// defended three ways instead:
///
/// 1. every read prunes the *whole* registry against the live store, not just the entry being
///    looked up — an entry that is never queried can no longer rot unnoticed;
/// 2. an ID maps to exactly one peer, so recording a new pairing evicts any other peer claiming
///    that ID;
/// 3. entries carry a fingerprint of the device they were bound to and stop resolving when the
///    device behind the ID no longer matches it.
///
/// Any one of the three is enough to catch plain ID reuse. Together they also cover reuse between
/// two devices that report identical names, which the fingerprint alone cannot see. Failure is
/// always towards showing the pairing UI again, which costs the user a tap and never strands them.
@available(iOS 26.0, *)
enum PairedPeerRegistry {
  static let defaultsKey = "QSAwarePairedPeerIdentifiers"
  private static let logger = Logger(component: "PairedPeerRegistry")

  /// A paired device, plus enough of its identity to notice when its ID gets handed to someone
  /// else.
  struct Entry: Equatable {
    var deviceId: WAPairedDevice.ID
    var fingerprint: String
  }

  /// Everything `WAPairedDevice` exposes that describes the device rather than the session.
  ///
  /// This does not uniquely identify a device — two of the same model are indistinguishable — so it
  /// is a corroborating check, never the only one.
  private static func fingerprint(of device: WAPairedDevice) -> String {
    let info = device.pairingInfo
    return [
      device.name ?? "",
      info?.pairingName ?? "",
      info?.vendorName ?? "",
      info?.modelName ?? "",
    ].joined(separator: "\u{1}")
  }

  /// `UserDefaults` cannot store `UInt64` in a dictionary directly, so entries are encoded as
  /// `"<id>|<fingerprint>"`.
  static func load() -> [String: Entry] {
    guard let raw = UserDefaults.standard.dictionary(forKey: defaultsKey) as? [String: String]
    else {
      return [:]
    }
    return raw.compactMapValues { value in
      // Entries written before fingerprinting have no separator. They are exactly the ones that
      // could already be aliased onto the wrong device, so they are dropped rather than migrated;
      // the cost is one extra pairing prompt per peer.
      let parts = value.split(separator: "|", maxSplits: 1, omittingEmptySubsequences: false)
      guard parts.count == 2, let deviceId = UInt64(parts[0]) else { return nil }
      return Entry(deviceId: deviceId, fingerprint: String(parts[1]))
    }
  }

  static func save(_ map: [String: Entry]) {
    UserDefaults.standard.set(
      map.mapValues { "\($0.deviceId)|\($0.fingerprint)" }, forKey: defaultsKey)
  }

  /// Drops every entry that no longer describes a device in `devices`, and persists the result.
  ///
  /// Pruning the whole registry rather than just the entry we came for is the point: the entry that
  /// goes stale is usually not the one being looked up, and it stays wrong until something forces a
  /// re-check.
  private static func pruned(against devices: WAPairedDevice.Devices) -> [String: Entry] {
    let map = load()
    var kept: [String: Entry] = [:]
    for (peerId, entry) in map {
      guard let device = devices[entry.deviceId] else {
        logger.info("pairing \(entry.deviceId) for peer \(peerId) is gone, forgetting it")
        continue
      }
      guard fingerprint(of: device) == entry.fingerprint else {
        logger.info(
          "paired device \(entry.deviceId) is now \(device.displayName), not what peer \(peerId) "
            + "was bound to, forgetting it")
        continue
      }
      kept[peerId] = entry
    }
    if kept.count != map.count {
      save(kept)
    }
    return kept
  }

  /// Returns the device currently paired with `peerId`, or nil if we have never paired with it or
  /// the pairing has since been removed, replaced, or reassigned.
  static func pairedDevice(forPeerId peerId: String) async -> WAPairedDevice? {
    guard !peerId.isEmpty else { return nil }
    do {
      let devices = try await WAPairedDevice.allDevices.current() ?? [:]
      guard let entry = pruned(against: devices)[peerId] else {
        logger.info("no pairing recorded for peer \(peerId)")
        return nil
      }
      guard let device = devices[entry.deviceId] else { return nil }
      logger.info(
        "peer \(peerId) resolves to paired device \(entry.deviceId) (\(device.displayName))")
      return device
    } catch {
      logger.error("failed to read paired devices: \(error)")
      return nil
    }
  }

  /// Binds `device` to `peerId`, taking the pairing away from any other peer that claimed it.
  static func remember(peerId: String, device: WAPairedDevice) {
    guard !peerId.isEmpty else { return }
    var map = load()
    // A pairing belongs to exactly one peer. If another peer still points at this ID its entry
    // predates the ID being reassigned, so it is stale by definition.
    for (otherPeerId, entry) in map where otherPeerId != peerId && entry.deviceId == device.id {
      logger.info(
        "paired device \(device.id) was recorded for peer \(otherPeerId); it now belongs to "
          + "\(peerId), dropping the old entry")
      map.removeValue(forKey: otherPeerId)
    }
    map[peerId] = Entry(deviceId: device.id, fingerprint: fingerprint(of: device))
    save(map)
    logger.info("recorded peer \(peerId) -> paired device \(device.id) (\(device.displayName))")
  }

  static func forget(peerId: String) {
    var map = load()
    map.removeValue(forKey: peerId)
    save(map)
  }

  /// IDs of every device currently in the paired store. Used to tell which entry a pairing added.
  static func currentDeviceIds() async -> Set<WAPairedDevice.ID> {
    do {
      guard let devices = try await WAPairedDevice.allDevices.current() else { return [] }
      return Set(devices.keys)
    } catch {
      logger.error("failed to snapshot paired devices: \(error)")
      return []
    }
  }
}

// Config constants matching Apple Sample (BuildingPeerToPeerApps / NetworkConfig.swift)
@available(iOS 26.0, *)
let appPerformanceMode: WAPerformanceMode = .realtime

@available(iOS 26.0, *)
let appAccessCategory: WAAccessCategory = .interactiveVideo

@available(iOS 26.0, *)
let appServiceClass: NWParameters.ServiceClass = appAccessCategory.serviceClass

@available(iOS 26.0, *)
typealias WiFiAwareConnection = NetworkConnection<TCP>
typealias WiFiAwareConnectionID = String

@available(iOS 26.0, *)
typealias WiFiAwareConnectionState = WiFiAwareConnection.State

@available(iOS 26.0, *)
private struct ConnectionInfo: Sendable {
  let receiverTask: Task<Void, Error>
  let stateUpdateTask: Task<Void, Error>
  let stateContinuation: AsyncStream<WiFiAwareConnectionState>.Continuation
  var remoteDevice: WAPairedDevice?
}

// MARK: - Internal Connection Actor (Data Pump & Backpressure)

@available(iOS 26.0, *)
actor InternalConnectionWrapper {
  private var connection: WiFiAwareConnection?
  private let onClose: @Sendable () -> Void
  private var continuation: CheckedContinuation<Void, Never>?
  private var readyContinuation: CheckedContinuation<Void, Error>?
  private var isClosed = false
  private var isReady = false
  private let logger = Logger(component: "InternalConnectionWrapper")

  // Bounded receive buffer state.
  //
  // Incoming chunks are queued as-is instead of being coalesced into a single `Data`, so that a
  // read only touches the bytes it returns. Coalescing into one `Data` and calling
  // `removeFirst(_:)` after taking a `prefix(_:)` slice copies the entire remaining backlog on
  // every read, which makes the consumer progressively slower as the backlog grows (b/572710164).
  private var rxChunks: [Data] = []
  private var rxChunksHead = 0  // Index of the first unread chunk in `rxChunks`.
  private var rxChunkOffset = 0  // Bytes already consumed from `rxChunks[rxChunksHead]`.
  private var rxBufferedBytes = 0
  private var receiveCapacityContinuation: CheckedContinuation<Void, Never>?
  private let maxRxBufferedBytes = 4 * 1024 * 1024  // 4 MB High-Water Mark
  private let lowWaterRxBufferedBytes = 1 * 1024 * 1024  // 1 MB Low-Water Mark
  private let rxChunksCompactionThreshold = 64

  // Bounded producer-consumer queue state
  private var writeQueue: [Data] = []
  private var writeQueueBytes = 0
  private var senderContinuation: CheckedContinuation<Void, Never>?
  private var writeContinuation: CheckedContinuation<Void, Never>?
  private var senderTask: Task<Void, Never>?
  private let maxQueueBytes = 256 * 1024  // 256 KB High-Water Mark
  private let lowWaterQueueBytes = 64 * 1024  // 64 KB Low-Water Mark

  init(connection: WiFiAwareConnection? = nil, onClose: @escaping @Sendable () -> Void = {}) {
    self.connection = connection
    self.onClose = onClose
  }

  func startSenderLoop() {
    guard senderTask == nil else { return }
    senderTask = Task(priority: .userInitiated) { [weak self] in
      await self?.runSenderLoop()
    }
  }

  func appendIncomingData(_ data: Data) {
    // Only queue non-empty chunks so that every unread slot in `rxChunks` holds at least one byte.
    // Empty chunks carry no data, would waste slots, and a trailing empty chunk would keep
    // `rxChunksHead != rxChunks.count` after the buffer drains, defeating the reset in
    // `compactRxChunksIfNeeded()`. This is a public entry point (via the `@objc` wrapper), so it
    // cannot rely on callers having filtered empty payloads.
    if !data.isEmpty {
      rxChunks.append(data)
      rxBufferedBytes += data.count
    }
    continuation?.resume()
    continuation = nil
  }

  /// Suspends the caller while the receive buffer is at or above its high-water mark.
  ///
  /// The receive pump must call this before pulling more data off the `WiFiAwareConnection`, so
  /// that a slow consumer applies TCP backpressure to the remote sender instead of letting the
  /// receive buffer grow without bound.
  ///
  /// - Returns: `false` if the wrapper has been closed or the calling task was cancelled, in which
  ///   case the caller should stop receiving.
  func waitForReceiveCapacity() async -> Bool {
    while rxBufferedBytes >= maxRxBufferedBytes && !isClosed && !Task.isCancelled {
      guard receiveCapacityContinuation == nil else {
        fatalError("Concurrent receivers not supported on this wrapper")
      }
      await withTaskCancellationHandler {
        await withCheckedContinuation { (c: CheckedContinuation<Void, Never>) in
          if Task.isCancelled {
            c.resume()
          } else {
            self.receiveCapacityContinuation = c
          }
        }
      } onCancel: {
        Task {
          await self.resumeReceiveCapacityWaiter()
        }
      }
    }
    return !isClosed && !Task.isCancelled
  }

  private func resumeReceiveCapacityWaiter() {
    receiveCapacityContinuation?.resume()
    receiveCapacityContinuation = nil
  }

  /// Closes the wrapper.
  ///
  /// `reason` is surfaced as the `NSLocalizedDescriptionKey` of the error thrown from
  /// `awaitReady()`, so an aborted handshake can be attributed to a specific cause (for example a
  /// terminal NAN Data Path failure) instead of the generic default.
  func signalClosed(reason: String = "Connection closed during handshake") {
    guard !isClosed else { return }
    isClosed = true
    senderTask?.cancel()
    senderTask = nil
    connection = nil
    continuation?.resume()
    continuation = nil
    resumeReceiveCapacityWaiter()
    readyContinuation?.resume(
      throwing: NSError(
        domain: "InternalConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: reason]))
    readyContinuation = nil
    senderContinuation?.resume()
    senderContinuation = nil
    writeContinuation?.resume()
    writeContinuation = nil
    onClose()
  }

  func signalReady() {
    guard !isReady else { return }
    isReady = true
    readyContinuation?.resume(returning: ())
    readyContinuation = nil
  }

  private func cancelReadyContinuation() {
    readyContinuation?.resume(throwing: CancellationError())
    readyContinuation = nil
  }

  private func waitForReadyContinuation() async throws {
    if isReady { return }
    if isClosed {
      throw NSError(
        domain: "InternalConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: "Connection was closed before handshake completed"])
    }
    try Task.checkCancellation()
    try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { (c: CheckedContinuation<Void, Error>) in
        if self.isReady {
          c.resume(returning: ())
        } else if self.isClosed {
          c.resume(
            throwing: NSError(
              domain: "InternalConnectionWrapper", code: -1,
              userInfo: [
                NSLocalizedDescriptionKey: "Connection was closed before handshake completed"
              ]))
        } else if Task.isCancelled {
          c.resume(throwing: CancellationError())
        } else {
          self.readyContinuation?.resume(throwing: CancellationError())
          self.readyContinuation = c
        }
      }
    } onCancel: {
      Task {
        await self.cancelReadyContinuation()
      }
    }
  }

  func awaitReady(timeoutSeconds: Double = 15.0) async throws {
    if isReady { return }
    if isClosed {
      throw NSError(
        domain: "InternalConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: "Connection was closed before handshake completed"])
    }
    try await withThrowingTaskGroup(of: Void.self) { group in
      group.addTask {
        try await self.waitForReadyContinuation()
      }
      group.addTask {
        try await Task.sleep(nanoseconds: UInt64(timeoutSeconds * 1_000_000_000))
        throw NSError(
          domain: "InternalConnectionWrapper", code: -2,
          userInfo: [
            NSLocalizedDescriptionKey:
              "Handshake timed out waiting for ready state (\(timeoutSeconds)s)"
          ])
      }
      try await group.next()
      group.cancelAll()
    }
  }

  func readMaxLength(_ length: Int) async -> Data? {
    guard length > 0 else { return Data() }

    while rxBufferedBytes == 0 && !isClosed {
      guard continuation == nil else {
        fatalError("Concurrent reads not supported on this wrapper")
      }

      await withCheckedContinuation { c in
        self.continuation = c
      }
    }

    if rxBufferedBytes == 0 && isClosed {
      return nil  // EOF
    }

    let bytesToRead = min(length, rxBufferedBytes)
    let data = dequeueIncomingBytes(bytesToRead)

    // Resume the receive pump once the consumer has drained the buffer below the low-water mark.
    if rxBufferedBytes <= lowWaterRxBufferedBytes {
      resumeReceiveCapacityWaiter()
    }
    return data
  }

  /// Removes and returns exactly `count` bytes from the front of the receive buffer.
  ///
  /// The returned `Data` owns its storage, and only the returned bytes are copied, so the cost is
  /// O(`count`) regardless of how much data is buffered.
  ///
  /// - Precondition: `0 < count <= rxBufferedBytes`.
  private func dequeueIncomingBytes(_ count: Int) -> Data {
    // Fast path: the request exactly matches the next unread chunk.
    if rxChunkOffset == 0 && rxChunks[rxChunksHead].count == count {
      let chunk = rxChunks[rxChunksHead]
      rxChunks[rxChunksHead] = Data()
      rxChunksHead += 1
      rxBufferedBytes -= count
      compactRxChunksIfNeeded()
      return chunk
    }

    var data = Data(capacity: count)
    while data.count < count {
      let chunk = rxChunks[rxChunksHead]
      let start = chunk.startIndex + rxChunkOffset
      let n = min(count - data.count, chunk.endIndex - start)
      data.append(chunk[start..<(start + n)])
      rxChunkOffset += n
      if start + n == chunk.endIndex {
        rxChunks[rxChunksHead] = Data()  // Release the consumed chunk's storage.
        rxChunksHead += 1
        rxChunkOffset = 0
      }
    }
    rxBufferedBytes -= count
    compactRxChunksIfNeeded()
    return data
  }

  /// Drops consumed chunk slots from `rxChunks` so the array does not grow without bound.
  private func compactRxChunksIfNeeded() {
    if rxChunksHead == rxChunks.count {
      rxChunks.removeAll(keepingCapacity: true)
      rxChunksHead = 0
    } else if rxChunksHead >= rxChunksCompactionThreshold && rxChunksHead * 2 >= rxChunks.count {
      rxChunks.removeFirst(rxChunksHead)
      rxChunksHead = 0
    }
  }

  func write(_ data: Data) async throws {
    if isClosed {
      throw NSError(
        domain: "InternalConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: "Connection is closed"])
    }

    let chunkSize = 16 * 1024
    var offset = data.startIndex
    while offset < data.endIndex {
      let nextOffset = min(offset + chunkSize, data.endIndex)
      let chunk = data.subdata(in: offset..<nextOffset)
      writeQueue.append(chunk)
      writeQueueBytes += chunk.count
      offset = nextOffset
    }

    // Wake up sender task if it was suspended waiting for work
    if let pendingSender = senderContinuation {
      self.senderContinuation = nil
      pendingSender.resume()
    }

    // Bounded buffer backpressure: block C++ producer if queue is too full
    if writeQueueBytes >= maxQueueBytes {
      await withCheckedContinuation { c in
        self.writeContinuation = c
      }
      if isClosed {
        throw NSError(
          domain: "InternalConnectionWrapper", code: -1,
          userInfo: [NSLocalizedDescriptionKey: "Connection closed while writing"])
      }
    }
  }

  private func runSenderLoop() async {
    logger.info("runSenderLoop started")
    while !isClosed {
      guard let packet = await getNextPacket() else {
        if isClosed { break }
        continue
      }
      guard let conn = self.connection else {
        self.signalClosed()
        break
      }

      do {
        try await conn.send(packet)
      } catch {
        logger.error("runSenderLoop error sending packet: \(error)")
        self.signalClosed()
        break
      }
    }
    logger.info("runSenderLoop finished")
  }

  private func getNextPacket() async -> Data? {
    if isClosed { return nil }
    if !writeQueue.isEmpty {
      let packet = writeQueue.removeFirst()
      writeQueueBytes -= packet.count

      // Resume producer if queue size dropped below low-water mark
      if writeQueueBytes <= lowWaterQueueBytes, let pendingWrite = writeContinuation {
        self.writeContinuation = nil
        pendingWrite.resume()
      }
      return packet
    }

    // Suspend sender task until new packets are enqueued
    await withCheckedContinuation { c in
      self.senderContinuation = c
    }

    if isClosed { return nil }
    if !writeQueue.isEmpty {
      let packet = writeQueue.removeFirst()
      writeQueueBytes -= packet.count
      if writeQueueBytes <= lowWaterQueueBytes, let pendingWrite = writeContinuation {
        self.writeContinuation = nil
        pendingWrite.resume()
      }
      return packet
    }
    return nil
  }

  func hasPendingWrites() -> Bool {
    return !isClosed && isReady && !writeQueue.isEmpty
  }

  func close() {
    senderTask?.cancel()
    senderTask = nil
    connection = nil
    isClosed = true
    continuation?.resume()
    continuation = nil
    resumeReceiveCapacityWaiter()
    readyContinuation?.resume(
      throwing: NSError(
        domain: "InternalConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: "Connection closed"]))
    readyContinuation = nil
    senderContinuation?.resume()
    senderContinuation = nil
    writeContinuation?.resume()
    writeContinuation = nil
  }

  deinit {
    senderTask?.cancel()
    connection = nil
  }
}

// MARK: - Internal Listener Actor

@available(iOS 26.0, *)
actor InternalListenerWrapper {
  private let logger = Logger(component: "InternalListenerWrapper")
  private var incomingConnections: [WiFiAwareConnectionWrapper] = []
  private var continuation: CheckedContinuation<WiFiAwareConnectionWrapper?, Never>?
  private var isClosed = false

  func addIncomingConnection(_ wrapper: WiFiAwareConnectionWrapper) {
    logger.info("addIncomingConnection() called with \(wrapper)")
    guard !isClosed else {
      logger.error("addIncomingConnection() failed: listener is closed")
      return
    }
    if let continuation = continuation {
      logger.info("addIncomingConnection() resuming suspended acceptConnection")
      self.continuation = nil
      continuation.resume(returning: wrapper)
    } else {
      logger.info("addIncomingConnection() buffering connection")
      incomingConnections.append(wrapper)
    }
  }

  func acceptConnection() async -> WiFiAwareConnectionWrapper? {
    logger.info("acceptConnection() called")
    guard !isClosed else {
      logger.error("acceptConnection() failed: listener is closed")
      return nil
    }
    if !incomingConnections.isEmpty {
      let conn = incomingConnections.removeFirst()
      logger.info("acceptConnection() returning buffered connection: \(conn)")
      return conn
    }
    guard continuation == nil else {
      fatalError("Concurrent accepts not supported on this wrapper")
    }
    logger.info("acceptConnection() waiting for incoming connection...")
    return await withCheckedContinuation { c in
      self.continuation = c
    }
  }

  func close() {
    logger.info("close() called")
    if !isClosed {
      isClosed = true
      if let continuation = continuation {
        logger.info("close() resuming suspended acceptConnection with nil")
        self.continuation = nil
        continuation.resume(returning: nil)
      }
      incomingConnections.removeAll()
    }
  }
}

// MARK: - Objective-C Connection Wrapper

@available(iOS 26.0, *)
@objc(GNCWiFiAwareConnectionWrapper)
public class WiFiAwareConnectionWrapper: NSObject, @unchecked Sendable {
  private let logger = Logger(component: "WiFiAwareConnectionWrapper")
  let internalWrapper: InternalConnectionWrapper?
  let internalListenerWrapper: InternalListenerWrapper?
  private let onClose: @Sendable () -> Void

  init(connection: WiFiAwareConnection, onClose: @escaping @Sendable () -> Void = {}) {
    let onCloseParam = onClose
    let wrapper = InternalConnectionWrapper(connection: connection, onClose: onCloseParam)
    self.internalWrapper = wrapper
    self.internalListenerWrapper = nil
    self.onClose = onClose
    super.init()
    Task {
      await wrapper.startSenderLoop()
    }
  }

  @objc public init(asListener: Bool, onClose: @escaping @Sendable () -> Void = {}) {
    self.internalWrapper = nil
    self.internalListenerWrapper = asListener ? InternalListenerWrapper() : nil
    self.onClose = onClose
    super.init()
  }

  @objc public init(forTestingWithOnClose onClose: @escaping @Sendable () -> Void = {}) {
    self.internalWrapper = InternalConnectionWrapper(connection: nil, onClose: onClose)
    self.internalListenerWrapper = nil
    self.onClose = onClose
    super.init()
  }

  @objc public func readMaxLength(_ length: Int) async -> Data? {
    guard let wrapper = internalWrapper else {
      logger.error("readMaxLength called on listener wrapper")
      return nil
    }
    return await wrapper.readMaxLength(length)
  }

  @objc public func write(_ data: Data) async throws {
    guard let wrapper = internalWrapper else {
      throw NSError(
        domain: "WiFiAwareConnectionWrapper", code: -1,
        userInfo: [NSLocalizedDescriptionKey: "Cannot write to a listener wrapper"])
    }
    try await wrapper.write(data)
  }

  @objc public func awaitReady() async throws {
    try await internalWrapper?.awaitReady()
  }

  @objc public func awaitReady(timeoutSeconds: Double) async throws {
    try await internalWrapper?.awaitReady(timeoutSeconds: timeoutSeconds)
  }

  @objc public func signalReady() {
    Task {
      await internalWrapper?.signalReady()
    }
  }

  @objc public func signalClosed(reason: String = "Connection closed during handshake") {
    Task {
      await internalWrapper?.signalClosed(reason: reason)
    }
  }

  @objc public func appendIncomingData(_ data: Data) async {
    await internalWrapper?.appendIncomingData(data)
  }

  /// Suspends while the receive buffer is at or above its high-water mark.
  ///
  /// - Returns: `false` if the wrapper is closed (or is a listener wrapper), `true` once there is
  ///   room for more incoming data.
  @objc public func waitForReceiveCapacity() async -> Bool {
    guard let wrapper = internalWrapper else { return false }
    return await wrapper.waitForReceiveCapacity()
  }

  @objc public func acceptConnection() async -> WiFiAwareConnectionWrapper? {
    guard let wrapper = internalListenerWrapper else {
      logger.error("acceptConnection called on non-listener wrapper")
      return nil
    }
    return await wrapper.acceptConnection()
  }

  func addIncomingConnection(_ wrapper: WiFiAwareConnectionWrapper) {
    Task(priority: .userInitiated) {
      await internalListenerWrapper?.addIncomingConnection(wrapper)
    }
  }

  @objc public func close() {
    Task {
      if internalListenerWrapper != nil {
        await internalListenerWrapper?.close()
        onClose()
      } else {
        if await internalWrapper?.hasPendingWrites() == true {
          // Give the sender loop up to 200ms to flush any remaining queued packets before
          // tearing down the connection.
          try? await Task.sleep(nanoseconds: 200_000_000)
        }
        await internalWrapper?.close()
        onClose()
      }
    }
  }
}

// MARK: - ConnectionManager Actor (Matches Apple Sample Architecture)

/// `NWConnection` error reported when the peer rejects, or the firmware aborts, the NAN Data Path
/// setup. Unlike most `.waiting` errors this one is never recovered from: Apple's `wifip2pd`
/// performs "no data path retries when pairing is enabled", so the connection sits in `.waiting`
/// until an upper-layer timeout fires.
let kWiFiAwareDataPathError = -11987

/// Maximum number of browse + connection attempts when NAN pairing verification or NAN Data Path
/// setup fails, or does not complete in time, after the peer's endpoint was discovered.
let kMaxDataPathBrowseAttempts = 3

/// Per-attempt timeout for an outbound `NWConnection` to reach `.ready` once `NWBrowser` has
/// discovered the peer.
///
/// A healthy NAN Pair Verify + NAN Data Path + TCP handshake completes in under 2 s, and `wifip2pd`
/// terminates a NAN pairing initiator that has not paired within 6 s without retrying it or failing
/// the `NWConnection`, which stays in its connecting state. Waiting longer than that only delays
/// the retry: with a 30 s timeout, a lost first Pair Verify kept the transfer on BLE for ~30 s
/// before a fresh attempt connected in 1.8 s (b/572731904). This value also keeps all attempts,
/// including the unrestricted fallback browse, within the 40 s `ConnectToService` timeout.
let kConnectionReadyTimeoutSeconds: Double = 8.0

/// How long a browse waits for `NWBrowser` to report the peer before giving up.
///
/// `NWBrowser` reports nothing, and no error, while the peer stays undiscovered. A browse restricted
/// to paired devices is expected to end up there when the peer no longer holds the pairing, for
/// example after the peer's Wi-Fi Aware pairings were reset. Without a bound the browse then lasts
/// until the 40 s `ConnectToService` timeout, and the transfer stays on the slower medium for all
/// of it.
///
/// A narrowed browse and its unrestricted fallback can each wait this long, so a peer that is
/// never discovered fails the upgrade after about 16 s. The 40 s `ConnectToService` timeout stays
/// in place as the backstop for browses that also spend time on handshake attempts.
let kDiscoveryTimeoutSeconds: Double = 8.0

let kWiFiAwareDiscoveryErrorDomain = "WiFiAwareDiscovery"
let kWiFiAwareDiscoveryTimeoutErrorCode = -1

/// Builds the error a browse fails with when the peer was not discovered in time.
func makeWiFiAwareDiscoveryTimeoutError(timeoutSeconds: Double) -> NSError {
  return NSError(
    domain: kWiFiAwareDiscoveryErrorDomain, code: kWiFiAwareDiscoveryTimeoutErrorCode,
    userInfo: [
      NSLocalizedDescriptionKey:
        "NWBrowser did not discover the peer within \(timeoutSeconds)s"
    ])
}

/// Returns true when `error` reports that a browse ended without discovering the peer.
func isWiFiAwareDiscoveryTimeoutError(_ error: Error) -> Bool {
  let nsError = error as NSError
  return nsError.domain == kWiFiAwareDiscoveryErrorDomain
    && nsError.code == kWiFiAwareDiscoveryTimeoutErrorCode
}

/// Delay between consecutive browse attempts after a failed or timed-out handshake so `wifip2pd`
/// and the peer can finish tearing down the aborted session and update NAN availability schedules
/// before the next Discovery Window.
let kDataPathRetryDelayNanoseconds: UInt64 = 500_000_000

/// Human-readable explanation attached to the error that aborts the handshake when
/// `kWiFiAwareDataPathError` is seen.
///
/// The data path can be refused or aborted during NAN Data Path (NDP) setup (for example, due to a
/// transient NAN channel/availability schedule mismatch or a lingering datapath teardown). Because
/// `wifip2pd` does not retry the data path on the same `NWConnection` when pairing is enabled, the
/// active connection must be closed so the caller can retry with a fresh browser and connection.
let kTerminalDataPathFailureReason =
  "Wi-Fi Aware data path refused by peer (\(kWiFiAwareDataPathError)): NAN Data Path setup "
  + "aborted. Closing the connection so a fresh browse/connection attempt can be started."

/// `wifip2pd` does not retry a failed or timed-out NAN pairing initiator or NAN Data Path setup on
/// the same `NWConnection`, so the connection is closed and the caller retries with a fresh browser
/// and connection instead of waiting for the handshake timeout.
let kWaitingConnectionFailureReason =
  "Wi-Fi Aware connection entered .waiting before the handshake completed. Closing the "
  + "connection so a fresh browse/connection attempt can be started."

/// Returns true when `error` is the terminal Wi-Fi Aware data-path failure (see
/// `kWiFiAwareDataPathError`).
///
/// The concrete error type here is `NWError`, whose bridging to `NSError` is not guaranteed to
/// preserve the underlying numeric code, so the textual form is checked as a fallback.
func isTerminalWiFiAwareDataPathError(_ error: Error) -> Bool {
  let nsError = error as NSError
  if nsError.code == kWiFiAwareDataPathError {
    return true
  }
  if let underlying = nsError.userInfo[NSUnderlyingErrorKey] as? NSError,
    underlying.code == kWiFiAwareDataPathError
  {
    return true
  }
  return "\(error)".contains("\(kWiFiAwareDataPathError)")
}

/// Returns true when a failed browse attempt should be retried with a fresh browser and connection.
///
/// These are failures after the peer was discovered: the terminal NAN Data Path error, an outbound
/// connection that entered `.waiting`, or a handshake that did not reach `.ready` within
/// `kConnectionReadyTimeoutSeconds`. Discovery failures (for example `-11992`, or the peer not
/// being discovered within `kDiscoveryTimeoutSeconds`) are not retried here.
func isRetriableWiFiAwareBrowseError(_ error: Error) -> Bool {
  if isTerminalWiFiAwareDataPathError(error) {
    return true
  }
  let nsError = error as NSError
  let description = nsError.localizedDescription
  if description.contains(kTerminalDataPathFailureReason)
    || description.contains(kWaitingConnectionFailureReason)
  {
    return true
  }
  // `InternalConnectionWrapper.awaitReady(timeoutSeconds:)` reports a handshake timeout as -2.
  return nsError.domain == "InternalConnectionWrapper" && nsError.code == -2
}

/// Returns true when a failed narrowed browse (`.selected(_:)`) should retry across all paired
/// devices.
///
/// The fallback guards against `.selected(_:)` failing before discovery (for example, `-11992` or
/// a discovery timeout when the recorded pairing is stale). Once any attempt got past discovery
/// (a retriable post-discovery error or any `InternalConnectionWrapper` error), was cancelled
/// (`NetworkManager` or `CancellationError`), or failed because the service is missing from
/// `Info.plist` (`WiFiAwareMedium`), retrying unrestricted is skipped.
func shouldFallbackToAllPairedDevices(
  hadPeerDevice: Bool, isCancelled: Bool, browseErrors: [Error]
) -> Bool {
  guard hadPeerDevice, !isCancelled, !browseErrors.isEmpty else {
    return false
  }
  let nonFallbackDomains: Set<String> = [
    "InternalConnectionWrapper",
    "NetworkManager",
    "WiFiAwareMedium",
  ]
  return !browseErrors.contains { error in
    isRetriableWiFiAwareBrowseError(error)
      || error is CancellationError
      || nonFallbackDomains.contains((error as NSError).domain)
  }
}

@available(iOS 26.0, *)
actor ConnectionManager: Sendable {
  private var connections: [WiFiAwareConnectionID: WiFiAwareConnection] = [:]
  private var wrappers: [WiFiAwareConnectionID: WiFiAwareConnectionWrapper] = [:]
  private var connectionsInfo: [WiFiAwareConnectionID: ConnectionInfo] = [:]
  private let logger = Logger(component: "ConnectionManager")

  /// - Parameter failOnWaiting: closes the connection as soon as it enters `.waiting`. Set for
  ///   outbound Wi-Fi Aware connections, which `wifip2pd` never moves past a failed pairing or data
  ///   path attempt.
  func add(
    _ connection: WiFiAwareConnection,
    wrapper: WiFiAwareConnectionWrapper,
    failOnWaiting: Bool = false
  ) {
    let id = connection.id
    logger.info("Add connection: \(id)")
    let (stream, continuation) = AsyncStream.makeStream(of: WiFiAwareConnectionState.self)
    connections[id] = connection
    wrappers[id] = wrapper
    connectionsInfo[id] = ConnectionInfo(
      receiverTask: setupReceiver(connection, wrapper: wrapper),
      stateUpdateTask: setupStateUpdateHandler(
        connection, wrapper: wrapper, stream: stream, continuation: continuation,
        failOnWaiting: failOnWaiting),
      stateContinuation: continuation
    )
  }

  func setupDirectConnection(
    to host: NWEndpoint.Host,
    port: NWEndpoint.Port,
    interface: NWInterface? = nil
  ) async throws -> WiFiAwareConnectionWrapper {
    let endpoint = NWEndpoint.hostPort(host: host, port: port)
    logger.info("Set up direct host-port connection to \(endpoint)")

    let connection = NetworkConnection(
      to: endpoint,
      using: .parameters {
        TCP().noDelay(true).keepalive(idleTimeInSeconds: 5, count: 5, intervalInSeconds: 1)
      }
      .serviceClass(appServiceClass)
    )

    let id = connection.id
    let wrapper = WiFiAwareConnectionWrapper(connection: connection) { [weak self] in
      guard let self else { return }
      Task {
        await self.stop(id)
      }
    }

    add(connection, wrapper: wrapper)
    return wrapper
  }

  private func extractUnderlyingNWEndpoint(from endpoint: WAEndpoint) -> NWEndpoint? {
    let mirror = Mirror(reflecting: endpoint)
    for child in mirror.children {
      if child.label == "nw", let nwEndpoint = child.value as? NWEndpoint {
        return nwEndpoint
      }
    }
    for child in mirror.children {
      if let nwEndpoint = child.value as? NWEndpoint {
        return nwEndpoint
      }
    }
    return nil
  }

  func setupConnection(
    to endpoint: WAEndpoint,
    nwEndpoint: NWEndpoint? = nil,
    port: Int = 0
  ) async throws -> WiFiAwareConnectionWrapper {
    var targetEndpoint: WAEndpoint = endpoint
    if port > 0, let port16 = UInt16(exactly: port), let nwPort = NWEndpoint.Port(rawValue: port16)
    {
      // NWEndpoint.wifiAware(port:) was introduced in the iOS 26.4 SDK. The Swift compiler version
      // is checked so that this code is only compiled with Xcode 26.4+ toolchains.
      // TODO: edwinwu - Remove the compiler check once Xcode 26.4 is the minimum version.
      #if compiler(>=6.3)
        if #available(iOS 26.4, *) {
          let sourceNWEndpoint = nwEndpoint ?? extractUnderlyingNWEndpoint(from: endpoint)
          if let sourceNWEndpoint = sourceNWEndpoint,
            let portEndpoint = sourceNWEndpoint.wifiAware(port: nwPort)
          {
            targetEndpoint = portEndpoint
            logger.info(
              "Attached port \(port) to WAEndpoint via underlying NWEndpoint (\(sourceNWEndpoint)): \(portEndpoint)"
            )
          } else {
            logger.warning(
              "Failed to attach port \(port) to WAEndpoint (sourceNWEndpoint: \(String(describing: sourceNWEndpoint))), falling back to discovered endpoint: \(endpoint)"
            )
          }
        } else {
          logger.warning(
            "wifiAware(port:) requires iOS 26.4+, falling back to discovered endpoint: \(endpoint)")
        }
      #else
        logger.warning(
          "wifiAware(port:) requires the iOS 26.4 SDK, cannot attach port \(nwPort), falling back to discovered endpoint: \(endpoint)"
        )
      #endif
    }

    let connection = NetworkConnection(
      to: targetEndpoint,
      using: .parameters {
        TCP().noDelay(true).keepalive(idleTimeInSeconds: 5, count: 5, intervalInSeconds: 1)
      }
      .wifiAware { $0.performanceMode = appPerformanceMode }
      .serviceClass(appServiceClass)
    )

    let id = connection.id
    logger.info("Set up connection: \(id) to endpoint: \(targetEndpoint) (targetPort: \(port))")

    let wrapper = WiFiAwareConnectionWrapper(connection: connection) { [weak self] in
      guard let self else { return }
      Task {
        await self.stop(id)
      }
    }

    add(connection, wrapper: wrapper, failOnWaiting: true)
    return wrapper
  }

  private func setupStateUpdateHandler(
    _ connection: WiFiAwareConnection,
    wrapper: WiFiAwareConnectionWrapper,
    stream: AsyncStream<WiFiAwareConnectionState>,
    continuation: AsyncStream<WiFiAwareConnectionState>.Continuation,
    failOnWaiting: Bool = false
  ) -> Task<Void, Error> {
    connection.onStateUpdate { _, state in
      continuation.yield(state)
    }

    let connId = connection.id
    return Task(priority: .userInitiated) { [weak self] in
      for await state in stream {
        self?.logger.info("Connection \(connId) onStateUpdate: \(state)")
        switch state {
        case .setup, .preparing:
          break

        case .waiting(let error):
          self?.logger.error("Connection \(connId) is .waiting with error: \(error)")
          // `.waiting` is normally a recoverable state, but not for an outbound Wi-Fi Aware
          // connection: wifip2pd does not retry a NAN Data Path rejection (-11987) while pairing is
          // enabled, nor a failed or timed-out NAN pairing initiator, so nothing will move this
          // connection forward. Fail fast so the caller can retry with a fresh browser and
          // connection instead of blocking awaitReady() until its timeout.
          let isTerminalDataPathError = isTerminalWiFiAwareDataPathError(error)
          if isTerminalDataPathError || failOnWaiting {
            self?.logger.error(
              "Connection \(connId) cannot recover from .waiting (terminal data-path error: "
                + "\(isTerminalDataPathError)), failing now")
            // A cached pairing record is what makes iOS run Pair Verify instead of Pair Setup, so
            // log it here: it is the single most useful fact when triaging this failure.
            let pairedCount = await logPairedDevices()
            self?.logger.error(
              "Connection \(connId) had \(pairedCount) cached Wi-Fi Aware pairing record(s)")
            wrapper.signalClosed(
              reason: isTerminalDataPathError
                ? kTerminalDataPathFailureReason
                : "\(kWaitingConnectionFailureReason) Error: \(error)")
            continuation.finish()
            if let self = self {
              await self.stop(connId)
            }
          }

        case .ready:
          self?.logger.info("Connection \(connId) is .ready!")
          wrapper.signalReady()

        case .failed(let error):
          self?.logger.error("Connection \(connId) failed with error: \(error)")
          wrapper.signalClosed()
          continuation.finish()
          if let self = self {
            await self.stop(connId)
          }

        case .cancelled:
          self?.logger.info("Connection \(connId) cancelled")
          wrapper.signalClosed()
          continuation.finish()
          if let self = self {
            await self.stop(connId)
          }

        @unknown default:
          break
        }
      }
    }
  }

  private func setupReceiver(_ connection: WiFiAwareConnection, wrapper: WiFiAwareConnectionWrapper)
    -> Task<Void, Error>
  {
    let connId = connection.id
    return Task(priority: .userInitiated) { [weak self] in
      do {
        while true {
          // Apply backpressure: stop pulling from the connection while the consumer is behind, so
          // that TCP flow control throttles the remote sender instead of buffering in memory.
          if let internalWrapper = wrapper.internalWrapper,
            !(await internalWrapper.waitForReceiveCapacity())
          {
            break
          }
          let message = try await connection.receive(atLeast: 1, atMost: 64 * 1024)
          if !message.content.isEmpty {
            await wrapper.appendIncomingData(message.content)
          }
          if message.metadata.endOfStream {
            self?.logger.info("Connection \(connId) received endOfStream")
            break
          }
        }
      } catch {
        self?.logger.error("Error receiving messages on \(connId): \(error)")
      }
      await wrapper.internalWrapper?.signalClosed()
      if let self = self {
        await self.stop(connId)
      }
    }
  }

  func stop(_ id: WiFiAwareConnectionID) {
    guard connectionsInfo[id] != nil || connections[id] != nil || wrappers[id] != nil else {
      return
    }
    logger.info("Stop connection: \(id)")
    connectionsInfo[id]?.stateContinuation.finish()
    connectionsInfo[id]?.receiverTask.cancel()
    connectionsInfo[id]?.stateUpdateTask.cancel()
    connectionsInfo.removeValue(forKey: id)
    connections.removeValue(forKey: id)
    wrappers.removeValue(forKey: id)
  }

  func getWrapper(for id: String) -> WiFiAwareConnectionWrapper? {
    return wrappers[id]
  }

  deinit {
    for info in connectionsInfo.values {
      info.stateContinuation.finish()
      info.receiverTask.cancel()
      info.stateUpdateTask.cancel()
    }
    connections.removeAll()
    wrappers.removeAll()
  }
}

// MARK: - NetworkManager Actor (Matches Apple Sample Architecture)

@available(iOS 26.0, *)
actor NetworkManager: Sendable {
  private let logger = Logger(component: "NetworkManager")
  private var activeListener: NetworkListener<TCP>?
  private var activeBrowser: NWBrowser?
  private let browserQueue = DispatchQueue(label: "com.google.nearby.WiFiAware.NWBrowser")
  private var listenTask: Task<Void, Error>?
  private var browseTask: Task<Void, Error>?

  func waitForPairedDevices() async throws {
    for try await updatedDeviceList in WAPairedDevice.allDevices {
      if !updatedDeviceList.isEmpty {
        logger.info("Paired devices verified: \(updatedDeviceList.count)")
        break
      }
      logger.info("No paired devices yet, waiting...")
    }
  }

  /// - Parameter serviceName: the Wi-Fi Aware service to publish. Must be declared under
  ///   `WiFiAwareServices` in the app's Info.plist.
  func listen(
    serviceName: String, connectionManager: ConnectionManager,
    listenerWrapper: InternalListenerWrapper
  )
    async throws
  {
    logger.info("Start NetworkListener (service: \(serviceName))")
    cancelListen()

    try await waitForPairedDevices()

    try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
      // Holds the continuation until it is resumed; taking it out (and nil-ing the box) under the
      // lock guarantees it is resumed exactly once across the state handler and the catch path.
      let continuationBox = OSAllocatedUnfairLock<CheckedContinuation<Void, Error>?>(
        initialState: continuation)

      let task: Task<Void, Error> = Task(priority: .userInitiated) {
        do {
          let service = try WAPublishableService.named(serviceName)
          let listener = try NetworkListener(
            for: .wifiAware(.connecting(to: service, from: .allPairedDevices)),
            using: .parameters {
              TCP().noDelay(true).keepalive(idleTimeInSeconds: 5, count: 5, intervalInSeconds: 1)
            }
            .wifiAware { $0.performanceMode = appPerformanceMode }
            .serviceClass(appServiceClass)
          )
          self.activeListener = listener

          try await listener
            .onStateUpdate { listener, state in
              self.logger.info("Listener onStateUpdate: \(state)")
              switch state {
              case .setup, .waiting:
                break
              case .ready:
                self.logger.info("Listener ready!")
                if let c = continuationBox.withLock({
                  let c = $0
                  $0 = nil
                  return c
                }) {
                  c.resume(returning: ())
                }
              case .failed(let error):
                self.logger.error("Listener failed with error: \(error)")
                if let c = continuationBox.withLock({
                  let c = $0
                  $0 = nil
                  return c
                }) {
                  c.resume(throwing: error)
                }
              case .cancelled:
                self.logger.info("Listener cancelled")
                if let c = continuationBox.withLock({
                  let c = $0
                  $0 = nil
                  return c
                }) {
                  c.resume(
                    throwing: NSError(
                      domain: "NetworkManager", code: -1,
                      userInfo: [NSLocalizedDescriptionKey: "Listener cancelled"]))
                }
              @unknown default:
                break
              }
            }
            .run { connection in
              self.logger.info("Listener received connection: \(connection.id)")
              Task(priority: .userInitiated) {
                let connId = connection.id
                let wrapper = WiFiAwareConnectionWrapper(connection: connection) {
                  Task {
                    await connectionManager.stop(connId)
                  }
                }
                await connectionManager.add(connection, wrapper: wrapper)
                await listenerWrapper.addIncomingConnection(wrapper)
              }
            }
        } catch {
          if let c = continuationBox.withLock({
            let c = $0
            $0 = nil
            return c
          }) {
            c.resume(throwing: error)
          }
        }
      }

      listenTask = task
    }
  }

  /// - Parameter serviceName: the Wi-Fi Aware service to subscribe to. Must be declared under
  ///   `WiFiAwareServices` in the app's Info.plist.
  /// - Parameter peerDevice: the device we expect to find, when the peer identified itself and we
  ///   have a pairing on record for it. Restricting the browse to that one device is both more
  ///   precise and, with several devices paired, the only way to be sure we connect to the right
  ///   one — `wifip2pd` reports every allowed device and we would otherwise take whichever answered
  ///   first. Nil falls back to the whole paired store, which is what we have to do for peers that
  ///   send no identifier.
  func browse(
    serviceName: String,
    connectionManager: ConnectionManager,
    port: Int = 0,
    peerDevice: WAPairedDevice? = nil,
    peerId: String = ""
  ) async throws
    -> WiFiAwareConnectionWrapper
  {
    logger.info("Start NetworkBrowser (service: \(serviceName), targetPort: \(port))")
    cancelBrowse()
    let service = try WASubscribableService.named(serviceName)

    try await waitForPairedDevices()
    // Brief pause to allow Android Synaptics firmware to finalize NAN pairing context (b/451755510)
    try? await Task.sleep(nanoseconds: 250_000_000)

    let devices: WASubscriberBrowser.Devices
    if let peerDevice {
      logger.info("browsing for paired device \(peerDevice.id) (\(peerDevice.displayName)) only")
      devices = .selected([peerDevice])
    } else {
      logger.info("browsing for all paired devices")
      devices = .allPairedDevices
    }
    let subscriber: WASubscriberBrowser = .wifiAware(
      .connecting(to: devices, from: service)
    )
    let descriptor = subscriber.makeDescriptor()
    let parameters = subscriber.configureParameters(nil)
    let browser = NWBrowser(for: descriptor, using: parameters)
    self.activeBrowser = browser

    var createdWrapper: WiFiAwareConnectionWrapper?
    do {
      // Discover the first endpoint WITHOUT cancelling NWBrowser so Subscriber 1 and nan0 stay
      // active in wifip2pd while NWConnection resolves and establishes the NAN Data Path.
      let discovered: (waEndpoint: WAEndpoint, nwEndpoint: NWEndpoint) =
        try await withTaskCancellationHandler {
          try await withCheckedThrowingContinuation {
            (continuation: CheckedContinuation<(WAEndpoint, NWEndpoint), Error>) in
            struct DiscoveryState {
              var resumed = false
              var timeoutWorkItem: DispatchWorkItem?
            }
            let stateLock = OSAllocatedUnfairLock(uncheckedState: DiscoveryState())
            let timeoutWorkItem = DispatchWorkItem {
              let shouldResume = stateLock.withLockUnchecked { state -> Bool in
                guard !state.resumed else { return false }
                state.resumed = true
                state.timeoutWorkItem = nil
                return true
              }
              if shouldResume {
                continuation.resume(
                  throwing: makeWiFiAwareDiscoveryTimeoutError(
                    timeoutSeconds: kDiscoveryTimeoutSeconds))
              }
            }
            stateLock.withLockUnchecked { $0.timeoutWorkItem = timeoutWorkItem }
            let resumeOnce: @Sendable (Result<(WAEndpoint, NWEndpoint), Error>) -> Void = {
              result in
              let (shouldResume, workItemToCancel) = stateLock.withLockUnchecked {
                state -> (Bool, DispatchWorkItem?) in
                guard !state.resumed else { return (false, nil) }
                state.resumed = true
                let workItem = state.timeoutWorkItem
                state.timeoutWorkItem = nil
                return (true, workItem)
              }
              if shouldResume {
                workItemToCancel?.cancel()
                continuation.resume(with: result)
              }
            }

            browser.stateUpdateHandler = { [weak self] state in
              self?.logger.info("Browser onStateUpdate: \(state)")
              switch state {
              case .failed(let error):
                resumeOnce(.failure(error))
              case .cancelled:
                resumeOnce(
                  .failure(
                    NSError(
                      domain: "NetworkManager", code: -1,
                      userInfo: [
                        NSLocalizedDescriptionKey: "NWBrowser cancelled before discovery"
                      ])))
              default:
                break
              }
            }

            browser.browseResultsChangedHandler = { [weak self] results, _ in
              self?.logger.info("Discovered browseResults: \(results.count)")
              for result in results {
                var resolvedWAEndpoint: WAEndpoint? = try? subscriber.makeEndpoint(from: result)
                // NWEndpoint.wifiAware was introduced in the iOS 26.4 SDK.
                // TODO: edwinwu - Remove the compiler check once Xcode 26.4 is the minimum version.
                #if compiler(>=6.3)
                  if resolvedWAEndpoint == nil, #available(iOS 26.4, *) {
                    resolvedWAEndpoint = result.endpoint.wifiAware
                  }
                #endif
                if let waEndpoint = resolvedWAEndpoint {
                  self?.logger.info(
                    " - Discovered WAEndpoint: \(waEndpoint), device: \(waEndpoint.device), nwEndpoint: \(result.endpoint)"
                  )
                  resumeOnce(.success((waEndpoint, result.endpoint)))
                  return
                }
              }
            }

            browser.start(queue: self.browserQueue)

            // NWBrowser never fails on its own when the peer stays undiscovered, so bound the
            // wait. The catch below cancels the browser.
            self.browserQueue.asyncAfter(
              deadline: .now() + kDiscoveryTimeoutSeconds, execute: timeoutWorkItem)
          }
        } onCancel: {
          browser.cancel()
        }

      logger.info(
        "Browser discovered endpoint: \(discovered.waEndpoint), setting up connection (port: \(port)) while keeping NWBrowser active..."
      )
      let wrapper = try await connectionManager.setupConnection(
        to: discovered.waEndpoint,
        nwEndpoint: discovered.nwEndpoint,
        port: port
      )
      createdWrapper = wrapper

      logger.info("Awaiting connection handshake (.ready) while NWBrowser remains active...")
      try await wrapper.awaitReady(timeoutSeconds: kConnectionReadyTimeoutSeconds)
      if !peerId.isEmpty {
        PairedPeerRegistry.remember(peerId: peerId, device: discovered.waEndpoint.device)
      }
      logger.info("Connection ready and handshake completed! Stopping NWBrowser now.")
      cancelBrowse()
      return wrapper
    } catch {
      logger.error(
        "Discovery, connection setup, or handshake failed (\(error)), stopping NWBrowser.")
      if let createdWrapper {
        await createdWrapper.internalWrapper?.signalClosed(
          reason: "Browse failed or cancelled: \(error.localizedDescription)")
      }
      cancelBrowse()
      throw error
    }
  }

  func cancelListen() {
    activeListener = nil
    listenTask?.cancel()
    listenTask = nil
  }

  func cancelBrowse() {
    if let browser = activeBrowser {
      logger.info("Cancelling active NetworkBrowser")
      browser.cancel()
      activeBrowser = nil
    }
    browseTask?.cancel()
    browseTask = nil
  }

  deinit {
    activeBrowser?.cancel()
    listenTask?.cancel()
    browseTask?.cancel()
  }
}

// MARK: - AwareManager (Objective-C Bridge)

@available(iOS 26.0, *)
@objc(GNCAwareManager)
public class AwareManager: NSObject, @unchecked Sendable {
  private let networkManager = NetworkManager()
  private let connectionManager = ConnectionManager()
  private let listenerLock = OSAllocatedUnfairLock(
    initialState: Optional<WiFiAwareConnectionWrapper>.none)
  private let latestConnectionLock = OSAllocatedUnfairLock(
    initialState: Optional<WiFiAwareConnectionWrapper>.none)
  private let browseTaskLock = OSAllocatedUnfairLock(initialState: Optional<Task<Void, Never>>.none)
  /// The in-flight `awaitNewPairedDevice` watch, if any. At most one is kept alive: a watch that
  /// outlives its pairing attempt would bind whatever device is paired next to the wrong peer.
  private let pairingWatchTaskLock = OSAllocatedUnfairLock(
    initialState: Optional<Task<Void, Never>>.none)
  private let logger = Logger(component: "AwareManager")
  typealias BrowseHook =
    @Sendable (_ port: Int, _ peerDevice: WAPairedDevice?, _ peerId: String) async throws
    -> WiFiAwareConnectionWrapper

  var retryDelayNanoseconds: UInt64 = kDataPathRetryDelayNanoseconds
  var hasNarrowedPeerDeviceForTesting = false
  var browseHookForTesting: BrowseHook?

  @objc public var latestListenerWrapper: WiFiAwareConnectionWrapper? {
    get {
      return listenerLock.withLock { wrapper in
        if let existing = wrapper {
          return existing
        }
        let newWrapper = WiFiAwareConnectionWrapper(asListener: true) { [weak self] in
          self?.listenerLock.withLock { $0 = nil }
          self?.cancelListenTask()
        }
        wrapper = newWrapper
        return newWrapper
      }
    }
    set {
      listenerLock.withLock { $0 = newValue }
    }
  }

  @objc public override init() {
    super.init()
  }

  deinit {
    cancelListenTask()
    cancelBrowseTask()
    cancelPairingWatch()
  }

  /// Stops any `awaitNewPairedDevice` watch still waiting for a pairing.
  ///
  /// Call this once the pairing attempt it belongs to is over — the pairing UI was dismissed or
  /// subscribing stopped — so that a later pairing with a different peer is not bound to this
  /// attempt's `peerId`.
  @objc public func cancelPairingWatch() {
    let task = pairingWatchTaskLock.withLock { task in
      defer { task = nil }
      return task
    }
    guard let task else { return }
    logger.info("cancelPairingWatch called")
    task.cancel()
  }

  @objc public func cancelListenTask() {
    logger.info("cancelListenTask called")
    listenerLock.withLock { $0 = nil }
    let nm = networkManager
    Task {
      await nm.cancelListen()
    }
  }

  @objc public func cancelBrowseTask() {
    logger.info("cancelBrowseTask called")
    browseTaskLock.withLock { task in
      task?.cancel()
      task = nil
    }
    let nm = networkManager
    Task {
      await nm.cancelBrowse()
    }
  }

  @objc(listenWithServiceName:completionHandler:)
  public func listen(serviceName: String, completion: @escaping @Sendable (NSError?) -> Void) {
    logger.info("listen(serviceName: \(serviceName), completion:) called")
    guard let listenerWrapper = self.latestListenerWrapper,
      let internalListener = listenerWrapper.internalListenerWrapper
    else {
      logger.error("listen failed: latestListenerWrapper or internalListenerWrapper is nil")
      completion(
        NSError(
          domain: "AwareManager", code: -1,
          userInfo: [NSLocalizedDescriptionKey: "No listener wrapper available"]))
      return
    }

    Task(priority: .userInitiated) {
      do {
        try await self.networkManager.listen(
          serviceName: serviceName,
          connectionManager: self.connectionManager,
          listenerWrapper: internalListener
        )
        completion(nil)
      } catch {
        self.logger.error("listen error: \(error)")
        completion(error as NSError)
      }
    }
  }

  private func performSingleBrowse(
    serviceName: String,
    port: Int,
    peerDevice: WAPairedDevice?,
    peerId: String,
    browseHook: BrowseHook?
  ) async throws -> WiFiAwareConnectionWrapper {
    if let browseHook {
      return try await browseHook(port, peerDevice, peerId)
    }
    return try await networkManager.browse(
      serviceName: serviceName,
      connectionManager: connectionManager,
      port: port,
      peerDevice: peerDevice,
      peerId: peerId
    )
  }

  @objc(browseWithServiceName:port:peerId:completionHandler:)
  public func browse(
    serviceName: String, port: NSInteger, peerId: String,
    completion: @escaping @Sendable (NSError?) -> Void
  ) {
    logger.info(
      "browse(serviceName: \(serviceName), port: \(port), peerId: \(peerId), completion:) called")
    cancelBrowseTask()
    latestConnectionLock.withLock { $0 = nil }

    let browseHook = self.browseHookForTesting
    let hasNarrowedPeerDeviceForTesting = self.hasNarrowedPeerDeviceForTesting
    let task = Task(priority: .userInitiated) {
      let peerDevice: WAPairedDevice? =
        if browseHook != nil {
          nil
        } else {
          await PairedPeerRegistry.pairedDevice(forPeerId: peerId)
        }
      let hadNarrowedPeerDevice =
        if browseHook != nil {
          hasNarrowedPeerDeviceForTesting
        } else {
          peerDevice != nil
        }
      var lastError: Error?
      // Every browse failure of this call, used to tell a peer that was never discovered from one
      // that was discovered and then failed later.
      var browseErrors: [Error] = []

      for attempt in 1...kMaxDataPathBrowseAttempts {
        if Task.isCancelled { break }
        do {
          let wrapper = try await self.performSingleBrowse(
            serviceName: serviceName,
            port: port,
            peerDevice: peerDevice,
            peerId: peerId,
            browseHook: browseHook
          )
          self.latestConnectionLock.withLock { $0 = wrapper }
          completion(nil)
          return
        } catch {
          lastError = error
          browseErrors.append(error)
          // Failures after discovery (data path refused, connection stuck in `.waiting`, or no
          // `.ready` within kConnectionReadyTimeoutSeconds) are retried with a fresh browser and
          // connection. Any other error ends the loop; only pre-discovery failures on a narrowed
          // browse (excluding cancellations and missing-service errors) fall back to an
          // unrestricted browse below.
          if isRetriableWiFiAwareBrowseError(error) {
            if attempt < kMaxDataPathBrowseAttempts, !Task.isCancelled {
              self.logger.warning(
                "browse attempt \(attempt)/\(kMaxDataPathBrowseAttempts) failed after discovery "
                  + "(\(error)); retrying with a fresh browser and connection"
              )
              try? await Task.sleep(nanoseconds: self.retryDelayNanoseconds)
              continue
            }
            self.logger.error(
              "browse failed after \(attempt) attempt(s) due to Wi-Fi Aware connection or "
                + "data-path error: \(error)"
            )
          }
          break
        }
      }

      // A narrowed browse is the new behaviour and the riskier one: `.userSpecifiedDevices` with
      // an empty list is rejected outright by wifip2pd with -11992 ("has no Paired Devices"), and
      // if `.selected()` fails to discover the peer (e.g. a stale pairing record) retrying
      // unrestricted keeps us no worse than before. Skip the fallback once any attempt got past
      // discovery (retriable or non-retriable), was cancelled, or hit a missing-service error so
      // we do not issue a redundant unrestricted browse.
      if shouldFallbackToAllPairedDevices(
        hadPeerDevice: hadNarrowedPeerDevice,
        isCancelled: Task.isCancelled,
        browseErrors: browseErrors
      ) {
        self.logger.error(
          "narrowed browse failed (\(String(describing: lastError))); retrying across all paired "
            + "devices"
        )
        do {
          let wrapper = try await self.performSingleBrowse(
            serviceName: serviceName,
            port: port,
            peerDevice: nil,
            peerId: peerId,
            browseHook: browseHook
          )
          self.latestConnectionLock.withLock { $0 = wrapper }
          completion(nil)
          return
        } catch {
          self.logger.error("fallback browse also failed: \(error)")
          browseErrors.append(error)
          self.forgetPeerIfNeverDiscovered(peerId, browseErrors: browseErrors)
          completion(error as NSError)
          return
        }
      }
      self.forgetPeerIfNeverDiscovered(peerId, browseErrors: browseErrors)
      let finalError =
        lastError
        ?? NSError(
          domain: "AwareManager", code: -1,
          userInfo: [NSLocalizedDescriptionKey: "Browse cancelled"])
      self.logger.error("browse error: \(finalError)")
      completion(finalError as NSError)
    }
    browseTaskLock.withLock { $0 = task }
  }

  /// Drops the pairing record for `peerId` when none of the browses in `browseErrors` discovered
  /// the peer.
  ///
  /// A record says the pairing UI can be skipped for this peer. If the peer cannot be discovered
  /// through its recorded pairing or through any other paired device, the peer most likely no
  /// longer holds that pairing, and keeping the record would send every later upgrade down the
  /// same path. Without it, the next upgrade presents the pairing UI.
  ///
  /// The record is kept when any browse got past discovery, because that proves the pairing is
  /// still discoverable, and when the browse was cancelled.
  private func forgetPeerIfNeverDiscovered(_ peerId: String, browseErrors: [Error]) {
    guard !peerId.isEmpty, !Task.isCancelled, !browseErrors.isEmpty,
      browseErrors.allSatisfy(isWiFiAwareDiscoveryTimeoutError)
    else {
      return
    }
    logger.warning(
      "peer \(peerId) was not discovered by any browse, forgetting its pairing record so the "
        + "next attempt pairs again")
    PairedPeerRegistry.forget(peerId: peerId)
  }

  /// Reports whether we already hold a Wi-Fi Aware pairing with the peer identified by `peerId`.
  ///
  /// This is the question the subscribe gate actually needs answered. Asking instead whether *any*
  /// device is paired is what made a second Android device undiscoverable.
  ///
  /// An empty `peerId` means the peer sent no identifier — an Android build without the matching
  /// change, say — and always answers false, which keeps the old "show the pairing UI" behaviour
  /// for those peers.
  @objc(hasPairingForPeerId:completionHandler:)
  public func hasPairing(forPeerId peerId: String, completion: @escaping @Sendable (Bool) -> Void) {
    Task(priority: .userInitiated) {
      let device = await PairedPeerRegistry.pairedDevice(forPeerId: peerId)
      completion(device != nil)
    }
  }

  /// Waits for a pairing that did not exist when this was called, then binds it to `peerId`.
  ///
  /// Binding the *new* entry rather than "the" entry is what makes this work with more than one
  /// device paired: we snapshot the store first and take whichever ID appears afterwards.
  ///
  /// Only one watch is live at a time: calling this again replaces (and cancels) the previous
  /// watch, and `cancelPairingWatch()` ends it once its pairing attempt is over. Without that, a
  /// watch whose sheet was cancelled would sit on `allDevices` indefinitely and bind the next
  /// pairing — possibly with a different peer — to its stale `peerId`.
  ///
  /// As with `awaitPairedDevice`, `completion` is deliberately not called on failure or
  /// cancellation so that a caller racing this against the pairing UI's dismissal still has a
  /// release path.
  @objc(awaitNewPairedDeviceForPeerId:completionHandler:)
  public func awaitNewPairedDevice(
    forPeerId peerId: String, completion: @escaping @Sendable () -> Void
  ) {
    logger.info("awaitNewPairedDevice(forPeerId: \(peerId)) called")
    let task = Task(priority: .userInitiated) {
      let before = await PairedPeerRegistry.currentDeviceIds()
      do {
        for try await devices in WAPairedDevice.allDevices {
          // `allDevices` is not documented to end on cancellation, so check explicitly on every
          // update. This is also the last line of defence against binding a device that was
          // paired after this attempt was abandoned.
          try Task.checkCancellation()
          let added = Set(devices.keys).subtracting(before)
          guard let newId = added.first, let newDevice = devices[newId] else { continue }
          self.logger.info("new pairing \(newId) appeared, binding it to peer \(peerId)")
          PairedPeerRegistry.remember(peerId: peerId, device: newDevice)
          completion()
          return
        }
      } catch is CancellationError {
        self.logger.info("awaitNewPairedDevice(forPeerId: \(peerId)) cancelled")
      } catch {
        self.logger.error(
          "awaitNewPairedDevice failed, leaving the gate to the pairing UI: \(error)")
      }
    }
    let previous = pairingWatchTaskLock.withLock { slot in
      defer { slot = task }
      return slot
    }
    previous?.cancel()
  }

  /// Calls `completion` once the system reports at least one paired Wi-Fi Aware device.
  ///
  /// `WAPairedDevice.allDevices` publishes the new record the moment pairing succeeds, which is
  /// measurably earlier than the dismissal of Apple's pairing UI (~2.1 s in testing, spent on the
  /// picker's success animation). Callers that only need the pairing to *exist* — rather than the
  /// UI to be gone — can use this to skip that animation.
  ///
  /// `completion` is intentionally not called if the wait fails, so that a caller racing this
  /// against the UI dismissal still has a valid release path.
  @objc(awaitPairedDeviceWithCompletionHandler:)
  public func awaitPairedDevice(completion: @escaping @Sendable () -> Void) {
    logger.info("awaitPairedDevice(completion:) called")
    Task(priority: .userInitiated) {
      do {
        try await self.networkManager.waitForPairedDevices()
      } catch {
        self.logger.error("awaitPairedDevice failed, leaving the gate to the pairing UI: \(error)")
        return
      }
      completion()
    }
  }

  @objc public func getLatestConnectionWrapper() -> WiFiAwareConnectionWrapper? {
    return latestConnectionLock.withLock { wrapper in
      defer { wrapper = nil }
      return wrapper
    }
  }

  @objc public func setLatestConnectionWrapperForTesting(_ wrapper: WiFiAwareConnectionWrapper?) {
    latestConnectionLock.withLock { $0 = wrapper }
  }

  @objc public func getConnectionWrapper(for id: String) -> WiFiAwareConnectionWrapper? {
    return latestConnectionLock.withLock { $0 }
  }
}

// MARK: - UI & Pairing Presentation

@objc(GNCWiFiAwareMedium)
public class GNCWiFiAwareMedium: NSObject {
  private let logger = Logger(component: "SWIFT")

  @objc public override init() {
    super.init()
  }

  #if canImport(UIKit)
    /// The publishing pairing UI presented by this instance, while it is still alive.
    ///
    /// Kept so the UI can be taken down when the pairing attempt it belongs to is abandoned (for
    /// example the transfer finished over BLE before the user entered the PIN). Otherwise the sheet
    /// stays on screen until Apple's own pairing session times out.
    @MainActor weak var presentedPublishingViewController: UIViewController?

    /// The subscribing pairing UI (PIN entry) presented by this instance, while it is still alive.
    /// See `presentedPublishingViewController`.
    @MainActor weak var presentedSubscribingViewController: UIViewController?

    /// Dismisses `viewController` if it is still presented, then calls `completion`.
    ///
    /// Dismissal goes through the view controller's own presenter rather than the current top view
    /// controller, so that nothing the host app presented below it is affected. Anything presented
    /// on top of the pairing UI is dismissed along with it.
    ///
    /// If the view controller is in the middle of a transition, the dismissal is deferred until
    /// that transition ends, and the state is then re-evaluated:
    /// - Being presented (e.g. the pairing attempt is abandoned right after the UI was shown):
    ///   UIKit ignores a dismissal requested while a transition is in progress.
    /// - Being dismissed (e.g. the user is interactively pulling the sheet down): `completion` must
    ///   not run before the UI is really gone, and the user may still cancel the gesture, in which
    ///   case the sheet snaps back and has to be dismissed here.
    @MainActor
    private func dismissPairingViewController(
      _ viewController: UIViewController?, role: String, completion: @escaping () -> Void
    ) {
      guard let viewController, viewController.presentingViewController != nil else {
        completion()
        return
      }
      if viewController.isBeingPresented || viewController.isBeingDismissed,
        let coordinator = viewController.transitionCoordinator
      {
        // `self` is captured strongly on purpose: this instance may be released (e.g. when the
        // owning medium is destroyed) while the transition is still in flight, and the deferred
        // dismissal must still run. UIKit releases the completion once the transition ends, so
        // this does not create a retain cycle.
        let scheduled = coordinator.animate(alongsideTransition: nil) { _ in
          // The transition may have completed or been cancelled; re-check. A completed dismissal
          // leaves no presenter, so the re-entry just calls `completion`.
          self.dismissPairingViewController(viewController, role: role, completion: completion)
        }
        if scheduled {
          logger.info("deferring \(role) pairing UI dismissal until its transition finishes")
          return
        }
        // UIKit will never call the completion if it could not be queued (e.g. the transition
        // already ended), so fall through instead of dropping it.
        logger.info("could not defer \(role) pairing UI dismissal; handling it immediately")
      }
      // A dismissal that is still in flight and could not be observed above is left to finish on
      // its own; requesting another one would be ignored by UIKit.
      guard let presenter = viewController.presentingViewController,
        !viewController.isBeingDismissed
      else {
        completion()
        return
      }
      logger.info("dismissing \(role) pairing UI")
      presenter.dismiss(animated: true, completion: completion)
    }

    /// Dismisses the publishing pairing UI, if it is still showing, then calls `completion`.
    ///
    /// The dismissal tracker attached to the UI still fires, so the regular dismissal path runs as
    /// if the user had closed it.
    @MainActor
    @objc public func dismissAwarePublishingView(completion: @escaping () -> Void) {
      let viewController = presentedPublishingViewController
      presentedPublishingViewController = nil
      dismissPairingViewController(viewController, role: "publishing", completion: completion)
    }

    /// Dismisses the subscribing pairing UI (PIN entry), if it is still showing, then calls
    /// `completion`. See `dismissAwarePublishingView(completion:)`.
    @MainActor
    @objc public func dismissAwareSubscribingView(completion: @escaping () -> Void) {
      let viewController = presentedSubscribingViewController
      presentedSubscribingViewController = nil
      dismissPairingViewController(viewController, role: "subscribing", completion: completion)
    }

    @MainActor
    private func findTopViewController(controller: UIViewController? = nil) -> UIViewController? {
      let controller =
        controller
        ?? UIApplication.shared.connectedScenes
        .compactMap { $0 as? UIWindowScene }
        .flatMap { $0.windows }
        .first { $0.isKeyWindow }?.rootViewController
      if let navigationController = controller as? UINavigationController {
        return findTopViewController(controller: navigationController.visibleViewController)
      }
      if let tabBarController = controller as? UITabBarController {
        if let selected = tabBarController.selectedViewController {
          return findTopViewController(controller: selected)
        }
      }
      if let presented = controller?.presentedViewController {
        return findTopViewController(controller: presented)
      }
      return controller
    }

    @available(iOS 26.0, *)
    @MainActor
    @objc public func showAwarePublishingViewAtTop(
      serviceName: String, completion: @escaping () -> Void
    ) {
      self.logger.info("start of showAwarePublishingViewAtTop")
      let service: WAPublishableService
      do {
        service = try WAPublishableService.named(serviceName)
      } catch {
        self.logger.error("showAwarePublishingViewAtTop: \(error)")
        completion()
        return
      }
      let paringVC = DDDevicePairingViewController(
        listenerProvider: .wifiAware(.connecting(to: service, from: .userSpecifiedDevices)),
        access: .default
      )

      let tracker = DismissalTrackerViewController(onDismiss: completion)
      paringVC.addChild(tracker)
      paringVC.view.addSubview(tracker.view)
      tracker.view.frame = .zero
      tracker.view.isHidden = true
      tracker.didMove(toParent: paringVC)

      guard let topVC = findTopViewController() else {
        self.logger.error("findTopViewController returned nil in showAwarePublishingViewAtTop")
        completion()
        return
      }
      topVC.present(paringVC, animated: true, completion: nil)
      presentedPublishingViewController = paringVC
    }

    @available(iOS 26.0, *)
    @MainActor
    @objc public func showAwareSubscribingViewAtTop(
      serviceName: String, completion: @escaping () -> Void
    ) {
      self.logger.info("start of showAwareSubscribingViewAtTop")
      let service: WASubscribableService
      do {
        service = try WASubscribableService.named(serviceName)
      } catch {
        self.logger.error("showAwareSubscribingViewAtTop: \(error)")
        completion()
        return
      }
      let subscriber: WASubscriberBrowser = .wifiAware(
        .connecting(to: .userSpecifiedDevices, from: service)
      )

      let descriptor = subscriber.makeDescriptor()
      let parameters = subscriber.configureParameters(NWParameters())

      guard
        let pickerVC = DDDevicePickerViewController(
          browseDescriptor: descriptor,
          parameters: parameters
        )
      else {
        self.logger.error("Failed to create DDDevicePickerViewController")
        completion()
        return
      }

      let tracker = DismissalTrackerViewController(onDismiss: completion)
      pickerVC.addChild(tracker)
      pickerVC.view.addSubview(tracker.view)
      tracker.view.frame = .zero
      tracker.view.isHidden = true
      tracker.didMove(toParent: pickerVC)

      guard let topVC = findTopViewController() else {
        self.logger.error("findTopViewController returned nil in showAwareSubscribingViewAtTop")
        completion()
        return
      }
      topVC.present(pickerVC, animated: true, completion: nil)
      presentedSubscribingViewController = pickerVC
    }
  #else
    @objc public func showAwarePublishingViewAtTop(
      serviceName: String, completion: @escaping () -> Void
    ) {
      self.logger.info("showAwarePublishingViewAtTop not supported on this platform")
      completion()
    }

    @objc public func showAwareSubscribingViewAtTop(
      serviceName: String, completion: @escaping () -> Void
    ) {
      self.logger.info("showAwareSubscribingViewAtTop not supported on this platform")
      completion()
    }

    @objc public func dismissAwarePublishingView(completion: @escaping () -> Void) {
      completion()
    }

    @objc public func dismissAwareSubscribingView(completion: @escaping () -> Void) {
      completion()
    }
  #endif

  @available(iOS 26.0, *)
  @objc public func getPairedDeviceCount() async -> NSInteger {
    return NSInteger(await logPairedDevices())
  }
}

@objc(GNCWiFiAwareSwiftWrapper)
public class GNCWiFiAwareSwiftWrapper: GNCWiFiAwareMedium {}

#if canImport(UIKit)
  @available(iOS 26.0, *)
  class DismissalTrackerViewController: UIViewController {
    let onDismiss: () -> Void
    private var hasDismissed = false

    init(onDismiss: @escaping () -> Void) {
      self.onDismiss = onDismiss
      super.init(nibName: nil, bundle: nil)
    }

    required init?(coder: NSCoder) {
      fatalError("init(coder:) has not been implemented")
    }

    override func viewDidDisappear(_ animated: Bool) {
      super.viewDidDisappear(animated)
      guard !hasDismissed else { return }
      hasDismissed = true
      // Wait 1.5s settling delay (matches Apple Sample / SimulationEngine restart delay) to allow
      // daemon & kernel to persist keys
      DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [self] in
        self.onDismiss()
      }
    }
  }
#endif
