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
#include "absl/cleanup/cleanup.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/implementation/ble_advertisement.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/ble_l2cap_packet.h"
#include "connections/implementation/mediums/ble/ble_socket.h"
#include "connections/implementation/mediums/ble/discovered_peripheral_callback.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_classic_interface.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/power_level.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/device.h"
#include "internal/platform/ble.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/single_thread_executor.h"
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

struct BlePcpAdvertisingTestParams {
  bool enable_ble_l2cap = false;
  bool refactor_ble_l2cap = false;
};

class BlePcpAdvertisingTest
    : public testing::TestWithParam<BlePcpAdvertisingTestParams> {
 public:
  void SetUp() override {
    NearbyFlags::GetInstance().OverrideInt64FlagValue(
        config_package_nearby::nearby_connections_feature::
            kBlePeripheralLostTimeoutMillis,
        /*ms=*/kPeripheralLostTimeoutInMillis);
  }

  void TearDown() override {
    env_.Stop();
    env_.SetFeatureFlags(FeatureFlags{});
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

 protected:
  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_P(BlePcpAdvertisingTest, StartAndStopPcpAdvertising) {
  const BlePcpAdvertisingTestParams test_params = GetParam();
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
      test_params.enable_ble_l2cap);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      test_params.refactor_ble_l2cap);
  env_.Start();
  if (test_params.enable_ble_l2cap) {
    env_.SetBleL2capAvailable(true);
  }
  ClientProxy server_client;
  ClientProxy connecting_client;
  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  absl::Notification discovered_latch;
  std::optional<BlePeripheral> discovered_peripheral;

  BluetoothRadio radio_server;
  BluetoothRadio radio_client;
  std::unique_ptr<BluetoothClassicInterface> bt_server =
      CreateBluetoothClassic(radio_server);
  Ble ble_server(radio_server, bt_server.get());
  Ble ble_client(radio_client);
  absl::Cleanup cleanup = [&accepted_channel, this] {
    if (accepted_channel != nullptr) {
      accepted_channel->Close();
    }
    env_.Stop();
  };
  std::string service_id(kServiceIDA);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      ble_server.StartPcpAdvertising(
          server_client, params,
          [&accepted_client, &accepted_channel, &accepted_medium,
           &incoming_latch](ClientProxy* client, ByteArray,
                            std::unique_ptr<EndpointChannel> channel,
                            location::nearby::proto::connections::Medium medium,
                            NearbyDevice::Type) {
            accepted_client = client;
            accepted_channel = std::move(channel);
            accepted_medium = medium;
            if (!incoming_latch.HasBeenNotified()) {
              incoming_latch.Notify();
            }
          });
  ASSERT_TRUE(start_result.has_value());
  EXPECT_EQ(start_result.value(),
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_TRUE(ble_server.IsAdvertising(service_id));
  EXPECT_TRUE(ble_server.IsAcceptingConnections(service_id));
  EXPECT_EQ(ble_server.IsAcceptingL2capConnections(service_id),
            test_params.enable_ble_l2cap);
  if (bt_server->IsAvailable()) {
    EXPECT_TRUE(bt_server->IsAcceptingConnections(service_id));
  }

  ASSERT_TRUE(radio_client.Enable());
  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id, Pcp::kP2pCluster, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              {
                  .peripheral_discovered_cb =
                      [&discovered_peripheral, &discovered_latch](
                          BlePeripheral peripheral, const std::string&,
                          const ByteArray&, bool) {
                        discovered_peripheral = peripheral;
                        if (!discovered_latch.HasBeenNotified()) {
                          discovered_latch.Notify();
                        }
                      },
              })
          .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(discovered_peripheral.has_value());

  connecting_client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), service_id,
      location::nearby::proto::connections::Medium::BLE,
      WebRtcState::kConnectable,
      BleEndpointInfo{.ble_peripheral = *discovered_peripheral});
  ConnectResult connect_result =
      ble_client.ConnectToEndpoint(connecting_client, endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});
  ASSERT_NE(connect_result.endpoint_channel, nullptr);
  EXPECT_EQ(
      connect_result.endpoint_channel->GetMedium(),
      test_params.enable_ble_l2cap
          ? location::nearby::proto::connections::Medium::BLE_L2CAP
          : location::nearby::proto::connections::Medium::BLE);

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_EQ(
      accepted_channel->GetMedium(),
      test_params.enable_ble_l2cap
          ? location::nearby::proto::connections::Medium::BLE_L2CAP
          : location::nearby::proto::connections::Medium::BLE);

  connect_result.endpoint_channel->Close();
  accepted_channel->Close();
  EXPECT_TRUE(ble_client.StopScanning(service_id));
  ble_server.StopPcpAdvertising(server_client);
  EXPECT_FALSE(ble_server.IsAdvertising(service_id));
  EXPECT_FALSE(ble_server.IsAcceptingConnections(service_id));
  EXPECT_FALSE(ble_server.IsAcceptingL2capConnections(service_id));
  if (bt_server->IsAvailable()) {
    bt_server->StopAcceptingConnections(service_id);
  }
}

