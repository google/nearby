// Copyright 2025 Google LLC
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

#if !defined(__APPLE__)
#include "connections/implementation/mediums/wifi_direct/wifi_direct_bwu_handler.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/mediums/wifi_direct/wifi_direct.h"
#include "connections/implementation/offline_frames.h"
#include "connections/strategy.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {
namespace connections {

namespace {
using ::location::nearby::connections::OfflineFrame;
using UpgradePathInfo = ::location::nearby::connections::
    BandwidthUpgradeNegotiationFrame::UpgradePathInfo;
using ::location::nearby::proto::connections::OperationResultCode;
constexpr absl::Duration kWaitDuration = absl::Milliseconds(1000);
constexpr absl::string_view kServiceID{
    "com.google.location.nearby.connections.test"};
constexpr absl::string_view kEndpointID{"WifiDirect_GO"};
}  // namespace

class WifiDirectTest : public testing::Test {
 protected:
  WifiDirectTest() {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        connections::config_package_nearby::nearby_connections_feature::
            kEnableWifiDirect,
        true);
    env_.Start();
  }
  ~WifiDirectTest() override { env_.Stop(); }

  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_F(WifiDirectTest, CanCreateBwuHandler) {
  ClientProxy client;
  Mediums mediums;

  auto handler = std::make_unique<WifiDirectBwuHandler>(
      static_cast<WifiDirect*>(&mediums.GetWifiDirect()), nullptr);

  handler->InitializeUpgradedMediumForEndpoint(&client, std::string(kServiceID),
                                               std::string(kEndpointID));
  handler->RevertInitiatorState();
  SUCCEED();
  handler.reset();
}

TEST_F(WifiDirectTest, WFDGOBWUInit_GCCreateEndpointChannel) {
  absl::Notification start_latch;
  absl::Notification accept_latch;
  std::atomic<bool> accept_notified = false;
  absl::Notification end_latch;

  ClientProxy wifi_direct_go, wifi_direct_gc;
  Mediums mediums_wfd_go, mediums_wfd_gc;
  ExceptionOr<OfflineFrame> upgrade_frame;

  auto wfd_go_bwu_handler = std::make_unique<WifiDirectBwuHandler>(
      static_cast<WifiDirect*>(&mediums_wfd_go.GetWifiDirect()),
      [&](ClientProxy* client,
          std::unique_ptr<BwuHandler::IncomingSocketConnection>
              mutable_connection) {
        LOG(INFO) << "Server socket connection accept call back";
        if (!accept_notified.exchange(true, std::memory_order_acq_rel)) {
          accept_latch.Notify();
        }
        EXPECT_TRUE(end_latch.WaitForNotificationWithTimeout(kWaitDuration));
      });

  SingleThreadExecutor wfd_go_executor;
  wfd_go_executor.Execute([&]() {
    std::string upgrade_path_available_frame =
        wfd_go_bwu_handler->InitializeUpgradedMediumForEndpoint(
            &wifi_direct_go, std::string(kServiceID), std::string(kEndpointID));
    EXPECT_FALSE(upgrade_path_available_frame.empty());

    upgrade_frame = parser::FromBytes(upgrade_path_available_frame);
    start_latch.Notify();
  });

  wifi_direct_gc.AddCancellationFlag(std::string(kEndpointID));
  SingleThreadExecutor wfd_gc_executor;
  // Wait till wifi_direct_go started and then connect to it
  EXPECT_TRUE(start_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_FALSE(mediums_wfd_gc.GetWifiDirect().IsConnectedToGO());
  std::unique_ptr<BwuHandler> wfd_gc_bwu_handler =
      std::make_unique<WifiDirectBwuHandler>(
          static_cast<WifiDirect*>(&mediums_wfd_gc.GetWifiDirect()), nullptr);

  wfd_gc_executor.Execute([&]() {
    UpgradePathInfo upgrade_path_info;
    ErrorOr<std::unique_ptr<EndpointChannel>> result_error =
        wfd_gc_bwu_handler->CreateUpgradedEndpointChannel(
            &wifi_direct_gc, std::string(kServiceID),
            std::string(kEndpointID), upgrade_path_info);
    EXPECT_TRUE(result_error.has_error());

    auto bwu_frame =
        upgrade_frame.result().v1().bandwidth_upgrade_negotiation();

    ErrorOr<std::unique_ptr<EndpointChannel>> result =
        wfd_gc_bwu_handler->CreateUpgradedEndpointChannel(
            &wifi_direct_gc, std::string(kServiceID),
            std::string(kEndpointID), bwu_frame.upgrade_path_info());
    EXPECT_EQ(wfd_gc_bwu_handler->GetUpgradeMedium(),
              location::nearby::proto::connections::Medium::WIFI_DIRECT);

    if (!wifi_direct_gc.GetCancellationFlag(std::string(kEndpointID))
             ->Cancelled()) {
      ASSERT_TRUE(result.has_value());
      std::unique_ptr<EndpointChannel> new_channel = std::move(result.value());
      EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
      EXPECT_EQ(new_channel->GetMedium(),
                location::nearby::proto::connections::Medium::WIFI_DIRECT);
      absl::SleepFor(absl::Milliseconds(100));
      new_channel->Close();
    } else {
      EXPECT_FALSE(result.has_value());
      EXPECT_TRUE(result.has_error());
      EXPECT_EQ(result.error().operation_result_code(),
                OperationResultCode::
                    CLIENT_CANCELLATION_CANCEL_WIFI_DIRECT_OUTGOING_CONNECTION);
      if (!accept_notified.exchange(true, std::memory_order_acq_rel)) {
        accept_latch.Notify();
      }
    }
    EXPECT_TRUE(mediums_wfd_gc.GetWifiDirect().IsConnectedToGO());
    wfd_gc_bwu_handler->RevertResponderState(std::string(kServiceID));
    end_latch.Notify();
  });
  wfd_gc_bwu_handler->OnEndpointDisconnect(&wifi_direct_gc,
                                  std::string(kEndpointID));

  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(end_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_FALSE(mediums_wfd_gc.GetWifiDirect().IsConnectedToGO());
}

TEST_F(WifiDirectTest,
       WFDGOBWUInit_GCCreateEndpointChannel_SsidAuthTypeNotSupported) {
  ClientProxy wifi_direct_gc;
  Mediums mediums_wfd_gc;

  wifi_direct_gc.AddCancellationFlag(std::string(kEndpointID));
  std::unique_ptr<BwuHandler> wfd_gc_bwu_handler =
      std::make_unique<WifiDirectBwuHandler>(
          static_cast<WifiDirect*>(&mediums_wfd_gc.GetWifiDirect()), nullptr);

  std::string upgrade_path_available_frame =
      parser::ForBwuWifiDirectPathAvailable(
          /*ssid=*/"Direct-test-ssid", /*password=*/"12345678", /*port=*/1234,
          /*frequency=*/2412, /*supports_disabling_encryption=*/false,
          /*gateway=*/"192.168.49.1", /*device_name=*/"", /*pin=*/"");
  ExceptionOr<OfflineFrame> upgrade_frame =
      parser::FromBytes(upgrade_path_available_frame);
  ASSERT_TRUE(upgrade_frame.ok());

  auto bwu_frame = upgrade_frame.result().v1().bandwidth_upgrade_negotiation();

  ErrorOr<std::unique_ptr<EndpointChannel>> result =
      wfd_gc_bwu_handler->CreateUpgradedEndpointChannel(
          &wifi_direct_gc, std::string(kServiceID), std::string(kEndpointID),
          bwu_frame.upgrade_path_info());

  EXPECT_FALSE(result.has_value());
  EXPECT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code(),
            OperationResultCode::CONNECTIVITY_WIFI_DIRECT_INVALID_CREDENTIAL);
  EXPECT_FALSE(mediums_wfd_gc.GetWifiDirect().IsConnectedToGO());
}

// Verifies that when the GO comes up but listening for incoming connections
// fails, the BWU initiator stops the GO it started.
TEST_F(WifiDirectTest, ListenFailureStopsGroupOwnerStartedByUpgrade) {
  env_.SetFailWifiDirectListenForService(true);
  ClientProxy client;
  Mediums mediums;
  WifiDirectBwuHandler handler(
      static_cast<WifiDirect*>(&mediums.GetWifiDirect()),
      /*incoming_connection_callback=*/nullptr);

  std::string upgrade_path_available_frame =
      handler.InitializeUpgradedMediumForEndpoint(
          &client, std::string(kServiceID), std::string(kEndpointID));

  EXPECT_TRUE(upgrade_path_available_frame.empty());
  EXPECT_FALSE(mediums.GetWifiDirect().IsGOStarted());
}

// Verifies that a listening failure doesn't stop a GO that was already started
// before the upgrade, e.g. for another in-progress upgrade.
TEST_F(WifiDirectTest, ListenFailureKeepsGroupOwnerStartedBeforeUpgrade) {
  env_.SetFailWifiDirectListenForService(true);
  ClientProxy client;
  Mediums mediums;
  ASSERT_TRUE(mediums.GetWifiDirect().StartWifiDirect());
  WifiDirectBwuHandler handler(
      static_cast<WifiDirect*>(&mediums.GetWifiDirect()),
      /*incoming_connection_callback=*/nullptr);

  std::string upgrade_path_available_frame =
      handler.InitializeUpgradedMediumForEndpoint(
          &client, std::string(kServiceID), std::string(kEndpointID));

  EXPECT_TRUE(upgrade_path_available_frame.empty());
  EXPECT_TRUE(mediums.GetWifiDirect().IsGOStarted());
}

TEST_F(WifiDirectTest,
       InitializeUpgradedMediumForEndpoint_EnforcesEncryptionPolicy) {
  auto initialize_and_check_supports_disabling =
      [](ClientProxy* client) -> std::optional<bool> {
    Mediums mediums;
    WifiDirectBwuHandler handler(
        static_cast<WifiDirect*>(&mediums.GetWifiDirect()),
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

#endif  // !defined(__APPLE__)
