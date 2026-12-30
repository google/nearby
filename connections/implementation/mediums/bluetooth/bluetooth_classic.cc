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

#include "connections/implementation/mediums/bluetooth/bluetooth_classic.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "absl/base/nullability.h"
#include "absl/strings/escaping.h"
#include "absl/synchronization/mutex.h"
#include "connections/implementation/bluetooth_device_name.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_bwu_handler.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_classic_interface.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_endpoint_channel.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/status.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/bluetooth_classic.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/os_name.h"
#include "internal/platform/uuid.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

namespace {
using location::nearby::proto::connections::OperationResultCode;

std::string ScanModeToString(BluetoothAdapter::ScanMode mode) {
  switch (mode) {
    case BluetoothAdapter::ScanMode::kUnknown:
      return "Unknown";
    case BluetoothAdapter::ScanMode::kNone:
      return "None";
    case BluetoothAdapter::ScanMode::kConnectable:
      return "Connectable";
    case BluetoothAdapter::ScanMode::kConnectableDiscoverable:
      return "ConnectableDiscoverable";
  }
}
}  // namespace

BluetoothClassic::BluetoothClassic(BluetoothRadio& radio)
    : BluetoothClassic(radio, std::make_unique<BluetoothClassicMedium>(
                                  radio.GetBluetoothAdapter())) {}

BluetoothClassic::BluetoothClassic(
    BluetoothRadio& radio, std::unique_ptr<BluetoothClassicMedium> medium)
    : radio_(radio),
      adapter_(radio_.GetBluetoothAdapter()),
      medium_(std::move(medium)) {}

BluetoothClassic::~BluetoothClassic() {
  // Destructor is not taking locks, but methods it is calling are.
  StopAllDiscovery();
  while (!server_sockets_.empty()) {
    StopAcceptingConnections(server_sockets_.begin()->first);
  }
  TurnOffDiscoverability();

  // All the AcceptLoopRunnable objects in here should already have gotten an
  // opportunity to shut themselves down cleanly in the calls to
  // StopAcceptingConnections() above.
  accept_loops_runner_.Shutdown();
}

bool BluetoothClassic::IsAvailable() const {
  absl::MutexLock lock(mutex_);

  return IsAvailableLocked();
}

bool BluetoothClassic::IsAvailableLocked() const {
  return medium_->IsValid() && adapter_.IsValid() && adapter_.IsEnabled();
}

ErrorOr<bool> BluetoothClassic::TurnOnDiscoverability(
    const std::string& device_name) {
  LOG(INFO) << "Turning on BT discoverability with device_name=" << device_name;
  absl::MutexLock lock(mutex_);

  if (device_name.empty()) {
    LOG(INFO) << "Refusing to turn on BT discoverability. Empty device name.";
    return {Error(
        OperationResultCode::NEARBY_BLUETOOTH_ADVERTISE_TO_BYTES_FAILURE)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't turn on BT discoverability. BT is off.";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't turn on BT discoverability. BT is not available.";
    return {
        Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE)};
  }

  if (IsDiscoverable()) {
    LOG(INFO) << "Refusing to turn on BT discoverability; new name='"
              << device_name << "'; current name='" << adapter_.GetName()
              << "'";
    return {Error(OperationResultCode::CONNECTIVITY_BLUETOOTH_SCAN_FAILURE)};
  }

  if (!ModifyDeviceName(device_name)) {
    LOG(INFO) << "Failed to turn on BT discoverability; failed to set name to "
              << device_name;
    return {Error(OperationResultCode::
                      MISCELLEANEOUS_BLUETOOTH_CHANGE_DEVICE_NAME_FAILURE)};
  }

  if (!ModifyScanMode(ScanMode::kConnectableDiscoverable)) {
    LOG(INFO) << "Failed to turn on BT discoverability; failed to set "
                 "scan_mode to "
              << ScanModeToString(ScanMode::kConnectableDiscoverable);

    // Don't forget to perform this rollback of the partial state changes we've
    // made til now.
    RestoreDeviceName();
    return {Error(
        OperationResultCode::CONNECTIVITY_BLUETOOTH_CHANGE_SCAN_MODE_FAILURE)};
  }

  LOG(INFO) << "Turned on BT discoverability with device_name=" << device_name;
  return {true};
}