INSTANTIATE_TEST_SUITE_P(
    BlePcpAdvertisingTestSuite, BlePcpAdvertisingTest,
    testing::Values(
        BlePcpAdvertisingTestParams{.enable_ble_l2cap = false,
                                    .refactor_ble_l2cap = false},
        BlePcpAdvertisingTestParams{.enable_ble_l2cap = false,
                                    .refactor_ble_l2cap = true},
        BlePcpAdvertisingTestParams{.enable_ble_l2cap = true,
                                    .refactor_ble_l2cap = false},
        BlePcpAdvertisingTestParams{.enable_ble_l2cap = true,
                                    .refactor_ble_l2cap = true}),
    [](const testing::TestParamInfo<BlePcpAdvertisingTestParams>& info) {
      std::string name;
      if (info.param.enable_ble_l2cap) {
        name += "L2cap";
      }
      if (info.param.refactor_ble_l2cap) {
        name += "Refactor";
      }
      return name.empty() ? "Default" : name;
    });

TEST_F(BleTest, StartAndStopPcpAdvertisingWithDctEnabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableDct, true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap, true);
  env_.Start();
  env_.SetBleL2capAvailable(true);
  ClientProxy server_client;
  absl::Notification discovered_latch;
  std::optional<BlePeripheral> discovered_peripheral;
  ByteArray discovered_advertisement_bytes;

  BluetoothRadio radio_server;
  BluetoothRadio radio_client;
  Ble ble_server(radio_server);
  Ble ble_client(radio_client);
  absl::Cleanup cleanup = [this] { env_.Stop(); };
  std::string service_id(kServiceIDA);
  // Endpoint info with a valid DCT device name header (25 bytes), matching
  // P2pClusterPcpHandlerTestWithParam::CanConnectWithDctEnabled.
  ByteArray dct_endpoint_info(
      "\x22\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x07"
      "Test de",
      25);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = dct_endpoint_info,
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      ble_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(start_result.has_value());
  EXPECT_EQ(start_result.value(),
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_TRUE(ble_server.IsAdvertising(service_id));
  EXPECT_TRUE(ble_server.IsAcceptingL2capConnections(service_id));

  ASSERT_TRUE(radio_client.Enable());
  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id, Pcp::kP2pCluster, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/true,
              {
                  .peripheral_discovered_cb =
                      [&discovered_peripheral, &discovered_advertisement_bytes,
                       &discovered_latch](BlePeripheral peripheral,
                                          const std::string&,
                                          const ByteArray& advertisement_bytes,
                                          bool) {
                        discovered_peripheral = peripheral;
                        discovered_advertisement_bytes = advertisement_bytes;
                        if (!discovered_latch.HasBeenNotified()) {
                          discovered_latch.Notify();
                        }
                      },
              })
          .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(discovered_peripheral.has_value());
  EXPECT_FALSE(discovered_advertisement_bytes.Empty());
  absl::StatusOr<BleAdvertisement> parsed_advertisement =
      BleAdvertisement::CreateBleAdvertisement(/*fast_advertisement=*/false,
                                               discovered_advertisement_bytes);
  ASSERT_TRUE(parsed_advertisement.ok());
  EXPECT_NE(parsed_advertisement->GetEndpointId(), "ABCD");
  EXPECT_EQ(parsed_advertisement->GetWebRtcState(),
            WebRtcState::kUnconnectable);

  EXPECT_TRUE(ble_client.StopScanning(service_id));
  ble_server.StopPcpAdvertising(server_client);
  EXPECT_FALSE(ble_server.IsAdvertising(service_id));
  EXPECT_FALSE(ble_server.IsAcceptingConnections(service_id));
  EXPECT_FALSE(ble_server.IsAcceptingL2capConnections(service_id));
}

