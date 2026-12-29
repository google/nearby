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

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/advertisement_read_result.h"
#include "connections/implementation/mediums/ble/ble_advertisement.h"
#include "connections/implementation/mediums/ble/ble_advertisement_header.h"
#include "connections/implementation/mediums/ble/ble_l2cap_packet.h"
#include "connections/implementation/mediums/ble/ble_socket.h"
#include "connections/implementation/mediums/ble/ble_utils.h"
#include "connections/implementation/mediums/ble/discovered_peripheral_callback.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/power_level.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/ble.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/uuid.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

using FeatureFlags = FeatureFlags::Flags;
using location::nearby::proto::connections::OperationResultCode;

MATCHER_P(HasErrorResultCode, value, "") {
  return testing::ExplainMatchResult(testing::Optional(value),
                                     arg.error().operation_result_code(),
                                     result_listener);
}

constexpr FeatureFlags kTestCases[] = {
    FeatureFlags{
        .enable_cancellation_flag = true,
    },
    FeatureFlags{
        .enable_cancellation_flag = false,
    },
};

constexpr absl::Duration kWaitDuration = absl::Milliseconds(1000);
constexpr int64_t kPeripheralLostTimeoutInMillis = 1000;
constexpr char kServiceIDA[] = "com.google.location.nearby.apps.test.a";
constexpr char kServiceIDB[] = "com.google.location.nearby.apps.test.b";
constexpr absl::string_view kAdvertisementString = "\x0a\x0b\x0c\x0d";
constexpr absl::string_view kAdvertisementStringB = "\x01\x02\x03\x04";
constexpr char kLocalEndpointId[] = "local_endpoint_id";
constexpr char kFastAdvertisementServiceUuid[] = "\xf3\xfe";

class BleTest : public testing::TestWithParam<FeatureFlags> {
 public:
  void SetUp() override {
    NearbyFlags::GetInstance().OverrideInt64FlagValue(
        config_package_nearby::nearby_connections_feature::
            kBlePeripheralLostTimeoutMillis,
        /*ms=*/kPeripheralLostTimeoutInMillis);
  }

  void TearDown() override {
    env_.Stop();
    env_.SetBleExtendedAdvertisementsAvailable(false);
    env_.SetFeatureFlags(FeatureFlags{});
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

 protected:
  std::optional<BlePeripheral> StartAdvertisingAndDiscoverPeripheral(
      Ble& ble_server, Ble& ble_client, const std::string& service_id,
      const ByteArray& advertisement_bytes) {
    if (!ble_server
             .StartAdvertising(service_id, PowerLevel::kHighPower,
                               Ble::AdvertisingType::kFast, advertisement_bytes)
             .has_value()) {
      return std::nullopt;
    }

    absl::Notification discovered_notification;
    BlePeripheral discovered_peripheral;
    if (!ble_client
             .StartScanning(
                 service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                 /*include_dct_advertisement=*/false,
                 mediums::DiscoveredPeripheralCallback{
                     .peripheral_discovered_cb =
                         [&discovered_notification, &discovered_peripheral](
                             BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                           discovered_peripheral = peripheral;
                           if (!discovered_notification.HasBeenNotified()) {
                             discovered_notification.Notify();
                           }
                         },
                 })
             .has_value()) {
      return std::nullopt;
    }
    if (!discovered_notification.WaitForNotificationWithTimeout(
            kWaitDuration) ||
        !discovered_peripheral.IsValid()) {
      return std::nullopt;
    }
    return discovered_peripheral;
  }

  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_P(BleTest, CanConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  BleSocket socket_for_server;
  EXPECT_TRUE(ble_server.StartAcceptingConnections(
      service_id, [&](BleSocket socket, const std::string&) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      }));

  ble_server.StartAdvertising(service_id, PowerLevel::kHighPower,
                              Ble::AdvertisingType::kFast, advertisement_bytes);

  BlePeripheral discovered_peripheral;
  ble_client.StartScanning(
      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&discovered_latch, &discovered_peripheral](
                  BlePeripheral peripheral, const std::string& service_id,
                  const ByteArray& advertisement_bytes,
                  bool fast_advertisement) {
                discovered_peripheral = peripheral;
                LOG(INFO) << "Discovered peripheral, fast advertisement="
                          << fast_advertisement;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  discovered_latch.WaitForNotificationWithTimeout(kWaitDuration);
  ASSERT_TRUE(discovered_peripheral.IsValid());

  CancellationFlag flag;
  ErrorOr<BleSocket> socket_for_client_result =
      ble_client.Connect(service_id, discovered_peripheral, &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  EXPECT_TRUE(socket_for_server.IsValid());
  EXPECT_TRUE(socket_for_client_result.has_value());
  EXPECT_TRUE(socket_for_client_result.value().IsValid());
  EXPECT_TRUE(socket_for_server.GetRemotePeripheral().IsValid());
  EXPECT_TRUE(socket_for_client_result.value().GetRemotePeripheral().IsValid());
  env_.Stop();
}

TEST_P(BleTest, CanConnect2) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  std::unique_ptr<mediums::BleSocket> socket_for_server;
  EXPECT_TRUE(ble_server.StartAcceptingConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      }));

  ble_server.StartAdvertising(service_id, PowerLevel::kHighPower,
                              Ble::AdvertisingType::kFast, advertisement_bytes);

  BlePeripheral discovered_peripheral;
  ble_client.StartScanning(
      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&discovered_latch, &discovered_peripheral](
                  BlePeripheral peripheral, const std::string& service_id,
                  const ByteArray& advertisement_bytes,
                  bool fast_advertisement) {
                discovered_peripheral = peripheral;
                LOG(INFO) << "Discovered peripheral, fast advertisement="
                          << fast_advertisement;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  discovered_latch.WaitForNotificationWithTimeout(kWaitDuration);
  ASSERT_TRUE(discovered_peripheral.IsValid());

  CancellationFlag flag;
  ErrorOr<std::unique_ptr<mediums::BleSocket>> socket_for_client_result =
      ble_client.Connect2(service_id, discovered_peripheral, &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  ASSERT_NE(socket_for_server, nullptr);
  EXPECT_TRUE(socket_for_server.get()->IsValid());
  ASSERT_TRUE(socket_for_client_result.has_value());
  EXPECT_TRUE(socket_for_client_result.value()->IsValid());
  EXPECT_TRUE(socket_for_server->GetRemotePeripheral().IsValid());
  EXPECT_TRUE(
      socket_for_client_result.value()->GetRemotePeripheral().IsValid());
  env_.Stop();
}

TEST_P(BleTest, CanCancelConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  BleSocket socket_for_server;
  EXPECT_TRUE(ble_server.StartAcceptingConnections(
      service_id, [&](BleSocket socket, const std::string&) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      }));

  ble_server.StartAdvertising(service_id, PowerLevel::kHighPower,
                              Ble::AdvertisingType::kFast, advertisement_bytes);

  BlePeripheral discovered_peripheral;
  ble_client.StartScanning(
      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&discovered_latch, &discovered_peripheral](
                  BlePeripheral peripheral, const std::string& service_id,
                  const ByteArray& advertisement_bytes,
                  bool fast_advertisement) {
                discovered_peripheral = peripheral;
                LOG(INFO) << "Discovered peripheral, fast advertisement="
                          << fast_advertisement;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(discovered_peripheral.IsValid());

  CancellationFlag flag(true);
  ErrorOr<BleSocket> socket_for_client_result =
      ble_client.Connect(service_id, discovered_peripheral, &flag);
  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    EXPECT_TRUE(socket_for_server.IsValid());
    EXPECT_TRUE(socket_for_client_result.has_value());
    EXPECT_TRUE(socket_for_client_result.value().IsValid());
    EXPECT_TRUE(socket_for_server.GetRemotePeripheral().IsValid());
    EXPECT_TRUE(
        socket_for_client_result.value().GetRemotePeripheral().IsValid());
  } else {
    EXPECT_FALSE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    EXPECT_FALSE(socket_for_server.IsValid());
    EXPECT_TRUE(socket_for_client_result.has_error());
  }
  env_.Stop();
}

TEST_P(BleTest, CanCancelConnect2) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  std::unique_ptr<mediums::BleSocket> socket_for_server;
  EXPECT_TRUE(ble_server.StartAcceptingConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      }));

  ble_server.StartAdvertising(service_id, PowerLevel::kHighPower,
                              Ble::AdvertisingType::kFast, advertisement_bytes);

  BlePeripheral discovered_peripheral;
  ble_client.StartScanning(
      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&discovered_latch, &discovered_peripheral](
                  BlePeripheral peripheral, const std::string& service_id,
                  const ByteArray& advertisement_bytes,
                  bool fast_advertisement) {
                discovered_peripheral = peripheral;
                LOG(INFO) << "Discovered peripheral, fast advertisement="
                          << fast_advertisement;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(discovered_peripheral.IsValid());

  CancellationFlag flag(true);
  ErrorOr<std::unique_ptr<mediums::BleSocket>> socket_for_client_result =
      ble_client.Connect2(service_id, discovered_peripheral, &flag);
  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    ASSERT_NE(socket_for_server, nullptr);
    EXPECT_TRUE(socket_for_server.get()->IsValid());
    EXPECT_TRUE(socket_for_client_result.has_value());
    EXPECT_TRUE(socket_for_server.get()->GetRemotePeripheral().IsValid());
    EXPECT_TRUE(
        socket_for_client_result.value()->GetRemotePeripheral().IsValid());
  } else {
    EXPECT_FALSE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    ASSERT_EQ(socket_for_server, nullptr);
    EXPECT_TRUE(socket_for_client_result.has_error());
  }
  env_.Stop();
}

// TODO: b/419654808 - Enable this test when L2CAP connection refactor is fully
// supported.
TEST_P(BleTest, DISABLED_CanConnectOverL2capRefactored) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  std::unique_ptr<mediums::BleSocket> socket_for_server;
  auto result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      });
  if (!result.has_value()) {
    GTEST_SKIP() << "L2CAP not supported";
  }

  ble_server.StartAdvertising(service_id, PowerLevel::kHighPower,
                              Ble::AdvertisingType::kFast, advertisement_bytes);

  BlePeripheral discovered_peripheral;
  ble_client.StartScanning(
      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&discovered_latch, &discovered_peripheral](
                  BlePeripheral peripheral, const std::string& service_id,
                  const ByteArray& advertisement_bytes,
                  bool fast_advertisement) {
                discovered_peripheral = peripheral;
                LOG(INFO) << "Discovered peripheral, fast advertisement="
                          << fast_advertisement;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  discovered_latch.WaitForNotificationWithTimeout(kWaitDuration);
  ASSERT_TRUE(discovered_peripheral.IsValid());

  CancellationFlag flag;
  ErrorOr<std::unique_ptr<mediums::BleSocket>> socket_for_client_result =
      ble_client.ConnectOverL2cap2(service_id, discovered_peripheral, &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  ASSERT_NE(socket_for_server, nullptr);
  EXPECT_TRUE(socket_for_server->IsValid());
  EXPECT_TRUE(socket_for_client_result.has_value());
  EXPECT_NE(socket_for_client_result.value(), nullptr);
  EXPECT_TRUE(socket_for_client_result.value()->IsValid());
  EXPECT_TRUE(socket_for_server->GetRemotePeripheral().IsValid());
  EXPECT_TRUE(
      socket_for_client_result.value()->GetRemotePeripheral().IsValid());
  env_.Stop();
}

INSTANTIATE_TEST_SUITE_P(ParametrisedBleTest, BleTest,
                         ::testing::ValuesIn(kTestCases));

TEST_F(BleTest, CanConstructValidObject) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);

  EXPECT_TRUE(ble_a.IsMediumValid());
  EXPECT_TRUE(ble_a.IsAvailable());
  EXPECT_TRUE(ble_b.IsMediumValid());
  EXPECT_TRUE(ble_b.IsAvailable());
  EXPECT_NE(&radio_a.GetBluetoothAdapter(), &radio_b.GetBluetoothAdapter());
  env_.Stop();
}

TEST_F(BleTest, CanNotStartAdvertisingWithEmptyAdvertisementBytes) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Enable();
  ByteArray advertisement_bytes;

  EXPECT_FALSE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                      Ble::AdvertisingType::kRegular,
                                      advertisement_bytes));
  env_.Stop();
}

TEST_F(BleTest, CanNotStartAdvertisingWhenRadioNotEnabled) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Disable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);

  EXPECT_FALSE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                      Ble::AdvertisingType::kRegular,
                                      advertisement_bytes));
  env_.Stop();
}

