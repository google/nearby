// Copyright 2022 Google LLC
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

#include "connections/implementation/mediums/ble.h"

#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "absl/types/optional.h"
#include "connections/implementation/ble_advertisement.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/advertisements/advertisement_util.h"
#include "connections/implementation/mediums/advertisements/dct_advertisement.h"
#include "connections/implementation/mediums/ble/advertisement_read_result.h"
#include "connections/implementation/mediums/ble/ble_advertisement.h"
#include "connections/implementation/mediums/ble/ble_advertisement_header.h"
#include "connections/implementation/mediums/ble/ble_socket.h"
#include "connections/implementation/mediums/ble/ble_utils.h"
#include "connections/implementation/mediums/ble/bloom_filter.h"
#include "connections/implementation/mediums/ble/discovered_peripheral_tracker.h"
#include "connections/implementation/mediums/ble_endpoint_channel.h"
#include "connections/implementation/mediums/ble_l2cap_endpoint_channel.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_classic_interface.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/power_level.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/device.h"
#include "internal/platform/ble.h"
#include "internal/platform/borrowable.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/os_name.h"
#include "internal/platform/runnable.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"
#include "internal/platform/uuid.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

namespace {
using ::location::nearby::proto::connections::OperationResultCode;
using ::nearby::api::ble::BleAdvertisementData;
using ::nearby::api::ble::GattCharacteristic;
using ::nearby::api::ble::TxPowerLevel;

constexpr int kMaxAdvertisementLength = 512;
constexpr int kDummyServiceIdLength = 128;

// Tell the thread annotation static analysis that `m` is already exclusively
// locked. Used because the analysis is not interprocedural.
void AssumeHeld(absl::Mutex& m) ABSL_ASSERT_EXCLUSIVE_LOCK(m) {}

Ble::AcceptedConnectionCallback2 MakeBleAcceptedCallback2(
    ClientProxy& client, NearbyDevice::Type device_type,
    absl_nonnull std::shared_ptr<const IncomingConnectionCallback>
        shared_on_incoming) {
  return Ble::AcceptedConnectionCallback2{
      [client_ptr = &client, device_type,
       shared_on_incoming = std::move(shared_on_incoming)](
          std::unique_ptr<mediums::BleSocket> socket,
          const std::string& service_id) {
        ByteArray remote_peripheral_info =
            socket->GetRemotePeripheral().GetId();
        std::unique_ptr<EndpointChannel> channel;
        if (socket->GetMedium() ==
            location::nearby::proto::connections::Medium::BLE) {
          channel = std::make_unique<BleEndpointChannel>(
              service_id, std::string(remote_peripheral_info),
              std::move(socket));
        } else {
          channel = std::make_unique<BleL2capEndpointChannel>(
              service_id, std::string(remote_peripheral_info),
              std::move(socket));
        }
        (*shared_on_incoming)(client_ptr, std::move(remote_peripheral_info),
                              std::move(channel),
                              location::nearby::proto::connections::Medium::BLE,
                              device_type);
      }};
}

Ble::AcceptedConnectionCallback MakeBleAcceptedCallback(
    ClientProxy& client, NearbyDevice::Type device_type,
    absl_nonnull std::shared_ptr<const IncomingConnectionCallback>
        shared_on_incoming) {
  return Ble::AcceptedConnectionCallback{
      [client_ptr = &client, device_type,
       shared_on_incoming = std::move(shared_on_incoming)](
          BleSocket socket, const std::string& service_id) {
        ByteArray remote_peripheral_info = socket.GetRemotePeripheral().GetId();
        auto channel = std::make_unique<BleEndpointChannel>(
            service_id, std::string(remote_peripheral_info), socket);
        (*shared_on_incoming)(client_ptr, std::move(remote_peripheral_info),
                              std::move(channel),
                              location::nearby::proto::connections::Medium::BLE,
                              device_type);
      }};
}

Ble::AcceptedL2capConnectionCallback MakeBleL2capAcceptedCallback(
    ClientProxy& client, NearbyDevice::Type device_type,
    absl_nonnull std::shared_ptr<const IncomingConnectionCallback>
        shared_on_incoming) {
  return Ble::AcceptedL2capConnectionCallback{
      [client_ptr = &client, device_type,
       shared_on_incoming = std::move(shared_on_incoming)](
          BleL2capSocket socket, const std::string& service_id) {
        ByteArray remote_peripheral_info = socket.GetRemotePeripheral().GetId();
        auto channel = std::make_unique<BleL2capEndpointChannel>(
            service_id, std::string(remote_peripheral_info), socket);
        (*shared_on_incoming)(client_ptr, std::move(remote_peripheral_info),
                              std::move(channel),
                              location::nearby::proto::connections::Medium::BLE,
                              device_type);
      }};
}

}  // namespace

Ble::Ble(BluetoothRadio& radio,
         BluetoothClassicInterface* absl_nullable bluetooth_classic)
    : radio_(radio),
      bluetooth_classic_(bluetooth_classic),
      adapter_(radio_.GetBluetoothAdapter()) {}

Ble::~Ble() {
  // Destructor is not taking locks, but methods it is calling are.
  if (FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning) {
    // If using asynchronous scanning, check the corresponding map.
    while (!service_ids_to_scanning_sessions_.empty()) {
      std::string service_id = service_ids_to_scanning_sessions_.begin()->first;
      StopScanning(service_id);
    }
  } else {
    while (!scanned_service_ids_.empty()) {
      StopScanning(*scanned_service_ids_.begin());
    }
  }
  while (!advertising_infos_.empty()) {
    // Make a copy of the service ID since StopAdvertising() will delete the
    // entry from the map and invalidate the iterator.
    std::string service_id = advertising_infos_.begin()->first;
    StopAdvertising(service_id);
  }
  while (!server_sockets_.empty()) {
    StopAcceptingConnections(server_sockets_.begin()->first);
  }
  while (!l2cap_server_sockets_.empty()) {
    std::string service_id = l2cap_server_sockets_.begin()->first;
    StopAcceptingL2capConnections(service_id);
  }

  lender_.Release();

  absl::flat_hash_map<
      std::string,
      absl::flat_hash_map<api::ble::BleL2capSocket*, BleL2capSocket>>
      pending_l2cap_sockets;
  absl::flat_hash_map<
      std::string,
      absl::flat_hash_map<api::ble::BleL2capSocket*, BleL2capSocket>>
      incoming_l2cap_sockets;
  {
    absl::MutexLock lock(mutex_);
    pending_l2cap_sockets = std::move(l2cap_pending_incoming_sockets_);
    l2cap_pending_incoming_sockets_.clear();
    incoming_l2cap_sockets = std::move(l2cap_incoming_service_id_to_sockets_);
    l2cap_incoming_service_id_to_sockets_.clear();
  }
  for (auto& [service_id, sockets] : pending_l2cap_sockets) {
    for (auto& [socket_ptr, socket] : sockets) {
      socket.Close();
    }
  }
  for (auto& [service_id, sockets] : incoming_l2cap_sockets) {
    for (auto& [socket_ptr, socket] : sockets) {
      socket.SetCloseNotifier(nullptr);
      socket.Close();
    }
  }

  serial_executor_.Shutdown();
  accept_loops_runner_.Shutdown();
  instant_on_lost_manager_.Shutdown();
}

bool Ble::IsAvailable() const {
  absl::MutexLock lock(mutex_);

  return IsAvailableLocked();
}

ErrorOr<bool> Ble::StartAdvertising(const std::string& service_id,
                                    PowerLevel power_level,
                                    AdvertisingType advertising_type,
                                    const ByteArray& advertisement_bytes) {
  absl::MutexLock lock(mutex_);

  if (advertisement_bytes.Empty()) {
    LOG(INFO)
        << "Refusing to turn on BLE advertising. Empty advertisement data.";
    return {Error(OperationResultCode::NEARBY_BLE_ADVERTISE_TO_BYTES_FAILURE)};
  }

  if (advertisement_bytes.size() > kMaxAdvertisementLength) {
    LOG(INFO) << "Refusing to start BLE advertising because the "
                 "advertisement was too long. Expected at most "
              << kMaxAdvertisementLength << " bytes but received "
              << advertisement_bytes.size() << " bytes.";
    return {Error(OperationResultCode::NEARBY_BLE_ADVERTISE_TO_BYTES_FAILURE)};
  }

  if (IsAdvertisingLocked(service_id)) {
    LOG(INFO) << "Failed to BLE advertise because we're already advertising.";
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO)
        << "Can't start BLE advertising because Bluetooth was never turned on";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't turn on BLE advertising. BLE is not available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  if (advertising_type == AdvertisingType::kDct) {
    advertising_infos_.insert(
        {service_id, AdvertisingInfo{.dct_advertisement = advertisement_bytes,
                                     .power_level = power_level,
                                     .advertising_type = advertising_type}});

    if (!StartDctAdvertisingLocked(service_id, power_level,
                                   advertisement_bytes)) {
      LOG(ERROR) << "Failed to start BLE DCT advertising for service_id="
                 << service_id;
      advertising_infos_.erase(service_id);
      return {Error(
          OperationResultCode::CONNECTIVITY_BLE_START_ADVERTISING_FAILURE)};
    }

    LOG(INFO) << "Successfully started BLE DCT advertising for service_id="
              << service_id << " with advetsiement data "
              << absl::BytesToHexString(advertisement_bytes.AsStringView());
    return {true};
  }

  // Wrap the connections advertisement to the medium advertisement.
  ByteArray service_id_hash = mediums::bleutils::GenerateHash(
      service_id, mediums::BleAdvertisement::kServiceIdHashLength);
  int psm = mediums::BleAdvertisementHeader::kDefaultPsmValue;
  const auto it = l2cap_server_sockets_.find(service_id);
  if (it != l2cap_server_sockets_.end()) {
    psm = it->second.GetPSM();
  }
  mediums::BleAdvertisement medium_advertisement = {
      mediums::BleAdvertisement::Version::kV2,
      mediums::BleAdvertisement::SocketVersion::kV2,
      /*service_id_hash=*/advertising_type == AdvertisingType::kFast
          ? ByteArray{}
          : service_id_hash,
      advertisement_bytes,
      mediums::bleutils::GenerateDeviceToken(),
      psm};
  if (!medium_advertisement.IsValid()) {
    LOG(INFO) << "Failed to BLE advertise because we could not wrap a "
                 "connection advertisement to medium advertisement.";
    return {Error(OperationResultCode::NEARBY_BLE_ADVERTISE_TO_BYTES_FAILURE)};
  }

  advertising_infos_.insert(
      {service_id, AdvertisingInfo{.medium_advertisement = medium_advertisement,
                                   .power_level = power_level,
                                   .advertising_type = advertising_type}});

  // TODO(hais): need to update here after cros support RAII StartAdvertising.
  // After all platforms support RAII StartAdvertising, then we can stop
  // advertising operations precisely without affect other advertising sessions.
  // Currently, cros RAII StartAdvertising is not there yet. And the advertising
  // for legacy device will be stopped from later StartAdvertising by this line
  // below. Comment it out now.
  // medium_.StopAdvertising();

  if (!StartAdvertisingLocked(service_id)) {
    advertising_infos_.erase(service_id);
    return {
        Error(OperationResultCode::CONNECTIVITY_BLE_START_ADVERTISING_FAILURE)};
  }
  return {true};
}

