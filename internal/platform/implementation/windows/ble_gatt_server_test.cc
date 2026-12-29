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

#include "internal/platform/implementation/windows/ble_gatt_server.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/windows/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/utils.h"
#include "winrt/Windows.Foundation.h"
#include "winrt/Windows.Storage.Streams.h"

namespace nearby {
namespace windows {
namespace {

TEST(BleV2GattServer, DISABLED_StartStopAdvertising) {
  BluetoothAdapter bluetoothAdapter;
  BleGattServer ble_gatt_server(&bluetoothAdapter, {});

  ByteArray service_data;  // {.tx_power_level = api::ble::TxPowerLevel::kHigh}

  EXPECT_TRUE(ble_gatt_server.StartAdvertisement(service_data, true));

  EXPECT_TRUE(ble_gatt_server.StopAdvertisement());
}

TEST(BleV2GattServer, DISABLED_Stop) {
  BluetoothAdapter bluetoothAdapter;
  BleGattServer ble_gatt_server(&bluetoothAdapter, {});

  ble_gatt_server.Stop();
}

TEST(BleV2GattServer, DISABLED_StopNotifierIsCalled) {
  BluetoothAdapter bluetoothAdapter;
  BleGattServer ble_gatt_server(&bluetoothAdapter, {});
  bool is_close_notifier_called = false;
  absl::Notification notification;
  std::function<void()> notifier = [&is_close_notifier_called,
                                    &notification]() {
    is_close_notifier_called = true;
    notification.Notify();
  };
  ble_gatt_server.SetCloseNotifier(std::move(notifier));

  ble_gatt_server.Stop();
  notification.WaitForNotificationWithTimeout(absl::Seconds(1));
  EXPECT_TRUE(is_close_notifier_called);
}

TEST(BleV2GattServer, DISABLED_CreateCharacteristic) {
  BluetoothAdapter bluetoothAdapter;
  BleGattServer ble_gatt_server(&bluetoothAdapter, {});

  Uuid service_uuid;
  Uuid characteristic_uuid;
  const api::ble::GattCharacteristic::Permission permissions =
      api::ble::GattCharacteristic::Permission::kNone;
  const api::ble::GattCharacteristic::Property properties =
      api::ble::GattCharacteristic::Property::kNone;

  EXPECT_TRUE(ble_gatt_server
                  .CreateCharacteristic(service_uuid, characteristic_uuid,
                                        permissions, properties,
                                        ByteArray("any"))
                  .has_value());
}

TEST(BleV2GattServer, DISABLED_UpdateCharacteristic) {
  BluetoothAdapter bluetoothAdapter;
  BleGattServer ble_gatt_server(&bluetoothAdapter, {});

  Uuid service_uuid;
  Uuid characteristic_uuid;
  const api::ble::GattCharacteristic::Permission permissions =
      api::ble::GattCharacteristic::Permission::kNone;
  const api::ble::GattCharacteristic::Property properties =
      api::ble::GattCharacteristic::Property::kNone;

  auto gatt_characteristic = ble_gatt_server.CreateCharacteristic(
      service_uuid, characteristic_uuid, permissions, properties, ByteArray());
  ByteArray value;

  EXPECT_TRUE(
      ble_gatt_server.UpdateCharacteristic(gatt_characteristic.value(), value));
}

TEST(BleGattServerWriteHelpersTest, ReadBufferToStringHandlesNullEmptyAndData) {
  winrt::Windows::Storage::Streams::IBuffer null_buffer{nullptr};
  EXPECT_EQ(ReadBufferToString(null_buffer), "");

  winrt::Windows::Storage::Streams::Buffer empty_buffer(uint32_t{0});
  empty_buffer.Length(0);
  EXPECT_EQ(ReadBufferToString(empty_buffer), "");

  const std::string expected("\x00\x01\x7f\x80\xff" "abc", 8);
  winrt::Windows::Storage::Streams::Buffer data_buffer(expected.size());
  std::memcpy(data_buffer.data(), expected.data(), expected.size());
  data_buffer.Length(expected.size());
  EXPECT_EQ(ReadBufferToString(data_buffer), expected);
}

TEST(BleGattServerWriteHelpersTest, ScopedDeferralCompletesOnExitAndReset) {
  int first_completed = 0;
  int second_completed = 0;
  {
    gatt_server_internal::ScopedDeferral guard;
    guard.Reset(
        winrt::Windows::Foundation::Deferral([&]() { ++first_completed; }));
    EXPECT_EQ(first_completed, 0);

    guard.Reset(
        winrt::Windows::Foundation::Deferral([&]() { ++second_completed; }));
    EXPECT_EQ(first_completed, 1);
    EXPECT_EQ(second_completed, 0);
  }
  EXPECT_EQ(first_completed, 1);
  EXPECT_EQ(second_completed, 1);
}

TEST(BleGattServerWriteHelpersTest, ScopedDeferralReleaseTransfersOwnership) {
  int completed = 0;
  winrt::Windows::Foundation::Deferral released{nullptr};
  {
    gatt_server_internal::ScopedDeferral guard;
    guard.Reset(winrt::Windows::Foundation::Deferral([&]() { ++completed; }));
    released = guard.Release();
  }
  EXPECT_EQ(completed, 0);
  gatt_server_internal::CompleteWinRtDeferral(std::move(released));
  EXPECT_EQ(completed, 1);
}

TEST(BleGattServerWriteHelpersTest, WriteContextRespondCompletesDeferralOnce) {
  int completed = 0;
  gatt_server_internal::WriteContext context(
      /*request=*/nullptr,
      winrt::Windows::Foundation::Deferral([&]() { ++completed; }));
  context.Respond(absl::OkStatus());
  context.Respond(absl::InternalError("duplicate"));
  EXPECT_EQ(completed, 1);
}

TEST(BleGattServerWriteHelpersTest,
     WriteContextDestructorCompletesDeferralWhenDropped) {
  int completed = 0;
  {
    gatt_server_internal::WriteContext context(
        /*request=*/nullptr,
        winrt::Windows::Foundation::Deferral([&]() { ++completed; }));
  }
  EXPECT_EQ(completed, 1);
}

TEST(BleGattServerWriteHelpersTest, ValidateCharacteristicWriteEnforcesAccess) {
  EXPECT_EQ(gatt_server_internal::ValidateCharacteristicWrite(std::nullopt),
            gatt_server_internal::kAttUnlikelyError);

  api::ble::GattCharacteristic read_only;
  read_only.permission = api::ble::GattCharacteristic::Permission::kRead;
  EXPECT_EQ(gatt_server_internal::ValidateCharacteristicWrite(read_only),
            gatt_server_internal::kAttWriteNotPermitted);

  api::ble::GattCharacteristic writable;
  writable.permission = api::ble::GattCharacteristic::Permission::kWrite;
  EXPECT_EQ(gatt_server_internal::ValidateCharacteristicWrite(writable),
            std::nullopt);

  api::ble::GattCharacteristic read_write;
  read_write.permission = api::ble::GattCharacteristic::Permission::kRead |
                          api::ble::GattCharacteristic::Permission::kWrite;
  EXPECT_EQ(gatt_server_internal::ValidateCharacteristicWrite(read_write),
            std::nullopt);
}

TEST(BleGattServerWriteHelpersTest,
     ResolveRemoteDeviceIdExtractsMacAddressOrHashes) {
  EXPECT_EQ(gatt_server_internal::ResolveRemoteDeviceId(
                "BluetoothLE#BluetoothLE00:11:22:33:44:55-aa:bb:cc:dd:ee:ff"),
            0xaabbccddeeffULL);
  api::ble::BlePeripheral::UniqueId fallback1 =
      gatt_server_internal::ResolveRemoteDeviceId("unknown-device-id");
  api::ble::BlePeripheral::UniqueId fallback2 =
      gatt_server_internal::ResolveRemoteDeviceId("unknown-device-id");
  EXPECT_EQ(fallback1, fallback2);
}

}  // namespace
}  // namespace windows
}  // namespace nearby
