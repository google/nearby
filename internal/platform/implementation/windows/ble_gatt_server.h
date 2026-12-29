// Copyright 2023 Google LLC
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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_GATT_SERVER_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_GATT_SERVER_H_

#include <windows.h>

#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/utils.h"
#include "internal/platform/uuid.h"
#include "winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h"
#include "winrt/Windows.Devices.Bluetooth.h"
#include "winrt/Windows.Foundation.Collections.h"
#include "winrt/Windows.Foundation.h"
#include "winrt/base.h"

namespace nearby {
namespace windows {

class BleGattServer : public api::ble::GattServer {
 public:
  // Make sure the adapter parameter is not null.
  BleGattServer(api::BluetoothAdapter* adapter,
                api::ble::ServerGattConnectionCallback callback);
  ~BleGattServer() override = default;
  std::optional<api::ble::GattCharacteristic> CreateCharacteristic(
      const Uuid& service_uuid, const Uuid& characteristic_uuid,
      api::ble::GattCharacteristic::Permission permission,
      api::ble::GattCharacteristic::Property property,
      const ByteArray& initial_value) override ABSL_LOCKS_EXCLUDED(mutex_);

  bool UpdateCharacteristic(const api::ble::GattCharacteristic& characteristic,
                            const nearby::ByteArray& value) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  absl::Status NotifyCharacteristicChanged(
      const api::ble::GattCharacteristic& characteristic, bool confirm,
      const ByteArray& new_value) override ABSL_LOCKS_EXCLUDED(mutex_);

  void Stop() override ABSL_LOCKS_EXCLUDED(mutex_);

  bool StartAdvertisement(const ByteArray& service_data, bool is_connectable)
      ABSL_LOCKS_EXCLUDED(mutex_);
  bool StopAdvertisement() ABSL_LOCKS_EXCLUDED(mutex_);

  void SetCloseNotifier(absl::AnyInvocable<void()> notifier)
      ABSL_LOCKS_EXCLUDED(mutex_);

 private:
  // Used to save native data related to the GATT characteristic.
  struct GattCharacteristicData {
    api::ble::GattCharacteristic gatt_characteristic;
    ByteArray data;
    ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
        GattLocalCharacteristic local_characteristic = nullptr;
    ::winrt::Windows::Foundation::Collections::IVectorView<
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattSubscribedClient>
        subscribed_clients;
    std::optional<SafeAutoRevoker<
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic::ReadRequested_revoker>>
        read_revoker;
    std::optional<SafeAutoRevoker<
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic::WriteRequested_revoker>>
        write_revoker;
    std::optional<SafeAutoRevoker<
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic::SubscribedClientsChanged_revoker>>
        subscribed_clients_changed_revoker;
  };

  // Represents the difference in subscribed clients for a GATT characteristic,
  // containing the characteristics for newly added and removed client
  // subscriptions, as well as the current characteristic value.
  struct SubscribedClientsUpdate {
    std::vector<api::ble::GattCharacteristic> added_characteristics;
    std::vector<api::ble::GattCharacteristic> removed_characteristics;
    ByteArray data;
  };

  bool InitializeGattServer() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
  void NotifyValueChanged(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic local_characteristic,
      ByteArray data) ABSL_LOCKS_EXCLUDED(mutex_);

  // Retrieves the cached value of `characteristic_uuid`. Returns
  // `std::nullopt` if the characteristic is not found in the server's
  // registered characteristics.
  std::optional<ByteArray> GetCharacteristicValue(
      const Uuid& characteristic_uuid) ABSL_LOCKS_EXCLUDED(mutex_);

  // Updates the recorded subscribed clients for `characteristic_uuid` to
  // match `current_subscribed_clients`. Returns a `SubscribedClientsUpdate`
  // containing the added and removed characteristics, or `std::nullopt` if the
  // characteristic is not found.
  std::optional<SubscribedClientsUpdate> UpdateSubscribedClients(
      const Uuid& characteristic_uuid,
      const ::winrt::Windows::Foundation::Collections::IVectorView<
          ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
              GattSubscribedClient>& current_subscribed_clients)
      ABSL_LOCKS_EXCLUDED(mutex_);

