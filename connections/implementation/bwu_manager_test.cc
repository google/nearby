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

#include "connections/implementation/bwu_manager.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/base/call_once.h"
#include "absl/base/casts.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/analytics/mock_analytics_recorder.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/fake_bwu_handler.h"
#include "connections/implementation/fake_endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/service_id_constants.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/strategy.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/service_address.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {
using ::location::nearby::connections::BandwidthUpgradeNegotiationFrame;
using ::location::nearby::connections::BandwidthUpgradeRetryFrame;
using ::location::nearby::connections::MediumRole;
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::OsInfo;
using ::location::nearby::connections::V1Frame;
using ::location::nearby::proto::connections::BandwidthUpgradeErrorStage;
using ::location::nearby::proto::connections::BandwidthUpgradeResult;
using ::location::nearby::proto::connections::ConnectionAttemptDirection;
using ::location::nearby::proto::connections::DisconnectionReason;
using ::location::nearby::proto::connections::OperationResultCode;
using ::nearby::analytics::SafeDisconnectionResult;
using ::testing::IsEmpty;
using ::testing::NiceMock;

constexpr absl::string_view kServiceIdA = "ServiceA";
constexpr absl::string_view kServiceIdB = "ServiceB";
constexpr absl::string_view kEndpointId1 = "Endpoint1";
constexpr absl::string_view kEndpointId2 = "Endpoint2";
constexpr absl::string_view kEndpointId3 = "Endpoint3";
constexpr absl::string_view kEndpointId4 = "Endpoint4";
constexpr absl::string_view kEndpointId5 = "Endpoint5";

BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WifiHotspotCredentials
CreateWifiHotspotCredentials() {
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WifiHotspotCredentials
      credentials;
  credentials.set_ssid("Direct-357a2d8c");
  credentials.set_password("b592f7d3");
  credentials.set_port(1234);
  credentials.set_frequency(2412);
  credentials.set_gateway("123.234.23.1");
  auto* candidate = credentials.mutable_address_candidates()->Add();
  candidate->set_ip_address(std::string(
      "\xfe\x80\\x00\x00\x00\x00\x00\x00\x4d\xb2\xb3\x5c\x22\x03\x98\xa1", 16));
  candidate->set_port(1234);
  candidate = credentials.mutable_address_candidates()->Add();
  candidate->set_ip_address("\x7b\xea\x17\x01");
  candidate->set_port(2412);
  return credentials;
}

class BwuManagerBaseTest : public ::testing::Test {
 protected:
  void SetUp() override {
    MediumEnvironment::Instance().Start();
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::
            kEnableDynamicRoleSwitch,
        true);
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableWifiDirect,
        true);
  }

  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
    MediumEnvironment::Instance().Stop();
  }
};

TEST_F(BwuManagerBaseTest, InitiateBwu_NeedToSwitchRole_Success) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);
  client.SetLocalOsType(OsInfo::APPLE);
  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  MediumRole medium_role;
  medium_role.set_support_wifi_hotspot_host(true);
  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint")},
      {.auto_upgrade_bandwidth = false,
       .connection_info =
           {
               .medium_role = {medium_role},
           }},
      {}, "");
  client.OnConnectionAccepted(std::string(kEndpointId1));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel1));
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_HOTSPOT);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       InitiateBwu_NeedToSwitchRole_WindowsAndroid_Success) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  // Set up local as WINDOWS, remote as ANDROID
  client.SetLocalOsType(OsInfo::WINDOWS);
  OsInfo remote_os_info;
  remote_os_info.set_type(OsInfo::ANDROID);

  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  auto* channel1_ptr = channel1.get();

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint")},
      {.auto_upgrade_bandwidth = false,
       .connection_info =
           {
               .medium_role = {remote_medium_role},
           }},
      {}, "");
  client.OnConnectionAccepted(std::string(kEndpointId1));
  client.SetRemoteOsInfo(kEndpointId1, remote_os_info);

  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel1));

  // Verify that before upgrade, write_timestamp is infinite past
  EXPECT_EQ(channel1_ptr->GetLastWriteTimestamp(), absl::InfinitePast());

  // Initiate BWU for WiFi Direct on Windows, which forces
  // role switch to Android
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_DIRECT);

  // Since role is switched, upgrade is NOT initiated locally, but delegated
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Verify that an UPGRADE_PATH_REQUEST frame was actually written to
  // the channel
  EXPECT_NE(channel1_ptr->GetLastWriteTimestamp(), absl::InfinitePast());

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       InitiateBwu_NeedToSwitchRole_WindowsAndroid_NoSwitch_Success) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_direct = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_direct = std::make_unique<FakeBwuHandler>(Medium::WIFI_DIRECT);
  auto* fake_wifi_direct_ptr = fake_wifi_direct.get();
  handlers.emplace(Medium::WIFI_DIRECT, std::move(fake_wifi_direct));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  // Set up local as WINDOWS, remote as ANDROID
  client.SetLocalOsType(OsInfo::WINDOWS);
  OsInfo remote_os_info;
  remote_os_info.set_type(OsInfo::ANDROID);

  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(false);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint")},
      {.auto_upgrade_bandwidth = false,
       .connection_info =
           {
               .medium_role = {remote_medium_role},
           }},
      {}, "");
  client.OnConnectionAccepted(std::string(kEndpointId1));
  client.SetRemoteOsInfo(kEndpointId1, remote_os_info);

  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel1));

  // Verify that before upgrade, upgrade is not ongoing
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Initiate BWU for WiFi Direct on Windows. Since remote doesn't support GO,
  // we do not switch roles, so we host/upgrade locally.
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_DIRECT);

  // Upgrade is ongoing locally
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(fake_wifi_direct_ptr->handle_initialize_calls().size(), 1u);

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

// Apple can only be a Wi-Fi Aware R4 subscriber, so when it is the advertiser
// talking to an Android peer that can publish, it must hand the publisher role
// over instead of hosting the upgrade itself.
TEST_F(BwuManagerBaseTest, InitiateBwu_NeedToSwitchRole_AppleAwareR4_Success) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_aware_r4 = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_aware_r4 = std::make_unique<FakeBwuHandler>(Medium::WIFI_AWARE_R4);
  auto* fake_aware_r4_ptr = fake_aware_r4.get();
  handlers.emplace(Medium::WIFI_AWARE_R4, std::move(fake_aware_r4));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client.SetLocalOsType(OsInfo::APPLE);
  OsInfo remote_os_info;
  remote_os_info.set_type(OsInfo::ANDROID);

  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  auto* channel1_ptr = channel1.get();

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint"),
       .is_incoming_connection = true},
      {.auto_upgrade_bandwidth = false,
       .connection_info =
           {
               .medium_role = {remote_medium_role},
           }},
      {}, "");
  client.OnConnectionAccepted(std::string(kEndpointId1));
  client.SetRemoteOsInfo(kEndpointId1, remote_os_info);

  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel1));

  EXPECT_EQ(channel1_ptr->GetLastWriteTimestamp(), absl::InfinitePast());

  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_AWARE_R4);

  // The role was switched, so we delegate instead of hosting: no local upgrade,
  // and an UPGRADE_PATH_REQUEST frame on the wire.
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_aware_r4_ptr->handle_initialize_calls().empty());
  EXPECT_NE(channel1_ptr->GetLastWriteTimestamp(), absl::InfinitePast());

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

// When Apple is the discoverer the Android peer is already the publisher, so
// switching would only force a redundant re-publish on a new port.
TEST_F(BwuManagerBaseTest,
       InitiateBwu_NeedToSwitchRole_AppleAwareR4_Outgoing_NoSwitch) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_aware_r4 = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_aware_r4 = std::make_unique<FakeBwuHandler>(Medium::WIFI_AWARE_R4);
  auto* fake_aware_r4_ptr = fake_aware_r4.get();
  handlers.emplace(Medium::WIFI_AWARE_R4, std::move(fake_aware_r4));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client.SetLocalOsType(OsInfo::APPLE);
  OsInfo remote_os_info;
  remote_os_info.set_type(OsInfo::ANDROID);

  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint"),
       .is_incoming_connection = false},
      {.auto_upgrade_bandwidth = false,
       .connection_info =
           {
               .medium_role = {remote_medium_role},
           }},
      {}, "");
  client.OnConnectionAccepted(std::string(kEndpointId1));
  client.SetRemoteOsInfo(kEndpointId1, remote_os_info);

  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel1));

  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_AWARE_R4);

  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(fake_aware_r4_ptr->handle_initialize_calls().size(), 1u);

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

// An Apple peer cannot publish, so Apple <-> Apple must keep the default
// behaviour of hosting locally.
TEST_F(BwuManagerBaseTest,
       InitiateBwu_NeedToSwitchRole_AppleAwareR4_ApplePeer_NoSwitch) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_aware_r4 = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_aware_r4 = std::make_unique<FakeBwuHandler>(Medium::WIFI_AWARE_R4);
  auto* fake_aware_r4_ptr = fake_aware_r4.get();
  handlers.emplace(Medium::WIFI_AWARE_R4, std::move(fake_aware_r4));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client.SetLocalOsType(OsInfo::APPLE);
  OsInfo remote_os_info;
  remote_os_info.set_type(OsInfo::APPLE);

  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));

  // Even if the peer claimed it could publish, it is not an Android device.
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint"),
       .is_incoming_connection = true},
      {.auto_upgrade_bandwidth = false,
       .connection_info =
           {
               .medium_role = {remote_medium_role},
           }},
      {}, "");
  client.OnConnectionAccepted(std::string(kEndpointId1));
  client.SetRemoteOsInfo(kEndpointId1, remote_os_info);

  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel1));

  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_AWARE_R4);

  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(fake_aware_r4_ptr->handle_initialize_calls().size(), 1u);

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

class BwuManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    MediumEnvironment::Instance().Start({.wifi_aware_enabled = true});
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableWifiDirect,
        true);
    ReinitBwuManager(BooleanMediumSelector{.web_rtc = true,
                                           .wifi_lan = true,
                                           .wifi_hotspot = true,
                                           .wifi_direct = true});
  }

  void TearDown() override {
    if (bwu_manager_ != nullptr) {
      bwu_manager_->Shutdown();
      bwu_manager_.reset();
    }
    mediums_.reset();
    SetSupportMultipleBwuMediums(true);
    NearbyFlags::GetInstance().ResetOverridedValues();
    MediumEnvironment::Instance().Stop();
  }

  void ReinitBwuManager(BooleanMediumSelector allow_upgrade_to) {
    if (bwu_manager_ != nullptr) {
      bwu_manager_->Shutdown();
      bwu_manager_.reset();
    }
    mediums_ = std::make_unique<Mediums>();
    fake_web_rtc_bwu_handler_ = nullptr;
    fake_wifi_lan_bwu_handler_ = nullptr;
    fake_wifi_direct_bwu_handler_ = nullptr;
    fake_wifi_hotspot_bwu_handler_ = nullptr;
    fake_wifi_aware_r4_bwu_handler_ = nullptr;
    fake_bluetooth_bwu_handler_ = nullptr;

    absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
    if (allow_upgrade_to.web_rtc) {
      auto fake_web_rtc = std::make_unique<FakeBwuHandler>(Medium::WEB_RTC);
      fake_web_rtc_bwu_handler_ = fake_web_rtc.get();
      handlers.emplace(Medium::WEB_RTC, std::move(fake_web_rtc));
    }
    if (allow_upgrade_to.wifi_lan) {
      auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
      fake_wifi_lan_bwu_handler_ = fake_wifi_lan.get();
      handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
    }
    if (allow_upgrade_to.wifi_direct) {
      auto fake_wifi_direct =
          std::make_unique<FakeBwuHandler>(Medium::WIFI_DIRECT);
      fake_wifi_direct_bwu_handler_ = fake_wifi_direct.get();
      handlers.emplace(Medium::WIFI_DIRECT, std::move(fake_wifi_direct));
    }
    if (allow_upgrade_to.wifi_hotspot) {
      auto fake_wifi_hotspot =
          std::make_unique<FakeBwuHandler>(Medium::WIFI_HOTSPOT);
      fake_wifi_hotspot_bwu_handler_ = fake_wifi_hotspot.get();
      handlers.emplace(Medium::WIFI_HOTSPOT, std::move(fake_wifi_hotspot));
    }
    if (allow_upgrade_to.wifi_aware || allow_upgrade_to.wifi_aware_r4) {
      auto fake_wifi_aware =
          std::make_unique<FakeBwuHandler>(Medium::WIFI_AWARE_R4);
      fake_wifi_aware_r4_bwu_handler_ = fake_wifi_aware.get();
      handlers.emplace(Medium::WIFI_AWARE_R4, std::move(fake_wifi_aware));
    }
    if (allow_upgrade_to.bluetooth) {
      auto fake_bluetooth = std::make_unique<FakeBwuHandler>(Medium::BLUETOOTH);
      fake_bluetooth_bwu_handler_ = fake_bluetooth.get();
      handlers.emplace(Medium::BLUETOOTH, std::move(fake_bluetooth));
    }

    BwuManager::Config config;
    config.allow_upgrade_to = allow_upgrade_to;
    bwu_manager_ = std::make_unique<BwuManager>(*mediums_, em_, ecm_,
                                                std::move(handlers), config);
  }

  // Flushes all tasks (including nested tasks such as
  // `OnIncomingFrame` -> `InitiateBwuForEndpoint`) previously posted to
  // `bwu_manager_`'s serial executor.
  void FlushBwuManager() {
    bwu_manager_->IsUpgradeOngoing("");
    bwu_manager_->IsUpgradeOngoing("");
  }

  FakeEndpointChannel* CreateConnectedEndpoint(
      absl::string_view endpoint_id, const MediumRole& remote_medium_role,
      BooleanMediumSelector allowed,
      std::optional<OsInfo::OsType> remote_os_type = std::nullopt,
      bool is_incoming_connection = false,
      Medium initial_medium = Medium::BLUETOOTH) {
    ConnectionResponseInfo response_info{
        .remote_endpoint_info = ByteArray("remote endpoint"),
        .authentication_token = "auth_token",
        .raw_authentication_token = ByteArray("auth_token"),
        .is_incoming_connection = is_incoming_connection,
    };
    ConnectionOptions connection_options{
        .auto_upgrade_bandwidth = false,
        .connection_info = {.medium_role = remote_medium_role},
    };
    connection_options.allowed = allowed;
    auto channel = std::make_unique<FakeEndpointChannel>(
        initial_medium, std::string(kServiceIdA));
    FakeEndpointChannel* channel_raw = channel.get();
    ecm_.RegisterChannelForEndpoint(&client_, std::string(endpoint_id),
                                    std::move(channel));
    client_.OnConnectionInitiated(std::string(endpoint_id), response_info,
                                  connection_options, {}, "token");
    if (is_incoming_connection) {
      client_.LocalEndpointAcceptedConnection(std::string(endpoint_id), {});
      client_.RemoteEndpointAcceptedConnection(std::string(endpoint_id));
    }
    client_.OnConnectionAccepted(std::string(endpoint_id));
    if (remote_os_type.has_value()) {
      OsInfo remote_os_info;
      remote_os_info.set_type(*remote_os_type);
      client_.SetRemoteOsInfo(endpoint_id, remote_os_info);
    }
    return channel_raw;
  }

  void SetSupportMultipleBwuMediums(bool support_multiple_bwu_mediums) {
    FeatureFlags& feature_flags = FeatureFlags::GetMutableInstanceForTesting();
    FeatureFlags::Flags flags = feature_flags.GetFlags();
    flags.support_multiple_bwu_mediums = support_multiple_bwu_mediums;
    feature_flags.SetFlags(flags);
  }

  // Create the initial device-to-device connection, before bandwidth upgrade.
  // Typically |medium| will be Bluetooth.
  FakeEndpointChannel* CreateInitialEndpoint(ClientProxy* client,
                                             absl::string_view service_id,
                                             absl::string_view endpoint_id,
                                             Medium medium) {
    client->OnConnectionInitiated(
        std::string(endpoint_id),
        {.remote_endpoint_info = ByteArray("remote endpoint")},
        {.auto_upgrade_bandwidth = false}, {}, "");
    client->OnConnectionAccepted(std::string(endpoint_id));
    auto channel =
        std::make_unique<FakeEndpointChannel>(medium, std::string(service_id));
    FakeEndpointChannel* channel_raw = channel.get();
    ecm_.RegisterChannelForEndpoint(&client_, std::string(endpoint_id),
                                    std::move(channel));
    return channel_raw;
  }
  void UnRegisterChannelForEndpoint(absl::string_view endpoint_id) {
    ecm_.UnregisterChannelForEndpoint(
        endpoint_id, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kSafeDisconnection);
  }

  // Upgrade from |initial_medium| to |upgrade_medium|, close down the BLUETOOTH
  // channel, return the upgraded endpoint channel. This logic is tested in
  // InitiateBwu_Success; we use this function in subsequent tests for
  // convenience.
  FakeEndpointChannel* FullyUpgradeEndpoint(absl::string_view endpoint_id,
                                            Medium initial_medium,
                                            Medium upgrade_medium) {
    FakeBwuHandler* handler = nullptr;
    switch (upgrade_medium) {
      case Medium::WEB_RTC:
        handler = fake_web_rtc_bwu_handler_;
        break;
      case Medium::WIFI_LAN:
        handler = fake_wifi_lan_bwu_handler_;
        break;
      case Medium::WIFI_DIRECT:
        handler = fake_wifi_direct_bwu_handler_;
        break;
      case Medium::WIFI_HOTSPOT:
        handler = fake_wifi_hotspot_bwu_handler_;
        break;
      case Medium::BLUETOOTH:
        handler = fake_bluetooth_bwu_handler_;
        break;
      default:
        return nullptr;
    }

    // Create upgraded channel.
    bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(endpoint_id),
                                         upgrade_medium);
    FlushBwuManager();
    FakeEndpointChannel* upgraded_channel =
        handler->NotifyBwuManagerOfIncomingConnection(
            handler->handle_initialize_calls().size() - 1, bwu_manager_.get());
            FlushBwuManager();

    // Close initial channel.
    ExceptionOr<OfflineFrame> last_write_frame =
        parser::FromBytes(parser::ForBwuLastWrite());
    bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                  std::string(endpoint_id), &client_,
                                  initial_medium);
    FlushBwuManager();
    ExceptionOr<OfflineFrame> safe_to_close_frame =
        parser::FromBytes(parser::ForBwuSafeToClose());
    bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                  std::string(endpoint_id), &client_,
                                  initial_medium);
    FlushBwuManager();

    return upgraded_channel;
  }

  static std::unique_ptr<analytics::AnalyticsRecorder>
  CreateMockAnalyticsRecorder(
      NiceMock<analytics::MockAnalyticsRecorder>** out) {
    auto recorder =
        std::make_unique<NiceMock<analytics::MockAnalyticsRecorder>>();
    *out = recorder.get();
    return recorder;
  }

  NiceMock<analytics::MockAnalyticsRecorder>* mock_analytics_recorder_ =
      nullptr;
  ClientProxy client_{CreateMockAnalyticsRecorder(&mock_analytics_recorder_)};
  EndpointChannelManager ecm_;
  EndpointManager em_{&ecm_};
  // It's okay there are no actual Mediums (i.e., implementations). These won't
  // be needed if we pass in an explict medium to InitiateBwuForEndpoint.
  std::unique_ptr<Mediums> mediums_;
  FakeBwuHandler* fake_web_rtc_bwu_handler_ = nullptr;
  FakeBwuHandler* fake_wifi_lan_bwu_handler_ = nullptr;
  FakeBwuHandler* fake_wifi_direct_bwu_handler_ = nullptr;
  FakeBwuHandler* fake_wifi_hotspot_bwu_handler_ = nullptr;
  FakeBwuHandler* fake_wifi_aware_r4_bwu_handler_ = nullptr;
  FakeBwuHandler* fake_bluetooth_bwu_handler_ = nullptr;
  std::unique_ptr<BwuManager> bwu_manager_;
};

TEST_F(BwuManagerTest, AllowToUpgradeMedium) {
  auto channel1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId1),
                                  std::move(channel1));
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_LAN);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ecm_.UnregisterChannelForEndpoint(
      kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);

  auto channel2 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId2),
                                  std::move(channel2));
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId2),
                                       Medium::WIFI_HOTSPOT);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId2)));
  ecm_.UnregisterChannelForEndpoint(
      kEndpointId2, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);

  auto channel3 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId3),
                                  std::move(channel3));
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId3),
                                       Medium::WIFI_DIRECT);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId3)));
  ecm_.UnregisterChannelForEndpoint(
      kEndpointId3, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);

  auto channel4 = std::make_unique<FakeEndpointChannel>(
      Medium::WEB_RTC, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId4),
                                  std::move(channel4));
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId4),
                                       Medium::BLUETOOTH);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId4)));
  ecm_.UnregisterChannelForEndpoint(
      kEndpointId4, DisconnectionReason::LOCAL_DISCONNECTION,
      SafeDisconnectionResult::kSafeDisconnection);
}

TEST_F(BwuManagerTest,
       InitiateBwu_Revert_OnDisconnect_MultipleEndpoints_FlagEnabled) {
  SetSupportMultipleBwuMediums(true);

  // Say we have two already upgraded WebRTC connections for the same service.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);

  std::string upgrade_service_id = WrapInitiatorUpgradeServiceId(kServiceIdA);

  EXPECT_TRUE(fake_web_rtc_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_web_rtc_bwu_handler_->handle_revert_calls().empty());
  {
    // Disconnect the first WebRTC endpoint. We don't expect a revert until the
    // last WebRTC endpoint for the service is disconnected.
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id, std::string(kEndpointId1), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId1,
              fake_web_rtc_bwu_handler_->disconnect_calls()[0].endpoint_id);
    EXPECT_TRUE(fake_web_rtc_bwu_handler_->handle_revert_calls().empty());
  }
  {
    // Disconnect the second WebRTC endpoint. We expect a revert.
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId2, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id, std::string(kEndpointId2), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    ASSERT_EQ(2u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId2,
              fake_web_rtc_bwu_handler_->disconnect_calls()[1].endpoint_id);
    ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(upgrade_service_id,
              fake_web_rtc_bwu_handler_->handle_revert_calls()[0].service_id);
  }
}