TEST_F(BleTest, CanStartAdvertisingWithDifferentPowerLevels) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);

  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kLowPower,
                                     Ble::AdvertisingType::kRegular,
                                     advertisement_bytes));
  EXPECT_TRUE(ble_a.StopAdvertising(kServiceIDA));
  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kRegular,
                                     advertisement_bytes));
  EXPECT_TRUE(ble_a.StopAdvertising(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, CanStartAdvertisingWithDifferentAdvertisingTypes) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);

  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kRegular,
                                     advertisement_bytes));
  EXPECT_TRUE(ble_a.StopAdvertising(kServiceIDA));
  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kFast,
                                     advertisement_bytes));
  EXPECT_TRUE(ble_a.StopAdvertising(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, CanStartFastAdvertising) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;

  ble_b.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_TRUE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      });

  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kFast,
                                     advertisement_bytes));
  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_a.StopAdvertising(kServiceIDA));
  ble_b.StopScanning(kServiceIDA);
  env_.Stop();
}

TEST_F(BleTest, CanStartFastScanning) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kFast, advertisement_bytes);

  EXPECT_TRUE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_TRUE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ble_b.StopAdvertising(kServiceIDA);
  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, CanStartAdvertising) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;

  ble_b.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      });

  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kRegular,
                                     advertisement_bytes));
  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_a.StopAdvertising(kServiceIDA));
  ble_b.StopScanning(kServiceIDA);
  env_.Stop();
}

TEST_F(BleTest, CanStartScanning) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  EXPECT_TRUE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ble_b.StopAdvertising(kServiceIDA);
  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, CanNotStartScanningWhenRadioNotEnabled) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Disable();

  EXPECT_FALSE(ble_a.StartScanning(kServiceIDA, Pcp::kP2pPointToPoint,
                                   PowerLevel::kHighPower,
                                   /*include_dct_advertisement=*/false,
                                   mediums::DiscoveredPeripheralCallback{}));
  env_.Stop();
}

TEST_F(BleTest, CanNotStartAcceptingConnectionsWhenRadioNotEnabled) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Disable();

  EXPECT_THAT(ble_a.StartAcceptingConnections(
                  kServiceIDA, Ble::AcceptedConnectionCallback()),
              HasErrorResultCode(
                  OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL));
  EXPECT_THAT(ble_a.StartAcceptingConnections(
                  kServiceIDA, Ble::AcceptedConnectionCallback2()),
              HasErrorResultCode(
                  OperationResultCode::MISCELLEANEOUS_BT_SYSTEM_SERVICE_NULL));
  env_.Stop();
}

TEST_F(BleTest, CanNotStartAcceptingConnectionsWithEmptyServiceId) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Enable();

  EXPECT_THAT(
      ble_a.StartAcceptingConnections("", Ble::AcceptedConnectionCallback()),
      HasErrorResultCode(
          OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING));
  EXPECT_THAT(
      ble_a.StartAcceptingConnections("", Ble::AcceptedConnectionCallback2()),
      HasErrorResultCode(
          OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING));
  env_.Stop();
}

TEST_F(BleTest, CanStartScanningWithDifferentPowerLevels) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a(radio_a);
  radio_a.Enable();

  EXPECT_TRUE(ble_a.StartScanning(kServiceIDA, Pcp::kP2pPointToPoint,
                                  PowerLevel::kLowPower,
                                  /*include_dct_advertisement=*/false,
                                  mediums::DiscoveredPeripheralCallback{}));
  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));
  EXPECT_TRUE(ble_a.StartScanning(kServiceIDA, Pcp::kP2pPointToPoint,
                                  PowerLevel::kHighPower,
                                  /*include_dct_advertisement=*/false,
                                  mediums::DiscoveredPeripheralCallback{}));
  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, CanNotConnectWithInvalidPeripheral) {
  env_.Start();
  BluetoothRadio radio_client;
  Ble ble_client{radio_client};
  radio_client.Enable();
  std::string service_id(kServiceIDA);
  BlePeripheral invalid_peripheral;
  CancellationFlag flag;

  ErrorOr<BleSocket> socket_for_client_result =
      ble_client.Connect(service_id, invalid_peripheral, &flag);
  EXPECT_TRUE(socket_for_client_result.has_error());
  env_.Stop();
}

TEST_F(BleTest, CanNotConnectWithEmptyServiceId) {
  env_.Start();
  BluetoothRadio radio_client;
  Ble ble_client{radio_client};
  radio_client.Enable();
  std::string empty_service_id;
  BlePeripheral peripheral;
  CancellationFlag flag;

  ErrorOr<BleSocket> socket_for_client_result =
      ble_client.Connect(empty_service_id, peripheral, &flag);
  EXPECT_TRUE(socket_for_client_result.has_error());
  env_.Stop();
}

TEST_F(BleTest, CanStartStopMultipleScanningWithDifferentServiceIds) {
  env_.Start();
  BluetoothRadio radio;
  Ble ble(radio);
  radio.Enable();

  EXPECT_TRUE(ble.StartScanning(kServiceIDA, Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/false,
                                mediums::DiscoveredPeripheralCallback{}));
  EXPECT_TRUE(ble.StartScanning(kServiceIDB, Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/false,
                                mediums::DiscoveredPeripheralCallback{}));
  EXPECT_TRUE(ble.StopScanning(kServiceIDA));

  EXPECT_TRUE(ble.StartScanning(kServiceIDA, Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/false,
                                mediums::DiscoveredPeripheralCallback{}));
  EXPECT_TRUE(ble.StopScanning(kServiceIDA));
  EXPECT_TRUE(ble.StopScanning(kServiceIDB));
  env_.Stop();
}

TEST_F(BleTest, DestructWorksForStartAdvertisingAndScanningWithoutStop) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);

  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);

  // Device A starts advertising with service IDA and IDB.
  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kFast,
                                     advertisement_bytes));
  EXPECT_TRUE(ble_a.StartAdvertising(kServiceIDB, PowerLevel::kHighPower,
                                     Ble::AdvertisingType::kFast,
                                     advertisement_bytes));

  // Device B starts scanning with service IDA and IDB
  EXPECT_TRUE(ble_b.StartScanning(kServiceIDA, Pcp::kP2pPointToPoint,
                                  PowerLevel::kHighPower,
                                  /*include_dct_advertisement=*/false,
                                  mediums::DiscoveredPeripheralCallback{}));
  EXPECT_TRUE(ble_b.StartScanning(kServiceIDB, Pcp::kP2pPointToPoint,
                                  PowerLevel::kHighPower,
                                  /*include_dct_advertisement=*/false,
                                  mediums::DiscoveredPeripheralCallback{}));
  env_.Stop();
}

TEST_F(BleTest, StartFastScanningDiscoverAndLostPeripheral) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  absl::Notification lost_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kFast, advertisement_bytes);

  ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_TRUE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch](BlePeripheral peripheral,
                            const std::string& service_id,
                            const ByteArray& advertisement_bytes,
                            bool fast_advertisement) {
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      });

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ble_b.StopAdvertising(kServiceIDA);

  // Wait for a while (2 times delay) to let the alarm occur twice and
  // `ProcessLostGattAdvertisements` twice to lost periperal.
  SystemClock::Sleep(absl::Milliseconds(kPeripheralLostTimeoutInMillis) * 2);

  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ble_a.StopScanning(kServiceIDA);
  env_.Stop();
}

TEST_F(BleTest, StartFastScanningDiscoverButNoPeripheralLostAfterStopScanning) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  absl::Notification lost_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kFast, advertisement_bytes);

  ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_TRUE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch](BlePeripheral peripheral,
                            const std::string& service_id,
                            const ByteArray& advertisement_bytes,
                            bool fast_advertisement) {
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      });

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ble_b.StopAdvertising(kServiceIDA);
  ble_a.StopScanning(kServiceIDA);

  // Don't receive lost peripheral callback because we have stopped scanning and
  // cancelled the alarm.
  EXPECT_FALSE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));

  env_.Stop();
}

TEST_F(BleTest, StartScanningDiscoverAndLostPeripheral) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  absl::Notification lost_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch](BlePeripheral peripheral,
                            const std::string& service_id,
                            const ByteArray& advertisement_bytes,
                            bool fast_advertisement) {
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      });

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ble_b.StopAdvertising(kServiceIDA);

  // Wait for a while (2 times delay) to let the alarm occur twice and
  // `ProcessLostGattAdvertisements` twice to lost periperal.
  SystemClock::Sleep(absl::Milliseconds(kPeripheralLostTimeoutInMillis) * 2);

  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ble_a.StopScanning(kServiceIDA);
  env_.Stop();
}

TEST_F(BleTest, StartScanningDiscoverButNoPeripheralLostAfterStopScanning) {
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  absl::Notification lost_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch](BlePeripheral peripheral,
                            const std::string& service_id,
                            const ByteArray& advertisement_bytes,
                            bool fast_advertisement) {
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      });

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ble_b.StopAdvertising(kServiceIDA);
  ble_a.StopScanning(kServiceIDA);

  // Don't receive lost peripheral callback because we have stopped scanning and
  // cancelled the alarm.
  EXPECT_FALSE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));

  env_.Stop();
}

TEST_F(BleTest, CanStartAndStopLegacyAdvertising) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a{radio_a};
  radio_a.Enable();
  std::string service_id(kServiceIDA);
  EXPECT_TRUE(ble_a.StartLegacyAdvertising(service_id, kLocalEndpointId,
                                           kFastAdvertisementServiceUuid));
  EXPECT_FALSE(ble_a.IsAdvertising(service_id));
  EXPECT_TRUE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  EXPECT_TRUE(ble_a.StopLegacyAdvertising(service_id));
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  env_.Stop();
}

TEST_F(BleTest, CanNotStartLegacyAdvertisingWhenRadioNotEnabled) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a{radio_a};
  radio_a.Disable();
  std::string service_id(kServiceIDA);
  EXPECT_FALSE(ble_a.StartLegacyAdvertising(service_id, kLocalEndpointId,
                                            kFastAdvertisementServiceUuid));
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  env_.Stop();
}

TEST_F(BleTest, CanNotStopLegacyAdvertisingForNonExistingServiceId) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a{radio_a};
  radio_a.Enable();
  std::string service_id(kServiceIDA);
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  EXPECT_FALSE(ble_a.StopLegacyAdvertising(service_id));
  EXPECT_TRUE(ble_a.StartLegacyAdvertising(service_id, kLocalEndpointId,
                                           kFastAdvertisementServiceUuid));
  EXPECT_TRUE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  EXPECT_TRUE(ble_a.StopLegacyAdvertising(service_id));
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  env_.Stop();
}

TEST_F(BleTest, StartLegacyAdvertisingNotBlockedByRegularAdvertising) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a{radio_a};
  radio_a.Enable();
  std::string service_id(kServiceIDA);
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);

  ble_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);
  EXPECT_TRUE(ble_a.IsAdvertising(service_id));
  EXPECT_TRUE(ble_a.StartLegacyAdvertising(service_id, kLocalEndpointId,
                                           kFastAdvertisementServiceUuid));
  EXPECT_TRUE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  ble_a.StopAdvertising(kServiceIDA);
  env_.Stop();
}

TEST_F(BleTest, DuplicateStartLegacyAdvertisingReturnsFalse) {
  env_.Start();
  BluetoothRadio radio_a;
  Ble ble_a{radio_a};
  radio_a.Enable();
  std::string service_id(kServiceIDA);
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  EXPECT_TRUE(ble_a.StartLegacyAdvertising(service_id, kLocalEndpointId,
                                           kFastAdvertisementServiceUuid));
  EXPECT_TRUE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  EXPECT_FALSE(ble_a.StartLegacyAdvertising(service_id, kLocalEndpointId,
                                            kFastAdvertisementServiceUuid));
  EXPECT_TRUE(ble_a.StopLegacyAdvertising(service_id));
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(service_id));
  env_.Stop();
}