bool BluetoothClassic::TurnOffDiscoverability() {
  LOG(INFO) << "Turning off Bluetooth discoverability.";
  absl::MutexLock lock(mutex_);

  if (!IsDiscoverable()) {
    LOG(INFO) << "Can't turn off BT discoverability; it is already off";
    return false;
  }

  RestoreScanMode();
  RestoreDeviceName();

  LOG(INFO) << "Turned Bluetooth discoverability off.";
  return true;
}

bool BluetoothClassic::IsDiscoverable() const {
  return (!original_device_name_.empty() &&
          (adapter_.GetScanMode() == ScanMode::kConnectableDiscoverable));
}

bool BluetoothClassic::ModifyDeviceName(const std::string& device_name) {
  if (original_device_name_.empty()) {
    original_device_name_ = adapter_.GetName();
  }
  return adapter_.SetName(device_name,
                          /* persist= */ false);
}

bool BluetoothClassic::ModifyScanMode(ScanMode scan_mode) {
  if (original_scan_mode_ == ScanMode::kUnknown) {
    original_scan_mode_ = adapter_.GetScanMode();
  }

  if (!adapter_.SetScanMode(scan_mode)) {
    original_scan_mode_ = ScanMode::kUnknown;
    return false;
  }

  return true;
}

bool BluetoothClassic::RestoreScanMode() {
  if (original_scan_mode_ == ScanMode::kUnknown ||
      !adapter_.SetScanMode(original_scan_mode_)) {
    LOG(INFO) << "Failed to restore original Bluetooth scan mode to "
              << ScanModeToString(original_scan_mode_);
    return false;
  }

  // Regardless of whether or not we could actually restore the Bluetooth scan
  // mode, reset our relevant state.
  original_scan_mode_ = ScanMode::kUnknown;
  return true;
}

bool BluetoothClassic::RestoreDeviceName() {
  if (original_device_name_.empty() || !adapter_.SetName(original_device_name_,
                                                         /* persis= */ true)) {
    LOG(INFO) << "Failed to restore original Bluetooth device name to "
              << original_device_name_;
    return false;
  }
  original_device_name_.clear();
  return true;
}

ErrorOr<bool> BluetoothClassic::StartDiscovery(
    const std::string& serviceId, DiscoveredDeviceCallback callback) {
  absl::MutexLock lock(mutex_);

  if (serviceId.empty()) {
    LOG(INFO) << "Refusing to start discovery; service ID is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't discover BT devices because BT isn't enabled.";
    return {Error(OperationResultCode::DEVICE_STATE_RADIO_ENABLING_FAILURE)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't discover BT devices because BT isn't available.";
    return {
        Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE)};
  }

  if (IsDiscoveringLocked(serviceId)) {
    LOG(INFO) << "Refusing to start discovery of BT devices because another "
                 "discovery is already in-progress for service_id="
              << serviceId;
    return {Error(OperationResultCode::CLIENT_BLUETOOTH_DUPLICATE_DISCOVERING)};
  }

  if (!HasDiscoveryCallbacks()) {
    BluetoothClassicMedium::DiscoveryCallback medium_callback{
        .device_discovered_cb =
            [this](BluetoothDevice& device) {
              absl::MutexLock lock(discovery_callbacks_mutex_);
              for (auto& [service_id, callback] : discovery_callbacks_) {
                if (callback.device_discovered_cb) {
                  callback.device_discovered_cb(device);
                }
              }
            },
        .device_name_changed_cb =
            [this](BluetoothDevice& device) {
              absl::MutexLock lock(discovery_callbacks_mutex_);
              for (auto& [service_id, callback] : discovery_callbacks_) {
                if (callback.device_name_changed_cb) {
                  callback.device_name_changed_cb(device);
                }
              }
            },
        .device_lost_cb =
            [this](BluetoothDevice& device) {
              absl::MutexLock lock(discovery_callbacks_mutex_);
              for (auto& [service_id, callback] : discovery_callbacks_) {
                if (callback.device_lost_cb) {
                  callback.device_lost_cb(device);
                }
              }
            }};

    AddDiscoveryCallback(serviceId, std::move(callback));

    if (!medium_->StartDiscovery(std::move(medium_callback))) {
      LOG(INFO) << "Failed to start discovery of BT devices.";
      RemoveDiscoveryCallback(serviceId);
      return {Error(OperationResultCode::CONNECTIVITY_BLUETOOTH_SCAN_FAILURE)};
    }
  }

  // Mark the fact that we're currently performing a Bluetooth scan.
  scan_info_.valid = true;

  return {true};
}