  ::winrt::fire_and_forget Characteristic_ReadRequestedAsync(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic const& gatt_local_characteristic,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattReadRequestedEventArgs args);
  ::winrt::fire_and_forget Characteristic_WriteRequestedAsync(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic const& gatt_local_characteristic,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattWriteRequestedEventArgs args);
  void Characteristic_SubscribedClientsChanged(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattLocalCharacteristic const& gatt_local_characteristic,
      ::winrt::Windows::Foundation::IInspectable const& args);

  void ServiceProvider_AdvertisementStatusChanged(
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattServiceProvider const& sender,
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattServiceProviderAdvertisementStatusChangedEventArgs const& args);

  absl::Mutex mutex_;

  BluetoothAdapter* const adapter_ = nullptr;
  api::ble::ServerGattConnectionCallback gatt_connection_callback_{};

  ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
      GattServiceProvider gatt_service_provider_ ABSL_GUARDED_BY(mutex_) =
          nullptr;

  absl::AnyInvocable<void()> close_notifier_ ABSL_GUARDED_BY(mutex_) = nullptr;

  Uuid service_uuid_ ABSL_GUARDED_BY(mutex_);
  std::list<GattCharacteristicData> gatt_characteristic_datas_
      ABSL_GUARDED_BY(mutex_);

  bool is_advertising_ ABSL_GUARDED_BY(mutex_) = false;
  bool is_gatt_server_inited_ ABSL_GUARDED_BY(mutex_) = false;

  std::optional<SafeAutoRevoker<
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattServiceProvider::AdvertisementStatusChanged_revoker>>
      service_provider_advertisement_changed_revoker_ ABSL_GUARDED_BY(mutex_);
};

namespace gatt_server_internal {

inline constexpr uint8_t kAttWriteNotPermitted = 0x03;
inline constexpr uint8_t kAttUnlikelyError = 0x0E;

// Completes a WinRT Deferral, catching and logging any exception.
void CompleteWinRtDeferral(winrt::Windows::Foundation::Deferral deferral);

// Completes a WinRT Deferral on scope exit unless ownership is released.
class ScopedDeferral {
 public:
  ScopedDeferral() = default;
  ScopedDeferral(const ScopedDeferral&) = delete;
  ScopedDeferral& operator=(const ScopedDeferral&) = delete;
  ~ScopedDeferral() { Complete(); }

  void Reset(winrt::Windows::Foundation::Deferral deferral);
  winrt::Windows::Foundation::Deferral Release();
  void Complete();

 private:
  winrt::Windows::Foundation::Deferral deferral_{nullptr};
};

// Tracks an asynchronous GATT write request and ensures its WinRT deferral is
// completed even if the response callback is dropped without being invoked.
class WriteContext {
 public:
  WriteContext(
      winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattWriteRequest request,
      winrt::Windows::Foundation::Deferral deferral);
  WriteContext(const WriteContext&) = delete;
  WriteContext& operator=(const WriteContext&) = delete;
  ~WriteContext();

  void Respond(absl::Status status) ABSL_LOCKS_EXCLUDED(mutex_);

 private:
  absl::Mutex mutex_;
  bool completed_ ABSL_GUARDED_BY(mutex_) = false;
  winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattWriteRequest
      request_ ABSL_GUARDED_BY(mutex_);
  winrt::Windows::Foundation::Deferral deferral_ ABSL_GUARDED_BY(mutex_);
};

// Validates the target characteristic for a write request. Returns an ATT error
// code if the write should be rejected, or std::nullopt if allowed.
std::optional<uint8_t> ValidateCharacteristicWrite(
    const std::optional<api::ble::GattCharacteristic>& matched_characteristic);

// Extracts the remote 48-bit Bluetooth address from a WinRT BluetoothDeviceId
// string when present, falling back to a hash otherwise.
api::ble::BlePeripheral::UniqueId ResolveRemoteDeviceId(
    absl::string_view device_id);

}  // namespace gatt_server_internal

}  // namespace windows
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_GATT_SERVER_H_