TEST_F(BwuManagerTest,
       InitiateBwu_Revert_OnDisconnect_MultipleEndpoints_FlagDisabled) {
  SetSupportMultipleBwuMediums(false);

  // Say we have two already upgraded WebRTC connections for the same service.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);

  std::string upgrade_service_id = WrapInitiatorUpgradeServiceId(kServiceIdA);

  EXPECT_TRUE(fake_web_rtc_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_web_rtc_bwu_handler_->handle_revert_calls().empty());
  {
    // Disconnect the first WebRTC endpoint.
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id, std::string(kEndpointId1), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId1,
              fake_web_rtc_bwu_handler_->disconnect_calls()[0].endpoint_id);

    // Note(nohle): There appears to be an off-by-one error in the
    // existing/flag-disabled code. Revert is called when there are "<= 1"
    // (instead of "== 0") connected endpoints.
    ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(upgrade_service_id,
              fake_web_rtc_bwu_handler_->handle_revert_calls()[0].service_id);
  }
  {
    // Disconnect the second WebRTC endpoint.
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId2, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id, std::string(kEndpointId2), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();

    // Note(nohle): There appears to be an off-by-one error in the
    // existing/flag-disabled code. Revert is called when there are "<= 1"
    // (instead of "== 0") connected endpoints.
    // The WebRTC medium was already reverted, so we don't expect any more
    // disconnect or revert calls to be processed for WebRTC.
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());
  }
}

TEST_F(BwuManagerTest,
       InitiateBwu_Revert_OnDisconnect_MultipleServices_FlagEnabled) {
  SetSupportMultipleBwuMediums(true);

  // Say we have two already upgraded WLAN connections for different services.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_LAN);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_LAN);

  std::string upgrade_service_id_A = WrapInitiatorUpgradeServiceId(kServiceIdA);
  std::string upgrade_service_id_B = WrapInitiatorUpgradeServiceId(kServiceIdB);

  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_revert_calls().empty());
  {
    auto latch = std::make_shared<absl::Notification>();
    EXPECT_EQ(2u, ecm_.GetConnectedEndpointsCount());
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    EXPECT_EQ(1u, ecm_.GetConnectedEndpointsCount());
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_A, std::string(kEndpointId1), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    ASSERT_EQ(1u, fake_wifi_lan_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId1,
              fake_wifi_lan_bwu_handler_->disconnect_calls()[0].endpoint_id);

    // With the support_multiple_bwu_mediums flag enabled, we have more
    // granular per-service tracking. So, we can revert for each service when
    // the last endpoint of that medium for the service goes down.
    ASSERT_EQ(1u, fake_wifi_lan_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(upgrade_service_id_A,
              fake_wifi_lan_bwu_handler_->handle_revert_calls()[0].service_id);
  }
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId2, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    EXPECT_EQ(0u, ecm_.GetConnectedEndpointsCount());
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_B, std::string(kEndpointId2), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    ASSERT_EQ(2u, fake_wifi_lan_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId2,
              fake_wifi_lan_bwu_handler_->disconnect_calls()[1].endpoint_id);
    EXPECT_EQ(2u, fake_wifi_lan_bwu_handler_->handle_revert_calls().size());
  }
}

TEST_F(BwuManagerTest,
       InitiateBwu_Revert_OnDisconnect_MultipleServices_FlagDisabled) {
  SetSupportMultipleBwuMediums(false);

  // Say we have two already upgraded WLAN connections for different services.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_LAN);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_LAN);

  std::string upgrade_service_id_A = WrapInitiatorUpgradeServiceId(kServiceIdA);
  std::string upgrade_service_id_B = WrapInitiatorUpgradeServiceId(kServiceIdB);

  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_revert_calls().empty());
  {
    auto latch = std::make_shared<absl::Notification>();
    EXPECT_EQ(2u, ecm_.GetConnectedEndpointsCount());
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    EXPECT_EQ(1u, ecm_.GetConnectedEndpointsCount());
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_A, std::string(kEndpointId1), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    ASSERT_EQ(1u, fake_wifi_lan_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId1,
              fake_wifi_lan_bwu_handler_->disconnect_calls()[0].endpoint_id);

    // With the flag disabled, we only look at the _total_ number of connected
    // endpoints and revert _all_ services when all endpoints are
    // disconnected. Note(nohle): There appears to be an off-by-one error in
    // the existing/flag-disabled code. Revert is called when there are "<= 1"
    // (instead of "== 0") connected endpoints.
    EXPECT_EQ(2u, fake_wifi_lan_bwu_handler_->handle_revert_calls().size());
  }
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId2, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    EXPECT_EQ(0u, ecm_.GetConnectedEndpointsCount());
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_B, std::string(kEndpointId2), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();
    // Note(nohle): There appears to be an off-by-one error in the
    // existing/flag-disabled code. Revert is called when there are "<= 1"
    // (instead of "== 0") connected endpoints.
    // We already reverted for _all_ services.
    EXPECT_EQ(1u, fake_wifi_lan_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(2u, fake_wifi_lan_bwu_handler_->handle_revert_calls().size());
  }
}

TEST_F(
    BwuManagerTest,
    InitiateBwu_Revert_OnDisconnect_MultipleServicesAndEndpoints_FlagEnabled) {
  // Need support_multiple_bwu_mediums_ to run this test with multiple mediums.
  SetSupportMultipleBwuMediums(true);

  // Say we have three upgraded connections for two different services and two
  // different mediums.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId3, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId4, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId5, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);
  FullyUpgradeEndpoint(kEndpointId4, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_HOTSPOT);
  FullyUpgradeEndpoint(kEndpointId5, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_DIRECT);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_LAN);
  FullyUpgradeEndpoint(kEndpointId3, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WIFI_LAN);

  std::string upgrade_service_id_A = WrapInitiatorUpgradeServiceId(kServiceIdA);
  std::string upgrade_service_id_B = WrapInitiatorUpgradeServiceId(kServiceIdB);

  // Verify that the medium's BWU handler only gets notified to revert the
  // medium--for example, stop accepting connections on the socket--once every
  // endpoint of that medium for the service is disconnected.
  EXPECT_TRUE(fake_web_rtc_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_wifi_hotspot_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->disconnect_calls().empty());
  EXPECT_TRUE(fake_web_rtc_bwu_handler_->handle_revert_calls().empty());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_revert_calls().empty());
  EXPECT_TRUE(fake_wifi_hotspot_bwu_handler_->handle_revert_calls().empty());
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_revert_calls().empty());
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_A, std::string(kEndpointId1), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();

    // No more WebRTC channels for service A; expect revert call.
    ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId1,
              fake_web_rtc_bwu_handler_->disconnect_calls()[0].endpoint_id);
    ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(upgrade_service_id_A,
              fake_web_rtc_bwu_handler_->handle_revert_calls()[0].service_id);

    // We reverted a WebRTC channel; no WLAN calls expected.
    EXPECT_TRUE(fake_wifi_lan_bwu_handler_->disconnect_calls().empty());
    EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_revert_calls().empty());
    EXPECT_TRUE(fake_wifi_hotspot_bwu_handler_->disconnect_calls().empty());
    EXPECT_TRUE(fake_wifi_hotspot_bwu_handler_->handle_revert_calls().empty());
    EXPECT_TRUE(fake_wifi_direct_bwu_handler_->disconnect_calls().empty());
    EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_revert_calls().empty());
  }
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId2, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_A, std::string(kEndpointId2), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();

    // We reverted a WLAN channel; no additional WebRTC calls expected.
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());

    // No more WLAN channels for service A; expect revert call.
    ASSERT_EQ(1u, fake_wifi_lan_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId2,
              fake_wifi_lan_bwu_handler_->disconnect_calls()[0].endpoint_id);
    ASSERT_EQ(1u, fake_wifi_lan_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(upgrade_service_id_A,
              fake_wifi_lan_bwu_handler_->handle_revert_calls()[0].service_id);
  }
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId3, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_B, std::string(kEndpointId3), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();

    // We reverted a WLAN channel; no additional WebRTC calls expected.
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());

    // No more WLAN channels for service B; expect revert call.
    ASSERT_EQ(2u, fake_wifi_lan_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId3,
              fake_wifi_lan_bwu_handler_->disconnect_calls()[1].endpoint_id);
    ASSERT_EQ(2u, fake_wifi_lan_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(upgrade_service_id_B,
              fake_wifi_lan_bwu_handler_->handle_revert_calls()[1].service_id);
  }
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId4, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_B, std::string(kEndpointId4), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();

    // We reverted a Hotspot channel; no additional WebRTC calls expected.
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());

    // No more Hotspot channels for service B; expect revert call.
    ASSERT_EQ(1u, fake_wifi_hotspot_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(
        kEndpointId4,
        fake_wifi_hotspot_bwu_handler_->disconnect_calls()[0].endpoint_id);
    ASSERT_EQ(1u, fake_wifi_hotspot_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(
        upgrade_service_id_B,
        fake_wifi_hotspot_bwu_handler_->handle_revert_calls()[0].service_id);
  }
  {
    auto latch = std::make_shared<absl::Notification>();
    ecm_.UnregisterChannelForEndpoint(
        kEndpointId5, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kUnsafeDisconnection);
    bwu_manager_->OnEndpointDisconnect(
        &client_, upgrade_service_id_B, std::string(kEndpointId5), latch,
        DisconnectionReason::LOCAL_DISCONNECTION);
    FlushBwuManager();

    // We reverted a WifiDirect channel; no additional WebRTC calls expected.
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());

    // No more WifiDirect channels for service B; expect revert call.
    ASSERT_EQ(1u, fake_wifi_direct_bwu_handler_->disconnect_calls().size());
    EXPECT_EQ(kEndpointId5,
              fake_wifi_direct_bwu_handler_->disconnect_calls()[0].endpoint_id);
    ASSERT_EQ(1u, fake_wifi_direct_bwu_handler_->handle_revert_calls().size());
    EXPECT_EQ(
        upgrade_service_id_B,
        fake_wifi_direct_bwu_handler_->handle_revert_calls()[0].service_id);
  }
}

TEST_F(BwuManagerTest, InitiateBwu_Revert_OnUpgradeFailure_FlagEnabled) {
  SetSupportMultipleBwuMediums(true);

  // Say we have two already upgraded WebRTC connections for service A.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);

  // Service B has an initial Bluetooth connection that it tries to upgrade.
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId3, Medium::BLUETOOTH);
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId3),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/2u, bwu_manager_.get());
  FlushBwuManager();

  // This upgrade fails.
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WEB_RTC);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  bwu_manager_->OnIncomingFrame(upgrade_failure.result(),
                                std::string(kEndpointId3), &client_,
                                Medium::WEB_RTC);
  FlushBwuManager();

  // With the flag enabled, we can safely revert WebRTC just for service B
  // because service B has no active WebRTC endpoints.
  ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->handle_revert_calls().size());
  EXPECT_EQ(WrapInitiatorUpgradeServiceId(kServiceIdB),
            fake_web_rtc_bwu_handler_->handle_revert_calls()[0].service_id);
  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
  UnRegisterChannelForEndpoint(kEndpointId3);
}

TEST_F(BwuManagerTest, InitiateBwu_Revert_OnUpgradeFailure_FlagDisabled) {
  SetSupportMultipleBwuMediums(false);

  // Say we have two already upgraded WebRTC connections for service A.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);
  FullyUpgradeEndpoint(kEndpointId2, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);

  // Service B has an initial Bluetooth connection that it tries to upgrade.
  CreateInitialEndpoint(&client_, kServiceIdB, kEndpointId3, Medium::BLUETOOTH);
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId3),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/2u, bwu_manager_.get());
  FlushBwuManager();

  // This upgrade fails.
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WEB_RTC);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  bwu_manager_->OnIncomingFrame(upgrade_failure.result(),
                                std::string(kEndpointId3), &client_,
                                Medium::WEB_RTC);
  FlushBwuManager();

  // With the flag disabled, we don't revert if there are still connected
  // endpoints for _any_ service. We don't have service-level bookkeeping; we
  // only know that there is some active WebRTC endpoint.
  EXPECT_TRUE(fake_web_rtc_bwu_handler_->handle_revert_calls().empty());
  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
  UnRegisterChannelForEndpoint(kEndpointId3);
}

TEST_F(BwuManagerTest, InitiateBwu_Revert_OnDisconnect_WifiDirect) {
  SetSupportMultipleBwuMediums(true);
  OfflineFrame frame;
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  std::string bytes = parser::ForBwuWifiDirectPathAvailable(
      /*ssid=*/"", /*password=*/"", /*port=*/2143,
      /*frequency=*/2412, /*supports_disabling_encryption=*/false,
      /*gateway=*/"123.234.23.1", /*device_name=*/"NC-WifiDirectTest",
      /*pin=*/"b592f7d3");
  frame.ParseFromString(bytes);

  ::nearby::connections::V1Frame* v1_frame = frame.mutable_v1();
  ::nearby::connections::BandwidthUpgradeNegotiationFrame* sub_frame =
      v1_frame->mutable_bandwidth_upgrade_negotiation();
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo* upgrade_path_info =
      sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_supports_client_introduction_ack(false);
  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  auto latch = std::make_shared<absl::Notification>();
  bwu_manager_->OnEndpointDisconnect(&client_, (std::string)kServiceIdA,
                                     std::string(kEndpointId1), latch,
                                     DisconnectionReason::LOCAL_DISCONNECTION);
  FlushBwuManager();

  ASSERT_EQ(fake_wifi_direct_bwu_handler_->disconnect_calls().size(), 1u);
  EXPECT_EQ(kEndpointId1,
            fake_wifi_direct_bwu_handler_->disconnect_calls()[0].endpoint_id);
  // This is called by the RESPONDER--call RevertInitiatorState only when
  // BWU Medium is Hotspot or WifiDirect.
  ASSERT_EQ(fake_wifi_direct_bwu_handler_->handle_revert_calls().size(), 1u);
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, InitiateBwu_Revert_OnDisconnect_Hotspot) {
  SetSupportMultipleBwuMediums(true);

  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  ExceptionOr<OfflineFrame> hotspot_path_available_frame =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/false));
  ASSERT_TRUE(hotspot_path_available_frame.ok());
  OfflineFrame frame = hotspot_path_available_frame.result();
  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_supports_client_introduction_ack(false);
  upgrade_path_info->set_supports_disabling_encryption(true);
  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  auto latch = std::make_shared<absl::Notification>();
  bwu_manager_->OnEndpointDisconnect(&client_, (std::string)kServiceIdA,
                                     std::string(kEndpointId1), latch,
                                     DisconnectionReason::LOCAL_DISCONNECTION);
  FlushBwuManager();

  ASSERT_EQ(fake_wifi_hotspot_bwu_handler_->handle_revert_calls().size(), 1u);
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, InitiateBwu_Revert_OnDisconnect_Wlan) {
  SetSupportMultipleBwuMediums(true);

  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  ExceptionOr<OfflineFrame> wlan_path_available_frame =
      parser::FromBytes(parser::ForBwuWifiLanPathAvailable(
          {ServiceAddress{.address = {'A', 'B', 'C', 'D'}, .port = 1234}}));
  OfflineFrame frame = wlan_path_available_frame.result();
  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  auto latch = std::make_shared<absl::Notification>();
  bwu_manager_->OnEndpointDisconnect(&client_, (std::string)kServiceIdA,
                                     std::string(kEndpointId1), latch,
                                     DisconnectionReason::LOCAL_DISCONNECTION);
  FlushBwuManager();

  ASSERT_EQ(fake_wifi_lan_bwu_handler_->handle_revert_calls().size(), 0u);
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, OnReceiveBwuEvent) {
  // TODO(b/235109434): Add more unit tests coverage for BWU module
}

TEST_F(BwuManagerTest, OnProcessBwuEvent) {
  // TODO(b/235109434): Add more unit tests coverage for BWU module
}

TEST_F(BwuManagerTest, BlockBwuFrameBeforeAccept) {
  auto channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId2),
                                  std::move(channel));

  ExceptionOr<OfflineFrame> hotspot_path_available_frame2 =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  OfflineFrame frame2 = hotspot_path_available_frame2.result();
  frame2.set_version(OfflineFrame::V1);
  auto* v1_frame2 = frame2.mutable_v1();
  auto* sub_frame2 = v1_frame2->mutable_bandwidth_upgrade_negotiation();
  sub_frame2->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info2 = sub_frame2->mutable_upgrade_path_info();

  upgrade_path_info2->set_supports_client_introduction_ack(false);
  upgrade_path_info2->set_supports_disabling_encryption(true);
  bwu_manager_->OnIncomingFrame(frame2, std::string(kEndpointId2), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  // The BWU frame should be drop, so the inProgressUpgrades should be empty.
  ASSERT_EQ(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId2)), false);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

TEST_F(BwuManagerTest, BlockBwuFrameFromAdvertiser) {
  ExceptionOr<OfflineFrame> hotspot_path_available_frame =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  OfflineFrame frame = hotspot_path_available_frame.result();
  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_supports_client_introduction_ack(false);
  upgrade_path_info->set_supports_disabling_encryption(true);

  ConnectionResponseInfo response_info{
      .remote_endpoint_info = ByteArray{"endpoint_name"},
      .authentication_token = "auth_token",
      .raw_authentication_token = ByteArray{"auth_token"},
      .is_incoming_connection = true,
  };
  ConnectionOptions connection_options;

  auto channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId2),
                                  std::move(channel));

  client_.OnConnectionInitiated(std::string(kEndpointId2), response_info,
                                connection_options, {}, "token");
  client_.LocalEndpointAcceptedConnection(std::string(kEndpointId2), {});
  client_.RemoteEndpointAcceptedConnection(std::string(kEndpointId2));
  EXPECT_TRUE(client_.IsConnectionAccepted(std::string(kEndpointId2)));
  client_.OnConnectionAccepted(std::string(kEndpointId2));
  EXPECT_TRUE(client_.IsConnectedToEndpoint(std::string(kEndpointId2)));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId2), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  // The BWU frame should be drop, so the IsUpgradeOngoing should be empty.
  ASSERT_EQ(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId2)), false);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

TEST_F(BwuManagerTest, ReceiveUnexpectedSafeToClose_NoCrash) {
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
}

TEST_F(BwuManagerTest, ReceiveUnexpectedLastWrite_NoCrashOrWedge) {
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
}

TEST_F(BwuManagerTest, ReceiveEarlyLastWrite_Success) {
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  std::shared_ptr<EndpointChannel> shared_initial_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  ASSERT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  FakeEndpointChannel* upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0u, bwu_manager_.get());
  FlushBwuManager();

  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  auto old_channel =
      dynamic_cast<FakeEndpointChannel*>(shared_initial_channel.get());
  EXPECT_FALSE(upgraded_channel->IsPaused());
  EXPECT_TRUE(old_channel->is_closed());
  EXPECT_EQ(location::nearby::proto::connections::DisconnectionReason::UPGRADED,
            old_channel->disconnection_reason());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, ReceiveUnexpectedLastWriteBeforeUpgrade_NoWedge) {
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  std::shared_ptr<EndpointChannel> shared_initial_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();

  FakeEndpointChannel* upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0u, bwu_manager_.get());
  FlushBwuManager();

  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  auto old_channel =
      dynamic_cast<FakeEndpointChannel*>(shared_initial_channel.get());
  EXPECT_FALSE(upgraded_channel->IsPaused());
  EXPECT_TRUE(old_channel->is_closed());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, ProcessUpgradePathRequest_CanHost_True) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_direct = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  location::nearby::connections::MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_DIRECT}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  frame.ParseFromString(bytes);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            1u);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that BwuManager initiates a Bandwidth Upgrade using Wi-Fi Aware when
// the local device can host as publisher and the Wi-Fi Aware medium is
// available.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestCanHostWifiAwareAvailableSuccess) {
  MediumEnvironment::Instance().Start({.wifi_aware_enabled = true});
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);

  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  location::nearby::connections::MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_subscriber(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_AWARE_R4, {Medium::WIFI_AWARE_R4}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  frame.ParseFromString(bytes);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().size(),
            1u);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that BwuManager does not initiate a Bandwidth Upgrade using Wi-Fi
// Aware when the Wi-Fi Aware medium is unavailable in MediumEnvironment, even
// if the feature flags and remote peer support it.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestCanHostWifiAwareUnavailableFails) {
  MediumEnvironment::Instance().Stop();
  MediumEnvironment::Instance().Start({.wifi_aware_enabled = false});
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);

  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  location::nearby::connections::MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_subscriber(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_AWARE_R4, {Medium::WIFI_AWARE_R4}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  frame.ParseFromString(bytes);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().size(),
            0u);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, ProcessUpgradePathRequest_CanHost_False) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_direct = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  location::nearby::connections::MediumRole remote_medium_role;
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_DIRECT}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  frame.ParseFromString(bytes);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            0u);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, ProcessUpgradePathRequest_DynamicRoleSwitchDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      false);
  ReinitBwuManager(BooleanMediumSelector{.wifi_direct = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  location::nearby::connections::MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_DIRECT}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  frame.ParseFromString(bytes);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            0u);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, OnIncomingConnection_EndpointAliasesToLastEndpointId) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.web_rtc = true});
  CreateInitialEndpoint(&client_, kServiceIdA, "OldEndpoint",
                        Medium::BLUETOOTH);

  // Initiate upgrade for "OldEndpoint" (inserts into in_progress_upgrades_)
  bwu_manager_->InitiateBwuForEndpoint(&client_, "OldEndpoint",
                                       Medium::WEB_RTC);
  FlushBwuManager();

  // Now simulate incoming upgraded connection. Set introduction read output:
  // - endpoint_id = "NewEndpoint"
  // - last_endpoint_id = "OldEndpoint"
  auto upgraded_channel = std::make_unique<FakeEndpointChannel>(
      Medium::WEB_RTC, std::string(kServiceIdA));
  FakeEndpointChannel* upgraded_channel_raw = upgraded_channel.get();

  std::string intro_frame = parser::ForBwuIntroduction(
      "NewEndpoint", "OldEndpoint", /*supports_disabling_encryption=*/false);
  upgraded_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(intro_frame)));

  auto connection = std::make_unique<BwuHandler::IncomingSocketConnection>(
      std::move(upgraded_channel));

  bwu_manager_->InvokeOnIncomingConnectionForTesting(&client_,
                                                     std::move(connection));
  FlushBwuManager();

  EXPECT_NE(upgraded_channel_raw->GetLastWriteTimestamp(),
            absl::InfinitePast());

  UnRegisterChannelForEndpoint("OldEndpoint");
}

