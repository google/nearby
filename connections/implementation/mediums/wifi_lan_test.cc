// Copyright 2020 Google LLC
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

#include "connections/implementation/mediums/wifi_lan.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/implementation/wifi_lan_service_info.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/interop/device.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/upgrade_address_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/wifi_lan.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

using FeatureFlags = FeatureFlags::Flags;

constexpr FeatureFlags kTestCases[] = {
    FeatureFlags{
        .enable_cancellation_flag = true,
    },
    FeatureFlags{
        .enable_cancellation_flag = false,
    },
};

constexpr absl::Duration kWaitDuration = absl::Milliseconds(1000);
constexpr absl::string_view kServiceID{"com.google.location.nearby.apps.test"};
constexpr absl::string_view kServiceInfoName{"ServiceInfoName"};
constexpr absl::string_view kEndpointName{"EndpointName"};
constexpr absl::string_view kEndpointInfoKey{"n"};

class WifiLanTest : public ::testing::TestWithParam<FeatureFlags> {
 protected:
  using DiscoveredServiceCallback = WifiLanMedium::DiscoveredServiceCallback;

  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_P(WifiLanTest, AdvertiseSameServiceNameReusesPort) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  WifiLan wifi_lan_server;
  std::string service_id(kServiceID);

  WifiLanSocket socket_for_server;
  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(std::string(kServiceInfoName));
  wifi_lan_server.StartAdvertising(service_id, nsd_service_info, {});
  api::UpgradeAddressInfo addresses_info =
      wifi_lan_server.GetUpgradeAddressCandidates(service_id);
  wifi_lan_server.StopAdvertising(service_id);
  wifi_lan_server.StopAcceptingConnections(service_id);

  wifi_lan_server.StartAdvertising(service_id, nsd_service_info, {});
  api::UpgradeAddressInfo addresses_info2 =
      wifi_lan_server.GetUpgradeAddressCandidates(service_id);
  EXPECT_EQ(addresses_info.address_candidates.back().port,
            addresses_info2.address_candidates.back().port);
  env_.Stop();
}

TEST_P(WifiLanTest, AdvertiseDifferentServiceNameUsesDifferentPort) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  WifiLan wifi_lan_server;
  std::string service_id(kServiceID);

  WifiLanSocket socket_for_server;
  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(std::string(kServiceInfoName));
  wifi_lan_server.StartAdvertising(service_id, nsd_service_info, {});
  api::UpgradeAddressInfo addresses_info =
      wifi_lan_server.GetUpgradeAddressCandidates(service_id);
  wifi_lan_server.StopAdvertising(service_id);
  wifi_lan_server.StopAcceptingConnections(service_id);

  nsd_service_info.SetServiceName("ServiceInfoName2");
  wifi_lan_server.StartAdvertising(service_id, nsd_service_info, {});
  api::UpgradeAddressInfo addresses_info2 =
      wifi_lan_server.GetUpgradeAddressCandidates(service_id);
  EXPECT_NE(addresses_info.address_candidates.back().port,
            addresses_info2.address_candidates.back().port);
  env_.Stop();
}