TEST_F(BleTest, HandleLegacyAdvertising) {
  env_.SetFeatureFlags(
      {FeatureFlags{.enable_invoking_legacy_device_discovered_cb = true}});
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification legacy_device_found_latch;

  ble_b.StartLegacyAdvertising(kServiceIDA, kLocalEndpointId,
                               kFastAdvertisementServiceUuid);
  EXPECT_FALSE(ble_a.IsAdvertisingForLegacyDevice(kServiceIDA));
  std::string legacy_service_id("NearbySharing");
  EXPECT_TRUE(ble_a.StartScanning(
      legacy_service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [](BlePeripheral peripheral, const std::string& service_id,
                 const ByteArray& advertisement_bytes,
                 bool fast_advertisement) {
                FAIL() << "Legacy device shouldn't be reported here.";
              },
          .legacy_device_discovered_cb =
              [&legacy_device_found_latch]() {
                if (!legacy_device_found_latch.HasBeenNotified()) {
                  legacy_device_found_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(
      legacy_device_found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ble_b.StopAdvertising(kServiceIDA);
  EXPECT_TRUE(ble_a.StopScanning(legacy_service_id));
  env_.Stop();
}

TEST_F(BleTest, CanStartAsyncScanning) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  EXPECT_TRUE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ble_b.StopAdvertising(kServiceIDA);
  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, StartAsyncScanningWithPlatformErrors) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  // Disable radio a to simulate platform error.
  radio_a.Disable();
  EXPECT_FALSE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      }));

  radio_a.Enable();
  EXPECT_TRUE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ble_b.StopAdvertising(kServiceIDA);

  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));

  // Should return false the second time, as we removed service ID from the map.
  EXPECT_FALSE(ble_a.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, StartAsyncScanningDiscoverAndLostPeripheral) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  absl::Notification lost_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  EXPECT_TRUE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch](BlePeripheral peripheral,
                            const std::string& service_id,
                            const ByteArray& advertisement_bytes,
                            bool fast_advertisement) {
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_b.StopAdvertising(kServiceIDA));

  // Wait for a while (2 times delay) to let the alarm occur twice and
  // `ProcessLostGattAdvertisements` twice to lost periperal.
  SystemClock::Sleep(absl::Milliseconds(kPeripheralLostTimeoutInMillis) * 2);

  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest,
       StartAsyncScanningDiscoverButNoPeripheralLostAfterStopScanning) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_a;
  BluetoothRadio radio_b;
  Ble ble_a(radio_a);
  Ble ble_b(radio_b);
  radio_a.Enable();
  radio_b.Enable();
  auto advertisement_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  absl::Notification lost_latch;

  ble_b.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                         Ble::AdvertisingType::kRegular, advertisement_bytes);

  EXPECT_TRUE(ble_a.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch](BlePeripheral peripheral,
                             const std::string& service_id,
                             const ByteArray& advertisement_bytes,
                             bool fast_advertisement) {
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch.HasBeenNotified()) {
                  found_latch.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch](BlePeripheral peripheral,
                            const std::string& service_id,
                            const ByteArray& advertisement_bytes,
                            bool fast_advertisement) {
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      }));

  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_b.StopAdvertising(kServiceIDA));
  EXPECT_TRUE(ble_a.StopScanning(kServiceIDA));

  // Don't receive lost peripheral callback because we have stopped scanning and
  // cancelled the alarm.
  EXPECT_FALSE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));

  env_.Stop();
}

TEST_F(BleTest, CanStartStopMultipleAsyncScanningWithDifferentServiceIds) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_scanner;
  BluetoothRadio radio_advertiser_a;
  BluetoothRadio radio_advertiser_b;
  Ble ble_scanner(radio_scanner);
  Ble ble_advertiser_a(radio_advertiser_a);
  Ble ble_advertiser_b(radio_advertiser_b);
  radio_scanner.Enable();
  radio_advertiser_a.Enable();
  radio_advertiser_b.Enable();
  auto advertisement_bytes_a = ByteArray::FromStringView(kAdvertisementString);
  auto advertisement_bytes_b = ByteArray::FromStringView(kAdvertisementStringB);
  absl::Notification found_latch_a;
  absl::Notification found_latch_b;

  ble_advertiser_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_a);
  ble_advertiser_b.StartAdvertising(kServiceIDB, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_b);

  ble_scanner.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch_a](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                EXPECT_EQ(service_id, kServiceIDA);
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch_a.HasBeenNotified()) {
                  found_latch_a.Notify();
                }
              },
      });

  ble_scanner.StartScanning(
      kServiceIDB, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch_b](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                EXPECT_EQ(service_id, kServiceIDB);
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch_b.HasBeenNotified()) {
                  found_latch_b.Notify();
                }
              },
      });

  EXPECT_TRUE(found_latch_a.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(found_latch_b.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDA));
  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDB));
  env_.Stop();
}

TEST_F(BleTest, StartMultipleAsyncScanningDiscoverAndLostPeripheral) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_scanner;
  BluetoothRadio radio_advertiser_a;
  BluetoothRadio radio_advertiser_b;
  Ble ble_scanner(radio_scanner);
  Ble ble_advertiser_a(radio_advertiser_a);
  Ble ble_advertiser_b(radio_advertiser_b);
  radio_scanner.Enable();
  radio_advertiser_a.Enable();
  radio_advertiser_b.Enable();
  auto advertisement_bytes_a = ByteArray::FromStringView(kAdvertisementString);
  auto advertisement_bytes_b = ByteArray::FromStringView(kAdvertisementStringB);
  absl::Notification found_latch_a;
  absl::Notification found_latch_b;
  absl::Notification lost_latch_a;
  absl::Notification lost_latch_b;

  ble_advertiser_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_a);
  ble_advertiser_b.StartAdvertising(kServiceIDB, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_b);

  ble_scanner.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch_a](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                EXPECT_EQ(service_id, kServiceIDA);
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch_a.HasBeenNotified()) {
                  found_latch_a.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch_a](BlePeripheral peripheral,
                              const std::string& service_id,
                              const ByteArray& advertisement_bytes,
                              bool fast_advertisement) {
                EXPECT_EQ(service_id, kServiceIDA);
                EXPECT_FALSE(fast_advertisement);
                if (!lost_latch_a.HasBeenNotified()) {
                  lost_latch_a.Notify();
                }
              },
      });

  ble_scanner.StartScanning(
      kServiceIDB, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch_b](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                EXPECT_EQ(service_id, kServiceIDB);
                EXPECT_FALSE(fast_advertisement);
                if (!found_latch_b.HasBeenNotified()) {
                  found_latch_b.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch_b](BlePeripheral peripheral,
                              const std::string& service_id,
                              const ByteArray& advertisement_bytes,
                              bool fast_advertisement) {
                EXPECT_EQ(service_id, kServiceIDB);
                EXPECT_FALSE(fast_advertisement);
                if (!lost_latch_b.HasBeenNotified()) {
                  lost_latch_b.Notify();
                }
              },
      });

  EXPECT_TRUE(found_latch_a.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(found_latch_b.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_advertiser_a.StopAdvertising(kServiceIDA));

  // Wait for a while (2 times delay) to let the alarm occur twice and
  // `ProcessLostGattAdvertisements` twice to lost periperal.
  SystemClock::Sleep(absl::Milliseconds(kPeripheralLostTimeoutInMillis) * 2);

  EXPECT_TRUE(lost_latch_a.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_advertiser_b.StopAdvertising(kServiceIDB));

  // Wait for a while (2 times delay) to let the alarm occur twice and
  // `ProcessLostGattAdvertisements` twice to lost periperal.
  SystemClock::Sleep(absl::Milliseconds(kPeripheralLostTimeoutInMillis) * 2);

  EXPECT_TRUE(lost_latch_b.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDA));
  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDB));
  env_.Stop();
}

TEST_F(BleTest,
       StopOneAsyncScanningSessionDoesNotCancelLostAlarmForOtherSessions) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_scanner;
  BluetoothRadio radio_advertiser_a;
  BluetoothRadio radio_advertiser_b;
  radio_scanner.Enable();
  radio_advertiser_a.Enable();
  radio_advertiser_b.Enable();
  auto advertisement_bytes_a = ByteArray::FromStringView(kAdvertisementString);
  auto advertisement_bytes_b = ByteArray::FromStringView(kAdvertisementStringB);
  absl::Notification found_latch_a;
  absl::Notification found_latch_b;
  absl::Notification lost_called_a;
  absl::Notification lost_latch_b;
  Ble ble_scanner(radio_scanner);
  Ble ble_advertiser_a(radio_advertiser_a);
  Ble ble_advertiser_b(radio_advertiser_b);

  ble_advertiser_a.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_a);
  ble_advertiser_b.StartAdvertising(kServiceIDB, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_b);

  ble_scanner.StartScanning(
      kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch_a](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                if (!found_latch_a.HasBeenNotified()) {
                  found_latch_a.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_called_a](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                if (!lost_called_a.HasBeenNotified()) {
                  lost_called_a.Notify();
                }
              },
      });

  ble_scanner.StartScanning(
      kServiceIDB, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&found_latch_b](BlePeripheral peripheral,
                               const std::string& service_id,
                               const ByteArray& advertisement_bytes,
                               bool fast_advertisement) {
                if (!found_latch_b.HasBeenNotified()) {
                  found_latch_b.Notify();
                }
              },
          .peripheral_lost_cb =
              [&lost_latch_b](BlePeripheral peripheral,
                              const std::string& service_id,
                              const ByteArray& advertisement_bytes,
                              bool fast_advertisement) {
                if (!lost_latch_b.HasBeenNotified()) {
                  lost_latch_b.Notify();
                }
              },
      });

  ASSERT_TRUE(found_latch_a.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(found_latch_b.WaitForNotificationWithTimeout(kWaitDuration));

  // Stop scanning for service A only.
  ASSERT_TRUE(ble_scanner.StopScanning(kServiceIDA));

  // Stop both advertisers. Service A must not receive a lost callback after
  // stopping, while the lost alarm must remain active for service B.
  ASSERT_TRUE(ble_advertiser_a.StopAdvertising(kServiceIDA));
  ASSERT_TRUE(ble_advertiser_b.StopAdvertising(kServiceIDB));

  // Wait to allow the recurring lost alarm to process lost advertisements.
  SystemClock::Sleep(absl::Milliseconds(kPeripheralLostTimeoutInMillis) * 2);

  // Service B should still receive the peripheral lost callback.
  EXPECT_TRUE(lost_latch_b.WaitForNotificationWithTimeout(kWaitDuration));

  // StopScanning acquires Ble::mutex_, ensuring the in-flight lost sweep has
  // completed before checking whether service A's lost callback ran.
  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDB));
  EXPECT_FALSE(lost_called_a.HasBeenNotified());
  env_.Stop();
}

TEST_F(BleTest,
       StopAsyncScanningStopsTrackingDiscoveredPeripheralsForStoppedService) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_scanner;
  BluetoothRadio radio_advertiser_a_1;
  BluetoothRadio radio_advertiser_a_2;
  BluetoothRadio radio_advertiser_b;
  radio_scanner.Enable();
  radio_advertiser_a_1.Enable();
  radio_advertiser_a_2.Enable();
  radio_advertiser_b.Enable();

  ByteArray advertisement_bytes_a_1 =
      ByteArray::FromStringView(kAdvertisementString);
  ByteArray advertisement_bytes_a_2 = ByteArray::FromStringView("\x05\x06\x07");
  ByteArray advertisement_bytes_b =
      ByteArray::FromStringView(kAdvertisementStringB);

  absl::Notification found_latch_a_1;
  absl::Notification unexpected_discovery_a;
  absl::Notification found_latch_b;
  Ble ble_scanner(radio_scanner);
  Ble ble_advertiser_a_1(radio_advertiser_a_1);
  Ble ble_advertiser_a_2(radio_advertiser_a_2);
  Ble ble_advertiser_b(radio_advertiser_b);

  ASSERT_TRUE(
      ble_scanner
          .StartScanning(
              kServiceIDA, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              mediums::DiscoveredPeripheralCallback{
                  .peripheral_discovered_cb =
                      [&found_latch_a_1, &unexpected_discovery_a](
                          BlePeripheral peripheral,
                          const std::string& service_id,
                          const ByteArray& advertisement_bytes,
                          bool fast_advertisement) {
                        if (!found_latch_a_1.HasBeenNotified()) {
                          found_latch_a_1.Notify();
                        } else if (!unexpected_discovery_a.HasBeenNotified()) {
                          unexpected_discovery_a.Notify();
                        }
                      },
              })
          .has_value());

  ASSERT_TRUE(ble_scanner
                  .StartScanning(
                      kServiceIDB, Pcp::kP2pPointToPoint,
                      PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&found_latch_b](
                                  BlePeripheral peripheral,
                                  const std::string& service_id,
                                  const ByteArray& advertisement_bytes,
                                  bool fast_advertisement) {
                                if (!found_latch_b.HasBeenNotified()) {
                                  found_latch_b.Notify();
                                }
                              },
                      })
                  .has_value());

  ASSERT_TRUE(ble_advertiser_a_1
                  .StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_a_1)
                  .has_value());

  ASSERT_TRUE(found_latch_a_1.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_FALSE(unexpected_discovery_a.HasBeenNotified());

  // Stop async scanning for service A while service B continues scanning on the
  // shared Copresence service UUID.
  ASSERT_TRUE(ble_scanner.StopScanning(kServiceIDA));

  // Advertise a new peripheral for service A followed by a peripheral for
  // service B. Waiting for service B's discovery deterministically flushes
  // MediumEnvironment and Ble's serial executor.
  ASSERT_TRUE(ble_advertiser_a_2
                  .StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_a_2)
                  .has_value());
  ASSERT_TRUE(ble_advertiser_b
                  .StartAdvertising(kServiceIDB, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_b)
                  .has_value());

  EXPECT_TRUE(found_latch_b.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_FALSE(unexpected_discovery_a.HasBeenNotified());

  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDB));
  env_.Stop();
}