TEST_F(BleTest, StartPcpAdvertisingForwardsBluetoothClassicIncomingConnection) {
  env_.Start();
  ClientProxy server_client;
  ClientProxy connecting_client;
  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;

  BluetoothRadio radio_server;
  BluetoothRadio radio_client;
  std::unique_ptr<BluetoothClassicInterface> bt_server =
      CreateBluetoothClassic(radio_server);
  std::unique_ptr<BluetoothClassicInterface> bt_client =
      CreateBluetoothClassic(radio_client);
  if (!bt_server->IsAvailable() || !bt_client->IsAvailable()) {
    GTEST_SKIP() << "Bluetooth Classic is not available in this build.";
  }

  Ble ble_server(radio_server, bt_server.get());
  absl::Cleanup cleanup = [&accepted_channel, this] {
    if (accepted_channel != nullptr) {
      accepted_channel->Close();
    }
    env_.Stop();
  };
  std::string service_id(kServiceIDA);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      ble_server.StartPcpAdvertising(
          server_client, params,
          [&accepted_client, &accepted_channel, &accepted_medium,
           &incoming_latch](ClientProxy* client, ByteArray,
                            std::unique_ptr<EndpointChannel> channel,
                            location::nearby::proto::connections::Medium medium,
                            NearbyDevice::Type) {
            accepted_client = client;
            accepted_channel = std::move(channel);
            accepted_medium = medium;
            if (!incoming_latch.HasBeenNotified()) {
              incoming_latch.Notify();
            }
          });
  ASSERT_TRUE(start_result.has_value());
  ASSERT_TRUE(bt_server->IsAcceptingConnections(service_id));

  ASSERT_TRUE(radio_client.Enable());
  BluetoothDevice remote_device =
      bt_client->GetRemoteDevice(bt_server->GetAddress());
  ASSERT_TRUE(remote_device.IsValid());
  connecting_client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint bt_endpoint(
      "ABCD", ByteArray("endpoint_info"), service_id,
      location::nearby::proto::connections::Medium::BLUETOOTH,
      WebRtcState::kUnconnectable,
      BluetoothEndpointInfo{.bluetooth_device = remote_device});
  ConnectResult connect_result =
      bt_client->ConnectToEndpoint(connecting_client, bt_endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});
  ASSERT_NE(connect_result.endpoint_channel, nullptr);

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::BLUETOOTH);

  connect_result.endpoint_channel->Close();
  accepted_channel->Close();
  ble_server.StopPcpAdvertising(server_client);
  bt_server->StopAcceptingConnections(service_id);
}

TEST_F(BleTest, StartPcpAdvertisingLowPowerSkipsBluetoothClassicListening) {
  env_.Start();
  ClientProxy server_client;
  BluetoothRadio radio_server;
  std::unique_ptr<BluetoothClassicInterface> bt_server =
      CreateBluetoothClassic(radio_server);
  Ble ble_server(radio_server, bt_server.get());
  absl::Cleanup cleanup = [this] { env_.Stop(); };
  std::string service_id(kServiceIDA);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});

  AdvertisingOptions options;
  options.low_power = true;
  options.enable_bluetooth_listening = false;
  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
      .advertising_options = options,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      ble_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(start_result.has_value());
  EXPECT_EQ(start_result.value(),
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_TRUE(ble_server.IsAdvertising(service_id));
  EXPECT_FALSE(bt_server->IsAcceptingConnections(service_id));

  ble_server.StopPcpAdvertising(server_client);
  EXPECT_FALSE(ble_server.IsAdvertising(service_id));
}

