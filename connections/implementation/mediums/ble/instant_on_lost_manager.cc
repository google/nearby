// Copyright 2024 Google LLC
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

#include "connections/implementation/mediums/ble/instant_on_lost_manager.h"

#include <algorithm>
#include <list>
#include <memory>
#include <string>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/strings/escaping.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/ble_utils.h"
#include "connections/implementation/mediums/ble/instant_on_lost_advertisement.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/ble.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"

namespace nearby {
namespace connections {
namespace mediums {
namespace {
// The max number of concurrent on lost advertisements.
constexpr int kMaxAdvertisingOnLostHashCount =
    InstantOnLostAdvertisement::kMaxHashCount;
constexpr absl::Duration kInstantOnLostAdvertiseDuration = absl::Seconds(2);
constexpr absl::Duration kShutdownWaitDuration = absl::Seconds(1);
constexpr absl::Duration kTestWaitDuration = absl::Seconds(3);
}  // namespace

int InstantOnLostManager::GetMaxAdvertisingOnLostHashCount(api::OSName os) {
  if (os == api::OSName::kApple) {
    return kMaxAppleAdvertisingOnLostHashCount;
  }
  return kMaxAdvertisingOnLostHashCount;
}

InstantOnLostManager::InstantOnLostManager()
    : InstantOnLostManager(GetMaxAdvertisingOnLostHashCount(
          api::ImplementationPlatform::GetCurrentOS())) {}

InstantOnLostManager::InstantOnLostManager(int max_on_lost_hash_count)
    : max_on_lost_hash_count_(std::clamp(max_on_lost_hash_count, 1,
                                         kMaxAdvertisingOnLostHashCount)) {}

void InstantOnLostManager::OnAdvertisingStarted(
    const std::string& service_id, const ByteArray& advertisement_data) {
  RunOnInstantOnLostThread("OnAdvertisingStarted", [this, service_id,
                                                    advertisement_data]() {
    NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
    if (service_id.empty()) {
      LOG(WARNING) << __func__ << ": Invalid service ID.";
      return;
    }

    if (advertisement_data.Empty()) {
      LOG(WARNING) << __func__ << ": Invalid advertisement data.";
      return;
    }

    ByteArray advertisement_hash =
        bleutils::GenerateAdvertisementHash(advertisement_data);

    // Check whether the hash is in on lost list.
    for (auto& it : active_on_lost_advertising_list_) {
      if (it.hash == std::string(advertisement_hash)) {
        StopOnLostAdvertising();

        active_on_lost_advertising_list_.remove(it);
        if (!active_on_lost_advertising_list_.empty()) {
          StartInstantOnLostAdvertisement();
        }
        LOG(INFO) << __func__ << ": Remove the lost hash "
                  << absl::BytesToHexString(advertisement_hash.AsStringView())
                  << " from the list.";
        break;
      }
    }

    active_advertising_map_[service_id] = advertisement_hash;
    LOG(INFO) << __func__
              << ": OnAdvertisingStarted from service ID: " << service_id
              << " with hash: "
              << absl::BytesToHexString(advertisement_hash.AsStringView());
  });
}

void InstantOnLostManager::OnAdvertisingStopped(const std::string& service_id) {
  RunOnInstantOnLostThread("OnAdvertisingStopped", [this, service_id]() {
    NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
    auto active_advertising = active_advertising_map_.extract(service_id);

    if (active_advertising.empty()) {
      LOG(WARNING) << __func__
                   << ": Stopped advertising for service ID: " << service_id
                   << " but it is not found in the active advertising map.";
      return;
    }

    const ByteArray& advertisement_hash = active_advertising.mapped();

    if (!active_on_lost_advertising_list_.empty() &&
        active_on_lost_advertising_list_.size() >=
            static_cast<size_t>(max_on_lost_hash_count_)) {
      active_on_lost_advertising_list_.pop_front();
    }

    active_on_lost_advertising_list_.push_back(
        {SystemClock::ElapsedRealtime(), std::string(advertisement_hash)});

    if (!StartInstantOnLostAdvertisement()) {
      LOG(ERROR) << __func__ << ": Failed to advertise instant onLost BLE.";
    }

    LOG(INFO) << __func__
              << ": OnAdvertisingStopped from service ID: " << service_id;
  });
}

bool InstantOnLostManager::PreemptOnLostAdvertising() {
  absl::Notification notification;
  RunOnInstantOnLostThread(
      "PreemptOnLostAdvertising", [this, &notification]() {
        NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
        StopOnLostAdvertising();
        active_on_lost_advertising_list_.clear();
        notification.Notify();
      });
  return notification.WaitForNotificationWithTimeout(kShutdownWaitDuration);
}

bool InstantOnLostManager::Shutdown() {
  absl::Notification notification;
  RunOnInstantOnLostThread("Shutdown", [this, &notification]() {
    NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
    if (is_shutdown_) {
      LOG(WARNING) << __func__ << ": InstantOnLostManager is already shutdown.";
      notification.Notify();
      return;
    }

    is_shutdown_ = true;

    StopOnLostAdvertising();

    active_on_lost_advertising_list_.clear();
    active_advertising_map_.clear();

    LOG(INFO) << __func__ << ": InstantOnLostManager is shutdown.";
    notification.Notify();
  });

  return notification.WaitForNotificationWithTimeout(kShutdownWaitDuration);
}

std::list<std::string> InstantOnLostManager::GetOnLostHashesForTesting() {
  absl::Notification notification;
  std::list<std::string> result;
  RunOnInstantOnLostThread(
      "GetOnLostHashes", [&notification, &result, this]() {
        NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
        result = GetOnLostHashesInternal();
        notification.Notify();
      });

  if (notification.WaitForNotificationWithTimeout(kTestWaitDuration)) {
    return result;
  }
  return {};
}

bool InstantOnLostManager::IsOnLostAdvertisingForTesting() {
  absl::Notification notification;
  bool is_on_lost_advertising = false;
  RunOnInstantOnLostThread(
      "IsOnLostAdvertising",
      [&notification, &is_on_lost_advertising, this]() {
        NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
        is_on_lost_advertising = stop_advertising_timer_ != nullptr;
        notification.Notify();
      });
  if (notification.WaitForNotificationWithTimeout(kTestWaitDuration)) {
    return is_on_lost_advertising;
  }

  return false;
}

bool InstantOnLostManager::StartInstantOnLostAdvertisement() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
  api::ble::BleAdvertisementData advertisement_data;
  api::ble::AdvertiseParameters advertise_parameters;
  advertise_parameters.is_connectable = false;
  advertise_parameters.tx_power_level = api::ble::TxPowerLevel::kHigh;

