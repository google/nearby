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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_WEAVE_CONNECTION_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_WEAVE_CONNECTION_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/implementation/windows/ble_socket.h"
#include "internal/platform/implementation/windows/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/single_thread_executor.h"
#include "internal/platform/implementation/windows/utils.h"
#include "internal/platform/uuid.h"
#include "internal/weave/connection.h"
#include "winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h"
#include "winrt/Windows.Devices.Bluetooth.h"
#include "winrt/Windows.Foundation.Collections.h"
#include "winrt/Windows.Foundation.h"
#include "winrt/base.h"

namespace nearby {
namespace windows {

// Copresence / Weave BLE GATT Service UUID:
// 0000FEF3-0000-1000-8000-00805F9B34FB
inline constexpr Uuid kWeaveServiceUuid(0x0000FEF300001000ULL,
                                        0x800000805F9B34FBULL);

// Weave BLE GATT Client -> Server characteristic UUID (Write):
// 00000100-0004-1000-8000-001A11000101
inline constexpr Uuid kWeaveClientToServerCharacteristicUuid(
    0x0000010000041000ULL, 0x8000001A11000101ULL);

// Weave BLE GATT Server -> Client characteristic UUID (Indicate):
// 00000100-0004-1000-8000-001A11000102
inline constexpr Uuid kWeaveServerToClientCharacteristicUuid(
    0x0000010000041000ULL, 0x8000001A11000102ULL);

inline constexpr int kWeaveAttHeaderSize = 3;
inline constexpr int kWeaveMinPacketSize = 20;
inline constexpr int kWeaveMaxPacketSize = 512;

// Clamps a BLE GATT payload size into the supported Weave packet size range.
int ClampWeavePacketSize(int payload_size);

struct WeaveGattCharacteristics {
  ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
      GattLocalCharacteristic tx = nullptr;
  ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
      GattLocalCharacteristic rx = nullptr;
};

// Creates the Weave TX and RX characteristics on `provider`. Returns
// std::nullopt on failure or exception.
std::optional<WeaveGattCharacteristics> CreateWeaveCharacteristicsOnProvider(
    const ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
        GattServiceProvider& provider);

// WinRT BLE GATT client-side weave::Connection.
// Connects to a remote peer's 0xFEF3 Weave service, negotiates ATT MTU via
// GattSession, subscribes to RX indications, and writes packets to TX.
class WinRtWeaveClientConnection : public weave::Connection {
 public:
  // Opens a GATT connection to `bluetooth_address`, discovers the Weave
  // service and TX/RX characteristics, queries the negotiated MTU, and
  // subscribes for RX indications. `cancellation_flag` is optional (may be
  // null) and is only observed for the duration of `Open()`. Returns nullptr on
  // failure or cancellation.
  static absl_nullable std::unique_ptr<WinRtWeaveClientConnection> Open(
      uint64_t bluetooth_address,
      CancellationFlag* absl_nullable cancellation_flag);

  ~WinRtWeaveClientConnection() override;

  WinRtWeaveClientConnection(const WinRtWeaveClientConnection&) = delete;
  WinRtWeaveClientConnection& operator=(const WinRtWeaveClientConnection&) =
      delete;

  void Initialize(weave::ConnectionCallback callback) override;
  int GetMaxPacketSize() const override;
  void Transmit(std::string packet) override;
  void Close() override;

 private:
  class State;
  explicit WinRtWeaveClientConnection(std::shared_ptr<State> state);

  std::shared_ptr<State> state_;
};

// Hosts the server side of Weave-over-GATT on Windows.
//
// Can run either with its own standalone 0xFEF3 GattServiceProvider (e.g.,
// during fast advertising when no BleGattServer is active) or attached to the
// Weave TX/RX characteristics of a shared BleGattServer (during regular GATT
// advertising).
class BleWeaveServer : public std::enable_shared_from_this<BleWeaveServer> {
 public:
  using SocketAcceptedCallback =
      absl::AnyInvocable<void(std::unique_ptr<BleSocket>)>;

  // Creates a BleWeaveServer for `service_id`. `adapter` is retained beyond
  // `Create()` and must outlive the returned server when non-null; if null,
  // `StartStandalone()` returns false.
  static std::shared_ptr<BleWeaveServer> Create(
      BluetoothAdapter* absl_nullable adapter, std::string service_id,
      SocketAcceptedCallback on_socket_accepted);

  ~BleWeaveServer();

  BleWeaveServer(const BleWeaveServer&) = delete;
  BleWeaveServer& operator=(const BleWeaveServer&) = delete;

  // Starts a standalone 0xFEF3 GattServiceProvider hosting the Weave TX/RX
  // characteristics. Returns false if BLE peripheral role is unavailable or
  // service creation fails.
  bool StartStandalone() ABSL_LOCKS_EXCLUDED(mutex_);