bool BluetoothClassic::StopDiscovery(const std::string& serviceId) {
  absl::MutexLock lock(mutex_);

  if (!IsDiscoveringLocked(serviceId)) {
    LOG(INFO) << "Can't stop discovery of BT devices because it never started.";
    return false;
  }

  RemoveDiscoveryCallback(serviceId);

  if (!HasDiscoveryCallbacks()) {
    if (!medium_->StopDiscovery()) {
      LOG(INFO) << "Failed to stop discovery of Bluetooth devices.";
      return false;
    }

    scan_info_.valid = false;
  }
  return true;
}

bool BluetoothClassic::IsDiscoveringLocked(const std::string& serviceId) const {
  absl::MutexLock lock(discovery_callbacks_mutex_);
  return scan_info_.valid && discovery_callbacks_.contains(serviceId);
}

void BluetoothClassic::StopAllDiscovery() {
  absl::MutexLock lock(mutex_);
  if (!medium_->StopDiscovery()) {
    LOG(INFO) << "Failed to stop discovery of Bluetooth devices.";
  }

  RemoveAllDiscoveryCallbacks();
  scan_info_.valid = false;
}

ErrorOr<bool> BluetoothClassic::StartAcceptingConnections(
    const std::string& service_id, AcceptedConnectionCallback callback,
    bool for_upgrade) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO)
        << "Refusing to start accepting BT connections; service ID is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't create BT server socket [service=" << service_id
              << "]; BT is disabled.";
    return {Error(OperationResultCode::DEVICE_STATE_RADIO_ENABLING_FAILURE)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting BT connections [service=" << service_id
              << "]; BT not available.";
    return {
        Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE)};
  }

  if (IsAcceptingConnectionsLocked(service_id)) {
    LOG(INFO) << "Refusing to start accepting BT connections [service="
              << service_id
              << "]; BT server is already in-progress with the same name.";
    return {Error(
        OperationResultCode::CLIENT_DUPLICATE_ACCEPTING_BT_CONNECTION_REQUEST)};
  }

  BluetoothServerSocket socket =
      medium_->ListenForService(service_id, GenerateUuidFromString(service_id));
  if (!socket.IsValid()) {
    LOG(INFO) << "Failed to start accepting Bluetooth connections for "
              << service_id;
    return {Error(
        OperationResultCode::CONNECTIVITY_BT_SERVER_SOCKET_CREATION_FAILURE)};
  }

  // Mark the fact that there's an in-progress Bluetooth server accepting
  // connections.
  auto owned_socket =
      server_sockets_.emplace(service_id, std::move(socket)).first->second;

  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until StopAcceptingConnections()
  // is invoked.
  accept_loops_runner_.Execute(
      "bt-accept",
      [callback = std::move(callback), server_socket = std::move(owned_socket),
       service_id, for_upgrade]() mutable {
        while (true) {
          BluetoothSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            LOG(INFO) << "Failed to accept connection for " << service_id;
            server_socket.Close();
            break;
          }
          LOG(INFO) << "Accepted connection for " << service_id;
          bool callback_called = false;
          if (callback && !callback_called) {
            LOG(INFO) << "Call back triggered for physical socket.";
            callback(
                service_id,
                std::make_unique<BluetoothEndpointChannel>(
                    service_id,
                    for_upgrade ? service_id
                                : client_socket.GetRemoteDevice().GetName(),
                    std::move(client_socket)));
          }
        }
      });

  return {true};
}

bool BluetoothClassic::IsAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  return IsAcceptingConnectionsLocked(service_id);
}

bool BluetoothClassic::IsAcceptingConnectionsLocked(
    const std::string& service_id) {
  return server_sockets_.find(service_id) != server_sockets_.end();
}

