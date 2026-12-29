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

#ifndef THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_MEDIUMS_BLE_INSTANT_ON_LOST_MANAGER_H_
#define THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_MEDIUMS_BLE_INSTANT_ON_LOST_MANAGER_H_

#include <list>
#include <memory>
#include <string>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "internal/platform/ble.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_timer.h"

namespace nearby {
namespace connections {
namespace mediums {

// This InstantOnLostManager class is thread-compatible, and all methods are
// executed on a single thread.
class InstantOnLostManager {
 public:
  // Apple local-name base64url carrier fits at most 20 characters on macOS;
  // 3 hashes encode to 14 raw bytes -> 19 base64url chars (<= 20).
  static constexpr int kMaxAppleAdvertisingOnLostHashCount = 3;

  static int GetMaxAdvertisingOnLostHashCount(api::OSName os);

  InstantOnLostManager();
  explicit InstantOnLostManager(int max_on_lost_hash_count);
  ~InstantOnLostManager() = default;

  void OnAdvertisingStarted(const std::string& service_id,
                            const ByteArray& advertisement_data);
  void OnAdvertisingStopped(const std::string& service_id);
  // Preempts any active InstantOnLost advertisement so foreground advertising
  // does not collide on single-slot controllers.
  bool PreemptOnLostAdvertising();

  bool Shutdown();

  // For testing only.
  std::list<std::string> GetOnLostHashesForTesting();
  bool IsOnLostAdvertisingForTesting();

 private:
  friend class InstantOnLostManagerTestPeer;

  struct OnLostAdvertisementHashInfo {
    absl::Time start_time;
    std::string hash;

    bool operator==(const OnLostAdvertisementHashInfo& info) const {
      return this->start_time == info.start_time && this->hash == info.hash;
    }
  };

  bool StartInstantOnLostAdvertisement()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(service_thread_);
  bool StopOnLostAdvertising() ABSL_EXCLUSIVE_LOCKS_REQUIRED(service_thread_);
  void RemoveExpiredOnLostAdvertisements()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(service_thread_);
  std::list<std::string> GetOnLostHashesInternal()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(service_thread_);

  void RunOnInstantOnLostThread(absl::string_view task_name,
                                absl::AnyInvocable<void()> task);

  const int max_on_lost_hash_count_;
  bool is_shutdown_ ABSL_GUARDED_BY(service_thread_) = false;
  std::unique_ptr<ThreadTimer> stop_advertising_timer_
      ABSL_GUARDED_BY(service_thread_);

  // BLE medium used for lost packet advertising.
  BluetoothAdapter adapter_ ABSL_GUARDED_BY(service_thread_);
  BleMedium ble_medium_ ABSL_GUARDED_BY(service_thread_) = BleMedium{adapter_};
  std::unique_ptr<api::ble::BleMedium::AdvertisingSession> advertising_session_
      ABSL_GUARDED_BY(service_thread_);

  // Active on lost advertising, the maximum size is 5.
  std::list<OnLostAdvertisementHashInfo> active_on_lost_advertising_list_
      ABSL_GUARDED_BY(service_thread_);

  // Map of service ID to advertisement data hash.
  absl::flat_hash_map<std::string, ByteArray> active_advertising_map_
      ABSL_GUARDED_BY(service_thread_);

  // Must be declared last so pending tasks and timers finish before members
  // they access are destroyed.
  SingleThreadExecutor service_thread_;
};

}  // namespace mediums
}  // namespace connections
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_MEDIUMS_BLE_INSTANT_ON_LOST_MANAGER_H_