TEST_F(BwuManagerTest,
       OnIncomingConnection_DuplicateDuringUpgradeProtocol_Rejected) {
  ReinitBwuManager(BooleanMediumSelector{.web_rtc = true, .wifi_lan = true});
  FakeEndpointChannel* initial_channel = CreateInitialEndpoint(
      &client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);

  FakeEndpointChannel* upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0, bwu_manager_.get());
  FlushBwuManager();
  ASSERT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(), upgraded_channel);
  EXPECT_TRUE(upgraded_channel->IsPaused());
  EXPECT_EQ(initial_channel->GetWrittenFrames().size(), 2u);
  const size_t initial_upgraded_written_frames =
      upgraded_channel->GetWrittenFrames().size();
  EXPECT_EQ(initial_upgraded_written_frames, 1u);

  // A duplicate incoming connection for the same endpoint before
  // SAFE_TO_CLOSE_PRIOR_CHANNEL must be rejected without replacing the paused
  // channel or attempting to write LAST_WRITE_TO_PRIOR_CHANNEL on it.
  bool duplicate_closed = false;
  auto duplicate_channel = std::make_unique<FakeEndpointChannel>(
      Medium::WEB_RTC, std::string(kServiceIdA));
  duplicate_channel->set_on_close_callback(
      [&duplicate_closed]() { duplicate_closed = true; });
  duplicate_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          std::string(kEndpointId1), /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/false))));
  bwu_manager_->InvokeOnIncomingConnectionForTesting(
      &client_, std::make_unique<BwuHandler::IncomingSocketConnection>(
                    std::move(duplicate_channel)));
  FlushBwuManager();

  EXPECT_TRUE(duplicate_closed);
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(), upgraded_channel);
  EXPECT_TRUE(upgraded_channel->IsPaused());
  EXPECT_EQ(upgraded_channel->GetWrittenFrames().size(),
            initial_upgraded_written_frames);
  EXPECT_EQ(initial_channel->GetWrittenFrames().size(), 2u);

  // Completing SAFE_TO_CLOSE_PRIOR_CHANNEL resumes the channel and clears the
  // guard so a subsequent upgrade for the same endpoint can proceed.
  ExceptionOr<OfflineFrame> last_write =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write.ok());
  bwu_manager_->OnIncomingFrame(last_write.result(), std::string(kEndpointId1),
                                &client_, Medium::WEB_RTC);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> safe_to_close =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close.ok());
  bwu_manager_->OnIncomingFrame(safe_to_close.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::WEB_RTC);
  FlushBwuManager();
  EXPECT_FALSE(upgraded_channel->IsPaused());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_LAN);
  FlushBwuManager();
  FakeEndpointChannel* second_upgraded_channel =
      fake_wifi_lan_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0, bwu_manager_.get());
  FlushBwuManager();
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(),
            second_upgraded_channel);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       OnIncomingConnection_DisconnectMidProtocol_ClearsDuplicateGuard) {
  ReinitBwuManager(BooleanMediumSelector{.web_rtc = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  FakeEndpointChannel* first_upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0, bwu_manager_.get());
  FlushBwuManager();
  EXPECT_TRUE(first_upgraded_channel->IsPaused());

  auto barrier = std::make_shared<absl::Notification>();
  bwu_manager_->OnEndpointDisconnect(&client_, std::string(kServiceIdA),
                                     std::string(kEndpointId1), barrier,
                                     DisconnectionReason::LOCAL_DISCONNECTION);
  FlushBwuManager();
  barrier->WaitForNotification();
  client_.OnDisconnected(std::string(kEndpointId1), /*notify=*/false);
  UnRegisterChannelForEndpoint(kEndpointId1);

  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  FakeEndpointChannel* second_upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/1, bwu_manager_.get());
  FlushBwuManager();
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(),
            second_upgraded_channel);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

class BwuManagerTestParam : public BwuManagerTest,
                            public ::testing::WithParamInterface<bool> {
 protected:
  BwuManagerTestParam() { SetSupportMultipleBwuMediums(GetParam()); }
};

TEST_P(BwuManagerTestParam, InitiateBwu_Success) {
  // Create the initial device-to-device Bluetooth connection.
  FakeEndpointChannel* initial_channel = CreateInitialEndpoint(
      &client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  // Initiate BWU, and send BANDWIDTH_UPGRADE_NEGOTIATION.UPGRADE_PATH_AVAILABLE
  // to the Responder over the initial Bluetooth channel.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();

  // The appropriate upgrade medium handler is informed of the BWU initiation.
  ASSERT_EQ(1u, fake_web_rtc_bwu_handler_->handle_initialize_calls().size());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_EQ(WrapInitiatorUpgradeServiceId(kServiceIdA),
            fake_web_rtc_bwu_handler_->handle_initialize_calls()[0].service_id);
  EXPECT_EQ(
      kEndpointId1,
      fake_web_rtc_bwu_handler_->handle_initialize_calls()[0].endpoint_id);

  // Establish the incoming connection on the new medium. Verify that the
  // upgrade channel replaces the initial channel.
  std::shared_ptr<EndpointChannel> shared_initial_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  EXPECT_EQ(initial_channel, shared_initial_channel.get());
  FakeEndpointChannel* upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0u, bwu_manager_.get());
  FlushBwuManager();
  EXPECT_EQ(upgraded_channel, ecm_.GetChannelForEndpoint(kEndpointId1).get());

  // Confirm that upgrade channel is paused until initial channel is shut down.
  EXPECT_TRUE(upgraded_channel->IsPaused());
  EXPECT_FALSE(initial_channel->is_closed());

  // Receive BANDWIDTH_UPGRADE_NEGOTIATION.LAST_WRITE_TO_PRIOR_CHANNEL and then
  // BANDWIDTH_UPGRADE_NEGOTIATION.SAFE_TO_CLOSE_PRIOR_CHANNEL from the
  // Responder device to trigger the shutdown of the initial Bluetooth channel.
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  // Confirm that upgrade channel is resumed after initial channel is shut down.
  // Note: If we didn't grab the shared initial channel pointer above, this
  // channel would have already been destroyed.
  auto old_channel =
      dynamic_cast<FakeEndpointChannel*>(shared_initial_channel.get());
  EXPECT_FALSE(upgraded_channel->IsPaused());
  EXPECT_TRUE(old_channel->is_closed());
  EXPECT_EQ(location::nearby::proto::connections::DisconnectionReason::UPGRADED,
            old_channel->disconnection_reason());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_P(BwuManagerTestParam,
       InitiateBwu_Error_DontUpgradeIfAlreadyConenctedOverTheRequestedMedium) {
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, /*initial_medium=*/Medium::BLUETOOTH,
                       /*upgrade_medium=*/Medium::WEB_RTC);
  EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_initialize_calls().size());

  // Ignore request to upgrade to WebRTC if we're already connected.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_initialize_calls().size());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_P(BwuManagerTestParam,
       InitiateBwu_Error_DontUpgradeFromWIFI_LANToWIFI_HOTSPOT) {
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::WIFI_LAN);

  // Ignore request to upgrade to WebRTC if we're already connected.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_HOTSPOT);
  FlushBwuManager();
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_P(BwuManagerTestParam, InitiateBwu_Error_NoInitialMedium) {
  // Try to upgrade to a Medium without an initial Medium.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_HOTSPOT);
  FlushBwuManager();

  // Make sure none of the other medium handlers are called.
  EXPECT_TRUE(fake_web_rtc_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
}

TEST_P(BwuManagerTestParam, InitiateBwu_Error_UpgradeAlreadyInProgress) {
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();
  EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_initialize_calls().size());

  // Try to upgrade an endpoint that already has an ungrade in progress. Should
  // just early return with no action.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_LAN);
  FlushBwuManager();
  EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_initialize_calls().size());
  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_P(BwuManagerTestParam,
       InitiateBwu_Error_FailedToWriteUpgradePathAvailableFrame) {
  // Create the initial device-to-device Bluetooth connection.
  FakeEndpointChannel* initial_channel = CreateInitialEndpoint(
      &client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  // Make the initial endpoint channel fail when writing the
  // UPGRADE_PATH_AVAILABLE frame.
  initial_channel->set_write_output(Exception{Exception::kIo});

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();

  // After we notify the WebRTC handler, we try to write the
  // UPGRADE_PATH_AVAILABLE frame, but fail by just early returning.
  EXPECT_EQ(1u, fake_web_rtc_bwu_handler_->handle_initialize_calls().size());

  // However, we do not record an in-progress attempt. So, if we see an incoming
  // connection over WebRTC, we ignore it. In other words, the initial BLUETOOTH
  // channel is still used.
  EXPECT_EQ(initial_channel, ecm_.GetChannelForEndpoint(kEndpointId1).get());
  FakeEndpointChannel* upgraded_channel =
      fake_web_rtc_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0u, bwu_manager_.get());
  FlushBwuManager();
  EXPECT_NE(upgraded_channel, ecm_.GetChannelForEndpoint(kEndpointId1).get());
  EXPECT_EQ(initial_channel, ecm_.GetChannelForEndpoint(kEndpointId1).get());
  UnRegisterChannelForEndpoint(kEndpointId1);
}

INSTANTIATE_TEST_SUITE_P(BwuManagerTestParam, BwuManagerTestParam,
                         testing::Bool());

// Creates a BwuManager with `config` and a fake WebRTC handler, so that no
// real medium handlers are created.
std::unique_ptr<BwuManager> CreateBwuManagerWithConfig(
    Mediums& mediums, EndpointManager& em, EndpointChannelManager& ecm,
    const BwuManager::Config& config) {
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  handlers.emplace(Medium::WEB_RTC,
                   std::make_unique<FakeBwuHandler>(Medium::WEB_RTC));
  return std::make_unique<BwuManager>(mediums, em, ecm, std::move(handlers),
                                      config);
}

const std::vector<Medium>& AllAdvertisedMediums() {
  static const auto* const kMediums = new std::vector<Medium>{
      Medium::AWDL,        Medium::WIFI_LAN,     Medium::WIFI_AWARE_R4,
      Medium::WIFI_DIRECT, Medium::WIFI_HOTSPOT, Medium::WEB_RTC,
      Medium::BLUETOOTH,   Medium::BLE};
  return *kMediums;
}

TEST_F(BwuManagerBaseTest,
       StripOutDisallowedUpgradeMediums_WifiLanAndHotspotDisallowed_Removed) {
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  // `web_rtc` alone doesn't defeat `All(false)` (it is OR'ed with
  // `web_rtc_no_cellular`), which would make BwuManager replace this config
  // with flag defaults, so also allow `wifi_direct`.
  config.allow_upgrade_to.web_rtc = true;
  config.allow_upgrade_to.wifi_direct = true;
  config.allow_upgrade_to.wifi_lan = false;
  config.allow_upgrade_to.wifi_hotspot = false;
  auto bwu_manager = CreateBwuManagerWithConfig(mediums, em, ecm, config);

  EXPECT_THAT(
      bwu_manager->StripOutDisallowedUpgradeMediums(AllAdvertisedMediums()),
      testing::ElementsAre(Medium::AWDL, Medium::WIFI_AWARE_R4,
                           Medium::WIFI_DIRECT, Medium::WEB_RTC,
                           Medium::BLUETOOTH, Medium::BLE));
}

TEST_F(BwuManagerBaseTest,
       StripOutDisallowedUpgradeMediums_WifiLanAndHotspotAllowed_Kept) {
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.web_rtc = true;
  config.allow_upgrade_to.wifi_lan = true;
  config.allow_upgrade_to.wifi_hotspot = true;
  auto bwu_manager = CreateBwuManagerWithConfig(mediums, em, ecm, config);

  EXPECT_EQ(
      bwu_manager->StripOutDisallowedUpgradeMediums(AllAdvertisedMediums()),
      AllAdvertisedMediums());
}

TEST_F(BwuManagerBaseTest,
       StripOutDisallowedUpgradeMediums_DefaultConfig_FollowsFlagsDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiLanUpgrade,
      false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableWifiHotspotClient,
      false);
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  // An all-false config makes BwuManager fill in the defaults from flags.
  auto bwu_manager =
      CreateBwuManagerWithConfig(mediums, em, ecm, BwuManager::Config());

  EXPECT_THAT(bwu_manager->StripOutDisallowedUpgradeMediums(
                  {Medium::WIFI_LAN, Medium::WIFI_AWARE_R4,
                   Medium::WIFI_HOTSPOT, Medium::BLE}),
              testing::ElementsAre(Medium::WIFI_AWARE_R4, Medium::BLE));
}

TEST_F(BwuManagerBaseTest,
       StripOutDisallowedUpgradeMediums_DefaultConfig_FollowsFlagsEnabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiLanUpgrade,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableWifiHotspotClient,
      true);
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  auto bwu_manager =
      CreateBwuManagerWithConfig(mediums, em, ecm, BwuManager::Config());

  EXPECT_THAT(bwu_manager->StripOutDisallowedUpgradeMediums(
                  {Medium::WIFI_LAN, Medium::WIFI_AWARE_R4,
                   Medium::WIFI_HOTSPOT, Medium::BLE}),
              testing::ElementsAre(Medium::WIFI_LAN, Medium::WIFI_AWARE_R4,
                                   Medium::WIFI_HOTSPOT, Medium::BLE));
}

// Verifies that auto-selecting an upgrade medium (UNKNOWN_MEDIUM) on an Apple
// device strips out WIFI_DIRECT, retains WIFI_HOTSPOT when the remote peer
// supports hosting a hotspot, and sends an UPGRADE_PATH_REQUEST frame with the
// local medium role's wifi_hotspot_client capability set.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumAppleRoleSwitchSendsUpgradePathRequest) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed);

  // Call InitiateBwuForEndpoint without specifying a medium (UNKNOWN_MEDIUM).
  // ChooseBestUpgradeMedium should strip out WIFI_DIRECT on Apple, keep
  // WIFI_HOTSPOT via CanSwitchRoleForMedium, and send UPGRADE_PATH_REQUEST.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);
  EXPECT_TRUE(bwu_frame.upgrade_path_info()
                  .upgrade_path_request()
                  .medium_meta_data()
                  .medium_role()
                  .support_wifi_hotspot_client());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that on an Apple device when the remote peer is also STA-only and
// cannot host a Wi-Fi Hotspot, WIFI_DIRECT and WIFI_HOTSPOT are stripped out
// during initial auto-selection (UNKNOWN_MEDIUM) without starting an upgrade.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumAppleNoRoleSwitchStripsDirectAndHotspot) {
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_hotspot_host(false);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(channel_ptr->GetWrittenFrames().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that on an Apple device when WIFI_LAN upgrade fails and the remote
// peer cannot host a Wi-Fi Hotspot, TryNextBestUpgradeMediums strips out
// WIFI_HOTSPOT rather than attempting to start a local SoftAP.
TEST_F(BwuManagerTest,
       ProcessUpgradeFailureEventAppleNoRoleSwitchSkipsHotspotFallback) {
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_lan = true, .wifi_hotspot = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_hotspot_host(false);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(fake_wifi_lan_bwu_handler_->handle_initialize_calls().size(), 1u);

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo failure_info;
  failure_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(failure_info));
  ASSERT_TRUE(upgrade_failure.ok());
  bwu_manager_->OnIncomingFrame(upgrade_failure.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_lan_bwu_handler_->handle_revert_calls().size(), 1u);
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that auto-selecting an upgrade medium (UNKNOWN_MEDIUM) on Windows
// when no P2P connection is active selects WIFI_DIRECT and delegates Group
// Owner hosting to an Android peer via UPGRADE_PATH_REQUEST.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumWindowsAndroidRoleSwitchSendsRequest) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  ASSERT_FALSE(client_.IsUsingP2pMedium());

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  FakeEndpointChannel* channel_ptr = CreateConnectedEndpoint(
      kEndpointId1, remote_medium_role, allowed, OsInfo::ANDROID);

  // Auto-select medium (UNKNOWN_MEDIUM) on Windows -> Android with GO support.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);
  EXPECT_EQ(bwu_frame.upgrade_path_info().medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_DIRECT);
  EXPECT_FALSE(bwu_frame.upgrade_path_info()
                   .upgrade_path_request()
                   .medium_meta_data()
                   .medium_role()
                   .support_wifi_direct_group_owner());
  EXPECT_TRUE(bwu_frame.upgrade_path_info()
                  .upgrade_path_request()
                  .medium_meta_data()
                  .medium_role()
                  .support_wifi_direct_group_client());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that on Windows when an existing endpoint is already connected over
// WIFI_DIRECT (IsUsingP2pMedium is true), upgrading a second Android endpoint
// reuses the local Group Owner instead of switching roles to Group Client.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumWindowsAndroidSecondEndpointReusesLocalGo) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  client_.OnConnectionInitiated(
      std::string(kEndpointId2),
      {.remote_endpoint_info = ByteArray("existing p2p endpoint")},
      ConnectionOptions{.auto_upgrade_bandwidth = false}, {}, "");
  client_.OnConnectionAccepted(std::string(kEndpointId2));
  client_.OnBandwidthChanged(std::string(kEndpointId2), Medium::WIFI_DIRECT);
  ASSERT_TRUE(client_.IsUsingP2pMedium());

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  FakeEndpointChannel* channel_ptr = CreateConnectedEndpoint(
      kEndpointId1, remote_medium_role, allowed, OsInfo::ANDROID);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            1u);
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  EXPECT_EQ(bwu_frame.upgrade_path_info().medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_DIRECT);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that on Android when a first endpoint is already connected over
// WIFI_HOTSPOT (IsUsingP2pMedium is true), auto-selecting an upgrade medium for
// a second endpoint retains WIFI_HOTSPOT and reuses the local SoftAP.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumAndroidSecondEndpointReusesHotspot) {
  SetSupportMultipleBwuMediums(false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId2, Medium::BLUETOOTH, Medium::WIFI_HOTSPOT);
  ASSERT_TRUE(client_.IsUsingP2pMedium());

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_hotspot_client(true);
  FakeEndpointChannel* channel_ptr = CreateConnectedEndpoint(
      kEndpointId1, remote_medium_role, allowed, OsInfo::ANDROID);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            2u);
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  EXPECT_EQ(
      written_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);

  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

// Verifies that an Apple Advertiser (incoming connection) accepts and processes
// an incoming WIFI_HOTSPOT UPGRADE_PATH_AVAILABLE frame after initiating a
// role switch via UPGRADE_PATH_REQUEST when dynamic role switching is enabled
// and the remote peer hosts the hotspot.
TEST_F(BwuManagerTest,
       ProcessBwuPathAvailableEventAppleAdvertiserWithRoleSwitchSucceeds) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* channel_ptr = CreateConnectedEndpoint(
      kEndpointId1, remote_medium_role, allowed,
      /*remote_os_type=*/std::nullopt,
      /*is_incoming_connection=*/true);
  ASSERT_TRUE(client_.IsConnectedToEndpoint(std::string(kEndpointId1)));

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> request_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(request_frame.ok());
  EXPECT_EQ(
      request_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);

  ExceptionOr<OfflineFrame> hotspot_path_available_frame =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  ASSERT_TRUE(hotspot_path_available_frame.ok());
  OfflineFrame frame = hotspot_path_available_frame.result();
  frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->create_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when an Apple Advertiser accepts an incoming WIFI_HOTSPOT
// UPGRADE_PATH_AVAILABLE frame via role switch but
// CreateUpgradedEndpointChannel cannot be invoked because the WIFI_HOTSPOT
// handler is unavailable, BwuManager sends an UPGRADE_FAILURE frame and keeps
// the base BLUETOOTH channel open.
TEST_F(BwuManagerTest,
       ProcessBwuPathAvailableAppleAdvertiserFailSendsUpgradeFail) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  // Initialize BwuManager with WIFI_AWARE_R4 but without a WIFI_HOTSPOT handler
  // so InitiateBwuForEndpoint sends UPGRADE_PATH_REQUEST and
  // ProcessBwuPathAvailableEventInternal fails on WIFI_HOTSPOT before
  // CreateUpgradedEndpointChannel.
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);
  remote_medium_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* channel_ptr = CreateConnectedEndpoint(
      kEndpointId1, remote_medium_role,
      BooleanMediumSelector{.wifi_hotspot = true, .wifi_aware_r4 = true},
      OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> request_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(request_frame.ok());
  EXPECT_EQ(
      request_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);

  ExceptionOr<OfflineFrame> hotspot_path_available_frame =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  ASSERT_TRUE(hotspot_path_available_frame.ok());
  OfflineFrame frame = hotspot_path_available_frame.result();
  frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_FALSE(channel_ptr->is_closed());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 2u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[1]);
  ASSERT_TRUE(written_frame.ok());
  EXPECT_EQ(
      written_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_FAILURE);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest prioritizes WIFI_DIRECT ahead of