bool BluetoothClassic::StopAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO) << "Unable to stop accepting BT connections because the "
                 "service_id is empty.";
    return false;
  }

  const auto& it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    LOG(INFO) << "Can't stop accepting BT connections for " << service_id
              << " because it was never started.";
    return false;
  }

  // Closing the BluetoothServerSocket will kick off the suicide of the thread
  // in accept_loops_thread_pool_ that blocks on
  // BluetoothServerSocket.accept(). That may take some time to complete, but
  // there's no particular reason to wait around for it.
  auto item = server_sockets_.extract(it);

  // Store a handle to the BluetoothServerSocket, so we can use it after
  // removing the entry from server_sockets_; making it scoped
  // is a bonus that takes care of deallocation before we leave this method.
  BluetoothServerSocket& listening_socket = item.mapped();

  // Regardless of whether or not we fail to close the existing
  // BluetoothServerSocket, remove it from server_sockets_ so that it
  // frees up this service for another round.

  // Finally, close the BluetoothServerSocket.
  if (!listening_socket.Close().Ok()) {
    LOG(INFO) << "Failed to close BT server socket for " << service_id;
    return false;
  }

  return true;
}

void BluetoothClassic::SetLegacyBleAdvertisingCallbacks(
    StartLegacyBleAdvertisingCallback start_cb,
    StopLegacyBleAdvertisingCallback stop_cb) {
  absl::MutexLock lock(mutex_);
  start_legacy_ble_advertising_cb_ =
      start_cb ? std::make_shared<const StartLegacyBleAdvertisingCallback>(
                     std::move(start_cb))
               : nullptr;
  stop_legacy_ble_advertising_cb_ =
      stop_cb ? std::make_shared<const StopLegacyBleAdvertisingCallback>(
                    std::move(stop_cb))
              : nullptr;
}

ErrorOr<location::nearby::proto::connections::Medium>
BluetoothClassic::StartPcpAdvertising(
    ClientProxy& client, const PcpAdvertisingParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  LOG(INFO) << "BluetoothClassic::StartPcpAdvertising: service="
            << params.service_id << ": start";
  if (!IsAcceptingConnections(params.service_id)) {
    ErrorOr<bool> error = true;
    // TODO(b/380411884): Remove this check since we shouldn't enable radio by
    // NC.
    bool radio_enabled = radio_.Enable();
    if (!radio_enabled) {
      error = {Error(OperationResultCode::DEVICE_STATE_RADIO_ENABLING_FAILURE)};
    } else {
      ErrorOr<bool> accept_result = StartAcceptingConnections(
          params.service_id,
          [client_ptr = &client, device_type = params.device_type,
           on_incoming = std::move(on_incoming)](
              const std::string& service_id,
              std::unique_ptr<EndpointChannel> channel) mutable {
            ByteArray remote_device_info{channel->GetName()};
            on_incoming(client_ptr, std::move(remote_device_info),
                        std::move(channel),
                        location::nearby::proto::connections::Medium::BLUETOOTH,
                        device_type);
          },
          /*for_upgrade=*/false);
      if (accept_result.has_error()) {
        error = {Error(accept_result.error().operation_result_code().value())};
      }
    }
    if (error.has_error()) {
      LOG(WARNING) << "In BluetoothClassic::StartPcpAdvertising("
                   << absl::BytesToHexString(
                          params.local_endpoint_info.AsStringView())
                   << "), client=" << client.GetClientId()
                   << " failed to start listening for incoming Bluetooth "
                      "connections to service_id="
                   << params.service_id;
      return {Error(error.error().operation_result_code().value())};
    }
    LOG(INFO) << "In BluetoothClassic::StartPcpAdvertising("
              << absl::BytesToHexString(
                     params.local_endpoint_info.AsStringView())
              << "), client=" << client.GetClientId()
              << " started listening for incoming Bluetooth connections to "
                 "service_id="
              << params.service_id;
  }

  const ByteArray service_id_hash = Utils::Sha256Hash(
      params.service_id, BluetoothDeviceName::kServiceIdHashLength);
  std::string device_name(BluetoothDeviceName(
      BluetoothDeviceName::Version::kV1, params.pcp, params.local_endpoint_id,
      service_id_hash, params.local_endpoint_info, ByteArray{},
      params.web_rtc_state));
  if (device_name.empty()) {
    LOG(WARNING) << "In BluetoothClassic::StartPcpAdvertising("
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "), client=" << client.GetClientId()
                 << " failed to generate BluetoothDeviceName {version="
                 << static_cast<int>(BluetoothDeviceName::Version::kV1)
                 << ", pcp=" << static_cast<int>(params.pcp)
                 << ", endpoint_id=" << params.local_endpoint_id
                 << ", service_id_hash="
                 << absl::BytesToHexString(service_id_hash.AsStringView())
                 << ", endpoint_info="
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "}.";
    StopAcceptingConnections(params.service_id);
    return {Error(
        OperationResultCode::NEARBY_BLUETOOTH_ADVERTISE_TO_BYTES_FAILURE)};
  }
  LOG(INFO) << "In BluetoothClassic::StartPcpAdvertising("
            << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
            << "), client=" << client.GetClientId()
            << " generated BluetoothDeviceName " << device_name
            << " with service_id=" << params.service_id;

  ErrorOr<bool> bluetooth_result = TurnOnDiscoverability(device_name);
  if (bluetooth_result.has_error()) {
    LOG(INFO) << "In BluetoothClassic::StartPcpAdvertising("
              << absl::BytesToHexString(
                     params.local_endpoint_info.AsStringView())
              << "), client=" << client.GetClientId()
              << " couldn't start Bluetooth advertising with "
                 "BluetoothDeviceName "
              << device_name;
    StopAcceptingConnections(params.service_id);
    return {Error(bluetooth_result.error().operation_result_code().value())};
  }
  LOG(INFO) << "In BluetoothClassic::StartPcpAdvertising("
            << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
            << "), client=" << client.GetClientId()
            << " started Bluetooth advertising with BluetoothDeviceName "
            << device_name;

  if (api::ImplementationPlatform::GetCurrentOS() == api::OSName::kChromeOS ||
      api::ImplementationPlatform::GetCurrentOS() == api::OSName::kLinux) {
    std::shared_ptr<const StartLegacyBleAdvertisingCallback> start_cb;
    {
      absl::MutexLock lock(mutex_);
      start_cb = start_legacy_ble_advertising_cb_;
    }
    if (start_cb &&
        !(*start_cb)(
            params.service_id, params.local_endpoint_id,
            params.advertising_options.fast_advertisement_service_uuid)) {
      LOG(WARNING) << "BluetoothClassic::StartPcpAdvertising: "
                      "BLE legacy failed, revert BTC";
      TurnOffDiscoverability();
      StopAcceptingConnections(params.service_id);
      return {location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM};
    }
  }

  {
    absl::MutexLock lock(mutex_);
    advertiser_client_id_ = client.GetClientId();
  }
  return {location::nearby::proto::connections::Medium::BLUETOOTH};
}

