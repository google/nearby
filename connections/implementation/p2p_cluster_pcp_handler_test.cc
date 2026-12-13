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

#include "connections/implementation/p2p_cluster_pcp_handler.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/bluetooth_device_name.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/injected_bluetooth_device_store.h"
#include "connections/implementation/mediums/ble/ble_socket.h"
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/mock_endpoint_channel.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/device.h"
#include "internal/platform/ble.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/bluetooth_classic.h"
#include "internal/platform/implementation/wifi_lan.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/wifi_aware_service_info.h"
#include "internal/platform/wifi_lan.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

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
        .awdl = true,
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
        .web_rtc = true,
        .wifi_lan = true,
    },
};

class P2pClusterPcpHandlerTest : public testing::Test {
 protected:
  struct TestPeer {
    Mediums mediums;
    EndpointChannelManager ecm;
    EndpointManager em{&ecm};
    BwuManager bwu{mediums, em, ecm, {}, {}};
    InjectedBluetoothDeviceStore ibds;
    P2pClusterPcpHandler handler{&mediums, &em, &ecm, &bwu, ibds};

    ~TestPeer() { bwu.Shutdown(); }
  };

  void SetUp() override {
    LOG(INFO) << "SetUp: begin";
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
    SetBleExtendedAdvertisementsAvailable(false);
  }

  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

  void SetBleExtendedAdvertisementsAvailable(bool available) {
    env_.SetBleExtendedAdvertisementsAvailable(available);
  }

  AdvertisingOptions GetBluetoothOnlyAdvertisingOptions() {
    return AdvertisingOptions{
        {Strategy::kP2pCluster,
         BooleanMediumSelector{
             .bluetooth = true,
         }},
    };
  }

  AdvertisingOptions GetBluetoothAndBleAdvertisingOptions() {
    return AdvertisingOptions{
        {Strategy::kP2pCluster,
         BooleanMediumSelector{
             .bluetooth = true,
             .ble = true,
         }},
    };
  }

  DiscoveryOptions GetBluetoothOnlyDiscoveryOptions() {
    return DiscoveryOptions{
        {Strategy::kP2pCluster,
         BooleanMediumSelector{
             .bluetooth = true,
         }},
    };
  }

  DiscoveryOptions GetBluetoothAndBleDiscoveryOptions() {
    return DiscoveryOptions{
        {Strategy::kP2pCluster,
         BooleanMediumSelector{
             .bluetooth = true,
             .ble = true,
         }},
    };
  }

  // Returns a 6 bytes mac address from a given address.
  // address: it is in format of "01:02:03:04:05:06".
  ByteArray GetSixBytesMacAddress(MacAddress address) {
    uint8_t bytes[6];
    address.ToBytes(bytes);
    return ByteArray(reinterpret_cast<char*>(bytes), 6);
  }

  std::string EncodeBluetoothDeviceName(absl::string_view endpoint_id,
                                        const ByteArray& endpoint_info) const {
    return std::string(BluetoothDeviceName(
        BluetoothDeviceName::Version::kV1, Pcp::kP2pCluster, endpoint_id,
        Utils::Sha256Hash(service_id_,
                          BluetoothDeviceName::kServiceIdHashLength),
        endpoint_info, ByteArray{}, WebRtcState::kUnconnectable));
  }

  void NotifyBluetoothDeviceState(BluetoothAdapter& adapter,
                                  api::BluetoothDevice& device, bool enabled,
                                  BluetoothAdapter::ScanMode scan_mode) {
    env_.OnBluetoothAdapterChangedState(adapter.GetImpl(), device,
                                        device.GetName(), enabled, scan_mode);
  }

  Status RequestConnection(TestPeer& peer, ClientProxy* client,
                           const std::string& endpoint_id,
                           const ByteArray& endpoint_info,
                           const ConnectionOptions& options = {}) {
    client->AddCancellationFlag(endpoint_id);
    return peer.handler.RequestConnection(
        client, endpoint_id, {.endpoint_info = endpoint_info}, options);
  }

  void RunCanConnectHelper(BooleanMediumSelector selector);

  ClientProxy client_a_;
  ClientProxy client_b_;
  ClientProxy client_c_;
  std::string service_id_{"service"};
  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

void P2pClusterPcpHandlerTest::RunCanConnectHelper(
    BooleanMediumSelector selector) {
  env_.Start();
  std::string endpoint_name_a{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  BluetoothRadio& radio_a = mediums_a.GetBluetoothRadio();
  BluetoothRadio& radio_b = mediums_b.GetBluetoothRadio();
  radio_a.GetBluetoothAdapter().SetName("BT Device A");
  radio_b.GetBluetoothAdapter().SetName("BT Device B");
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  absl::Notification discover_latch;
  absl::Notification connect_latch_a;
  absl::Notification connect_latch_b;
  struct DiscoveredInfo {
    std::string endpoint_id;
    ByteArray endpoint_info;
    std::string service_id;
  } discovered;

  // Build options locally using passed selector!
  AdvertisingOptions advertising_options = {{Strategy::kP2pCluster, selector}};
  DiscoveryOptions discovery_options = {{Strategy::kP2pCluster, selector}};
  ConnectionOptions connection_options = {{Strategy::kP2pCluster, selector}};

  EXPECT_EQ(
      handler_a.StartAdvertising(
          &client_a_, service_id_, advertising_options,
          {
              .endpoint_info = ByteArray{endpoint_name_a},
              .listener =
                  {
                      .initiated_cb =
                          [&connect_latch_a](
                              const std::string& endpoint_id,
                              const ConnectionResponseInfo& info) {
                            LOG(INFO)
                                << "StartAdvertising: initiated_cb called";
                            connect_latch_a.Notify();
                          },
                  },
          }),
      Status{Status::kSuccess});
  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, discovery_options,
                {
                    .endpoint_found_cb =
                        [&discover_latch, &discovered](
                            const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id
                                    << ", endpoint_info="
                                    << std::string{endpoint_info};
                          discovered = {
                              .endpoint_id = endpoint_id,
                              .endpoint_info = endpoint_info,
                              .service_id = service_id,
                          };
                          if (!discover_latch.HasBeenNotified()) {
                            discover_latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});

  EXPECT_TRUE(
      discover_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(endpoint_name_a, std::string{discovered.endpoint_info});

  const std::string kBssid = "34:36:3B:C7:8C:71";
  const std::int32_t kFreq = 5200;

  connection_options.connection_info.supports_5_ghz = true;
  connection_options.connection_info.bssid = kBssid;
  connection_options.connection_info.ap_frequency = kFreq;

  client_b_.AddCancellationFlag(discovered.endpoint_id);
  handler_b.RequestConnection(
      &client_b_, discovered.endpoint_id,
      {.endpoint_info = discovered.endpoint_info,
       .listener =
           {
               .initiated_cb =
                   [&connect_latch_b](const std::string& endpoint_id,
                                      const ConnectionResponseInfo& info) {
                     LOG(INFO) << "RequestConnection: initiated_cb called";
                     connect_latch_b.Notify();
                   },
           }},
      connection_options);
  std::string client_b_local_endpoint = client_b_.GetLocalEndpointId();

  EXPECT_TRUE(
      connect_latch_a.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(
      connect_latch_b.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(client_b_.Is5GHzSupported(discovered.endpoint_id));
  EXPECT_EQ(client_b_.GetBssid(discovered.endpoint_id), kBssid);
  EXPECT_EQ(client_b_.GetApFrequency(discovered.endpoint_id), kFreq);
  // When connection is established, EndpointManager will setup KeepAliveManager
  // loop. When it fails, the connection will be dismantled. Since this a unit
  // test, KeepAliveManager won't be really up. The disconnection may happen
  // before the following check, which cause the check fail. So we check the
  // connection status first.
  if (client_b_.IsConnectedToEndpoint(discovered.endpoint_id)) {
    EXPECT_EQ(client_a_.Is5GHzSupported(client_b_local_endpoint),
              mediums_b.GetWifi().GetCapability().supports_5_ghz);
    EXPECT_EQ(client_a_.GetBssid(client_b_local_endpoint),
              mediums_b.GetWifi().GetInformation().bssid);
    EXPECT_EQ(client_a_.GetApFrequency(client_b_local_endpoint),
              mediums_b.GetWifi().GetInformation().ap_frequency);
  }

  handler_a.StopAdvertising(&client_a_);
  handler_b.StopDiscovery(&client_b_);
  bwu_a.Shutdown();
  bwu_b.Shutdown();
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, NoBluetoothDiscoveryWhenRadioIsOff) {
  env_.Start();
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  P2pClusterPcpHandler handler(&mediums, &em, &ecm, &bwu, ibds);
  mediums.GetBluetoothRadio().Disable();
  handler.StartDiscovery(&client_a_, service_id_,
                         GetBluetoothOnlyDiscoveryOptions(), {});
  EXPECT_FALSE(mediums.GetBluetoothClassic().IsDiscovering(service_id_));
  handler.StopDiscovery(&client_a_);

  handler.StartDiscovery(&client_a_, service_id_,
                         GetBluetoothAndBleDiscoveryOptions(), {});
  EXPECT_FALSE(mediums.GetBluetoothClassic().IsDiscovering(service_id_));
  EXPECT_TRUE(mediums.GetBle().IsScanning(service_id_));

  mediums.GetBluetoothRadio().Enable();
  handler.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothCanDiscoveryWhenBluetoothDiscoveryRunning) {
  std::string endpoint_name{"endpoint_name"};

  env_.Start();
  // Enable BLE extended advertisement for client_a_.
  env_.SetBleExtendedAdvertisementsAvailable(true);
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  InjectedBluetoothDeviceStore ibds_a;
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  // Disable BLE extended advertisement for client_b_.
  env_.SetBleExtendedAdvertisementsAvailable(false);
  Mediums mediums_b;
  EndpointChannelManager ecm_b;
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  absl::Notification latch;

  EXPECT_EQ(handler_a.StartDiscovery(&client_a_, service_id_,
                                     GetBluetoothOnlyDiscoveryOptions(), {}),
            Status{Status::kSuccess});

  EXPECT_TRUE(mediums_a.GetBluetoothClassic().IsDiscovering(service_id_));

  // Start another service discovery
  EXPECT_EQ(
      handler_a.StartDiscovery(
          &client_c_, "new_service_id", GetBluetoothAndBleDiscoveryOptions(),
          {
              .endpoint_found_cb =
                  [&latch](const std::string& endpoint_id,
                           const ByteArray& endpoint_info,
                           const std::string& service_id) {
                    LOG(INFO) << "Device discovered: id=" << endpoint_id;
                    if (!latch.HasBeenNotified()) {
                      latch.Notify();
                    }
                  },
          }),
      Status{Status::kSuccess});

  // Start Bluetooth discovery when found legacy device.
  EXPECT_EQ(
      handler_b.StartAdvertising(&client_b_, "new_service_id",
                                 GetBluetoothAndBleAdvertisingOptions(),
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});

  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));

  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest,
       StartAdvertisingFailsWhenBleAcceptFailsAndL2capDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
      false);
  env_.Start();
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  P2pClusterPcpHandler handler(&mediums, &em, &ecm, &bwu, ibds);
  AdvertisingOptions options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
  options.low_power = true;

  for (bool refactor_ble_l2cap : {true, false}) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
        refactor_ble_l2cap);
    EXPECT_NE(
        handler.StartAdvertising(&client_a_, /*service_id=*/"", options,
                                 {.endpoint_info = ByteArray{"endpoint_name"}}),
        Status{Status::kSuccess});
    EXPECT_FALSE(mediums.GetBle().IsAdvertising(""));
  }
  env_.Stop();
}

class P2pClusterPcpHandlerTestWithParam
    : public P2pClusterPcpHandlerTest,
      public ::testing::WithParamInterface</*mediums=*/BooleanMediumSelector> {
 protected:
  void SetUp() override {
    LOG(INFO) << "SetUp: begin";
    env_.SetBleExtendedAdvertisementsAvailable(false);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableDct, true);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
        true);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
        false);
    if (advertising_options_.allowed.ble) {
      LOG(INFO) << "SetUp: BLE enabled";
    }
    if (advertising_options_.allowed.bluetooth) {
      LOG(INFO) << "SetUp: BT enabled";
    }
    if (advertising_options_.allowed.wifi_lan) {
      LOG(INFO) << "SetUp: WifiLan enabled";
    }
    if (advertising_options_.allowed.web_rtc) {
      LOG(INFO) << "SetUp: WebRTC enabled";
    }
    if (advertising_options_.allowed.awdl) {
      LOG(INFO) << "SetUp: Awdl enabled";
    }
    LOG(INFO) << "SetUp: end";
  }

  ConnectionOptions connection_options_{
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
  };
  AdvertisingOptions advertising_options_{
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
  };
  DiscoveryOptions discovery_options_{
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
  };
};