// WIFI_HOTSPOT when the requesting peer lists WIFI_HOTSPOT before WIFI_DIRECT
// and supports both client roles.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestPrioritizesWifiDirectOverWifiHotspot) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_hotspot = true, .wifi_direct = true});

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_HOTSPOT, Medium::WIFI_DIRECT},
      remote_medium_role, /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest preserves the canonical medium
// priority order (WIFI_AWARE_R4 ahead of WIFI_DIRECT) when the requesting peer
// supports both subscriber/client roles.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestPrioritizesWifiAwareR4OverWifiDirect) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_direct = true, .wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_subscriber(true);
  remote_medium_role.set_support_wifi_direct_group_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_AWARE_R4, {Medium::WIFI_AWARE_R4, Medium::WIFI_DIRECT},
      remote_medium_role, /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest fails the upgrade via
// ProcessUpgradeFailureEvent without initiating an unrequested medium when
// CanHost is true for one medium (WIFI_DIRECT) but request.mediums() only
// requests an unavailable medium (WIFI_HOTSPOT).
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestRequestedMediumUnavailableFailsUpgrade) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_direct = true});

  client_.SetLocalOsType(OsInfo::ANDROID);
  FakeEndpointChannel* channel = CreateInitialEndpoint(
      &client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  // CanHost is true because WIFI_DIRECT GO is available locally and
  // remote_medium_role supports wifi_direct_group_client, but the peer's
  // request.mediums() only lists WIFI_HOTSPOT (which has no handler).
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_HOTSPOT, {Medium::WIFI_HOTSPOT}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(channel->GetWrittenFrames().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest falls back to hosting WIFI_HOTSPOT
// instead of failing the upgrade when the peer requests [WIFI_DIRECT,
// WIFI_HOTSPOT] and supports both client roles, but local WIFI_DIRECT Group
// Owner is unavailable.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestFallsBackToHotspotWhenWifiDirectGoUnavailable) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiDirect,
      false);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_hotspot = true, .wifi_direct = true});
  ASSERT_FALSE(mediums_->GetWifiDirect().IsGOAvailable());
  ASSERT_TRUE(mediums_->GetWifiHotspot().IsAPAvailable());

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_DIRECT, Medium::WIFI_HOTSPOT},
      remote_medium_role, /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when InitiateBwuForEndpoint delegates an initial WIFI_DIRECT
// upgrade via UPGRADE_PATH_REQUEST, the endpoint BWU medium remains unset so a
// subsequent UPGRADE_PATH_AVAILABLE frame for a fallback medium (WIFI_HOTSPOT)
// chosen by the remote host succeeds.
TEST_F(BwuManagerTest,
       InitiateBwuRoleSwitchRequestAcceptsFallbackMediumFromRemoteHost) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  remote_medium_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  // Initial auto-selection picks WIFI_DIRECT and sends UPGRADE_PATH_REQUEST.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> request_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(request_frame.ok());
  EXPECT_EQ(
      request_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);

  // Remote host falls back to WIFI_HOTSPOT and replies with
  // UPGRADE_PATH_AVAILABLE for WIFI_HOTSPOT.
  ExceptionOr<OfflineFrame> hotspot_path_available_frame =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  ASSERT_TRUE(hotspot_path_available_frame.ok());
  OfflineFrame available_frame = hotspot_path_available_frame.result();
  available_frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(available_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->create_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that auto-selecting an upgrade medium (UNKNOWN_MEDIUM) on an Apple
// advertiser against an Android peer that supports Wi-Fi Aware publishing
// delegates the upgrade via a single UPGRADE_PATH_REQUEST frame advertising
// local Wi-Fi Aware subscriber support.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumWifiAwareRoleSwitchSendsRequest) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_aware = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);
  remote_medium_role.set_support_wifi_aware_subscriber(false);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  // Auto-select medium (UNKNOWN_MEDIUM) on Apple advertiser -> Android peer.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(
      fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().empty());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);
  EXPECT_EQ(bwu_frame.upgrade_path_info().medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_AWARE_R4);
  EXPECT_TRUE(bwu_frame.upgrade_path_info()
                  .upgrade_path_request()
                  .medium_meta_data()
                  .medium_role()
                  .support_wifi_aware_subscriber());
  EXPECT_FALSE(bwu_frame.upgrade_path_info()
                   .upgrade_path_request()
                   .medium_meta_data()
                   .medium_role()
                   .support_wifi_aware_publisher());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when local Wi-Fi Aware is unavailable (e.g. kEnableWifiAware is
// disabled or on macOS), StripOutUnavailableMediums strips out WIFI_AWARE_R4
// during auto-selection even if CanSwitchRoleForMedium would be true.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumWifiAwareUnavailableSkipsRequest) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      false);
  const BooleanMediumSelector allowed{.wifi_aware = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(
      fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(channel_ptr->GetWrittenFrames().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest on an Android device with Wi-Fi Aware
// available satisfies CanHost for WIFI_AWARE_R4 and initiates publishing when
// the requesting peer advertises support_wifi_aware_subscriber.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestSelectsWifiAwareR4WhenSupported) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_subscriber(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_AWARE_R4, {Medium::WIFI_AWARE_R4}, remote_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest filters out non-role-switched mediums
// (WIFI_LAN) and unsupported role-switch mediums (WIFI_DIRECT) via CanHost so
// they do not preempt hosting WIFI_HOTSPOT.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestFiltersNonRoleSwitchMediumsAndSelectsHotspot) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{
      .wifi_lan = true, .wifi_hotspot = true, .wifi_direct = true});

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(false);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_HOTSPOT,
      {Medium::WIFI_LAN, Medium::WIFI_DIRECT, Medium::WIFI_HOTSPOT},
      remote_medium_role, /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(fake_wifi_lan_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest on Windows hosts WIFI_DIRECT when the
// Android peer already delegated the host role via UPGRADE_PATH_REQUEST, even
// if the Android peer's initial ConnectionInfo also advertised Group Owner
// support.
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestWindowsHostsWhenAndroidPeerSupportsGo) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  MediumRole initial_remote_medium_role;
  initial_remote_medium_role.set_support_wifi_direct_group_owner(true);
  initial_remote_medium_role.set_support_wifi_direct_group_client(true);
  FakeEndpointChannel* channel_ptr = CreateConnectedEndpoint(
      kEndpointId1, initial_remote_medium_role, allowed, OsInfo::ANDROID);

  MediumRole request_medium_role;
  request_medium_role.set_support_wifi_direct_group_owner(true);
  request_medium_role.set_support_wifi_direct_group_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_DIRECT}, request_medium_role,
      /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  EXPECT_EQ(
      written_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that ProcessUpgradePathRequest selects and initializes WIFI_DIRECT
// even when the endpoint already completed an earlier bandwidth upgrade to
// WIFI_LAN (so GetBwuMediumForEndpoint is WIFI_LAN rather than UNKNOWN_MEDIUM).
TEST_F(BwuManagerTest,
       ProcessUpgradePathRequestUpgradesFromActiveWifiLanToWifiDirect) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_lan = true, .wifi_direct = true});

  client_.SetLocalOsType(OsInfo::ANDROID);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);
  FullyUpgradeEndpoint(kEndpointId1, Medium::BLUETOOTH, Medium::WIFI_LAN);
  ASSERT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  std::string bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_LAN, Medium::WIFI_DIRECT},
      remote_medium_role, /*supports_5_ghz=*/true);
  OfflineFrame frame;
  ASSERT_TRUE(frame.ParseFromString(bytes));

  bwu_manager_->OnIncomingFrame(frame, std::string(kEndpointId1), &client_,
                                Medium::WIFI_LAN);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when an Apple device connects to an Android device that can
// publish Wi-Fi Aware R4, ChooseBestUpgradeMedium correctly selects
// WIFI_AWARE_R4 and NeedToSwitchRole delegates hosting to the peer via
// UPGRADE_PATH_REQUEST.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumAppleAwareR4AndroidPeerSwitchesRole) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role,
                              BooleanMediumSelector{.wifi_aware_r4 = true},
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(
      fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().empty());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);
  EXPECT_EQ(bwu_frame.upgrade_path_info().medium(), Medium::WIFI_AWARE_R4);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that on an Apple device when the remote peer is also Apple,
// ChooseBestUpgradeMedium selects WIFI_AWARE_R4 and hosts locally instead of
// stripping it out.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectMediumAppleAwareR4ApplePeerHostsLocally) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(false);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role,
                              BooleanMediumSelector{.wifi_aware_r4 = true},
                              OsInfo::APPLE, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().size(),
            1u);
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  EXPECT_EQ(bwu_frame.upgrade_path_info().medium(), Medium::WIFI_AWARE_R4);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that on an Apple advertiser when the remote peer is Android and
// cannot publish Wi-Fi Aware R4, StripOutUnavailableMediums strips out
// WIFI_AWARE_R4 because Apple cannot publish to Android subscribers.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectAppleAwareR4AndroidWithoutPublisherStripsOut) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_aware_publisher(false);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role,
                              BooleanMediumSelector{.wifi_aware_r4 = true},
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(
      fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(channel_ptr->GetWrittenFrames().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Regression test for b/573491029. During a group share, the Android sender
// may write its ConnectionRequestFrame to the Apple receiver while it is
// hosting a Wi-Fi Direct group for another receiver's Instant Connection. It
// then advertises only the Wi-Fi Direct GO role and clears its Wi-Fi Aware
// bits. That role is a stale snapshot, so the Apple advertiser should still
// delegate hosting via UPGRADE_PATH_REQUEST and let the peer re-validate.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectAppleAwareR4AndroidTransientWfdGoRoleSwitchesRole) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);

  // Matches PcpManager#getMediumRole() while hosting a Wi-Fi Direct group:
  // direct(true,false), hotspot(false,false), aware(false,false).
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role,
                              BooleanMediumSelector{.wifi_aware_r4 = true},
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(
      fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().empty());
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  const auto& bwu_frame =
      written_frame.result().v1().bandwidth_upgrade_negotiation();
  EXPECT_EQ(bwu_frame.event_type(),
            BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);
  EXPECT_EQ(bwu_frame.upgrade_path_info().medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_AWARE_R4);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// A transient hosting role only counts as "may publish" when the peer still
// lists Wi-Fi Aware as a shared upgrade medium.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectAppleAwareR4AndroidTransientRoleWithoutAwareNoOp) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role,
                              BooleanMediumSelector{.wifi_direct = true},
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_AWARE_R4);
  FlushBwuManager();

  // No role switch: falls back to hosting locally (pre-existing behavior).
  EXPECT_EQ(fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().size(),
            1u);
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(channel_ptr->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  EXPECT_EQ(
      written_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// A peer that advertises client roles but no Wi-Fi Aware role is not in a
// transient hosting state, so WIFI_AWARE_R4 is still stripped out.
TEST_F(BwuManagerTest,
       InitiateBwuAutoSelectAppleAwareR4AndroidNonTransientRoleStripsOut) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(BooleanMediumSelector{.wifi_aware_r4 = true});

  client_.SetLocalOsType(OsInfo::APPLE);

  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  remote_medium_role.set_support_wifi_direct_group_client(true);
  FakeEndpointChannel* channel_ptr =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role,
                              BooleanMediumSelector{.wifi_aware_r4 = true},
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(
      fake_wifi_aware_r4_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_TRUE(channel_ptr->GetWrittenFrames().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when TryNextBestUpgradeMediums attempts a fallback medium
// (WIFI_HOTSPOT) that early-returns in InitiateBwuForEndpoint because another
// endpoint is connected over WIFI_LAN, the endpoint's BWU medium remains unset
// so a subsequent incoming WIFI_LAN UPGRADE_PATH_AVAILABLE frame succeeds.
TEST_F(BwuManagerTest,
       TryNextBestUpgradeMediumsEarlyReturnPreservesUnsetBwuMedium) {
  SetSupportMultipleBwuMediums(true);
  const BooleanMediumSelector allowed{.wifi_lan = true, .wifi_hotspot = true};
  ReinitBwuManager(allowed);

  // Connect kEndpointId2 over WIFI_LAN so isWifiLanConnected() is true.
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::WIFI_LAN);
  ASSERT_TRUE(ecm_.isWifiLanConnected());

  MediumRole remote_medium_role;
  CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(fake_wifi_lan_bwu_handler_->handle_initialize_calls().size(), 1u);

  // Simulate WIFI_LAN failure on kEndpointId1; TryNextBestUpgradeMediums picks
  // WIFI_HOTSPOT, which early-returns in "bwu-init" due to isWifiLanConnected.
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo failure_info;
  failure_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(failure_info));
  ASSERT_TRUE(upgrade_failure.ok());
  bwu_manager_->OnIncomingFrame(upgrade_failure.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Because GetBwuMediumForEndpoint(kEndpointId1) was not prematurely set to
  // WIFI_HOTSPOT before the early return, an incoming WIFI_LAN path available
  // frame is accepted.
  ServiceAddress service_address{
      .address = {'A', 'B', 'C', 'D'},
      .port = 1234,
  };
  ExceptionOr<OfflineFrame> wlan_available =
      parser::FromBytes(parser::ForBwuWifiLanPathAvailable({service_address}));
  ASSERT_TRUE(wlan_available.ok());
  OfflineFrame available_frame = wlan_available.result();
  available_frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(available_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_lan_bwu_handler_->create_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

// Verifies that when a Windows Advertiser delegates BWU hosting via
// UPGRADE_PATH_REQUEST for WIFI_DIRECT, fails the WIFI_DIRECT connection
// attempt (sending UPGRADE_FAILURE), and then receives UPGRADE_PATH_AVAILABLE
// for WIFI_HOTSPOT from the remote Android host, it accepts the fallback
// hotspot upgrade and clears the role-switch delegation once the upgrade
// completes.
TEST_F(BwuManagerTest,
       WindowsAdvertiserRoleSwitchWifiDirectFailureAcceptsHotspotFallback) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  remote_medium_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* bt_channel =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);
  std::shared_ptr<EndpointChannel> shared_bt_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);

  // Verify analytics record OUTGOING attempts with is_role_switched=true (and
  // never a bogus INCOMING attempt when delegating via UPGRADE_PATH_REQUEST)
  // so role-switched Android->Windows Hotspot upgrades are distinguishable in
  // Clearcut metrics from normal Windows AP Hotspot upgrades (INCOMING +
  // is_role_switched=false) and Windows->Android Hotspot upgrades (OUTGOING +
  // is_role_switched=false).
  EXPECT_CALL(*mock_analytics_recorder_,
              OnBandwidthUpgradeStarted(::testing::_, ::testing::_,
                                        ::testing::_,
                                        ConnectionAttemptDirection::INCOMING,
                                        ::testing::_, ::testing::_))
      .Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeStarted(
            std::string(kEndpointId1), Medium::BLUETOOTH, Medium::WIFI_DIRECT,
            ConnectionAttemptDirection::OUTGOING, ::testing::_,
            /*is_role_switched=*/true));
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeError(
            std::string(kEndpointId1), BandwidthUpgradeResult::RESULT_IO_ERROR,
            BandwidthUpgradeErrorStage::CLIENT_INTRODUCTION,
            OperationResultCode::
                NEARBY_GENERIC_READ_CLIENT_INTRODUCTION_ACK_FRAME_TYPE_ERROR));
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeStarted(
            std::string(kEndpointId1), Medium::BLUETOOTH, Medium::WIFI_HOTSPOT,
            ConnectionAttemptDirection::OUTGOING, ::testing::_,
            /*is_role_switched=*/true));
    EXPECT_CALL(*mock_analytics_recorder_,
                OnBandwidthUpgradeSuccess(std::string(kEndpointId1)));
  }

  // 1. Windows Advertiser initiates BWU, switching role via
  // UPGRADE_PATH_REQUEST.
  EXPECT_TRUE(client_.IsIncomingConnection(std::string(kEndpointId1)));
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(bt_channel->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> request_frame =
      parser::FromBytes(bt_channel->GetWrittenFrames()[0]);
  ASSERT_TRUE(request_frame.ok());
  EXPECT_EQ(
      request_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);

  // 2. Remote Android host responds with UPGRADE_PATH_AVAILABLE(WIFI_DIRECT).
  // Keep supports_client_introduction_ack enabled on the empty
  // FakeEndpointChannel so ProcessBwuPathAvailableEventInternal fails and
  // triggers RunUpgradeFailedProtocol.
  ExceptionOr<OfflineFrame> direct_available =
      parser::FromBytes(parser::ForBwuWifiDirectPathAvailable(
          /*ssid=*/"", /*password=*/"", /*port=*/33953, /*frequency=*/5240,
          /*supports_disabling_encryption=*/false, /*gateway=*/"192.168.49.1",
          /*device_name=*/"Android_OEhA", /*pin=*/"79123456"));
  ASSERT_TRUE(direct_available.ok());

  bwu_manager_->OnIncomingFrame(direct_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->create_calls().size(), 1u);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(bt_channel->GetWrittenFrames().size(), 2u);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(bt_channel->GetWrittenFrames()[1]);
  ASSERT_TRUE(failure_frame.ok());
  EXPECT_EQ(
      failure_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_FAILURE);
  EXPECT_EQ(failure_frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_DIRECT);

  // 3. Remote Android host falls back to WIFI_HOTSPOT and sends
  // UPGRADE_PATH_AVAILABLE(WIFI_HOTSPOT). Windows Advertiser accepts it.
  ExceptionOr<OfflineFrame> hotspot_available =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  ASSERT_TRUE(hotspot_available.ok());
  OfflineFrame hotspot_frame = hotspot_available.result();
  hotspot_frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(hotspot_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->create_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_NE(ecm_.GetChannelForEndpoint(kEndpointId1), nullptr);
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1)->GetMedium(),
            Medium::WIFI_HOTSPOT);

  // 4. Complete the upgrade handshake; role-switch delegation should be cleared
  // so subsequent unsolicited WIFI_HOTSPOT frames are ignored by Advertiser.
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close_frame.ok());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);

  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(shared_bt_channel->IsClosed());

  bwu_manager_->OnIncomingFrame(hotspot_frame, std::string(kEndpointId1),
                                &client_, Medium::WIFI_HOTSPOT);
  FlushBwuManager();
  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->create_calls().size(), 1u);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that an unsolicited UPGRADE_PATH_AVAILABLE(WIFI_HOTSPOT) frame is
// still ignored by a Windows Advertiser when dynamic role switching is enabled
// and the peer supports hosting a hotspot, if the Windows Advertiser never sent
// an UPGRADE_PATH_REQUEST.
TEST_F(BwuManagerTest,
       ProcessBwuPathAvailableWindowsAdvertiserWithoutRequestIgnored) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  remote_medium_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* bt_channel =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);

  ExceptionOr<OfflineFrame> hotspot_available =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  ASSERT_TRUE(hotspot_available.ok());
  OfflineFrame hotspot_frame = hotspot_available.result();
  hotspot_frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(hotspot_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(fake_wifi_hotspot_bwu_handler_->create_calls().empty());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(bt_channel->GetWrittenFrames().empty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that a Windows->Android transfer (Windows as Discoverer,
// is_incoming_connection=false) upgrading to WIFI_HOTSPOT records an OUTGOING
// bandwidth upgrade attempt with is_role_switched=false.
TEST_F(BwuManagerTest,
       WindowsDiscovererHotspotUpgradeRecordsOutgoingAnalytics) {
  SetSupportMultipleBwuMediums(true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_hotspot_host(true);
  CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                          OsInfo::ANDROID, /*is_incoming_connection=*/false);
  EXPECT_FALSE(client_.IsIncomingConnection(std::string(kEndpointId1)));

  EXPECT_CALL(*mock_analytics_recorder_,
              OnBandwidthUpgradeStarted(::testing::_, ::testing::_,
                                        ::testing::_,
                                        ConnectionAttemptDirection::INCOMING,
                                        ::testing::_, ::testing::_))
      .Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeStarted(
            std::string(kEndpointId1), Medium::BLUETOOTH, Medium::WIFI_HOTSPOT,
            ConnectionAttemptDirection::OUTGOING, ::testing::_,
            /*is_role_switched=*/false));
    EXPECT_CALL(*mock_analytics_recorder_,
                OnBandwidthUpgradeSuccess(std::string(kEndpointId1)));
  }

  ExceptionOr<OfflineFrame> hotspot_available =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/true));
  ASSERT_TRUE(hotspot_available.ok());
  OfflineFrame hotspot_frame = hotspot_available.result();
  hotspot_frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(hotspot_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  ASSERT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close_frame.ok());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when an Android Discoverer receives UPGRADE_PATH_REQUEST, hosts
// WIFI_DIRECT first, and then falls back to hosting WIFI_HOTSPOT after
// receiving UPGRADE_FAILURE(WIFI_DIRECT), both the initial WIFI_DIRECT attempt
// and the fallback WIFI_HOTSPOT attempt record INCOMING with
// is_role_switched=true.
TEST_F(BwuManagerTest,
       AndroidDiscovererRoleSwitchFallbackToHotspotPreservesRoleSwitchedState) {
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::ANDROID);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_client(true);
  remote_medium_role.set_support_wifi_hotspot_client(true);
  CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                          OsInfo::WINDOWS, /*is_incoming_connection=*/false);

  {
    ::testing::InSequence seq;
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeStarted(
            std::string(kEndpointId1), Medium::BLUETOOTH, Medium::WIFI_DIRECT,
            ConnectionAttemptDirection::INCOMING, ::testing::_,
            /*is_role_switched=*/true));
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeError(
            std::string(kEndpointId1),
            BandwidthUpgradeResult::REMOTE_CONNECTION_ERROR,
            BandwidthUpgradeErrorStage::NETWORK_AVAILABLE,
            OperationResultCode::NEARBY_GENERIC_REMOTE_UPGRADE_FAILURE));
    EXPECT_CALL(
        *mock_analytics_recorder_,
        OnBandwidthUpgradeStarted(
            std::string(kEndpointId1), Medium::BLUETOOTH, Medium::WIFI_HOTSPOT,
            ConnectionAttemptDirection::INCOMING, ::testing::_,
            /*is_role_switched=*/true));
  }

  std::string request_bytes = parser::ForBwuPathRequest(
      Medium::WIFI_DIRECT, {Medium::WIFI_DIRECT, Medium::WIFI_HOTSPOT},
      remote_medium_role, /*supports_5_ghz=*/true);
  OfflineFrame request_frame;
  ASSERT_TRUE(request_frame.ParseFromString(request_bytes));
  bwu_manager_->OnIncomingFrame(request_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_EQ(fake_wifi_direct_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo failure_info;
  failure_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_DIRECT);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(failure_info));
  ASSERT_TRUE(upgrade_failure.ok());
  bwu_manager_->OnIncomingFrame(upgrade_failure.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  UnRegisterChannelForEndpoint(kEndpointId1);
}