TEST_F(BleTest, StartAsyncScanningReturnsErrorAndDoesNotTrackOnNullSession) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_scanner;
  BluetoothRadio radio_advertiser_a;
  BluetoothRadio radio_advertiser_b;
  radio_scanner.Enable();
  radio_advertiser_a.Enable();
  radio_advertiser_b.Enable();

  ByteArray advertisement_bytes_a =
      ByteArray::FromStringView(kAdvertisementString);
  ByteArray advertisement_bytes_b =
      ByteArray::FromStringView(kAdvertisementStringB);
  absl::Notification found_latch_a;
  absl::Notification discovered_b;
  Ble ble_scanner(radio_scanner);
  Ble ble_advertiser_a(radio_advertiser_a);
  Ble ble_advertiser_b(radio_advertiser_b);

  ASSERT_TRUE(ble_scanner
                  .StartScanning(
                      kServiceIDA, Pcp::kP2pPointToPoint,
                      PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&found_latch_a](
                                  BlePeripheral peripheral,
                                  const std::string& service_id,
                                  const ByteArray& advertisement_bytes,
                                  bool fast_advertisement) {
                                if (!found_latch_a.HasBeenNotified()) {
                                  found_latch_a.Notify();
                                }
                              },
                      })
                  .has_value());

  env_.SetFailBleStartScanning(true);
  ErrorOr<bool> start_result = ble_scanner.StartScanning(
      kServiceIDB, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/false,
      mediums::DiscoveredPeripheralCallback{
          .peripheral_discovered_cb =
              [&discovered_b](BlePeripheral peripheral,
                              const std::string& service_id,
                              const ByteArray& advertisement_bytes,
                              bool fast_advertisement) {
                if (!discovered_b.HasBeenNotified()) {
                  discovered_b.Notify();
                }
              },
      });
  ASSERT_FALSE(start_result.has_value());
  EXPECT_THAT(
      start_result,
      HasErrorResultCode(OperationResultCode::CONNECTIVITY_BLE_SCAN_FAILURE));
  EXPECT_FALSE(ble_scanner.IsScanning(kServiceIDB));

  env_.SetFailBleStartScanning(false);
  ASSERT_TRUE(ble_advertiser_b
                  .StartAdvertising(kServiceIDB, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_b)
                  .has_value());
  ASSERT_TRUE(ble_advertiser_a
                  .StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes_a)
                  .has_value());

  EXPECT_TRUE(found_latch_a.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_FALSE(discovered_b.HasBeenNotified());

  EXPECT_TRUE(ble_scanner.StopScanning(kServiceIDA));
  env_.Stop();
}

TEST_F(BleTest, DestructWorksForStartAsyncScanningWithoutStop) {
  env_.SetFeatureFlags({FeatureFlags{.enable_ble_v2_async_scanning = true}});
  env_.Start();
  BluetoothRadio radio_advertiser;
  BluetoothRadio radio_scanner;
  radio_advertiser.Enable();
  radio_scanner.Enable();
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch_a;

  Ble ble_advertiser(radio_advertiser);
  ASSERT_TRUE(ble_advertiser
                  .StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes)
                  .has_value());

  {
    Ble ble_scanner(radio_scanner);
    ASSERT_TRUE(ble_scanner
                    .StartScanning(
                        kServiceIDA, Pcp::kP2pPointToPoint,
                        PowerLevel::kHighPower,
                        /*include_dct_advertisement=*/false,
                        mediums::DiscoveredPeripheralCallback{
                            .peripheral_discovered_cb =
                                [&found_latch_a](
                                    BlePeripheral peripheral,
                                    const std::string& service_id,
                                    const ByteArray& advertisement_bytes,
                                    bool fast_advertisement) {
                                  if (!found_latch_a.HasBeenNotified()) {
                                    found_latch_a.Notify();
                                  }
                                },
                        })
                    .has_value());
    ASSERT_TRUE(ble_scanner
                    .StartScanning(kServiceIDB, Pcp::kP2pPointToPoint,
                                   PowerLevel::kHighPower,
                                   /*include_dct_advertisement=*/false,
                                   mediums::DiscoveredPeripheralCallback{})
                    .has_value());
    ASSERT_TRUE(found_latch_a.WaitForNotificationWithTimeout(kWaitDuration));
    // Drain MediumEnvironment so both async StartScanning registrations finish
    // before ble_scanner is destroyed.
    env_.Sync();
  }

  env_.Stop();
}

TEST_F(BleTest, RetrieveBlePeripheralIdFromNativeId) {
  env_.Start();
  BluetoothRadio radio;
  MacAddress mac_address = radio.GetBluetoothAdapter().GetAddress();
  Ble ble(radio);
  env_.Sync(false);
  EXPECT_TRUE(ble.RetrieveBlePeripheralFromNativeId(mac_address.ToString())
                  .has_value());

  EXPECT_FALSE(
      ble.RetrieveBlePeripheralFromNativeId("FF:FF:FF:FF:FF:DE").has_value());
  env_.Stop();
}

TEST_F(BleTest, StartAcceptingL2capConnectionsSurvivesInvalidPacketsAndEof) {
  env_.Start();
  env_.SetBleL2capAvailable(true);
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);
  absl::Notification accept_notification;

  std::unique_ptr<mediums::BleSocket> socket_for_server;
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        socket_for_server = std::move(socket);
        accept_notification.Notify();
      });
  ASSERT_TRUE(psm_result.has_value());

  std::optional<BlePeripheral> discovered_peripheral =
      StartAdvertisingAndDiscoverPeripheral(ble_server, ble_client, service_id,
                                            advertisement_bytes);
  ASSERT_TRUE(discovered_peripheral.has_value());
  discovered_peripheral->SetPsm(psm_result.value());

  CancellationFlag flag;

  // 1. Immediate EOF without sending any command byte.
  ErrorOr<BleL2capSocket> eof_client =
      ble_client.ConnectOverL2cap(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(eof_client.has_value());
  EXPECT_TRUE(eof_client.value().Close().Ok());

  // 2. Truncated kRequestAdvertisement packet (1 byte followed by EOF).
  ErrorOr<BleL2capSocket> truncated_client =
      ble_client.ConnectOverL2cap(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(truncated_client.has_value());
  EXPECT_TRUE(truncated_client.value()
                  .GetOutputStream()
                  .Write(absl::string_view("\x01", 1))
                  .Ok());
  EXPECT_TRUE(truncated_client.value().Close().Ok());

  // 3. Unexpected L2CAP command (not kRequestDataConnection).
  ErrorOr<BleL2capSocket> wrong_cmd_client =
      ble_client.ConnectOverL2cap(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(wrong_cmd_client.has_value());
  EXPECT_TRUE(
      wrong_cmd_client.value()
          .GetOutputStream()
          .Write(mediums::BleL2capPacket::ByteArrayForDataConnectionReady()
                     .AsStringView())
          .Ok());
  EXPECT_TRUE(wrong_cmd_client.value().Close().Ok());

  // 4. Subsequent valid L2CAP data connection still succeeds because the
  // server accept loop continued rather than exiting on invalid packets.
  ErrorOr<std::unique_ptr<mediums::BleSocket>> valid_client =
      ble_client.ConnectOverL2cap2(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(
      accept_notification.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(valid_client.has_value());
  ASSERT_NE(valid_client.value(), nullptr);
  EXPECT_TRUE(valid_client.value()->IsValid());
  ASSERT_NE(socket_for_server, nullptr);
  EXPECT_TRUE(socket_for_server->IsValid());

  EXPECT_TRUE(valid_client.value()->Close().Ok());
  EXPECT_TRUE(socket_for_server->Close().Ok());
  EXPECT_TRUE(ble_client.StopScanning(service_id));
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, StartAcceptingL2capConnectionsHandlesMultipleConnections) {
  env_.Start();
  env_.SetBleL2capAvailable(true);
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  auto ble_server = std::make_unique<Ble>(radio_server);
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);

  absl::Mutex server_sockets_mutex;
  std::vector<std::unique_ptr<mediums::BleSocket>> server_sockets;
  ErrorOr<int> psm_result = ble_server->StartAcceptingL2capConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        absl::MutexLock lock(server_sockets_mutex);
        server_sockets.push_back(std::move(socket));
      });
  ASSERT_TRUE(psm_result.has_value());

  std::optional<BlePeripheral> discovered_peripheral =
      StartAdvertisingAndDiscoverPeripheral(*ble_server, ble_client, service_id,
                                            advertisement_bytes);
  ASSERT_TRUE(discovered_peripheral.has_value());
  discovered_peripheral->SetPsm(psm_result.value());

  CancellationFlag flag;
  ErrorOr<std::unique_ptr<mediums::BleSocket>> client_1 =
      ble_client.ConnectOverL2cap2(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(client_1.has_value());
  ErrorOr<std::unique_ptr<mediums::BleSocket>> client_2 =
      ble_client.ConnectOverL2cap2(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(client_2.has_value());

  std::unique_ptr<mediums::BleSocket> server_socket_1;
  std::unique_ptr<mediums::BleSocket> server_socket_2;
  {
    absl::MutexLock lock(server_sockets_mutex);
    EXPECT_TRUE(server_sockets_mutex.AwaitWithTimeout(
        absl::Condition(
            +[](std::vector<std::unique_ptr<mediums::BleSocket>>* v) {
              return v->size() >= 2;
            },
            &server_sockets),
        kWaitDuration));
    ASSERT_EQ(server_sockets.size(), 2u);
    server_socket_1 = std::move(server_sockets[0]);
    server_socket_2 = std::move(server_sockets[1]);
  }
  ASSERT_NE(server_socket_1, nullptr);
  ASSERT_NE(server_socket_2, nullptr);

  // Close the first server socket while the second remains open.
  EXPECT_TRUE(server_socket_1->Close().Ok());
  EXPECT_TRUE(client_1.value()->Close().Ok());

  // Destroy `ble_server` while `server_socket_2` is still held by the caller.
  EXPECT_TRUE(ble_client.StopScanning(service_id));
  ble_server.reset();

  // Closing and destroying `server_socket_2` after `ble_server` is destroyed
  // must not dereference a dangling `Ble*` in the close notifier.
  EXPECT_TRUE(server_socket_2->Close().Ok());
  EXPECT_TRUE(client_2.value()->Close().Ok());
  server_socket_2.reset();
  env_.Stop();
}

TEST_F(BleTest, DestroyBleWhileL2capPeerStallsDuringValidation) {
  env_.Start();
  env_.SetBleL2capAvailable(true);
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  auto ble_server = std::make_unique<Ble>(radio_server);
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);

  ErrorOr<int> psm_result = ble_server->StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());

  std::optional<BlePeripheral> discovered_peripheral =
      StartAdvertisingAndDiscoverPeripheral(*ble_server, ble_client, service_id,
                                            advertisement_bytes);
  ASSERT_TRUE(discovered_peripheral.has_value());
  discovered_peripheral->SetPsm(psm_result.value());

  // Connect raw L2CAP socket without sending the validation packet so the
  // server's `ble-l2cap-accept` thread blocks inside
  // `ProcessIncomingL2capPacketValidation()`.
  CancellationFlag flag;
  ErrorOr<BleL2capSocket> stalled_client =
      ble_client.ConnectOverL2cap(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(stalled_client.has_value());
  SystemClock::Sleep(absl::Milliseconds(50));

  EXPECT_TRUE(ble_client.StopScanning(service_id));
  // Destroying `ble_server` must close the tracked incoming socket, unblocking
  // `ProcessIncomingL2capPacketValidation()` so `~Ble()` does not hang.
  ble_server.reset();

  EXPECT_TRUE(stalled_client.value().Close().Ok());
  env_.Stop();
}

TEST_F(BleTest, ConcurrentL2capSocketCloseAndBleDestruction) {
  env_.Start();
  env_.SetBleL2capAvailable(true);
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  auto ble_server = std::make_unique<Ble>(radio_server);
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);
  absl::Notification accept_notification;

  std::unique_ptr<mediums::BleSocket> server_socket;
  ErrorOr<int> psm_result = ble_server->StartAcceptingL2capConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        server_socket = std::move(socket);
        accept_notification.Notify();
      });
  ASSERT_TRUE(psm_result.has_value());

  std::optional<BlePeripheral> discovered_peripheral =
      StartAdvertisingAndDiscoverPeripheral(*ble_server, ble_client, service_id,
                                            advertisement_bytes);
  ASSERT_TRUE(discovered_peripheral.has_value());
  discovered_peripheral->SetPsm(psm_result.value());

  CancellationFlag flag;
  ErrorOr<std::unique_ptr<mediums::BleSocket>> client_socket =
      ble_client.ConnectOverL2cap2(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(client_socket.has_value());
  ASSERT_TRUE(
      accept_notification.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_NE(server_socket, nullptr);

  EXPECT_TRUE(ble_client.StopScanning(service_id));

  SingleThreadExecutor close_executor;
  absl::Notification start_notification;
  absl::Notification close_done_notification;
  close_executor.Execute([&]() {
    start_notification.Notify();
    server_socket->Close();
    close_done_notification.Notify();
  });
  ASSERT_TRUE(start_notification.WaitForNotificationWithTimeout(kWaitDuration));
  ble_server.reset();
  EXPECT_TRUE(
      close_done_notification.WaitForNotificationWithTimeout(kWaitDuration));

  close_executor.Shutdown();
  EXPECT_TRUE(client_socket.value()->Close().Ok());
  env_.Stop();
}

TEST_F(
    BleTest,
    StopAcceptingL2capConnectionsUnblocksStalledValidationSuppressesCallback) {
  env_.Start();
  env_.SetBleL2capAvailable(true);
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);

  ErrorOr<int> initial_psm = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {});
  ASSERT_TRUE(initial_psm.has_value());

  std::optional<BlePeripheral> discovered_peripheral =
      StartAdvertisingAndDiscoverPeripheral(ble_server, ble_client, service_id,
                                            advertisement_bytes);
  ASSERT_TRUE(discovered_peripheral.has_value());
  ASSERT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));

  CancellationFlag flag;
  std::atomic<bool> unexpected_callback{false};
  // Repeat more than `kMaxConcurrentAcceptLoops` (5) times to verify that
  // `StopAcceptingL2capConnections` closes the in-flight unvalidated client
  // socket and unblocks the `ble-l2cap-accept` worker thread each time.
  for (int i = 0; i < 6; ++i) {
    ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
        service_id,
        [&unexpected_callback](std::unique_ptr<mediums::BleSocket> socket,
                               const std::string&) {
          unexpected_callback.store(true, std::memory_order_relaxed);
        });
    ASSERT_TRUE(psm_result.has_value());
    discovered_peripheral->SetPsm(psm_result.value());

    ErrorOr<BleL2capSocket> stalled_client =
        ble_client.ConnectOverL2cap(service_id, *discovered_peripheral, &flag);
    ASSERT_TRUE(stalled_client.has_value());
    SystemClock::Sleep(absl::Milliseconds(20));

    EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));

    // Sending the validation packet after `StopAcceptingL2capConnections` must
    // not invoke the accepted connection callback for the stopped service, and
    // the server-side unvalidated socket should already be closed (EOF).
    stalled_client.value().GetOutputStream().Write(
        mediums::BleL2capPacket::ByteArrayForRequestDataConnection()
            .AsStringView());
    ExceptionOr<ByteArray> read_result =
        stalled_client.value().GetInputStream().Read(1);
    EXPECT_TRUE(!read_result.ok() || read_result.result().Empty());
    EXPECT_TRUE(stalled_client.value().Close().Ok());
  }
  EXPECT_FALSE(unexpected_callback.load(std::memory_order_relaxed));

  // Verify the accept loop thread pool is not exhausted by accepting a valid
  // connection afterwards.
  absl::Notification accept_notification;
  std::unique_ptr<mediums::BleSocket> accepted_server_socket;
  ErrorOr<int> final_psm = ble_server.StartAcceptingL2capConnections(
      service_id,
      [&](std::unique_ptr<mediums::BleSocket> socket, const std::string&) {
        accepted_server_socket = std::move(socket);
        accept_notification.Notify();
      });
  ASSERT_TRUE(final_psm.has_value());
  discovered_peripheral->SetPsm(final_psm.value());

  ErrorOr<std::unique_ptr<mediums::BleSocket>> valid_client =
      ble_client.ConnectOverL2cap2(service_id, *discovered_peripheral, &flag);
  ASSERT_TRUE(valid_client.has_value());
  EXPECT_TRUE(
      accept_notification.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_NE(accepted_server_socket, nullptr);

  EXPECT_TRUE(valid_client.value()->Close().Ok());
  EXPECT_TRUE(accepted_server_socket->Close().Ok());
  EXPECT_TRUE(ble_client.StopScanning(service_id));
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, ConnectToEndpointGattSucceeds) {
  for (bool refactor_ble_l2cap : {false, true}) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
        false);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
        refactor_ble_l2cap);
    env_.Start();
    absl::Notification accept_notification;
    BleSocket server_socket_v1;
    std::unique_ptr<mediums::BleSocket> server_socket_v2;
    BluetoothRadio radio_client;
    BluetoothRadio radio_server;
    Ble ble_client{radio_client};
    Ble ble_server{radio_server};
    radio_client.Enable();
    radio_server.Enable();
    ClientProxy client;
    std::string service_id(kServiceIDA);
    ByteArray advertisement_bytes =
        ByteArray::FromStringView(kAdvertisementString);

    if (refactor_ble_l2cap) {
      ASSERT_TRUE(
          ble_server
              .StartAcceptingConnections(
                  service_id,
                  Ble::AcceptedConnectionCallback2{
                      [&](std::unique_ptr<mediums::BleSocket> socket,
                          const std::string&) {
                        server_socket_v2 = std::move(socket);
                        accept_notification.Notify();
                      }})
              .has_value());
    } else {
      ASSERT_TRUE(
          ble_server
              .StartAcceptingConnections(
                  service_id,
                  Ble::AcceptedConnectionCallback{
                      [&](BleSocket socket, const std::string&) {
                        server_socket_v1 = std::move(socket);
                        accept_notification.Notify();
                      }})
              .has_value());
    }

    std::optional<BlePeripheral> discovered_peripheral =
        StartAdvertisingAndDiscoverPeripheral(ble_server, ble_client,
                                              service_id, advertisement_bytes);
    ASSERT_TRUE(discovered_peripheral.has_value());

    client.AddCancellationFlag("ABCD");
    DiscoveredEndpoint endpoint(
        "ABCD", ByteArray("endpoint_info"), service_id,
        location::nearby::proto::connections::Medium::BLE,
        WebRtcState::kConnectable,
        BleEndpointInfo{.ble_peripheral = *discovered_peripheral});
    EXPECT_EQ(ble_client.GetMedium(),
              location::nearby::proto::connections::Medium::BLE);
    ConnectResult result = ble_client.ConnectToEndpoint(client, endpoint);

    EXPECT_TRUE(
        accept_notification.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::BLE);
    EXPECT_EQ(result.status, Status{Status::kSuccess});
    EXPECT_EQ(result.operation_result_code,
              OperationResultCode::DETAIL_SUCCESS);
    ASSERT_NE(result.endpoint_channel, nullptr);
    EXPECT_EQ(result.endpoint_channel->GetMedium(),
              location::nearby::proto::connections::Medium::BLE);
    EXPECT_EQ(result.endpoint_channel->GetName(), "ABCD");

    result.endpoint_channel->Close();
    if (server_socket_v2 != nullptr) {
      server_socket_v2->Close();
    }
    if (server_socket_v1.IsValid()) {
      server_socket_v1.Close();
    }
    EXPECT_TRUE(ble_client.StopScanning(service_id));
    EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    env_.Stop();
  }
}