TEST_P(P2pClusterPcpHandlerTestWithParam, CanConstructOne) {
  env_.Start();
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  InjectedBluetoothDeviceStore ibds;
  P2pClusterPcpHandler handler(&mediums, &em, &ecm, &bwu, ibds);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanConstructMultiple) {
  env_.Start();
  Mediums mediums_a;
  Mediums mediums_b;
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanAdvertise) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  handler_a.StopAdvertising(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanAdvertiseWithBleL2capRefactor) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  handler_a.StopAdvertising(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, AdvertiseForLegacyDeviceWithBt) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  // advertising for legacy device depends on both BT and BLE enabled.
  if (GetParam().bluetooth) {
    EXPECT_TRUE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  handler_a.StopAdvertising(&client_a_);
  if (GetParam().bluetooth) {
    EXPECT_FALSE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanUpdateAdvertisingOptions) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  // Reset medium states.
  mediums_a.GetBluetoothClassic().TurnOffDiscoverability();
  ASSERT_FALSE(mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  mediums_a.GetBluetoothClassic().StopAcceptingConnections(service_id_);
  ASSERT_FALSE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  mediums_a.GetWifiLan().StopAcceptingConnections(service_id_);
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  mediums_a.GetWifiLan().StopAdvertising(service_id_);
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  mediums_a.GetBle().StopAcceptingConnections(service_id_);
  ASSERT_FALSE(mediums_a.GetBle().IsAcceptingConnections(service_id_));
  mediums_a.GetBle().StopAdvertising(service_id_);
  ASSERT_FALSE(mediums_a.GetBle().IsAdvertising(service_id_));
  BooleanMediumSelector enabled = advertising_options_.allowed;
  if (enabled.bluetooth) {
    EXPECT_FALSE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsAdvertising(service_id_));
  EXPECT_EQ(enabled.wifi_lan,
            mediums_a.GetWifiLan().IsAdvertising(service_id_));
  EXPECT_EQ(
      enabled.bluetooth || enabled.ble,
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  EXPECT_EQ(enabled.bluetooth,
            mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  if (enabled.bluetooth) {
    EXPECT_TRUE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  // Turn discoverability back on
  mediums_a.GetBluetoothClassic().TurnOnDiscoverability(service_id_);
  AdvertisingOptions new_options{
      {
          Strategy::kP2pCluster,
          enabled,
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      true,   // low_power
  };
  EXPECT_EQ(
      handler_a.UpdateAdvertisingOptions(&client_a_, service_id_, new_options),
      Status{Status::kSuccess});
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsAdvertising(service_id_));
  // Low power won't restart BT, nor BLE advertising for legacy device.
  if (enabled.bluetooth) {
    EXPECT_FALSE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  EXPECT_FALSE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  EXPECT_FALSE(mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  EXPECT_FALSE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  handler_a.StopAdvertising(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam,
       CanUpdateAdvertisingOptionsNoLowPower) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  BooleanMediumSelector enabled = advertising_options_.allowed;
  // Reset medium states.
  mediums_a.GetBluetoothClassic().TurnOffDiscoverability();
  ASSERT_FALSE(mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  mediums_a.GetBluetoothClassic().StopAcceptingConnections(service_id_);
  ASSERT_FALSE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  mediums_a.GetWifiLan().StopAcceptingConnections(service_id_);
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  mediums_a.GetWifiLan().StopAdvertising(service_id_);
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  mediums_a.GetBle().StopAcceptingConnections(service_id_);
  ASSERT_FALSE(mediums_a.GetBle().IsAcceptingConnections(service_id_));
  mediums_a.GetBle().StopAdvertising(service_id_);
  ASSERT_FALSE(mediums_a.GetBle().IsAdvertising(service_id_));
  AdvertisingOptions old_options{
      {
          Strategy::kP2pCluster,
          enabled,
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      true,   // low_power
      false,  // enable_bluetooth_listening
  };
  if (enabled.bluetooth) {
    EXPECT_FALSE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, old_options,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsAdvertising(service_id_));
  EXPECT_EQ(enabled.wifi_lan,
            mediums_a.GetWifiLan().IsAdvertising(service_id_));
  EXPECT_EQ(
      enabled.bluetooth,
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  if (enabled.bluetooth) {
    EXPECT_TRUE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  EXPECT_EQ(enabled.bluetooth,
            mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  EXPECT_EQ(handler_a.UpdateAdvertisingOptions(&client_a_, service_id_,
                                               advertising_options_),
            Status{Status::kSuccess});
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsAdvertising(service_id_));
  if (enabled.bluetooth) {
    EXPECT_TRUE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  EXPECT_EQ(enabled.wifi_lan,
            mediums_a.GetWifiLan().IsAdvertising(service_id_));
  EXPECT_EQ(enabled.bluetooth,
            mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  EXPECT_EQ(
      enabled.bluetooth || enabled.ble,
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  handler_a.StopAdvertising(&client_a_);
  if (enabled.bluetooth) {
    EXPECT_FALSE(mediums_a.GetBle().IsAdvertisingForLegacyDevice(service_id_));
  }
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanDiscover) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  absl::Notification latch;
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, discovery_options_,
                {
                    .endpoint_found_cb =
                        [&latch](const std::string& endpoint_id,
                                 const ByteArray& endpoint_info,
                                 const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id;
                          if (!latch.HasBeenNotified()) {
                            latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  // We discovered endpoint over one medium. Before we finish the test, we have
  // to stop discovery for other mediums that may be still ongoing.
  handler_b.StopDiscovery(&client_b_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanDiscoverLegacy) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  absl::Notification latch;
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, discovery_options_,
                {
                    .endpoint_found_cb =
                        [&latch](const std::string& endpoint_id,
                                 const ByteArray& endpoint_info,
                                 const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id;
                          if (!latch.HasBeenNotified()) {
                            latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});
  // advertising for legacy device depends on both BT and BLE enabled.
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  // We discovered endpoint over one medium. Before we finish the test, we have
  // to stop discovery for other mediums that may be still ongoing.
  handler_b.StopDiscovery(&client_b_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, PauseBluetoothClassicDiscovery) {
  // Skip the case which not disable bluetooth scanning.
  if (!advertising_options_.allowed.bluetooth ||
      !advertising_options_.allowed.ble) {
    return;
  }

  env_.SetBleExtendedAdvertisementsAvailable(true);
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  EXPECT_EQ(
      handler_a.StartDiscovery(&client_a_, service_id_, discovery_options_, {}),
      Status{Status::kSuccess});

  EXPECT_TRUE(mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_FALSE(mediums_a.GetBluetoothClassic().IsDiscovering(service_id_));
  // Before we finish the test, we have to stop discovery for other mediums that
  // may be still ongoing.
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, ResumeBluetoothClassicDiscovery) {
  // Skip the case which not disable bluetooth scanning.
  if (!advertising_options_.allowed.bluetooth ||
      !advertising_options_.allowed.ble) {
    return;
  }

  std::string endpoint_name{"endpoint_name"};

  env_.Start();
  // Enable BLE extended advertisement for client_a_.
  env_.SetBleExtendedAdvertisementsAvailable(true);
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  InjectedBluetoothDeviceStore ibds_a;
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  // Disable BLE extended advertisement for client_b_.
  env_.SetBleExtendedAdvertisementsAvailable(false);
  Mediums mediums_b;
  EndpointChannelManager ecm_b;
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  absl::Notification latch;

  EXPECT_EQ(handler_a.StartDiscovery(
                &client_a_, service_id_, discovery_options_,
                {
                    .endpoint_found_cb =
                        [&latch](const std::string& endpoint_id,
                                 const ByteArray& endpoint_info,
                                 const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id;
                          if (!latch.HasBeenNotified()) {
                            latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});

  EXPECT_TRUE(mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_FALSE(mediums_a.GetBluetoothClassic().IsDiscovering(service_id_));

  EXPECT_EQ(
      handler_b.StartAdvertising(&client_b_, service_id_, advertising_options_,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});

  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  absl::SleepFor(absl::Milliseconds(100));

  EXPECT_TRUE(mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_TRUE(mediums_a.GetBluetoothClassic().IsDiscovering(service_id_));

  // Before we finish the test, we have to stop discovery for other mediums that
  // may be still ongoing.
  handler_b.StopAdvertising(&client_b_);
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanBluetoothDiscoverChangeName) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  // For the first time we find the device with the old name.
  absl::Notification first_found_latch;
  // For the second time we "find" the device with the new name.
  absl::Notification second_found_latch;
  // For when the name is changed.
  absl::Notification lost_latch;
  AdvertisingOptions advertising_options = {
      {
          Strategy::kP2pCluster,
          BooleanMediumSelector{
              .bluetooth = true,
          },
      },
  };

  DiscoveryOptions discovery_options = {
      {
          Strategy::kP2pCluster,
          BooleanMediumSelector{
              .bluetooth = true,
          },
      },
  };
  bool first = false;
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, discovery_options,
                {
                    .endpoint_found_cb =
                        [&](const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id;
                          if (!first) {
                            first_found_latch.Notify();
                            first = true;
                          } else if (!second_found_latch.HasBeenNotified()) {
                            second_found_latch.Notify();
                          }
                        },
                    .endpoint_lost_cb =
                        [&](const std::string& id) {
                          LOG(INFO) << "Device lost: id=" << id;
                          if (!lost_latch.HasBeenNotified()) {
                            lost_latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});
  ASSERT_TRUE(mediums_a.GetBluetoothRadio().IsAdapterValid());
  BluetoothDeviceName name(
      mediums_a.GetBluetoothRadio().GetBluetoothAdapter().GetName());
  BluetoothDeviceName new_name(name.GetVersion(), name.GetPcp(),
                               name.GetEndpointId(), name.GetServiceIdHash(),
                               ByteArray("BT Device A"), name.GetUwbAddress(),
                               name.GetWebRtcState());
  first_found_latch.WaitForNotification();
  mediums_a.GetBluetoothRadio().GetBluetoothAdapter().SetName(
      std::string(new_name));
  second_found_latch.WaitForNotification();
  lost_latch.WaitForNotification();
  handler_b.StopDiscovery(&client_b_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanUpdateDiscoveryOptions) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  EXPECT_EQ(
      handler_a.StartDiscovery(&client_a_, service_id_, discovery_options_, {}),
      Status{Status::kSuccess});
  BooleanMediumSelector enabled = GetParam();
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_EQ(enabled.wifi_lan,
            mediums_a.GetWifiLan().IsDiscovering(service_id_));
  DiscoveryOptions new_options{
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      false,  // is_out_of_band_connection
      "",     // fast_advertisement_service_uuid
      true,   // low_power
  };
  EXPECT_EQ(
      handler_a.UpdateDiscoveryOptions(&client_a_, service_id_, new_options),
      Status{Status::kSuccess});
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_FALSE(mediums_a.GetWifiLan().IsDiscovering(service_id_));
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanUpdateDiscoveryOptionsNoLowPower) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  BooleanMediumSelector old_enabled = discovery_options_.allowed;
  BooleanMediumSelector new_enabled = old_enabled;
  if (!new_enabled.ble) {
    new_enabled.ble = true;
  }
  // Reset medium states.
  mediums_a.GetBluetoothClassic().TurnOffDiscoverability();
  ASSERT_FALSE(mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  mediums_a.GetWifiLan().StopDiscovery(service_id_);
  ASSERT_FALSE(mediums_a.GetWifiLan().IsDiscovering(service_id_));
  mediums_a.GetBle().StopScanning(service_id_);
  ASSERT_FALSE(mediums_a.GetBle().IsScanning(service_id_));
  DiscoveryOptions old_options = discovery_options_;
  old_options.low_power = true;
  old_options.allowed = old_enabled;
  DiscoveryOptions new_options = discovery_options_;
  new_options.allowed = new_enabled;
  // Start discovery
  EXPECT_EQ(handler_a.StartDiscovery(&client_a_, service_id_, old_options, {}),
            Status{Status::kSuccess});
  EXPECT_EQ(old_enabled.ble, mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_EQ(old_enabled.wifi_lan,
            mediums_a.GetWifiLan().IsDiscovering(service_id_));
  EXPECT_EQ(old_enabled.bluetooth,
            mediums_a.GetBluetoothClassic().StopDiscovery(service_id_));
  LOG(INFO) << "started discovery";
  // Update discovery options
  EXPECT_TRUE(
      handler_a.UpdateDiscoveryOptions(&client_a_, service_id_, new_options)
          .Ok());
  LOG(INFO) << "updated discovery options";
  EXPECT_EQ(new_enabled.ble, mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_EQ(new_enabled.wifi_lan,
            mediums_a.GetWifiLan().IsDiscovering(service_id_));
  EXPECT_EQ(new_enabled.bluetooth,
            mediums_a.GetBluetoothClassic().StopDiscovery(service_id_));
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam,
       UpdateDiscoveryOptionsSkipMediumRestart) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  BooleanMediumSelector enabled = discovery_options_.allowed;
  // Reset medium states.
  mediums_a.GetBluetoothClassic().TurnOffDiscoverability();
  ASSERT_FALSE(mediums_a.GetBluetoothClassic().TurnOffDiscoverability());
  mediums_a.GetWifiLan().StopDiscovery(service_id_);
  ASSERT_FALSE(mediums_a.GetWifiLan().IsDiscovering(service_id_));
  mediums_a.GetBle().StopScanning(service_id_);
  ASSERT_FALSE(mediums_a.GetBle().IsScanning(service_id_));
  // Start discovery
  EXPECT_EQ(
      handler_a.StartDiscovery(&client_a_, service_id_, discovery_options_, {}),
      Status{Status::kSuccess});
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsScanning(service_id_));

  EXPECT_EQ(enabled.wifi_lan,
            mediums_a.GetWifiLan().IsDiscovering(service_id_));
  EXPECT_EQ(enabled.bluetooth,
            mediums_a.GetBluetoothClassic().StopDiscovery(service_id_));
  // Update discovery options
  auto result = handler_a.UpdateDiscoveryOptions(&client_a_, service_id_,
                                                 discovery_options_);
  EXPECT_TRUE(result.Ok());
  LOG(INFO) << "updated discovery options";
  EXPECT_EQ(enabled.ble, mediums_a.GetBle().IsScanning(service_id_));
  EXPECT_EQ(enabled.wifi_lan,
            mediums_a.GetWifiLan().IsDiscovering(service_id_));
  // We didn't restart the medium.
  EXPECT_FALSE(mediums_a.GetBluetoothClassic().StopDiscovery(service_id_));
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanConnect) {
  RunCanConnectHelper(GetParam());
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanConnectWithDctEnabled) {
  env_.Start();
  // DCT advertisement truncates the device name to 7 bytes.
  // "Test device" (11 bytes) -> "Test de" (7 bytes).
  // The endpoint info is constructed by advertisements::BuildEndpointInfo which
  // adds some overhead.
  // For DCT, it seems to be 18 bytes prefix + truncated device name.
  // 18 + 7 = 25 bytes.
  ByteArray endpoint_info_a{
      "\x22\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x07"
      "Test de",
      25};
  ClientProxy client_a;
  ClientProxy client_b;

  Mediums mediums_a;
  Mediums mediums_b;
  BluetoothRadio& radio_a = mediums_a.GetBluetoothRadio();
  BluetoothRadio& radio_b = mediums_b.GetBluetoothRadio();
  radio_a.GetBluetoothAdapter().SetName("BT Device A");
  radio_b.GetBluetoothAdapter().SetName("BT Device B");
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  absl::Notification discover_latch;
  absl::Notification connect_latch_a;
  absl::Notification connect_latch_b;
  struct DiscoveredInfo {
    std::string endpoint_id;
    ByteArray endpoint_info;
    std::string service_id;
  } discovered;
  EXPECT_EQ(
      handler_a.StartAdvertising(
          &client_a, service_id_, advertising_options_,
          {
              .endpoint_info = endpoint_info_a,
              .listener =
                  {
                      .initiated_cb =
                          [&connect_latch_a](
                              const std::string& endpoint_id,
                              const ConnectionResponseInfo& info) {
                            LOG(INFO)
                                << "StartAdvertising: initiated_cb called";
                            connect_latch_a.Notify();
                          },
                  },
          }),
      Status{Status::kSuccess});
  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b, service_id_, discovery_options_,
                {
                    .endpoint_found_cb =
                        [&discover_latch, &discovered](
                            const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id
                                    << ", endpoint_info="
                                    << std::string{endpoint_info};
                          discovered = {
                              .endpoint_id = endpoint_id,
                              .endpoint_info = endpoint_info,
                              .service_id = service_id,
                          };
                          if (!discover_latch.HasBeenNotified()) {
                            discover_latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});

  EXPECT_TRUE(
      discover_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(endpoint_info_a, discovered.endpoint_info);

  const std::string kBssid = "34:36:3B:C7:8C:71";
  const std::int32_t kFreq = 5200;

  connection_options_.connection_info.supports_5_ghz = true;
  connection_options_.connection_info.bssid = kBssid;
  connection_options_.connection_info.ap_frequency = kFreq;

  client_b.AddCancellationFlag(discovered.endpoint_id);
  handler_b.RequestConnection(
      &client_b, discovered.endpoint_id,
      {.endpoint_info = discovered.endpoint_info,
       .listener =
           {
               .initiated_cb =
                   [&connect_latch_b](const std::string& endpoint_id,
                                      const ConnectionResponseInfo& info) {
                     LOG(INFO) << "RequestConnection: initiated_cb called";
                     connect_latch_b.Notify();
                   },
           }},
      connection_options_);
  std::string client_b_local_endpoint = client_b.GetLocalEndpointId();

  EXPECT_TRUE(
      connect_latch_a.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(
      connect_latch_b.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(client_b.Is5GHzSupported(discovered.endpoint_id));
  EXPECT_EQ(client_b.GetBssid(discovered.endpoint_id), kBssid);
  EXPECT_EQ(client_b.GetApFrequency(discovered.endpoint_id), kFreq);
  // When connection is established, EndpointManager will setup KeepAliveManager
  // loop. When it fails, the connection will be dismantled. Since this a unit
  // test, KeepAliveManager won't be really up. The disconnection may happen
  // before the following check, which cause the check fail. So we check the
  // connection status first.
  if (client_b.IsConnectedToEndpoint(discovered.endpoint_id)) {
    EXPECT_EQ(client_a.Is5GHzSupported(client_b_local_endpoint),
              mediums_b.GetWifi().GetCapability().supports_5_ghz);
    EXPECT_EQ(client_a.GetBssid(client_b_local_endpoint),
              mediums_b.GetWifi().GetInformation().bssid);
    EXPECT_EQ(client_a.GetApFrequency(client_b_local_endpoint),
              mediums_b.GetWifi().GetInformation().ap_frequency);
  }

  handler_a.StopAdvertising(&client_a);
  handler_b.StopDiscovery(&client_b);
  bwu_a.Shutdown();
  bwu_b.Shutdown();
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam,
       CanStartListeningForIncomingConnections) {
  env_.Start();
  Mediums mediums_a;
  BluetoothRadio& radio_a = mediums_a.GetBluetoothRadio();
  radio_a.GetBluetoothAdapter().SetName("BT Device A");
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  v3::ConnectionListeningOptions v3_options{
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
  };
  // make sure mediums are not accepting before calling handler.
  ASSERT_FALSE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  ASSERT_FALSE(mediums_a.GetBle().IsAcceptingConnections(service_id_));

  // call handler.
  auto result = handler_a.StartListeningForIncomingConnections(
      &client_a_, service_id_, v3_options, {});
  // now check to make sure we are in fact accepting connections.
  EXPECT_TRUE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  EXPECT_TRUE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  EXPECT_TRUE(mediums_a.GetBle().IsAcceptingConnections(service_id_));
  EXPECT_EQ(result.second.size(), 3);
  ASSERT_TRUE(client_a_.IsListeningForIncomingConnections());
  EXPECT_EQ(client_a_.GetListeningForIncomingConnectionsServiceId(),
            service_id_);
  EXPECT_EQ(client_a_.GetListeningOptions().enable_ble_listening,
            v3_options.enable_ble_listening);
  EXPECT_EQ(client_a_.GetListeningOptions().enable_bluetooth_listening,
            v3_options.enable_bluetooth_listening);
  EXPECT_EQ(client_a_.GetListeningOptions().enable_wlan_listening,
            v3_options.enable_wlan_listening);
  EXPECT_EQ(client_a_.GetListeningOptions().strategy, v3_options.strategy);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam,
       CanStopListeningForIncomingConnections) {
  env_.Start();
  Mediums mediums_a;
  BluetoothRadio& radio_a = mediums_a.GetBluetoothRadio();
  radio_a.GetBluetoothAdapter().SetName("BT Device A");
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  v3::ConnectionListeningOptions v3_options{
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
  };
  // make sure mediums are not accepting before calling handler.
  ASSERT_FALSE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  ASSERT_FALSE(mediums_a.GetBle().IsAcceptingConnections(service_id_));
  // call handler.
  auto result = handler_a.StartListeningForIncomingConnections(
      &client_a_, service_id_, v3_options, {});
  // now check to make sure we are in fact accepting connections.
  ASSERT_TRUE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  ASSERT_TRUE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  ASSERT_TRUE(mediums_a.GetBle().IsAcceptingConnections(service_id_));
  // stop.
  handler_a.StopListeningForIncomingConnections(&client_a_);
  EXPECT_FALSE(
      mediums_a.GetBluetoothClassic().IsAcceptingConnections(service_id_));
  EXPECT_FALSE(mediums_a.GetWifiLan().IsAcceptingConnections(service_id_));
  EXPECT_FALSE(mediums_a.GetBle().IsAcceptingConnections(service_id_));
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanAwdlDiscovery) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  InjectedBluetoothDeviceStore ibds_a;
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  EXPECT_EQ(handler_a.StartDiscovery(&client_a_, service_id_,
                                     DiscoveryOptions{
                                         {Strategy::kP2pCluster,
                                          BooleanMediumSelector{
                                              .awdl = true,
                                          }},
                                     },
                                     {}),
            Status{Status::kSuccess});

  EXPECT_TRUE(mediums_a.GetAwdl().IsDiscovering(service_id_));

  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanAwdlWifiLanDiscovery) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  InjectedBluetoothDeviceStore ibds_a;
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  EXPECT_EQ(handler_a.StartDiscovery(&client_a_, service_id_,
                                     DiscoveryOptions{
                                         {Strategy::kP2pCluster,
                                          BooleanMediumSelector{
                                              .wifi_lan = true,
                                              .awdl = true,
                                          }},
                                     },
                                     {}),
            Status{Status::kSuccess});

  EXPECT_TRUE(mediums_a.GetAwdl().IsDiscovering(service_id_));
  EXPECT_TRUE(mediums_a.GetWifiLan().IsDiscovering(service_id_));

  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanAwdlAdvertise) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_,
                                 AdvertisingOptions{{Strategy::kP2pCluster,
                                                     BooleanMediumSelector{
                                                         .awdl = true,
                                                     }}},
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_TRUE(mediums_a.GetAwdl().IsAdvertising(service_id_));
  EXPECT_FALSE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  handler_a.StopAdvertising(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanAwdlWifiLanAdvertise) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_,
                                 AdvertisingOptions{{Strategy::kP2pCluster,
                                                     BooleanMediumSelector{
                                                         .wifi_lan = true,
                                                         .awdl = true,
                                                     }}},
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_TRUE(mediums_a.GetAwdl().IsAdvertising(service_id_));
  EXPECT_TRUE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  handler_a.StopAdvertising(&client_a_);
  env_.Stop();
}

TEST_P(P2pClusterPcpHandlerTestWithParam, CanUpdateAwdlDiscoveryOptions) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  discovery_options_.allowed.wifi_lan = true;
  discovery_options_.allowed.awdl = false;
  EXPECT_EQ(
      handler_a.StartDiscovery(&client_a_, service_id_, discovery_options_, {}),
      Status{Status::kSuccess});
  EXPECT_TRUE(mediums_a.GetWifiLan().IsDiscovering(service_id_));
  EXPECT_FALSE(mediums_a.GetAwdl().IsDiscovering(service_id_));
  discovery_options_.allowed.wifi_lan = false;
  discovery_options_.allowed.awdl = true;
  EXPECT_EQ(handler_a.UpdateDiscoveryOptions(&client_a_, service_id_,
                                             discovery_options_),
            Status{Status::kSuccess});
  EXPECT_FALSE(mediums_a.GetWifiLan().IsDiscovering(service_id_));
  EXPECT_TRUE(mediums_a.GetAwdl().IsDiscovering(service_id_));
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanUpdateAwdlAdvertisingOptions) {
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  AdvertisingOptions advertising_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{}}};
  advertising_options.allowed.wifi_lan = true;
  EXPECT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, advertising_options,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  EXPECT_TRUE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  EXPECT_FALSE(mediums_a.GetAwdl().IsAdvertising(service_id_));
  advertising_options.allowed.wifi_lan = false;
  advertising_options.allowed.awdl = true;
  EXPECT_EQ(handler_a.UpdateAdvertisingOptions(&client_a_, service_id_,
                                               advertising_options),
            Status{Status::kSuccess});
  EXPECT_FALSE(mediums_a.GetWifiLan().IsAdvertising(service_id_));
  EXPECT_TRUE(mediums_a.GetAwdl().IsAdvertising(service_id_));
  handler_a.StopAdvertising(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, FailedToInjectEndpointWithoutDiscovery) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  ByteArray remote_bluetooth_mac_address("\x01\x02\x03\x04\x05\x06");
  MacAddress mac_address;
  MacAddress::FromBytes(absl::MakeSpan(reinterpret_cast<const uint8_t*>(
                                           remote_bluetooth_mac_address.data()),
                                       remote_bluetooth_mac_address.size()),
                        mac_address);
  OutOfBandConnectionMetadata metadata = {
      .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
      .endpoint_id = "ABCD",
      .endpoint_info = ByteArray("endpoint_info"),
      .remote_bluetooth_mac_address = remote_bluetooth_mac_address,
  };

  handler_a.InjectEndpoint(&client_a_, service_id_, metadata);
  env_.Sync();

  EXPECT_FALSE(ibds_a.IsInjectedDevice(mac_address));
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanInjectEndpoint) {
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  DiscoveryOptions discovery_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{
           .bluetooth = true,
       }},
      /* auto_upgrade_bandwidth= */ false,
      /* enforce_topology_constraints= */ false,
      /* is_out_of_band_connection= */ true,
  };

  absl::Notification found_latch;
  std::string found_endpoint_id;

  EXPECT_EQ(
      handler_a.StartDiscovery(&client_a_, service_id_, discovery_options,
                               {
                                   .endpoint_found_cb =
                                       [&](const std::string& endpoint_id,
                                           const ByteArray& endpoint_info,
                                           const std::string& service_id) {
                                         found_endpoint_id = endpoint_id;
                                         if (!found_latch.HasBeenNotified()) {
                                           found_latch.Notify();
                                         }
                                       },
                               }),
      Status{Status::kSuccess});

  std::string endpoint_id = "ABCD";
  std::string endpoint_info_name = "endpoint_info";
  ByteArray endpoint_info(endpoint_info_name);

  OutOfBandConnectionMetadata metadata = {
      .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
      .endpoint_id = endpoint_id,
      .endpoint_info = endpoint_info,
      .remote_bluetooth_mac_address = GetSixBytesMacAddress(
          mediums_a.GetBluetoothRadio().GetBluetoothAdapter().GetAddress()),
  };

  handler_a.InjectEndpoint(&client_a_, service_id_, metadata);

  EXPECT_TRUE(
      found_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(found_endpoint_id, endpoint_id);
  EXPECT_TRUE(ibds_a.IsInjectedDevice(
      mediums_a.GetBluetoothRadio().GetBluetoothAdapter().GetAddress()));

  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanConnectToInjectedEndpoint) {
  env_.Start();
  // Setup handler_a (advertiser)
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  mediums_a.GetBluetoothRadio().GetBluetoothAdapter().SetName("Device A");

  // Setup handler_b (discoverer)
  Mediums mediums_b;
  EndpointChannelManager ecm_b;
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);
  mediums_b.GetBluetoothRadio().GetBluetoothAdapter().SetName("Device B");

  absl::Notification found_latch;
  absl::Notification connect_latch_a;
  absl::Notification connect_latch_b;

  std::string discovered_endpoint_id;
  ByteArray discovered_endpoint_info;

  // 1. Advertiser starts advertising
  std::string endpoint_info_name = "Advertiser Info";
  EXPECT_EQ(handler_a.StartAdvertising(
                &client_a_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                {
                    .endpoint_info = ByteArray{endpoint_info_name},
                    .listener =
                        {
                            .initiated_cb =
                                [&](const std::string& endpoint_id,
                                    const ConnectionResponseInfo& info) {
                                  connect_latch_a.Notify();
                                },
                        },
                }),
            Status{Status::kSuccess});

  // 2. Discoverer starts out-of-band discovery
  DiscoveryOptions discovery_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{
           .bluetooth = true,
       }},
      /* auto_upgrade_bandwidth= */ false,
      /* enforce_topology_constraints= */ false,
      /* is_out_of_band_connection= */ true,
  };

  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, discovery_options,
                {
                    .endpoint_found_cb =
                        [&](const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string& service_id) {
                          discovered_endpoint_id = endpoint_id;
                          discovered_endpoint_info = endpoint_info;
                          if (!found_latch.HasBeenNotified()) {
                            found_latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});

  // 3. Inject the endpoint into the discoverer
  OutOfBandConnectionMetadata metadata = {
      .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
      .endpoint_id = client_a_.GetLocalEndpointId(),
      .endpoint_info = ByteArray{endpoint_info_name},
      .remote_bluetooth_mac_address = GetSixBytesMacAddress(
          mediums_a.GetBluetoothRadio().GetBluetoothAdapter().GetAddress()),
  };

  handler_b.InjectEndpoint(&client_b_, service_id_, metadata);

  EXPECT_TRUE(
      found_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(discovered_endpoint_id, client_a_.GetLocalEndpointId());

  // 4. Discoverer requests connection to the injected endpoint
  client_b_.AddCancellationFlag(discovered_endpoint_id);
  handler_b.RequestConnection(
      &client_b_, discovered_endpoint_id,
      {.endpoint_info = discovered_endpoint_info,
       .listener =
           {
               .initiated_cb =
                   [&](const std::string& endpoint_id,
                       const ConnectionResponseInfo& info) {
                     connect_latch_b.Notify();
                   },
           }},
      {});

  EXPECT_TRUE(
      connect_latch_a.WaitForNotificationWithTimeout(absl::Milliseconds(2000)));
  EXPECT_TRUE(
      connect_latch_b.WaitForNotificationWithTimeout(absl::Milliseconds(2000)));

  handler_a.StopAdvertising(&client_a_);
  handler_b.StopDiscovery(&client_b_);
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest, CanInjectBleEndpoint) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableBleMediumInjection,
      true);
  env_.Start();
  Mediums mediums_a;
  EndpointChannelManager ecm_a;
  EndpointManager em_a(&ecm_a);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);

  DiscoveryOptions discovery_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{
           .ble = true,
       }},
      /* auto_upgrade_bandwidth= */ false,
      /* enforce_topology_constraints= */ false,
      /* is_out_of_band_connection= */ false,
  };

  absl::Notification found_latch;
  std::string found_endpoint_id;

  EXPECT_EQ(
      handler_a.StartDiscovery(&client_a_, service_id_, discovery_options,
                               {
                                   .endpoint_found_cb =
                                       [&](const std::string& endpoint_id,
                                           const ByteArray& endpoint_info,
                                           const std::string& service_id) {
                                         found_endpoint_id = endpoint_id;
                                         if (!found_latch.HasBeenNotified()) {
                                           found_latch.Notify();
                                         }
                                       },
                               }),
      Status{Status::kSuccess});

  std::string endpoint_id = "ABCD";
  std::string endpoint_info_name = "endpoint_info";
  ByteArray endpoint_info(endpoint_info_name);

  OutOfBandConnectionMetadata metadata = {
      .medium = location::nearby::proto::connections::Medium::BLE,
      .endpoint_id = endpoint_id,
      .ble_peripheral_native_id = mediums_a.GetBluetoothRadio()
                                      .GetBluetoothAdapter()
                                      .GetAddress()
                                      .ToString(),
      .psm = 1234,
  };

  handler_a.InjectEndpoint(&client_a_, service_id_, metadata);

  EXPECT_TRUE(
      found_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(found_endpoint_id, endpoint_id);
  handler_a.StopDiscovery(&client_a_);
  env_.Stop();
}

class P2pLostHandlerTest : public testing::Test{
 protected:
  void SetUp() override {
    LOG(INFO) << "SetUp: begin";
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
    env_.SetBleExtendedAdvertisementsAvailable(true);
  }

  AdvertisingOptions GetBleOnlyAdvertisingOptions() {
    return AdvertisingOptions{
        {Strategy::kP2pCluster,
         BooleanMediumSelector{
             .ble = true,
         }},
    };
  }

  DiscoveryOptions GetBleOnlyDiscoveryOptions() {
    return DiscoveryOptions{
        {Strategy::kP2pCluster,
         BooleanMediumSelector{
             .ble = true,
         }},
    };
  }

  ClientProxy client_a_;
  ClientProxy client_b_;
  std::string service_id_{"service"};
  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_F(P2pLostHandlerTest, CanConnect) {
  env_.Start();

  std::string endpoint_name_a{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  BluetoothRadio& radio_a = mediums_a.GetBluetoothRadio();
  BluetoothRadio& radio_b = mediums_b.GetBluetoothRadio();
  radio_a.GetBluetoothAdapter().SetName("BT Device A");
  radio_b.GetBluetoothAdapter().SetName("BT Device B");
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {},
                   {.allow_upgrade_to = {.bluetooth = true}});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);

  absl::Notification discover_latch;
  absl::Notification connect_latch_a;
  absl::Notification connect_latch_b;
  absl::Notification lost_latch;

  struct DiscoveredInfo {
    std::string endpoint_id;
    ByteArray endpoint_info;
    std::string service_id;
  } discovered;

  EXPECT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, GetBleOnlyDiscoveryOptions(),
                {
                    .endpoint_found_cb =
                        [&discover_latch, &discovered](
                            const std::string& endpoint_id,
                            const ByteArray& endpoint_info,
                            const std::string& service_id) {
                          LOG(INFO) << "Device discovered: id=" << endpoint_id
                                    << ", endpoint_info="
                                    << std::string{endpoint_info};
                          discovered = {
                              .endpoint_id = endpoint_id,
                              .endpoint_info = endpoint_info,
                              .service_id = service_id,
                          };
                          if (!discover_latch.HasBeenNotified()) {
                            discover_latch.Notify();
                          }
                        },
                    .endpoint_lost_cb =
                        [&lost_latch](const std::string& endpoint_id) {
                          LOG(INFO) << "Device lost: id=" << endpoint_id;
                          if (!lost_latch.HasBeenNotified()) {
                            lost_latch.Notify();
                          }
                        },
                }),
            Status{Status::kSuccess});

  EXPECT_EQ(
      handler_a.StartAdvertising(
          &client_a_, service_id_, GetBleOnlyAdvertisingOptions(),
          {
              .endpoint_info = ByteArray{endpoint_name_a},
              .listener =
                  {
                      .initiated_cb =
                          [&connect_latch_a](
                              const std::string& endpoint_id,
                              const ConnectionResponseInfo& info) {
                            LOG(INFO)
                                << "StartAdvertising: initiated_cb called";
                            connect_latch_a.Notify();
                          },
                  },
          }),
      Status{Status::kSuccess});

  EXPECT_TRUE(
      discover_latch.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_EQ(endpoint_name_a, std::string{discovered.endpoint_info});

  client_b_.AddCancellationFlag(discovered.endpoint_id);
  handler_b.RequestConnection(
      &client_b_, discovered.endpoint_id,
      {.endpoint_info = discovered.endpoint_info,
       .listener =
           {
               .initiated_cb =
                   [&connect_latch_b](const std::string& endpoint_id,
                                      const ConnectionResponseInfo& info) {
                     LOG(INFO) << "RequestConnection: initiated_cb called";
                     connect_latch_b.Notify();
                   },
           }},
      {});
  [[maybe_unused]] std::string client_b_local_endpoint =
      client_b_.GetLocalEndpointId();

  EXPECT_TRUE(
      connect_latch_a.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));
  EXPECT_TRUE(
      connect_latch_b.WaitForNotificationWithTimeout(absl::Milliseconds(1000)));

  handler_a.StopAdvertising(&client_a_);
  EXPECT_TRUE(
      lost_latch.WaitForNotificationWithTimeout(absl::Milliseconds(3000)));
  handler_b.StopDiscovery(&client_b_);
  bwu_a.Shutdown();
  bwu_b.Shutdown();
  env_.Stop();
  env_.SetBleExtendedAdvertisementsAvailable(false);
}

INSTANTIATE_TEST_SUITE_P(ParametrisedPcpHandlerTest,
                         P2pClusterPcpHandlerTestWithParam,
                         ::testing::ValuesIn(kTestCases));

TEST_F(P2pClusterPcpHandlerTest, BleConnect_L2cap_Refactor) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap, true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);

  RunCanConnectHelper({.ble = true});
}

TEST_F(P2pClusterPcpHandlerTest, BleConnect_NoL2cap_Refactor) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
      false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);

  RunCanConnectHelper({.ble = true});
}

TEST_F(P2pClusterPcpHandlerTest, BleConnect_NoL2cap_NoRefactor) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap,
      false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      false);

  RunCanConnectHelper({.ble = true});
}

TEST_F(P2pClusterPcpHandlerTest, BleConnect_L2cap_NoRefactor) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap, true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      false);

  RunCanConnectHelper({.ble = true});
}

TEST_F(P2pClusterPcpHandlerTest,
       UpdateAdvertisingOptionsWifiLanSetsUnconnectableWebRtc) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kFixWifiLanServiceInfoSerialization,
      true);
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);

  AdvertisingOptions initial_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.ble = true, .wifi_lan = false}},
  };
  ASSERT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, initial_options,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});
  ASSERT_FALSE(mediums_a.GetWifiLan().IsAdvertising(service_id_));

  AdvertisingOptions updated_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.ble = true, .wifi_lan = true}},
  };
  ASSERT_EQ(handler_a.UpdateAdvertisingOptions(&client_a_, service_id_,
                                               updated_options),
            Status{Status::kSuccess});
  ASSERT_TRUE(mediums_a.GetWifiLan().IsAdvertising(service_id_));

  absl::Notification discover_notification;
  DiscoveryOptions wifi_lan_discovery_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.wifi_lan = true}}};
  ASSERT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, wifi_lan_discovery_options,
                {.endpoint_found_cb =
                     [&discover_notification](const std::string& endpoint_id,
                                              const ByteArray& endpoint_info,
                                              const std::string& service_id) {
                       discover_notification.Notify();
                     }}),
            Status{Status::kSuccess});
  EXPECT_TRUE(
      discover_notification.WaitForNotificationWithTimeout(absl::Seconds(1)));

  handler_b.StopDiscovery(&client_b_);
  handler_a.StopAdvertising(&client_a_);
  bwu_b.Shutdown();
  bwu_a.Shutdown();
  env_.Stop();
}

