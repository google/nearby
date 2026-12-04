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

#include "connections/implementation/mediums/wifi_hotspot/wifi_hotspot_bwu_handler.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/offline_frames.h"
#include "connections/listeners.h"
#include "connections/strategy.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/flags/nearby_platform_feature_flags.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/service_address.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/wifi_credential.h"
#include "internal/platform/wifi_hotspot.h"

namespace nearby {
namespace connections {

namespace {
using ::location::nearby::connections::OfflineFrame;
using UpgradePathInfo = ::location::nearby::connections::
    BandwidthUpgradeNegotiationFrame::UpgradePathInfo;
using ::location::nearby::proto::connections::OperationResultCode;
constexpr absl::Duration kWaitDuration = absl::Milliseconds(1000);
constexpr absl::string_view kServiceID{"com.google.location.nearby.apps.test"};
constexpr absl::string_view kEndpointID{"Hotspot_Server"};
}  // namespace

class WifiHotspotTest : public testing::Test {
 protected:
  WifiHotspotTest() { env_.Start(); }
  ~WifiHotspotTest() override { env_.Stop(); }
  void SetUp() override {
    nearby::NearbyFlags::GetInstance().OverrideInt64FlagValue(
        platform::config_package_nearby::nearby_platform_feature::
            kWifiHotspotConnectionIntervalMillis,
        1);
  }
  void TearDown() override {
    nearby::NearbyFlags::GetInstance().ResetOverridedValues();
  }

  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_F(WifiHotspotTest, CanCreateBwuHandler) {
  ClientProxy client;
  Mediums mediums;

  auto handler = std::make_unique<WifiHotspotBwuHandler>(
      &mediums.GetWifiHotspot(), nullptr);

  handler->InitializeUpgradedMediumForEndpoint(&client, std::string(kServiceID),
                                               std::string(kEndpointID));
  handler->RevertInitiatorState();
  SUCCEED();
  handler.reset();
}

// Verifies that WifiHotspotBwuHandler in the Client (STA) role can join a
// remote peer's SoftAP and establish an upgraded WIFI_HOTSPOT EndpointChannel.
TEST_F(WifiHotspotTest, ClientStaRoleJoinsRemoteSoftApIndependently) {
  // Stand up a remote SoftAP at the platform layer to decouple the STA test
  // from local WifiHotspot SoftAP availability.
  WifiHotspotMedium remote_ap_medium;
  ASSERT_TRUE(remote_ap_medium.StartWifiHotspot());
  WifiHotspotServerSocket server_socket = remote_ap_medium.ListenForService();
  ASSERT_TRUE(server_socket.IsValid());

  HotspotCredentials* remote_credentials = remote_ap_medium.GetCredential();
  ASSERT_NE(remote_credentials, nullptr);
  server_socket.PopulateHotspotCredentials(*remote_credentials);
  ASSERT_FALSE(remote_credentials->GetAddressCandidates().empty());

  absl::Notification accept_latch;
  WifiHotspotSocket accepted_socket;
  SingleThreadExecutor server_executor;
  absl::Cleanup cleanup = [&server_socket, &accepted_socket,
                           &remote_ap_medium]() {
    server_socket.Close();
    if (accepted_socket.IsValid()) {
      accepted_socket.Close();
    }
    remote_ap_medium.StopWifiHotspot();
  };
  server_executor.Execute([&server_socket, &accepted_socket, &accept_latch]() {
    accepted_socket = server_socket.Accept();
    if (accepted_socket.IsValid()) {
      accept_latch.Notify();
    }
  });

  ClientProxy client_sta;
  client_sta.AddCancellationFlag(std::string(kEndpointID));
  Mediums mediums_sta;
  WifiHotspotBwuHandler sta_handler(&mediums_sta.GetWifiHotspot(), nullptr);

  UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_wifi_hotspot_credentials();
  credentials->set_ssid(remote_credentials->GetSSID());
  credentials->set_password(remote_credentials->GetPassword());
  for (const ServiceAddress& candidate :
       remote_credentials->GetAddressCandidates()) {
    ServiceAddressToProto(candidate, *(credentials->add_address_candidates()));
    if (candidate.address.size() == 4) {
      credentials->set_port(candidate.port);
    }
  }
  if (!credentials->has_port()) {
    credentials->set_port(remote_credentials->GetAddressCandidates()[0].port);
  }

  ErrorOr<std::unique_ptr<EndpointChannel>> result =
      sta_handler.CreateUpgradedEndpointChannel(
          &client_sta, std::string(kServiceID), std::string(kEndpointID),
          path_info);
  ASSERT_TRUE(result.has_value());
  std::unique_ptr<EndpointChannel> channel = std::move(result.value());
  ASSERT_NE(channel, nullptr);
  EXPECT_EQ(channel->GetMedium(),
            location::nearby::proto::connections::Medium::WIFI_HOTSPOT);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(mediums_sta.GetWifiHotspot().IsConnectedToHotspot());

  channel->Close();
  sta_handler.RevertResponderState(std::string(kServiceID));
  EXPECT_FALSE(mediums_sta.GetWifiHotspot().IsConnectedToHotspot());
}

// Verifies that WifiHotspotBwuHandler in the Client (STA) role returns
// CONNECTIVITY_WIFI_HOTSPOT_LEGACY_STA_CONNECTION_FAILURE and leaves the STA
// disconnected when the remote SoftAP is unreachable.
TEST_F(WifiHotspotTest, ClientStaRoleFailsWhenRemoteSoftApUnreachable) {
  ClientProxy client_sta;
  client_sta.AddCancellationFlag(std::string(kEndpointID));
  Mediums mediums_sta;
  WifiHotspotBwuHandler sta_handler(&mediums_sta.GetWifiHotspot(), nullptr);

  UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_wifi_hotspot_credentials();
  credentials->set_ssid("UnreachableHotspot_SSID");
  credentials->set_password("12345678");
  credentials->set_gateway("192.168.43.1");
  credentials->set_port(8080);

  ErrorOr<std::unique_ptr<EndpointChannel>> result =
      sta_handler.CreateUpgradedEndpointChannel(
          &client_sta, std::string(kServiceID), std::string(kEndpointID),
          path_info);
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::
                CONNECTIVITY_WIFI_HOTSPOT_LEGACY_STA_CONNECTION_FAILURE);
  EXPECT_FALSE(mediums_sta.GetWifiHotspot().IsConnectedToHotspot());
}

// Verifies that when an endpoint cancellation flag is triggered after STA joins
// the remote SoftAP, CreateUpgradedEndpointChannel aborts with
// CLIENT_CANCELLATION_CANCEL_WIFI_HOTSPOT_OUTGOING_CONNECTION and
// RevertResponderState cleanly disconnects from the SoftAP.
TEST_F(WifiHotspotTest, ClientStaRoleRevertsCleanlyWhenCancelledMidUpgrade) {
  WifiHotspotMedium remote_ap_medium;
  ASSERT_TRUE(remote_ap_medium.StartWifiHotspot());
  absl::Cleanup cleanup = [&]() { remote_ap_medium.StopWifiHotspot(); };

  HotspotCredentials* remote_credentials = remote_ap_medium.GetCredential();
  ASSERT_NE(remote_credentials, nullptr);

  ClientProxy client_sta;
  client_sta.AddCancellationFlag(std::string(kEndpointID));
  // Cancel the endpoint before socket connection completes.
  client_sta.CancelEndpoint(std::string(kEndpointID));

  Mediums mediums_sta;
  WifiHotspotBwuHandler sta_handler(&mediums_sta.GetWifiHotspot(), nullptr);

  UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_wifi_hotspot_credentials();
  credentials->set_ssid(remote_credentials->GetSSID());
  credentials->set_password(remote_credentials->GetPassword());
  credentials->set_gateway("192.168.43.1");
  credentials->set_port(8080);

  ErrorOr<std::unique_ptr<EndpointChannel>> result =
      sta_handler.CreateUpgradedEndpointChannel(
          &client_sta, std::string(kServiceID), std::string(kEndpointID),
          path_info);
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::
                CLIENT_CANCELLATION_CANCEL_WIFI_HOTSPOT_OUTGOING_CONNECTION);