// Verifies that when kEnableWifiDirect is on and kEnableDynamicRoleSwitch is
// off on Windows (where WFD Group Owner is unavailable), an incoming connection
// (Advertiser) strips out WIFI_DIRECT and upgrades to WIFI_HOTSPOT as AP, while
// an outgoing connection (Discoverer) upgrades to WIFI_DIRECT as GC.
TEST_F(BwuManagerTest,
       WindowsWifiDirectOnDynamicRoleSwitchOffIncomingHotspotOutgoingWfd) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  SetSupportMultipleBwuMediums(true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiDirect,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      false);
  const BooleanMediumSelector allowed{.wifi_hotspot = true,
                                      .wifi_direct = true};
  ReinitBwuManager(allowed);

  client_.SetLocalOsType(OsInfo::WINDOWS);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);
  remote_medium_role.set_support_wifi_hotspot_host(true);
  remote_medium_role.set_support_wifi_hotspot_client(true);

  // 1. Incoming connection (Windows Advertiser): cannot host WFD GO and cannot
  // switch role, so it upgrades to WIFI_HOTSPOT.
  FakeEndpointChannel* incoming_bt_channel =
      CreateConnectedEndpoint(kEndpointId1, remote_medium_role, allowed,
                              OsInfo::ANDROID, /*is_incoming_connection=*/true);
  EXPECT_CALL(
      *mock_analytics_recorder_,
      OnBandwidthUpgradeStarted(
          std::string(kEndpointId1), Medium::BLUETOOTH, Medium::WIFI_HOTSPOT,
          ConnectionAttemptDirection::INCOMING, ::testing::_,
          /*is_role_switched=*/false));
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();

  EXPECT_TRUE(fake_wifi_direct_bwu_handler_->handle_initialize_calls().empty());
  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(incoming_bt_channel->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> written_frame =
      parser::FromBytes(incoming_bt_channel->GetWrittenFrames()[0]);
  ASSERT_TRUE(written_frame.ok());
  EXPECT_EQ(
      written_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  EXPECT_EQ(written_frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_HOTSPOT);

  // 2. Outgoing connection (Windows Discoverer): accepts UPGRADE_PATH_AVAILABLE
  // for WIFI_DIRECT from the remote Advertiser and upgrades to WIFI_DIRECT.
  CreateConnectedEndpoint(kEndpointId2, remote_medium_role, allowed,
                          OsInfo::ANDROID, /*is_incoming_connection=*/false);
  EXPECT_CALL(
      *mock_analytics_recorder_,
      OnBandwidthUpgradeStarted(
          std::string(kEndpointId2), Medium::BLUETOOTH, Medium::WIFI_DIRECT,
          ConnectionAttemptDirection::OUTGOING, ::testing::_,
          /*is_role_switched=*/false));
  ExceptionOr<OfflineFrame> direct_available =
      parser::FromBytes(parser::ForBwuWifiDirectPathAvailable(
          /*ssid=*/"", /*password=*/"", /*port=*/33953, /*frequency=*/5240,
          /*supports_disabling_encryption=*/true, /*gateway=*/"192.168.49.1",
          /*device_name=*/"Android_OEhA", /*pin=*/"79123456"));
  ASSERT_TRUE(direct_available.ok());
  OfflineFrame direct_frame = direct_available.result();
  direct_frame.mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager_->OnIncomingFrame(direct_frame, std::string(kEndpointId2),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_direct_bwu_handler_->create_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId2)));
  ASSERT_NE(ecm_.GetChannelForEndpoint(kEndpointId2), nullptr);
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId2)->GetMedium(),
            Medium::WIFI_DIRECT);

  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

class BwuManagerIncomingEncryptionPolicyTest
    : public BwuManagerTest,
      public ::testing::WithParamInterface<Strategy> {};

TEST_P(BwuManagerIncomingEncryptionPolicyTest,
       OnIncomingConnection_EnforcesStrategyEncryptionPolicy) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnforceBwuIncomingEncryptionPolicy,
      true);
  Strategy strategy = GetParam();
  client_.StartedAdvertising(std::string(kServiceIdA), strategy, {},
                             /*mediums=*/{},
                             /*operation_result_with_medium=*/{},
                             AdvertisingOptions{{.strategy = strategy}});
  auto initial_channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId1),
                                  std::move(initial_channel));
  ASSERT_TRUE(ecm_.EncryptChannelForEndpoint(
      std::string(kEndpointId1),
      EndpointChannel::EncryptionContext::FromSavedSession(
          "\x01" + std::string(72, 'A'))));

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_HOTSPOT);
  FlushBwuManager();
  ASSERT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);

  const auto& init_call =
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().back();
  auto upgraded_channel = std::make_unique<FakeEndpointChannel>(
      Medium::WIFI_HOTSPOT, *init_call.service_id);
  FakeEndpointChannel* upgraded_channel_raw = upgraded_channel.get();
  upgraded_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          *init_call.endpoint_id, /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/true))));
  auto connection = std::make_unique<BwuHandler::IncomingSocketConnection>(
      std::move(upgraded_channel));

  bwu_manager_->InvokeOnIncomingConnectionForTesting(&client_,
                                                     std::move(connection));
  FlushBwuManager();

  bool expected_encrypted = strategy.RequiresEncryption();
  EXPECT_EQ(upgraded_channel_raw->IsEncrypted(), expected_encrypted);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

INSTANTIATE_TEST_SUITE_P(BwuManagerIncomingEncryptionPolicyTests,
                         BwuManagerIncomingEncryptionPolicyTest,
                         ::testing::Values(Strategy::kP2pCluster,
                                           Strategy::kP2pStar,
                                           Strategy::kP2pPointToPoint));

TEST_F(BwuManagerTest,
       OnIncomingConnection_ClusterStrategy_FlagDisabledAllowsDowngrade) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnforceBwuIncomingEncryptionPolicy,
      false);
  client_.StartedAdvertising(
      std::string(kServiceIdA), Strategy::kP2pCluster, {}, /*mediums=*/{},
      /*operation_result_with_medium=*/{},
      AdvertisingOptions{{.strategy = Strategy::kP2pCluster}});
  auto initial_channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId1),
                                  std::move(initial_channel));
  ASSERT_TRUE(ecm_.EncryptChannelForEndpoint(
      std::string(kEndpointId1),
      EndpointChannel::EncryptionContext::FromSavedSession(
          "\x01" + std::string(72, 'A'))));

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_HOTSPOT);
  FlushBwuManager();
  ASSERT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);

  const auto& init_call =
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().back();
  auto upgraded_channel = std::make_unique<FakeEndpointChannel>(
      Medium::WIFI_HOTSPOT, *init_call.service_id);
  FakeEndpointChannel* upgraded_channel_raw = upgraded_channel.get();
  upgraded_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          *init_call.endpoint_id, /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/true))));
  auto connection = std::make_unique<BwuHandler::IncomingSocketConnection>(
      std::move(upgraded_channel));

  bwu_manager_->InvokeOnIncomingConnectionForTesting(&client_,
                                                     std::move(connection));
  FlushBwuManager();

  EXPECT_FALSE(upgraded_channel_raw->IsEncrypted());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       OnIncomingConnection_MismatchedStrategies_EnforcesEncryption) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnforceBwuIncomingEncryptionPolicy,
      true);
  client_.StartedAdvertising(
      std::string(kServiceIdA), Strategy::kP2pPointToPoint, {}, /*mediums=*/{},
      /*operation_result_with_medium=*/{},
      AdvertisingOptions{{.strategy = Strategy::kP2pPointToPoint}});
  client_.StartedDiscovery(
      std::string(kServiceIdA), Strategy::kP2pCluster, {}, /*mediums=*/{},
      /*operation_result_with_medium=*/{},
      DiscoveryOptions{{.strategy = Strategy::kP2pCluster}});
  auto initial_channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm_.RegisterChannelForEndpoint(&client_, std::string(kEndpointId1),
                                  std::move(initial_channel));
  ASSERT_TRUE(ecm_.EncryptChannelForEndpoint(
      std::string(kEndpointId1),
      EndpointChannel::EncryptionContext::FromSavedSession(
          "\x01" + std::string(72, 'A'))));

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_HOTSPOT);
  FlushBwuManager();
  ASSERT_EQ(fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size(),
            1u);

  const auto& init_call =
      fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().back();
  auto upgraded_channel = std::make_unique<FakeEndpointChannel>(
      Medium::WIFI_HOTSPOT, *init_call.service_id);
  FakeEndpointChannel* upgraded_channel_raw = upgraded_channel.get();
  upgraded_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          *init_call.endpoint_id, /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/true))));
  auto connection = std::make_unique<BwuHandler::IncomingSocketConnection>(
      std::move(upgraded_channel));

  bwu_manager_->InvokeOnIncomingConnectionForTesting(&client_,
                                                     std::move(connection));
  FlushBwuManager();

  EXPECT_TRUE(upgraded_channel_raw->IsEncrypted());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

class NotifyingFakeEndpointChannel : public FakeEndpointChannel {
 public:
  NotifyingFakeEndpointChannel(Medium medium, const std::string& service_id,
                               absl::Notification* write_notification)
      : FakeEndpointChannel(medium, service_id),
        write_notification_(write_notification) {}

  Exception Write(absl::string_view data) override {
    Exception result = FakeEndpointChannel::Write(data);
    if (write_notification_ != nullptr &&
        !write_notification_->HasBeenNotified()) {
      write_notification_->Notify();
    }
    return result;
  }

 private:
  absl::Notification* write_notification_;
};

struct UpgradeFailureRetryResult {
  bool parsed_upgrade_failure = false;
  bool upgrade_ongoing_after_failure = true;
  bool write_notified = false;
  int written_frames = 0;
};

UpgradeFailureRetryResult RunUpgradeFailureWithNoRemainingMediums(
    Medium current_medium, bool disconnect_before_retry = false) {
  MediumEnvironment::Instance().Stop();
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});

  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.bandwidth_upgrade_retry_delay = absl::Seconds(1);
  config.bandwidth_upgrade_retry_max_delay = absl::Seconds(2);
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  handlers.emplace(Medium::WIFI_LAN,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions connection_options;
  connection_options.auto_upgrade_bandwidth = false;
  connection_options.allowed.SetAll(false);
  connection_options.allowed.wifi_lan = true;
  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint")},
      connection_options, {}, "token");
  client.OnConnectionAccepted(std::string(kEndpointId1));

  absl::Notification write_notification;
  auto channel = std::make_unique<NotifyingFakeEndpointChannel>(
      current_medium, std::string(kServiceIdA), &write_notification);
  FakeEndpointChannel* channel_ptr = channel.get();
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel));

  UpgradeFailureRetryResult result;
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  if (!upgrade_failure.ok()) {
    ecm.UnregisterChannelForEndpoint(
        kEndpointId1, DisconnectionReason::LOCAL_DISCONNECTION,
        SafeDisconnectionResult::kSafeDisconnection);
    bwu_manager->Shutdown();
    return result;
  }
  result.parsed_upgrade_failure = true;

  bwu_manager->OnIncomingFrame(upgrade_failure.result(),
                               std::string(kEndpointId1), &client,
                               current_medium);
  // Flush serial_executor_ before advancing simulated clock.
  result.upgrade_ongoing_after_failure =
      bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1));
  if (disconnect_before_retry) {
    auto barrier = std::make_shared<absl::Notification>();
    bwu_manager->OnEndpointDisconnect(
        &client, std::string(kServiceIdA), std::string(kEndpointId1), barrier,
        DisconnectionReason::LOCAL_DISCONNECTION);
    barrier->WaitForNotification();
  }
  MediumEnvironment::Instance().FastForward(absl::Seconds(2));
  result.write_notified = write_notification.WaitForNotificationWithTimeout(
      absl::Milliseconds(200));
  bwu_manager->Shutdown();

  result.written_frames = channel_ptr->GetWrittenFrames().size();
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  return result;
}

TEST_F(BwuManagerBaseTest,
       UpgradeFailureWithNoRemainingMediums_SkipsRetryWhenCurrentMediumIsAwdl) {
  UpgradeFailureRetryResult result =
      RunUpgradeFailureWithNoRemainingMediums(Medium::AWDL);
  ASSERT_TRUE(result.parsed_upgrade_failure);
  EXPECT_FALSE(result.upgrade_ongoing_after_failure);
  EXPECT_FALSE(result.write_notified);
  EXPECT_EQ(result.written_frames, 0);
}

TEST_F(
    BwuManagerBaseTest,
    UpgradeFailureWithNoRemainingMediums_RetriesWhenCurrentMediumIsBluetooth) {
  UpgradeFailureRetryResult result =
      RunUpgradeFailureWithNoRemainingMediums(Medium::BLUETOOTH);
  ASSERT_TRUE(result.parsed_upgrade_failure);
  EXPECT_FALSE(result.upgrade_ongoing_after_failure);
  EXPECT_TRUE(result.write_notified);
  EXPECT_EQ(result.written_frames, 1);
}

TEST_F(
    BwuManagerBaseTest,
    UpgradeFailureWithNoRemainingMediums_CancelsPendingRetryOnDisconnect) {
  UpgradeFailureRetryResult result = RunUpgradeFailureWithNoRemainingMediums(
      Medium::BLUETOOTH, /*disconnect_before_retry=*/true);
  ASSERT_TRUE(result.parsed_upgrade_failure);
  EXPECT_FALSE(result.upgrade_ongoing_after_failure);
  EXPECT_FALSE(result.write_notified);
  EXPECT_EQ(result.written_frames, 0);
}

TEST_F(
    BwuManagerTest,
    OnIncomingConnectionClosesChannelWhenReadClientIntroductionFrameTimesOut) {
  ReinitBwuManager(BooleanMediumSelector{.web_rtc = true});
  FakeEndpointChannel* initial_channel = CreateInitialEndpoint(
      &client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WEB_RTC);
  FlushBwuManager();

  absl::Duration read_timeout = absl::ZeroDuration();
  bool channel_closed = false;
  auto upgraded_channel = std::make_unique<FakeEndpointChannel>(
      Medium::WEB_RTC, std::string(kServiceIdA));
  upgraded_channel->set_read_output(Exception::kTimeout);
  upgraded_channel->set_on_read_with_timeout_callback(
      [&read_timeout](absl::Duration timeout) { read_timeout = timeout; });
  upgraded_channel->set_on_close_callback(
      [&channel_closed]() { channel_closed = true; });

  bwu_manager_->InvokeOnIncomingConnectionForTesting(
      &client_, std::make_unique<BwuHandler::IncomingSocketConnection>(
                    std::move(upgraded_channel)));
  FlushBwuManager();

  EXPECT_EQ(read_timeout, absl::Seconds(5));
  EXPECT_TRUE(channel_closed);
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(), initial_channel);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(
    BwuManagerTest,
    ProcessBwuPathAvailableEventFailsUpgradeWhenReadClientIntroductionAckFrameTimesOut) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  FakeEndpointChannel* initial_channel = CreateInitialEndpoint(
      &client_, kServiceIdA, kEndpointId1, Medium::BLUETOOTH);

  absl::Duration read_timeout = absl::ZeroDuration();
  bool channel_closed = false;
  fake_wifi_lan_bwu_handler_->set_on_create_channel_callback(
      [&read_timeout, &channel_closed](FakeEndpointChannel* channel) {
        channel->set_read_output(Exception::kTimeout);
        channel->set_on_read_with_timeout_callback(
            [&read_timeout](absl::Duration timeout) {
              read_timeout = timeout;
            });
        channel->set_on_close_callback(
            [&channel_closed]() { channel_closed = true; });
      });

  ExceptionOr<OfflineFrame> path_available =
      parser::FromBytes(parser::ForBwuWifiLanPathAvailable(
          {ServiceAddress{.address = {'A', 'B', 'C', 'D'}, .port = 1234}}));
  ASSERT_TRUE(path_available.ok());
  path_available.result()
      .mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(true);

  bwu_manager_->OnIncomingFrame(path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(read_timeout, absl::Seconds(5));
  EXPECT_TRUE(channel_closed);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(), initial_channel);
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(initial_channel->GetWrittenFrames()[0]);
  ASSERT_TRUE(failure_frame.ok());
  EXPECT_EQ(
      failure_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_FAILURE);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

class CloseNotifyingFakeEndpointChannel : public FakeEndpointChannel {
 public:
  CloseNotifyingFakeEndpointChannel(Medium medium,
                                    const std::string& service_id,
                                    absl::Notification* close_notification)
      : FakeEndpointChannel(medium, service_id),
        close_notification_(close_notification) {}

  void SetAnalyticsRecorder(analytics::AnalyticsRecorder* analytics_recorder,
                            const std::string& endpoint_id) override {
    analytics_recorder_ = analytics_recorder;
    endpoint_id_ = endpoint_id;
  }

  void Close() override {
    FakeEndpointChannel::Close();
    NotifyClosed();
  }

  void Close(DisconnectionReason reason) override {
    FakeEndpointChannel::Close(reason);
    if (analytics_recorder_ != nullptr) {
      analytics_recorder_->OnConnectionClosed(
          endpoint_id_, GetMedium(), reason,
          SafeDisconnectionResult::kSafeDisconnection);
    }
    NotifyClosed();
  }

 private:
  void NotifyClosed() {
    absl::call_once(close_notified_once_,
                    [this]() { close_notification_->Notify(); });
  }

  absl::once_flag close_notified_once_;
  absl::Notification* close_notification_;
  analytics::AnalyticsRecorder* analytics_recorder_ = nullptr;
  std::string endpoint_id_;
};

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_CancelsRetryAlarmAndKeepsExecutorsAlive) {
  MediumEnvironment::Instance().Stop();
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});

  absl::Notification write_notification_b;
  auto client_a = std::make_unique<ClientProxy>();
  ClientProxy client_b;
  ClientProxy client_c;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.bandwidth_upgrade_retry_delay = absl::Seconds(1);
  config.bandwidth_upgrade_retry_max_delay = absl::Seconds(2);
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  handlers.emplace(Medium::WIFI_LAN,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions connection_options;
  connection_options.auto_upgrade_bandwidth = false;
  connection_options.allowed.SetAll(false);
  connection_options.allowed.wifi_lan = true;
  client_a->OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint a")},
      connection_options, {}, "token-a");
  client_a->OnConnectionAccepted(std::string(kEndpointId1));
  client_b.OnConnectionInitiated(
      std::string(kEndpointId2),
      {.remote_endpoint_info = ByteArray("remote endpoint b")},
      connection_options, {}, "token-b");
  client_b.OnConnectionAccepted(std::string(kEndpointId2));

  auto channel_a = std::make_shared<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 channel_a);

  auto channel_b = std::make_unique<NotifyingFakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdB), &write_notification_b);
  ecm.RegisterChannelForEndpoint(&client_b, std::string(kEndpointId2),
                                 std::move(channel_b));

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  ASSERT_TRUE(upgrade_failure.ok());

  // Schedule retry alarms for both clients.
  bwu_manager->OnIncomingFrame(upgrade_failure.result(),
                               std::string(kEndpointId1), client_a.get(),
                               Medium::BLUETOOTH);
  bwu_manager->OnIncomingFrame(upgrade_failure.result(),
                               std::string(kEndpointId2), &client_b,
                               Medium::BLUETOOTH);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  // Tear down client_a and immediately destroy it while client_b stays active.
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  const size_t writes_after_unregister = channel_a->GetWrittenFrames().size();
  bwu_manager->CancelUpgradesForClient(client_a.get());
  client_a.reset();

  // Advancing past the retry delay must NOT fire client_a's cancelled timer
  // (no UAF), and MUST still fire client_b's retry timer on the live executor.
  MediumEnvironment::Instance().FastForward(absl::Seconds(2));
  EXPECT_TRUE(
      write_notification_b.WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_EQ(channel_a->GetWrittenFrames().size(), writes_after_unregister);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  // Reusing a cancelled ClientProxy after ClientProxy::Reset() must succeed
  // (verifying Pass 2 erased client_b's client_id from cancelled_client_ids_).
  ecm.UnregisterChannelForEndpoint(kEndpointId2,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(&client_b);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  client_b.Reset();
  client_b.OnConnectionInitiated(
      std::string(kEndpointId4),
      {.remote_endpoint_info = ByteArray("remote endpoint b reused")},
      connection_options, {}, "token-b-reused");
  client_b.OnConnectionAccepted(std::string(kEndpointId4));
  auto channel_b_reused = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdB));
  ecm.RegisterChannelForEndpoint(&client_b, std::string(kEndpointId4),
                                 std::move(channel_b_reused));
  bwu_manager->InitiateBwuForEndpoint(&client_b, std::string(kEndpointId4),
                                      Medium::WIFI_LAN);
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId4)));

  // Subsequent sessions on a fresh ClientProxy can also initiate upgrades
  // after a prior client was cancelled.
  client_c.OnConnectionInitiated(
      std::string(kEndpointId3),
      {.remote_endpoint_info = ByteArray("remote endpoint c")},
      connection_options, {}, "token-c");
  client_c.OnConnectionAccepted(std::string(kEndpointId3));
  auto channel_c = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client_c, std::string(kEndpointId3),
                                 std::move(channel_c));
  bwu_manager->InitiateBwuForEndpoint(&client_c, std::string(kEndpointId3),
                                      Medium::WIFI_LAN);
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId3)));

  bwu_manager->Shutdown();
  ecm.UnregisterChannelForEndpoint(kEndpointId3,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  ecm.UnregisterChannelForEndpoint(kEndpointId4,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
}

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_CleansInProgressUpgradeAndIgnoresLateAccept) {
  absl::Notification late_channel_closed;
  auto client_a = std::make_unique<ClientProxy>();
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  auto channel_a = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(channel_a));
  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Unregister the channel before CancelUpgradesForClient (matching
  // OfflineServiceController::FinishClientSession order) to verify that the
  // stored service_id is still used to revert initiator state cleanly.
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  ClientProxy* dangling_client_a = client_a.get();
  bwu_manager->CancelUpgradesForClient(client_a.get());
  client_a.reset();

  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(fake_wifi_lan_ptr->handle_revert_calls().size(), 1u);
  EXPECT_EQ(fake_wifi_lan_ptr->handle_revert_calls()[0].service_id,
            WrapInitiatorUpgradeServiceId(kServiceIdA));

  // A late incoming socket callback carrying the destroyed ClientProxy* must
  // close the channel without dereferencing `dangling_client_a`.
  auto late_channel = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::WIFI_LAN, std::string(kServiceIdA), &late_channel_closed);
  late_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          std::string(kEndpointId1), /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/false))));
  bwu_manager->InvokeOnIncomingConnectionForTesting(
      dangling_client_a,
      std::make_unique<BwuHandler::IncomingSocketConnection>(
          std::move(late_channel)));
  EXPECT_TRUE(
      late_channel_closed.WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       OnEndpointDisconnect_RevertsInitiatorStateForUnwrappedServiceId) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  auto channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel));
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  auto disconnect_barrier = std::make_shared<absl::Notification>();
  bwu_manager->OnEndpointDisconnect(&client, std::string(kServiceIdA),
                                    std::string(kEndpointId1),
                                    disconnect_barrier,
                                    DisconnectionReason::LOCAL_DISCONNECTION);
  ASSERT_TRUE(
      disconnect_barrier->WaitForNotificationWithTimeout(absl::Seconds(2)));

  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(fake_wifi_lan_ptr->handle_revert_calls().size(), 1u);
  EXPECT_EQ(fake_wifi_lan_ptr->handle_revert_calls()[0].service_id,
            WrapInitiatorUpgradeServiceId(kServiceIdA));

  bwu_manager->Shutdown();
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
}