TEST_F(BleTest, ConnectToEndpointL2capSucceeds) {
  for (bool refactor_ble_l2cap : {false, true}) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
        true);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
        refactor_ble_l2cap);
    env_.Start();
    env_.SetBleL2capAvailable(true);
    absl::Notification accept_notification;
    BleL2capSocket server_socket_v1;
    std::unique_ptr<mediums::BleSocket> server_socket_v2;
    BluetoothRadio radio_client;
    BluetoothRadio radio_server;
    Ble ble_client{radio_client};
    Ble ble_server{radio_server};
    radio_client.Enable();
    radio_server.Enable();
    ClientProxy client;
    std::string service_id(kServiceIDA);
    ByteArray advertisement_bytes =
        ByteArray::FromStringView(kAdvertisementString);

    ErrorOr<int> psm_result =
        refactor_ble_l2cap
            ? ble_server.StartAcceptingL2capConnections(
                  service_id,
                  Ble::AcceptedConnectionCallback2{
                      [&](std::unique_ptr<mediums::BleSocket> socket,
                          const std::string&) {
                        server_socket_v2 = std::move(socket);
                        accept_notification.Notify();
                      }})
            : ble_server.StartAcceptingL2capConnections(
                  service_id,
                  Ble::AcceptedL2capConnectionCallback{
                      [&](BleL2capSocket socket, const std::string&) {
                        server_socket_v1 = std::move(socket);
                        accept_notification.Notify();
                      }});
    ASSERT_TRUE(psm_result.has_value());

    std::optional<BlePeripheral> discovered_peripheral =
        StartAdvertisingAndDiscoverPeripheral(ble_server, ble_client,
                                              service_id, advertisement_bytes);
    ASSERT_TRUE(discovered_peripheral.has_value());
    discovered_peripheral->SetPsm(psm_result.value());

    client.AddCancellationFlag("ABCD");
    DiscoveredEndpoint endpoint(
        "ABCD", ByteArray("endpoint_info"), service_id,
        location::nearby::proto::connections::Medium::BLE,
        WebRtcState::kConnectable,
        BleEndpointInfo{.ble_peripheral = *discovered_peripheral});
    ConnectResult result = ble_client.ConnectToEndpoint(client, endpoint);

    EXPECT_TRUE(
        accept_notification.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::BLE);
    EXPECT_EQ(result.status, Status{Status::kSuccess});
    EXPECT_EQ(result.operation_result_code,
              OperationResultCode::DETAIL_SUCCESS);
    ASSERT_NE(result.endpoint_channel, nullptr);
    EXPECT_EQ(result.endpoint_channel->GetMedium(),
              location::nearby::proto::connections::Medium::BLE_L2CAP);
    EXPECT_EQ(result.endpoint_channel->GetName(), "ABCD");

    result.endpoint_channel->Close();
    if (server_socket_v2 != nullptr) {
      server_socket_v2->Close();
    }
    if (server_socket_v1.IsValid()) {
      server_socket_v1.Close();
    }
    EXPECT_TRUE(ble_client.StopScanning(service_id));
    EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    env_.Stop();
  }
}

TEST_F(BleTest, ConnectToEndpointL2capFallsBackToGatt) {
  for (bool refactor_ble_l2cap : {false, true}) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
        true);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
        refactor_ble_l2cap);
    env_.Start();
    env_.SetBleL2capAvailable(true);
    absl::Notification accept_notification;
    BleSocket server_socket_v1;
    std::unique_ptr<mediums::BleSocket> server_socket_v2;
    BluetoothRadio radio_client;
    BluetoothRadio radio_server;
    Ble ble_client{radio_client};
    Ble ble_server{radio_server};
    radio_client.Enable();
    radio_server.Enable();
    ClientProxy client;
    std::string service_id(kServiceIDA);
    ByteArray advertisement_bytes =
        ByteArray::FromStringView(kAdvertisementString);

    // Only accept GATT connections (no L2CAP listener), so L2CAP fails and
    // ConnectToEndpoint falls back to GATT.
    if (refactor_ble_l2cap) {
      ASSERT_TRUE(
          ble_server
              .StartAcceptingConnections(
                  service_id,
                  Ble::AcceptedConnectionCallback2{
                      [&](std::unique_ptr<mediums::BleSocket> socket,
                          const std::string&) {
                        server_socket_v2 = std::move(socket);
                        accept_notification.Notify();
                      }})
              .has_value());
    } else {
      ASSERT_TRUE(
          ble_server
              .StartAcceptingConnections(
                  service_id,
                  Ble::AcceptedConnectionCallback{
                      [&](BleSocket socket, const std::string&) {
                        server_socket_v1 = std::move(socket);
                        accept_notification.Notify();
                      }})
              .has_value());
    }

    std::optional<BlePeripheral> discovered_peripheral =
        StartAdvertisingAndDiscoverPeripheral(ble_server, ble_client,
                                              service_id, advertisement_bytes);
    ASSERT_TRUE(discovered_peripheral.has_value());
    discovered_peripheral->SetPsm(128);

    client.AddCancellationFlag("ABCD");
    DiscoveredEndpoint endpoint(
        "ABCD", ByteArray("endpoint_info"), service_id,
        location::nearby::proto::connections::Medium::BLE,
        WebRtcState::kConnectable,
        BleEndpointInfo{.ble_peripheral = *discovered_peripheral});
    ConnectResult result = ble_client.ConnectToEndpoint(client, endpoint);

    EXPECT_TRUE(
        accept_notification.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::BLE);
    EXPECT_EQ(result.status, Status{Status::kSuccess});
    EXPECT_EQ(result.operation_result_code,
              OperationResultCode::DETAIL_SUCCESS);
    ASSERT_NE(result.endpoint_channel, nullptr);
    EXPECT_EQ(result.endpoint_channel->GetMedium(),
              location::nearby::proto::connections::Medium::BLE);

    result.endpoint_channel->Close();
    if (server_socket_v2 != nullptr) {
      server_socket_v2->Close();
    }
    if (server_socket_v1.IsValid()) {
      server_socket_v1.Close();
    }
    EXPECT_TRUE(ble_client.StopScanning(service_id));
    EXPECT_TRUE(ble_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(ble_server.StopAdvertising(service_id));
    env_.Stop();
  }
}