void BluetoothClassic::StopPcpAdvertising(ClientProxy& client) {
  bool should_turn_off = false;
  std::int64_t current_advertiser_id = 0;
  {
    absl::MutexLock lock(mutex_);
    current_advertiser_id = advertiser_client_id_;
    if (client.GetClientId() == advertiser_client_id_) {
      should_turn_off = true;
      advertiser_client_id_ = 0;
    }
  }
  if (should_turn_off) {
    TurnOffDiscoverability();
    if (api::ImplementationPlatform::GetCurrentOS() == api::OSName::kChromeOS ||
        api::ImplementationPlatform::GetCurrentOS() == api::OSName::kLinux) {
      std::shared_ptr<const StopLegacyBleAdvertisingCallback> stop_cb;
      {
        absl::MutexLock lock(mutex_);
        stop_cb = stop_legacy_ble_advertising_cb_;
      }
      if (stop_cb) {
        (*stop_cb)(client.GetAdvertisingServiceId());
      }
    }
  } else {
    LOG(INFO) << "Skipped BT TurnOffDiscoverability for client="
              << client.GetClientId()
              << ", client that turned on discoverability is "
              << current_advertiser_id;
  }
  StopAcceptingConnections(client.GetAdvertisingServiceId());
}

std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
BluetoothClassic::StartPcpListening(
    ClientProxy& client, const PcpListeningParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  if (IsAcceptingConnections(params.service_id)) {
    return std::nullopt;
  }
  ErrorOr<bool> bluetooth_result = StartAcceptingConnections(
      params.service_id,
      [client_ptr = &client,
       device_type = params.options.listening_endpoint_type,
       on_incoming = std::move(on_incoming)](
          const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {
        ByteArray remote_device_info{channel->GetName()};
        on_incoming(client_ptr, std::move(remote_device_info),
                    std::move(channel),
                    location::nearby::proto::connections::Medium::BLUETOOTH,
                    device_type);
      },
      /*for_upgrade=*/false);
  if (bluetooth_result.has_error()) {
    LOG(WARNING)
        << "Failed to start listening for incoming connections on Bluetooth";
    return ErrorOr<location::nearby::proto::connections::Medium>{
        Error(bluetooth_result.error().operation_result_code().value_or(
            OperationResultCode::DETAIL_UNKNOWN))};
  }
  return ErrorOr<location::nearby::proto::connections::Medium>{
      location::nearby::proto::connections::Medium::BLUETOOTH};
}

void BluetoothClassic::StopPcpListening(ClientProxy& client) {
  const std::string service_id =
      client.GetListeningForIncomingConnectionsServiceId();
  if (IsAcceptingConnections(service_id)) {
    if (!StopAcceptingConnections(service_id)) {
      LOG(WARNING)
          << "Unable to stop bluetooth medium from accepting connections.";
    }
  }
}

ConnectResult BluetoothClassic::ConnectToEndpoint(
    ClientProxy& client, DiscoveredEndpoint& endpoint) {
  auto* bluetooth_info =
      std::get_if<BluetoothEndpointInfo>(&endpoint.medium_info);
  if (bluetooth_info == nullptr) {
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
        .status = {Status::kError},
    };
  }
  VLOG(1) << "Client " << client.GetClientId()
          << " is attempting to connect to endpoint(id="
          << endpoint.endpoint_id << ") over Bluetooth Classic.";
  BluetoothDevice& device = bluetooth_info->bluetooth_device;

  std::shared_ptr<CancellationFlag> cancellation_flag =
      client.GetCancellationFlag(endpoint.endpoint_id);
  ErrorOr<std::unique_ptr<EndpointChannel>> bluetooth_channel_result =
      Connect(device, endpoint.service_id, endpoint.service_id,
              endpoint.endpoint_id, cancellation_flag.get());
  if (bluetooth_channel_result.has_error()) {
    LOG(ERROR) << "In BluetoothClassic::ConnectToEndpoint(), failed to connect "
                  "to Bluetooth device for endpoint(id="
               << endpoint.endpoint_id << ").";
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
        .status = {Status::kBluetoothError},
        .operation_result_code =
            bluetooth_channel_result.error().operation_result_code().value_or(
                OperationResultCode::DETAIL_UNKNOWN),
    };
  }

  VLOG(1) << "Client " << client.GetClientId()
          << " created Bluetooth endpoint channel to endpoint(id="
          << endpoint.endpoint_id << ").";
  return ConnectResult{
      .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
      .status = {Status::kSuccess},
      .operation_result_code = OperationResultCode::DETAIL_SUCCESS,
      .endpoint_channel = std::move(bluetooth_channel_result.value()),
  };
}

