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

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/optional.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/advertisement_read_result.h"
#include "connections/implementation/mediums/ble/ble_advertisement.h"
#include "connections/implementation/mediums/ble/ble_advertisement_header.h"
#include "connections/implementation/mediums/ble/ble_l2cap_packet.h"
#include "connections/implementation/mediums/ble/ble_socket.h"
#include "connections/implementation/mediums/ble/ble_utils.h"
#include "connections/implementation/mediums/ble/bloom_filter.h"
#include "connections/implementation/mediums/ble/discovered_peripheral_tracker.h"
#include "connections/implementation/mediums/ble_endpoint_channel.h"
#include "connections/implementation/mediums/ble_l2cap_endpoint_channel.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/power_level.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/ble.h"
#include "internal/platform/borrowable.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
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

}  // namespace

Ble::Ble(BluetoothRadio& radio)
    : radio_(radio), adapter_(radio_.GetBluetoothAdapter()) {
  absl::MutexLock lock(async_scan_cleanup_state_->mutex);
  async_scan_cleanup_state_->ble = this;
  {
    absl::MutexLock ble_lock(mutex_);
    discovered_peripheral_tracker_.SetCongestionCallback(
        [borrowable = lender_.GetBorrowable()](bool congested) {
          Borrowed<Ble*> borrowed = borrowable.Borrow();
          if (!borrowed) {
            return;
          }
          Ble* ble = *borrowed;
          ble->RunOnBleThread([borrowable, congested]() {
            Borrowed<Ble*> inner_borrowed = borrowable.Borrow();
            if (!inner_borrowed) {
              return;
            }
            Ble* inner_ble = *inner_borrowed;
            absl::MutexLock lock(inner_ble->mutex_);
            if (inner_ble->is_environment_congested_ == congested) {
              return;
            }
            inner_ble->is_environment_congested_ = congested;
            if (FeatureFlags::GetInstance()
                    .GetFlags()
                    .enable_ble_v2_async_scanning ||
                inner_ble->is_medium_scanning_paused_ ||
                inner_ble->scanned_service_ids_.empty()) {
              return;
            }
            ScanningInfo effective =
                inner_ble->ComputeEffectiveScanConfigLocked();
            if (inner_ble->current_scan_power_level_ != effective.power_level ||
                inner_ble->current_scan_include_dct_ !=
                    effective.include_dct_advertisement) {
              if (inner_ble->current_scan_power_level_.has_value()) {
                inner_ble->StopPlatformScanningLocked();
              }
              if (inner_ble->StartPlatformScanningLocked(
                      effective.power_level,
                      effective.include_dct_advertisement)) {
                inner_ble->current_scan_power_level_ = effective.power_level;
                inner_ble->current_scan_include_dct_ =
                    effective.include_dct_advertisement;
              } else {
                inner_ble->current_scan_power_level_.reset();
                inner_ble->current_scan_include_dct_ = false;
              }
            }
          });
        });
  }
}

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
      std::string service_id = scanned_service_ids_.begin()->first;
      StopScanning(service_id);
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

  {
    absl::MutexLock lock(async_scan_cleanup_state_->mutex);
    async_scan_cleanup_state_->shutdown = true;
    async_scan_cleanup_state_->ble = nullptr;
  }
  lender_.Release();

  // Cancel and unblock any in-flight L2CAP advertisement fetch before shutting
  // down `discovered_peripheral_tracker_` so `GattFetchingLoop()` cannot hang.
  std::shared_ptr<L2capAdvFetchState> active_fetch;
  {
    absl::MutexLock lock(l2cap_adv_fetch_mutex_);
    is_l2cap_adv_fetch_shutdown_ = true;
    active_fetch = std::move(active_l2cap_adv_fetch_);
  }
  if (active_fetch != nullptr) {
    active_fetch->CancelAndClose();
  }
  discovered_peripheral_tracker_.Shutdown();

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
  l2cap_adv_fetch_timer_executor_.Shutdown();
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

  // Preempt any background InstantOnLost advertisement before claiming a
  // controller slot for foreground advertising.
  instant_on_lost_manager_.PreemptOnLostAdvertising();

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

  // Remove only this service's GATT advertisement slot.
  ClearServiceGattAdvertisementsLocked(service_id);

  // Restart the BLE advertisement if there is still an advertiser.
  if (!advertising_infos_.empty()) {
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

  const bool had_active_scan = !scanned_service_ids_.empty();
  const bool had_running_platform_scan = current_scan_power_level_.has_value();
  const std::optional<PowerLevel> previous_power_level =
      current_scan_power_level_;
  const bool previous_include_dct = current_scan_include_dct_;

  scanned_service_ids_.insert(
      {service_id,
       ScanningInfo{.power_level = power_level,
                    .include_dct_advertisement = include_dct_advertisement}});

  // While scanning is paused, record the service and defer platform
  // reconfiguration until ResumeMediumScanning().
  if (is_medium_scanning_paused_) {
    LOG(INFO) << "Recorded BLE scanning for service id=" << service_id
              << " while medium scanning is paused.";
    return {true};
  }

  ScanningInfo effective = ComputeEffectiveScanConfigLocked();

  if (had_running_platform_scan &&
      previous_power_level == effective.power_level &&
      effective.include_dct_advertisement == previous_include_dct) {
    LOG(INFO) << "Turned on BLE scanning with service id=" << service_id
              << " without restarting client scanning";
    return {true};
  }

  if (had_running_platform_scan) {
    StopPlatformScanningLocked();
  }

  if (!StartPlatformScanningLocked(effective.power_level,
                                   effective.include_dct_advertisement)) {
    LOG(INFO) << "Failed to start scan of BLE services.";
    discovered_peripheral_tracker_.StopTracking(service_id);
    scanned_service_ids_.erase(service_id);
    if (had_running_platform_scan && previous_power_level.has_value()) {
      if (!StartPlatformScanningLocked(*previous_power_level,
                                       previous_include_dct)) {
        current_scan_power_level_.reset();
        current_scan_include_dct_ = false;
      }
    } else {
      current_scan_power_level_.reset();
      current_scan_include_dct_ = false;
    }
    return {Error(OperationResultCode::CONNECTIVITY_BLE_SCAN_FAILURE)};
  }

  current_scan_power_level_ = effective.power_level;
  current_scan_include_dct_ = effective.include_dct_advertisement;

  // Set up lost timer if this is the first scanner and scanning is not paused.
  if (!had_active_scan && !is_medium_scanning_paused_) {
    StartLostTimer();
  }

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
      is_medium_scanning_paused_ = false;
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

  // If still has scanner, reconfigure only if not paused and effective scan
  // parameters changed.
  if (!scanned_service_ids_.empty()) {
    if (is_medium_scanning_paused_) {
      return true;
    }
    ScanningInfo effective = ComputeEffectiveScanConfigLocked();
    if (current_scan_power_level_ != effective.power_level ||
        effective.include_dct_advertisement != current_scan_include_dct_) {
      if (current_scan_power_level_.has_value()) {
        StopPlatformScanningLocked();
      }
      if (StartPlatformScanningLocked(effective.power_level,
                                      effective.include_dct_advertisement)) {
        current_scan_power_level_ = effective.power_level;
        current_scan_include_dct_ = effective.include_dct_advertisement;
      } else {
        current_scan_power_level_.reset();
        current_scan_include_dct_ = false;
        LOG(WARNING) << "Failed to reconfigure BLE scanning after stopping "
                     << service_id;
      }
    }
    return true;
  }

  // If no more scanning activities, then stop client scanning.
  LOG(INFO) << "Turned off BLE client scanning";
  current_scan_power_level_.reset();
  current_scan_include_dct_ = false;
  is_medium_scanning_paused_ = false;
  is_environment_congested_ = false;
  scan_pause_start_time_.reset();
  discovered_peripheral_tracker_.ResetCongestionMonitor();
  StopLostTimer();
  return StopPlatformScanningLocked();
}