TEST_F(P2pClusterPcpHandlerTest,
       UpdateAdvertisingOptionsWifiLanFailsToDiscoverWhenFlagDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kFixWifiLanServiceInfoSerialization,
      false);
  env_.Start();
  std::string endpoint_name{"endpoint_name"};
  Mediums mediums_a;
  Mediums mediums_b;
  EndpointChannelManager ecm_a;
  EndpointChannelManager ecm_b;
  EndpointManager em_a(&ecm_a);
  EndpointManager em_b(&ecm_b);
  BwuManager bwu_a(mediums_a, em_a, ecm_a, {}, {});
  BwuManager bwu_b(mediums_b, em_b, ecm_b, {}, {});
  InjectedBluetoothDeviceStore ibds_a;
  InjectedBluetoothDeviceStore ibds_b;
  P2pClusterPcpHandler handler_a(&mediums_a, &em_a, &ecm_a, &bwu_a, ibds_a);
  P2pClusterPcpHandler handler_b(&mediums_b, &em_b, &ecm_b, &bwu_b, ibds_b);

  AdvertisingOptions initial_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.ble = true, .wifi_lan = false}},
  };
  ASSERT_EQ(
      handler_a.StartAdvertising(&client_a_, service_id_, initial_options,
                                 {.endpoint_info = ByteArray{endpoint_name}}),
      Status{Status::kSuccess});

  AdvertisingOptions updated_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.ble = true, .wifi_lan = true}},
  };
  ASSERT_EQ(handler_a.UpdateAdvertisingOptions(&client_a_, service_id_,
                                               updated_options),
            Status{Status::kSuccess});

  absl::Notification discover_notification;
  DiscoveryOptions wifi_lan_discovery_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.wifi_lan = true}}};
  ASSERT_EQ(handler_b.StartDiscovery(
                &client_b_, service_id_, wifi_lan_discovery_options,
                {.endpoint_found_cb =
                     [&discover_notification](const std::string& endpoint_id,
                                              const ByteArray& endpoint_info,
                                              const std::string& service_id) {
                       discover_notification.Notify();
                     }}),
            Status{Status::kSuccess});
  EXPECT_FALSE(discover_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(300)));

  handler_b.StopDiscovery(&client_b_);
  handler_a.StopAdvertising(&client_a_);
  bwu_b.Shutdown();
  bwu_a.Shutdown();
  env_.Stop();
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kFixWifiLanServiceInfoSerialization,
      true);
}