ErrorOr<std::unique_ptr<EndpointChannel>> BluetoothClassic::Connect(
    BluetoothDevice& bluetooth_device, const std::string& service_id,
    const std::string& local_service_id, const std::string& channel_name,
    CancellationFlag* cancellation_flag) {
  service_id_to_connect_attempts_count_map_[service_id] = 1;
  while (service_id_to_connect_attempts_count_map_[service_id] <=
         kConnectAttemptsLimit) {
    if (cancellation_flag->Cancelled()) {
      LOG(WARNING) << "Attempt #"
                   << service_id_to_connect_attempts_count_map_[service_id]
                   << ": Cannot start creating client BT socket due to cancel.";
      return {Error(OperationResultCode::
                        CLIENT_CANCELLATION_CANCEL_BT_OUTGOING_CONNECTION)};
    }

    ErrorOr<BluetoothSocket> wrapper_result =
        AttemptToConnect(bluetooth_device, service_id, cancellation_flag);
    LOG(INFO) << "Attempt #"
              << service_id_to_connect_attempts_count_map_[service_id]
              << " to connect: "
              << (wrapper_result.has_value() ? wrapper_result.value().IsValid()
                                             : false);
    if (wrapper_result.has_value() && wrapper_result.value().IsValid()) {
      std::unique_ptr<EndpointChannel> channel =
          std::make_unique<BluetoothEndpointChannel>(
              local_service_id, channel_name, wrapper_result.value());
      return std::move(channel);
    }

    service_id_to_connect_attempts_count_map_[service_id]++;
  }

  LOG(WARNING) << "Giving up after " << kConnectAttemptsLimit << " attempts";
  return {Error(
      OperationResultCode::DEVICE_STATE_ERROR_UNFINISHED_UPGRADE_ATTEMPTS)};
}