TEST_F(BleTest, ConnectToEndpointReturnsErrorOnWrongEndpoint) {
  env_.Start();
  BluetoothRadio radio;
  Ble ble(radio);
  ClientProxy client;
  DiscoveredEndpoint wrong_endpoint(
      "ABCD", ByteArray("endpoint_info"), "service_id",
      location::nearby::proto::connections::Medium::BLE,
      WebRtcState::kUnconnectable);

  EXPECT_EQ(ble.GetMedium(), location::nearby::proto::connections::Medium::BLE);
  ConnectResult result = ble.ConnectToEndpoint(client, wrong_endpoint);
  EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::BLE);
  EXPECT_EQ(result.status, Status{Status::kError});
  EXPECT_EQ(result.endpoint_channel, nullptr);
  env_.Stop();
}

TEST_F(BleTest, ConnectToEndpointReturnsBleErrorOnFailure) {
  for (bool refactor_ble_l2cap : {false, true}) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
        refactor_ble_l2cap);
    env_.Start();
    BluetoothRadio radio;
    Ble ble(radio);
    ClientProxy client;
    BlePeripheral invalid_peripheral;
    DiscoveredEndpoint endpoint(
        "ABCD", ByteArray("endpoint_info"), /*service_id=*/"",
        location::nearby::proto::connections::Medium::BLE,
        WebRtcState::kUnconnectable,
        BleEndpointInfo{.ble_peripheral = invalid_peripheral});

    ConnectResult result = ble.ConnectToEndpoint(client, endpoint);
    EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::BLE);
    EXPECT_EQ(result.status, Status{Status::kBleError});
    EXPECT_EQ(result.operation_result_code,
              OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG);
    EXPECT_EQ(result.endpoint_channel, nullptr);
    env_.Stop();
  }
}

}  // namespace
class BleTestPeer {
 public:
  static void SetAdvertisingHooks(
      Ble& ble,
      absl::AnyInvocable<bool(const api::ble::BleAdvertisementData&,
                              api::ble::AdvertiseParameters)>
          start_hook,
      absl::AnyInvocable<bool()> stop_hook) {
    absl::MutexLock lock(ble.mutex_);
    ble.start_advertising_hook_for_testing_ = std::move(start_hook);
    ble.stop_advertising_hook_for_testing_ = std::move(stop_hook);
  }

  static size_t GetGattAdvertisementsSize(Ble& ble) {
    absl::MutexLock lock(ble.mutex_);
    return ble.gatt_advertisements_.size();
  }

  static void SetScanningHooks(
      Ble& ble, absl::AnyInvocable<bool(PowerLevel, bool)> start_hook,
      absl::AnyInvocable<bool()> stop_hook) {
    absl::MutexLock lock(ble.mutex_);
    ble.start_scanning_hook_for_testing_ = std::move(start_hook);
    ble.stop_scanning_hook_for_testing_ = std::move(stop_hook);
  }

  static void SetAsyncScanningHook(
      Ble& ble,
      absl::AnyInvocable<std::unique_ptr<api::ble::BleMedium::ScanningSession>(
          const Uuid&, api::ble::TxPowerLevel,
          api::ble::BleMedium::ScanningCallback)>
          hook) {
    absl::MutexLock lock(ble.mutex_);
    ble.start_async_scanning_hook_for_testing_ = std::move(hook);
  }

  static void SetL2capAdvFetchTimeout(Ble& ble, absl::Duration timeout) {
    absl::MutexLock lock(ble.l2cap_adv_fetch_mutex_);
    ble.l2cap_adv_fetch_timeout_ = timeout;
  }

  static bool FetchAdvertisementsOverL2cap(
      Ble& ble, BlePeripheral& peripheral, int psm,
      const std::vector<std::string>& interesting_service_ids,
      mediums::AdvertisementReadResult& read_result) {
    return ble.FetchAdvertisementsOverL2cap(
               peripheral, psm, interesting_service_ids, read_result) ==
           Ble::L2capAdvFetchStatus::kSuccess;
  }

  static void ProcessFetchGattAdvertisementsRequest(
      Ble& ble, BlePeripheral peripheral, int num_slots, int psm,
      const std::vector<std::string>& interesting_service_ids,
      mediums::AdvertisementReadResult& read_result) {
    ble.ProcessFetchGattAdvertisementsRequest(std::move(peripheral), num_slots,
                                              psm, interesting_service_ids,
                                              read_result);
  }

  static bool IsOnLostAdvertising(Ble& ble) {
    return ble.instant_on_lost_manager_.IsOnLostAdvertisingForTesting();
  }

  static void ClearHostedGattCharacteristicValues(Ble& ble) {
    absl::MutexLock lock(ble.mutex_);
    if (ble.gatt_server_ == nullptr) {
      return;
    }
    for (const auto& [slot, characteristic] :
         ble.hosted_gatt_characteristics_) {
      ble.gatt_server_->UpdateCharacteristic(characteristic, ByteArray{});
    }
  }

  static void WaitForBleThread(Ble& ble) {
    absl::Notification done;
    ble.RunOnBleThread([&done]() { done.Notify(); });
    done.WaitForNotification();
  }

  static BleL2capSocket ConnectRawL2cap(Ble& ble, const std::string& service_id,
                                        BlePeripheral& peripheral, int psm,
                                        CancellationFlag* cancel_flag) {
    api::ble::BleMedium* medium_impl = nullptr;
    {
      absl::MutexLock lock(ble.mutex_);
      medium_impl = ble.medium_.GetImpl();
    }
    BlePeripheral l2cap_peripheral = peripheral;
    l2cap_peripheral.SetPsm(psm);
    return BleL2capSocket(
        l2cap_peripheral,
        medium_impl->ConnectOverL2cap(psm, service_id,
                                      api::ble::TxPowerLevel::kHigh,
                                      *peripheral.GetUniqueId(), cancel_flag));
  }
};

namespace {

TEST_F(BleTest, StartRegularAdvertisingStopsExtendedAndRetriesLegacyOnGattFail) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(true);
  BluetoothRadio radio;
  radio.Enable();

  std::vector<bool> gatt_header_extended_flags;
  int extended_start_calls = 0;
  int stop_calls = 0;
  Ble ble(radio);
  BleTestPeer::SetAdvertisingHooks(
      ble,
      [&](const api::ble::BleAdvertisementData& data,
          api::ble::AdvertiseParameters) {
        if (data.is_extended_advertisement) {
          ++extended_start_calls;
          return true;
        }
        auto it = data.service_data.find(mediums::bleutils::kCopresenceServiceUuid);
        if (it == data.service_data.end()) {
          ADD_FAILURE() << "Missing copresence service data in GATT header.";
          return false;
        }
        mediums::BleAdvertisementHeader header(it->second);
        EXPECT_TRUE(header.IsValid());
        gatt_header_extended_flags.push_back(
            header.IsSupportExtendedAdvertisement());
        // Fail the first GATT attempt (extended flag set), succeed on fallback.
        return !header.IsSupportExtendedAdvertisement();
      },
      [&]() {
        ++stop_calls;
        return true;
      });

  ErrorOr<bool> result = ble.StartAdvertising(
      kServiceIDA, PowerLevel::kHighPower, Ble::AdvertisingType::kRegular,
      ByteArray(std::string(kAdvertisementString)));

  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result.value());
  EXPECT_EQ(extended_start_calls, 1);
  EXPECT_EQ(stop_calls, 1);
  EXPECT_THAT(gatt_header_extended_flags, testing::ElementsAre(true, false));
  EXPECT_EQ(BleTestPeer::GetGattAdvertisementsSize(ble), 1u);
}

TEST_F(BleTest, StartRegularAdvertisingCleansUpGattSlotOnDoubleFailure) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(true);
  BluetoothRadio radio;
  radio.Enable();

  int extended_start_calls = 0;
  int gatt_start_calls = 0;
  int stop_calls = 0;
  bool fail_all = true;
  Ble ble(radio);
  BleTestPeer::SetAdvertisingHooks(
      ble,
      [&](const api::ble::BleAdvertisementData& data,
          api::ble::AdvertiseParameters) {
        if (data.is_extended_advertisement) {
          ++extended_start_calls;
          // Succeed initial extended start, fail restart so both paths fail.
          return !fail_all || extended_start_calls == 1;
        }
        ++gatt_start_calls;
        return !fail_all;
      },
      [&]() {
        ++stop_calls;
        return true;
      });

  ErrorOr<bool> failed = ble.StartAdvertising(
      kServiceIDA, PowerLevel::kHighPower, Ble::AdvertisingType::kRegular,
      ByteArray(std::string(kAdvertisementString)));

  EXPECT_TRUE(failed.has_error());
  EXPECT_EQ(extended_start_calls, 2);
  EXPECT_EQ(gatt_start_calls, 2);
  EXPECT_EQ(stop_calls, 1);
  // Stale slot 0 must be cleared so subsequent services can advertise cleanly.
  EXPECT_EQ(BleTestPeer::GetGattAdvertisementsSize(ble), 0u);

  fail_all = false;
  ErrorOr<bool> recovered = ble.StartAdvertising(
      kServiceIDB, PowerLevel::kHighPower, Ble::AdvertisingType::kRegular,
      ByteArray(std::string(kAdvertisementStringB)));
  ASSERT_TRUE(recovered.has_value());
  EXPECT_TRUE(recovered.value());
  EXPECT_EQ(BleTestPeer::GetGattAdvertisementsSize(ble), 1u);
}

TEST_F(BleTest, StartRegularAdvertisingPreservesExtendedWhenLegacyRetryFails) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(true);
  BluetoothRadio radio;
  radio.Enable();

  int extended_start_calls = 0;
  int gatt_start_calls = 0;
  int stop_calls = 0;
  Ble ble(radio);
  BleTestPeer::SetAdvertisingHooks(
      ble,
      [&](const api::ble::BleAdvertisementData& data,
          api::ble::AdvertiseParameters) {
        if (data.is_extended_advertisement) {
          ++extended_start_calls;
          return true;
        }
        ++gatt_start_calls;
        return false;
      },
      [&]() {
        ++stop_calls;
        return true;
      });

  ErrorOr<bool> result = ble.StartAdvertising(
      kServiceIDA, PowerLevel::kHighPower, Ble::AdvertisingType::kRegular,
      ByteArray(std::string(kAdvertisementString)));

  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result.value());
  EXPECT_EQ(extended_start_calls, 2);
  EXPECT_EQ(gatt_start_calls, 2);
  EXPECT_EQ(stop_calls, 1);
  EXPECT_EQ(BleTestPeer::GetGattAdvertisementsSize(ble), 0u);
}

TEST_F(BleTest, StartRegularAdvertisingDoesNotStopOtherActiveServices) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(true);
  BluetoothRadio radio;
  radio.Enable();

  int stop_calls = 0;
  bool fail_gatt = false;
  Ble ble(radio);
  BleTestPeer::SetAdvertisingHooks(
      ble,
      [&](const api::ble::BleAdvertisementData& data,
          api::ble::AdvertiseParameters) {
        if (data.is_extended_advertisement) {
          return true;
        }
        return !fail_gatt;
      },
      [&]() {
        ++stop_calls;
        return true;
      });

  ASSERT_TRUE(ble.StartAdvertising(kServiceIDA, PowerLevel::kHighPower,
                                   Ble::AdvertisingType::kRegular,
                                   ByteArray(std::string(kAdvertisementString)))
                  .has_value());
  fail_gatt = true;
  ErrorOr<bool> second = ble.StartAdvertising(
      kServiceIDB, PowerLevel::kHighPower, Ble::AdvertisingType::kRegular,
      ByteArray(std::string(kAdvertisementStringB)));
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(second.value());
  EXPECT_EQ(stop_calls, 0);
}