class DiscoveryRecorder {
 public:
  DiscoveryListener MakeListener() {
    return {
        .endpoint_found_cb =
            [this](const std::string& endpoint_id,
                   const ByteArray& endpoint_info,
                   const std::string& service_id) {
              absl::MutexLock lock(mutex_);
              found_ids_by_info_.try_emplace(endpoint_info, endpoint_id);
              found_ids_.insert(endpoint_id);
            },
        .endpoint_lost_cb =
            [this](const std::string& endpoint_id) {
              absl::MutexLock lock(mutex_);
              lost_ids_.insert(endpoint_id);
            },
    };
  }

  std::optional<std::string> WaitForFound(
      const ByteArray& endpoint_info,
      absl::Duration timeout = absl::Seconds(1)) {
    absl::MutexLock lock(mutex_);
    auto is_found = [this,
                     &endpoint_info]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
      return found_ids_by_info_.contains(endpoint_info);
    };
    if (!mutex_.AwaitWithTimeout(absl::Condition(&is_found), timeout)) {
      return std::nullopt;
    }
    return found_ids_by_info_.at(endpoint_info);
  }

  bool WaitForFoundId(absl::string_view endpoint_id,
                      absl::Duration timeout = absl::Seconds(1)) {
    absl::MutexLock lock(mutex_);
    auto is_found = [this,
                     endpoint_id]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
      return found_ids_.contains(endpoint_id);
    };
    return mutex_.AwaitWithTimeout(absl::Condition(&is_found), timeout);
  }

  bool WaitForLost(absl::string_view endpoint_id,
                   absl::Duration timeout = absl::Seconds(1)) {
    absl::MutexLock lock(mutex_);
    auto is_lost = [this, endpoint_id]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
      return lost_ids_.contains(endpoint_id);
    };
    return mutex_.AwaitWithTimeout(absl::Condition(&is_lost), timeout);
  }

  bool WasLost(absl::string_view endpoint_id) const {
    absl::MutexLock lock(mutex_);
    return lost_ids_.contains(endpoint_id);
  }

 private:
  mutable absl::Mutex mutex_;
  absl::flat_hash_map<ByteArray, std::string> found_ids_by_info_
      ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_set<std::string> found_ids_ ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_set<std::string> lost_ids_ ABSL_GUARDED_BY(mutex_);
};