TEST_P(WifiLanTest, CanConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  WifiLan wifi_lan_client;
  WifiLan wifi_lan_server;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  WifiLanSocket socket_for_server;
  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  wifi_lan_server.StartAdvertising(
      service_id, nsd_service_info,
      [&](const std::string& service_id, WifiLanSocket socket) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      });

  NsdServiceInfo discovered_service_info;
  wifi_lan_client.StartDiscovery(
      service_id,
      {
          .service_discovered_cb =
              [&discovered_latch, &discovered_service_info](
                  NsdServiceInfo service_info, const std::string& service_id) {
                LOG(INFO) << "Discovered service_info=" << &service_info;
                discovered_service_info = service_info;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  discovered_latch.WaitForNotificationWithTimeout(kWaitDuration);
  ASSERT_TRUE(discovered_service_info.IsValid());

  CancellationFlag flag;
  ErrorOr<WifiLanSocket> socket_for_client_result =
      wifi_lan_client.Connect(service_id, discovered_service_info, &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(wifi_lan_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(wifi_lan_server.StopAdvertising(service_id));
  EXPECT_TRUE(socket_for_server.IsValid());
  EXPECT_TRUE(socket_for_client_result.has_value());
  EXPECT_TRUE(socket_for_client_result.value().IsValid());
  env_.Stop();
}

TEST_P(WifiLanTest, CanCancelConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  WifiLan wifi_lan_client;
  WifiLan wifi_lan_server;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  WifiLanSocket socket_for_server;
  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  wifi_lan_server.StartAdvertising(
      service_id, nsd_service_info,
      [&](const std::string& service_id, WifiLanSocket socket) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      });

  NsdServiceInfo discovered_service_info;
  wifi_lan_client.StartDiscovery(
      service_id,
      {
          .service_discovered_cb =
              [&discovered_latch, &discovered_service_info](
                  NsdServiceInfo service_info, const std::string& service_id) {
                LOG(INFO) << "Discovered service_info=" << &service_info;
                discovered_service_info = service_info;
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
      });
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(discovered_service_info.IsValid());

  CancellationFlag flag(true);
  ErrorOr<WifiLanSocket> socket_for_client_result =
      wifi_lan_client.Connect(service_id, discovered_service_info, &flag);
  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(wifi_lan_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(wifi_lan_server.StopAdvertising(service_id));
    EXPECT_TRUE(socket_for_server.IsValid());
    EXPECT_TRUE(socket_for_client_result.has_value());
    EXPECT_TRUE(socket_for_client_result.value().IsValid());
  } else {
    EXPECT_FALSE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(wifi_lan_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(wifi_lan_server.StopAdvertising(service_id));
    EXPECT_FALSE(socket_for_server.IsValid());
    EXPECT_TRUE(socket_for_client_result.has_error());
  }
  env_.Stop();
}

TEST_P(WifiLanTest, CanConnectWithIpAddressAndPort) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  WifiLan wifi_lan_client;
  WifiLan wifi_lan_server;
  std::string service_id(kServiceID);
  absl::Notification accept_latch;

  WifiLanSocket socket_for_server;
  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(std::string(kServiceInfoName));
  EXPECT_TRUE(wifi_lan_server.StartAdvertising(
      service_id, nsd_service_info,
      [&](const std::string& service_id, WifiLanSocket socket) {
        socket_for_server = std::move(socket);
        accept_latch.Notify();
      }));

  api::UpgradeAddressInfo server_address_info =
      wifi_lan_server.GetUpgradeAddressCandidates(service_id);
  ASSERT_FALSE(server_address_info.address_candidates.empty());
  ASSERT_NE(server_address_info.address_candidates.back().port, 0);

  CancellationFlag flag;
  ErrorOr<WifiLanSocket> socket_for_client_result = wifi_lan_client.Connect(
      service_id, server_address_info.address_candidates.front(), &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(wifi_lan_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(wifi_lan_server.StopAdvertising(service_id));
  EXPECT_TRUE(socket_for_server.IsValid());
  ASSERT_TRUE(socket_for_client_result.has_value());
  EXPECT_TRUE(socket_for_client_result.value().IsValid());
  env_.Stop();
}

INSTANTIATE_TEST_SUITE_P(ParametrisedWifiLanTest, WifiLanTest,
                         ::testing::ValuesIn(kTestCases));

TEST_F(WifiLanTest, CanConstructValidObject) {
  env_.Start();
  WifiLan wifi_lan_a;
  WifiLan wifi_lan_b;

  EXPECT_TRUE(wifi_lan_a.IsAvailable());
  EXPECT_TRUE(wifi_lan_b.IsAvailable());
  env_.Stop();
}

TEST_F(WifiLanTest, CanStartAdvertising) {
  env_.Start();
  WifiLan wifi_lan_a;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(wifi_lan_a.StartAdvertising(service_id, nsd_service_info, {}));
  EXPECT_TRUE(wifi_lan_a.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, CanStartMultipleAdvertising) {
  env_.Start();
  WifiLan wifi_lan_a;
  std::string service_id_1(kServiceID);
  std::string service_id_2("com.google.location.nearby.apps.test_1");
  std::string service_info_name_1(kServiceInfoName);
  std::string service_info_name_2("ServiceInfoName_1");
  std::string endpoint_info_name(kEndpointName);

  NsdServiceInfo nsd_service_info_1;
  nsd_service_info_1.SetServiceName(service_info_name_1);
  nsd_service_info_1.SetTxtRecord(std::string(kEndpointInfoKey),
                                  endpoint_info_name);
  NsdServiceInfo nsd_service_info_2;
  nsd_service_info_2.SetServiceName(service_info_name_2);
  nsd_service_info_2.SetTxtRecord(std::string(kEndpointInfoKey),
                                  endpoint_info_name);
  EXPECT_TRUE(
      wifi_lan_a.StartAdvertising(service_id_1, nsd_service_info_1, {}));
  EXPECT_TRUE(
      wifi_lan_a.StartAdvertising(service_id_2, nsd_service_info_2, {}));
  EXPECT_TRUE(wifi_lan_a.StopAdvertising(service_id_1));
  EXPECT_TRUE(wifi_lan_a.StopAdvertising(service_id_2));
  EXPECT_TRUE(wifi_lan_a.StopAcceptingConnections(service_id_1));
  EXPECT_TRUE(wifi_lan_a.StopAcceptingConnections(service_id_2));
  env_.Stop();
}

TEST_F(WifiLanTest, CanStartDiscovery) {
  env_.Start();
  WifiLan wifi_lan_a;
  std::string service_id(kServiceID);

  EXPECT_TRUE(
      wifi_lan_a.StartDiscovery(service_id, DiscoveredServiceCallback{}));
  EXPECT_TRUE(wifi_lan_a.StopDiscovery(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, CanStartMultipleDiscovery) {
  env_.Start();
  WifiLan wifi_lan_a;
  std::string service_id_1(kServiceID);
  std::string service_id_2("com.google.location.nearby.apps.test_1");

  EXPECT_TRUE(
      wifi_lan_a.StartDiscovery(service_id_1, DiscoveredServiceCallback{}));

  EXPECT_TRUE(
      wifi_lan_a.StartDiscovery(service_id_2, DiscoveredServiceCallback{}));
  EXPECT_TRUE(wifi_lan_a.StopDiscovery(service_id_1));
  EXPECT_TRUE(wifi_lan_a.StopDiscovery(service_id_2));
  env_.Stop();
}

TEST_F(WifiLanTest, CanAdvertiseThatOtherMediumDiscover) {
  env_.Start();
  WifiLan wifi_lan_a;
  WifiLan wifi_lan_b;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification lost_latch;

  wifi_lan_b.StartDiscovery(
      service_id, DiscoveredServiceCallback{
                      .service_discovered_cb =
                          [&discovered_latch](NsdServiceInfo service_info,
                                              const std::string& service_id) {
                            if (!discovered_latch.HasBeenNotified()) {
                              discovered_latch.Notify();
                            }
                          },
                      .service_lost_cb =
                          [&lost_latch](NsdServiceInfo service_info,
                                        const std::string& service_id) {
                            if (!lost_latch.HasBeenNotified()) {
                              lost_latch.Notify();
                            }
                          },
                  });

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(wifi_lan_a.StartAdvertising(service_id, nsd_service_info, {}));
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(wifi_lan_a.StopAdvertising(service_id));
  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(wifi_lan_b.StopDiscovery(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, CanDiscoverThatOtherMediumAdvertise) {
  env_.Start();
  WifiLan wifi_lan_a;
  WifiLan wifi_lan_b;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification lost_latch;

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  wifi_lan_b.StartAdvertising(service_id, nsd_service_info, {});

  EXPECT_TRUE(wifi_lan_a.StartDiscovery(
      service_id, DiscoveredServiceCallback{
                      .service_discovered_cb =
                          [&discovered_latch](NsdServiceInfo service_info,
                                              const std::string& service_id) {
                            if (!discovered_latch.HasBeenNotified()) {
                              discovered_latch.Notify();
                            }
                          },
                      .service_lost_cb =
                          [&lost_latch](NsdServiceInfo service_info,
                                        const std::string& service_id) {
                            if (!lost_latch.HasBeenNotified()) {
                              lost_latch.Notify();
                            }
                          },
                  }));
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(wifi_lan_b.StopAdvertising(service_id));
  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(wifi_lan_a.StopDiscovery(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, ConnectEndpointSucceeds) {
  env_.Start();
  absl::Notification discovered_latch;
  absl::Notification accept_latch;
  WifiLanSocket socket_for_server;
  NsdServiceInfo discovered_service_info;
  WifiLan wifi_lan_client;
  WifiLan wifi_lan_server;
  ClientProxy client;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  ASSERT_TRUE(wifi_lan_server
                  .StartAdvertising(
                      service_id, nsd_service_info,
                      [&](const std::string& service_id, WifiLanSocket socket) {
                        socket_for_server = std::move(socket);
                        accept_latch.Notify();
                      })
                  .has_value());

  ASSERT_TRUE(wifi_lan_client
                  .StartDiscovery(
                      service_id,
                      {
                          .service_discovered_cb =
                              [&](NsdServiceInfo service_info,
                                  const std::string& service_id) {
                                discovered_service_info = service_info;
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_TRUE(discovered_service_info.IsValid());

  client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray(endpoint_info_name), service_id,
      location::nearby::proto::connections::Medium::WIFI_LAN,
      WebRtcState::kConnectable,
      WifiLanEndpointInfo{.service_info = discovered_service_info});
  EXPECT_EQ(wifi_lan_client.GetMedium(),
            location::nearby::proto::connections::Medium::WIFI_LAN);
  ConnectResult result = wifi_lan_client.ConnectToEndpoint(client, endpoint);

  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(result.status, Status{Status::kSuccess});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                DETAIL_SUCCESS);
  ASSERT_NE(result.endpoint_channel, nullptr);
  EXPECT_EQ(result.endpoint_channel->GetMedium(),
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(result.endpoint_channel->GetName(), "ABCD");

  EXPECT_TRUE(wifi_lan_client.StopDiscovery(service_id));
  EXPECT_TRUE(wifi_lan_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(wifi_lan_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, ConnectEndpointReturnsErrorOnWrongEndpoint) {
  env_.Start();
  WifiLan wifi_lan_client;
  ClientProxy client;

  DiscoveredEndpoint wrong_endpoint(
      "ABCD", ByteArray(std::string(kEndpointName)), std::string(kServiceID),
      location::nearby::proto::connections::Medium::WIFI_LAN,
      WebRtcState::kUnconnectable);
  ConnectResult wrong_result =
      wifi_lan_client.ConnectToEndpoint(client, wrong_endpoint);
  EXPECT_EQ(wrong_result.medium,
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(wrong_result.status, Status{Status::kError});
  EXPECT_EQ(wrong_result.endpoint_channel, nullptr);
  env_.Stop();
}

TEST_F(WifiLanTest, ConnectEndpointReturnsWifiLanErrorOnFailure) {
  env_.Start();
  WifiLan wifi_lan_client;
  ClientProxy client;

  NsdServiceInfo invalid_service_info;
  invalid_service_info.SetServiceName(std::string(kServiceInfoName));
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray(std::string(kEndpointName)), /*service_id=*/"",
      location::nearby::proto::connections::Medium::WIFI_LAN,
      WebRtcState::kUnconnectable,
      WifiLanEndpointInfo{.service_info = invalid_service_info});
  EXPECT_EQ(wifi_lan_client.GetMedium(),
            location::nearby::proto::connections::Medium::WIFI_LAN);
  ConnectResult result = wifi_lan_client.ConnectToEndpoint(client, endpoint);

  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(result.status, Status{Status::kWifiLanError});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  EXPECT_EQ(result.endpoint_channel, nullptr);
  env_.Stop();
}

TEST_F(WifiLanTest, StartAndStopPcpAdvertising) {
  env_.Start();
  ClientProxy server_client;
  ClientProxy connecting_client;
  std::string service_id(kServiceID);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});

  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  ByteArray accepted_endpoint_info;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type accepted_device_type = NearbyDevice::Type::kUnknownDevice;
  absl::Notification discovered_latch;
  NsdServiceInfo discovered_service_info;

  WifiLan wifi_lan_server;
  WifiLan wifi_lan_client;
  absl::Cleanup stop_env = [this] { env_.Stop(); };

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
      .device_type = NearbyDevice::Type::kConnectionsDevice,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      wifi_lan_server.StartPcpAdvertising(
          server_client, params,
          [&accepted_client, &accepted_endpoint_info, &accepted_channel,
           &accepted_medium, &accepted_device_type, &incoming_latch](
              ClientProxy* client, ByteArray remote_endpoint_info,
              std::unique_ptr<EndpointChannel> channel,
              location::nearby::proto::connections::Medium medium,
              NearbyDevice::Type device_type) {
            accepted_client = client;
            accepted_endpoint_info = std::move(remote_endpoint_info);
            accepted_channel = std::move(channel);
            accepted_medium = medium;
            accepted_device_type = device_type;
            if (!incoming_latch.HasBeenNotified()) {
              incoming_latch.Notify();
            }
          });
  ASSERT_TRUE(start_result.has_value());
  EXPECT_EQ(start_result.value(),
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_TRUE(wifi_lan_server.IsAdvertising(service_id));
  EXPECT_TRUE(wifi_lan_server.IsAcceptingConnections(service_id));

  ASSERT_TRUE(wifi_lan_client
                  .StartDiscovery(
                      service_id,
                      {
                          .service_discovered_cb =
                              [&discovered_service_info, &discovered_latch](
                                  NsdServiceInfo service_info,
                                  const std::string&) {
                                discovered_service_info = service_info;
                                if (!discovered_latch.HasBeenNotified()) {
                                  discovered_latch.Notify();
                                }
                              },
                      })
                  .has_value());
  ASSERT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));

  WifiLanServiceInfo parsed_service_info(discovered_service_info);
  ASSERT_TRUE(parsed_service_info.IsValid());
  EXPECT_EQ(parsed_service_info.GetVersion(), WifiLanServiceInfo::Version::kV1);
  EXPECT_EQ(parsed_service_info.GetPcp(), Pcp::kP2pCluster);
  EXPECT_EQ(parsed_service_info.GetEndpointId(), "ABCD");
  EXPECT_EQ(parsed_service_info.GetServiceIdHash(),
            Utils::Sha256Hash(service_id,
                              WifiLanServiceInfo::kServiceIdHashLength));
  EXPECT_EQ(parsed_service_info.GetEndpointInfo(),
            ByteArray(std::string(kEndpointName)));
  EXPECT_EQ(parsed_service_info.GetWebRtcState(), WebRtcState::kConnectable);

  connecting_client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray(std::string(kEndpointName)), service_id,
      location::nearby::proto::connections::Medium::WIFI_LAN,
      WebRtcState::kConnectable,
      WifiLanEndpointInfo{.service_info = discovered_service_info});
  ConnectResult connect_result =
      wifi_lan_client.ConnectToEndpoint(connecting_client, endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  EXPECT_EQ(accepted_endpoint_info, ByteArray("ABCD"));
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_channel->GetServiceId(), service_id);
  EXPECT_EQ(accepted_channel->GetName(), "ABCD");
  EXPECT_EQ(accepted_channel->GetMedium(),
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(accepted_device_type, NearbyDevice::Type::kConnectionsDevice);

  EXPECT_TRUE(wifi_lan_client.StopDiscovery(service_id));
  wifi_lan_server.StopPcpAdvertising(server_client);
  EXPECT_FALSE(wifi_lan_server.IsAdvertising(service_id));
  EXPECT_FALSE(wifi_lan_server.IsAcceptingConnections(service_id));
}

TEST_F(WifiLanTest, StartPcpAdvertisingFailsWhenAlreadyAdvertising) {
  env_.Start();
  ClientProxy server_client;
  std::string service_id(kServiceID);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});
  WifiLan wifi_lan_server;
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
  };
  ASSERT_TRUE(
      wifi_lan_server
          .StartPcpAdvertising(
              server_client, params,
              [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                 location::nearby::proto::connections::Medium,
                 NearbyDevice::Type) {})
          .has_value());

  ErrorOr<location::nearby::proto::connections::Medium> duplicate_result =
      wifi_lan_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(duplicate_result.has_error());
  EXPECT_EQ(duplicate_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                CLIENT_WIFI_LAN_DUPLICATE_ADVERTISING);

  wifi_lan_server.StopPcpAdvertising(server_client);
}

TEST_F(WifiLanTest, StartPcpAdvertisingFailsWithInvalidServiceInfo) {
  env_.Start();
  WifiLan wifi_lan_server;
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  ClientProxy server_client;
  PcpAdvertisingParams params{
      .service_id = std::string(kServiceID),
      .local_endpoint_id = "INVALID_TOO_LONG",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      wifi_lan_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_WIFI_LAN_ADVERTISE_TO_BYTES_FAILURE);
}

TEST_F(WifiLanTest, IsListeningAllowedMatchesOptions) {
  WifiLan wifi_lan;
  v3::ConnectionListeningOptions options;
  options.enable_wlan_listening = true;
  EXPECT_TRUE(wifi_lan.IsListeningAllowed(options));
  options.enable_wlan_listening = false;
  EXPECT_FALSE(wifi_lan.IsListeningAllowed(options));
}

TEST_F(WifiLanTest, StartAndStopPcpListening) {
  env_.Start();
  ClientProxy server_client;
  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  ByteArray accepted_endpoint_info;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type accepted_device_type = NearbyDevice::Type::kUnknownDevice;

  WifiLan wifi_lan_server;
  WifiLan wifi_lan_client;
  std::string service_id(kServiceID);
  v3::ConnectionListeningOptions options;
  options.enable_wlan_listening = true;
  options.listening_endpoint_type = NearbyDevice::Type::kPresenceDevice;
  server_client.StartedListeningForIncomingConnections(
      service_id, Strategy::kP2pCluster, {}, options);

  PcpListeningParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .options = options,
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      start_result = wifi_lan_server.StartPcpListening(
          server_client, params,
          [&accepted_client, &accepted_endpoint_info, &accepted_channel,
           &accepted_medium, &accepted_device_type, &incoming_latch](
              ClientProxy* client, ByteArray remote_endpoint_info,
              std::unique_ptr<EndpointChannel> channel,
              location::nearby::proto::connections::Medium medium,
              NearbyDevice::Type device_type) {
            accepted_client = client;
            accepted_endpoint_info = std::move(remote_endpoint_info);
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
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_TRUE(wifi_lan_server.IsAcceptingConnections(service_id));

  // Starting listening a second time while already accepting returns nullopt.
  EXPECT_EQ(wifi_lan_server.StartPcpListening(
                server_client, params,
                [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                   location::nearby::proto::connections::Medium,
                   NearbyDevice::Type) {}),
            std::nullopt);

  // Register the listening server socket with the g3 fake MediumEnvironment so
  // wifi_lan_client.Connect() can resolve the server medium by IP/port.
  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(std::string(kServiceInfoName));
  ASSERT_TRUE(
      wifi_lan_server.StartAdvertising(service_id, nsd_service_info, {})
          .has_value());

  api::UpgradeAddressInfo address_info =
      wifi_lan_server.GetUpgradeAddressCandidates(service_id);
  ASSERT_FALSE(address_info.address_candidates.empty());
  CancellationFlag cancellation_flag;
  ErrorOr<WifiLanSocket> client_socket = wifi_lan_client.Connect(
      service_id, address_info.address_candidates[0], &cancellation_flag);
  ASSERT_TRUE(client_socket.has_value());

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  EXPECT_EQ(accepted_endpoint_info, ByteArray("ABCD"));
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(accepted_device_type, NearbyDevice::Type::kPresenceDevice);

  client_socket.value().Close();
  accepted_channel->Close();
  EXPECT_TRUE(wifi_lan_server.StopAdvertising(service_id));
  wifi_lan_server.StopPcpListening(server_client);
  EXPECT_FALSE(wifi_lan_server.IsAcceptingConnections(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, StartPcpListeningReturnsErrorWithEmptyServiceId) {
  env_.Start();
  WifiLan wifi_lan;
  ClientProxy client;
  PcpListeningParams params{
      .service_id = "",
      .local_endpoint_id = "ABCD",
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      wifi_lan.StartPcpListening(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_error());
  EXPECT_EQ(result->error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  EXPECT_FALSE(wifi_lan.IsAcceptingConnections(""));
  env_.Stop();
}

TEST_F(WifiLanTest, StopPcpListeningIsNoOpWhenNotAccepting) {
  env_.Start();
  WifiLan wifi_lan;
  ClientProxy client;
  const std::string service_id(kServiceID);
  v3::ConnectionListeningOptions options;
  options.enable_wlan_listening = true;
  client.StartedListeningForIncomingConnections(
      service_id, Strategy::kP2pCluster, {}, options);

  ASSERT_FALSE(wifi_lan.IsAcceptingConnections(service_id));
  wifi_lan.StopPcpListening(client);
  EXPECT_FALSE(wifi_lan.IsAcceptingConnections(service_id));
  env_.Stop();
}

TEST_F(WifiLanTest, StartAndStopPcpDiscoveryFindsAndLosesEndpoint) {
  env_.Start();
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  ClientProxy server_client;
  ClientProxy discovery_client;
  WifiLan wifi_lan_server;
  WifiLan wifi_lan_client;
  const std::string service_id(kServiceID);
  discovery_client.StartedDiscovery(service_id, Strategy::kP2pCluster, {}, {},
                                    {});

  absl::Notification found_latch;
  absl::Notification lost_latch;
  std::shared_ptr<DiscoveredEndpoint> found_endpoint;
  std::string lost_endpoint_id;

  PcpDiscoveryParams discovery_params{
      .service_id = service_id,
      .pcp = Pcp::kP2pCluster,
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      start_result = wifi_lan_client.StartPcpDiscovery(
          discovery_client, discovery_params,
          {
              .on_endpoint_found =
                  [&found_endpoint, &found_latch](
                      ClientProxy*,
                      std::shared_ptr<DiscoveredEndpoint> endpoint) {
                    found_endpoint = std::move(endpoint);
                    if (!found_latch.HasBeenNotified()) {
                      found_latch.Notify();
                    }
                  },
              .on_endpoint_lost =
                  [&lost_endpoint_id, &lost_latch](
                      ClientProxy*, const DiscoveredEndpoint& endpoint) {
                    lost_endpoint_id = endpoint.endpoint_id;
                    if (!lost_latch.HasBeenNotified()) {
                      lost_latch.Notify();
                    }
                  },
              .post_task = [](const std::string&,
                              absl::AnyInvocable<void()> task) { task(); },
          });
  ASSERT_TRUE(start_result.has_value());
  ASSERT_TRUE(start_result->has_value());
  EXPECT_EQ(start_result->value(),
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_TRUE(wifi_lan_client.IsDiscovering(service_id));

  PcpAdvertisingParams adv_params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
  };
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});
  ASSERT_TRUE(wifi_lan_server
                  .StartPcpAdvertising(
                      server_client, adv_params,
                      [](ClientProxy*, ByteArray,
                         std::unique_ptr<EndpointChannel>,
                         location::nearby::proto::connections::Medium,
                         NearbyDevice::Type) {})
                  .has_value());

  ASSERT_TRUE(found_latch.WaitForNotificationWithTimeout(kWaitDuration));
  ASSERT_NE(found_endpoint, nullptr);
  EXPECT_EQ(found_endpoint->endpoint_id, "ABCD");
  EXPECT_EQ(found_endpoint->endpoint_info, ByteArray("endpoint_info"));
  EXPECT_EQ(found_endpoint->service_id, service_id);
  EXPECT_EQ(found_endpoint->medium,
            location::nearby::proto::connections::Medium::WIFI_LAN);
  EXPECT_EQ(found_endpoint->web_rtc_state, WebRtcState::kConnectable);
  EXPECT_TRUE(
      std::holds_alternative<WifiLanEndpointInfo>(found_endpoint->medium_info));

  wifi_lan_server.StopPcpAdvertising(server_client);
  ASSERT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(lost_endpoint_id, "ABCD");

  wifi_lan_client.StopPcpDiscovery(discovery_client, service_id);
  EXPECT_FALSE(wifi_lan_client.IsDiscovering(service_id));
}

TEST_F(WifiLanTest, StartPcpDiscoveryReturnsErrorWithEmptyServiceId) {
  env_.Start();
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  WifiLan wifi_lan;
  ClientProxy client;
  PcpDiscoveryParams params{
      .service_id = "",
      .pcp = Pcp::kP2pCluster,
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      wifi_lan.StartPcpDiscovery(
          client, params,
          {
              .on_endpoint_found =
                  [](ClientProxy*, std::shared_ptr<DiscoveredEndpoint>) {},
              .on_endpoint_lost =
                  [](ClientProxy*, const DiscoveredEndpoint&) {},
              .post_task = [](const std::string&,
                              absl::AnyInvocable<void()> task) { task(); },
          });
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_error());
  EXPECT_EQ(result->error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  EXPECT_FALSE(wifi_lan.IsDiscovering(""));
}

}  // namespace
}  // namespace nearby::connections