TEST_F(BleTest, StartPcpAdvertisingFailsWithInvalidAdvertisement) {
  env_.Start();
  ClientProxy client;
  BluetoothRadio radio;
  Ble ble(radio);
  absl::Cleanup cleanup = [this] { env_.Stop(); };
  std::string service_id(kServiceIDA);
  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "INVALID_TOO_LONG",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      ble.StartPcpAdvertising(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_THAT(
      result,
      HasErrorResultCode(
          OperationResultCode::NEARBY_BLE_ADVERTISE_TO_BYTES_FAILURE));
  EXPECT_FALSE(ble.IsAcceptingConnections(service_id));
}

TEST_F(BleTest, IsListeningAllowedMatchesOptions) {
  BluetoothRadio radio;
  Ble ble(radio);
  v3::ConnectionListeningOptions options;
  options.enable_ble_listening = true;
  EXPECT_TRUE(ble.IsListeningAllowed(options));
  options.enable_ble_listening = false;
  EXPECT_FALSE(ble.IsListeningAllowed(options));
}

TEST_P(BlePcpAdvertisingTest, StartAndStopPcpListening) {
  const BlePcpAdvertisingTestParams test_params = GetParam();
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
      test_params.enable_ble_l2cap);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      test_params.refactor_ble_l2cap);
  env_.Start();
  if (test_params.enable_ble_l2cap) {
    env_.SetBleL2capAvailable(true);
  }
  ClientProxy server_client;
  ClientProxy connecting_client;
  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type accepted_device_type = NearbyDevice::Type::kUnknownDevice;
  absl::Notification discovered_latch;
  std::optional<BlePeripheral> discovered_peripheral;

  BluetoothRadio radio_server;
  BluetoothRadio radio_client;
  Ble ble_server(radio_server);
  Ble ble_client(radio_client);
  absl::Cleanup cleanup = [&accepted_channel, this] {
    if (accepted_channel != nullptr) {
      accepted_channel->Close();
    }
    env_.Stop();
  };
  ASSERT_TRUE(radio_server.Enable());
  ASSERT_TRUE(radio_client.Enable());
  std::string service_id(kServiceIDA);
  v3::ConnectionListeningOptions options;
  options.enable_ble_listening = true;
  options.listening_endpoint_type = NearbyDevice::Type::kPresenceDevice;
  server_client.StartedListeningForIncomingConnections(
      service_id, Strategy::kP2pCluster, {}, options);

  PcpListeningParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .options = options,
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      start_result = ble_server.StartPcpListening(
          server_client, params,
          [&accepted_client, &accepted_channel, &accepted_medium,
           &accepted_device_type, &incoming_latch](
              ClientProxy* client, ByteArray,
              std::unique_ptr<EndpointChannel> channel,
              location::nearby::proto::connections::Medium medium,
              NearbyDevice::Type device_type) {
            accepted_client = client;
            accepted_channel = std::move(channel);
            accepted_medium = medium;
            accepted_device_type = device_type;
            if (!incoming_latch.HasBeenNotified()) {
              incoming_latch.Notify();
            }
          });
  ASSERT_TRUE(start_result.has_value());
  ASSERT_TRUE(start_result->has_value());
  EXPECT_EQ(start_result->value(),
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_TRUE(ble_server.IsAcceptingConnections(service_id));
  EXPECT_EQ(ble_server.IsAcceptingL2capConnections(service_id),
            test_params.enable_ble_l2cap);

  // Duplicate start while already accepting returns nullopt.
  EXPECT_EQ(ble_server.StartPcpListening(
                server_client, params,
                [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                   location::nearby::proto::connections::Medium,
                   NearbyDevice::Type) {}),
            std::nullopt);

  // Advertise so ble_client can discover the server peripheral and connect.
  ByteArray advertisement_bytes =
      ByteArray::FromStringView(kAdvertisementString);
  ASSERT_TRUE(ble_server
                  .StartAdvertising(service_id, PowerLevel::kHighPower,
                                    Ble::AdvertisingType::kRegular,
                                    advertisement_bytes)
                  .has_value());
  ASSERT_TRUE(
      ble_client
          .StartScanning(
              service_id, Pcp::kP2pCluster, PowerLevel::kHighPower,
              /*include_dct_advertisement=*/false,
              {
                  .peripheral_discovered_cb =
                      [&discovered_peripheral, &discovered_latch](
                          BlePeripheral peripheral, const std::string&,
                          const ByteArray&, bool) {
                        discovered_peripheral = peripheral;
                        if (!discovered_latch.HasBeenNotified()) {
                          discovered_latch.Notify();
                        }
                      },
              })
          .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(discovered_peripheral.has_value());

  connecting_client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), service_id,
      location::nearby::proto::connections::Medium::BLE,
      WebRtcState::kConnectable,
      BleEndpointInfo{.ble_peripheral = *discovered_peripheral});
  ConnectResult connect_result =
      ble_client.ConnectToEndpoint(connecting_client, endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});
  ASSERT_NE(connect_result.endpoint_channel, nullptr);

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_EQ(accepted_device_type, NearbyDevice::Type::kPresenceDevice);
  EXPECT_EQ(
      accepted_channel->GetMedium(),
      test_params.enable_ble_l2cap
          ? location::nearby::proto::connections::Medium::BLE_L2CAP
          : location::nearby::proto::connections::Medium::BLE);

  connect_result.endpoint_channel->Close();
  accepted_channel->Close();
  EXPECT_TRUE(ble_client.StopScanning(service_id));
  EXPECT_TRUE(ble_server.StopAdvertising(service_id));
  ble_server.StopPcpListening(server_client);
  EXPECT_FALSE(ble_server.IsAcceptingConnections(service_id));
  EXPECT_FALSE(ble_server.IsAcceptingL2capConnections(service_id));
}