ErrorOr<BluetoothSocket> BluetoothClassic::AttemptToConnect(
    BluetoothDevice& bluetooth_device, const std::string& service_id,
    CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  LOG(INFO) << "BluetoothClassic::Connect: service_id=" << service_id
            << ", device=" << &bluetooth_device;
  // Socket to return. To allow for NRVO to work, it has to be a single object.
  BluetoothSocket socket{};

  if (service_id.empty()) {
    LOG(WARNING)
        << "Refusing to create client BT socket because service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!radio_.IsEnabled()) {
    LOG(WARNING) << "Can't create client BT socket [service=" << service_id
                 << "]: BT isn't enabled.";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(WARNING) << "Can't create client BT socket [service=" << service_id
                 << "]; BT isn't available.";
    return {
        Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE)};
  }

  if (!bluetooth_device.IsValid()) {
    LOG(WARNING) << "Bluetooth device is not valid.";
    return {Error(
        OperationResultCode::CONNECTIVITY_BLUETOOTH_DEVICE_OBTAIN_FAILURE)};
  }

  socket = medium_->ConnectToService(
      bluetooth_device, GenerateUuidFromString(service_id), cancellation_flag);

  // If the socket isn't valid or if the cancellation flag has fired during
  // `ConnectToService`, return an empty socket. There is no need for a
  // CancellationFlagListener because the attempt logic is not asynchronous.
  if (!socket.IsValid() || cancellation_flag->Cancelled()) {
    LOG(INFO) << "Failed to Connect via BT [service=" << service_id << "]";
    return {Error(
        OperationResultCode::CONNECTIVITY_BT_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  return socket;
}

bool BluetoothClassic::HasDiscoveryCallbacks() const {
  absl::MutexLock lock(discovery_callbacks_mutex_);
  return !discovery_callbacks_.empty();
}

void BluetoothClassic::RemoveDiscoveryCallback(const std::string& service_id) {
  absl::MutexLock lock(discovery_callbacks_mutex_);
  if (discovery_callbacks_.contains(service_id)) {
    discovery_callbacks_.erase(service_id);
  }
}
void BluetoothClassic::AddDiscoveryCallback(const std::string& service_id,
                                            DiscoveredDeviceCallback callback) {
  absl::MutexLock lock(discovery_callbacks_mutex_);
  discovery_callbacks_.insert({service_id, std::move(callback)});
}

void BluetoothClassic::RemoveAllDiscoveryCallbacks() {
  absl::MutexLock lock(discovery_callbacks_mutex_);
  discovery_callbacks_.clear();
}

BluetoothDevice BluetoothClassic::GetRemoteDevice(MacAddress mac_address) {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    return {};
  }

  return medium_->GetRemoteDevice(mac_address);
}

bool BluetoothClassic::IsDiscovering(const std::string& serviceId) const {
  absl::MutexLock lock(mutex_);
  return IsDiscoveringLocked(serviceId);
  ;
}

MacAddress BluetoothClassic::GetAddress() const {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    return {};
  }

  return medium_->GetAddress();
}

std::string BluetoothClassic::GenerateUuidFromString(const std::string& data) {
  return std::string(Uuid(data));
}

std::unique_ptr<BwuHandler> BluetoothClassic::CreateBwuHandler(
    BwuHandler::IncomingConnectionCallback incoming_connection_callback) {
  absl::MutexLock lock(mutex_);
  return std::make_unique<BluetoothBwuHandler>(
      &radio_, this, std::move(incoming_connection_callback));
}

std::unique_ptr<BluetoothClassicInterface> CreateBluetoothClassic(
    BluetoothRadio& radio) {
  return std::make_unique<BluetoothClassic>(radio);
}

}  // namespace nearby::connections
