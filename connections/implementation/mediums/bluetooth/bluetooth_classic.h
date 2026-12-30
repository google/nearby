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

#ifndef CORE_INTERNAL_MEDIUMS_BLUETOOTH_BLUETOOTH_CLASSIC_H_
#define CORE_INTERNAL_MEDIUMS_BLUETOOTH_BLUETOOTH_CLASSIC_H_

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_classic_interface.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/bluetooth_classic.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/multi_thread_executor.h"

namespace nearby::connections {

class BluetoothClassic : public BluetoothClassicInterface {
 public:
  using DiscoveredDeviceCallback = BluetoothClassicMedium::DiscoveryCallback;
  using ScanMode = BluetoothAdapter::ScanMode;

  // Callback that is invoked when a new connection is accepted.
  using AcceptedConnectionCallback = absl::AnyInvocable<void(
      const std::string& service_id, std::unique_ptr<EndpointChannel> channel)>;

  explicit BluetoothClassic(BluetoothRadio& radio);
  ~BluetoothClassic() override;

  // Returns true, if BT communications are supported by a platform.
  bool IsAvailable() const override ABSL_LOCKS_EXCLUDED(mutex_);

  // Sets custom device name, and then enables BT discoverable mode.
  // Returns true, if name and scan mode are successfully set, and false
  // otherwise.
  // Called by server.
  ErrorOr<bool> TurnOnDiscoverability(const std::string& device_name) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Disables BT discoverability, and restores scan mode and device name to
  // what they were before the call to TurnOnDiscoverability().
  // Returns false if no successful call TurnOnDiscoverability() was previously
  // made, otherwise returns true.
  // Called by server.
  bool TurnOffDiscoverability() override ABSL_LOCKS_EXCLUDED(mutex_);

  // Enables BT discovery for serviceId. If it is the first call to start
  // discovery, will enable BT discovery mode.
  // Returns true, if discovery enabled for serviceId, false otherwise.
  ErrorOr<bool> StartDiscovery(const std::string& serviceId,
                               DiscoveredDeviceCallback callback) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Disables BT discovery for serviceId.
  // if it is the last call to stop discovery, will disable BT discovery mode.
  bool StopDiscovery(const std::string& serviceId) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Stops BT discovery for all services.
  void StopAllDiscovery() override ABSL_LOCKS_EXCLUDED(mutex_);

  // Starts a worker thread, creates a BT server socket, associates it with a
  // service ID; in a worker thread repeatedly calls ServerSocket::Accept().
  // Any connected sockets returned from Accept() are passed to a callback.
  // Returns true, if server socket was successfully created, false otherwise.
  // Called by server.
  ErrorOr<bool> StartAcceptingConnections(const std::string& service_id,
                                          AcceptedConnectionCallback callback,
                                          bool for_upgrade) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Returns true, if object is currently running a Accept() loop.
  bool IsAcceptingConnections(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Closes server socket corresponding to a service ID. This automatically
  // terminates Accept() loop, if it were running.
  // Called by server.
  bool StopAcceptingConnections(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Returns true if this object owns a valid platform implementation.
  bool IsMediumValid() const override ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::MutexLock lock(mutex_);
    return medium_->IsValid();
  }

  // Returns true if this object has a valid BluetoothAdapter reference.
  bool IsAdapterValid() const override ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::MutexLock lock(mutex_);
    return adapter_.IsValid();
  }

  void SetLegacyBleAdvertisingCallbacks(
      StartLegacyBleAdvertisingCallback start_cb,
      StopLegacyBleAdvertisingCallback stop_cb) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  ErrorOr<location::nearby::proto::connections::Medium> StartPcpAdvertising(
      ClientProxy& client, const PcpAdvertisingParams& params,
      absl_nonnull IncomingConnectionCallback on_incoming) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  void StopPcpAdvertising(ClientProxy& client) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsListeningAllowed(
      const v3::ConnectionListeningOptions& options) const override {
    return options.enable_bluetooth_listening;
  }

  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
  StartPcpListening(ClientProxy& client, const PcpListeningParams& params,
                    absl_nonnull IncomingConnectionCallback on_incoming)
      override ABSL_LOCKS_EXCLUDED(mutex_);

  void StopPcpListening(ClientProxy& client) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  ConnectResult ConnectToEndpoint(ClientProxy& client,
                                  DiscoveredEndpoint& endpoint) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Establishes connection to BT service with internal retry for maximum
  // attempts of kConnectAttemptsLimit.
  // Blocks until connection is established, or server-side is terminated.
  // Returns socket instance. On success, BluetoothSocket.IsValid() return true.
  // Called by client.
  ErrorOr<std::unique_ptr<EndpointChannel>> Connect(
      BluetoothDevice& bluetooth_device, const std::string& service_id,
      const std::string& local_service_id, const std::string& channel_name,
      CancellationFlag* cancellation_flag) override ABSL_LOCKS_EXCLUDED(mutex_);

  MacAddress GetAddress() const override ABSL_LOCKS_EXCLUDED(mutex_);

  BluetoothDevice GetRemoteDevice(MacAddress mac_address) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsDiscovering(const std::string& serviceId) const override
      ABSL_LOCKS_EXCLUDED(mutex_);

  std::unique_ptr<BwuHandler> CreateBwuHandler(
      BwuHandler::IncomingConnectionCallback incoming_connection_callback)
      override;