bool Ble::StopAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  if (!IsAdvertisingLocked(service_id)) {
    LOG(INFO) << "Cannot stop BLE advertising for service_id=" << service_id
              << " because it never started.";
    return false;
  }

  // Stop the BLE advertisement. We will restart it later if necessary.
  LOG(INFO) << "Turned off BLE advertising with service_id=" << service_id;
  advertising_infos_.erase(service_id);
  medium_.StopAdvertising();

  // Remove the GATT advertisements.
  gatt_advertisements_.clear();

  // Restart the BLE advertisement if there is still an advertiser.
  if (!advertising_infos_.empty()) {
    if (!hosted_gatt_characteristics_.empty()) {
      // Set the value of characteristic to empty if there is still an
      // advertiser.
      ByteArray empty_value = {};
      for (const auto& characteristic : hosted_gatt_characteristics_) {
        if (!gatt_server_->UpdateCharacteristic(characteristic, empty_value)) {
          LOG(ERROR) << "Failed to clear characteristic uuid="
                     << std::string(characteristic.uuid)
                     << " after stopping BLE advertisement for service_id="
                     << service_id;
        }
      }
      hosted_gatt_characteristics_.clear();
    }
    const std::string& new_service_id = advertising_infos_.begin()->first;
    if (!StartAdvertisingLocked(new_service_id)) {
      LOG(ERROR) << "Failed to restart BLE advertisement after stopping "
                    "BLE advertisement for new service_id="
                 << new_service_id;
      advertising_infos_.erase(new_service_id);
      return false;
    }
    LOG(INFO) << "Restart BLE advertising with new service_id="
              << new_service_id;
  } else if (incoming_sockets_.empty()) {
    // Otherwise, if we aren't restarting the BLE advertisement, then shutdown
    // the gatt server if it's not in use.
    VLOG(1) << "Aggressively stopping any pre-existing "
               "advertisement GATT servers "
               "because no incoming BLE sockets are connected.";
    StopAdvertisementGattServerLocked();
  }

  instant_on_lost_manager_.OnAdvertisingStopped(service_id);

  return true;
}

bool Ble::IsAdvertising(const std::string& service_id) const {
  absl::MutexLock lock(mutex_);

  return IsAdvertisingLocked(service_id);
}

bool Ble::IsAdvertisingForLegacyDevice(const std::string& service_id) const {
  absl::MutexLock lock(mutex_);

  return IsAdvertisingForLegacyDeviceLocked(service_id);
}

ErrorOr<bool> Ble::StartLegacyAdvertising(
    const std::string& input_service_id, const std::string& local_endpoint_id,
    const std::string& fast_advertisement_service_uuid) {
  LOG(INFO) << "StartLegacyAdvertising: " << input_service_id
            << ", local_endpoint_id: " << local_endpoint_id;
  absl::MutexLock lock(mutex_);

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't start BLE legacy advertising because "
                 "Bluetooth was never turned on";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }
  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't turn on BLE legacy advertising. BLE is not available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }
  if (medium_.IsExtendedAdvertisementsAvailable()) {
    LOG(INFO) << "Skip dummy advertising for non legacy device";
    return true;
  }
  std::string service_id = input_service_id + "-Legacy";
  if (service_ids_to_advertising_sessions_.find(service_id) !=
      service_ids_to_advertising_sessions_.end()) {
    LOG(INFO) << "Already started legacy device advertising for " << service_id;
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_ADVERTISING)};
  }

  std::unique_ptr<api::ble::BleMedium::AdvertisingSession>
      legacy_device_advertizing_session = medium_.StartAdvertising(
          CreateAdvertisingDataForLegacyDevice(),
          {.tx_power_level = TxPowerLevel::kMedium, .is_connectable = true},
          api::ble::BleMedium::AdvertisingCallback{
              .start_advertising_result =
                  [this, service_id](absl::Status status) mutable {
                    AssumeHeld(mutex_);
                    if (status.ok()) {
                      LOG(INFO) << "BLE advertising for legacy device started "
                                   "successfully for service ID "
                                << &service_id;
                    } else {
                      LOG(ERROR) << "BLE advertising for legacy "
                                    "device failed for service ID "
                                 << &service_id << ": " << status;
                      service_ids_to_advertising_sessions_.erase(service_id);
                    }
                  },
          });
  if (legacy_device_advertizing_session == nullptr) {
    LOG(ERROR) << "Failed to turn on BLE advertising for legacy "
                  "device for service ID "
               << service_id;
    return {
        Error(OperationResultCode::CONNECTIVITY_BLE_START_ADVERTISING_FAILURE)};
  }

  service_ids_to_advertising_sessions_.insert(
      {std::string(service_id), std::move(legacy_device_advertizing_session)});
  return {true};
}

bool Ble::StopLegacyAdvertising(const std::string& input_service_id) {
  LOG(INFO) << "StopLegacyAdvertising:" << input_service_id;
  absl::MutexLock lock(mutex_);

  std::string service_id = input_service_id + "-Legacy";
  auto legacy_device_advertising_session =
      service_ids_to_advertising_sessions_.find(service_id);
  if (legacy_device_advertising_session ==
      service_ids_to_advertising_sessions_.end()) {
    LOG(INFO) << "Can't find session to turn off legacy device BLE "
                 "advertisingfor this service ID: "
              << service_id;
    return false;
  }
  absl::Status status =
      legacy_device_advertising_session->second->stop_advertising();

  if (!status.ok()) {
    LOG(WARNING) << "StopLegacyAdvertising error: " << status;
  }
  service_ids_to_advertising_sessions_.erase(legacy_device_advertising_session);
  LOG(INFO) << "Removed advertising-session for " << service_id;
  return status.ok();
}

void Ble::AddAlternateUuidForService(uint16_t uuid,
                                     const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  medium_.AddAlternateUuidForService(uuid, service_id);
}

ErrorOr<bool> Ble::StartScanning(const std::string& service_id, Pcp pcp,
                                 PowerLevel power_level,
                                 bool include_dct_advertisement,
                                 DiscoveredPeripheralCallback callback) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO) << "Can not start BLE scanning with empty service id.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (IsScanningLocked(service_id)) {
    LOG(INFO) << "Cannot start scan of BLE peripherals because "
                 "scanning is already in-progress.";
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't start BLE scanning because Bluetooth is disabled";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't scan BLE peripherals because BLE isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  if (FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning) {
    if (!StartAsyncScanningLocked(service_id, power_level)) {
      return {Error(OperationResultCode::CONNECTIVITY_BLE_SCAN_FAILURE)};
    }
    discovered_peripheral_tracker_.StartTracking(
        service_id, include_dct_advertisement, pcp, std::move(callback),
        mediums::bleutils::kCopresenceServiceUuid);
    return {true};
  }

  // Start to track the advertisement found for specific `service_id`.
  discovered_peripheral_tracker_.StartTracking(
      service_id, include_dct_advertisement, pcp, std::move(callback),
      mediums::bleutils::kCopresenceServiceUuid);

  // Check if scan has been activated, if yes, no need to notify client
  // to scan again.
  if (!scanned_service_ids_.empty()) {
    scanned_service_ids_.insert(service_id);
    LOG(INFO) << "Turned on BLE scanning with service id=" << service_id
              << " without start client scanning";
    return {true};
  }

  scanned_service_ids_.insert(service_id);
  // TODO(b/213835576): We should re-start scanning once the power level is
  // changed.
  if (include_dct_advertisement) {
    std::vector<Uuid> service_uuids = {
        mediums::bleutils::kCopresenceServiceUuid,
        mediums::bleutils::kDctServiceUuid};
    if (!medium_.StartMultipleServicesScanning(
            service_uuids, PowerLevelToTxPowerLevel(power_level),
            {
                .advertisement_found_cb =
                    [this](BlePeripheral peripheral,
                           BleAdvertisementData advertisement_data) {
                      RunOnBleThread([this, peripheral = std::move(peripheral),
                                      advertisement_data]() {
                        absl::MutexLock lock(mutex_);
                        discovered_peripheral_tracker_
                            .ProcessFoundBleAdvertisement(
                                std::move(peripheral), advertisement_data,
                                [this](BlePeripheral peripheral, int num_slots,
                                       int psm,
                                       const std::vector<std::string>&
                                           interesting_service_ids,
                                       mediums::AdvertisementReadResult&
                                           advertisement_read_result) {
                                  // Th`mutex_` is already held here. Use
                                  // `AssumeHeld` tell the thread
                                  // annotation static analysis that
                                  // `mutex_` is already exclusively
                                  // locked.
                                  AssumeHeld(mutex_);
                                  ProcessFetchGattAdvertisementsRequest(
                                      std::move(peripheral), num_slots, psm,
                                      interesting_service_ids,
                                      advertisement_read_result);
                                });
                      });
                    },
            })) {
      LOG(INFO) << "Failed to start scan of multiple BLE services.";
      discovered_peripheral_tracker_.StopTracking(service_id);
      // Erase the service id that is just added.
      scanned_service_ids_.erase(service_id);
      return {Error(OperationResultCode::CONNECTIVITY_BLE_SCAN_FAILURE)};
    }

  } else {
    if (!medium_.StartScanning(
            mediums::bleutils::kCopresenceServiceUuid,
            PowerLevelToTxPowerLevel(power_level),
            {
                .advertisement_found_cb =
                    [this](BlePeripheral peripheral,
                           BleAdvertisementData advertisement_data) {
                      RunOnBleThread([this, peripheral = std::move(peripheral),
                                      advertisement_data]() {
                        absl::MutexLock lock(mutex_);
                        discovered_peripheral_tracker_
                            .ProcessFoundBleAdvertisement(
                                std::move(peripheral), advertisement_data,
                                [this](BlePeripheral peripheral, int num_slots,
                                       int psm,
                                       const std::vector<std::string>&
                                           interesting_service_ids,
                                       mediums::AdvertisementReadResult&
                                           advertisement_read_result) {
                                  // Th`mutex_` is already held here. Use
                                  // `AssumeHeld` tell the thread
                                  // annotation static analysis that
                                  // `mutex_` is already exclusively
                                  // locked.
                                  AssumeHeld(mutex_);
                                  ProcessFetchGattAdvertisementsRequest(
                                      std::move(peripheral), num_slots, psm,
                                      interesting_service_ids,
                                      advertisement_read_result);
                                });
                      });
                    },
            })) {
      LOG(INFO) << "Failed to start scan of BLE services.";
      discovered_peripheral_tracker_.StopTracking(service_id);
      // Erase the service id that is just added.
      scanned_service_ids_.erase(service_id);
      return {Error(OperationResultCode::CONNECTIVITY_BLE_SCAN_FAILURE)};
    }
  }

  // Set up lost timer.
  StartLostTimer();

  LOG(INFO) << "Turned on BLE scanning with service id=" << service_id;
  return {true};
}