TEST_F(BwuManagerBaseTest,
       OnIncomingConnection_RejectsAbsentUpgradeAndMismatchedClient) {
  MediumEnvironment::Instance().Stop();
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});

  absl::Notification write_notification_b;
  absl::Notification stale_channel_closed_1;
  absl::Notification stale_channel_closed_2;
  ClientProxy client_a;
  ClientProxy client_b;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.bandwidth_upgrade_retry_delay = absl::Seconds(1);
  config.bandwidth_upgrade_retry_max_delay = absl::Seconds(2);
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  handlers.emplace(Medium::WIFI_LAN,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions connection_options;
  connection_options.auto_upgrade_bandwidth = false;
  connection_options.allowed.SetAll(false);
  connection_options.allowed.wifi_lan = true;
  client_b.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint b")},
      connection_options, {}, "token-b");
  client_b.OnConnectionAccepted(std::string(kEndpointId1));

  auto channel_b = std::make_unique<NotifyingFakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdB), &write_notification_b);
  ecm.RegisterChannelForEndpoint(&client_b, std::string(kEndpointId1),
                                 std::move(channel_b));

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  ASSERT_TRUE(upgrade_failure.ok());

  // Arm a retry alarm for client_b on kEndpointId1 (no active
  // `in_progress_upgrade`).
  bwu_manager->OnIncomingFrame(upgrade_failure.result(),
                               std::string(kEndpointId1), &client_b,
                               Medium::BLUETOOTH);
  ASSERT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Phase 1: Exercises the absent `in_progress_upgrade` branch; the stale
  // incoming connection must be closed without cancelling client_b's pending
  // retry alarm.
  auto stale_channel_1 = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::WIFI_LAN, std::string(kServiceIdA), &stale_channel_closed_1);
  stale_channel_1->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          std::string(kEndpointId1), /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/false))));
  bwu_manager->InvokeOnIncomingConnectionForTesting(
      &client_a, std::make_unique<BwuHandler::IncomingSocketConnection>(
                     std::move(stale_channel_1)));
  ASSERT_TRUE(
      stale_channel_closed_1.WaitForNotificationWithTimeout(absl::Seconds(2)));

  // Advancing simulated time must still fire client_b's retry alarm.
  MediumEnvironment::Instance().FastForward(absl::Seconds(2));
  ASSERT_TRUE(
      write_notification_b.WaitForNotificationWithTimeout(absl::Seconds(2)));
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Phase 2: Exercises the `client != mapped_client` branch while client_b has
  // an active in-progress upgrade for kEndpointId1; the stale incoming
  // connection carrying client_a must be closed without disturbing client_b's
  // upgrade.
  auto stale_channel_2 = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::WIFI_LAN, std::string(kServiceIdA), &stale_channel_closed_2);
  stale_channel_2->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          std::string(kEndpointId1), /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/false))));
  bwu_manager->InvokeOnIncomingConnectionForTesting(
      &client_a, std::make_unique<BwuHandler::IncomingSocketConnection>(
                     std::move(stale_channel_2)));
  ASSERT_TRUE(
      stale_channel_closed_2.WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  bwu_manager->Shutdown();
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
}

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_CleansPreviousEndpointChannelsBeforeReset) {
  absl::Notification old_channel_closed;
  auto client_a = std::make_unique<ClientProxy>();
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  auto initial_channel = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA), &old_channel_closed);
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(initial_channel));
  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Move initial_channel into `in_progress_upgrade->previous_channel` via
  // RunUpgradeProtocol, without completing SAFE_TO_CLOSE_PRIOR_CHANNEL.
  FakeEndpointChannel* upgraded_channel =
      fake_wifi_lan_ptr->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0, bwu_manager.get());
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(ecm.GetChannelForEndpoint(kEndpointId1).get(), upgraded_channel);
  ASSERT_FALSE(old_channel_closed.HasBeenNotified());

  // CancelUpgradesForClient must close and release `previous_channel`
  // before client_a is destroyed so Shutdown() never touches freed
  // AnalyticsRecorder* inside the displaced channel.
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(client_a.get());
  EXPECT_TRUE(
      old_channel_closed.WaitForNotificationWithTimeout(absl::Seconds(2)));
  client_a.reset();

  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       ProcessUpgradeFailureEvent_CleansPreviousEndpointChannels) {
  absl::Notification old_channel_closed;
  auto client_a = std::make_unique<ClientProxy>();
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions connection_options;
  connection_options.auto_upgrade_bandwidth = false;
  connection_options.allowed.SetAll(false);
  connection_options.allowed.wifi_lan = true;
  client_a->OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint a")},
      connection_options, {}, "token-a");
  client_a->OnConnectionAccepted(std::string(kEndpointId1));

  auto initial_channel = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA), &old_channel_closed);
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(initial_channel));
  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  fake_wifi_lan_ptr->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/0, bwu_manager.get());
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_FALSE(old_channel_closed.HasBeenNotified());

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  ASSERT_TRUE(upgrade_failure.ok());

  bwu_manager->OnIncomingFrame(upgrade_failure.result(),
                               std::string(kEndpointId1), client_a.get(),
                               Medium::BLUETOOTH);
  EXPECT_TRUE(
      old_channel_closed.WaitForNotificationWithTimeout(absl::Seconds(2)));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(client_a.get());
  client_a.reset();
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       OnIncomingConnection_ValidatesExpectedMediumAndWifiAwareEquivalence) {
  absl::Notification mismatched_channel_closed;
  absl::Notification wifi_aware_channel_closed;
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.allow_upgrade_to.wifi_aware_r4 = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  handlers.emplace(Medium::WIFI_LAN,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN));
  handlers.emplace(Medium::WIFI_AWARE_R4,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_AWARE_R4));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  auto channel_1 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel_1));
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Mismatched medium (BLUETOOTH while expecting WIFI_LAN) must be rejected
  // and closed without disturbing the in-progress upgrade.
  auto mismatched_channel = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA), &mismatched_channel_closed);
  mismatched_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          std::string(kEndpointId1), /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/false))));
  bwu_manager->InvokeOnIncomingConnectionForTesting(
      &client, std::make_unique<BwuHandler::IncomingSocketConnection>(
                   std::move(mismatched_channel)));
  EXPECT_TRUE(
      mismatched_channel_closed.WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // WIFI_AWARE incoming channel must be accepted when expecting WIFI_AWARE_R4.
  auto channel_2 = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdB));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId2),
                                 std::move(channel_2));
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId2),
                                      Medium::WIFI_AWARE_R4);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  auto wifi_aware_channel = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::WIFI_AWARE, std::string(kServiceIdB), &wifi_aware_channel_closed);
  CloseNotifyingFakeEndpointChannel* wifi_aware_channel_ptr =
      wifi_aware_channel.get();
  wifi_aware_channel->set_read_output(
      ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroduction(
          std::string(kEndpointId2), /*last_endpoint_id=*/"",
          /*supports_disabling_encryption=*/false))));
  bwu_manager->InvokeOnIncomingConnectionForTesting(
      &client, std::make_unique<BwuHandler::IncomingSocketConnection>(
                   std::move(wifi_aware_channel)));
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  EXPECT_EQ(ecm.GetChannelForEndpoint(kEndpointId2).get(),
            wifi_aware_channel_ptr);
  EXPECT_FALSE(wifi_aware_channel_closed.HasBeenNotified());

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  ecm.UnregisterChannelForEndpoint(kEndpointId2,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(&client);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_PreservesSharedInitiatorMediumRefcount) {
  absl::Notification old_channel_closed;
  auto client_a = std::make_unique<ClientProxy>();
  ClientProxy client_b;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_hotspot = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_hotspot =
      std::make_unique<FakeBwuHandler>(Medium::WIFI_HOTSPOT);
  FakeBwuHandler* fake_wifi_hotspot_ptr = fake_wifi_hotspot.get();
  handlers.emplace(Medium::WIFI_HOTSPOT, std::move(fake_wifi_hotspot));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  auto initial_channel_a = std::make_unique<CloseNotifyingFakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA), &old_channel_closed);
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(initial_channel_a));
  auto initial_channel_b = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client_b, std::string(kEndpointId2),
                                 std::move(initial_channel_b));

  // Both clients initiate WIFI_HOTSPOT upgrades on the same service ID so
  // BaseBwuHandler's active endpoint refcount is 2.
  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_HOTSPOT);
  bwu_manager->InitiateBwuForEndpoint(&client_b, std::string(kEndpointId2),
                                      Medium::WIFI_HOTSPOT);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  // Move client_a's unwrapped initial channel into
  // `in_progress_upgrade->previous_channel` via ReplaceChannelForEndpoint
  // before cancelling client_a.
  fake_wifi_hotspot_ptr->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/0, bwu_manager.get());
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Cancelling client_a must pass the wrapped initiator service ID to
  // RevertBwuMedium (decrementing refcount from 2 to 1) and must
  // NOT call RevertResponderState(kServiceIdA) while client_b is still active.
  bwu_manager->CancelUpgradesForClient(client_a.get());
  EXPECT_TRUE(
      old_channel_closed.WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  EXPECT_TRUE(fake_wifi_hotspot_ptr->handle_revert_calls().empty());

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  client_a.reset();

  // Cancelling the last active endpoint (client_b) decrements the refcount to
  // 0 and reverts the wrapped initiator upgrade service ID once.
  bwu_manager->CancelUpgradesForClient(&client_b);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  ASSERT_EQ(fake_wifi_hotspot_ptr->handle_revert_calls().size(), 1u);
  EXPECT_EQ(fake_wifi_hotspot_ptr->handle_revert_calls()[0].service_id,
            WrapInitiatorUpgradeServiceId(kServiceIdA));

  ecm.UnregisterChannelForEndpoint(kEndpointId2,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       MethodsAfterShutdownExecutorsDoNotHangAndNotifyBarrier) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  handlers.emplace(Medium::WIFI_LAN,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  ASSERT_TRUE(upgrade_failure.ok());

  bwu_manager->ShutdownExecutors();

  bwu_manager->CancelUpgradesForClient(&client);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  const FeatureFlags::Flags original_flags =
      FeatureFlags::GetInstance().GetFlags();
  FeatureFlags::Flags sync_flags = original_flags;
  sync_flags.enable_async_bandwidth_upgrade = false;
  FeatureFlags::GetMutableInstanceForTesting().SetFlags(sync_flags);
  bwu_manager->OnIncomingFrame(upgrade_failure.result(),
                               std::string(kEndpointId1), &client,
                               Medium::BLUETOOTH);
  FeatureFlags::GetMutableInstanceForTesting().SetFlags(original_flags);

  auto disconnect_barrier = std::make_shared<absl::Notification>();
  bwu_manager->OnEndpointDisconnect(&client, std::string(kServiceIdA),
                                    std::string(kEndpointId1),
                                    disconnect_barrier,
                                    DisconnectionReason::LOCAL_DISCONNECTION);
  EXPECT_TRUE(disconnect_barrier->HasBeenNotified());

  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_AbortsTrailingInitAndIncomingFrame) {
  const FeatureFlags::Flags original_flags =
      FeatureFlags::GetInstance().GetFlags();
  FeatureFlags::Flags async_flags = original_flags;
  async_flags.enable_async_bandwidth_upgrade = true;
  FeatureFlags::GetMutableInstanceForTesting().SetFlags(async_flags);
  absl::Cleanup restore_flags = [original_flags]() {
    FeatureFlags::GetMutableInstanceForTesting().SetFlags(original_flags);
  };

  auto client_a = std::make_unique<ClientProxy>();
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  // Enable WIFI_DIRECT as a lower-priority fallback medium (WIFI_HOTSPOT is
  // skipped while WIFI_LAN is connected) so an unguarded trailing `bwu-init`
  // or `UPGRADE_FAILURE` frame would initiate a WIFI_DIRECT upgrade.
  config.allow_upgrade_to.wifi_direct = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto fake_wifi_direct = std::make_unique<FakeBwuHandler>(Medium::WIFI_DIRECT);
  FakeBwuHandler* fake_wifi_direct_ptr = fake_wifi_direct.get();
  handlers.emplace(Medium::WIFI_DIRECT, std::move(fake_wifi_direct));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions connection_options;
  connection_options.auto_upgrade_bandwidth = false;
  connection_options.allowed.SetAll(false);
  connection_options.allowed.wifi_lan = true;
  connection_options.allowed.wifi_direct = true;
  client_a->OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint a")},
      connection_options, {}, "token-a");
  client_a->OnConnectionAccepted(std::string(kEndpointId1));

  auto initial_channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  FakeEndpointChannel* initial_channel_ptr = initial_channel.get();
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(initial_channel));

  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Move `initial_channel` into `in_progress_upgrade->previous_channel`.
  fake_wifi_lan_ptr->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/0, bwu_manager.get());
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(fake_wifi_lan_ptr->handle_initialize_calls().size(), 1u);

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo info;
  info.set_medium(BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);
  ExceptionOr<OfflineFrame> upgrade_failure =
      parser::FromBytes(parser::ForBwuFailure(info));
  ASSERT_TRUE(upgrade_failure.ok());

  // Pass 1 of `CancelUpgradesForClient` closes `previous_channel` on
  // `serial_executor_` after inserting `client_id` into `cancelled_client_ids_`
  // and before Pass 2 is posted. Enqueueing `InitiateBwuForEndpoint`
  // (WIFI_DIRECT), async `OnIncomingFrame` (`UPGRADE_FAILURE` for WIFI_LAN,
  // whose fallback medium is WIFI_DIRECT), and `OnEndpointDisconnect` while
  // `kEndpointId1` remains registered in `ecm` ensures removing any
  // `cancelled_client_ids_` guard either triggers
  // `fake_wifi_direct_ptr->InitializeUpgradedMediumForEndpoint()` or leaves
  // `disconnect_barrier` unnotified.
  bool triggered = false;
  auto disconnect_barrier = std::make_shared<absl::Notification>();
  OfflineFrame failure_frame = upgrade_failure.result();
  initial_channel_ptr->set_on_close_callback(
      [&triggered, bwu_manager = bwu_manager.get(), client = client_a.get(),
       failure_frame, disconnect_barrier]() mutable {
        if (triggered) {
          return;
        }
        triggered = true;
        bwu_manager->InitiateBwuForEndpoint(client, std::string(kEndpointId1),
                                            Medium::WIFI_DIRECT);
        bwu_manager->OnIncomingFrame(failure_frame, std::string(kEndpointId1),
                                     client, Medium::BLUETOOTH);
        bwu_manager->OnEndpointDisconnect(
            client, std::string(kServiceIdA), std::string(kEndpointId1),
            disconnect_barrier, DisconnectionReason::LOCAL_DISCONNECTION);
      });

  // Keep `kEndpointId1` registered across `CancelUpgradesForClient` and an
  // executor flush so any 2nd-hop `bwu-init` posted behind Pass 2 would execute
  // against a live channel and fail `fake_wifi_direct_ptr` assertions.
  bwu_manager->CancelUpgradesForClient(client_a.get());
  EXPECT_TRUE(disconnect_barrier->HasBeenNotified());
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  client_a.reset();

  EXPECT_TRUE(triggered);
  EXPECT_EQ(fake_wifi_lan_ptr->handle_initialize_calls().size(), 1u);
  EXPECT_TRUE(fake_wifi_direct_ptr->handle_initialize_calls().empty());
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       WriteFailureDuringUpgradeProtocol_ClosesPausedChannel) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.allow_upgrade_to.wifi_direct = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  handlers.emplace(Medium::WIFI_DIRECT,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_DIRECT));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  auto initial_channel = std::make_shared<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 initial_channel);

  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Fail `old_channel->Write(ForBwuLastWrite())` inside `RunUpgradeProtocol()`.
  initial_channel->set_write_output(Exception{Exception::kIo});
  FakeEndpointChannel* upgraded_channel =
      fake_wifi_lan_ptr->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0, bwu_manager.get());

  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(initial_channel->is_closed());
  EXPECT_EQ(initial_channel->disconnection_reason(),
            DisconnectionReason::IO_ERROR);
  EXPECT_TRUE(upgraded_channel->is_closed());
  EXPECT_EQ(upgraded_channel->disconnection_reason(),
            DisconnectionReason::IO_ERROR);

  // Follow-up upgrade / cancel operations must not deadlock `serial_executor_`.
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_DIRECT);
  bwu_manager->CancelUpgradesForClient(&client);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       ProcessLastWriteWriteFailure_ClosesPausedChannel) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.allow_upgrade_to.wifi_direct = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  handlers.emplace(Medium::WIFI_DIRECT,
                   std::make_unique<FakeBwuHandler>(Medium::WIFI_DIRECT));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint")},
      {.auto_upgrade_bandwidth = false}, {}, "token");
  client.OnConnectionAccepted(std::string(kEndpointId1));

  auto initial_channel = std::make_shared<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 initial_channel);

  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  FakeEndpointChannel* upgraded_channel =
      fake_wifi_lan_ptr->NotifyBwuManagerOfIncomingConnection(
          /*initialize_call_index=*/0, bwu_manager.get());
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_TRUE(upgraded_channel->IsPaused());

  // Fail `previous_endpoint_channel->Write(ForBwuSafeToClose())`.
  initial_channel->set_write_output(Exception{Exception::kIo});
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager->OnIncomingFrame(last_write_frame.result(),
                               std::string(kEndpointId1), &client,
                               Medium::BLUETOOTH);

  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(initial_channel->is_closed());
  EXPECT_EQ(initial_channel->disconnection_reason(),
            DisconnectionReason::IO_ERROR);
  EXPECT_TRUE(upgraded_channel->is_closed());
  EXPECT_EQ(upgraded_channel->disconnection_reason(),
            DisconnectionReason::IO_ERROR);

  // Follow-up upgrade / cancel operations must not deadlock `serial_executor_`.
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_DIRECT);
  bwu_manager->CancelUpgradesForClient(&client);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest, CancelUpgradesForClient_CleansPendingRoleSwitch) {
  MediumEnvironment::Instance().SetWifiDirectGoSupported(false);
  auto client_a = std::make_unique<ClientProxy>();
  ClientProxy client_b;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_direct = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_direct = std::make_unique<FakeBwuHandler>(Medium::WIFI_DIRECT);
  FakeBwuHandler* fake_wifi_direct_ptr = fake_wifi_direct.get();
  handlers.emplace(Medium::WIFI_DIRECT, std::move(fake_wifi_direct));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client_a->SetLocalOsType(OsInfo::WINDOWS);
  OsInfo remote_os_info;
  remote_os_info.set_type(OsInfo::ANDROID);
  MediumRole remote_medium_role;
  remote_medium_role.set_support_wifi_direct_group_owner(true);

  client_a->OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint a"),
       .is_incoming_connection = true},
      {.auto_upgrade_bandwidth = false,
       .connection_info = {.medium_role = {remote_medium_role}}},
      {}, "token-a");
  client_a->OnConnectionAccepted(std::string(kEndpointId1));
  client_a->SetRemoteOsInfo(kEndpointId1, remote_os_info);

  auto channel_a = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  FakeEndpointChannel* channel_a_ptr = channel_a.get();
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(channel_a));

  // Initiate BWU for Wi-Fi Direct on Windows, entering `kSwitching` without
  // populating `in_progress_upgrade` or `retry`.
  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_DIRECT);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_NE(channel_a_ptr->GetLastWriteTimestamp(), absl::InfinitePast());

  // Cancelling `client_a` must also clear its pending `role_switch` entry.
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(client_a.get());
  client_a.reset();

  // Reusing `kEndpointId1` on a new Advertiser session NOT in role switch must
  // reject an unsolicited `UPGRADE_PATH_AVAILABLE` (proving `role_switch` did
  // not leak across `CancelUpgradesForClient`).
  client_b.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint b"),
       .is_incoming_connection = true},
      {.auto_upgrade_bandwidth = false}, {}, "token-b");
  client_b.LocalEndpointAcceptedConnection(std::string(kEndpointId1), {});
  client_b.RemoteEndpointAcceptedConnection(std::string(kEndpointId1));
  client_b.OnConnectionAccepted(std::string(kEndpointId1));

  auto channel_b = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdB));
  ecm.RegisterChannelForEndpoint(&client_b, std::string(kEndpointId1),
                                 std::move(channel_b));

  ExceptionOr<OfflineFrame> path_available =
      parser::FromBytes(parser::ForBwuWifiDirectPathAvailable(
          /*ssid=*/"", /*password=*/"", /*port=*/2143, /*frequency=*/2412,
          /*supports_disabling_encryption=*/false, /*gateway=*/"123.234.23.1",
          /*device_name=*/"NC-WifiDirectTest", /*pin=*/"b592f7d3"));
  ASSERT_TRUE(path_available.ok());
  path_available.result()
      .mutable_v1()
      ->mutable_bandwidth_upgrade_negotiation()
      ->mutable_upgrade_path_info()
      ->set_supports_client_introduction_ack(false);

  bwu_manager->OnIncomingFrame(path_available.result(),
                               std::string(kEndpointId1), &client_b,
                               Medium::BLUETOOTH);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_wifi_direct_ptr->create_calls().empty());

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_RevertsMediumAfterUpgradeCompletion) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint")},
      {.auto_upgrade_bandwidth = false}, {}, "token");
  client.OnConnectionAccepted(std::string(kEndpointId1));

  auto initial_channel = std::make_shared<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 initial_channel);

  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1),
                                      Medium::WIFI_LAN);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  fake_wifi_lan_ptr->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/0, bwu_manager.get());

  // Complete the upgrade handshake so `in_progress_upgrade` is reset while
  // `bwu_medium` and `service_id` remain on `EndpointState`.
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager->OnIncomingFrame(last_write_frame.result(),
                               std::string(kEndpointId1), &client,
                               Medium::BLUETOOTH);
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close_frame.ok());
  bwu_manager->OnIncomingFrame(safe_to_close_frame.result(),
                               std::string(kEndpointId1), &client,
                               Medium::BLUETOOTH);
  ASSERT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(fake_wifi_lan_ptr->handle_revert_calls().empty());

  // Unregister the channel before cancelling (matching teardown order) and
  // verify `CancelUpgradesForClient` still reverts the initiator medium using
  // `EndpointState::service_id`.
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(&client);

  ASSERT_EQ(fake_wifi_lan_ptr->handle_revert_calls().size(), 1u);
  EXPECT_EQ(fake_wifi_lan_ptr->handle_revert_calls()[0].service_id,
            WrapInitiatorUpgradeServiceId(kServiceIdA));

  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       OnEndpointDisconnect_PreservesSharedInitiatorMediumRefcount) {
  ClientProxy client_a;
  ClientProxy client_b;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_hotspot = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_hotspot =
      std::make_unique<FakeBwuHandler>(Medium::WIFI_HOTSPOT);
  FakeBwuHandler* fake_wifi_hotspot_ptr = fake_wifi_hotspot.get();
  handlers.emplace(Medium::WIFI_HOTSPOT, std::move(fake_wifi_hotspot));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ecm.RegisterChannelForEndpoint(
      &client_a, std::string(kEndpointId1),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdA)));
  ecm.RegisterChannelForEndpoint(
      &client_b, std::string(kEndpointId2),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdA)));

  // Both endpoints initiate WIFI_HOTSPOT upgrades on the same service ID so
  // BaseBwuHandler's active endpoint refcount is 2.
  bwu_manager->InitiateBwuForEndpoint(&client_a, std::string(kEndpointId1),
                                      Medium::WIFI_HOTSPOT);
  bwu_manager->InitiateBwuForEndpoint(&client_b, std::string(kEndpointId2),
                                      Medium::WIFI_HOTSPOT);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  // Disconnecting `kEndpointId1` before `ReplaceChannelForEndpoint()` passes
  // the unwrapped `kServiceIdA` to `OnEndpointDisconnect()`, which must use
  // `EndpointState::service_id` (wrapped initiator ID) so it decrements the
  // refcount from 2 to 1 without calling `RevertResponderState(kServiceIdA)`.
  auto barrier1 = std::make_shared<absl::Notification>();
  bwu_manager->OnEndpointDisconnect(&client_a, std::string(kServiceIdA),
                                    std::string(kEndpointId1), barrier1,
                                    DisconnectionReason::LOCAL_DISCONNECTION);
  ASSERT_TRUE(barrier1->WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  EXPECT_TRUE(fake_wifi_hotspot_ptr->handle_revert_calls().empty());

  // Disconnecting the last upgrading endpoint decrements the refcount to 0 and
  // reverts only the wrapped initiator service ID once.
  auto barrier2 = std::make_shared<absl::Notification>();
  bwu_manager->OnEndpointDisconnect(&client_b, std::string(kServiceIdA),
                                    std::string(kEndpointId2), barrier2,
                                    DisconnectionReason::LOCAL_DISCONNECTION);
  ASSERT_TRUE(barrier2->WaitForNotificationWithTimeout(absl::Seconds(2)));
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  ASSERT_EQ(fake_wifi_hotspot_ptr->handle_revert_calls().size(), 1u);
  EXPECT_EQ(fake_wifi_hotspot_ptr->handle_revert_calls()[0].service_id,
            WrapInitiatorUpgradeServiceId(kServiceIdA));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  ecm.UnregisterChannelForEndpoint(kEndpointId2,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest, CancelUpgradesForClient_SingleMediumFlagDisabled) {
  const FeatureFlags::Flags original_flags =
      FeatureFlags::GetInstance().GetFlags();
  FeatureFlags::Flags single_medium_flags = original_flags;
  single_medium_flags.support_multiple_bwu_mediums = false;
  FeatureFlags::GetMutableInstanceForTesting().SetFlags(single_medium_flags);
  absl::Cleanup restore_flags = [original_flags]() {
    FeatureFlags::GetMutableInstanceForTesting().SetFlags(original_flags);
  };

  ClientProxy client_a;
  ClientProxy client_b;
  ClientProxy client_c;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_hotspot = true;
  config.allow_upgrade_to.wifi_lan = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_hotspot =
      std::make_unique<FakeBwuHandler>(Medium::WIFI_HOTSPOT);
  FakeBwuHandler* fake_wifi_hotspot_ptr = fake_wifi_hotspot.get();
  handlers.emplace(Medium::WIFI_HOTSPOT, std::move(fake_wifi_hotspot));
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  client_b.OnConnectionInitiated(
      std::string(kEndpointId2),
      {.remote_endpoint_info = ByteArray("remote endpoint b")},
      {.auto_upgrade_bandwidth = false}, {}, "token-b");
  client_b.OnConnectionAccepted(std::string(kEndpointId2));

  ecm.RegisterChannelForEndpoint(
      &client_a, std::string(kEndpointId1),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdA)));
  ecm.RegisterChannelForEndpoint(
      &client_b, std::string(kEndpointId2),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdB)));

  bwu_manager->InitiateBwuForEndpoint(&client_a, std::string(kEndpointId1),
                                      Medium::WIFI_HOTSPOT);
  bwu_manager->InitiateBwuForEndpoint(&client_b, std::string(kEndpointId2),
                                      Medium::WIFI_HOTSPOT);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  // With > 1 connected endpoints and `support_multiple_bwu_mediums == false`,
  // cancelling `client_a` clears its state without reverting `medium_` /
  // `FakeBwuHandler`.
  bwu_manager->CancelUpgradesForClient(&client_a);
  EXPECT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));
  EXPECT_TRUE(fake_wifi_hotspot_ptr->handle_revert_calls().empty());

  // Complete `client_b`'s upgrade (resetting `in_progress_upgrade` while
  // keeping `EndpointState::service_id` and `medium_`), then drop to <= 1
  // connected endpoint and cancel `client_b`.
  fake_wifi_hotspot_ptr->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/1, bwu_manager.get());
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager->OnIncomingFrame(last_write_frame.result(),
                               std::string(kEndpointId2), &client_b,
                               Medium::BLUETOOTH);
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close_frame.ok());
  bwu_manager->OnIncomingFrame(safe_to_close_frame.result(),
                               std::string(kEndpointId2), &client_b,
                               Medium::BLUETOOTH);
  ASSERT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId2)));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->CancelUpgradesForClient(&client_b);
  EXPECT_EQ(fake_wifi_hotspot_ptr->handle_revert_calls().size(), 2u);
  ecm.UnregisterChannelForEndpoint(kEndpointId2,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);

  // `medium_` must be reset to UNKNOWN_MEDIUM so a subsequent client can
  // auto-select a different medium (WIFI_LAN).
  ConnectionOptions client_c_options{.auto_upgrade_bandwidth = false};
  client_c_options.allowed.SetAll(false);
  client_c_options.allowed.wifi_lan = true;
  client_c.OnConnectionInitiated(
      std::string(kEndpointId3),
      {.remote_endpoint_info = ByteArray("remote endpoint c")},
      client_c_options, {}, "token-c");
  client_c.OnConnectionAccepted(std::string(kEndpointId3));
  ecm.RegisterChannelForEndpoint(
      &client_c, std::string(kEndpointId3),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdA)));

  bwu_manager->InitiateBwuForEndpoint(&client_c, std::string(kEndpointId3));
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId3)));
  EXPECT_EQ(fake_wifi_lan_ptr->handle_initialize_calls().size(), 1u);

  bwu_manager->CancelUpgradesForClient(&client_c);
  ecm.UnregisterChannelForEndpoint(kEndpointId3,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

OfflineFrame CreateBandwidthUpgradeRetryFrame(
    absl::Span<const BandwidthUpgradeRetryFrame::Medium> mediums) {
  OfflineFrame frame;
  frame.set_version(OfflineFrame::V1);
  frame.mutable_v1()->set_type(V1Frame::BANDWIDTH_UPGRADE_RETRY);
  auto* retry_frame = frame.mutable_v1()->mutable_bandwidth_upgrade_retry();
  for (BandwidthUpgradeRetryFrame::Medium medium : mediums) {
    retry_frame->add_supported_medium(medium);
  }
  return frame;
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryUpgradesToWifiLanAfterPreviousAttempt) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .ble = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  // Initial manual upgrade attempt when WIFI_LAN was not yet available.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_THAT(initial_channel->GetWrittenFrames(), IsEmpty());

  // Peer reconnects to Wi-Fi and advertises WIFI_LAN via retry frame.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN,
       BandwidthUpgradeRetryFrame::BLUETOOTH});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> frame =
      parser::FromBytes(initial_channel->GetWrittenFrames()[0]);
  ASSERT_TRUE(frame.ok());
  EXPECT_EQ(frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryUpdatesMediumsWithoutTriggeringBeforeInitialBwu) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .ble = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  // Retry frame arrives before client has initiated a manual bandwidth upgrade.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_THAT(initial_channel->GetWrittenFrames(), IsEmpty());

  // Subsequent manual upgrade immediately uses WIFI_LAN.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);
  ExceptionOr<OfflineFrame> frame =
      parser::FromBytes(initial_channel->GetWrittenFrames()[0]);
  ASSERT_TRUE(frame.ok());
  EXPECT_EQ(frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryIgnoresUnconfirmedIncomingConnection) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  OfflineFrame wifi_lan_retry = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  ConnectionOptions options;
  options.auto_upgrade_bandwidth = false;
  options.allowed = BooleanMediumSelector{.bluetooth = true};
  client_.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote"),
       .is_incoming_connection = true},
      options, {}, "token1");
  ecm_.RegisterChannelForEndpoint(
      &client_, std::string(kEndpointId1),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdA)));
  bwu_manager_->OnIncomingFrame(wifi_lan_retry, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_FALSE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, BandwidthUpgradeRetryIgnoresFrameWithoutWifiLan) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  CreateConnectedEndpoint(kEndpointId1, MediumRole(),
                          BooleanMediumSelector{.bluetooth = true},
                          /*remote_os_type=*/OsInfo::ANDROID,
                          /*is_incoming_connection=*/true);
  OfflineFrame bt_only_retry = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::BLUETOOTH});
  bwu_manager_->OnIncomingFrame(bt_only_retry, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_FALSE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, BandwidthUpgradeRetryIgnoresOutgoingConnection) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  CreateConnectedEndpoint(kEndpointId1, MediumRole(),
                          BooleanMediumSelector{.bluetooth = true},
                          /*remote_os_type=*/OsInfo::ANDROID,
                          /*is_incoming_connection=*/false);
  OfflineFrame wifi_lan_retry = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(wifi_lan_retry, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_FALSE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest, BandwidthUpgradeRetryIgnoresWhenAlreadyOnWifiLan) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, MediumRole(), BooleanMediumSelector{.bluetooth = true},
      /*remote_os_type=*/std::nullopt, /*is_incoming_connection=*/true,
      Medium::WIFI_LAN);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::WIFI_LAN);
  FlushBwuManager();

  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_THAT(initial_channel->GetWrittenFrames(), IsEmpty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryDefersDuringInProgressUpgradeAndRetriesOnFailure) {
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_lan = true, .wifi_hotspot = true});
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);

  // Retry frame arrives while WIFI_HOTSPOT upgrade is still in progress:
  // persists WIFI_LAN without interrupting the in-flight upgrade.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(initial_channel->GetWrittenFrames().size(), 1u);

  // When WIFI_HOTSPOT subsequently fails, the deferred WIFI_LAN retry runs
  // immediately instead of stripping WIFI_LAN ahead of WIFI_HOTSPOT.
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo hotspot_info;
  hotspot_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_HOTSPOT);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(parser::ForBwuFailure(hotspot_info));
  ASSERT_TRUE(failure_frame.ok());
  bwu_manager_->OnIncomingFrame(failure_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 2u);
  ExceptionOr<OfflineFrame> next_upgrade =
      parser::FromBytes(initial_channel->GetWrittenFrames()[1]);
  ASSERT_TRUE(next_upgrade.ok());
  EXPECT_EQ(next_upgrade.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryIgnoresWhenWifiLanHandlerDisabled) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_hotspot = true});
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .ble = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_FALSE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_THAT(initial_channel->GetWrittenFrames(), IsEmpty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryRevertsBluetoothAndUpgradesToWifiLan) {
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_lan = true});

  // Establish an incoming BLE connection and complete a BLE -> BLUETOOTH
  // upgrade so EndpointState::bwu_medium (in endpoint_states_) retains
  // Medium::BLUETOOTH.
  CreateConnectedEndpoint(kEndpointId1, MediumRole(),
                          BooleanMediumSelector{.bluetooth = true, .ble = true},
                          /*remote_os_type=*/std::nullopt,
                          /*is_incoming_connection=*/true, Medium::BLE);

  FakeEndpointChannel* bt_channel =
      FullyUpgradeEndpoint(kEndpointId1, Medium::BLE, Medium::BLUETOOTH);
  ASSERT_NE(bt_channel, nullptr);
  ASSERT_EQ(bt_channel->GetMedium(), Medium::BLUETOOTH);
  const size_t prior_frames = bt_channel->GetWrittenFrames().size();
  const size_t prior_reverts =
      fake_bluetooth_bwu_handler_->handle_revert_calls().size();

  // WIFI_LAN becomes available: reverts BLUETOOTH initiator state and
  // initiates WIFI_LAN upgrade inline.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_bluetooth_bwu_handler_->handle_revert_calls().size(),
            prior_reverts + 1);
  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(bt_channel->GetWrittenFrames().size(), prior_frames + 1);
  ExceptionOr<OfflineFrame> frame =
      parser::FromBytes(bt_channel->GetWrittenFrames().back());
  ASSERT_TRUE(frame.ok());
  EXPECT_EQ(frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetrySkipsRevertWhenMultiEndpointShared) {
  SetSupportMultipleBwuMediums(false);
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_lan = true});

  CreateConnectedEndpoint(kEndpointId1, MediumRole(),
                          BooleanMediumSelector{.bluetooth = true, .ble = true},
                          /*remote_os_type=*/std::nullopt,
                          /*is_incoming_connection=*/true, Medium::BLE);
  FakeEndpointChannel* bt_channel =
      FullyUpgradeEndpoint(kEndpointId1, Medium::BLE, Medium::BLUETOOTH);
  ASSERT_NE(bt_channel, nullptr);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);

  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_THAT(fake_bluetooth_bwu_handler_->handle_revert_calls(), IsEmpty());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_FALSE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);

  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryDisconnectClearsTriedUpgradedEndpoints) {
  ReinitBwuManager(BooleanMediumSelector{.wifi_lan = true});
  CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .ble = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();

  auto barrier = std::make_shared<absl::Notification>();
  bwu_manager_->OnEndpointDisconnect(&client_, std::string(kServiceIdA),
                                     std::string(kEndpointId1), barrier,
                                     DisconnectionReason::LOCAL_DISCONNECTION);
  barrier->WaitForNotification();
  client_.OnDisconnected(std::string(kEndpointId1), /*notify=*/false);
  UnRegisterChannelForEndpoint(kEndpointId1);

  // Reconnect with the same endpoint_id: retry frame must not trigger an
  // upgrade before a new InitiateBwuForEndpoint call.
  FakeEndpointChannel* reconnected_channel = CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .ble = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_THAT(reconnected_channel->GetWrittenFrames(), IsEmpty());

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       ProcessBwuPathAvailableAllowsBluetoothToWifiLanReupgrade) {
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_lan = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLE);
  auto configure_intro_ack = [](FakeEndpointChannel* channel) {
    channel->set_read_output(
        ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroductionAck())));
  };
  fake_bluetooth_bwu_handler_->set_on_create_channel_callback(
      configure_intro_ack);
  fake_wifi_lan_bwu_handler_->set_on_create_channel_callback(
      configure_intro_ack);

  // First upgrade as responder from BLE to BLUETOOTH.
  ExceptionOr<OfflineFrame> bt_path_available = parser::FromBytes(
      parser::ForBwuBluetoothPathAvailable(std::string(kServiceIdA), {}));
  ASSERT_TRUE(bt_path_available.ok());
  bwu_manager_->OnIncomingFrame(bt_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> last_write =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write.ok());
  ExceptionOr<OfflineFrame> safe_to_close =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close.ok());
  bwu_manager_->OnIncomingFrame(last_write.result(), std::string(kEndpointId1),
                                &client_, Medium::BLE);
  FlushBwuManager();
  bwu_manager_->OnIncomingFrame(safe_to_close.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> bt_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(bt_channel, nullptr);
  ASSERT_EQ(bt_channel->GetMedium(), Medium::BLUETOOTH);

  // Subsequent UPGRADE_PATH_AVAILABLE for WIFI_LAN succeeds instead of
  // failing with "Medium not matching".
  ExceptionOr<OfflineFrame> wifi_lan_path_available =
      parser::FromBytes(parser::ForBwuWifiLanPathAvailable(
          {ServiceAddress{.address = {'A', 'B', 'C', 'D'}, .port = 1234}}));
  ASSERT_TRUE(wifi_lan_path_available.ok());
  bwu_manager_->OnIncomingFrame(wifi_lan_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> wifi_lan_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(wifi_lan_channel, nullptr);
  EXPECT_EQ(wifi_lan_channel->GetMedium(), Medium::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       ProcessBwuPathAvailableAllowsBluetoothToWifiHotspotReupgrade) {
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLE);
  auto configure_intro_ack = [](FakeEndpointChannel* channel) {
    channel->set_read_output(
        ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroductionAck())));
  };
  fake_bluetooth_bwu_handler_->set_on_create_channel_callback(
      configure_intro_ack);
  fake_wifi_hotspot_bwu_handler_->set_on_create_channel_callback(
      configure_intro_ack);

  ExceptionOr<OfflineFrame> bt_path_available = parser::FromBytes(
      parser::ForBwuBluetoothPathAvailable(std::string(kServiceIdA), {}));
  ASSERT_TRUE(bt_path_available.ok());
  bwu_manager_->OnIncomingFrame(bt_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> last_write =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write.ok());
  ExceptionOr<OfflineFrame> safe_to_close =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close.ok());
  bwu_manager_->OnIncomingFrame(last_write.result(), std::string(kEndpointId1),
                                &client_, Medium::BLE);
  FlushBwuManager();
  bwu_manager_->OnIncomingFrame(safe_to_close.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> bt_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(bt_channel, nullptr);
  ASSERT_EQ(bt_channel->GetMedium(), Medium::BLUETOOTH);

  // Subsequent UPGRADE_PATH_AVAILABLE for a non-WIFI_LAN high-bandwidth medium
  // (such as WIFI_HOTSPOT) also succeeds instead of failing with
  // "Medium not matching".
  ExceptionOr<OfflineFrame> hotspot_path_available =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/false));
  ASSERT_TRUE(hotspot_path_available.ok());
  bwu_manager_->OnIncomingFrame(hotspot_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> hotspot_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(hotspot_channel, nullptr);
  EXPECT_EQ(hotspot_channel->GetMedium(), Medium::WIFI_HOTSPOT);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       ProcessBwuPathAvailablePreservesBluetoothChannelOnWifiLanFailure) {
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_lan = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLE);
  fake_bluetooth_bwu_handler_->set_on_create_channel_callback(
      [](FakeEndpointChannel* channel) {
        channel->set_read_output(
            ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroductionAck())));
      });
  fake_wifi_lan_bwu_handler_->set_on_create_channel_callback(
      [](FakeEndpointChannel* channel) {
        channel->set_read_output(Exception::kTimeout);
      });

  ExceptionOr<OfflineFrame> bt_path_available = parser::FromBytes(
      parser::ForBwuBluetoothPathAvailable(std::string(kServiceIdA), {}));
  ASSERT_TRUE(bt_path_available.ok());
  bwu_manager_->OnIncomingFrame(bt_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> last_write =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write.ok());
  ExceptionOr<OfflineFrame> safe_to_close =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close.ok());
  bwu_manager_->OnIncomingFrame(last_write.result(), std::string(kEndpointId1),
                                &client_, Medium::BLE);
  FlushBwuManager();
  bwu_manager_->OnIncomingFrame(safe_to_close.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> active_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(active_channel, nullptr);
  auto* bt_channel = absl::down_cast<FakeEndpointChannel*>(active_channel.get());
  ASSERT_EQ(bt_channel->GetMedium(), Medium::BLUETOOTH);
  const size_t prior_frames = bt_channel->GetWrittenFrames().size();

  ExceptionOr<OfflineFrame> wifi_lan_path_available =
      parser::FromBytes(parser::ForBwuWifiLanPathAvailable(
          {ServiceAddress{.address = {'A', 'B', 'C', 'D'}, .port = 1234}}));
  ASSERT_TRUE(wifi_lan_path_available.ok());
  bwu_manager_->OnIncomingFrame(wifi_lan_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(ecm_.GetChannelForEndpoint(kEndpointId1).get(), bt_channel);
  ASSERT_EQ(bt_channel->GetWrittenFrames().size(), prior_frames + 1);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(bt_channel->GetWrittenFrames().back());
  ASSERT_TRUE(failure_frame.ok());
  EXPECT_EQ(
      failure_frame.result().v1().bandwidth_upgrade_negotiation().event_type(),
      BandwidthUpgradeNegotiationFrame::UPGRADE_FAILURE);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       ProcessBwuPathAvailableRejectsBluetoothToWifiLanWhenMultiEndpointShared) {
  SetSupportMultipleBwuMediums(false);
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_lan = true});
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId1, Medium::BLE);
  CreateInitialEndpoint(&client_, kServiceIdA, kEndpointId2, Medium::BLUETOOTH);
  auto configure_intro_ack = [](FakeEndpointChannel* channel) {
    channel->set_read_output(
        ExceptionOr<ByteArray>(ByteArray(parser::ForBwuIntroductionAck())));
  };
  fake_bluetooth_bwu_handler_->set_on_create_channel_callback(
      configure_intro_ack);
  fake_wifi_lan_bwu_handler_->set_on_create_channel_callback(
      configure_intro_ack);

  // First upgrade endpoint 1 from BLE to BLUETOOTH.
  ExceptionOr<OfflineFrame> bt_path_available = parser::FromBytes(
      parser::ForBwuBluetoothPathAvailable(std::string(kServiceIdA), {}));
  ASSERT_TRUE(bt_path_available.ok());
  bwu_manager_->OnIncomingFrame(bt_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> last_write =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write.ok());
  ExceptionOr<OfflineFrame> safe_to_close =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close.ok());
  bwu_manager_->OnIncomingFrame(last_write.result(), std::string(kEndpointId1),
                                &client_, Medium::BLE);
  FlushBwuManager();
  bwu_manager_->OnIncomingFrame(safe_to_close.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> bt_channel =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(bt_channel, nullptr);
  ASSERT_EQ(bt_channel->GetMedium(), Medium::BLUETOOTH);

  // With >1 connected endpoints and support_multiple_bwu_mediums == false,
  // switching the shared medium to WIFI_LAN must be rejected without reverting
  // the shared BLUETOOTH medium, including on subsequent retry frames.
  ExceptionOr<OfflineFrame> wifi_lan_path_available =
      parser::FromBytes(parser::ForBwuWifiLanPathAvailable(
          {ServiceAddress{.address = {'A', 'B', 'C', 'D'}, .port = 1234}}));
  ASSERT_TRUE(wifi_lan_path_available.ok());
  bwu_manager_->OnIncomingFrame(wifi_lan_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> after_first_attempt =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(after_first_attempt, nullptr);
  EXPECT_EQ(after_first_attempt->GetMedium(), Medium::BLUETOOTH);
  EXPECT_THAT(fake_bluetooth_bwu_handler_->handle_revert_calls(), IsEmpty());

  bwu_manager_->OnIncomingFrame(wifi_lan_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  std::shared_ptr<EndpointChannel> after_second_attempt =
      ecm_.GetChannelForEndpoint(kEndpointId1);
  ASSERT_NE(after_second_attempt, nullptr);
  EXPECT_EQ(after_second_attempt->GetMedium(), Medium::BLUETOOTH);
  EXPECT_THAT(fake_bluetooth_bwu_handler_->handle_revert_calls(), IsEmpty());

  UnRegisterChannelForEndpoint(kEndpointId1);
  UnRegisterChannelForEndpoint(kEndpointId2);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetrySkipsLocalUpgradeWhenRoleSwitched) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_lan = true, .wifi_hotspot = true});
  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_role;
  remote_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, remote_role,
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  // Trigger a role switch to the peer, then simulate the peer sending an
  // UPGRADE_PATH_AVAILABLE that fails (transitioning state to kSwitched).
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);
  fake_wifi_hotspot_bwu_handler_->set_on_create_channel_callback(
      [](FakeEndpointChannel* channel) {
        channel->set_read_output(Exception::kTimeout);
      });
  ExceptionOr<OfflineFrame> hotspot_path_available =
      parser::FromBytes(parser::ForBwuWifiHotspotPathAvailable(
          CreateWifiHotspotCredentials(),
          /*supports_disabling_encryption=*/false));
  ASSERT_TRUE(hotspot_path_available.ok());
  bwu_manager_->OnIncomingFrame(hotspot_path_available.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  const size_t frames_before_retry = initial_channel->GetWrittenFrames().size();

  // Retry frame arrives while role is switched: persist WIFI_LAN without
  // starting a conflicting local upgrade.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(initial_channel->GetWrittenFrames().size(), frames_before_retry);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryDeferredDuringBluetoothUpgradeTriggersOnCompletion) {
  ReinitBwuManager(
      BooleanMediumSelector{.bluetooth = true, .wifi_lan = true});
  CreateConnectedEndpoint(kEndpointId1, MediumRole(),
                          BooleanMediumSelector{.bluetooth = true, .ble = true},
                          /*remote_os_type=*/std::nullopt,
                          /*is_incoming_connection=*/true, Medium::BLE);

  // Start BLE -> BLUETOOTH upgrade.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::BLUETOOTH);
  FlushBwuManager();
  ASSERT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Retry frame arrives while BLE -> BLUETOOTH is still in flight: defer it.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLE);
  FlushBwuManager();
  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_THAT(fake_wifi_lan_bwu_handler_->handle_initialize_calls(), IsEmpty());

  FakeEndpointChannel* bt_channel =
      fake_bluetooth_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          fake_bluetooth_bwu_handler_->handle_initialize_calls().size() - 1,
          bwu_manager_.get());
  FlushBwuManager();
  ASSERT_NE(bt_channel, nullptr);

  const size_t prior_frames = bt_channel->GetWrittenFrames().size();
  const size_t prior_reverts =
      fake_bluetooth_bwu_handler_->handle_revert_calls().size();

  // Completing the BLE -> BLUETOOTH upgrade via LAST_WRITE + SAFE_TO_CLOSE
  // reverts BLUETOOTH and triggers the deferred WIFI_LAN upgrade.
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close_frame.ok());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLE);
  FlushBwuManager();

  EXPECT_EQ(fake_bluetooth_bwu_handler_->handle_revert_calls().size(),
            prior_reverts + 1);
  EXPECT_EQ(fake_wifi_lan_bwu_handler_->handle_initialize_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(bt_channel->GetWrittenFrames().size(), prior_frames + 1);
  ExceptionOr<OfflineFrame> upgrade_frame =
      parser::FromBytes(bt_channel->GetWrittenFrames().back());
  ASSERT_TRUE(upgrade_frame.ok());
  EXPECT_EQ(upgrade_frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryDeferredDuringWifiHotspotUpgradeSkipsOnCompletion) {
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_lan = true, .wifi_hotspot = true});
  CreateConnectedEndpoint(
      kEndpointId1, MediumRole(),
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  // Start BLUETOOTH -> WIFI_HOTSPOT upgrade.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1),
                                       Medium::WIFI_HOTSPOT);
  FlushBwuManager();
  ASSERT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Retry frame arrives while the BLUETOOTH -> WIFI_HOTSPOT upgrade is in
  // flight (before the active channel switches to WIFI_HOTSPOT): defer it.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);

  FakeEndpointChannel* hotspot_channel =
      fake_wifi_hotspot_bwu_handler_->NotifyBwuManagerOfIncomingConnection(
          fake_wifi_hotspot_bwu_handler_->handle_initialize_calls().size() - 1,
          bwu_manager_.get());
  FlushBwuManager();
  ASSERT_NE(hotspot_channel, nullptr);

  const size_t prior_frames = hotspot_channel->GetWrittenFrames().size();
  const size_t prior_reverts =
      fake_wifi_hotspot_bwu_handler_->handle_revert_calls().size();

  // Completing on WIFI_HOTSPOT (a high-bandwidth medium) must not revert
  // WIFI_HOTSPOT or trigger a WIFI_LAN upgrade.
  ExceptionOr<OfflineFrame> last_write_frame =
      parser::FromBytes(parser::ForBwuLastWrite());
  ASSERT_TRUE(last_write_frame.ok());
  bwu_manager_->OnIncomingFrame(last_write_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  ExceptionOr<OfflineFrame> safe_to_close_frame =
      parser::FromBytes(parser::ForBwuSafeToClose());
  ASSERT_TRUE(safe_to_close_frame.ok());
  bwu_manager_->OnIncomingFrame(safe_to_close_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_hotspot_bwu_handler_->handle_revert_calls().size(),
            prior_reverts);
  EXPECT_THAT(fake_wifi_lan_bwu_handler_->handle_initialize_calls(), IsEmpty());
  EXPECT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  EXPECT_EQ(hotspot_channel->GetWrittenFrames().size(), prior_frames);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetryDefersDuringRoleSwitchingAndDrainsOnFailure) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_lan = true, .wifi_hotspot = true});
  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_role;
  remote_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, remote_role,
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  // Trigger a role switch (RoleSwitchState::kSwitching).
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);

  // Retry frame arrives while kSwitching: persists WIFI_LAN and defers.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();
  EXPECT_TRUE(client_.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_THAT(fake_wifi_lan_bwu_handler_->handle_initialize_calls(), IsEmpty());
  EXPECT_EQ(initial_channel->GetWrittenFrames().size(), 1u);

  // Peer rejects UPGRADE_PATH_REQUEST with UPGRADE_FAILURE: clears kSwitching
  // and drains the deferred WIFI_LAN retry.
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo hotspot_info;
  hotspot_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_HOTSPOT);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(parser::ForBwuFailure(hotspot_info));
  ASSERT_TRUE(failure_frame.ok());
  bwu_manager_->OnIncomingFrame(failure_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_lan_bwu_handler_->handle_initialize_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 2u);
  ExceptionOr<OfflineFrame> upgrade_frame =
      parser::FromBytes(initial_channel->GetWrittenFrames()[1]);
  ASSERT_TRUE(upgrade_frame.ok());
  EXPECT_EQ(upgrade_frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerTest,
       BandwidthUpgradeRetrySucceedsAfterRoleSwitchFailure) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  ReinitBwuManager(
      BooleanMediumSelector{.wifi_lan = true, .wifi_hotspot = true});
  client_.SetLocalOsType(OsInfo::APPLE);
  MediumRole remote_role;
  remote_role.set_support_wifi_hotspot_host(true);
  FakeEndpointChannel* initial_channel = CreateConnectedEndpoint(
      kEndpointId1, remote_role,
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true},
      /*remote_os_type=*/OsInfo::ANDROID,
      /*is_incoming_connection=*/true);

  // Trigger a role switch (kSwitching), then fail it via UPGRADE_FAILURE.
  bwu_manager_->InitiateBwuForEndpoint(&client_, std::string(kEndpointId1));
  FlushBwuManager();
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 1u);

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo hotspot_info;
  hotspot_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_HOTSPOT);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(parser::ForBwuFailure(hotspot_info));
  ASSERT_TRUE(failure_frame.ok());
  bwu_manager_->OnIncomingFrame(failure_frame.result(),
                                std::string(kEndpointId1), &client_,
                                Medium::BLUETOOTH);
  FlushBwuManager();
  ASSERT_FALSE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Because kSwitching was cleared on UPGRADE_FAILURE, a subsequent retry
  // frame immediately starts WIFI_LAN instead of falsely deferring.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager_->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                &client_, Medium::BLUETOOTH);
  FlushBwuManager();

  EXPECT_EQ(fake_wifi_lan_bwu_handler_->handle_initialize_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager_->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(initial_channel->GetWrittenFrames().size(), 2u);
  ExceptionOr<OfflineFrame> upgrade_frame =
      parser::FromBytes(initial_channel->GetWrittenFrames()[1]);
  ASSERT_TRUE(upgrade_frame.ok());
  EXPECT_EQ(upgrade_frame.result()
                .v1()
                .bandwidth_upgrade_negotiation()
                .upgrade_path_info()
                .medium(),
            BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_LAN);

  UnRegisterChannelForEndpoint(kEndpointId1);
}

