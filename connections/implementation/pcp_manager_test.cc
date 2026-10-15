// Copyright 2021 Google LLC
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

#include "connections/implementation/pcp_manager.h"

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/injected_bluetooth_device_store.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/mock_device.h"
#include "connections/implementation/simulation_user.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "connections/v3/listeners.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/medium_environment.h"

namespace nearby {
namespace connections {
namespace {

using ::testing::Return;

constexpr std::array<char, 6> kFakeMacAddress = {'a', 'b', 'c', 'd', 'e', 'f'};
constexpr char kServiceId[] = "service-id";
constexpr char kDeviceA[] = "device-A";
constexpr char kDeviceB[] = "device-B";

constexpr BooleanMediumSelector kTestCases[] = {
    BooleanMediumSelector{
        .ble = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
    },
    BooleanMediumSelector{
        .wifi_lan = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
        .ble = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
        .wifi_lan = true,
    },
    BooleanMediumSelector{
        .ble = true,
        .wifi_lan = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
        .ble = true,
        .wifi_lan = true,
    },
};

class PcpManagerTest : public ::testing::TestWithParam<BooleanMediumSelector> {
 protected:
  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_P(PcpManagerTest, CanCreateOne) {
  env_.Start();
  SimulationUser user(kDeviceA, GetParam());
  env_.Stop();
}

TEST_P(PcpManagerTest, CanCreateMany) {
  env_.Start();
  SimulationUser user_a(kDeviceA, GetParam());
  SimulationUser user_b(kDeviceB, GetParam());
  env_.Stop();
}

TEST_P(PcpManagerTest, CanAdvertise) {
  env_.Start();
  SimulationUser user_a(kDeviceA, GetParam());
  SimulationUser user_b(kDeviceB, GetParam());
  user_a.StartAdvertising(kServiceId, nullptr);
  env_.Stop();
}

TEST_P(PcpManagerTest, CanDiscover) {
  env_.Start();
  SimulationUser user_a("device-a", GetParam());
  SimulationUser user_b("device-b", GetParam());
  user_a.StartAdvertising(kServiceId, nullptr);
  absl::Notification notification;
  user_b.StartDiscovery(kServiceId, &notification);
  EXPECT_TRUE(
      notification.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
  EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
  user_b.StopDiscovery();
  env_.Stop();
}

TEST_P(PcpManagerTest, CanConnect) {
  env_.Start();
  SimulationUser user_a("device-a", GetParam());
  SimulationUser user_b("device-b", GetParam());
  absl::Notification discovery_notification;
  absl::Notification connection_notification_a;
  absl::Notification connection_notification_b;
  user_a.StartAdvertising(kServiceId, &connection_notification_a);
  user_b.StartDiscovery(kServiceId, &discovery_notification);
  EXPECT_TRUE(discovery_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
  EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
  user_b.RequestConnection(&connection_notification_b);
  EXPECT_TRUE(connection_notification_a.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_TRUE(connection_notification_b.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PcpManagerTest, CanAccept) {
  env_.Start();
  SimulationUser user_a("device-a", GetParam());
  SimulationUser user_b("device-b", GetParam());
  absl::Notification discovery_notification;
  absl::Notification connection_notification_a;
  absl::Notification connection_notification_b;
  absl::Notification accept_notification_a;
  absl::Notification accept_notification_b;
  user_a.StartAdvertising(kServiceId, &connection_notification_a);
  user_b.StartDiscovery(kServiceId, &discovery_notification);
  EXPECT_TRUE(discovery_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
  EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
  user_b.RequestConnection(&connection_notification_b);
  EXPECT_TRUE(connection_notification_a.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_TRUE(connection_notification_b.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  user_a.AcceptConnection(&accept_notification_a);
  user_b.AcceptConnection(&accept_notification_b);
  EXPECT_TRUE(accept_notification_a.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_TRUE(accept_notification_b.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PcpManagerTest, CanReject) {
  env_.Start();
  SimulationUser user_a("device-a", GetParam());
  SimulationUser user_b("device-b", GetParam());
  absl::Notification discovery_notification;
  absl::Notification connection_notification_a;
  absl::Notification connection_notification_b;
  absl::Notification reject_notification;
  user_a.StartAdvertising(kServiceId, &connection_notification_a);
  user_b.StartDiscovery(kServiceId, &discovery_notification);
  EXPECT_TRUE(discovery_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
  EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
  user_b.RequestConnection(&connection_notification_b);
  EXPECT_TRUE(connection_notification_a.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_TRUE(connection_notification_b.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  user_b.ExpectRejectedConnection(reject_notification);
  user_a.RejectConnection(nullptr);
  EXPECT_TRUE(reject_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PcpManagerTest, CanStartListeningForIncomingConnections) {
  env_.Start();
  BooleanMediumSelector selector = GetParam();
  SimulationUser user_a(kDeviceA, selector);
  absl::Notification start_notification;
  v3::ConnectionListeningOptions options;
  options.enable_ble_listening = selector.ble;
  options.enable_bluetooth_listening = selector.bluetooth;
  options.enable_wlan_listening = selector.wifi_lan;
  options.listening_mediums = selector.GetMediums(true);
  options.upgrade_mediums = selector.GetMediums(true);
  options.strategy = Strategy::kP2pCluster;
  user_a.StartListeningForIncomingConnections(&start_notification, "service",
                                              options, {Status::kSuccess});
  user_a.Stop();
  env_.Stop();
}

TEST_P(PcpManagerTest, StartListeningForIncomingConnectionsFailsNoStrategy) {
  env_.Start();
  BooleanMediumSelector selector = GetParam();
  SimulationUser user_a(kDeviceA, selector);
  absl::Notification start_notification;
  v3::ConnectionListeningOptions options;
  options.enable_ble_listening = selector.ble;
  options.enable_bluetooth_listening = selector.bluetooth;
  options.enable_wlan_listening = selector.wifi_lan;
  options.listening_mediums = selector.GetMediums(true);
  options.upgrade_mediums = selector.GetMediums(true);
  user_a.StartListeningForIncomingConnections(&start_notification, "service",
                                              options, {Status::kError});
  user_a.Stop();
  env_.Stop();
}

TEST_P(PcpManagerTest, CanConnectV3) {
  env_.Start();
  SimulationUser user_a("device-a", GetParam());
  SimulationUser user_b("device-b", GetParam());
  absl::Notification discovery_notification;
  absl::Notification connection_notification_a;
  absl::Notification connection_notification_b;
  user_a.StartAdvertising(kServiceId, &connection_notification_a);
  user_b.StartDiscovery(kServiceId, &discovery_notification);
  EXPECT_TRUE(discovery_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
  EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
  auto remote_device = MockNearbyDevice();
  EXPECT_CALL(remote_device, GetEndpointId)
      .WillRepeatedly(Return(std::string(user_b.GetDiscovered().endpoint_id)));
  user_b.RequestConnectionV3(&connection_notification_b, remote_device);
  EXPECT_TRUE(connection_notification_a.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  EXPECT_TRUE(connection_notification_b.WaitForNotificationWithTimeout(
      absl::Milliseconds(1000)));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

INSTANTIATE_TEST_SUITE_P(ParametrisedPcpManagerTest, PcpManagerTest,
                         ::testing::ValuesIn(kTestCases));

// Verifies that InjectEndpoint() can be run successfully; does not test the
// full connection flow given that normal discovery/advertisement is skipped.
// Note: Not parameterized because InjectEndpoint only works over Bluetooth.
TEST_F(PcpManagerTest, InjectEndpoint) {
  env_.Start();
  SimulationUser user_a(kDeviceA, BooleanMediumSelector{.bluetooth = true});
  user_a.StartDiscovery(kServiceId, /*latch=*/nullptr);
  user_a.InjectEndpoint(kServiceId, OutOfBandConnectionMetadata{
                                        .medium = Medium::BLUETOOTH,
                                        .remote_bluetooth_mac_address =
                                            ByteArray(kFakeMacAddress),
                                    });
  user_a.StopDiscovery();
  user_a.Stop();
  env_.Stop();
}

TEST_F(PcpManagerTest, TestUpdateDiscoveryFailsWithoutPcpHandler) {
  BooleanMediumSelector selector;
  selector.SetAll(true);
  env_.Start();
  SimulationUser user_a(kDeviceA, selector);
  EXPECT_EQ(user_a.UpdateDiscoveryOptions(kServiceId).value,
            Status::Value::kOutOfOrderApiCall);
  env_.Stop();
}

TEST_F(PcpManagerTest,
       StopDiscoveryAfterStrategySwitchCleansUpOriginatingHandler) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kBluetoothServiceId[] = "bt_service";
  static constexpr char kOtherServiceId[] = "other_service";
  static constexpr char kStarServiceId[] = "star_service";
  ByteArray bt_info{"bt_endpoint"};
  ByteArray wifi_info{"wifi_endpoint"};
  absl::Notification bt_found_latch;
  absl::Notification bt_lost_latch;
  absl::Notification wifi_found_latch;
  std::string bt_endpoint_id;
  std::string wifi_endpoint_id;
  std::string bt_lost_id;
  std::atomic<bool> other_lost{false};
  ClientProxy client_bt;
  auto client_other = std::make_unique<ClientProxy>();
  ClientProxy client_star;

  Mediums mediums_b;
  EndpointChannelManager ecm_b;
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_b;
  PcpManager pcp_manager_b(mediums_b, ecm_b, em_b, bwu_b, ibds_b);
  absl::Cleanup stop_b = [&]() {
    pcp_manager_b.StopDiscovery(&client_star);
    if (client_other != nullptr) {
      pcp_manager_b.StopDiscovery(client_other.get());
    }
    pcp_manager_b.StopDiscovery(&client_bt);
    pcp_manager_b.DisconnectFromEndpointManager();
    bwu_b.Shutdown();
  };

  DiscoveryOptions bt_cluster_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.bluetooth = true}}};
  ASSERT_EQ(pcp_manager_b.StartDiscovery(
                &client_bt, kBluetoothServiceId, bt_cluster_options,
                {
                    .endpoint_found_cb =
                        [&](const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string&) {
                          if (endpoint_info == bt_info &&
                              !bt_found_latch.HasBeenNotified()) {
                            bt_endpoint_id = endpoint_id;
                            bt_found_latch.Notify();
                          }
                        },
                    .endpoint_lost_cb =
                        [&](const std::string& endpoint_id) {
                          if (endpoint_id == bt_endpoint_id &&
                              !bt_lost_latch.HasBeenNotified()) {
                            bt_lost_id = endpoint_id;
                            bt_lost_latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});

  DiscoveryOptions other_cluster_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.bluetooth = true, .wifi_lan = true}}};
  ASSERT_EQ(pcp_manager_b.StartDiscovery(
                client_other.get(), kOtherServiceId, other_cluster_options,
                {
                    .endpoint_found_cb =
                        [&](const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string&) {
                          if (endpoint_info == wifi_info &&
                              !wifi_found_latch.HasBeenNotified()) {
                            wifi_endpoint_id = endpoint_id;
                            wifi_found_latch.Notify();
                          }
                        },
                    .endpoint_lost_cb =
                        [&](const std::string&) {
                          other_lost.store(true, std::memory_order_relaxed);
                        },
                }),
            Status{Status::kSuccess});

  {
    ClientProxy client_a_wifi;
    ClientProxy client_a_bt;
    Mediums mediums_a;
    EndpointChannelManager ecm_a;
    EndpointManager em_a(&ecm_a);
    BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
    InjectedBluetoothDeviceStore ibds_a;
    PcpManager pcp_manager_a(mediums_a, ecm_a, em_a, bwu_a, ibds_a);
    absl::Cleanup stop_a = [&]() {
      pcp_manager_a.StopAdvertising(&client_a_bt);
      pcp_manager_a.StopAdvertising(&client_a_wifi);
      pcp_manager_a.DisconnectFromEndpointManager();
      bwu_a.Shutdown();
    };

    AdvertisingOptions wifi_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.wifi_lan = true}}};
    ASSERT_EQ(pcp_manager_a.StartAdvertising(&client_a_wifi, kOtherServiceId,
                                             wifi_only_options,
                                             {.endpoint_info = wifi_info}),
              Status{Status::kSuccess});
    ASSERT_TRUE(wifi_found_latch.WaitForNotificationWithTimeout(
        absl::Seconds(1)));

    AdvertisingOptions bt_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.bluetooth = true}}};
    ASSERT_EQ(pcp_manager_a.StartAdvertising(&client_a_bt, kBluetoothServiceId,
                                             bt_only_options,
                                             {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    ASSERT_TRUE(bt_found_latch.WaitForNotificationWithTimeout(
        absl::Seconds(1)));

    // Append a cross-service BluetoothEndpoint on kOtherServiceId sharing
    // peer_a's api::BluetoothDevice, then stop WifiLan advertising so the
    // BluetoothEndpoint is the sole remaining medium for wifi_endpoint_id.
    ConnectionOptions append_bt_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{}}};
    append_bt_only_options.remote_bluetooth_mac_address =
        mediums_a.GetBluetoothRadio().GetBluetoothAdapter().GetAddress();
    EXPECT_EQ(pcp_manager_b.RequestConnection(
                  client_other.get(), wifi_endpoint_id,
                  {.endpoint_info = wifi_info}, append_bt_only_options),
              Status{Status::kError});

    pcp_manager_a.StopAdvertising(&client_a_wifi);
    env_.Sync();

    // Switch PcpManager::current_ to P2pStar before stopping and destroying
    // client_other.
    DiscoveryOptions star_wifi_options{
        {Strategy::kP2pStar, BooleanMediumSelector{.wifi_lan = true}}};
    ASSERT_EQ(pcp_manager_b.StartDiscovery(&client_star, kStarServiceId,
                                           star_wifi_options, {}),
              Status{Status::kSuccess});

    pcp_manager_b.StopDiscovery(client_other.get());
    client_other.reset();

    // Losing peer_a's Bluetooth device retires wifi_endpoint_id on the
    // P2pCluster handler and must not dereference the destroyed client_other.
    mediums_a.GetBluetoothRadio().Disable();
    EXPECT_TRUE(bt_lost_latch.WaitForNotificationWithTimeout(absl::Seconds(1)));
  }

  pcp_manager_b.StopDiscovery(&client_bt);
  EXPECT_EQ(bt_lost_id, bt_endpoint_id);
  EXPECT_FALSE(other_lost.load(std::memory_order_relaxed));
  EXPECT_FALSE(client_bt.IsDiscovering());
  EXPECT_FALSE(
      mediums_b.GetBluetoothClassic().IsDiscovering(kBluetoothServiceId));
}

TEST_F(PcpManagerTest, CancelPendingConnectionsCancelsPending) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  absl::Notification discovered;
  absl::Notification initiated_a;
  absl::Notification initiated_b;
  std::string endpoint_id;

  ClientProxy client_a;
  ClientProxy client_b;
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  PcpManager pcp_manager_a(mediums_a, ecm_a, em_a, bwu_a, ibds_a);
  absl::Cleanup stop_a = [&]() {
    pcp_manager_a.StopAdvertising(&client_a);
    pcp_manager_a.DisconnectFromEndpointManager();
    bwu_a.Shutdown();
  };

  Mediums mediums_b;
  EndpointChannelManager ecm_b;
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_b;
  PcpManager pcp_manager_b(mediums_b, ecm_b, em_b, bwu_b, ibds_b);
  absl::Cleanup stop_b = [&]() {
    pcp_manager_b.StopDiscovery(&client_b);
    pcp_manager_b.DisconnectFromEndpointManager();
    bwu_b.Shutdown();
  };

  const BooleanMediumSelector ble_only{.ble = true};
  AdvertisingOptions adv_options{{Strategy::kP2pCluster, ble_only}};
  DiscoveryOptions disc_options{{Strategy::kP2pCluster, ble_only}};
  ConnectionOptions conn_options{{Strategy::kP2pCluster, ble_only}};

  ASSERT_EQ(pcp_manager_a.StartAdvertising(
                &client_a, kServiceId, adv_options,
                {
                    .endpoint_info = ByteArray(kDeviceA),
                    .listener = {
                        .initiated_cb = [&initiated_a](
                                            const std::string&,
                                            const ConnectionResponseInfo&) {
                          if (!initiated_a.HasBeenNotified()) {
                            initiated_a.Notify();
                          }
                        },
                    },
                }),
            Status{Status::kSuccess});

  ASSERT_EQ(
      pcp_manager_b.StartDiscovery(
          &client_b, kServiceId, disc_options,
          {
              .endpoint_found_cb = [&](const std::string& id, const ByteArray&,
                                       const std::string&) {
                if (!discovered.HasBeenNotified()) {
                  endpoint_id = id;
                  discovered.Notify();
                }
              },
          }),
      Status{Status::kSuccess});
  ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(absl::Seconds(5)));

  client_b.AddCancellationFlag(endpoint_id);
  ASSERT_EQ(pcp_manager_b.RequestConnection(
                &client_b, endpoint_id,
                {
                    .endpoint_info = ByteArray(kDeviceB),
                    .listener = {
                        .initiated_cb = [&initiated_b](
                                            const std::string&,
                                            const ConnectionResponseInfo&) {
                          if (!initiated_b.HasBeenNotified()) {
                            initiated_b.Notify();
                          }
                        },
                    },
                },
                conn_options),
            Status{Status::kSuccess});
  ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(absl::Seconds(5)));
  ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Active delegation cancels client_b's pending connection across handlers_.
  pcp_manager_b.CancelPendingConnections(&client_b);
  EXPECT_EQ(pcp_manager_b.AcceptConnection(&client_b, endpoint_id, {}),
            Status{Status::kEndpointUnknown});
}

TEST_F(PcpManagerTest,
       StopAdvertisingRoutesToOriginatingHandlerAfterStrategySwitch) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ClientProxy client_a;
  ClientProxy client_b;
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  PcpManager pcp_manager(mediums, ecm, em, bwu, ibds);
  absl::Cleanup cleanup = [&]() {
    pcp_manager.StopDiscovery(&client_b);
    pcp_manager.DisconnectFromEndpointManager();
    bwu.Shutdown();
  };

  const BooleanMediumSelector bt_only{.bluetooth = true};
  AdvertisingOptions adv_options{{Strategy::kP2pCluster, bt_only}};
  DiscoveryOptions disc_options{{Strategy::kP2pStar, bt_only}};

  ASSERT_EQ(
      pcp_manager.StartAdvertising(&client_a, "service_a", adv_options,
                                   {.endpoint_info = ByteArray(kDeviceA)}),
      Status{Status::kSuccess});
  EXPECT_TRUE(client_a.IsAdvertising());
  EXPECT_TRUE(
      mediums.GetBluetoothClassic().IsAcceptingConnections("service_a"));

  // Switch PcpManager::current_ to P2P_STAR via another client.
  ASSERT_EQ(
      pcp_manager.StartDiscovery(&client_b, "service_b", disc_options, {}),
      Status{Status::kSuccess});
  EXPECT_TRUE(client_b.IsDiscovering());

  // StopAdvertising must still route to P2pClusterPcpHandler for client_a.
  pcp_manager.StopAdvertising(&client_a);
  EXPECT_FALSE(client_a.IsAdvertising());
  EXPECT_FALSE(
      mediums.GetBluetoothClassic().IsAcceptingConnections("service_a"));
}

TEST_F(PcpManagerTest,
       StopListeningRoutesToOriginatingHandlerAfterStrategySwitch) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ClientProxy client_a;
  ClientProxy client_b;
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  PcpManager pcp_manager(mediums, ecm, em, bwu, ibds);
  absl::Cleanup cleanup = [&]() {
    pcp_manager.StopDiscovery(&client_b);
    pcp_manager.DisconnectFromEndpointManager();
    bwu.Shutdown();
  };

  v3::ConnectionListeningOptions listening_options{
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = false,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = false,
      .enable_wifi_aware_listening = false,
  };
  auto [status, _] = pcp_manager.StartListeningForIncomingConnections(
      &client_a, "service_a", v3::ConnectionListener{}, listening_options);
  ASSERT_EQ(status, Status{Status::kSuccess});
  EXPECT_TRUE(client_a.IsListeningForIncomingConnections());
  EXPECT_TRUE(
      mediums.GetBluetoothClassic().IsAcceptingConnections("service_a"));

  // Switch PcpManager::current_ to P2P_STAR via another client.
  const BooleanMediumSelector bt_only{.bluetooth = true};
  DiscoveryOptions disc_options{{Strategy::kP2pStar, bt_only}};
  ASSERT_EQ(
      pcp_manager.StartDiscovery(&client_b, "service_b", disc_options, {}),
      Status{Status::kSuccess});

  // StopListeningForIncomingConnections must route to the originating handler.
  pcp_manager.StopListeningForIncomingConnections(&client_a);
  EXPECT_FALSE(client_a.IsListeningForIncomingConnections());
  EXPECT_FALSE(
      mediums.GetBluetoothClassic().IsAcceptingConnections("service_a"));
}

TEST_F(PcpManagerTest,
       UpdateAdvertisingOptionsRoutesToOriginatingHandlerAfterStrategySwitch) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  absl::Notification initiated_a;
  ClientProxy client_a;
  ClientProxy client_b;
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  PcpManager pcp_manager(mediums, ecm, em, bwu, ibds);
  absl::Cleanup cleanup = [&]() {
    pcp_manager.StopAdvertising(&client_a);
    pcp_manager.StopDiscovery(&client_b);
    pcp_manager.CancelPendingConnections(&client_a);
    em.UnregisterEndpointsForClient(&client_a);
    pcp_manager.DisconnectFromEndpointManager();
    bwu.Shutdown();
  };

  const BooleanMediumSelector bt_only{.bluetooth = true};
  const BooleanMediumSelector wifi_only{.wifi_lan = true};
  AdvertisingOptions initial_adv_options{{Strategy::kP2pCluster, bt_only}};
  DiscoveryOptions star_disc_options{{Strategy::kP2pStar, bt_only}};
  AdvertisingOptions updated_adv_options{{Strategy::kP2pCluster, wifi_only}};

  ASSERT_EQ(
      pcp_manager.StartAdvertising(
          &client_a, "service_a", initial_adv_options,
          {
              .endpoint_info = ByteArray(kDeviceA),
              .listener = {
                  .initiated_cb = [&initiated_a](
                                      const std::string&,
                                      const ConnectionResponseInfo&) {
                    if (!initiated_a.HasBeenNotified()) {
                      initiated_a.Notify();
                    }
                  },
              },
          }),
      Status{Status::kSuccess});
  EXPECT_TRUE(
      mediums.GetBluetoothClassic().IsAcceptingConnections("service_a"));

  // Switch PcpManager::current_ to P2P_STAR via another client.
  ASSERT_EQ(
      pcp_manager.StartDiscovery(&client_b, "service_b", star_disc_options, {}),
      Status{Status::kSuccess});

  // UpdateAdvertisingOptions must still route to P2pClusterPcpHandler for
  // client_a, so incoming connections over the updated medium are accepted on
  // P2pClusterPcpHandler and StopAdvertising cleans up the updated medium.
  ASSERT_EQ(pcp_manager.UpdateAdvertisingOptions(&client_a, "service_a",
                                                 updated_adv_options),
            Status{Status::kSuccess});
  EXPECT_FALSE(
      mediums.GetBluetoothClassic().IsAcceptingConnections("service_a"));
  EXPECT_TRUE(mediums.GetWifiLan().IsAcceptingConnections("service_a"));

  // Verify a P2P_CLUSTER peer can discover and connect to client_a on the
  // updated Wi-Fi LAN medium (confirming active_advertising_client_ids_ match).
  {
    absl::Notification found;
    absl::Notification initiated_peer;
    SimulationUser peer(kDeviceB, wifi_only);
    absl::Cleanup stop_peer = [&]() {
      peer.StopDiscovery();
      env_.Sync();
      peer.Stop();
    };
    peer.StartDiscovery("service_a", &found);
    ASSERT_TRUE(found.WaitForNotificationWithTimeout(absl::Seconds(5)));
    peer.RequestConnection(&initiated_peer);
    EXPECT_TRUE(initiated_a.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_TRUE(
        initiated_peer.WaitForNotificationWithTimeout(absl::Seconds(5)));
  }

  pcp_manager.StopAdvertising(&client_a);
  EXPECT_FALSE(client_a.IsAdvertising());
  EXPECT_FALSE(mediums.GetWifiLan().IsAcceptingConnections("service_a"));
}

TEST_F(PcpManagerTest,
       UpdateDiscoveryOptionsRoutesToOriginatingHandlerAfterStrategySwitch) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ClientProxy client_a;
  ClientProxy client_b;
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  PcpManager pcp_manager(mediums, ecm, em, bwu, ibds);
  absl::Cleanup cleanup = [&]() {
    pcp_manager.StopDiscovery(&client_a);
    pcp_manager.StopAdvertising(&client_b);
    pcp_manager.DisconnectFromEndpointManager();
    bwu.Shutdown();
  };

  const BooleanMediumSelector bt_only{.bluetooth = true};
  const BooleanMediumSelector wifi_only{.wifi_lan = true};
  DiscoveryOptions initial_disc_options{{Strategy::kP2pCluster, bt_only}};
  AdvertisingOptions star_adv_options{{Strategy::kP2pStar, bt_only}};
  DiscoveryOptions updated_disc_options{{Strategy::kP2pCluster, wifi_only}};

  ASSERT_EQ(
      pcp_manager.StartDiscovery(&client_a, "service_a", initial_disc_options,
                                 {}),
      Status{Status::kSuccess});
  EXPECT_TRUE(mediums.GetBluetoothClassic().IsDiscovering("service_a"));

  // Switch PcpManager::current_ to P2P_STAR via another client.
  ASSERT_EQ(
      pcp_manager.StartAdvertising(&client_b, "service_b", star_adv_options,
                                   {.endpoint_info = ByteArray(kDeviceB)}),
      Status{Status::kSuccess});

  // UpdateDiscoveryOptions must still route to P2pClusterPcpHandler for
  // client_a.
  ASSERT_EQ(pcp_manager.UpdateDiscoveryOptions(&client_a, "service_a",
                                               updated_disc_options),
            Status{Status::kSuccess});
  EXPECT_FALSE(mediums.GetBluetoothClassic().IsDiscovering("service_a"));
  EXPECT_TRUE(mediums.GetWifiLan().IsDiscovering("service_a"));

  pcp_manager.StopDiscovery(&client_a);
  EXPECT_FALSE(client_a.IsDiscovering());
  EXPECT_FALSE(mediums.GetWifiLan().IsDiscovering("service_a"));
}

}  // namespace
}  // namespace connections
}  // namespace nearby