bool Ble::StopScanning(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  if (FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning) {
    if (!StopAsyncScanningLocked(service_id)) {
      return false;
    }
    if (service_ids_to_scanning_sessions_.empty()) {
      StopLostTimer();
    }
    return true;
  }

  if (!IsScanningLocked(service_id)) {
    LOG(INFO) << "Can't turn off BLE scanning because we never "
                 "started scanning.";
    return false;
  }

  discovered_peripheral_tracker_.StopTracking(service_id);
  LOG(INFO) << "Turned off BLE scanning with service id=" << service_id;

  scanned_service_ids_.erase(service_id);

  // If still has scanner, don't stop the client scanning.
  if (!scanned_service_ids_.empty()) {
    return true;
  }

  // If no more scanning activities, then stop client scanning.
  LOG(INFO) << "Turned off BLE client scanning";
  StopLostTimer();
  return medium_.StopScanning();
}

bool Ble::PauseMediumScanning() {
  absl::MutexLock lock(mutex_);
  return medium_.PauseMediumScanning();
}

bool Ble::ResumeMediumScanning() {
  absl::MutexLock lock(mutex_);
  return medium_.ResumeMediumScanning();
}

bool Ble::IsScanning(const std::string& service_id) const {
  absl::MutexLock lock(mutex_);

  return IsScanningLocked(service_id);
}

ErrorOr<bool> Ble::StartAcceptingConnections(
    const std::string& service_id, AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(WARNING)
        << "Refusing to start accepting BLE connections with empty service id.";
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING)};
  }

  if (IsAcceptingConnectionsLocked(service_id)) {
    LOG(WARNING)
        << "Refusing to start accepting BLE connections for " << service_id
        << " because another BLE peripheral socket is already in-progress.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_BLE_CONNECTION_REQUEST)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't start accepting BLE connections for " << service_id
              << " because Bluetooth isn't enabled.";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting BLE connections for " << service_id
              << " because BLE isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  BleServerSocket server_socket = medium_.OpenServerSocket(service_id);
  if (!server_socket.IsValid()) {
    LOG(ERROR)
        << "Failed to start accepting Ble GATT connections for service_id="
        << service_id;
    return {Error(
        OperationResultCode::CONNECTIVITY_BLE_SERVER_SOCKET_CREATION_FAILURE)};
  }
  // Mark the fact that there's an in-progress Ble server accepting
  // connections.
  auto owned_server_socket =
      server_sockets_.insert({service_id, std::move(server_socket)})
          .first->second;
  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until
  // StopAcceptingL2capConnections() is invoked.
  accept_loops_runner_.Execute(
      "ble-accept", [this, service_id, callback = std::move(callback),
                     server_socket = std::move(owned_server_socket)]() mutable {
        while (true) {
          BleSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            LOG(WARNING) << "The client Ble GATT socket to accept is invalid.";
            server_socket.Close();
            break;
          }
          LOG(INFO) << "The client Ble GATT socket has been accepted.";
          {
            absl::MutexLock lock(mutex_);
            client_socket.SetCloseNotifier([this, service_id]() {
              absl::MutexLock lock(mutex_);
              incoming_sockets_.erase(service_id);
            });
            incoming_sockets_.insert({service_id, client_socket});
          }
          if (callback) {
            callback(std::move(client_socket), service_id);
          }
        }
      });
  LOG(INFO) << "Start accepting Ble GATT connections for service_id="
            << service_id;
  return {true};
}

// TODO(mingshiouwu): Add unit test for ble_l2cap flow
ErrorOr<int> Ble::StartAcceptingL2capConnections(
    const std::string& service_id, AcceptedL2capConnectionCallback callback) {
  absl::MutexLock lock(mutex_);
  if (service_id.empty()) {
    LOG(WARNING)
        << "Refusing to start accepting Ble L2CAP connections with empty "
           "service id.";
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING)};
  }

  if (IsAcceptingL2capConnectionsLocked(service_id)) {
    LOG(WARNING)
        << "Refusing to start accepting Ble L2CAP connections for "
        << service_id
        << " because another Ble peripheral socket is already in-progress.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_BLE_CONNECTION_REQUEST)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't start accepting Ble L2CAP connections for "
              << service_id << " because Bluetooth isn't enabled.";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting Ble L2CAP connections for "
              << service_id << " because Ble isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  BleL2capServerSocket server_socket =
      medium_.OpenL2capServerSocket(service_id);
  if (!server_socket.IsValid()) {
    LOG(INFO)
        << "Failed to start accepting Ble L2CAP connections for service_id="
        << service_id;
    return {Error(OperationResultCode::
                      CONNECTIVITY_L2CAP_SERVER_SOCKET_CREATION_FAILURE)};
  }

  int psm = server_socket.GetPSM();

  // Mark the fact that there's an in-progress Ble server accepting
  // connections.
  auto owned_server_socket =
      l2cap_server_sockets_.insert({service_id, std::move(server_socket)})
          .first->second;
  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until StopAcceptingConnections()
  // is invoked.
  accept_loops_runner_.Execute(
      "ble-l2cap-accept",
      [this, service_id, callback = std::move(callback),
       server_socket = std::move(owned_server_socket)]() mutable {
        while (true) {
          BleL2capSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            LOG(WARNING) << "The client L2CAP socket to accept is invalid.";
            server_socket.Close();
            break;
          }
          LOG(INFO) << "The client L2CAP socket has been accepted.";
          bool is_accepting = false;
          {
            absl::MutexLock lock(mutex_);
            const auto server_it = l2cap_server_sockets_.find(service_id);
            is_accepting =
                server_it != l2cap_server_sockets_.end() &&
                &server_it->second.GetImpl() == &server_socket.GetImpl();
            if (is_accepting) {
              RegisterIncomingL2capSocketLocked(service_id, client_socket);
            }
          }
          if (!is_accepting) {
            client_socket.Close();
            server_socket.Close();
            break;
          }
          if (callback) {
            callback(std::move(client_socket), service_id);
          }
        }
      });

  LOG(INFO) << "Start accepting Ble L2CAP connections for service_id="
            << service_id;
  return {psm};
}

ErrorOr<bool> Ble::StartAcceptingConnections(
    const std::string& service_id, AcceptedConnectionCallback2 callback) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(WARNING)
        << "Refusing to start accepting BLE connections with empty service id.";
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING)};
  }

  if (IsAcceptingConnectionsLocked(service_id)) {
    LOG(WARNING)
        << "Refusing to start accepting BLE connections for " << service_id
        << " because another BLE peripheral socket is already in-progress.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_BLE_CONNECTION_REQUEST)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't start accepting BLE connections for " << service_id
              << " because Bluetooth isn't enabled.";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting BLE connections for " << service_id
              << " because BLE isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  BleServerSocket server_socket = medium_.OpenServerSocket(service_id);
  if (!server_socket.IsValid()) {
    LOG(ERROR)
        << "Failed to start accepting Ble GATT connections for service_id="
        << service_id;
    return {Error(
        OperationResultCode::CONNECTIVITY_BLE_SERVER_SOCKET_CREATION_FAILURE)};
  }
  // Mark the fact that there's an in-progress Ble server accepting
  // connections.
  auto owned_server_socket =
      server_sockets_.insert({service_id, std::move(server_socket)})
          .first->second;
  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until
  // StopAcceptingL2capConnections() is invoked.
  accept_loops_runner_.Execute(
      "ble-accept",
      [this, service_id = service_id, callback = std::move(callback),
       server_socket = std::move(owned_server_socket)]() mutable {
        while (true) {
          BleSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            LOG(WARNING) << "The client socket to accept is invalid.";
            server_socket.Close();
            break;
          } else {
            LOG(INFO) << "The client Ble GATT socket has been accepted.";
          }
          {
            absl::MutexLock lock(mutex_);
            client_socket.SetCloseNotifier([this, service_id = service_id]() {
              absl::MutexLock lock(mutex_);
              incoming_sockets_.erase(service_id);
            });
            incoming_sockets_.insert({service_id, client_socket});
          }
          if (callback) {
            auto ble_socket = mediums::BleSocket::CreateWithBleSocket(
                std::move(client_socket),
                mediums::bleutils::GenerateHash(
                    service_id,
                    mediums::BleAdvertisement::kServiceIdHashLength));
            callback(std::move(ble_socket), service_id);
          }
        }
      });

  LOG(INFO) << "Start accepting Ble GATT connections for service_id="
            << service_id;
  return {true};
}