class FakeBluetoothDevice : public api::BluetoothDevice {
 public:
  explicit FakeBluetoothDevice(std::string name,
                               MacAddress mac_address = MacAddress())
      : name_(std::move(name)), mac_address_(mac_address) {}
  std::string GetName() const override { return name_; }
  void SetName(std::string name) { name_ = std::move(name); }
  MacAddress GetMacAddress() const override { return mac_address_; }
  void SetMacAddress(MacAddress mac_address) { mac_address_ = mac_address; }

 private:
  std::string name_;
  MacAddress mac_address_;
};

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothNameChangedToUnrecognizedNameRetiresDiscoveredEndpoint) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ByteArray info_a{"endpoint_a"};
  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> discovered_id_a;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.mediums.GetBluetoothRadio().Disable();
      peer_a.handler.StopAdvertising(&client_a_);
    };

    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_a_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = info_a}),
              Status{Status::kSuccess});
    discovered_id_a = recorder_b.WaitForFound(info_a);
    ASSERT_TRUE(discovered_id_a.has_value());

    // Rename the still-discoverable Bluetooth adapter to a non-Nearby name.
    peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter().SetName(
        "Unrecognized Device Name");
    EXPECT_TRUE(recorder_b.WaitForLost(*discovered_id_a));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *discovered_id_a, info_a),
            Status{Status::kEndpointUnknown});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostWithUnrecognizedNameRetiresDiscoveredEndpoint) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ByteArray info_a{"endpoint_a"};
  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> discovered_id_a;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.handler.StopAdvertising(&client_a_);
    };

    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_a_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = info_a}),
              Status{Status::kSuccess});
    discovered_id_a = recorder_b.WaitForFound(info_a);
    ASSERT_TRUE(discovered_id_a.has_value());

    // Switch out of discoverable mode before renaming so device_name_changed_cb
    // does not fire; disabling the radio then fires device_lost_cb with an
    // unrecognized adapter name.
    BluetoothAdapter& adapter_a =
        peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter();
    adapter_a.SetScanMode(BluetoothAdapter::ScanMode::kConnectable);
    adapter_a.SetName("Unrecognized Device Name");
    peer_a.mediums.GetBluetoothRadio().Disable();

    EXPECT_TRUE(recorder_b.WaitForLost(*discovered_id_a));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *discovered_id_a, info_a),
            Status{Status::kEndpointUnknown});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostRetiresAllAliasedEndpointsSharingMacAddress) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ByteArray ble_info{"ble_endpoint"};
  ByteArray bt_info{"bt_endpoint"};
  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothAndBleDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> ble_endpoint_id;
  std::optional<std::string> bt_endpoint_id;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.handler.StopAdvertising(&client_c_);
      peer_a.handler.StopAdvertising(&client_a_);
    };

    // Advertise endpoint 1 over BLE (which embeds peer_a's Classic MAC address
    // and synthesizes a BluetoothEndpoint on peer_b).
    AdvertisingOptions ble_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
    ASSERT_EQ(peer_a.handler.StartAdvertising(&client_a_, service_id_,
                                              ble_only_options,
                                              {.endpoint_info = ble_info}),
              Status{Status::kSuccess});
    ble_endpoint_id = recorder_b.WaitForFound(ble_info);
    ASSERT_TRUE(ble_endpoint_id.has_value());

    // Switch to advertising a distinct endpoint ID over Bluetooth Classic on
    // the same adapter MAC address, creating two BluetoothEndpoints aliasing
    // peer_a's BluetoothDevice.
    peer_a.handler.StopAdvertising(&client_a_);
    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_c_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    bt_endpoint_id = recorder_b.WaitForFound(bt_info);
    ASSERT_TRUE(bt_endpoint_id.has_value());

    // Disabling peer_a's Bluetooth radio fires device_lost_cb while the adapter
    // name only carries client_c_'s endpoint ID; both aliased
    // BluetoothEndpoints for peer_a's MAC must be retired.
    peer_a.mediums.GetBluetoothRadio().Disable();
    EXPECT_TRUE(recorder_b.WaitForLost(*bt_endpoint_id));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *bt_endpoint_id, bt_info),
            Status{Status::kEndpointUnknown});

  // Verify the BLE-synthesized BluetoothEndpoint was also retired while
  // peer_a is already destroyed (only the BleEndpoint remains).
  ConnectionOptions bluetooth_only_connection_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.bluetooth = true}}};
  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *ble_endpoint_id, ble_info,
                              bluetooth_only_connection_options),
            Status{Status::kError});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothNameChangedRetiresAllAliasedEndpointsSharingMacAddress) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ByteArray ble_info{"ble_endpoint"};
  ByteArray bt_info{"bt_endpoint"};
  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothAndBleDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> ble_endpoint_id;
  std::optional<std::string> bt_endpoint_id;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.mediums.GetBluetoothRadio().Disable();
      peer_a.handler.StopAdvertising(&client_c_);
      peer_a.handler.StopAdvertising(&client_a_);
    };

    AdvertisingOptions ble_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
    ASSERT_EQ(peer_a.handler.StartAdvertising(&client_a_, service_id_,
                                              ble_only_options,
                                              {.endpoint_info = ble_info}),
              Status{Status::kSuccess});
    ble_endpoint_id = recorder_b.WaitForFound(ble_info);
    ASSERT_TRUE(ble_endpoint_id.has_value());

    peer_a.handler.StopAdvertising(&client_a_);
    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_c_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    bt_endpoint_id = recorder_b.WaitForFound(bt_info);
    ASSERT_TRUE(bt_endpoint_id.has_value());

    // Renaming the still-discoverable adapter fires BluetoothNameChangedHandler
    // and must retire both aliased BluetoothEndpoints sharing peer_a's MAC.
    peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter().SetName(
        "Unrecognized Device Name");
    EXPECT_TRUE(recorder_b.WaitForLost(*bt_endpoint_id));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *bt_endpoint_id, bt_info),
            Status{Status::kEndpointUnknown});

  ConnectionOptions bluetooth_only_connection_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.bluetooth = true}}};
  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *ble_endpoint_id, ble_info,
                              bluetooth_only_connection_options),
            Status{Status::kError});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostDoesNotRetireEndpointsForOtherServiceIds) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  ByteArray info_a{"endpoint_a"};
  ByteArray other_info{"other_endpoint"};
  static constexpr char kOtherEndpointId[] = "OTHR";
  static constexpr char kOtherServiceId[] = "other_service";
  DiscoveryRecorder recorder_b;
  DiscoveryRecorder oob_recorder;
  ClientProxy client_oob;

  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() {
    peer_b.handler.StopDiscovery(&client_oob);
    peer_b.handler.StopDiscovery(&client_b_);
  };

  DiscoveryOptions oob_options = GetBluetoothOnlyDiscoveryOptions();
  oob_options.is_out_of_band_connection = true;
  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_oob, kOtherServiceId,
                                          oob_options,
                                          oob_recorder.MakeListener()),
            Status{Status::kSuccess});

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> discovered_id_a;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.handler.StopAdvertising(&client_a_);
    };

    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_a_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = info_a}),
              Status{Status::kSuccess});
    discovered_id_a = recorder_b.WaitForFound(info_a);
    ASSERT_TRUE(discovered_id_a.has_value());

    MacAddress mac_a =
        peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter().GetAddress();
    peer_b.handler.InjectEndpoint(
        &client_oob, kOtherServiceId,
        OutOfBandConnectionMetadata{
            .medium = location::nearby::proto::connections::Medium::BLUETOOTH,
            .endpoint_id = kOtherEndpointId,
            .endpoint_info = other_info,
            .remote_bluetooth_mac_address = GetSixBytesMacAddress(mac_a),
        });
    ASSERT_TRUE(oob_recorder.WaitForFoundId(kOtherEndpointId));

    peer_a.mediums.GetBluetoothRadio().Disable();
    EXPECT_TRUE(recorder_b.WaitForLost(*discovered_id_a));
  }

  EXPECT_FALSE(oob_recorder.WasLost(kOtherEndpointId));
  EXPECT_FALSE(recorder_b.WasLost(kOtherEndpointId));

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *discovered_id_a, info_a),
            Status{Status::kEndpointUnknown});

  // The endpoint on kOtherServiceId must still be cached (failing at connect
  // rather than kEndpointUnknown).
  EXPECT_EQ(
      RequestConnection(peer_b, &client_oob, kOtherEndpointId, other_info),
      Status{Status::kBluetoothError});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostRetiresCrossServiceAliasedBluetoothEndpoint) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kOtherServiceId[] = "other_service";
  ByteArray ble_info{"ble_endpoint"};
  ByteArray bt_info{"bt_endpoint"};
  DiscoveryRecorder bt_recorder;
  DiscoveryRecorder ble_recorder;
  ClientProxy client_ble_scanner;

  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() {
    peer_b.handler.StopDiscovery(&client_ble_scanner);
    peer_b.handler.StopDiscovery(&client_b_);
  };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          bt_recorder.MakeListener()),
            Status{Status::kSuccess});

  DiscoveryOptions ble_only_discovery_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_ble_scanner, kOtherServiceId,
                                          ble_only_discovery_options,
                                          ble_recorder.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> ble_endpoint_id;
  std::optional<std::string> bt_endpoint_id;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.handler.StopAdvertising(&client_c_);
      peer_a.handler.StopAdvertising(&client_a_);
    };

    // Advertise over BLE on kOtherServiceId so client_ble_scanner caches a
    // BluetoothEndpoint referencing peer_a's active BluetoothDevice.
    AdvertisingOptions ble_only_advertising_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
    ASSERT_EQ(peer_a.handler.StartAdvertising(&client_a_, kOtherServiceId,
                                              ble_only_advertising_options,
                                              {.endpoint_info = ble_info}),
              Status{Status::kSuccess});
    ble_endpoint_id = ble_recorder.WaitForFound(ble_info);
    ASSERT_TRUE(ble_endpoint_id.has_value());

    peer_a.handler.StopAdvertising(&client_a_);
    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_c_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    bt_endpoint_id = bt_recorder.WaitForFound(bt_info);
    ASSERT_TRUE(bt_endpoint_id.has_value());

    // Losing peer_a on service_id_ must also retire the cross-service
    // BluetoothEndpoint sharing the same underlying api::BluetoothDevice.
    peer_a.mediums.GetBluetoothRadio().Disable();
    EXPECT_TRUE(bt_recorder.WaitForLost(*bt_endpoint_id));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *bt_endpoint_id, bt_info),
            Status{Status::kEndpointUnknown});

  // Verify kOtherServiceId's BLE-synthesized BluetoothEndpoint was retired
  // while peer_a is already destroyed (only the BleEndpoint remains).
  ConnectionOptions bluetooth_only_connection_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.bluetooth = true}}};
  EXPECT_EQ(RequestConnection(peer_b, &client_ble_scanner, *ble_endpoint_id,
                              ble_info, bluetooth_only_connection_options),
            Status{Status::kError});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothNameChangedDoesNotRetireEndpointsForOtherServiceIds) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kOtherServiceId[] = "other_service";
  ByteArray ble_info{"ble_endpoint"};
  ByteArray bt_info{"bt_endpoint"};
  DiscoveryRecorder bt_recorder;
  DiscoveryRecorder ble_recorder;
  ClientProxy client_ble_scanner;

  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() {
    peer_b.handler.StopDiscovery(&client_ble_scanner);
    peer_b.handler.StopDiscovery(&client_b_);
  };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          bt_recorder.MakeListener()),
            Status{Status::kSuccess});

  DiscoveryOptions ble_only_discovery_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_ble_scanner, kOtherServiceId,
                                          ble_only_discovery_options,
                                          ble_recorder.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> ble_endpoint_id;
  std::optional<std::string> bt_endpoint_id;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.mediums.GetBluetoothRadio().Disable();
      peer_a.handler.StopAdvertising(&client_c_);
      peer_a.handler.StopAdvertising(&client_a_);
    };

    AdvertisingOptions ble_only_advertising_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.ble = true}}};
    ASSERT_EQ(peer_a.handler.StartAdvertising(&client_a_, kOtherServiceId,
                                              ble_only_advertising_options,
                                              {.endpoint_info = ble_info}),
              Status{Status::kSuccess});
    ble_endpoint_id = ble_recorder.WaitForFound(ble_info);
    ASSERT_TRUE(ble_endpoint_id.has_value());

    peer_a.handler.StopAdvertising(&client_a_);
    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_c_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    bt_endpoint_id = bt_recorder.WaitForFound(bt_info);
    ASSERT_TRUE(bt_endpoint_id.has_value());

    // Renaming on service_id_ uses kServiceOnly and must retire service_id_'s
    // BluetoothEndpoint without retiring kOtherServiceId's BluetoothEndpoint.
    peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter().SetName(
        "Unrecognized Device Name");
    EXPECT_TRUE(bt_recorder.WaitForLost(*bt_endpoint_id));
    EXPECT_EQ(RequestConnection(peer_b, &client_b_, *bt_endpoint_id, bt_info),
              Status{Status::kEndpointUnknown});
    EXPECT_FALSE(ble_recorder.WasLost(*ble_endpoint_id));

    // Confirm kOtherServiceId's BluetoothEndpoint is still cached (attempting a
    // Bluetooth connect fails with kBluetoothError rather than kError).
    ConnectionOptions bluetooth_only_connection_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.bluetooth = true}}};
    EXPECT_EQ(RequestConnection(peer_b, &client_ble_scanner, *ble_endpoint_id,
                                ble_info, bluetooth_only_connection_options),
              Status{Status::kBluetoothError});
  }
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostNotifiesOwningClientForCrossServiceEndpoint) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kOtherServiceId[] = "other_service";
  ByteArray wifi_info{"wifi_endpoint"};
  ByteArray bt_info{"bt_endpoint"};
  DiscoveryRecorder bt_recorder;
  DiscoveryRecorder other_service_recorder;
  ClientProxy client_other_service;

  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() {
    peer_b.handler.StopDiscovery(&client_other_service);
    peer_b.handler.StopDiscovery(&client_b_);
  };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          bt_recorder.MakeListener()),
            Status{Status::kSuccess});

  DiscoveryOptions other_service_discovery_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.bluetooth = true, .wifi_lan = true}}};
  ASSERT_EQ(peer_b.handler.StartDiscovery(
                &client_other_service, kOtherServiceId,
                other_service_discovery_options,
                other_service_recorder.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> wifi_endpoint_id;
  std::optional<std::string> bt_endpoint_id;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.handler.StopAdvertising(&client_c_);
      peer_a.handler.StopAdvertising(&client_a_);
    };

    AdvertisingOptions wifi_lan_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.wifi_lan = true}}};
    ASSERT_EQ(peer_a.handler.StartAdvertising(&client_a_, kOtherServiceId,
                                              wifi_lan_only_options,
                                              {.endpoint_info = wifi_info}),
              Status{Status::kSuccess});
    wifi_endpoint_id = other_service_recorder.WaitForFound(wifi_info);
    ASSERT_TRUE(wifi_endpoint_id.has_value());

    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_c_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    bt_endpoint_id = bt_recorder.WaitForFound(bt_info);
    ASSERT_TRUE(bt_endpoint_id.has_value());

    // Append a BluetoothEndpoint on kOtherServiceId referencing peer_a's active
    // api::BluetoothDevice without initiating a transport connection.
    ConnectionOptions append_bt_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{}}};
    append_bt_only_options.remote_bluetooth_mac_address =
        peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter().GetAddress();
    EXPECT_EQ(RequestConnection(peer_b, &client_other_service,
                                *wifi_endpoint_id, wifi_info,
                                append_bt_only_options),
              Status{Status::kError});

    // Remove the WifiLanEndpoint so the cross-service BluetoothEndpoint is the
    // sole remaining medium for wifi_endpoint_id on kOtherServiceId.
    peer_a.handler.StopAdvertising(&client_a_);
    env_.Sync();

    // Flush peer_b's PCP handler thread and verify wifi_endpoint_id is still
    // cached (via BluetoothEndpoint) and has not been reported lost yet.
    ConnectionOptions no_medium_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{}}};
    EXPECT_EQ(RequestConnection(peer_b, &client_other_service,
                                *wifi_endpoint_id, wifi_info,
                                no_medium_options),
              Status{Status::kError});
    EXPECT_FALSE(other_service_recorder.WasLost(*wifi_endpoint_id));

    // Losing peer_a on service_id_ must retire kOtherServiceId's sole remaining
    // BluetoothEndpoint and notify client_other_service.
    peer_a.mediums.GetBluetoothRadio().Disable();
    EXPECT_TRUE(bt_recorder.WaitForLost(*bt_endpoint_id));
    EXPECT_TRUE(other_service_recorder.WaitForLost(*wifi_endpoint_id));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *bt_endpoint_id, bt_info),
            Status{Status::kEndpointUnknown});
  EXPECT_EQ(RequestConnection(peer_b, &client_other_service, *wifi_endpoint_id,
                              wifi_info),
            Status{Status::kEndpointUnknown});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostRetiresCrossServiceEndpointAfterStopDiscovery) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kOtherServiceId[] = "other_service";
  ByteArray wifi_info{"wifi_endpoint"};
  ByteArray bt_info{"bt_endpoint"};
  DiscoveryRecorder bt_recorder;
  DiscoveryRecorder other_service_recorder;
  std::optional<ClientProxy> client_other_service;
  client_other_service.emplace();

  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() {
    if (client_other_service.has_value()) {
      peer_b.handler.StopDiscovery(&*client_other_service);
    }
    peer_b.handler.StopDiscovery(&client_b_);
  };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          bt_recorder.MakeListener()),
            Status{Status::kSuccess});

  DiscoveryOptions other_service_discovery_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{.bluetooth = true, .wifi_lan = true}}};
  ASSERT_EQ(peer_b.handler.StartDiscovery(
                &*client_other_service, kOtherServiceId,
                other_service_discovery_options,
                other_service_recorder.MakeListener()),
            Status{Status::kSuccess});

  std::optional<std::string> wifi_endpoint_id;
  std::optional<std::string> bt_endpoint_id;
  {
    TestPeer peer_a;
    absl::Cleanup stop_a = [&]() {
      peer_a.handler.StopAdvertising(&client_c_);
      peer_a.handler.StopAdvertising(&client_a_);
    };

    AdvertisingOptions wifi_lan_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{.wifi_lan = true}}};
    ASSERT_EQ(peer_a.handler.StartAdvertising(&client_a_, kOtherServiceId,
                                              wifi_lan_only_options,
                                              {.endpoint_info = wifi_info}),
              Status{Status::kSuccess});
    wifi_endpoint_id = other_service_recorder.WaitForFound(wifi_info);
    ASSERT_TRUE(wifi_endpoint_id.has_value());

    ASSERT_EQ(peer_a.handler.StartAdvertising(
                  &client_c_, service_id_, GetBluetoothOnlyAdvertisingOptions(),
                  {.endpoint_info = bt_info}),
              Status{Status::kSuccess});
    bt_endpoint_id = bt_recorder.WaitForFound(bt_info);
    ASSERT_TRUE(bt_endpoint_id.has_value());

    ConnectionOptions append_bt_only_options{
        {Strategy::kP2pCluster, BooleanMediumSelector{}}};
    append_bt_only_options.remote_bluetooth_mac_address =
        peer_a.mediums.GetBluetoothRadio().GetBluetoothAdapter().GetAddress();
    EXPECT_EQ(RequestConnection(peer_b, &*client_other_service,
                                *wifi_endpoint_id, wifi_info,
                                append_bt_only_options),
              Status{Status::kError});

    peer_a.handler.StopAdvertising(&client_a_);
    env_.Sync();

    // Stop discovery on kOtherServiceId and destroy its ClientProxy before
    // losing peer_a so RetireBluetoothEndpoints must fall back to client_b_
    // without touching the destroyed client or notifying client_b_.
    peer_b.handler.StopDiscovery(&*client_other_service);
    client_other_service.reset();

    peer_a.mediums.GetBluetoothRadio().Disable();
    EXPECT_TRUE(bt_recorder.WaitForLost(*bt_endpoint_id));
  }

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *bt_endpoint_id, bt_info),
            Status{Status::kEndpointUnknown});
  EXPECT_EQ(RequestConnection(peer_b, &client_b_, *wifi_endpoint_id, wifi_info),
            Status{Status::kEndpointUnknown});
  EXPECT_FALSE(bt_recorder.WasLost(*wifi_endpoint_id));
  EXPECT_FALSE(other_service_recorder.WasLost(*wifi_endpoint_id));
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostRetiresUnsetMacEndpointByDeviceIdentity) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kEndpointId[] = "EP01";
  ByteArray info_a{"endpoint_a"};
  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  BluetoothAdapter peer_adapter;
  FakeBluetoothDevice unset_mac_device(
      EncodeBluetoothDeviceName(kEndpointId, info_a));
  NotifyBluetoothDeviceState(
      peer_adapter, unset_mac_device, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  ASSERT_TRUE(recorder_b.WaitForFoundId(kEndpointId));

  // Change the name to an unrecognized value before loss so the name-parsing
  // fallback cannot succeed and retirement must happen via device_identity.
  unset_mac_device.SetName("Unrecognized Device Name");
  NotifyBluetoothDeviceState(peer_adapter, unset_mac_device, /*enabled=*/false,
                             BluetoothAdapter::ScanMode::kNone);
  EXPECT_TRUE(recorder_b.WaitForLost(kEndpointId));

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, kEndpointId, info_a),
            Status{Status::kEndpointUnknown});
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostFallsBackToDeviceNameWhenMacAddressUnset) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kEndpointId[] = "EP01";
  ByteArray info_a{"endpoint_a"};
  std::string encoded_name = EncodeBluetoothDeviceName(kEndpointId, info_a);
  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  BluetoothAdapter peer_adapter;
  FakeBluetoothDevice discovered_device(encoded_name);
  NotifyBluetoothDeviceState(
      peer_adapter, discovered_device, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  ASSERT_TRUE(recorder_b.WaitForFoundId(kEndpointId));

  // Register a distinct FakeBluetoothDevice instance with an unrecognized name
  // so MediumEnvironment tracks it without caching an endpoint, then fire loss
  // with `encoded_name` to exercise the device-name parsing fallback.
  BluetoothAdapter fallback_adapter;
  FakeBluetoothDevice fallback_lost_device("Unrecognized Device Name");
  NotifyBluetoothDeviceState(
      fallback_adapter, fallback_lost_device, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  fallback_lost_device.SetName(encoded_name);
  NotifyBluetoothDeviceState(fallback_adapter, fallback_lost_device,
                             /*enabled=*/false,
                             BluetoothAdapter::ScanMode::kNone);
  EXPECT_TRUE(recorder_b.WaitForLost(kEndpointId));

  EXPECT_EQ(RequestConnection(peer_b, &client_b_, kEndpointId, info_a),
            Status{Status::kEndpointUnknown});

  NotifyBluetoothDeviceState(peer_adapter, discovered_device, /*enabled=*/false,
                             BluetoothAdapter::ScanMode::kNone);
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothNameChangedDoesNotRetireOtherUnsetMacEndpoints) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kEndpointIdA[] = "EPA1";
  static constexpr char kEndpointIdB1[] = "EPB1";
  static constexpr char kEndpointIdB2[] = "EPB2";
  ByteArray info_a{"endpoint_a"};
  ByteArray info_b1{"endpoint_b1"};
  ByteArray info_b2{"endpoint_b2"};

  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  BluetoothAdapter peer_adapter_a;
  FakeBluetoothDevice unset_mac_device_a(
      EncodeBluetoothDeviceName(kEndpointIdA, info_a));
  NotifyBluetoothDeviceState(
      peer_adapter_a, unset_mac_device_a, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  ASSERT_TRUE(recorder_b.WaitForFoundId(kEndpointIdA));

  BluetoothAdapter peer_adapter_b;
  FakeBluetoothDevice unset_mac_device_b(
      EncodeBluetoothDeviceName(kEndpointIdB1, info_b1));
  NotifyBluetoothDeviceState(
      peer_adapter_b, unset_mac_device_b, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  ASSERT_TRUE(recorder_b.WaitForFoundId(kEndpointIdB1));

  // Renaming unset_mac_device_b triggers BluetoothNameChangedHandler with an
  // unset MacAddress; it must retire unset_mac_device_b's prior endpoint
  // without retiring unset_mac_device_a's endpoint.
  unset_mac_device_b.SetName(EncodeBluetoothDeviceName(kEndpointIdB2, info_b2));
  NotifyBluetoothDeviceState(
      peer_adapter_b, unset_mac_device_b, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  EXPECT_TRUE(recorder_b.WaitForLost(kEndpointIdB1));
  ASSERT_TRUE(recorder_b.WaitForFoundId(kEndpointIdB2));
  EXPECT_FALSE(recorder_b.WasLost(kEndpointIdA));
  EXPECT_EQ(RequestConnection(peer_b, &client_b_, kEndpointIdB1, info_b1),
            Status{Status::kEndpointUnknown});

  // Renaming unset_mac_device_b to an unrecognized name must retire its own
  // endpoint while leaving unset_mac_device_a intact.
  unset_mac_device_b.SetName("Unrecognized Device Name");
  NotifyBluetoothDeviceState(
      peer_adapter_b, unset_mac_device_b, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  EXPECT_TRUE(recorder_b.WaitForLost(kEndpointIdB2));
  EXPECT_FALSE(recorder_b.WasLost(kEndpointIdA));
  EXPECT_EQ(RequestConnection(peer_b, &client_b_, kEndpointIdB2, info_b2),
            Status{Status::kEndpointUnknown});

  // Confirm unset_mac_device_a is still tracked and retires when lost.
  NotifyBluetoothDeviceState(peer_adapter_a, unset_mac_device_a,
                             /*enabled=*/false,
                             BluetoothAdapter::ScanMode::kNone);
  EXPECT_TRUE(recorder_b.WaitForLost(kEndpointIdA));

  NotifyBluetoothDeviceState(peer_adapter_b, unset_mac_device_b,
                             /*enabled=*/false,
                             BluetoothAdapter::ScanMode::kNone);
}

TEST_F(P2pClusterPcpHandlerTest,
       BluetoothDeviceLostWithMismatchedMacDoesNotRetireReusedDeviceIdentity) {
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  static constexpr char kEndpointId[] = "EP01";
  ByteArray info_a{"endpoint_a"};
  MacAddress mac_a;
  ASSERT_TRUE(MacAddress::FromString("11:22:33:44:55:66", mac_a));
  MacAddress mac_b;
  ASSERT_TRUE(MacAddress::FromString("AA:BB:CC:DD:EE:FF", mac_b));

  DiscoveryRecorder recorder_b;
  TestPeer peer_b;
  absl::Cleanup stop_b = [&]() { peer_b.handler.StopDiscovery(&client_b_); };

  ASSERT_EQ(peer_b.handler.StartDiscovery(&client_b_, service_id_,
                                          GetBluetoothOnlyDiscoveryOptions(),
                                          recorder_b.MakeListener()),
            Status{Status::kSuccess});

  BluetoothAdapter peer_adapter;
  FakeBluetoothDevice fake_device(
      EncodeBluetoothDeviceName(kEndpointId, info_a), mac_a);
  NotifyBluetoothDeviceState(
      peer_adapter, fake_device, /*enabled=*/true,
      BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  ASSERT_TRUE(recorder_b.WaitForFoundId(kEndpointId));

  // Simulate ABA pointer reuse: the lost event carries the same device_identity
  // address as the cached endpoint, but a distinct set MAC address.
  fake_device.SetMacAddress(mac_b);
  fake_device.SetName("Unrecognized Device Name");
  NotifyBluetoothDeviceState(peer_adapter, fake_device, /*enabled=*/false,
                             BluetoothAdapter::ScanMode::kNone);

  // Flush peer_b's PCP handler thread and confirm the endpoint was not retired.
  ConnectionOptions no_medium_options{
      {Strategy::kP2pCluster, BooleanMediumSelector{}}};
  EXPECT_EQ(RequestConnection(peer_b, &client_b_, kEndpointId, info_a,
                              no_medium_options),
            Status{Status::kError});
  EXPECT_FALSE(recorder_b.WasLost(kEndpointId));
}

class TestP2pClusterPcpHandler : public P2pClusterPcpHandler {
 public:
  using P2pClusterPcpHandler::AwdlConnectionAcceptedHandler;
  using P2pClusterPcpHandler::AwdlServiceDiscoveredHandler;
  using P2pClusterPcpHandler::AwdlServiceLostHandler;
  using P2pClusterPcpHandler::BleConnectionAcceptedHandler;
  using P2pClusterPcpHandler::BleConnectionAcceptedHandler2;
  using P2pClusterPcpHandler::BleInstantLostHandler;
  using P2pClusterPcpHandler::BleL2capConnectionAcceptedHandler;
  using P2pClusterPcpHandler::BlePeripheralDiscoveredHandler;
  using P2pClusterPcpHandler::BlePeripheralLostHandler;
  using P2pClusterPcpHandler::BluetoothConnectionAcceptedHandler;
  using P2pClusterPcpHandler::BluetoothDeviceDiscoveredHandler;
  using P2pClusterPcpHandler::BluetoothDeviceLostHandler;
  using P2pClusterPcpHandler::BluetoothNameChangedHandler;
  using P2pClusterPcpHandler::P2pClusterPcpHandler;
  using P2pClusterPcpHandler::WifiAwareConnectionAcceptedHandler;
  using P2pClusterPcpHandler::WifiAwareServiceDiscoveredHandler;
  using P2pClusterPcpHandler::WifiAwareServiceLostHandler;
  using P2pClusterPcpHandler::WifiLanConnectionAcceptedHandler;
  using P2pClusterPcpHandler::WifiLanServiceDiscoveredHandler;
  using P2pClusterPcpHandler::WifiLanServiceLostHandler;

  void Flush() {
    absl::Notification done;
    if (RunOnPcpHandlerThread("flush", [&done]() { done.Notify(); })) {
      done.WaitForNotification();
    }
  }
};

class StubInputStream : public InputStream {
 public:
  ExceptionOr<ByteArray> Read(std::int64_t size) override {
    return ExceptionOr<ByteArray>{Exception::kIo};
  }
  Exception Close() override { return {Exception::kSuccess}; }
};

class StubOutputStream : public OutputStream {
 public:
  Exception Write(absl::string_view data) override {
    return {Exception::kSuccess};
  }
  Exception Flush() override { return {Exception::kSuccess}; }
  Exception Close() override { return {Exception::kSuccess}; }
};

class MockApiWifiLanSocket : public api::WifiLanSocket {
 public:
  InputStream& GetInputStream() override { return input_stream_; }
  OutputStream& GetOutputStream() override { return output_stream_; }
  MOCK_METHOD(Exception, Close, (), (override));

 private:
  StubInputStream input_stream_;
  StubOutputStream output_stream_;
};

class MockApiBleSocket : public api::ble::BleSocket {
 public:
  InputStream& GetInputStream() override { return input_stream_; }
  OutputStream& GetOutputStream() override { return output_stream_; }
  MOCK_METHOD(Exception, Close, (), (override));
  api::ble::BlePeripheral::UniqueId GetRemotePeripheralId() override {
    return 1;
  }

 private:
  StubInputStream input_stream_;
  StubOutputStream output_stream_;
};

class MockApiBleL2capSocket : public api::ble::BleL2capSocket {
 public:
  InputStream& GetInputStream() override { return input_stream_; }
  OutputStream& GetOutputStream() override { return output_stream_; }
  MOCK_METHOD(Exception, Close, (), (override));
  api::ble::BlePeripheral::UniqueId GetRemotePeripheralId() override {
    return 1;
  }

 private:
  StubInputStream input_stream_;
  StubOutputStream output_stream_;
};

TEST_F(P2pClusterPcpHandlerTest,
       StopListeningForIncomingConnectionsStopsBleL2cap) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableBleL2cap, true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      false);
  env_.Start();
  env_.SetBleL2capAvailable(true);
  absl::Cleanup stop_env = [this]() {
    env_.SetBleL2capAvailable(false);
    env_.Stop();
  };

  TestPeer peer;
  v3::ConnectionListeningOptions v3_options{
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = false,
      .enable_wlan_listening = false,
  };
  ASSERT_FALSE(peer.mediums.GetBle().IsAcceptingConnections(service_id_));
  ASSERT_FALSE(peer.mediums.GetBle().IsAcceptingL2capConnections(service_id_));

  auto result = peer.handler.StartListeningForIncomingConnections(
      &client_a_, service_id_, v3_options, {});
  ASSERT_EQ(result.first, Status{Status::kSuccess});
  ASSERT_TRUE(peer.mediums.GetBle().IsAcceptingConnections(service_id_));
  ASSERT_TRUE(peer.mediums.GetBle().IsAcceptingL2capConnections(service_id_));

  peer.handler.StopListeningForIncomingConnections(&client_a_);
  EXPECT_FALSE(peer.mediums.GetBle().IsAcceptingConnections(service_id_));
  EXPECT_FALSE(peer.mediums.GetBle().IsAcceptingL2capConnections(service_id_));
}

TEST_F(P2pClusterPcpHandlerTest,
       LateAcceptAndDiscoveryCallbacksAfterTeardownDoNotDereferenceClient) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwarePcp, true);
  env_.Start();
  absl::Cleanup stop_env = [this]() { env_.Stop(); };

  auto client = std::make_unique<ClientProxy>();
  Mediums mediums;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {}, {});
  absl::Cleanup shutdown_bwu = [&bwu]() { bwu.Shutdown(); };
  InjectedBluetoothDeviceStore ibds;
  TestP2pClusterPcpHandler handler(&mediums, &em, &ecm, &bwu, ibds);

  ClientProxy* raw_client = client.get();
  const std::int64_t client_id = client->GetClientId();

  DiscoveryOptions all_discovery_options{
      {Strategy::kP2pCluster,
       BooleanMediumSelector{
           .bluetooth = true,
           .ble = true,
           .wifi_lan = true,
           .awdl = true,
           .wifi_aware_r4 = true,
       }},
  };
  ASSERT_EQ(
      handler.StartAdvertising(client.get(), service_id_,
                               GetBluetoothAndBleAdvertisingOptions(),
                               {.endpoint_info = ByteArray("endpoint_info")}),
      Status{Status::kSuccess});
  ASSERT_EQ(
      handler.StartDiscovery(client.get(), service_id_, all_discovery_options,
                             {}),
      Status{Status::kSuccess});

  // Tear down advertising, discovery, and pending connections, then destroy the
  // ClientProxy so ASan immediately flags any dereference in late callbacks.
  handler.StopAdvertising(client.get());
  handler.StopDiscovery(client.get());
  handler.CancelPendingConnections(client.get());
  client.reset();

  // Keep a second client discovering on service_id_ so medium-level
  // IsDiscovering(service_id_) remains true and every late discovery callback
  // for the destroyed client must be filtered by IsDiscoveringClient(client_id).
  ASSERT_EQ(
      handler.StartDiscovery(&client_b_, service_id_, all_discovery_options,
                             {}),
      Status{Status::kSuccess});
  absl::Cleanup stop_client_b = [&handler, this]() {
    handler.StopDiscovery(&client_b_);
  };

  auto bt_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*bt_channel, Close()).Times(1);
  auto awdl_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*awdl_channel, Close()).Times(1);
  auto wifi_aware_channel = std::make_unique<MockEndpointChannel>();
  EXPECT_CALL(*wifi_aware_channel, Close()).Times(1);

  auto mock_wifi_lan_socket = std::make_unique<MockApiWifiLanSocket>();
  EXPECT_CALL(*mock_wifi_lan_socket, Close())
      .WillOnce(testing::Return(Exception{Exception::kSuccess}));
  WifiLanSocket wifi_lan_socket(std::move(mock_wifi_lan_socket));

  auto mock_legacy_ble_socket = std::make_unique<MockApiBleSocket>();
  EXPECT_CALL(*mock_legacy_ble_socket, Close())
      .WillOnce(testing::Return(Exception{Exception::kSuccess}));
  BleSocket legacy_ble_socket(BlePeripheral{},
                              std::move(mock_legacy_ble_socket));

  auto mock_l2cap_ble_socket = std::make_unique<MockApiBleL2capSocket>();
  EXPECT_CALL(*mock_l2cap_ble_socket, Close())
      .WillOnce(testing::Return(Exception{Exception::kSuccess}));
  BleL2capSocket l2cap_ble_socket(BlePeripheral{},
                                  std::move(mock_l2cap_ble_socket));

  auto mock_ble_socket = std::make_unique<MockApiBleSocket>();
  EXPECT_CALL(*mock_ble_socket, Close())
      .WillOnce(testing::Return(Exception{Exception::kSuccess}));
  auto ble_socket2 = mediums::BleSocket::CreateWithBleSocket(
      BleSocket(BlePeripheral{}, std::move(mock_ble_socket)), ByteArray("123"));

  handler.BluetoothConnectionAcceptedHandler(
      raw_client, client_id, NearbyDevice::Type::kConnectionsDevice,
      service_id_, std::move(bt_channel));
  handler.BleConnectionAcceptedHandler(raw_client, client_id,
                                       NearbyDevice::Type::kConnectionsDevice,
                                       std::move(legacy_ble_socket),
                                       service_id_);
  handler.BleL2capConnectionAcceptedHandler(
      raw_client, client_id, NearbyDevice::Type::kConnectionsDevice,
      std::move(l2cap_ble_socket), service_id_);
  handler.BleConnectionAcceptedHandler2(
      raw_client, client_id, NearbyDevice::Type::kConnectionsDevice,
      std::move(ble_socket2), service_id_);
  handler.AwdlConnectionAcceptedHandler(
      raw_client, client_id, NearbyDevice::Type::kConnectionsDevice,
      service_id_, std::move(awdl_channel));
  handler.WifiLanConnectionAcceptedHandler(
      raw_client, client_id, "EP01", NearbyDevice::Type::kConnectionsDevice,
      service_id_, std::move(wifi_lan_socket));
  handler.WifiAwareConnectionAcceptedHandler(
      raw_client, client_id, NearbyDevice::Type::kConnectionsDevice,
      service_id_, std::move(wifi_aware_channel));

  FakeBluetoothDevice fake_bt_device("BT Device");
  BluetoothDevice bt_device(&fake_bt_device);
  handler.BluetoothDeviceDiscoveredHandler(raw_client, client_id, service_id_,
                                           bt_device);
  handler.BluetoothNameChangedHandler(raw_client, client_id, service_id_,
                                      bt_device);
  handler.BluetoothDeviceLostHandler(raw_client, client_id, service_id_,
                                     bt_device);
  handler.BlePeripheralDiscoveredHandler(raw_client, client_id, BlePeripheral{},
                                         service_id_, ByteArray("adv"), false);
  handler.BlePeripheralLostHandler(raw_client, client_id, BlePeripheral{},
                                   service_id_, ByteArray("adv"), false);
  handler.BleInstantLostHandler(raw_client, client_id, BlePeripheral{},
                                service_id_, ByteArray("adv"), false);
  handler.AwdlServiceDiscoveredHandler(raw_client, client_id, NsdServiceInfo{},
                                       service_id_);
  handler.AwdlServiceLostHandler(raw_client, client_id, NsdServiceInfo{},
                                 service_id_);
  handler.WifiLanServiceDiscoveredHandler(raw_client, client_id,
                                          NsdServiceInfo{}, service_id_);
  handler.WifiLanServiceLostHandler(raw_client, client_id, NsdServiceInfo{},
                                    service_id_);
  handler.WifiAwareServiceDiscoveredHandler(
      raw_client, client_id, WifiAwareServiceInfo{}, service_id_);
  handler.WifiAwareServiceLostHandler(raw_client, client_id,
                                      WifiAwareServiceInfo{}, service_id_);

  handler.Flush();
}

}  // namespace
}  // namespace nearby::connections