bool Ble::PauseMediumScanning() {
  absl::MutexLock lock(mutex_);
  if (!medium_.PauseMediumScanning()) {
    return false;
  }
  is_medium_scanning_paused_ = true;
  scan_pause_start_time_ = SystemClock::ElapsedRealtime();
  StopLostTimer();
  return true;
}

bool Ble::ResumeMediumScanning() {
  absl::MutexLock lock(mutex_);
  if (!medium_.ResumeMediumScanning()) {
    return false;
  }
  is_medium_scanning_paused_ = false;
  if (scan_pause_start_time_.has_value()) {
    absl::Duration paused_for =
        SystemClock::ElapsedRealtime() - *scan_pause_start_time_;
    if (paused_for > absl::ZeroDuration()) {
      discovered_peripheral_tracker_.ShiftCongestionPause(paused_for);
    }
    scan_pause_start_time_.reset();
  }
  const bool async_scanning =
      FeatureFlags::GetInstance().GetFlags().enable_ble_v2_async_scanning;
  if (!async_scanning && !scanned_service_ids_.empty()) {
    ScanningInfo effective = ComputeEffectiveScanConfigLocked();
    if (current_scan_power_level_ != effective.power_level ||
        effective.include_dct_advertisement != current_scan_include_dct_) {
      if (current_scan_power_level_.has_value()) {
        StopPlatformScanningLocked();
      }
      if (StartPlatformScanningLocked(effective.power_level,
                                      effective.include_dct_advertisement)) {
        current_scan_power_level_ = effective.power_level;
        current_scan_include_dct_ = effective.include_dct_advertisement;
      } else {
        current_scan_power_level_.reset();
        current_scan_include_dct_ = false;
        LOG(WARNING) << "Failed to reconfigure BLE scanning on resume.";
      }
    }
  }
  bool has_active_scanners = async_scanning
                                 ? !service_ids_to_scanning_sessions_.empty()
                                 : !scanned_service_ids_.empty();
  if (has_active_scanners) {
    StartLostTimer();
  }
  return true;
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
        int consecutive_failures = 0;
        while (true) {
          BleSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            bool still_accepting = false;
            {
              absl::MutexLock lock(mutex_);
              const auto server_it = server_sockets_.find(service_id);
              still_accepting =
                  server_it != server_sockets_.end() &&
                  &server_it->second.GetImpl() == &server_socket.GetImpl();
            }
            if (still_accepting &&
                ++consecutive_failures < kMaxConsecutiveAcceptFailures) {
              LOG(WARNING) << "Transient Ble GATT accept failure ("
                           << consecutive_failures << "/"
                           << kMaxConsecutiveAcceptFailures << "); retrying.";
              absl::SleepFor(kAcceptRetryDelay);
              continue;
            }
            LOG(WARNING) << "The client Ble GATT socket to accept is invalid.";
            server_socket.Close();
            break;
          }
          consecutive_failures = 0;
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
        int consecutive_failures = 0;
        while (true) {
          BleL2capSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            bool still_accepting = false;
            {
              absl::MutexLock lock(mutex_);
              const auto server_it = l2cap_server_sockets_.find(service_id);
              still_accepting =
                  server_it != l2cap_server_sockets_.end() &&
                  &server_it->second.GetImpl() == &server_socket.GetImpl();
            }
            if (still_accepting &&
                ++consecutive_failures < kMaxConsecutiveAcceptFailures) {
              LOG(WARNING) << "Transient Ble L2CAP accept failure ("
                           << consecutive_failures << "/"
                           << kMaxConsecutiveAcceptFailures << "); retrying.";
              absl::SleepFor(kAcceptRetryDelay);
              continue;
            }
            LOG(WARNING) << "The client L2CAP socket to accept is invalid.";
            server_socket.Close();
            break;
          }
          consecutive_failures = 0;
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
        int consecutive_failures = 0;
        while (true) {
          BleSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            bool still_accepting = false;
            {
              absl::MutexLock lock(mutex_);
              const auto server_it = server_sockets_.find(service_id);
              still_accepting =
                  server_it != server_sockets_.end() &&
                  &server_it->second.GetImpl() == &server_socket.GetImpl();
            }
            if (still_accepting &&
                ++consecutive_failures < kMaxConsecutiveAcceptFailures) {
              LOG(WARNING) << "Transient Ble GATT accept failure ("
                           << consecutive_failures << "/"
                           << kMaxConsecutiveAcceptFailures << "); retrying.";
              absl::SleepFor(kAcceptRetryDelay);
              continue;
            }
            LOG(WARNING) << "The client socket to accept is invalid.";
            server_socket.Close();
            break;
          } else {
            consecutive_failures = 0;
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
        int consecutive_failures = 0;
        while (true) {
          BleL2capSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            bool still_accepting = false;
            {
              absl::MutexLock lock(mutex_);
              const auto server_it = l2cap_server_sockets_.find(service_id);
              still_accepting =
                  server_it != l2cap_server_sockets_.end() &&
                  &server_it->second.GetImpl() == &server_socket.GetImpl();
            }
            if (still_accepting &&
                ++consecutive_failures < kMaxConsecutiveAcceptFailures) {
              LOG(WARNING) << "Transient Ble L2CAP accept failure ("
                           << consecutive_failures << "/"
                           << kMaxConsecutiveAcceptFailures << "); retrying.";
              absl::SleepFor(kAcceptRetryDelay);
              continue;
            }
            LOG(WARNING) << "The client L2CAP socket to accept is invalid.";
            server_socket.Close();
            break;
          } else {
            consecutive_failures = 0;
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
          IncomingL2capResult l2cap_result =
              HandleIncomingL2capConnection(client_socket);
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
            if (l2cap_result == IncomingL2capResult::kDataConnectionReady &&
                is_accepting_after_validation) {
              RegisterIncomingL2capSocketLocked(service_id, client_socket);
            }
          }
          if (!is_accepting_after_validation) {
            client_socket.Close();
            server_socket.Close();
            break;
          }
          if (l2cap_result == IncomingL2capResult::kHandledAdvertisementFetch) {
            client_socket.Close();
            continue;
          }
          if (l2cap_result != IncomingL2capResult::kDataConnectionReady) {
            LOG(WARNING)
                << "Failed to process incoming L2CAP packet validation.";
            client_socket.Close();
            continue;
          }
          std::unique_ptr<mediums::BleSocket> ble_socket =
              mediums::BleSocket::CreateWithL2capSocket(
                  client_socket,
                  mediums::bleutils::GenerateHash(
                      service_id,
                      mediums::BleAdvertisement::kServiceIdHashLength));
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

bool Ble::EnsureAdvertisementGattServerRunningLocked() {
  if (IsAdvertisementGattServerRunningLocked()) {
    return true;
  }

  std::unique_ptr<GattServer> gatt_server =
      medium_.StartGattServer(/*ServerGattConnectionCallback=*/{});
  if (!gatt_server || !gatt_server->IsValid()) {
    LOG(INFO) << "Unable to start an advertisement GATT server.";
    return false;
  }

  hosted_gatt_characteristics_.clear();
  gatt_server_ = std::move(gatt_server);
  return true;
}

bool Ble::RegisterGattAdvertisementLocked(const std::string& service_id,
                                          const ByteArray& gatt_advertisement) {
  const bool started_new_server = !IsAdvertisementGattServerRunningLocked();
  if (!EnsureAdvertisementGattServerRunningLocked()) {
    return false;
  }

  int slot = -1;
  for (const auto& [existing_slot, entry] : gatt_advertisements_) {
    if (entry.first == service_id) {
      slot = existing_slot;
      break;
    }
  }
  if (slot < 0) {
    for (int candidate = 0; candidate < kMaxGattAdvertisementSlots;
         ++candidate) {
      if (!gatt_advertisements_.contains(candidate)) {
        slot = candidate;
        break;
      }
    }
  }
  if (slot < 0) {
    LOG(WARNING) << "No free GATT advertisement slots available for "
                 << service_id;
    return false;
  }

  auto hosted_it = hosted_gatt_characteristics_.find(slot);
  bool characteristic_ok = false;
  if (hosted_it != hosted_gatt_characteristics_.end()) {
    characteristic_ok = gatt_server_->UpdateCharacteristic(hosted_it->second,
                                                           gatt_advertisement);
  } else {
    characteristic_ok = GenerateAdvertisementCharacteristic(
        slot, gatt_advertisement, *gatt_server_);
  }

  if (!characteristic_ok) {
    if (started_new_server && gatt_advertisements_.empty()) {
      StopAdvertisementGattServerLocked();
    }
    return false;
  }

  gatt_advertisements_.insert_or_assign(
      slot, std::make_pair(service_id, gatt_advertisement));
  return true;
}

void Ble::ClearServiceGattAdvertisementsLocked(const std::string& service_id) {
  for (auto it = gatt_advertisements_.begin();
       it != gatt_advertisements_.end();) {
    if (it->second.first == service_id) {
      int slot = it->first;
      auto char_it = hosted_gatt_characteristics_.find(slot);
      if (char_it != hosted_gatt_characteristics_.end() &&
          IsAdvertisementGattServerRunningLocked()) {
        ByteArray empty_value = {};
        if (!gatt_server_->UpdateCharacteristic(char_it->second, empty_value)) {
          LOG(ERROR) << "Failed to clear characteristic uuid="
                     << std::string(char_it->second.uuid)
                     << " for service_id=" << service_id;
        }
      }
      gatt_advertisements_.erase(it++);
    } else {
      ++it;
    }
  }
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
  hosted_gatt_characteristics_.insert_or_assign(slot,
                                                gatt_characteristic.value());

  return true;
}

Ble::L2capAdvFetchStatus Ble::FetchAdvertisementsOverL2cap(
    BlePeripheral& peripheral, int psm,
    const std::vector<std::string>& interesting_service_ids,
    mediums::AdvertisementReadResult& advertisement_read_result) {
  if (!NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kRefactorBleL2cap) ||
      psm <= mediums::BleAdvertisementHeader::kDefaultPsmValue ||
      interesting_service_ids.empty()) {
    return L2capAdvFetchStatus::kFallbackToGatt;
  }

  api::ble::BleMedium* medium_impl = nullptr;
  {
    absl::MutexLock lock(mutex_);
    if (!IsAvailableLocked()) {
      return L2capAdvFetchStatus::kFallbackToGatt;
    }
    medium_impl = medium_.GetImpl();
  }
  if (medium_impl == nullptr) {
    return L2capAdvFetchStatus::kFallbackToGatt;
  }
  std::optional<api::ble::BlePeripheral::UniqueId> peripheral_id =
      peripheral.GetUniqueId();
  if (!peripheral_id.has_value()) {
    return L2capAdvFetchStatus::kFallbackToGatt;
  }

  auto fetch_state = std::make_shared<L2capAdvFetchState>();
  absl::Duration fetch_timeout = kDefaultL2capAdvFetchTimeout;
  {
    absl::MutexLock lock(l2cap_adv_fetch_mutex_);
    if (is_l2cap_adv_fetch_shutdown_) {
      return L2capAdvFetchStatus::kFallbackToGatt;
    }
    active_l2cap_adv_fetch_ = fetch_state;
    fetch_timeout = l2cap_adv_fetch_timeout_;
  }
  absl::Cleanup active_fetch_cleanup = [this, fetch_state]() {
    absl::MutexLock lock(l2cap_adv_fetch_mutex_);
    if (active_l2cap_adv_fetch_ == fetch_state) {
      active_l2cap_adv_fetch_.reset();
    }
  };

  ThreadTimer timeout_timer(
      l2cap_adv_fetch_timer_executor_, "l2cap_adv_fetch_timeout", fetch_timeout,
      [fetch_state]() {
        LOG(WARNING) << "L2CAP advertisement fetch timed out; closing socket.";
        fetch_state->CancelAndClose(/*is_timeout=*/true);
      });

  BlePeripheral l2cap_peripheral = peripheral;
  l2cap_peripheral.SetPsm(psm);
  BleL2capSocket l2cap_socket(
      l2cap_peripheral,
      medium_impl->ConnectOverL2cap(
          psm, interesting_service_ids.front(),
          PowerLevelToTxPowerLevel(PowerLevel::kHighPower), *peripheral_id,
          &fetch_state->cancel_flag));
  if (!l2cap_socket.IsValid()) {
    timeout_timer.Cancel();
    bool timed_out = false;
    {
      absl::MutexLock lock(fetch_state->mutex);
      timed_out = fetch_state->timed_out;
    }
    return timed_out ? L2capAdvFetchStatus::kTimedOut
                     : L2capAdvFetchStatus::kFallbackToGatt;
  }

  {
    absl::MutexLock lock(fetch_state->mutex);
    if (fetch_state->cancelled) {
      bool timed_out = fetch_state->timed_out;
      timeout_timer.Cancel();
      l2cap_socket.Close();
      return timed_out ? L2capAdvFetchStatus::kTimedOut
                       : L2capAdvFetchStatus::kFallbackToGatt;
    }
    fetch_state->socket = l2cap_socket;
  }

  bool fetch_ok = true;
  std::vector<ByteArray> fetched_advertisements;
  for (const std::string& service_id : interesting_service_ids) {
    if (fetch_state->cancel_flag.Cancelled()) {
      fetch_ok = false;
      break;
    }
    absl::StatusOr<ByteArray> request_bytes =
        mediums::BleL2capPacket::ByteArrayForRequestAdvertisement(service_id);
    if (!request_bytes.ok()) {
      continue;
    }
    if (!l2cap_socket.GetOutputStream()
             .Write(request_bytes->AsStringView())
             .Ok()) {
      fetch_ok = false;
      break;
    }
    absl::StatusOr<mediums::BleL2capPacket> response =
        mediums::BleL2capPacket::CreateFromStream(
            l2cap_socket.GetInputStream());
    if (!response.ok()) {
      fetch_ok = false;
      break;
    }
    if (response->IsAdvertisementResponse()) {
      fetched_advertisements.push_back(response->GetAdvertisement());
    } else if (!response->IsErrorServiceIdNotFound()) {
      fetch_ok = false;
      break;
    }
  }
  if (fetch_ok && !fetch_state->cancel_flag.Cancelled()) {
    l2cap_socket.GetOutputStream().Write(
        mediums::BleL2capPacket::ByteArrayForRequestAdvertisementFinish()
            .AsStringView());
  }
  timeout_timer.Cancel();
  bool timed_out = false;
  {
    absl::MutexLock lock(fetch_state->mutex);
    fetch_state->socket = BleL2capSocket();
    if (fetch_state->cancelled) {
      fetch_ok = false;
    }
    timed_out = fetch_state->timed_out;
  }
  l2cap_socket.Close();
  if (fetch_ok) {
    int slot = 0;
    for (const ByteArray& adv : fetched_advertisements) {
      advertisement_read_result.AddAdvertisement(slot++, adv);
    }
    advertisement_read_result.RecordLastReadStatus(true);
    return L2capAdvFetchStatus::kSuccess;
  }
  return timed_out ? L2capAdvFetchStatus::kTimedOut
                   : L2capAdvFetchStatus::kFallbackToGatt;
}

Ble::IncomingL2capResult Ble::HandleIncomingL2capConnection(
    BleL2capSocket& client_socket) {
  struct IncomingL2capTimeoutState {
    absl::Mutex mutex;
    bool finished ABSL_GUARDED_BY(mutex) = false;
    bool timed_out ABSL_GUARDED_BY(mutex) = false;
  };
  absl::Duration timeout = kDefaultL2capAdvFetchTimeout;
  {
    absl::MutexLock lock(l2cap_adv_fetch_mutex_);
    if (is_l2cap_adv_fetch_shutdown_) {
      return IncomingL2capResult::kFailed;
    }
    timeout = l2cap_adv_fetch_timeout_;
  }
  auto timer_state = std::make_shared<IncomingL2capTimeoutState>();
  ThreadTimer timeout_timer(
      l2cap_adv_fetch_timer_executor_, "incoming_l2cap_handshake_timeout",
      timeout, [timer_state, socket_copy = client_socket]() mutable {
        {
          absl::MutexLock lock(timer_state->mutex);
          if (timer_state->finished) {
            return;
          }
          timer_state->timed_out = true;
        }
        LOG(WARNING)
            << "Incoming L2CAP handshake/fetch timed out; closing socket.";
        socket_copy.Close();
      });
  absl::Cleanup stop_timer = [&timer_state, &timeout_timer]() {
    {
      absl::MutexLock lock(timer_state->mutex);
      timer_state->finished = true;
    }
    timeout_timer.Cancel();
  };

  absl::StatusOr<mediums::BleL2capPacket> first_packet =
      mediums::BleL2capPacket::CreateFromStream(client_socket.GetInputStream());
  if (!first_packet.ok()) {
    LOG(WARNING) << "Failed to read initial L2CAP packet: "
                 << first_packet.status();
    return IncomingL2capResult::kFailed;
  }

  if (first_packet->IsDataConnectionRequest()) {
    Exception write_result = client_socket.GetOutputStream().Write(
        mediums::BleL2capPacket::ByteArrayForDataConnectionReady()
            .AsStringView());
    bool timed_out = false;
    {
      absl::MutexLock lock(timer_state->mutex);
      timer_state->finished = true;
      timed_out = timer_state->timed_out;
    }
    timeout_timer.Cancel();
    return (write_result.Ok() && !timed_out)
               ? IncomingL2capResult::kDataConnectionReady
               : IncomingL2capResult::kFailed;
  }

  if (!first_packet->IsFetchAdvertisementRequest()) {
    LOG(WARNING) << "Unexpected initial L2CAP command received.";
    return IncomingL2capResult::kFailed;
  }

  mediums::BleL2capPacket current_packet = *first_packet;
  for (int request_count = 0; request_count < kMaxL2capAdvRequestsPerConnection;
       ++request_count) {
    ByteArray requested_hash = current_packet.GetServiceIdHash();
    std::optional<ByteArray> matched_advertisement;
    {
      absl::MutexLock lock(mutex_);
      for (const auto& [slot, entry] : gatt_advertisements_) {
        if (mediums::BleL2capPacket::GenerateServiceIdHash(entry.first) ==
            requested_hash) {
          matched_advertisement = entry.second;
          break;
        }
      }
    }
    ByteArray response_bytes =
        mediums::BleL2capPacket::ByteArrayForServiceIdNotFound();
    if (matched_advertisement.has_value()) {
      absl::StatusOr<ByteArray> encoded =
          mediums::BleL2capPacket::ByteArrayForResponseAdvertisement(
              *matched_advertisement);
      if (encoded.ok()) {
        response_bytes = *encoded;
      }
    }
    if (!client_socket.GetOutputStream()
             .Write(response_bytes.AsStringView())
             .Ok()) {
      break;
    }

    absl::StatusOr<mediums::BleL2capPacket> next_packet =
        mediums::BleL2capPacket::CreateFromStream(
            client_socket.GetInputStream());
    if (!next_packet.ok() || next_packet->IsFetchAdvertisementFinished() ||
        !next_packet->IsFetchAdvertisementRequest()) {
      break;
    }
    current_packet = *next_packet;
  }
  return IncomingL2capResult::kHandledAdvertisementFetch;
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

  api::ble::BleMedium* medium_impl = nullptr;
  {
    absl::MutexLock lock(mutex_);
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
    medium_impl = medium_.GetImpl();
  }
  if (medium_impl == nullptr) {
    return;
  }

  // Prefer L2CAP advertisement fetching when a valid PSM is advertised,
  // falling back to GATT on non-timeout L2CAP failures. When L2CAP times out,
  // record the read failure and skip GATT fallback to avoid doubling latency
  // on unreachable peers.
  L2capAdvFetchStatus l2cap_status = FetchAdvertisementsOverL2cap(
      peripheral, psm, interesting_service_ids, advertisement_read_result);
  if (l2cap_status == L2capAdvFetchStatus::kSuccess) {
    return;
  }
  if (l2cap_status == L2capAdvFetchStatus::kTimedOut) {
    advertisement_read_result.RecordLastReadStatus(false);
    LOG(WARNING)
        << "Skipping GATT fallback after L2CAP advertisement fetch timed out.";
    return;
  }
  {
    absl::MutexLock lock(l2cap_adv_fetch_mutex_);
    if (is_l2cap_adv_fetch_shutdown_) {
      return;
    }
  }

  // Connect to a GATT server, reads advertisement data, and then disconnect
  // from the GATT server.
  bool read_success = true;
  std::optional<api::ble::BlePeripheral::UniqueId> peripheral_id =
      peripheral.GetUniqueId();
  std::unique_ptr<GattClient> gatt_client =
      peripheral_id.has_value()
          ? std::make_unique<GattClient>(medium_impl->ConnectToGattServer(
                *peripheral_id,
                PowerLevelToTxPowerLevel(PowerLevel::kHighPower),
                api::ble::ClientGattConnectionCallback{
                    .disconnected_cb = []() {},
                }))
          : nullptr;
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
  std::transform(slot_characteristic_uuids.begin(),
                 slot_characteristic_uuids.end(),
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
  gatt_advertisements_.clear();
  hosted_gatt_characteristics_.clear();
  return true;
}

Ble::ScanningInfo Ble::ComputeEffectiveScanConfigLocked() const {
  PowerLevel max_power = PowerLevel::kLowPower;
  bool include_dct = false;
  for (const auto& [service_id, info] : scanned_service_ids_) {
    if (info.power_level == PowerLevel::kHighPower) {
      max_power = PowerLevel::kHighPower;
    }
    include_dct = include_dct || info.include_dct_advertisement;
  }
  if (is_environment_congested_) {
    max_power = PowerLevel::kLowPower;
  }
  return ScanningInfo{.power_level = max_power,
                      .include_dct_advertisement = include_dct};
}

bool Ble::StartPlatformScanningLocked(PowerLevel power_level,
                                      bool include_dct_advertisement) {
  if (start_scanning_hook_for_testing_) {
    return start_scanning_hook_for_testing_(power_level,
                                            include_dct_advertisement);
  }
  BleMedium::ScanCallback scan_callback = {
      .advertisement_found_cb = [this](
                                    BlePeripheral peripheral,
                                    BleAdvertisementData advertisement_data) {
        RunOnBleThread([this, peripheral = std::move(peripheral),
                        advertisement_data]() {
          absl::MutexLock lock(mutex_);
          discovered_peripheral_tracker_.ProcessFoundBleAdvertisement(
              std::move(peripheral), advertisement_data,
              [this](
                  BlePeripheral peripheral, int num_slots, int psm,
                  const std::vector<std::string>& interesting_service_ids,
                  mediums::AdvertisementReadResult& advertisement_read_result) {
                ProcessFetchGattAdvertisementsRequest(
                    std::move(peripheral), num_slots, psm,
                    interesting_service_ids, advertisement_read_result);
              });
        });
      },
  };
  if (include_dct_advertisement) {
    std::vector<Uuid> service_uuids = {
        mediums::bleutils::kCopresenceServiceUuid,
        mediums::bleutils::kDctServiceUuid};
    return medium_.StartMultipleServicesScanning(
        service_uuids, PowerLevelToTxPowerLevel(power_level),
        std::move(scan_callback));
  }
  return medium_.StartScanning(mediums::bleutils::kCopresenceServiceUuid,
                               PowerLevelToTxPowerLevel(power_level),
                               std::move(scan_callback));
}

bool Ble::StopPlatformScanningLocked() {
  if (stop_scanning_hook_for_testing_) {
    return stop_scanning_hook_for_testing_();
  }
  return medium_.StopScanning();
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
  int num_slots = 0;
  for (const auto& item : gatt_advertisements_) {
    num_slots = std::min(std::max(num_slots, item.first + 1),
                         kMaxGattAdvertisementSlots);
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
      /*num_slots=*/num_slots, ByteArray(bloom_filter),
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

bool Ble::StartMediumAdvertisingLocked(
    const api::ble::BleAdvertisementData& advertising_data,
    api::ble::AdvertiseParameters advertising_parameters) {
  if (start_advertising_hook_for_testing_) {
    return start_advertising_hook_for_testing_(advertising_data,
                                               advertising_parameters);
  }
  return medium_.StartAdvertising(advertising_data, advertising_parameters);
}

bool Ble::StopMediumAdvertisingLocked() {
  if (stop_advertising_hook_for_testing_) {
    return stop_advertising_hook_for_testing_();
  }
  return medium_.StopAdvertising();
}

bool Ble::StartRegularAdvertisingLocked(
    const std::string& service_id, PowerLevel power_level,
    const mediums::BleAdvertisement& medium_advertisement) {
  // Begin building the regular BLE advertisement.
  ByteArray medium_advertisement_bytes =
      medium_advertisement.ByteArrayWithExtraField();

  bool gatt_succeeded = false;
  // Only stop extended advertising on fallback when no other active service
  // would be disrupted by `medium_.StopAdvertising()`.
  bool allow_stop_extended = advertising_infos_.size() <= 1;
  bool advertising_started = StartRegularAdvertisingWithFallback(
      medium_.IsExtendedAdvertisementsAvailable(), allow_stop_extended,
      /*start_extended=*/
      [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
        BleAdvertisementData advertising_data;
        advertising_data.is_extended_advertisement = true;
        advertising_data.service_data.insert(
            {mediums::bleutils::kCopresenceServiceUuid,
             medium_advertisement_bytes});

        // Start the extended regular advertising operation.
        bool extended_success = StartMediumAdvertisingLocked(
            advertising_data,
            {.tx_power_level = PowerLevelToTxPowerLevel(power_level),
             .is_connectable = true});
        if (!extended_success) {
          LOG(ERROR) << "Failed to turn on BLE extended regular advertising "
                        "with advertisement bytes="
                     << absl::BytesToHexString(
                            medium_advertisement_bytes.data());
        }
        return extended_success;
      },
      /*stop_extended=*/
      [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
        LOG(WARNING) << "GATT advertising failed after extended advertising "
                        "succeeded; stopping extended advertising and retrying "
                        "GATT advertising without the extended flag.";
        StopMediumAdvertisingLocked();
      },
      /*start_gatt=*/
      [&](bool extended_advertisement_advertised)
          ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
            // Start GATT advertisement no matter extended advertisement
            // succeeded or not. This is to ensure that legacy devices which
            // don't support extended advertisement can get the advertisement
            // via GATT connection.
            gatt_succeeded = StartGattAdvertisingLocked(
                service_id, power_level, medium_advertisement.GetPsm(),
                medium_advertisement_bytes, extended_advertisement_advertised);
            return gatt_succeeded;
          });

  if (advertising_started && !gatt_succeeded) {
    instant_on_lost_manager_.OnAdvertisingStarted(service_id,
                                                  medium_advertisement_bytes);
  }
  return advertising_started;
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
  if (incoming_sockets_.empty() && gatt_advertisements_.empty()) {
    VLOG(1) << "Aggressively stopping any pre-existing advertisement GATT "
               "servers because no incoming BLE sockets are connected";
    StopAdvertisementGattServerLocked();
  }

  // Register this service's advertisement in an available GATT server slot.
  if (!RegisterGattAdvertisementLocked(service_id,
                                       medium_advertisement_bytes)) {
    LOG(ERROR) << "Failed to turn on BLE GATT advertising for service_id="
               << service_id
               << " because the advertisement GATT server failed to register "
                  "the advertisement.";
    return false;
  }

  auto rollback_service_slot = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    ClearServiceGattAdvertisementsLocked(service_id);
    if (gatt_advertisements_.empty() && incoming_sockets_.empty()) {
      StopAdvertisementGattServerLocked();
    }
  };

  // Begin building the regular BLE advertisement (backed by a GATT server).
  // Add the advertisement header.
  ByteArray advertisement_header_bytes =
      CreateAdvertisementHeader(psm, extended_advertisement_advertised);
  if (advertisement_header_bytes.Empty()) {
    LOG(ERROR) << "Failed to turn on BLE GATT advertising because we could not "
                  "create an advertisement header.";
    rollback_service_slot();
    return false;
  }

  advertising_data.service_data.insert(
      {mediums::bleutils::kCopresenceServiceUuid, advertisement_header_bytes});

  // Finally, start the regular advertising operation.
  if (!StartMediumAdvertisingLocked(
          advertising_data,
          {.tx_power_level = PowerLevelToTxPowerLevel(power_level),
           .is_connectable = true})) {
    LOG(ERROR) << "Failed to turn on BLE GATT advertising with "
                  "advertisement bytes="
               << absl::BytesToHexString(medium_advertisement_bytes.data());
    rollback_service_slot();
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

  uint64_t session_id = ++next_async_scan_session_id_;
  api::ble::BleMedium::ScanningCallback scanning_callback{
          .start_scanning_result = [cleanup_state = async_scan_cleanup_state_,
                                    service_id = std::string(service_id),
                                    session_id](absl::Status status) {
            if (status.ok()) {
              LOG(INFO) << "BLE async StartScanning started "
                           "successfully for service id="
                        << service_id;
              return;
            }
            LOG(ERROR) << "BLE async StartScanning failed for service id="
                       << service_id << ": " << status;
            absl::MutexLock lock(cleanup_state->mutex);
            if (cleanup_state->shutdown || cleanup_state->ble == nullptr) {
              return;
            }
            Ble* ble = cleanup_state->ble;
            ble->RunOnBleThread([cleanup_state, ble, service_id, session_id]() {
              {
                absl::MutexLock lock(cleanup_state->mutex);
                if (cleanup_state->shutdown) {
                  return;
                }
              }
              absl::MutexLock lock(ble->mutex_);
              auto it = ble->service_ids_to_scanning_sessions_.find(service_id);
              if (it == ble->service_ids_to_scanning_sessions_.end() ||
                  it->second.session_id != session_id) {
                return;
              }
              ble->discovered_peripheral_tracker_.StopTracking(service_id);
              absl::Status stop_status = it->second.session->stop_scanning();
              if (!stop_status.ok()) {
                LOG(WARNING) << "Failed to stop failed async scan session for "
                             << service_id << ": " << stop_status;
              }
              ble->service_ids_to_scanning_sessions_.erase(it);
              if (ble->service_ids_to_scanning_sessions_.empty()) {
                ble->is_medium_scanning_paused_ = false;
                ble->StopLostTimer();
              }
            });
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
      };
  auto scanning_session =
      start_async_scanning_hook_for_testing_
          ? start_async_scanning_hook_for_testing_(
                mediums::bleutils::kCopresenceServiceUuid,
                PowerLevelToTxPowerLevel(power_level),
                std::move(scanning_callback))
          : medium_.StartScanning(mediums::bleutils::kCopresenceServiceUuid,
                                  PowerLevelToTxPowerLevel(power_level),
                                  std::move(scanning_callback));
  if (scanning_session == nullptr) {
    LOG(ERROR) << "Failed to start BLE async scanning with service id="
               << service_id;
    return false;
  }
  service_ids_to_scanning_sessions_.insert(
      {std::string(service_id),
       AsyncScanningSession{.session_id = session_id,
                            .session = std::move(scanning_session)}});
  LOG(INFO) << "Requested to start BLE scanning with service id=" << service_id
            << " size " << service_ids_to_scanning_sessions_.size();

  if (service_ids_to_scanning_sessions_.size() > 1) {
    // We only use one lost timer, which will check all service IDs for lost
    // advertisements.
    return true;
  }

  // Set up lost timer.
  if (!is_medium_scanning_paused_) {
    StartLostTimer();
  }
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
  absl::Status status = scanning_session->second.session->stop_scanning();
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