 protected:
  // Use for unit tests only to inject a BluetoothClassicMedium.
  BluetoothClassic(BluetoothRadio& radio,
                   std::unique_ptr<BluetoothClassicMedium> medium);

  // Used in unit tests to determine how many calls to `AttemptToConnect`
  // occured during a call to `Connect`, per service id.
  std::map<std::string, int> service_id_to_connect_attempts_count_map_;

 private:
  struct ScanInfo {
    bool valid = false;
  };

  static constexpr int kMaxConcurrentAcceptLoops = 5;

  static constexpr int kConnectAttemptsLimit = 3;

  // Constructs UUID object from arbitrary string, using MD5 hash, and then
  // converts UUID to a readable UUID string and returns it.
  static std::string GenerateUuidFromString(const std::string& data);

  // Same as IsAvailable(), but must be called with mutex_ held.
  bool IsAvailableLocked() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Same as IsAcceptingConnections(), but must be called with mutex_ held.
  bool IsAcceptingConnectionsLocked(const std::string& service_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Returns true, if discoverability is enabled with TurnOnDiscoverability().
  bool IsDiscoverable() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Assigns a different name to BT adapter.
  // Returns true if successful. Stores original device name.
  bool ModifyDeviceName(const std::string& device_name)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Changes current scan mode. This is an implementation of
  // Turn<On/Off>Discoverability() method. Stores original scan mode.
  bool ModifyScanMode(ScanMode scan_mode) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Restores original device name (the one before the very first call to
  // ModifyDeviceName()). Returns true if successful.
  bool RestoreScanMode() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Restores original device scan mode (the one before the very first call to
  // ModifyScanMode()). Returns true if successful.
  bool RestoreDeviceName() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Returns true if device is currently in discovery mode.
  bool IsDiscoveringLocked(const std::string& serviceId) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  // Establishes connection to BT service that was might be started on another
  // device with StartAcceptingConnections() using the same service_id.
  // Blocks until connection is established, or server-side is terminated.
  // Returns socket instance. On success, BluetoothSocket.IsValid() return true.
  // Called by client.
  ErrorOr<BluetoothSocket> AttemptToConnect(
      BluetoothDevice& bluetooth_device, const std::string& service_id,
      CancellationFlag* cancellation_flag);

  // Accesses to discovery callbacks.
  bool HasDiscoveryCallbacks() const
      ABSL_LOCKS_EXCLUDED(discovery_callbacks_mutex_);
  void RemoveDiscoveryCallback(const std::string& service_id)
      ABSL_LOCKS_EXCLUDED(discovery_callbacks_mutex_);
  void AddDiscoveryCallback(const std::string& service_id,
                            DiscoveredDeviceCallback callback)
      ABSL_LOCKS_EXCLUDED(discovery_callbacks_mutex_);
  void RemoveAllDiscoveryCallbacks()
      ABSL_LOCKS_EXCLUDED(discovery_callbacks_mutex_);

  mutable absl::Mutex mutex_;
  BluetoothRadio& radio_;
  BluetoothAdapter& adapter_ ABSL_GUARDED_BY(mutex_);
  std::unique_ptr<BluetoothClassicMedium> medium_ ABSL_GUARDED_BY(mutex_);

  // A bundle of state required to do a Bluetooth Classic scan. When non-null,
  // we are currently performing a Bluetooth scan.
  ScanInfo scan_info_ ABSL_GUARDED_BY(mutex_);

  // The original scan mode (that controls visibility to scanners) of the device
  // before we modified it. Restored when we stop advertising.
  ScanMode original_scan_mode_ ABSL_GUARDED_BY(mutex_) = ScanMode::kUnknown;

  // The original Bluetooth device name, before we modified it. If non-empty, we
  // are currently Bluetooth discoverable. Restored when we stop advertising.
  std::string original_device_name_ ABSL_GUARDED_BY(mutex_);

  // A thread pool dedicated to running all the accept loops from
  // StartAcceptingConnections().
  MultiThreadExecutor accept_loops_runner_{kMaxConcurrentAcceptLoops};

  // A map of service ID -> ServerSocket. If map is non-empty, we
  // are currently listening for incoming connections.
  // BluetoothServerSocket instances are used from accept_loops_runner_,
  // and thus require pointer stability.
  absl::flat_hash_map<std::string, BluetoothServerSocket> server_sockets_
      ABSL_GUARDED_BY(mutex_);

  // A map of service ID to discovery callback.
  mutable absl::Mutex discovery_callbacks_mutex_;
  absl::flat_hash_map<std::string, DiscoveredDeviceCallback>
      discovery_callbacks_ ABSL_GUARDED_BY(discovery_callbacks_mutex_);

  std::int64_t advertiser_client_id_ ABSL_GUARDED_BY(mutex_) = 0;
  std::shared_ptr<const StartLegacyBleAdvertisingCallback>
      start_legacy_ble_advertising_cb_ ABSL_GUARDED_BY(mutex_);
  std::shared_ptr<const StopLegacyBleAdvertisingCallback>
      stop_legacy_ble_advertising_cb_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace nearby::connections

#endif  // CORE_INTERNAL_MEDIUMS_BLUETOOTH_BLUETOOTH_CLASSIC_H_