TEST_F(BleTest, StartPcpListeningReturnsErrorWithEmptyServiceId) {
  env_.Start();
  BluetoothRadio radio;
  ASSERT_TRUE(radio.Enable());
  Ble ble(radio);
  ClientProxy client;
  PcpListeningParams params{
      .service_id = "",
      .local_endpoint_id = "ABCD",
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      ble.StartPcpListening(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_error());
  EXPECT_EQ(result->error().operation_result_code(),
            OperationResultCode::CLIENT_BLE_DUPLICATE_DISCOVERING);
  EXPECT_FALSE(ble.IsAcceptingConnections(""));
  EXPECT_FALSE(ble.IsAcceptingL2capConnections(""));
}

TEST_F(BleTest, StartPcpListeningDuplicateReturnsNulloptWhenL2capUnavailable) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap, true);
  env_.Start();
  env_.SetBleL2capAvailable(false);
  ClientProxy server_client;
  BluetoothRadio radio;
  ASSERT_TRUE(radio.Enable());
  Ble ble(radio);
  absl::Cleanup cleanup = [this] { env_.Stop(); };
  std::string service_id(kServiceIDA);
  server_client.StartedListeningForIncomingConnections(
      service_id, Strategy::kP2pCluster, {}, {});

  PcpListeningParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
  };
  auto noop_cb = [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                    location::nearby::proto::connections::Medium,
                    NearbyDevice::Type) {};
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      first_result = ble.StartPcpListening(server_client, params, noop_cb);
  ASSERT_TRUE(first_result.has_value());
  ASSERT_TRUE(first_result->has_value());
  EXPECT_EQ(first_result->value(),
            location::nearby::proto::connections::Medium::BLE);
  EXPECT_TRUE(ble.IsAcceptingConnections(service_id));
  EXPECT_FALSE(ble.IsAcceptingL2capConnections(service_id));

  // Second call retries L2CAP (which still fails) while GATT is already
  // accepting, and must return std::nullopt rather than an Error.
  EXPECT_EQ(ble.StartPcpListening(server_client, params, noop_cb),
            std::nullopt);

  ble.StopPcpListening(server_client);
  EXPECT_FALSE(ble.IsAcceptingConnections(service_id));
}

}  // namespace
}  // namespace nearby::connections