  sta_handler.RevertResponderState(std::string(kServiceID));
  EXPECT_FALSE(mediums_sta.GetWifiHotspot().IsConnectedToHotspot());
}

TEST_F(WifiHotspotTest, SoftAPBWUInit_STACreateEndpointChannel) {
  absl::Notification start_latch;
  absl::Notification accept_latch;
  std::atomic<bool> accept_notified = false;
  absl::Notification end_latch;

  ClientProxy client_hotspot_ap, client_hotspot_sta;
  Mediums mediums_HS_ap, mediums_HS_sta;
  ExceptionOr<OfflineFrame> upgrade_frame;

  auto handler_1 = std::make_unique<WifiHotspotBwuHandler>(
      &mediums_HS_ap.GetWifiHotspot(),
      [&](ClientProxy* client,
          std::unique_ptr<BwuHandler::IncomingSocketConnection>
              mutable_connection) {
        LOG(INFO) << "Server socket connection accept call back";
        if (!accept_notified.exchange(true, std::memory_order_acq_rel)) {
          accept_latch.Notify();
        }
        EXPECT_TRUE(end_latch.WaitForNotificationWithTimeout(kWaitDuration));
      });

  // client_hotspot_ap works as Hotspot SoftAP
  SingleThreadExecutor server_executor;
  server_executor.Execute([&]() {
    std::string upgrade_path_available_frame =
        handler_1->InitializeUpgradedMediumForEndpoint(
            &client_hotspot_ap, std::string(kServiceID),
            std::string(kEndpointID));
    EXPECT_FALSE(upgrade_path_available_frame.empty());

    upgrade_frame = parser::FromBytes(upgrade_path_available_frame);
    start_latch.Notify();
  });

  client_hotspot_sta.AddCancellationFlag(std::string(kEndpointID));
  // client_hotspot_sta works as Hotspot STA which will connect to
  // client_hotspot_ap
  SingleThreadExecutor client_executor;
  // Wait till client_hotspot_ap started as hotspot and then connect to it
  EXPECT_TRUE(start_latch.WaitForNotificationWithTimeout(kWaitDuration));
  std::unique_ptr<BwuHandler> handler_2 =
      std::make_unique<WifiHotspotBwuHandler>(&mediums_HS_sta.GetWifiHotspot(),
                                              nullptr);

  client_executor.Execute([&]() {
    UpgradePathInfo upgrade_path_info;
    ErrorOr<std::unique_ptr<EndpointChannel>> result_error =
        handler_2->CreateUpgradedEndpointChannel(
            &client_hotspot_sta, std::string(kServiceID),
            std::string(kEndpointID), upgrade_path_info);
    EXPECT_TRUE(result_error.has_error());

    auto bwu_frame =
        upgrade_frame.result().v1().bandwidth_upgrade_negotiation();

    ErrorOr<std::unique_ptr<EndpointChannel>> result =
        handler_2->CreateUpgradedEndpointChannel(
            &client_hotspot_sta, std::string(kServiceID),
            std::string(kEndpointID), bwu_frame.upgrade_path_info());
    EXPECT_EQ(handler_2->GetUpgradeMedium(),
              location::nearby::proto::connections::Medium::WIFI_HOTSPOT);

    if (!client_hotspot_sta.GetCancellationFlag(std::string(kEndpointID))
             ->Cancelled()) {
      ASSERT_TRUE(result.has_value());
      std::unique_ptr<EndpointChannel> new_channel = std::move(result.value());
      EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
      EXPECT_EQ(new_channel->GetMedium(),
                location::nearby::proto::connections::Medium::WIFI_HOTSPOT);
      absl::SleepFor(absl::Milliseconds(100));
      new_channel->Close();
    } else {
      EXPECT_FALSE(result.has_value());
      EXPECT_TRUE(result.has_error());
      EXPECT_EQ(
          result.error().operation_result_code(),
          OperationResultCode::
              CLIENT_CANCELLATION_CANCEL_WIFI_HOTSPOT_OUTGOING_CONNECTION);
      if (!accept_notified.exchange(true, std::memory_order_acq_rel)) {
        accept_latch.Notify();
      }
    }
    EXPECT_TRUE(mediums_HS_sta.GetWifiHotspot().IsConnectedToHotspot());
    handler_2->RevertResponderState(std::string(kServiceID));
    end_latch.Notify();
  });
  handler_2->OnEndpointDisconnect(&client_hotspot_sta,
                                  std::string(kEndpointID));

  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(end_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_FALSE(mediums_HS_sta.GetWifiHotspot().IsConnectedToHotspot());
}

TEST_F(WifiHotspotTest, CreateUpgradedEndpointChannel_RejectGatewayPort0) {
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointID));
  Mediums mediums;
  WifiHotspotBwuHandler handler(&mediums.GetWifiHotspot(), nullptr);

  UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_wifi_hotspot_credentials();
  credentials->set_ssid("SSID");
  credentials->set_password("password");
  credentials->set_gateway("192.168.43.1");

  // Port 0
  credentials->set_port(0);
  auto result = handler.CreateUpgradedEndpointChannel(
      &client, std::string(kServiceID), std::string(kEndpointID), path_info);
  EXPECT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::CONNECTIVITY_WIFI_HOTSPOT_INVALID_CREDENTIAL);

  // Port > 65535
  credentials->set_port(65536);
  result = handler.CreateUpgradedEndpointChannel(
      &client, std::string(kServiceID), std::string(kEndpointID), path_info);
  EXPECT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::CONNECTIVITY_WIFI_HOTSPOT_INVALID_CREDENTIAL);

  // Port < 0
  credentials->set_port(-1);
  result = handler.CreateUpgradedEndpointChannel(
      &client, std::string(kServiceID), std::string(kEndpointID), path_info);
  EXPECT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::CONNECTIVITY_WIFI_HOTSPOT_INVALID_CREDENTIAL);
}

TEST_F(WifiHotspotTest, CreateUpgradedEndpointChannel_ClientRejectsJoin) {
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointID));
  std::vector<ClientEvent> events;
  client.RegisterEventHandler([&events](const ClientEvent& event) {
    events.push_back(event);
    return false;
  });
  Mediums mediums;
  WifiHotspotBwuHandler handler(&mediums.GetWifiHotspot(), nullptr);

  UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_wifi_hotspot_credentials();
  credentials->set_ssid("DIRECT-SSID");
  credentials->set_password("password");
  credentials->set_gateway("192.168.43.1");
  credentials->set_port(1234);

  auto result = handler.CreateUpgradedEndpointChannel(
      &client, std::string(kServiceID), std::string(kEndpointID), path_info);

  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::
                CLIENT_CANCELLATION_CANCEL_WIFI_HOTSPOT_OUTGOING_CONNECTION);
  EXPECT_FALSE(mediums.GetWifiHotspot().IsConnectedToHotspot());
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events[0].endpoint_id, kEndpointID);
  const auto* prompt =
      std::get_if<ClientEvent::JoinHotspotPrompt>(&events[0].data);
  ASSERT_NE(prompt, nullptr);
  EXPECT_EQ(prompt->ssid, "DIRECT-SSID");
}