  RemoveExpiredOnLostAdvertisements();
  absl::StatusOr<InstantOnLostAdvertisement> on_lost_advertisement =
      InstantOnLostAdvertisement::CreateFromHashes(GetOnLostHashesInternal());
  if (!on_lost_advertisement.ok()) {
    LOG(ERROR) << __func__
               << ": Failed to create instant on lost advertisement.";
    return false;
  }

  advertisement_data.is_extended_advertisement = false;
  advertisement_data.service_data.insert_or_assign(
      mediums::bleutils::kCopresenceServiceUuid,
      ByteArray(on_lost_advertisement->ToBytes()));

  StopOnLostAdvertising();

  if (!ble_medium_.IsExtendedAdvertisementsAvailable()) {
    LOG(WARNING)
        << __func__
        << ":  Disabling instant on lost on BLE without extended advertising.";
    return false;
  }

  api::ble::BleMedium::AdvertisingCallback advertising_callback;
  advertising_callback.start_advertising_result = [](absl::Status status) {
    if (!status.ok()) {
      LOG(WARNING) << "InstantOnLost async advertising callback error: "
                   << status;
    }
  };
  std::unique_ptr<api::ble::BleMedium::AdvertisingSession> session =
      ble_medium_.StartAdvertising(advertisement_data, advertise_parameters,
                                   std::move(advertising_callback));
  if (session != nullptr) {
    advertising_session_ = std::move(session);
  } else if (!ble_medium_.StartAdvertising(advertisement_data,
                                           advertise_parameters)) {
    LOG(ERROR) << __func__
               << ": Failed to start advertising for instant on lost.";
    return false;
  }

  // Schedule to stop the advertising.
  stop_advertising_timer_ = std::make_unique<ThreadTimer>(
      service_thread_, "stop_instant_on_lost_advertising",
      kInstantOnLostAdvertiseDuration, [this]() {
        NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
        LOG(INFO) << "Stop instant on lost advertising after duration.";

        StopOnLostAdvertising();
        // All hashes already advertised for enough time, we should clear
        // the list.
        active_on_lost_advertising_list_.clear();
      });

  LOG(INFO) << __func__
            << ": Started instant on lost advertising with hashes count: "
            << active_on_lost_advertising_list_.size();
  return true;
}

bool InstantOnLostManager::StopOnLostAdvertising() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
  if (stop_advertising_timer_ == nullptr) {
    return true;
  }

  stop_advertising_timer_.reset();
  if (advertising_session_ != nullptr) {
    absl::Status status = advertising_session_->stop_advertising();
    advertising_session_.reset();
    if (!status.ok()) {
      LOG(ERROR) << __func__
                 << ": Failed to stop on lost advertising session: " << status;
      return false;
    }
  } else if (!ble_medium_.StopAdvertising()) {
    LOG(ERROR) << __func__ << ": Failed to stop on lost advertising.";
    return false;
  }

  LOG(INFO) << __func__ << ": Stopped instant on lost advertising";
  return true;
}

void InstantOnLostManager::RemoveExpiredOnLostAdvertisements() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
  absl::Time now = SystemClock::ElapsedRealtime();
  auto it = active_on_lost_advertising_list_.begin();
  while (it != active_on_lost_advertising_list_.end()) {
    if ((now - it->start_time) >= kInstantOnLostAdvertiseDuration) {
      it = active_on_lost_advertising_list_.erase(it);
    } else {
      break;
    }
  }
}

std::list<std::string> InstantOnLostManager::GetOnLostHashesInternal() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
  std::list<std::string> result;
  for (auto& it : active_on_lost_advertising_list_) {
    result.push_back(it.hash);
  }
  return result;
}

void InstantOnLostManager::RunOnInstantOnLostThread(
    absl::string_view task_name, absl::AnyInvocable<void()> task) {
  service_thread_.Execute(
      [this, name = std::string(task_name), task = std::move(task)]() mutable {
        NEARBY_DCHECK_ON_EXECUTOR(service_thread_);
        if (is_shutdown_) {
          LOG(WARNING) << "Skip to run InstantOnLost task " << name
                       << " due to InstantOnLost is closed";
          return;
        }

        LOG(INFO) << __func__ << ": Scheduled to run task " << name
                  << " on InstantOnLost thread.";

        VLOG(1) << __func__ << ": Started to run task " << name
                << " on InstantOnLost thread. ";
        task();

        VLOG(1) << __func__ << ": Completed to run task " << name
                << " on InstantOnLost thread.";
      });
}

}  // namespace mediums
}  // namespace connections
}  // namespace nearby