TEST_F(BleTest, PauseMediumScanningPreventsSpuriousPeripheralLost) {
  NearbyFlags::GetInstance().OverrideInt64FlagValue(
      config_package_nearby::nearby_connections_feature::
          kBlePeripheralLostTimeoutMillis,
      /*ms=*/150);
  env_.Start();
  absl::Notification discovered_latch;
  absl::Notification lost_latch;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);

  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kFast,
                                    advertisement_bytes)
                  .has_value());
  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              mediums::DiscoveredPeripheralCallback{
                  .peripheral_discovered_cb =
                      [&discovered_latch](BlePeripheral, const std::string&,
                                          const ByteArray&, bool) {
                        if (!discovered_latch.HasBeenNotified()) {
                          discovered_latch.Notify();
                        }
                      },
                  .peripheral_lost_cb = [&lost_latch](BlePeripheral,
                                                      const std::string&,
                                                      const ByteArray&, bool) {
                    if (!lost_latch.HasBeenNotified()) {
                      lost_latch.Notify();
                    }
                  },
              })
          .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));

  ASSERT_TRUE(ble_client.PauseMediumScanning());
  ASSERT_TRUE(ble_server.StopAdvertising(service_id));

  // Wait more than 3x the lost timeout while paused; peer must not be lost.
  EXPECT_FALSE(
      lost_latch.WaitForNotificationWithTimeout(absl::Milliseconds(500)));

  // After resuming, the lost timer restarts and reports the stopped advertiser.
  ASSERT_TRUE(ble_client.ResumeMediumScanning());
  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(absl::Seconds(2)));

  EXPECT_TRUE(ble_client.StopScanning(service_id));
  env_.Stop();
}

TEST_F(BleTest, MultiServiceGattAdvertisingAllowsDiscoveringBothServices) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  ByteArray adv_a = ByteArray::FromStringView(kAdvertisementString);
  ByteArray adv_b = ByteArray::FromStringView(kAdvertisementStringB);
  absl::Notification found_a;
  absl::Notification found_b;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id_a(kServiceIDA);
  std::string service_id_b(kServiceIDB);

  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id_a, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_a)
                  .has_value());
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id_b, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_b)
                  .has_value());

  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id_a, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              mediums::DiscoveredPeripheralCallback{
                  .peripheral_discovered_cb =
                      [&found_a, &adv_a](BlePeripheral, const std::string&,
                                         const ByteArray& bytes, bool) {
                        if (bytes == adv_a && !found_a.HasBeenNotified()) {
                          found_a.Notify();
                        }
                      },
              })
          .has_value());
  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id_b, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              mediums::DiscoveredPeripheralCallback{
                  .peripheral_discovered_cb =
                      [&found_b, &adv_b](BlePeripheral, const std::string&,
                                         const ByteArray& bytes, bool) {
                        if (bytes == adv_b && !found_b.HasBeenNotified()) {
                          found_b.Notify();
                        }
                      },
              })
          .has_value());

  EXPECT_TRUE(found_a.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(found_b.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_client.StopScanning(service_id_a));
  EXPECT_TRUE(ble_client.StopScanning(service_id_b));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id_a));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id_b));
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capSucceedsWhenPsmAvailable) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id(kServiceIDA);

  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);

  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  // Clear the hosted GATT characteristic values while preserving
  // `gatt_advertisements_` so discovery cannot fall back to GATT and must
  // succeed strictly via L2CAP.
  BleTestPeer::ClearHostedGattCharacteristicValues(ble_server);

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&found_latch, &adv_bytes](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray& bytes, bool) {
                                if (bytes == adv_bytes &&
                                    !found_latch.HasBeenNotified()) {
                                  found_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_client.StopScanning(service_id));
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, MultiServiceGattAdvertisingSurvivesStoppingSlotZero) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  ByteArray adv_a = ByteArray::FromStringView(kAdvertisementString);
  ByteArray adv_b = ByteArray::FromStringView(kAdvertisementStringB);
  absl::Notification found_b;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  std::string service_id_a(kServiceIDA);
  std::string service_id_b(kServiceIDB);

  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id_a, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_a)
                  .has_value());
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id_b, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_b)
                  .has_value());
  // Stop slot 0 (service A); service B remains in slot 1 and must still be
  // discoverable with `num_slots >= 2`.
  ASSERT_TRUE(ble_server.StopAdvertising(service_id_a));

  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id_b, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              mediums::DiscoveredPeripheralCallback{
                  .peripheral_discovered_cb =
                      [&found_b, &adv_b](BlePeripheral, const std::string&,
                                         const ByteArray& bytes, bool) {
                        if (bytes == adv_b && !found_b.HasBeenNotified()) {
                          found_b.Notify();
                        }
                      },
              })
          .has_value());
  EXPECT_TRUE(found_b.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_client.StopScanning(service_id_b));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id_b));
  env_.Stop();
}

TEST_F(BleTest, SyncScanningReconfiguresPowerAndDctAndRollsBackOnFailure) {
  env_.Start();
  BluetoothRadio radio;
  radio.Enable();

  std::vector<std::pair<PowerLevel, bool>> started_configs;
  int stop_calls = 0;
  int fail_next_starts = 0;
  Ble ble{radio};
  BleTestPeer::SetScanningHooks(
      ble,
      [&](PowerLevel power, bool include_dct) {
        started_configs.emplace_back(power, include_dct);
        if (fail_next_starts > 0) {
          --fail_next_starts;
          return false;
        }
        return true;
      },
      [&]() {
        ++stop_calls;
        return true;
      });

  // Start service A at low power, no DCT.
  ASSERT_TRUE(ble.StartScanning(std::string(kServiceIDA), Pcp::kP2pPointToPoint,
                                PowerLevel::kLowPower,
                                /*include_dct_advertisement=*/false, {})
                  .has_value());
  EXPECT_THAT(started_configs,
              testing::ElementsAre(
                  std::make_pair(PowerLevel::kLowPower, false)));

  // Start service B at high power + DCT: stops and restarts with upgraded cfg.
  ASSERT_TRUE(ble.StartScanning(std::string(kServiceIDB), Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/true, {})
                  .has_value());
  EXPECT_EQ(stop_calls, 1);
  EXPECT_THAT(started_configs,
              testing::ElementsAre(
                  std::make_pair(PowerLevel::kLowPower, false),
                  std::make_pair(PowerLevel::kHighPower, true)));

  // Stop service B: reconfigures back down to low power, no DCT.
  // Fail this restart so current_scan_power_level_ is reset rather than stale.
  fail_next_starts = 1;
  EXPECT_TRUE(ble.StopScanning(std::string(kServiceIDB)));
  EXPECT_EQ(stop_calls, 2);
  EXPECT_EQ(started_configs.size(), 3u);

  // Starting service B with matching low-power config must NOT hit a stale
  // early-return; it must restart platform scanning now that config was reset.
  ASSERT_TRUE(ble.StartScanning(std::string(kServiceIDB), Pcp::kP2pPointToPoint,
                                PowerLevel::kLowPower,
                                /*include_dct_advertisement=*/false, {})
                  .has_value());
  EXPECT_EQ(started_configs.size(), 4u);
  EXPECT_EQ(started_configs.back(),
            std::make_pair(PowerLevel::kLowPower, false));

  // Starting a third service that triggers reconfiguration failure rolls back
  // to previous config.
  fail_next_starts = 1;
  ErrorOr<bool> failed_upgrade = ble.StartScanning(
      "service_c", Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
      /*include_dct_advertisement=*/true, {});
  EXPECT_TRUE(failed_upgrade.has_error());
  EXPECT_FALSE(ble.IsScanning("service_c"));
  ASSERT_EQ(started_configs.size(), 6u);
  EXPECT_EQ(started_configs[4], std::make_pair(PowerLevel::kHighPower, true));
  EXPECT_EQ(started_configs[5], std::make_pair(PowerLevel::kLowPower, false));

  EXPECT_TRUE(ble.StopScanning(std::string(kServiceIDA)));
  EXPECT_TRUE(ble.StopScanning(std::string(kServiceIDB)));
  env_.Stop();
}

TEST_F(BleTest, PausedScanningDefersReconfigurationUntilResume) {
  env_.Start();
  BluetoothRadio radio;
  radio.Enable();

  std::vector<std::pair<PowerLevel, bool>> started_configs;
  int stop_calls = 0;
  Ble ble{radio};
  BleTestPeer::SetScanningHooks(
      ble,
      [&](PowerLevel power, bool include_dct) {
        started_configs.emplace_back(power, include_dct);
        return true;
      },
      [&]() {
        ++stop_calls;
        return true;
      });

  ASSERT_TRUE(ble.StartScanning(std::string(kServiceIDA), Pcp::kP2pPointToPoint,
                                PowerLevel::kLowPower,
                                /*include_dct_advertisement=*/false, {})
                  .has_value());
  ASSERT_EQ(started_configs.size(), 1u);

  ASSERT_TRUE(ble.PauseMediumScanning());

  // Adding a high-power+DCT scanner while paused must not restart platform
  // scanning immediately.
  ASSERT_TRUE(ble.StartScanning(std::string(kServiceIDB), Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/true, {})
                  .has_value());
  EXPECT_EQ(started_configs.size(), 1u);
  EXPECT_EQ(stop_calls, 0);

  // Resuming reconciles the effective scan configuration.
  ASSERT_TRUE(ble.ResumeMediumScanning());
  EXPECT_EQ(stop_calls, 1);
  ASSERT_EQ(started_configs.size(), 2u);
  EXPECT_EQ(started_configs[1], std::make_pair(PowerLevel::kHighPower, true));

  EXPECT_TRUE(ble.StopScanning(std::string(kServiceIDA)));
  EXPECT_TRUE(ble.StopScanning(std::string(kServiceIDB)));
  env_.Stop();
}