  // Suspends the standalone provider so BleGattServer can host 0xFEF3 with
  // both advertisement characteristics and Weave TX/RX characteristics.
  void SuspendStandalone() ABSL_LOCKS_EXCLUDED(mutex_);

  // Restarts the standalone provider if the Weave server is still active and
  // no external characteristics are attached.
  void ResumeStandaloneIfActive() ABSL_LOCKS_EXCLUDED(mutex_);

  // Attaches Weave TX/RX event handlers to characteristics owned by a shared
  // BleGattServer. Returns true if event subscriptions succeeded.
  bool AttachExternalCharacteristics(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic tx_characteristic,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic rx_characteristic) ABSL_LOCKS_EXCLUDED(mutex_);

  // Detaches Weave event handlers from a shared BleGattServer.
  void DetachExternalCharacteristics() ABSL_LOCKS_EXCLUDED(mutex_);

  // Stops the Weave server, tears down any standalone provider, and disconnects
  // all active server sessions.
  void Stop() ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsActive() const ABSL_LOCKS_EXCLUDED(mutex_);

 private:
  class ServerConnectionState;
  class WinRtWeaveServerConnection;

  struct SessionEntry {
    std::weak_ptr<ServerConnectionState> connection_state;
    // Holds the BleSocket until the Weave handshake completes and the socket
    // is handed off via `on_socket_accepted_`.
    std::unique_ptr<BleSocket> pending_socket;
  };

  BleWeaveServer(BluetoothAdapter* absl_nullable adapter,
                 std::string service_id,
                 SocketAcceptedCallback on_socket_accepted);

  void AttachCharacteristicsLocked(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic tx_characteristic,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic rx_characteristic)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  struct DetachedRevokers {
    std::unique_ptr<SafeAutoRevoker<
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic::WriteRequested_revoker>>
        tx_write_revoker;
    std::unique_ptr<SafeAutoRevoker<
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic::SubscribedClientsChanged_revoker>>
        rx_subscribed_revoker;
  };
  DetachedRevokers DetachCharacteristicsLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  void HandleWriteRequested(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic const& sender,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattWriteRequestedEventArgs args) ABSL_LOCKS_EXCLUDED(mutex_);

  void HandleSubscribedClientsChanged(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic const& sender) ABSL_LOCKS_EXCLUDED(mutex_);

  void OnSessionConnected(absl::string_view device_id)
      ABSL_LOCKS_EXCLUDED(mutex_);
  void OnSessionClosed(absl::string_view device_id,
                       ServerConnectionState* state_ptr)
      ABSL_LOCKS_EXCLUDED(mutex_);

  BluetoothAdapter* const absl_nullable adapter_;
  const std::string service_id_;

  // Dedicated executor for handing off accepted sockets and tearing down
  // rejected/aborted pending sockets off `weave::BaseSocket`'s executor thread.
  SingleThreadExecutor handoff_executor_;

  mutable absl::Mutex mutex_;
  std::shared_ptr<SocketAcceptedCallback> on_socket_accepted_
      ABSL_GUARDED_BY(mutex_);
  bool active_ ABSL_GUARDED_BY(mutex_) = true;
  bool handoff_shutdown_ ABSL_GUARDED_BY(mutex_) = false;
  bool using_external_characteristics_ ABSL_GUARDED_BY(mutex_) = false;
  uint64_t subscribed_clients_generation_ ABSL_GUARDED_BY(mutex_) = 0;

  ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
      GattServiceProvider standalone_provider_ ABSL_GUARDED_BY(mutex_) =
          nullptr;
  ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
      GattLocalCharacteristic tx_characteristic_ ABSL_GUARDED_BY(mutex_) =
          nullptr;
  ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
      GattLocalCharacteristic rx_characteristic_ ABSL_GUARDED_BY(mutex_) =
          nullptr;

  std::unique_ptr<SafeAutoRevoker<
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic::WriteRequested_revoker>>
      tx_write_revoker_ ABSL_GUARDED_BY(mutex_);
  std::unique_ptr<SafeAutoRevoker<
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic::SubscribedClientsChanged_revoker>>
      rx_subscribed_revoker_ ABSL_GUARDED_BY(mutex_);

  absl::flat_hash_map<
      std::string,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattSubscribedClient>
      subscribed_clients_ ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_set<std::string> creating_sessions_ ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_map<std::string, SessionEntry> sessions_
      ABSL_GUARDED_BY(mutex_);
  std::vector<std::unique_ptr<BleSocket>> orphaned_sockets_
      ABSL_GUARDED_BY(mutex_);
};

}  // namespace windows
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_WEAVE_CONNECTION_H_
