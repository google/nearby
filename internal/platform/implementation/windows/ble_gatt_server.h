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
#include "internal/platform/implementation/windows/ble_weave_connection.h"
#include "internal/platform/implementation/windows/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/utils.h"
#include "internal/platform/uuid.h"
#include "winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h"
#include "winrt/Windows.Devices.Bluetooth.h"
#include "winrt/Windows.Foundation.Collections.h"
#include "winrt/base.h"

namespace nearby {
namespace windows {

class BleGattServer : public api::ble::GattServer {
 public:
  // Shared coordination handle allowing `BleMedium::OpenServerSocket` to
  // attach a `BleWeaveServer` to this GATT server's `0xFEF3` provider without
  // holding a raw pointer to `BleGattServer` or blocking under `BleMedium`
  // locks.
  class WeaveHost {
   public:
    explicit WeaveHost(std::shared_ptr<BleWeaveServer> initial_weave_server);

    WeaveHost(const WeaveHost&) = delete;
    WeaveHost& operator=(const WeaveHost&) = delete;

    // Mutex serializing provider advertising and Weave characteristic
    // lifecycle mutations between `BleGattServer` and `AttachWeaveServer`.
    // Lock order: `provider_op_mutex_` -> `BleGattServer::mutex_` -> `mutex_`.
    absl::Mutex* provider_op_mutex() { return &provider_op_mutex_; }

    // Attaches `weave_server` to the shared `0xFEF3` GATT service provider if
    // initialized. Returns true when Weave characteristics are hosted by this
    // GATT server; returns false if the GATT server is stopped or not yet
    // initialized (in which case it will take over hosting when initialized).
    bool AttachWeaveServer(std::shared_ptr<BleWeaveServer> weave_server)
        ABSL_LOCKS_EXCLUDED(provider_op_mutex_, mutex_);

    std::shared_ptr<BleWeaveServer> GetActiveWeaveServer(
        const Uuid& service_uuid) const ABSL_LOCKS_EXCLUDED(mutex_);
    bool HasActiveWeaveServer(const Uuid& service_uuid) const
        ABSL_LOCKS_EXCLUDED(mutex_);
    bool HasWeaveCharacteristics() const ABSL_LOCKS_EXCLUDED(mutex_);
    bool ShouldKeepConnectableForWeave() const ABSL_LOCKS_EXCLUDED(mutex_);
    bool IsAdvertising() const ABSL_LOCKS_EXCLUDED(mutex_);

    void OnProviderInitialized(
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattServiceProvider provider,
        const Uuid& service_uuid,
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic weave_tx,
        ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
            GattLocalCharacteristic weave_rx) ABSL_LOCKS_EXCLUDED(mutex_);
    void OnProviderCleared() ABSL_LOCKS_EXCLUDED(mutex_);
    void OnAdvertisingStarted(const ByteArray& service_data)
        ABSL_LOCKS_EXCLUDED(mutex_);
    void OnAdvertisingStopped() ABSL_LOCKS_EXCLUDED(mutex_);
    std::shared_ptr<BleWeaveServer> DetachAndMarkStopped()
        ABSL_LOCKS_EXCLUDED(mutex_);

   private:
    absl::Mutex provider_op_mutex_;
    mutable absl::Mutex mutex_;
    bool stopped_ ABSL_GUARDED_BY(mutex_) = false;
    bool is_gatt_server_inited_ ABSL_GUARDED_BY(mutex_) = false;
    bool is_advertising_ ABSL_GUARDED_BY(mutex_) = false;
    bool weave_characteristics_created_ ABSL_GUARDED_BY(mutex_) = false;
    Uuid service_uuid_ ABSL_GUARDED_BY(mutex_);
    ByteArray last_service_data_ ABSL_GUARDED_BY(mutex_);
    ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
        GattServiceProvider gatt_service_provider_ ABSL_GUARDED_BY(mutex_) =
            nullptr;
    ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
        GattLocalCharacteristic weave_tx_characteristic_
            ABSL_GUARDED_BY(mutex_) = nullptr;
    ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
        GattLocalCharacteristic weave_rx_characteristic_
            ABSL_GUARDED_BY(mutex_) = nullptr;
    std::shared_ptr<BleWeaveServer> weave_server_ ABSL_GUARDED_BY(mutex_);
  };

  // Make sure the adapter parameter is not null.
  BleGattServer(api::BluetoothAdapter* adapter,
                api::ble::ServerGattConnectionCallback callback,
                std::shared_ptr<BleWeaveServer> weave_server = nullptr);
  ~BleGattServer() override;

  std::shared_ptr<WeaveHost> GetWeaveHost() const { return weave_host_; }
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

  bool is_gatt_server_inited_ ABSL_GUARDED_BY(mutex_) = false;
  std::shared_ptr<WeaveHost> weave_host_;

  std::optional<SafeAutoRevoker<
      ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
          GattServiceProvider::AdvertisementStatusChanged_revoker>>
      service_provider_advertisement_changed_revoker_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace windows
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_GATT_SERVER_H_