TEST_F(BwuManagerBaseTest,
       BandwidthUpgradeRetryCancelsRetryTimerAndResetsBackoff) {
  MediumEnvironment::Instance().Stop();
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});

  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.allow_upgrade_to.wifi_hotspot = true;
  config.bandwidth_upgrade_retry_delay = absl::Seconds(1);
  config.bandwidth_upgrade_retry_max_delay = absl::Seconds(10);
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto fake_wifi_hotspot =
      std::make_unique<FakeBwuHandler>(Medium::WIFI_HOTSPOT);
  handlers.emplace(Medium::WIFI_HOTSPOT, std::move(fake_wifi_hotspot));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions options;
  options.auto_upgrade_bandwidth = false;
  options.allowed =
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true};
  client.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint"),
       .is_incoming_connection = true},
      options, {}, "token");
  client.LocalEndpointAcceptedConnection(std::string(kEndpointId1), {});
  client.RemoteEndpointAcceptedConnection(std::string(kEndpointId1));
  client.OnConnectionAccepted(std::string(kEndpointId1));
  auto channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  FakeEndpointChannel* channel_ptr = channel.get();
  ecm.RegisterChannelForEndpoint(&client, std::string(kEndpointId1),
                                 std::move(channel));

  // Initial WIFI_HOTSPOT attempt fails with no untried mediums, arming the
  // backoff retry timer.
  bwu_manager->InitiateBwuForEndpoint(&client, std::string(kEndpointId1));
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->IsUpgradeOngoing("");
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 1u);

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo hotspot_info;
  hotspot_info.set_medium(
      BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WIFI_HOTSPOT);
  ExceptionOr<OfflineFrame> failure_frame =
      parser::FromBytes(parser::ForBwuFailure(hotspot_info));
  ASSERT_TRUE(failure_frame.ok());
  bwu_manager->OnIncomingFrame(failure_frame.result(),
                               std::string(kEndpointId1), &client,
                               Medium::BLUETOOTH);
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->IsUpgradeOngoing("");
  ASSERT_FALSE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // BANDWIDTH_UPGRADE_RETRY(WIFI_LAN) cancels the armed backoff timer and
  // initiates WIFI_LAN immediately.
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  bwu_manager->OnIncomingFrame(retry_frame, std::string(kEndpointId1), &client,
                               Medium::BLUETOOTH);
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->IsUpgradeOngoing("");
  EXPECT_EQ(fake_wifi_lan_ptr->handle_initialize_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  ASSERT_EQ(channel_ptr->GetWrittenFrames().size(), 2u);

  // Advancing past the prior backoff delay must not fire a duplicate retry.
  MediumEnvironment::Instance().FastForward(absl::Seconds(5));
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->IsUpgradeOngoing("");
  EXPECT_EQ(fake_wifi_lan_ptr->handle_initialize_calls().size(), 1u);
  EXPECT_EQ(channel_ptr->GetWrittenFrames().size(), 2u);

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

TEST_F(BwuManagerBaseTest,
       CancelUpgradesForClient_AbortsTrailingBandwidthUpgradeRetry) {
  const FeatureFlags::Flags original_flags =
      FeatureFlags::GetInstance().GetFlags();
  FeatureFlags::Flags async_flags = original_flags;
  async_flags.enable_async_bandwidth_upgrade = true;
  FeatureFlags::GetMutableInstanceForTesting().SetFlags(async_flags);
  absl::Cleanup restore_flags = [original_flags]() {
    FeatureFlags::GetMutableInstanceForTesting().SetFlags(original_flags);
  };

  auto client_a = std::make_unique<ClientProxy>();
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  Mediums mediums;
  BwuManager::Config config;
  config.allow_upgrade_to.SetAll(false);
  config.allow_upgrade_to.wifi_lan = true;
  config.allow_upgrade_to.wifi_hotspot = true;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers;
  auto fake_wifi_lan = std::make_unique<FakeBwuHandler>(Medium::WIFI_LAN);
  FakeBwuHandler* fake_wifi_lan_ptr = fake_wifi_lan.get();
  handlers.emplace(Medium::WIFI_LAN, std::move(fake_wifi_lan));
  auto fake_wifi_hotspot =
      std::make_unique<FakeBwuHandler>(Medium::WIFI_HOTSPOT);
  FakeBwuHandler* fake_wifi_hotspot_ptr = fake_wifi_hotspot.get();
  handlers.emplace(Medium::WIFI_HOTSPOT, std::move(fake_wifi_hotspot));
  auto bwu_manager = std::make_unique<BwuManager>(mediums, em, ecm,
                                                  std::move(handlers), config);

  ConnectionOptions options_a;
  options_a.auto_upgrade_bandwidth = false;
  options_a.allowed =
      BooleanMediumSelector{.bluetooth = true, .wifi_hotspot = true};
  client_a->OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint a"),
       .is_incoming_connection = true},
      options_a, {}, "token-a");
  client_a->LocalEndpointAcceptedConnection(std::string(kEndpointId1), {});
  client_a->RemoteEndpointAcceptedConnection(std::string(kEndpointId1));
  client_a->OnConnectionAccepted(std::string(kEndpointId1));
  auto initial_channel = std::make_unique<FakeEndpointChannel>(
      Medium::BLUETOOTH, std::string(kServiceIdA));
  FakeEndpointChannel* initial_channel_ptr = initial_channel.get();
  ecm.RegisterChannelForEndpoint(client_a.get(), std::string(kEndpointId1),
                                 std::move(initial_channel));

  bwu_manager->InitiateBwuForEndpoint(client_a.get(), std::string(kEndpointId1),
                                      Medium::WIFI_HOTSPOT);
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));
  fake_wifi_hotspot_ptr->NotifyBwuManagerOfIncomingConnection(
      /*initialize_call_index=*/0, bwu_manager.get());
  ASSERT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  // Enqueue a BANDWIDTH_UPGRADE_RETRY(WIFI_LAN) frame during Pass 1 of
  // CancelUpgradesForClient while `client_id` is in `cancelled_client_ids_`.
  bool triggered = false;
  OfflineFrame retry_frame = CreateBandwidthUpgradeRetryFrame(
      {BandwidthUpgradeRetryFrame::WIFI_LAN});
  initial_channel_ptr->set_on_close_callback(
      [&triggered, bwu_manager = bwu_manager.get(), client = client_a.get(),
       retry_frame]() mutable {
        if (triggered) {
          return;
        }
        triggered = true;
        bwu_manager->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                                     client, Medium::BLUETOOTH);
      });

  bwu_manager->CancelUpgradesForClient(client_a.get());
  EXPECT_TRUE(triggered);
  EXPECT_FALSE(client_a->GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_THAT(fake_wifi_lan_ptr->handle_initialize_calls(), IsEmpty());
  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  client_a.reset();

  // Verify `queued_wifi_lan_retries_` was cleared so a subsequent client
  // connecting with the same endpoint_id can process a WIFI_LAN retry frame.
  ClientProxy client_b;
  ConnectionOptions options_b;
  options_b.auto_upgrade_bandwidth = false;
  options_b.allowed = BooleanMediumSelector{.bluetooth = true};
  client_b.OnConnectionInitiated(
      std::string(kEndpointId1),
      {.remote_endpoint_info = ByteArray("remote endpoint b"),
       .is_incoming_connection = true},
      options_b, {}, "token-b");
  client_b.LocalEndpointAcceptedConnection(std::string(kEndpointId1), {});
  client_b.RemoteEndpointAcceptedConnection(std::string(kEndpointId1));
  client_b.OnConnectionAccepted(std::string(kEndpointId1));
  ecm.RegisterChannelForEndpoint(
      &client_b, std::string(kEndpointId1),
      std::make_unique<FakeEndpointChannel>(Medium::BLUETOOTH,
                                            std::string(kServiceIdA)));
  bwu_manager->InitiateBwuForEndpoint(&client_b, std::string(kEndpointId1));
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->OnIncomingFrame(retry_frame, std::string(kEndpointId1),
                               &client_b, Medium::BLUETOOTH);
  bwu_manager->IsUpgradeOngoing("");
  bwu_manager->IsUpgradeOngoing("");

  EXPECT_TRUE(client_b.GetUpgradeMediums(std::string(kEndpointId1)).wifi_lan);
  EXPECT_EQ(fake_wifi_lan_ptr->handle_initialize_calls().size(), 1u);
  EXPECT_TRUE(bwu_manager->IsUpgradeOngoing(std::string(kEndpointId1)));

  ecm.UnregisterChannelForEndpoint(kEndpointId1,
                                   DisconnectionReason::LOCAL_DISCONNECTION,
                                   SafeDisconnectionResult::kSafeDisconnection);
  bwu_manager->Shutdown();
}

}  // namespace
}  // namespace nearby::connections