ErrorOr<int> Ble::StartAcceptingL2capConnections(
    const std::string& service_id, AcceptedConnectionCallback2 callback) {
  absl::MutexLock lock(mutex_);
  if (service_id.empty()) {
    LOG(WARNING)
        << "Refusing to start accepting Ble L2CAP connections with empty "
           "service id.";
    return {Error(OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING)};
  }

  if (IsAcceptingL2capConnectionsLocked(service_id)) {
    LOG(WARNING)
        << "Refusing to start accepting Ble L2CAP connections for "
        << service_id
        << " because another Ble peripheral socket is already in-progress.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_BLE_CONNECTION_REQUEST)};
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't start accepting Ble L2CAP connections for "
              << service_id << " because Bluetooth isn't enabled.";
    return {Error(OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting Ble L2CAP connections for "
              << service_id << " because Ble isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  BleL2capServerSocket server_socket =
      medium_.OpenL2capServerSocket(service_id);
  if (!server_socket.IsValid()) {
    LOG(INFO)
        << "Failed to start accepting Ble L2CAP connections for service_id="
        << service_id;
    return {Error(OperationResultCode::
                      CONNECTIVITY_L2CAP_SERVER_SOCKET_CREATION_FAILURE)};
  }

  int psm = server_socket.GetPSM();

  // Mark the fact that there's an in-progress Ble server accepting
  // connections.
  auto owned_server_socket =
      l2cap_server_sockets_.insert({service_id, std::move(server_socket)})
          .first->second;
  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until StopAcceptingConnections()
  // is invoked.
  accept_loops_runner_.Execute(
      "ble-l2cap-accept",
      [this, service_id, callback = std::move(callback),
       server_socket = std::move(owned_server_socket)]() mutable {
        while (true) {
          BleL2capSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            LOG(WARNING) << "The client L2CAP socket to accept is invalid.";
            server_socket.Close();
            break;
          } else {
            LOG(INFO) << "The client L2CAP socket has been accepted.";
          }
          api::ble::BleL2capSocket* socket_ptr = &client_socket.GetImpl();
          bool is_accepting = false;
          {
            absl::MutexLock lock(mutex_);
            const auto server_it = l2cap_server_sockets_.find(service_id);
            is_accepting =
                server_it != l2cap_server_sockets_.end() &&
                &server_it->second.GetImpl() == &server_socket.GetImpl();
            if (is_accepting) {
              l2cap_pending_incoming_sockets_[service_id].insert(
                  {socket_ptr, client_socket});
            }
          }
          if (!is_accepting) {
            client_socket.Close();
            server_socket.Close();
            break;
          }
          std::unique_ptr<mediums::BleSocket> ble_socket =
              mediums::BleSocket::CreateWithL2capSocket(
                  client_socket,
                  mediums::bleutils::GenerateHash(
                      service_id,
                      mediums::BleAdvertisement::kServiceIdHashLength));
          Exception exception =
              ble_socket->ProcessIncomingL2capPacketValidation();
          bool is_accepting_after_validation = false;
          {
            absl::MutexLock lock(mutex_);
            bool was_pending = false;
            auto pending_it = l2cap_pending_incoming_sockets_.find(service_id);
            if (pending_it != l2cap_pending_incoming_sockets_.end()) {
              was_pending = pending_it->second.erase(socket_ptr) > 0;
              if (pending_it->second.empty()) {
                l2cap_pending_incoming_sockets_.erase(pending_it);
              }
            }
            const auto server_it = l2cap_server_sockets_.find(service_id);
            is_accepting_after_validation =
                was_pending && server_it != l2cap_server_sockets_.end() &&
                &server_it->second.GetImpl() == &server_socket.GetImpl();
            if (exception.Ok() && is_accepting_after_validation) {
              RegisterIncomingL2capSocketLocked(service_id, client_socket);
            }
          }
          if (!is_accepting_after_validation) {
            ble_socket->Close();
            server_socket.Close();
            break;
          }
          if (!exception.Ok()) {
            LOG(WARNING)
                << "Failed to process incoming L2CAP packet validation: "
                << exception.value;
            ble_socket->Close();
            continue;
          }
          if (callback) {
            callback(std::move(ble_socket), service_id);
          }
        }
      });

  LOG(INFO) << "Start accepting Ble L2CAP connections for service_id="
            << service_id;
  return {psm};
}

bool Ble::StopAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  const auto it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    LOG(INFO)
        << "Can't stop accepting BLE connections because it was never started.";
    return false;
  }

  // Closing the BleServerSocket will kick off the suicide of the thread
  // in accept_loops_thread_pool_ that blocks on BleServerSocket.accept().
  // That may take some time to complete, but there's no particular reason to
  // wait around for it.
  auto item = server_sockets_.extract(it);

  // Store a handle to the BleServerSocket, so we can use it after
  // removing the entry from server_sockets_; making it scoped
  // is a bonus that takes care of deallocation before we leave this method.
  BleServerSocket& listening_socket = item.mapped();

  // Regardless of whether or not we fail to close the existing
  // BleServerSocket, remove it from server_sockets_ so that it
  // frees up this service for another round.

  // Finally, close the BleServerSocket.
  if (!listening_socket.Close().Ok()) {
    LOG(INFO) << "Failed to close Ble server socket for service_id="
              << service_id;
    return false;
  }

  return true;
}

bool Ble::StopAcceptingL2capConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  const auto it = l2cap_server_sockets_.find(service_id);
  if (it == l2cap_server_sockets_.end()) {
    LOG(INFO) << "Can't stop accepting Ble L2CAP connections because it was "
                 "never started.";
    return false;
  }

  // Closing the BleL2capServerSocket will kick off the suicide of the thread
  // in accept_loops_thread_pool_ that blocks on BleL2capServerSocket.accept().
  // That may take some time to complete, but there's no particular reason to
  // wait around for it.
  auto item = l2cap_server_sockets_.extract(it);

  // Store a handle to the BleL2capServerSocket, so we can use it after
  // removing the entry from l2cap_server_sockets_; making it scoped
  // is a bonus that takes care of deallocation before we leave this method.
  BleL2capServerSocket& listening_socket = item.mapped();

  // Regardless of whether or not we fail to close the existing
  // BleL2capServerSocket, remove it from l2cap_server_sockets_ so that it
  // frees up this service for another round.

  auto pending_it = l2cap_pending_incoming_sockets_.find(item.key());
  if (pending_it != l2cap_pending_incoming_sockets_.end()) {
    auto pending_sockets = std::move(pending_it->second);
    l2cap_pending_incoming_sockets_.erase(pending_it);
    for (auto& [socket_ptr, socket] : pending_sockets) {
      socket.Close();
    }
  }

  // Finally, close the BleL2capServerSocket.
  if (!listening_socket.Close().Ok()) {
    LOG(INFO) << "Failed to close Ble L2CAP server socket for service_id="
              << item.key();
    return false;
  }

  return true;
}

bool Ble::IsAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsAcceptingConnectionsLocked(service_id);
}

bool Ble::IsAcceptingL2capConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsAcceptingL2capConnectionsLocked(service_id);
}