TEST_F(BleTest, AsyncScanningFailureCleansUpWithoutEvictingNewerSession) {
  FeatureFlags flags;
  flags.enable_ble_v2_async_scanning = true;
  env_.SetFeatureFlags(flags);
  env_.Start();
  BluetoothRadio radio;
  radio.Enable();

  std::vector<absl::AnyInvocable<void(absl::Status)>> result_callbacks;
  int stop_session_1_calls = 0;
  int stop_session_2_calls = 0;
  int next_session = 0;
  Ble ble{radio};
  BleTestPeer::SetAsyncScanningHook(
      ble,
      [&](const Uuid&, api::ble::TxPowerLevel,
          api::ble::BleMedium::ScanningCallback callback) {
        int id = ++next_session;
        result_callbacks.push_back(std::move(callback.start_scanning_result));
        return std::make_unique<api::ble::BleMedium::ScanningSession>(
            api::ble::BleMedium::ScanningSession{
                .stop_scanning = [&, id]() {
                  if (id == 1) {
                    ++stop_session_1_calls;
                  } else {
                    ++stop_session_2_calls;
                  }
                  return absl::OkStatus();
                },
            });
      });

  std::string service_id(kServiceIDA);
  ASSERT_TRUE(ble.StartScanning(service_id, Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/false, {})
                  .has_value());
  ASSERT_EQ(result_callbacks.size(), 1u);

  // Trigger failure on session 1: cleans up and allows starting session 2.
  result_callbacks[0](absl::InternalError("scan failed"));
  BleTestPeer::WaitForBleThread(ble);
  EXPECT_FALSE(ble.IsScanning(service_id));
  EXPECT_EQ(stop_session_1_calls, 1);

  ASSERT_TRUE(ble.StartScanning(service_id, Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/false, {})
                  .has_value());
  ASSERT_EQ(result_callbacks.size(), 2u);
  EXPECT_TRUE(ble.IsScanning(service_id));

  // A stale failure callback from session 1 must not evict session 2.
  result_callbacks[0](absl::InternalError("stale failure"));
  BleTestPeer::WaitForBleThread(ble);
  EXPECT_TRUE(ble.IsScanning(service_id));
  EXPECT_EQ(stop_session_2_calls, 0);

  EXPECT_TRUE(ble.StopScanning(service_id));
  EXPECT_EQ(stop_session_2_calls, 1);
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capFallsBackToGattOnL2capFailure) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);
  absl::Notification found_latch;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();
  BleTestPeer::SetL2capAdvFetchTimeout(ble_client, absl::Milliseconds(100));

  std::string service_id(kServiceIDA);

  // Open an L2CAP server to publish a non-zero PSM in the advertisement header,
  // then close it immediately so L2CAP advertisement fetch fails and must fall
  // back cleanly to GATT.
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);

  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  ASSERT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&found_latch, &adv_bytes](
                                  BlePeripheral, const std::string&,
                                  const ByteArray& bytes, bool) {
                                if (bytes == adv_bytes &&
                                    !found_latch.HasBeenNotified()) {
                                  found_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  EXPECT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));

  EXPECT_TRUE(ble_client.StopScanning(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capRejectsNonPositivePsm) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  std::string service_id(kServiceIDA);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  // Clear the hosted GATT characteristic values while preserving
  // `gatt_advertisements_` so discovery cannot fall back to GATT and must
  // succeed strictly via L2CAP.
  BleTestPeer::ClearHostedGattCharacteristicValues(ble_server);

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(service_id));

  mediums::AdvertisementReadResult read_result;
  EXPECT_FALSE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, /*psm=*/0, {service_id}, read_result));
  EXPECT_FALSE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, /*psm=*/-1, {service_id},
      read_result));
  EXPECT_TRUE(read_result.GetAdvertisements().empty());

  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capReturnsFalseWhenFlagDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      false);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  std::string service_id(kServiceIDA);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(service_id));

  mediums::AdvertisementReadResult read_result;
  EXPECT_FALSE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_result.value(), {service_id},
      read_result));
  EXPECT_TRUE(read_result.GetAdvertisements().empty());

  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capHandlesServiceIdNotFound) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  std::string missing_service_id(kServiceIDA);
  std::string hosted_service_id(kServiceIDB);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementStringB);
  // Accept L2CAP connections on both service IDs (needed for g3 mock lookup),
  // but advertise only `hosted_service_id` so requests for `missing_service_id`
  // receive `kResponseServiceIdNotFound`.
  ErrorOr<int> psm_a = ble_server.StartAcceptingL2capConnections(
      missing_service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ErrorOr<int> psm_b = ble_server.StartAcceptingL2capConnections(
      hosted_service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_a.has_value());
  ASSERT_TRUE(psm_b.has_value());
  ASSERT_GT(psm_b.value(), 0);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(hosted_service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  BleTestPeer::ClearHostedGattCharacteristicValues(ble_server);

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      hosted_service_id, Pcp::kP2pPointToPoint,
                      PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(hosted_service_id));

  // Unhosted service ID alone returns kResponseServiceIdNotFound cleanly.
  mediums::AdvertisementReadResult missing_only_result;
  EXPECT_TRUE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_a.value(), {missing_service_id},
      missing_only_result));
  EXPECT_TRUE(missing_only_result.GetAdvertisements().empty());

  // Unhosted service ID followed by a hosted service ID still fetches the match.
  mediums::AdvertisementReadResult mixed_result;
  EXPECT_TRUE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_a.value(),
      {missing_service_id, hosted_service_id}, mixed_result));
  std::vector<const ByteArray*> ads = mixed_result.GetAdvertisements();
  ASSERT_EQ(ads.size(), 1u);
  absl::StatusOr<mediums::BleAdvertisement> parsed =
      mediums::BleAdvertisement::CreateBleAdvertisement(*ads[0]);
  ASSERT_TRUE(parsed.ok());
  EXPECT_EQ(parsed->GetData(), adv_bytes);

  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(missing_service_id));
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(hosted_service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(hosted_service_id));
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capSupportsMultipleServices) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  std::string service_id_a(kServiceIDA);
  std::string service_id_b(kServiceIDB);
  ByteArray adv_a = ByteArray::FromStringView(kAdvertisementString);
  ByteArray adv_b = ByteArray::FromStringView(kAdvertisementStringB);
  ErrorOr<int> psm_a = ble_server.StartAcceptingL2capConnections(
      service_id_a,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ErrorOr<int> psm_b = ble_server.StartAcceptingL2capConnections(
      service_id_b,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_a.has_value());
  ASSERT_TRUE(psm_b.has_value());
  ASSERT_GT(psm_a.value(), 0);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id_a, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_a)
                  .has_value());
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id_b, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_b)
                  .has_value());
  BleTestPeer::ClearHostedGattCharacteristicValues(ble_server);

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id_a, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(service_id_a));

  mediums::AdvertisementReadResult read_result;
  ASSERT_TRUE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_a.value(),
      {service_id_a, service_id_b}, read_result));
  std::vector<const ByteArray*> ads = read_result.GetAdvertisements();
  ASSERT_EQ(ads.size(), 2u);
  absl::StatusOr<mediums::BleAdvertisement> parsed_a =
      mediums::BleAdvertisement::CreateBleAdvertisement(*ads[0]);
  absl::StatusOr<mediums::BleAdvertisement> parsed_b =
      mediums::BleAdvertisement::CreateBleAdvertisement(*ads[1]);
  ASSERT_TRUE(parsed_a.ok());
  ASSERT_TRUE(parsed_b.ok());
  EXPECT_THAT(
      (std::vector<ByteArray>{parsed_a->GetData(), parsed_b->GetData()}),
      testing::UnorderedElementsAre(adv_a, adv_b));

  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id_a));
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id_b));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id_a));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id_b));
  env_.Stop();
}

TEST_F(BleTest, FetchAdvertisementOverL2capEnforcesMaxRequestsPerConnection) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  std::string service_id(kServiceIDA);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  BleTestPeer::ClearHostedGattCharacteristicValues(ble_server);

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(service_id));

  // Exactly 32 requests (kMaxL2capAdvRequestsPerConnection) succeed.
  std::vector<std::string> max_requests;
  max_requests.reserve(32);
  max_requests.push_back(service_id);
  for (int i = 0; i < 31; ++i) {
    max_requests.push_back(absl::StrCat("unknown_service_", i));
  }
  mediums::AdvertisementReadResult at_limit_result;
  EXPECT_TRUE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_result.value(), max_requests,
      at_limit_result));
  EXPECT_EQ(at_limit_result.GetAdvertisements().size(), 1u);

  // A 33rd request exceeds the per-connection cap and is closed by the server.
  std::vector<std::string> over_limit_requests;
  over_limit_requests.reserve(33);
  over_limit_requests.push_back(service_id);
  for (int i = 0; i < 32; ++i) {
    over_limit_requests.push_back(absl::StrCat("unknown_service_", i));
  }
  mediums::AdvertisementReadResult over_limit_result;
  EXPECT_FALSE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_result.value(),
      over_limit_requests, over_limit_result));
  EXPECT_TRUE(over_limit_result.GetAdvertisements().empty());

  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, AsyncStartScanningSynchronousFailureDoesNotDeadlockAndCleansUp) {
  FeatureFlags flags;
  flags.enable_ble_v2_async_scanning = true;
  env_.SetFeatureFlags(flags);

  env_.Start();
  BluetoothRadio radio;
  Ble ble{radio};
  radio.Enable();

  absl::Notification stop_called;
  BleTestPeer::SetAsyncScanningHook(
      ble,
      [&stop_called](const Uuid&, api::ble::TxPowerLevel,
                     api::ble::BleMedium::ScanningCallback callback) {
        // Invoke start_scanning_result synchronously while Ble::StartScanning
        // still holds Ble::mutex_.
        if (callback.start_scanning_result) {
          callback.start_scanning_result(absl::InternalError("sync fail"));
        }
        return std::make_unique<api::ble::BleMedium::ScanningSession>(
            api::ble::BleMedium::ScanningSession{
                .stop_scanning = [&stop_called]() {
                  if (!stop_called.HasBeenNotified()) {
                    stop_called.Notify();
                  }
                  return absl::OkStatus();
                },
            });
      });

  std::string service_id(kServiceIDA);
  EXPECT_TRUE(ble.StartScanning(service_id, Pcp::kP2pPointToPoint,
                                PowerLevel::kHighPower,
                                /*include_dct_advertisement=*/false, {})
                  .has_value());
  EXPECT_TRUE(stop_called.WaitForNotificationWithTimeout(kWaitDuration));
  BleTestPeer::WaitForBleThread(ble);
  EXPECT_FALSE(ble.IsScanning(service_id));
  env_.Stop();
}

TEST_F(BleTest, IncomingL2capHandshakeTimeoutUnblocksSubsequentClients) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  BleTestPeer::SetL2capAdvFetchTimeout(ble_server, absl::Milliseconds(100));

  std::string service_id(kServiceIDA);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [](std::unique_ptr<mediums::BleSocket>, const std::string&) {});
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  BleTestPeer::ClearHostedGattCharacteristicValues(ble_server);

  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(service_id));

  // Connect a raw stalling L2CAP client that sends zero bytes.
  CancellationFlag cancel_flag;
  BleL2capSocket stalled_socket = BleTestPeer::ConnectRawL2cap(
      ble_client, service_id, discovered_peripheral, psm_result.value(),
      &cancel_flag);
  ASSERT_TRUE(stalled_socket.IsValid());

  // The server's incoming handshake timeout should close the stalled client so
  // a subsequent advertisement fetch succeeds promptly.
  mediums::AdvertisementReadResult read_result;
  EXPECT_TRUE(BleTestPeer::FetchAdvertisementsOverL2cap(
      ble_client, discovered_peripheral, psm_result.value(), {service_id},
      read_result));
  EXPECT_EQ(read_result.GetAdvertisements().size(), 1u);

  stalled_socket.Close();
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, B13L2capFetchTimeoutSkipsGattFallback) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(false);
  env_.SetBleL2capAvailable(true);
  absl::Notification discovered_latch;
  BlePeripheral discovered_peripheral;
  BluetoothRadio radio_client;
  BluetoothRadio radio_server;
  Ble ble_client{radio_client};
  Ble ble_server{radio_server};
  radio_client.Enable();
  radio_server.Enable();

  std::string service_id(kServiceIDA);
  ByteArray adv_bytes = ByteArray::FromStringView(kAdvertisementString);

  // First discover the server peripheral normally over GATT so we have its
  // valid BlePeripheral handle.
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular, adv_bytes)
                  .has_value());
  ASSERT_TRUE(ble_client
                  .StartScanning(
                      service_id, Pcp::kP2pPointToPoint, PowerLevel::kHighPower,
                      /*include_dct_advertisement=*/false,
                      mediums::DiscoveredPeripheralCallback{
                          .peripheral_discovered_cb =
                              [&discovered_latch, &discovered_peripheral](
                                  BlePeripheral peripheral, const std::string&,
                                  const ByteArray&, bool) {
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_peripheral = std::move(peripheral);
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(ble_client.StopScanning(service_id));

  // Accept raw L2CAP connections on the server without writing any response so
  // the client's L2CAP advertisement fetch times out.
  absl::Mutex accepted_mutex;
  BleL2capSocket held_socket;
  ErrorOr<int> psm_result = ble_server.StartAcceptingL2capConnections(
      service_id,
      [&accepted_mutex, &held_socket](BleL2capSocket socket,
                                      const std::string&) {
        absl::MutexLock lock(accepted_mutex);
        held_socket = std::move(socket);
      });
  ASSERT_TRUE(psm_result.has_value());
  ASSERT_GT(psm_result.value(), 0);

  BleTestPeer::SetL2capAdvFetchTimeout(ble_client, absl::Milliseconds(100));
  mediums::AdvertisementReadResult read_result;
  BleTestPeer::ProcessFetchGattAdvertisementsRequest(
      ble_client, discovered_peripheral, /*num_slots=*/1, psm_result.value(),
      {service_id}, read_result);

  // On L2CAP timeout, ProcessFetchGattAdvertisementsRequest must NOT fall back
  // to GATT even though the GATT server still hosts the advertisement.
  EXPECT_TRUE(read_result.GetAdvertisements().empty());
  EXPECT_EQ(read_result.EvaluateRetryStatus(),
            mediums::AdvertisementReadResult::RetryStatus::kTooSoon);

  {
    absl::MutexLock lock(accepted_mutex);
    if (held_socket.IsValid()) {
      held_socket.Close();
    }
  }
  EXPECT_TRUE(ble_server.StopAcceptingL2capConnections(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(BleTest, B13StartAdvertisingPreemptsInstantOnLost) {
  env_.Start();
  env_.SetBleExtendedAdvertisementsAvailable(true);
  BluetoothRadio radio;
  radio.Enable();
  Ble ble{radio};

  ByteArray adv_a = ByteArray::FromStringView(kAdvertisementString);
  ByteArray adv_b = ByteArray::FromStringView(kAdvertisementStringB);
  ASSERT_TRUE(ble.StartAdvertising(std::string(kServiceIDA),
                                   PowerLevel::kHighPower,
                                   Ble::AdvertisingType::kFast, adv_a)
                  .has_value());
  ASSERT_TRUE(ble.StopAdvertising(std::string(kServiceIDA)));
  ASSERT_TRUE(BleTestPeer::IsOnLostAdvertising(ble));

  // Starting a foreground advertisement for another service must preempt the
  // active InstantOnLost advertisement so single-slot controllers don't clash.
  ASSERT_TRUE(ble.StartAdvertising(std::string(kServiceIDB),
                                   PowerLevel::kHighPower,
                                   Ble::AdvertisingType::kFast, adv_b)
                  .has_value());
  EXPECT_FALSE(BleTestPeer::IsOnLostAdvertising(ble));

  EXPECT_TRUE(ble.StopAdvertising(std::string(kServiceIDB)));
  env_.Stop();
}

}  // namespace
}  // namespace nearby::connections