// Verifies that when the SoftAP comes up but listening for incoming connections
// fails, the BWU initiator stops the SoftAP it started.
TEST_F(WifiHotspotTest, ListenFailureStopsHotspotStartedByUpgrade) {
  env_.SetFailWifiHotspotListenForService(true);
  ClientProxy client;
  Mediums mediums;
  WifiHotspotBwuHandler handler(&mediums.GetWifiHotspot(),
                                /*incoming_connection_callback=*/nullptr);

  std::string upgrade_path_available_frame =
      handler.InitializeUpgradedMediumForEndpoint(
          &client, std::string(kServiceID), std::string(kEndpointID));

  EXPECT_TRUE(upgrade_path_available_frame.empty());
  EXPECT_FALSE(mediums.GetWifiHotspot().IsHotspotStarted());
}

// Verifies that a listening failure doesn't stop a SoftAP that was already
// started before the upgrade, e.g. for another in-progress upgrade.
TEST_F(WifiHotspotTest, ListenFailureKeepsHotspotStartedBeforeUpgrade) {
  env_.SetFailWifiHotspotListenForService(true);
  ClientProxy client;
  Mediums mediums;
  ASSERT_TRUE(mediums.GetWifiHotspot().StartWifiHotspot());
  WifiHotspotBwuHandler handler(&mediums.GetWifiHotspot(),
                                /*incoming_connection_callback=*/nullptr);

  std::string upgrade_path_available_frame =
      handler.InitializeUpgradedMediumForEndpoint(
          &client, std::string(kServiceID), std::string(kEndpointID));

  EXPECT_TRUE(upgrade_path_available_frame.empty());
  EXPECT_TRUE(mediums.GetWifiHotspot().IsHotspotStarted());
}

TEST_F(WifiHotspotTest,
       InitializeUpgradedMediumForEndpoint_EnforcesEncryptionPolicy) {
  auto initialize_and_check_supports_disabling =
      [](ClientProxy* client) -> std::optional<bool> {
    Mediums mediums;
    WifiHotspotBwuHandler handler(&mediums.GetWifiHotspot(),
                                  /*incoming_connection_callback=*/nullptr);
    std::string frame_bytes = handler.InitializeUpgradedMediumForEndpoint(
        client, std::string(kServiceID), std::string(kEndpointID));
    handler.RevertInitiatorState();
    ExceptionOr<OfflineFrame> frame = parser::FromBytes(frame_bytes);
    if (!frame.ok()) {
      return std::nullopt;
    }
    return frame.result()
        .v1()
        .bandwidth_upgrade_negotiation()
        .upgrade_path_info()
        .supports_disabling_encryption();
  };

  ClientProxy cluster_client;
  cluster_client.StartedAdvertising(
      std::string(kServiceID), Strategy::kP2pPointToPoint, {}, /*mediums=*/{},
      /*operation_result_with_mediums=*/{},
      AdvertisingOptions{{.strategy = Strategy::kP2pPointToPoint}});
  cluster_client.OnConnectionInitiated(
      std::string(kEndpointID), {},
      ConnectionOptions{{.strategy = Strategy::kP2pCluster}}, {}, "");
  EXPECT_EQ(initialize_and_check_supports_disabling(&cluster_client), false);

  ClientProxy point_to_point_client;
  point_to_point_client.OnConnectionInitiated(
      std::string(kEndpointID), {},
      ConnectionOptions{{.strategy = Strategy::kP2pPointToPoint}}, {}, "");
  EXPECT_EQ(initialize_and_check_supports_disabling(&point_to_point_client),
            true);
}

}  // namespace connections
}  // namespace nearby