ErrorOr<BleSocket> Ble::Connect(const std::string& service_id,
                                const BlePeripheral& peripheral,
                                CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  // Socket to return. To allow for NRVO to work, it has to be a single object.
  BleSocket socket;

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to create client Ble socket because "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client Ble socket [service_id=" << service_id
              << "]; Ble isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(INFO) << "Can't create client Ble socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_BLE_OUTGOING_CONNECTION)};
  }

  socket = medium_.Connect(service_id,
                           PowerLevelToTxPowerLevel(PowerLevel::kHighPower),
                           peripheral, cancellation_flag);
  if (!socket.IsValid()) {
    LOG(WARNING) << "Failed to Connect via Ble [service_id=" << service_id
                 << "]";
    return {Error(
        OperationResultCode::CONNECTIVITY_BLE_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  return socket;
}

ErrorOr<BleL2capSocket> Ble::ConnectOverL2cap(
    const std::string& service_id, const BlePeripheral& peripheral,
    CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(WARNING) << "Refusing to create client Ble L2CAP socket because "
                    "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client Ble L2CAP socket [service_id="
              << service_id << "]; Ble isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(WARNING) << "Can't create client Ble L2CAP socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_BLE_OUTGOING_CONNECTION)};
  }

  BleL2capSocket socket = medium_.ConnectOverL2cap(
      service_id, PowerLevelToTxPowerLevel(PowerLevel::kHighPower), peripheral,
      cancellation_flag);

  if (!socket.IsValid()) {
    LOG(WARNING) << "Failed to Connect via Ble L2CAP [service_id=" << service_id
                 << "]";
    return {Error(OperationResultCode::
                      CONNECTIVITY_L2CAP_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  return socket;
}

ErrorOr<std::unique_ptr<mediums::BleSocket>> Ble::Connect2(
    const std::string& service_id, const BlePeripheral& peripheral,
    CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  // Socket to return. To allow for NRVO to work, it has to be a single object.
  BleSocket socket;

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to create client Ble socket because "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client Ble socket [service_id=" << service_id
              << "]; Ble isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(INFO) << "Can't create client Ble socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_BLE_OUTGOING_CONNECTION)};
  }

  socket = medium_.Connect(service_id,
                           PowerLevelToTxPowerLevel(PowerLevel::kHighPower),
                           peripheral, cancellation_flag);
  if (!socket.IsValid()) {
    LOG(WARNING) << "Failed to Connect via Ble [service_id=" << service_id
                 << "], peripheral:"
                 << absl::BytesToHexString(peripheral.GetId().data());
    return {Error(
        OperationResultCode::CONNECTIVITY_BLE_CLIENT_SOCKET_CREATION_FAILURE)};
  }

  auto ble_socket = mediums::BleSocket::CreateWithBleSocket(
      std::move(socket),
      mediums::bleutils::GenerateHash(
          service_id, mediums::BleAdvertisement::kServiceIdHashLength));
  Exception send_introduction_result = ble_socket->SendIntroduction();
  if (!send_introduction_result.Ok()) {
    LOG(WARNING) << "Failed to send introduction packet on BLE socket: "
                 << send_introduction_result.value;
    return {Error(
        OperationResultCode::CONNECTIVITY_BLE_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  return std::move(ble_socket);
}

ErrorOr<std::unique_ptr<mediums::BleSocket>> Ble::ConnectOverL2cap2(
    const std::string& service_id, const BlePeripheral& peripheral,
    CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(WARNING) << "Refusing to create client Ble L2CAP socket because "
                    "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client Ble L2CAP socket [service_id="
              << service_id << "]; Ble isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_BLE_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(WARNING) << "Can't create client Ble L2CAP socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_BLE_OUTGOING_CONNECTION)};
  }

  BleL2capSocket socket = medium_.ConnectOverL2cap(
      service_id, PowerLevelToTxPowerLevel(PowerLevel::kHighPower), peripheral,
      cancellation_flag);

  if (!socket.IsValid()) {
    LOG(WARNING) << "Failed to Connect via Ble L2CAP [service_id=" << service_id
                 << "]";
    return {Error(OperationResultCode::
                      CONNECTIVITY_L2CAP_CLIENT_SOCKET_CREATION_FAILURE)};
  }

  auto ble_socket = mediums::BleSocket::CreateWithL2capSocket(
      std::move(socket),
      mediums::bleutils::GenerateHash(
          service_id, mediums::BleAdvertisement::kServiceIdHashLength));
  Exception result = ble_socket->ProcessOutgoingL2capPacketValidation();
  if (!result.Ok()) {
    LOG(WARNING) << "Failed to process outgoing L2CAP packet validation: "
                 << result.value;
    return {Error(OperationResultCode::
                      CONNECTIVITY_L2CAP_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  Exception send_introduction_result = ble_socket->SendIntroduction();
  if (!send_introduction_result.Ok()) {
    LOG(WARNING) << "Failed to send introduction packet on L2CAP socket: "
                 << send_introduction_result.value;
    return {Error(OperationResultCode::
                      CONNECTIVITY_L2CAP_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  return std::move(ble_socket);
}

bool Ble::IsAvailableLocked() const { return medium_.IsValid(); }

bool Ble::IsAdvertisingLocked(const std::string& service_id) const {
  return advertising_infos_.contains(service_id);
}

bool Ble::IsAdvertisingForLegacyDeviceLocked(
    const std::string& service_id) const {
  return service_ids_to_advertising_sessions_.contains(service_id + "-Legacy");
}

bool Ble::IsScanningLocked(const std::string& service_id) const {
  if (FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning) {
    // If using asynchronous scanning, check the corresponding map.
    auto it = service_ids_to_scanning_sessions_.find(service_id);
    return it != service_ids_to_scanning_sessions_.end();
  }
  return scanned_service_ids_.contains(service_id);
}

bool Ble::IsAcceptingConnectionsLocked(const std::string& service_id) {
  return server_sockets_.contains(service_id);
}

bool Ble::IsAcceptingL2capConnectionsLocked(const std::string& service_id) {
  return l2cap_server_sockets_.contains(service_id);
}

void Ble::RegisterIncomingL2capSocketLocked(const std::string& service_id,
                                            BleL2capSocket& client_socket) {
  api::ble::BleL2capSocket* socket_ptr = &client_socket.GetImpl();
  client_socket.SetCloseNotifier(
      [borrowable = lender_.GetBorrowable(), service_id, socket_ptr]() {
        Borrowed<Ble*> borrowed = borrowable.Borrow();
        if (!borrowed) {
          return;
        }
        Ble* ble = *borrowed;
        absl::MutexLock lock(ble->mutex_);
        auto it = ble->l2cap_incoming_service_id_to_sockets_.find(service_id);
        if (it != ble->l2cap_incoming_service_id_to_sockets_.end()) {
          it->second.erase(socket_ptr);
          if (it->second.empty()) {
            ble->l2cap_incoming_service_id_to_sockets_.erase(it);
          }
        }
      });
  l2cap_incoming_service_id_to_sockets_[service_id].insert(
      {socket_ptr, client_socket});
}

bool Ble::IsAdvertisementGattServerRunningLocked() {
  return gatt_server_ && gatt_server_->IsValid();
}

bool Ble::StartAdvertisementGattServerLocked(
    const std::string& service_id, const ByteArray& gatt_advertisement) {
  if (IsAdvertisementGattServerRunningLocked()) {
    LOG(INFO) << "Advertisement GATT server is not started because one "
                 "is already running.";
    return false;
  }

  std::unique_ptr<GattServer> gatt_server =
      medium_.StartGattServer(/*ServerGattConnectionCallback=*/{});
  if (!gatt_server || !gatt_server->IsValid()) {
    LOG(INFO) << "Unable to start an advertisement GATT server.";
    return false;
  }

  if (!GenerateAdvertisementCharacteristic(
          /*slot=*/0, gatt_advertisement, *gatt_server)) {
    gatt_server->Stop();
    return false;
  }

  // Insert the advertisements into their open advertisement slots.
  gatt_advertisements_.insert(
      {/*slot=*/0, std::make_pair(service_id, gatt_advertisement)});

  gatt_server_ = std::move(gatt_server);
  return true;
}

bool Ble::GenerateAdvertisementCharacteristic(
    int slot, const ByteArray& gatt_advertisement, GattServer& gatt_server) {
  GattCharacteristic::Permission permission =
      GattCharacteristic::Permission::kRead;
  GattCharacteristic::Property property = GattCharacteristic::Property::kRead;

  // NOLINTNEXTLINE(google3-legacy-absl-backports)
  std::optional<Uuid> advertiement_uuid =
      mediums::bleutils::GenerateAdvertisementUuid(slot);
  if (!advertiement_uuid.has_value()) {
    LOG(INFO) << "Unable to generate advertisement uuid.";
    return false;
  }
  // NOLINTNEXTLINE(google3-legacy-absl-backports)
  absl::optional<GattCharacteristic> gatt_characteristic =
      gatt_server.CreateCharacteristic(
          mediums::bleutils::kCopresenceServiceUuid, *advertiement_uuid,
          permission, property, gatt_advertisement);
  if (!gatt_characteristic.has_value()) {
    LOG(INFO) << "Unable to create and add a characterstic to the gatt "
                 "server for the advertisement.";
    return false;
  }
  hosted_gatt_characteristics_.insert(gatt_characteristic.value());

  return true;
}

void Ble::ProcessFetchGattAdvertisementsRequest(
    BlePeripheral peripheral, int num_slots, int psm,
    const std::vector<std::string>& interesting_service_ids,
    mediums::AdvertisementReadResult& advertisement_read_result) {
  if (!peripheral.IsValid()) {
    LOG(INFO) << "Can't read from an advertisement GATT server because "
                 "ble peripheral is null.";
    return;
  }

  if (!radio_.IsEnabled()) {
    LOG(INFO) << "Can't read from an advertisement GATT server because "
                 "Bluetooth was never turned on.";
    return;
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't read from an advertisement GATT server because "
                 "BLE is not available.";
    return;
  }

  // Connect to a GATT server, reads advertisement data, and then disconnect
  // from the GATT server.
  bool read_success = true;
  std::unique_ptr<GattClient> gatt_client = medium_.ConnectToGattServer(
      std::move(peripheral), PowerLevelToTxPowerLevel(PowerLevel::kHighPower),
      /*ClientGattConnectionCallback=*/{});
  if (!gatt_client || !gatt_client->IsValid()) {
    advertisement_read_result.RecordLastReadStatus(false);
    LOG(WARNING) << "Failed to connect to GATT server.";
    return;
  }

  // Collect service_uuid and its associated characteristic_uuids.
  absl::flat_hash_map<int, Uuid> slot_characteristic_uuids = {};
  for (int slot = 0; slot < num_slots; ++slot) {
    // Make sure we haven't already read this advertisement before.
    if (advertisement_read_result.HasAdvertisement(slot)) {
      continue;
    }

    // Make sure the characteristic even exists for this slot number. If
    // the characteristic doesn't exist, we shouldn't count the fetch as a
    // failure because there's nothing we could've done about a
    // non-existed characteristic.
    // NOLINTNEXTLINE(google3-legacy-absl-backports)
    std::optional<Uuid> advertiement_uuid =
        mediums::bleutils::GenerateAdvertisementUuid(slot);
    if (!advertiement_uuid.has_value()) {
      continue;
    }
    slot_characteristic_uuids.insert({slot, *advertiement_uuid});
  }
  if (slot_characteristic_uuids.empty()) {
    // TODO(b/222392304): More test coverage.
    LOG(WARNING) << "GATT client doesn't have characteristics.";
    advertisement_read_result.RecordLastReadStatus(false);
    gatt_client->Disconnect();
    return;
  }

  // Discover service and characteristics.
  std::vector<Uuid> characteristic_uuids;
  absl::c_transform(slot_characteristic_uuids,
                    std::back_inserter(characteristic_uuids),
                    [](auto& kv) { return kv.second; });
  if (!gatt_client->DiscoverServiceAndCharacteristics(
          mediums::bleutils::kCopresenceServiceUuid, characteristic_uuids)) {
    // TODO(b/222392304): More test coverage.
    LOG(WARNING) << "GATT client doesn't have characteristics.";
    advertisement_read_result.RecordLastReadStatus(false);
    gatt_client->Disconnect();
    return;
  }

  // Read all advertisements from all characteristics that we haven't read from
  // yet.
  for (const auto& it : slot_characteristic_uuids) {
    int slot = it.first;
    Uuid characteristic_uuid = it.second;
    auto gatt_characteristic = gatt_client->GetCharacteristic(
        mediums::bleutils::kCopresenceServiceUuid, characteristic_uuid);
    if (!gatt_characteristic.has_value()) {
      continue;
    }

    // Read advertisement data from the characteristic associated with this
    // slot.
    auto characteristic_byte =
        gatt_client->ReadCharacteristic(gatt_characteristic.value());
    if (characteristic_byte.has_value()) {
      if (!characteristic_byte->empty()) {
        advertisement_read_result.AddAdvertisement(
            slot, ByteArray(characteristic_byte.value()));
        LOG(INFO) << "Successfully read advertisement at slot=" << slot;
      }
    } else {
      LOG(WARNING) << "Can't read advertisement for slot=" << slot;
      read_success = false;
    }
    // Whether or not we succeeded with this slot, we should try reading the
    // other slots to get as many advertisements as possible before
    // returning a success or failure.
  }
  gatt_client->Disconnect();

  advertisement_read_result.RecordLastReadStatus(read_success);
}

bool Ble::StopAdvertisementGattServerLocked() {
  if (!IsAdvertisementGattServerRunningLocked()) {
    VLOG(1) << "Unable to stop the advertisement GATT server because it's not "
               "running.";
    return false;
  }

  gatt_server_.reset();
  return true;
}

ByteArray Ble::CreateAdvertisementHeader(
    int psm, bool extended_advertisement_advertised) {
  // Create a randomized dummy service id to anonymize the header with.
  ByteArray dummy_service_id_bytes =
      Utils::GenerateRandomBytes(kDummyServiceIdLength);
  std::string dummy_service_id{dummy_service_id_bytes};

  mediums::BloomFilter bloom_filter(
      std::make_unique<mediums::BitSetImpl<
          mediums::BleAdvertisementHeader::kServiceIdBloomFilterByteLength>>());
  bloom_filter.Add(dummy_service_id);

  ByteArray advertisement_hash =
      mediums::bleutils::GenerateAdvertisementHash(dummy_service_id_bytes);
  for (const auto& item : gatt_advertisements_) {
    const std::string& service_id = item.second.first;
    const ByteArray& gatt_advertisement = item.second.second;
    bloom_filter.Add(service_id);

    // Compute the next hash.
    std::string advertisement_bodies = absl::StrCat(
        advertisement_hash.AsStringView(), gatt_advertisement.AsStringView());

    advertisement_hash = mediums::bleutils::GenerateAdvertisementHash(
        ByteArray(std::move(advertisement_bodies)));
  }

  return ByteArray(mediums::BleAdvertisementHeader(
      mediums::BleAdvertisementHeader::Version::kV2,
      extended_advertisement_advertised,
      /*num_slots=*/gatt_advertisements_.size(), ByteArray(bloom_filter),
      advertisement_hash, psm));
}

api::ble::BleAdvertisementData Ble::CreateAdvertisingDataForLegacyDevice() {
  BleAdvertisementData advertising_data;
  advertising_data.is_extended_advertisement = false;

  ByteArray encoded_bytes{
      mediums::DiscoveredPeripheralTracker::kDummyAdvertisementValue};

  advertising_data.service_data.insert(
      {mediums::bleutils::kCopresenceServiceUuid, encoded_bytes});
  return advertising_data;
}

bool Ble::StartAdvertisingLocked(const std::string& service_id) {
  const auto it = advertising_infos_.find(service_id);
  if (it == advertising_infos_.end()) {
    LOG(WARNING) << "Failed to BLE advertise with service_id=" << service_id;
    return false;
  }

  const AdvertisingInfo& info = it->second;
  if (info.advertising_type == AdvertisingType::kFast) {
    return StartFastAdvertisingLocked(service_id, info.power_level,
                                      info.medium_advertisement);
  } else {
    return StartRegularAdvertisingLocked(service_id, info.power_level,
                                         info.medium_advertisement);
  }
}

bool Ble::StartFastAdvertisingLocked(
    const std::string& service_id, PowerLevel power_level,
    const mediums::BleAdvertisement& medium_advertisement) {
  // Begin building the fast BLE advertisement.
  BleAdvertisementData advertising_data;
  ByteArray medium_advertisement_bytes = ByteArray(medium_advertisement);
  advertising_data.is_extended_advertisement = false;
  advertising_data.service_data.insert(
      {mediums::bleutils::kCopresenceServiceUuid, medium_advertisement_bytes});

  // Finally, start the fast advertising operation.
  bool is_connectable = true;
  if (api::ImplementationPlatform::GetCurrentOS() == api::OSName::kChromeOS) {
    // The ChromeOS platform cannot support connectable
    // fast advertisements (b/395934066).
    is_connectable = false;
  }

  if (!medium_.StartAdvertising(
          advertising_data,
          {.tx_power_level = PowerLevelToTxPowerLevel(power_level),
           .is_connectable = is_connectable})) {
    LOG(ERROR) << "Failed to turn on BLE fast advertising with "
                  "advertisement bytes="
               << absl::BytesToHexString(medium_advertisement_bytes.data());
    return false;
  }

  instant_on_lost_manager_.OnAdvertisingStarted(service_id,
                                                medium_advertisement_bytes);

  return true;
}

bool Ble::StartRegularAdvertisingLocked(
    const std::string& service_id, PowerLevel power_level,
    const mediums::BleAdvertisement& medium_advertisement) {
  // Begin building the regular BLE advertisement.
  BleAdvertisementData advertising_data;
  ByteArray medium_advertisement_bytes =
      medium_advertisement.ByteArrayWithExtraField();

  // Start extended advertisement first if available.
  bool extended_regular_advertisement_success = false;
  if (medium_.IsExtendedAdvertisementsAvailable()) {
    advertising_data.is_extended_advertisement = true;
    advertising_data.service_data.insert(
        {mediums::bleutils::kCopresenceServiceUuid,
         medium_advertisement_bytes});

    // Start the extended regular advertising operation.
    extended_regular_advertisement_success = medium_.StartAdvertising(
        advertising_data,
        {.tx_power_level = PowerLevelToTxPowerLevel(power_level),
         .is_connectable = true});
    if (!extended_regular_advertisement_success) {
      LOG(ERROR) << "Failed to turn on BLE extended regular advertising with "
                    "advertisement bytes="
                 << absl::BytesToHexString(medium_advertisement_bytes.data());
    } else {
      instant_on_lost_manager_.OnAdvertisingStarted(service_id,
                                                    medium_advertisement_bytes);
    }
  }

  // Start GATT advertisement no matter extended advertisement succeeded or not.
  // This is to ensure that legacy devices which don't support extended
  // advertisement can get the advertisement via GATT connection.
  bool gatt_advertisement_success = StartGattAdvertisingLocked(
      service_id, power_level, medium_advertisement.GetPsm(),
      medium_advertisement_bytes, extended_regular_advertisement_success);

  return extended_regular_advertisement_success || gatt_advertisement_success;
}

bool Ble::StartGattAdvertisingLocked(
    const std::string& service_id, PowerLevel power_level, int psm,
    const ByteArray& medium_advertisement_bytes,
    bool extended_advertisement_advertised) {
  // Begin building the GATT BLE advertisement header.
  BleAdvertisementData advertising_data;
  advertising_data.is_extended_advertisement = false;

  // Stop the current advertisement GATT server if there are no incoming
  // sockets connected to this device.
  //
  // The reason for aggressively restarting a GATT server is to make sure this
  // class is not using a stale server object that may not be actually running
  // anymore (possibly due to Bluetooth being turned off).
  //
  // Changing one's GATT server while a remote device is connected to it leads
  // to a loss of GATT callbacks for that remote device. The only time a
  // remote device is indefinitely connected to this device's GATT server is
  // when it has a BLE socket connection.
  if (incoming_sockets_.empty()) {
    VLOG(1) << "Aggressively stopping any pre-existing advertisement GATT "
               "servers because no incoming BLE sockets are connected";
    StopAdvertisementGattServerLocked();
  }

  // Start a GATT server to deliver the full advertisement data. If fail to
  // advertise the header, we must shut this down before the method returns.
  if (!IsAdvertisementGattServerRunningLocked()) {
    if (!StartAdvertisementGattServerLocked(service_id,
                                            medium_advertisement_bytes)) {
      LOG(ERROR) << "Failed to turn on BLE GATT advertising for service_id="
                 << service_id
                 << " because the advertisement GATT server failed to start.";
      return false;
    }
  }

  // Begin building the regular BLE advertisement (backed by a GATT server).
  // Add the advertisement header.
  ByteArray advertisement_header_bytes =
      CreateAdvertisementHeader(psm, extended_advertisement_advertised);
  if (advertisement_header_bytes.Empty()) {
    LOG(ERROR) << "Failed to turn on BLE GATT advertising because we could not "
                  "create an advertisement header.";
    // Failed to create an advertisement header, so stop the advertisement
    // GATT server.
    StopAdvertisementGattServerLocked();
    return false;
  }

  advertising_data.service_data.insert(
      {mediums::bleutils::kCopresenceServiceUuid, advertisement_header_bytes});

  // Finally, start the regular advertising operation.
  if (!medium_.StartAdvertising(
          advertising_data,
          {.tx_power_level = PowerLevelToTxPowerLevel(power_level),
           .is_connectable = true})) {
    LOG(ERROR) << "Failed to turn on BLE GATT advertising with "
                  "advertisement bytes="
               << absl::BytesToHexString(medium_advertisement_bytes.data());
    // If BLE advertising was not successful, stop the advertisement GATT
    // server.
    StopAdvertisementGattServerLocked();
    return false;
  }

  instant_on_lost_manager_.OnAdvertisingStarted(service_id,
                                                medium_advertisement_bytes);

  return true;
}

bool Ble::StartDctAdvertisingLocked(const std::string& service_id,
                                    PowerLevel power_level,
                                    const ByteArray& dct_advertisement) {
  BleAdvertisementData advertising_data;
  advertising_data.is_extended_advertisement = false;
  advertising_data.service_data.insert(
      {mediums::bleutils::kDctServiceUuid, dct_advertisement});

  return medium_.StartAdvertising(
      advertising_data,
      {.tx_power_level = PowerLevelToTxPowerLevel(power_level),
       .is_connectable = false});
}

bool Ble::StartAsyncScanningLocked(absl::string_view service_id,
                                   PowerLevel power_level) {
  CHECK(FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning);

  // Use the asynchronous StartScanning method instead of the synchronous one.
  // Note: using FeatureFlags instead of NearbyFlags as there is no Mendel
  // experiment associated with this change, which was driven by ChromeOS.

  // Should we check if the map is not empty, and forego scanning if true?
  // If so, do we store a nullptr instead of a scanning session ptr?

  auto scanning_session = medium_.StartScanning(
      mediums::bleutils::kCopresenceServiceUuid,
      PowerLevelToTxPowerLevel(power_level),
      api::ble::BleMedium::ScanningCallback{
          .start_scanning_result =
              [service_id = std::string(service_id)](absl::Status status) {
                if (status.ok()) {
                  LOG(INFO) << "BLE async StartScanning started "
                               "successfully for service id="
                            << service_id;
                } else {
                  LOG(ERROR) << "BLE async StartScanning failed for service id="
                             << service_id << ": " << status;
                }
              },
          .advertisement_found_cb =
              [this](api::ble::BlePeripheral::UniqueId peripheral_id,
                     BleAdvertisementData advertisement_data) {
                AssumeHeld(mutex_);
                BlePeripheral proxy(medium_, peripheral_id);
                RunOnBleThread([this, proxy = std::move(proxy),
                                advertisement_data]() {
                  absl::MutexLock lock(mutex_);
                  discovered_peripheral_tracker_.ProcessFoundBleAdvertisement(
                      std::move(proxy), advertisement_data,
                      [this](BlePeripheral proxy, int num_slots, int psm,
                             const std::vector<std::string>&
                                 interesting_service_ids,
                             mediums::AdvertisementReadResult&
                                 advertisement_read_result) {
                        // The `mutex_` is already held here. Use
                        // `AssumeHeld` to tell the thread
                        // annotation static analysis that
                        // `mutex_` is already exclusively
                        // locked.
                        AssumeHeld(mutex_);
                        ProcessFetchGattAdvertisementsRequest(
                            std::move(proxy), num_slots, psm,
                            interesting_service_ids, advertisement_read_result);
                      });
                });
              },
          .advertisement_lost_cb =
              [](api::ble::BlePeripheral::UniqueId peripheral_id) {
                // TODO(b/345514862): Implement.
              },
      });
  if (scanning_session == nullptr) {
    LOG(ERROR) << "Failed to start BLE async scanning with service id="
               << service_id;
    return false;
  }
  service_ids_to_scanning_sessions_.insert(
      {std::string(service_id), std::move(scanning_session)});
  LOG(INFO) << "Requested to start BLE scanning with service id=" << service_id
            << " size " << service_ids_to_scanning_sessions_.size();

  if (service_ids_to_scanning_sessions_.size() > 1) {
    // We only use one lost timer, which will check all service IDs for lost
    // advertisements.
    return true;
  }

  // Set up lost timer.
  StartLostTimer();
  return true;
}

bool Ble::StopAsyncScanningLocked(absl::string_view service_id) {
  CHECK(FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning);
  // If using asynchronous scanning, check the corresponding map.
  auto scanning_session = service_ids_to_scanning_sessions_.find(service_id);
  if (scanning_session == service_ids_to_scanning_sessions_.end()) {
    LOG(INFO) << "Can't turn off async BLE scanning because we never "
                 "started scanning for this service ID.";
    return false;
  }
  discovered_peripheral_tracker_.StopTracking(std::string(service_id));
  absl::Status status = scanning_session->second->stop_scanning();
  if (!status.ok()) {
    LOG(WARNING) << "StopAsyncScanningLocked error: " << status;
  }
  service_ids_to_scanning_sessions_.erase(scanning_session);

  LOG(INFO) << "Turned off BLE client scanning";
  return true;
}

TxPowerLevel Ble::PowerLevelToTxPowerLevel(PowerLevel power_level) {
  switch (power_level) {
    case PowerLevel::kHighPower:
      return TxPowerLevel::kHigh;
    case PowerLevel::kLowPower:
      // Medium power is about the size of a conference room.
      // Any lower and we won't be visible at a distance.
      return TxPowerLevel::kMedium;
    default:
      return TxPowerLevel::kUnknown;
  }
}

ErrorOr<location::nearby::proto::connections::Medium> Ble::StartPcpAdvertising(
    ClientProxy& client, const PcpAdvertisingParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  bool refactor_ble_l2cap = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap);
  LOG(INFO) << "Ble::StartPcpAdvertising: service_id=" << params.service_id
            << " : start";

  auto shared_on_incoming =
      std::make_shared<const IncomingConnectionCallback>(
          std::move(on_incoming));

  // If L2CAP is enabled, this will be overwritten by the actual result.
  ErrorOr<int> ble_l2cap_result{
      Error{OperationResultCode::MEDIUM_UNAVAILABLE_L2CAP_NOT_AVAILABLE}};
  if (!IsAcceptingConnections(params.service_id)) {
    // TODO(b/380411884): Remove this check since we shouldn't enable radio by
    // NC.
    bool radio_enabled = radio_.Enable();
    if (!radio_enabled) {
      LOG(WARNING)
          << "In Ble::StartPcpAdvertising(endpoint_id="
          << params.local_endpoint_id << "), client=" << client.GetClientId()
          << " failed to start accepting for incoming BLE connections to "
             "service_id="
          << params.service_id;
      return {Error(OperationResultCode::DEVICE_STATE_RADIO_ENABLING_FAILURE)};
    }
    if (NearbyFlags::GetInstance().GetBoolFlag(
            config_package_nearby::nearby_connections_feature::
                kEnableBleL2cap)) {
      if (refactor_ble_l2cap) {
        ble_l2cap_result = StartAcceptingL2capConnections(
            params.service_id,
            MakeBleAcceptedCallback2(client, params.device_type,
                                     shared_on_incoming));
      } else {
        ble_l2cap_result = StartAcceptingL2capConnections(
            params.service_id,
            MakeBleL2capAcceptedCallback(client, params.device_type,
                                         shared_on_incoming));
      }
    }

    ErrorOr<bool> ble_result = false;
    if (refactor_ble_l2cap) {
      ble_result = StartAcceptingConnections(
          params.service_id,
          MakeBleAcceptedCallback2(client, params.device_type,
                                   shared_on_incoming));
    } else {
      ble_result = StartAcceptingConnections(
          params.service_id,
          MakeBleAcceptedCallback(client, params.device_type,
                                  shared_on_incoming));
    }
    if (ble_result.has_error() && ble_l2cap_result.has_error()) {
      LOG(WARNING)
          << "In Ble::StartPcpAdvertising(endpoint_id="
          << params.local_endpoint_id << "), client=" << client.GetClientId()
          << " failed to start accepting for incoming BLE connections to "
             "service_id="
          << params.service_id;
      return {Error(ble_result.error().operation_result_code().value())};
    }
    LOG(INFO)
        << "In Ble::StartPcpAdvertising(endpoint_id="
        << params.local_endpoint_id << "), client=" << client.GetClientId()
        << " started accepting for incoming BLE connections to service_id="
        << params.service_id;
  }

  PowerLevel power_level = params.advertising_options.low_power
                               ? PowerLevel::kLowPower
                               : PowerLevel::kHighPower;
  const bool should_advertise_bt_mac = power_level == PowerLevel::kHighPower;
  if (bluetooth_classic_ != nullptr &&
      (should_advertise_bt_mac ||
       params.advertising_options.enable_bluetooth_listening)) {
    if (bluetooth_classic_->IsAvailable() &&
        !bluetooth_classic_->IsAcceptingConnections(params.service_id)) {
      bool radio_enabled = radio_.Enable();
      if (!radio_enabled) {
        LOG(WARNING)
            << "In BT Ble::StartPcpAdvertising(endpoint_id="
            << params.local_endpoint_id << "), client=" << client.GetClientId()
            << " failed to start accepting for incoming BLE connections to "
               "service_id="
            << params.service_id;
        return {
            Error(OperationResultCode::DEVICE_STATE_RADIO_ENABLING_FAILURE)};
      }
      ErrorOr<bool> accept_result =
          bluetooth_classic_->StartAcceptingConnections(
              params.service_id,
              [client_ptr = &client, device_type = params.device_type,
               shared_on_incoming](const std::string& service_id,
                                   std::unique_ptr<EndpointChannel> channel) {
                ByteArray remote_device_info{channel->GetName()};
                (*shared_on_incoming)(
                    client_ptr, std::move(remote_device_info),
                    std::move(channel),
                    location::nearby::proto::connections::Medium::BLUETOOTH,
                    device_type);
              });
      if (accept_result.has_error()) {
        LOG(WARNING)
            << "In BT Ble::StartPcpAdvertising(endpoint_id="
            << params.local_endpoint_id << "), client=" << client.GetClientId()
            << " failed to start accepting for incoming BLE connections to "
               "service_id="
            << params.service_id;
        StopAcceptingConnections(params.service_id);
        return {Error(accept_result.error().operation_result_code().value())};
      }
      LOG(INFO)
          << "In BT Ble::StartPcpAdvertising(endpoint_id="
          << params.local_endpoint_id << "), client=" << client.GetClientId()
          << " started accepting for incoming BLE connections to service_id="
          << params.service_id;
    }
  }

  LOG(INFO) << "In Ble::StartPcpAdvertising(endpoint_id="
            << params.local_endpoint_id << "), client=" << client.GetClientId()
            << " start to generate BleAdvertisement with service_id="
            << params.service_id;
  ByteArray advertisement_bytes;
  bool fast_advertisement =
      !params.advertising_options.fast_advertisement_service_uuid.empty();
  if (fast_advertisement) {
    advertisement_bytes = ByteArray(
        BleAdvertisement(BleAdvertisement::Version::kV1, params.pcp,
                         params.local_endpoint_id, params.local_endpoint_info,
                         /*uwb_address=*/ByteArray{}));
  } else {
    const ByteArray service_id_hash = Utils::Sha256Hash(
        params.service_id, BleAdvertisement::kServiceIdHashLength);
    MacAddress bluetooth_mac_address;
    if (bluetooth_classic_ != nullptr && bluetooth_classic_->IsAvailable() &&
        should_advertise_bt_mac) {
      bluetooth_mac_address = bluetooth_classic_->GetAddress();
    }

    advertisement_bytes = ByteArray(BleAdvertisement(
        BleAdvertisement::Version::kV1, params.pcp, service_id_hash,
        params.local_endpoint_id, params.local_endpoint_info,
        bluetooth_mac_address,
        /*uwb_address=*/ByteArray{}, params.web_rtc_state));
  }

  ByteArray dct_advertisement_bytes;
  if (client.IsDctEnabled() && ble_l2cap_result.has_value()) {
    std::optional<std::string> device_name =
        advertisements::ReadDeviceName(params.local_endpoint_info);
    uint16_t psm = ble_l2cap_result.value();
    if (device_name.has_value()) {
      std::optional<advertisements::ble::DctAdvertisement> dct_advertisement =
          advertisements::ble::DctAdvertisement::Create(
              params.service_id, *device_name, psm, client.GetDctDedup());
      if (dct_advertisement.has_value()) {
        dct_advertisement_bytes = ByteArray(dct_advertisement->ToData());
      }
    }
  }
  if (advertisement_bytes.Empty() && dct_advertisement_bytes.Empty()) {
    LOG(WARNING) << "In Ble::StartPcpAdvertising(endpoint_id="
                 << params.local_endpoint_id
                 << "), client=" << client.GetClientId()
                 << " failed to create an advertisement (fast_advertisement="
                 << fast_advertisement << ", local_endpoint_info size="
                 << params.local_endpoint_info.size() << ").";
    StopAcceptingConnections(params.service_id);
    return {Error(OperationResultCode::NEARBY_BLE_ADVERTISE_TO_BYTES_FAILURE)};
  }

  LOG(INFO) << "In Ble::StartPcpAdvertising(endpoint_id="
            << params.local_endpoint_id << "), client=" << client.GetClientId()
            << " generated BleAdvertisement with service_id="
            << params.service_id;

  ErrorOr<bool> ble_result = false;
  if (dct_advertisement_bytes.Empty()) {
    ble_result = StartAdvertising(
        params.service_id, power_level,
        params.advertising_options.fast_advertisement_service_uuid.empty()
            ? AdvertisingType::kRegular
            : AdvertisingType::kFast,
        advertisement_bytes);
  } else {
    ble_result = StartAdvertising(params.service_id, power_level,
                                  AdvertisingType::kDct,
                                  dct_advertisement_bytes);
  }
  if (ble_result.has_error()) {
    LOG(WARNING) << "In Ble::StartPcpAdvertising(endpoint_id="
                 << params.local_endpoint_id
                 << "), client=" << client.GetClientId()
                 << " couldn't start BLE Advertising for service_id="
                 << params.service_id;
    StopAcceptingConnections(params.service_id);
    return {Error(ble_result.error().operation_result_code().value())};
  }
  LOG(INFO) << "In Ble::StartPcpAdvertising(endpoint_id="
            << params.local_endpoint_id << "), client=" << client.GetClientId()
            << " started BLE Advertising for service_id=" << params.service_id;
  return {location::nearby::proto::connections::Medium::BLE};
}

void Ble::StopPcpAdvertising(ClientProxy& client) {
  StopAdvertising(client.GetAdvertisingServiceId());
  StopAcceptingConnections(client.GetAdvertisingServiceId());
  if (NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::kEnableBleL2cap)) {
    StopAcceptingL2capConnections(client.GetAdvertisingServiceId());
  }
}

std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
Ble::StartPcpListening(ClientProxy& client, const PcpListeningParams& params,
                       absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  bool refactor_ble_l2cap = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap);
  auto shared_on_incoming =
      std::make_shared<const IncomingConnectionCallback>(
          std::move(on_incoming));
  NearbyDevice::Type device_type = params.options.listening_endpoint_type;

  bool attempted = false;
  bool any_accept_started = false;
  OperationResultCode last_error = OperationResultCode::DETAIL_UNKNOWN;
  if (NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::kEnableBleL2cap) &&
      !IsAcceptingL2capConnections(params.service_id)) {
    attempted = true;
    ErrorOr<int> l2cap_result =
        refactor_ble_l2cap
            ? StartAcceptingL2capConnections(
                  params.service_id,
                  MakeBleAcceptedCallback2(client, device_type,
                                           shared_on_incoming))
            : StartAcceptingL2capConnections(
                  params.service_id,
                  MakeBleL2capAcceptedCallback(client, device_type,
                                               shared_on_incoming));
    if (l2cap_result.has_error()) {
      LOG(WARNING) << "Failed to start listening for incoming L2CAP "
                      "connections on ble";
      last_error = l2cap_result.error().operation_result_code().value_or(
          OperationResultCode::DETAIL_UNKNOWN);
    } else {
      any_accept_started = true;
    }
  }

  if (!IsAcceptingConnections(params.service_id)) {
    attempted = true;
    ErrorOr<bool> ble_result =
        refactor_ble_l2cap
            ? StartAcceptingConnections(
                  params.service_id,
                  MakeBleAcceptedCallback2(client, device_type,
                                           shared_on_incoming))
            : StartAcceptingConnections(
                  params.service_id,
                  MakeBleAcceptedCallback(client, device_type,
                                          shared_on_incoming));
    if (ble_result.has_error()) {
      LOG(WARNING) << "Failed to start listening for incoming connections on "
                   << (refactor_ble_l2cap ? "ble_v2" : "ble");
      last_error = ble_result.error().operation_result_code().value_or(
          OperationResultCode::DETAIL_UNKNOWN);
    } else {
      any_accept_started = true;
    }
  }

  if (!attempted) {
    return std::nullopt;
  }
  if (!any_accept_started) {
    // If one BLE transport (GATT or L2CAP) is already accepting connections,
    // treat a failed attempt on the other transport as a no-op skip rather than
    // reporting a fatal BLE listening error.
    if (IsAcceptingConnections(params.service_id) ||
        IsAcceptingL2capConnections(params.service_id)) {
      return std::nullopt;
    }
    return ErrorOr<location::nearby::proto::connections::Medium>{
        Error(last_error)};
  }
  return ErrorOr<location::nearby::proto::connections::Medium>{
      location::nearby::proto::connections::Medium::BLE};
}

void Ble::StopPcpListening(ClientProxy& client) {
  const std::string service_id =
      client.GetListeningForIncomingConnectionsServiceId();
  if (IsAcceptingConnections(service_id)) {
    if (!StopAcceptingConnections(service_id)) {
      LOG(WARNING) << "Unable to stop ble medium from accepting connections.";
    }
  }
  if (IsAcceptingL2capConnections(service_id)) {
    if (!StopAcceptingL2capConnections(service_id)) {
      LOG(WARNING)
          << "Unable to stop ble medium from accepting L2CAP connections.";
    }
  }
}

ConnectResult Ble::ConnectToEndpoint(ClientProxy& client,
                                     DiscoveredEndpoint& endpoint) {
  auto* ble_info = std::get_if<BleEndpointInfo>(&endpoint.medium_info);
  if (ble_info == nullptr) {
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::BLE,
        .status = {Status::kError},
    };
  }
  bool refactor_ble_l2cap = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap);
  BlePeripheral& peripheral = ble_info->ble_peripheral;

  VLOG(1) << "Client " << client.GetClientId()
          << " is attempting to connect to (" << peripheral.ToReadableString()
          << ") over BLE.";

  std::shared_ptr<CancellationFlag> cancellation_flag =
      client.GetCancellationFlag(endpoint.endpoint_id);

  if (NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::kEnableBleL2cap) &&
      peripheral.GetPsm() !=
          mediums::BleAdvertisementHeader::kDefaultPsmValue) {
    if (refactor_ble_l2cap) {
      ErrorOr<std::unique_ptr<mediums::BleSocket>> ble_l2cap_socket_result =
          ConnectOverL2cap2(endpoint.service_id, peripheral,
                            cancellation_flag.get());
      if (!ble_l2cap_socket_result.has_error()) {
        LOG(INFO) << "In Ble::ConnectToEndpoint(), connected to Ble L2CAP "
                     "device "
                  << absl::BytesToHexString(peripheral.GetId().AsStringView())
                  << " for endpoint(id=" << endpoint.endpoint_id << ").";
        auto channel = std::make_unique<BleL2capEndpointChannel>(
            endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
            std::move(ble_l2cap_socket_result.value()));
        return ConnectResult{
            .medium = location::nearby::proto::connections::Medium::BLE,
            .status = {Status::kSuccess},
            .operation_result_code = OperationResultCode::DETAIL_SUCCESS,
            .endpoint_channel = std::move(channel),
        };
      } else {
        LOG(WARNING) << "In Ble::ConnectToEndpoint(), failed to connect to Ble "
                        "L2CAP device "
                     << absl::BytesToHexString(
                            peripheral.GetId().AsStringView())
                     << " for endpoint(id=" << endpoint.endpoint_id << ").";
      }
    } else {
      ErrorOr<BleL2capSocket> ble_l2cap_socket_result = ConnectOverL2cap(
          endpoint.service_id, peripheral, cancellation_flag.get());
      if (!ble_l2cap_socket_result.has_error()) {
        LOG(INFO) << "In Ble::ConnectToEndpoint(), connected to Ble L2CAP "
                     "device "
                  << absl::BytesToHexString(peripheral.GetId().AsStringView())
                  << " for endpoint(id=" << endpoint.endpoint_id << ").";
        auto channel = std::make_unique<BleL2capEndpointChannel>(
            endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
            ble_l2cap_socket_result.value());
        return ConnectResult{
            .medium = location::nearby::proto::connections::Medium::BLE,
            .status = {Status::kSuccess},
            .operation_result_code = OperationResultCode::DETAIL_SUCCESS,
            .endpoint_channel = std::move(channel),
        };
      } else {
        LOG(WARNING) << "In Ble::ConnectToEndpoint(), failed to connect to Ble "
                        "L2CAP device "
                     << absl::BytesToHexString(
                            peripheral.GetId().AsStringView())
                     << " for endpoint(id=" << endpoint.endpoint_id << ").";
      }
    }
  }

  std::unique_ptr<BleEndpointChannel> channel = nullptr;
  if (refactor_ble_l2cap) {
    ErrorOr<std::unique_ptr<mediums::BleSocket>> ble_socket_result =
        Connect2(endpoint.service_id, peripheral, cancellation_flag.get());
    if (ble_socket_result.has_error()) {
      LOG(ERROR) << "In Ble::ConnectToEndpoint(), failed to connect to BLE "
                    "device "
                 << absl::BytesToHexString(peripheral.GetId().AsStringView())
                 << " for endpoint(id=" << endpoint.endpoint_id << ").";
      return ConnectResult{
          .medium = location::nearby::proto::connections::Medium::BLE,
          .status = {Status::kBleError},
          .operation_result_code =
              ble_socket_result.error().operation_result_code().value_or(
                  OperationResultCode::DETAIL_UNKNOWN),
      };
    }
    channel = std::make_unique<BleEndpointChannel>(
        endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
        std::move(ble_socket_result.value()));
  } else {
    ErrorOr<BleSocket> ble_socket_result =
        Connect(endpoint.service_id, peripheral, cancellation_flag.get());
    if (ble_socket_result.has_error()) {
      LOG(ERROR) << "In Ble::ConnectToEndpoint(), failed to connect to BLE "
                    "device "
                 << absl::BytesToHexString(peripheral.GetId().AsStringView())
                 << " for endpoint(id=" << endpoint.endpoint_id << ").";
      return ConnectResult{
          .medium = location::nearby::proto::connections::Medium::BLE,
          .status = {Status::kBleError},
          .operation_result_code =
              ble_socket_result.error().operation_result_code().value_or(
                  OperationResultCode::DETAIL_UNKNOWN),
      };
    }
    channel = std::make_unique<BleEndpointChannel>(
        endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
        ble_socket_result.value());
  }

  return ConnectResult{
      .medium = location::nearby::proto::connections::Medium::BLE,
      .status = {Status::kSuccess},
      .operation_result_code = OperationResultCode::DETAIL_SUCCESS,
      .endpoint_channel = std::move(channel),
  };
}

void Ble::RunOnBleThread(Runnable runnable) {
  serial_executor_.Execute(std::move(runnable));
}

void Ble::StartLostTimer() {
  RunOnBleThread([this]() {
    NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
    ScheduleLostTimerOnBleThread();
  });
}

void Ble::StopLostTimer() {
  RunOnBleThread([this]() {
    NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
    lost_timer_.reset();
  });
}

void Ble::ScheduleLostTimerOnBleThread() {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  absl::Duration peripheral_lost_timeout =
      absl::Milliseconds(NearbyFlags::GetInstance().GetInt64Flag(
          config_package_nearby::nearby_connections_feature::
              kBlePeripheralLostTimeoutMillis));
  lost_timer_ = std::make_unique<ThreadTimer>(
      serial_executor_, "BLE.StartScanning() onLost", peripheral_lost_timeout,
      [this]() {
        NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
        {
          absl::MutexLock lock(mutex_);
          discovered_peripheral_tracker_.ProcessLostGattAdvertisements();
        }
        ScheduleLostTimerOnBleThread();
      });
}

}  // namespace nearby::connections
