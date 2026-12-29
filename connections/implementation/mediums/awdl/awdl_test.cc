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

#if !defined(_WIN32)
#include "connections/implementation/mediums/awdl/awdl.h"
#endif  // !defined(_WIN32)

#include <memory>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/awdl/awdl_interface.h"  // IWYU pragma: keep
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/implementation/wifi_lan_service_info.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/device.h"
#include "internal/platform/awdl.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/psk_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/nsd_service_info.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

#if !defined(_WIN32)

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

class AwdlTest : public ::testing::TestWithParam<FeatureFlags> {
 protected:
  using DiscoveredServiceCallback = AwdlMedium::DiscoveredServiceCallback;

  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_P(AwdlTest, CanConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  Awdl awdl_client;
  Awdl awdl_server;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  std::unique_ptr<EndpointChannel> channel_for_server;
  EXPECT_TRUE(awdl_server.StartAcceptingConnections(
      service_id, "",
      [&](const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {
        channel_for_server = std::move(channel);
        accept_latch.Notify();
      }));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  awdl_server.StartAdvertising(service_id, nsd_service_info);

  NsdServiceInfo discovered_service_info;
  awdl_client.StartDiscovery(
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
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      awdl_client.Connect(service_id, "", discovered_service_info, &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(awdl_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(awdl_server.StopAdvertising(service_id));
  EXPECT_TRUE(channel_for_server);
  EXPECT_TRUE(channel_for_client_result.has_value());
  EXPECT_TRUE(channel_for_client_result.value());
  env_.Stop();
}

TEST_P(AwdlTest, CanConnectWithPsk) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  Awdl awdl_client;
  Awdl awdl_server;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  api::PskInfo psk_info;
  psk_info.password = "password";
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  std::unique_ptr<EndpointChannel> channel_for_server;
  EXPECT_TRUE(awdl_server.StartAcceptingConnections(
      service_id, "", psk_info,
      [&](const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {
        channel_for_server = std::move(channel);
        accept_latch.Notify();
      }));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  awdl_server.StartAdvertising(service_id, nsd_service_info);

  NsdServiceInfo discovered_service_info;
  awdl_client.StartDiscovery(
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
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      awdl_client.Connect(service_id, discovered_service_info, psk_info, &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(awdl_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(awdl_server.StopAdvertising(service_id));
  EXPECT_TRUE(channel_for_server);
  EXPECT_TRUE(channel_for_client_result.has_value());
  EXPECT_TRUE(channel_for_client_result.value());
  env_.Stop();
}

TEST_P(AwdlTest, CanCancelConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);
  env_.Start();
  Awdl awdl_client;
  Awdl awdl_server;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification accept_latch;

  std::unique_ptr<EndpointChannel> channel_for_server;
  EXPECT_TRUE(awdl_server.StartAcceptingConnections(
      service_id, "",
      [&](const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {
        channel_for_server = std::move(channel);
        accept_latch.Notify();
      }));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  awdl_server.StartAdvertising(service_id, nsd_service_info);

  NsdServiceInfo discovered_service_info;
  awdl_client.StartDiscovery(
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
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      awdl_client.Connect(service_id, "", discovered_service_info, &flag);
  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(awdl_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(awdl_server.StopAdvertising(service_id));
    EXPECT_TRUE(channel_for_server);
    EXPECT_TRUE(channel_for_client_result.has_value());
    EXPECT_TRUE(channel_for_client_result.value());
  } else {
    EXPECT_FALSE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(awdl_server.StopAcceptingConnections(service_id));
    EXPECT_TRUE(awdl_server.StopAdvertising(service_id));
    EXPECT_FALSE(channel_for_server);
    EXPECT_TRUE(channel_for_client_result.has_error());
  }
  env_.Stop();
}

INSTANTIATE_TEST_SUITE_P(ParametrisedAwdlTest, AwdlTest,
                         ::testing::ValuesIn(kTestCases));

TEST_F(AwdlTest, CanConstructValidObject) {
  env_.Start();
  Awdl awdl_a;
  Awdl awdl_b;

  EXPECT_TRUE(awdl_a.IsAvailable());
  EXPECT_TRUE(awdl_b.IsAvailable());
  env_.Stop();
}

TEST_F(AwdlTest, CanStartAdvertising) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", {}));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id, nsd_service_info));
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, StartAdvertisingFailsWithInvalidNsdServiceInfo) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", {}));

  NsdServiceInfo nsd_service_info;
  ErrorOr<bool> result = awdl_a.StartAdvertising(service_id, nsd_service_info);
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_NSD_NOT_AVAILABLE);
  env_.Stop();
}

TEST_F(AwdlTest, StopAdvertisingFailsIfNotAdvertising) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);

  EXPECT_FALSE(awdl_a.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, StartAdvertisingFailsIfAlreadyAdvertising) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", {}));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id, nsd_service_info));
  ErrorOr<bool> result = awdl_a.StartAdvertising(service_id, nsd_service_info);
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                CLIENT_AWDL_DUPLICATE_ADVERTISING);
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, StartAdvertisingFailsIfNotAcceptingConnections) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  ErrorOr<bool> result = awdl_a.StartAdvertising(service_id, nsd_service_info);
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                CLIENT_DUPLICATE_ACCEPTING_AWDL_CONNECTION_REQUEST);
  env_.Stop();
}

TEST_F(AwdlTest, StartAdvertisingUpdatesNsdServiceInfo) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", {}));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id, nsd_service_info));
  EXPECT_FALSE(nsd_service_info.GetServiceType().empty());
  EXPECT_FALSE(nsd_service_info.GetIPAddress().empty());
  EXPECT_GT(nsd_service_info.GetPort(), 0);
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, CanStartAcceptingConnectionsWithPsk) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  api::PskInfo psk_info;
  psk_info.password = "password";

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", psk_info, {}));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id, nsd_service_info));
  EXPECT_EQ(awdl_a.GetCredentials(service_id).password, "password");
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, CanStartMultipleAdvertising) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id_1(kServiceID);
  std::string service_id_2("com.google.location.nearby.apps.test_1");
  std::string service_info_name_1(kServiceInfoName);
  std::string service_info_name_2("ServiceInfoName_1");
  std::string endpoint_info_name(kEndpointName);

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id_1, "", {}));
  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id_2, "", {}));

  NsdServiceInfo nsd_service_info_1;
  nsd_service_info_1.SetServiceName(service_info_name_1);
  nsd_service_info_1.SetTxtRecord(std::string(kEndpointInfoKey),
                                  endpoint_info_name);
  NsdServiceInfo nsd_service_info_2;
  nsd_service_info_2.SetServiceName(service_info_name_2);
  nsd_service_info_2.SetTxtRecord(std::string(kEndpointInfoKey),
                                  endpoint_info_name);
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id_1, nsd_service_info_1));
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id_2, nsd_service_info_2));
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id_1));
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id_2));
  EXPECT_TRUE(awdl_a.StopAcceptingConnections(service_id_1));
  EXPECT_TRUE(awdl_a.StopAcceptingConnections(service_id_2));
  env_.Stop();
}

TEST_F(AwdlTest, StartAcceptingConnectionsFailsWithEmptyServiceId) {
  env_.Start();
  Awdl awdl_a;
  ErrorOr<bool> result = awdl_a.StartAcceptingConnections("", "", {});
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  env_.Stop();
}

TEST_F(AwdlTest, StartAcceptingConnectionsFailsIfAlreadyAccepting) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", {}));
  ErrorOr<bool> result = awdl_a.StartAcceptingConnections(service_id, "", {});
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                CLIENT_DUPLICATE_ACCEPTING_AWDL_CONNECTION_REQUEST);
  awdl_a.StopAcceptingConnections(service_id);
  env_.Stop();
}

TEST_F(AwdlTest, CanStartDiscovery) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id(kServiceID);

  EXPECT_TRUE(awdl_a.StartDiscovery(service_id, DiscoveredServiceCallback{}));
  EXPECT_TRUE(awdl_a.StopDiscovery(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, CanStartMultipleDiscovery) {
  env_.Start();
  Awdl awdl_a;
  std::string service_id_1(kServiceID);
  std::string service_id_2("com.google.location.nearby.apps.test_1");

  EXPECT_TRUE(awdl_a.StartDiscovery(service_id_1, DiscoveredServiceCallback{}));

  EXPECT_TRUE(awdl_a.StartDiscovery(service_id_2, DiscoveredServiceCallback{}));
  EXPECT_TRUE(awdl_a.StopDiscovery(service_id_1));
  EXPECT_TRUE(awdl_a.StopDiscovery(service_id_2));
  env_.Stop();
}

TEST_F(AwdlTest, CanAdvertiseThatOtherMediumDiscover) {
  env_.Start();
  Awdl awdl_a;
  Awdl awdl_b;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification lost_latch;

  awdl_b.StartDiscovery(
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

  EXPECT_TRUE(awdl_a.StartAcceptingConnections(service_id, "", {}));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  EXPECT_TRUE(awdl_a.StartAdvertising(service_id, nsd_service_info));
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(awdl_a.StopAdvertising(service_id));
  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(awdl_b.StopDiscovery(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, CanDiscoverThatOtherMediumAdvertise) {
  env_.Start();
  Awdl awdl_a;
  Awdl awdl_b;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);
  absl::Notification discovered_latch;
  absl::Notification lost_latch;

  EXPECT_TRUE(awdl_b.StartAcceptingConnections(service_id, "", {}));

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  awdl_b.StartAdvertising(service_id, nsd_service_info);

  EXPECT_TRUE(awdl_a.StartDiscovery(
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
  EXPECT_TRUE(awdl_b.StopAdvertising(service_id));
  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(awdl_a.StopDiscovery(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, ConnectToEndpointSucceeds) {
  env_.Start();
  absl::Notification discovered_latch;
  absl::Notification accept_latch;
  std::unique_ptr<EndpointChannel> channel_for_server;
  NsdServiceInfo discovered_service_info;
  Awdl awdl_client;
  Awdl awdl_server;
  ClientProxy client;
  std::string service_id(kServiceID);
  std::string service_info_name(kServiceInfoName);
  std::string endpoint_info_name(kEndpointName);

  ASSERT_TRUE(
      awdl_server
          .StartAcceptingConnections(
              service_id, "server_channel",
              [&](const std::string& service_id,
                  std::unique_ptr<EndpointChannel> channel) {
                channel_for_server = std::move(channel);
                accept_latch.Notify();
              })
          .has_value());

  NsdServiceInfo nsd_service_info;
  nsd_service_info.SetServiceName(service_info_name);
  nsd_service_info.SetTxtRecord(std::string(kEndpointInfoKey),
                                endpoint_info_name);
  ASSERT_TRUE(
      awdl_server.StartAdvertising(service_id, nsd_service_info).has_value());

  ASSERT_TRUE(awdl_client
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
      location::nearby::proto::connections::Medium::AWDL,
      WebRtcState::kConnectable,
      AwdlEndpointInfo{.service_info = discovered_service_info});
  EXPECT_EQ(awdl_client.GetMedium(),
            location::nearby::proto::connections::Medium::AWDL);
  ConnectResult result = awdl_client.ConnectToEndpoint(client, endpoint);

  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::AWDL);
  EXPECT_EQ(result.status, Status{Status::kSuccess});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                DETAIL_SUCCESS);
  ASSERT_NE(result.endpoint_channel, nullptr);
  EXPECT_EQ(result.endpoint_channel->GetMedium(),
            location::nearby::proto::connections::Medium::AWDL);
  EXPECT_EQ(result.endpoint_channel->GetName(), "ABCD");

  EXPECT_TRUE(awdl_client.StopDiscovery(service_id));
  EXPECT_TRUE(awdl_server.StopAcceptingConnections(service_id));
  EXPECT_TRUE(awdl_server.StopAdvertising(service_id));
  env_.Stop();
}

TEST_F(AwdlTest, ConnectToEndpointReturnsErrorOnWrongEndpoint) {
  env_.Start();
  Awdl awdl_client;
  ClientProxy client;

  DiscoveredEndpoint wrong_endpoint(
      "ABCD", ByteArray(std::string(kEndpointName)), std::string(kServiceID),
      location::nearby::proto::connections::Medium::AWDL,
      WebRtcState::kUnconnectable);
  ConnectResult result =
      awdl_client.ConnectToEndpoint(client, wrong_endpoint);
  EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::AWDL);
  EXPECT_EQ(result.status, Status{Status::kError});
  EXPECT_EQ(result.endpoint_channel, nullptr);
  env_.Stop();
}

TEST_F(AwdlTest, ConnectToEndpointReturnsErrorOnFailure) {
  env_.Start();
  Awdl awdl_client;
  ClientProxy client;

  NsdServiceInfo invalid_service_info;
  invalid_service_info.SetServiceName(std::string(kServiceInfoName));
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray(std::string(kEndpointName)), /*service_id=*/"",
      location::nearby::proto::connections::Medium::AWDL,
      WebRtcState::kUnconnectable,
      AwdlEndpointInfo{.service_info = invalid_service_info});
  EXPECT_EQ(awdl_client.GetMedium(),
            location::nearby::proto::connections::Medium::AWDL);
  ConnectResult result = awdl_client.ConnectToEndpoint(client, endpoint);

  EXPECT_EQ(result.medium, location::nearby::proto::connections::Medium::AWDL);
  EXPECT_EQ(result.status, Status{Status::kWifiLanError});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  EXPECT_EQ(result.endpoint_channel, nullptr);
  env_.Stop();
}

TEST_F(AwdlTest, IsPcpEnabledReflectsFeatureFlag) {
  absl::Cleanup reset_flags = [] {
    NearbyFlags::GetInstance().ResetOverridedValues();
  };
  Awdl awdl;
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl, false);
  EXPECT_FALSE(awdl.IsPcpEnabled());
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
  EXPECT_TRUE(awdl.IsPcpEnabled());
}

TEST_F(AwdlTest, StartAndStopPcpAdvertising) {
  absl::Cleanup reset_flags = [] {
    NearbyFlags::GetInstance().ResetOverridedValues();
  };
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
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

  Awdl awdl_server;
  Awdl awdl_client;
  absl::Cleanup stop_env = [this] { env_.Stop(); };

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
      .device_type = NearbyDevice::Type::kPresenceDevice,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      awdl_server.StartPcpAdvertising(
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
            location::nearby::proto::connections::Medium::AWDL);
  EXPECT_TRUE(awdl_server.IsAdvertising(service_id));
  EXPECT_TRUE(awdl_server.IsAcceptingConnections(service_id));

  ASSERT_TRUE(awdl_client
                  .StartDiscovery(
                      service_id,
                      DiscoveredServiceCallback{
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
      location::nearby::proto::connections::Medium::AWDL,
      WebRtcState::kConnectable,
      AwdlEndpointInfo{.service_info = discovered_service_info});
  ConnectResult connect_result =
      awdl_client.ConnectToEndpoint(connecting_client, endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  EXPECT_EQ(accepted_endpoint_info, ByteArray("ABCD"));
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_channel->GetMedium(),
            location::nearby::proto::connections::Medium::AWDL);
  EXPECT_EQ(accepted_channel->GetName(), "ABCD");
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::AWDL);
  EXPECT_EQ(accepted_device_type, NearbyDevice::Type::kPresenceDevice);

  EXPECT_TRUE(awdl_client.StopDiscovery(service_id));
  awdl_server.StopPcpAdvertising(server_client);
  EXPECT_FALSE(awdl_server.IsAdvertising(service_id));
  EXPECT_FALSE(awdl_server.IsAcceptingConnections(service_id));
}

TEST_F(AwdlTest, StartPcpAdvertisingFailsWithInvalidServiceInfo) {
  env_.Start();
  ClientProxy server_client;
  Awdl awdl_server;
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  std::string service_id(kServiceID);
  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "INVALID_TOO_LONG",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      awdl_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_AWDL_ADVERTISE_TO_BYTES_FAILURE);
  EXPECT_FALSE(awdl_server.IsAcceptingConnections(service_id));
}

TEST_F(AwdlTest, StopPcpAdvertisingNoOpsWhenDisabled) {
  absl::Cleanup reset_flags = [] {
    NearbyFlags::GetInstance().ResetOverridedValues();
  };
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
  env_.Start();
  ClientProxy server_client;
  std::string service_id(kServiceID);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});
  Awdl awdl_server;
  absl::Cleanup stop_env = [this] { env_.Stop(); };

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
  };
  ASSERT_TRUE(
      awdl_server
          .StartPcpAdvertising(
              server_client, params,
              [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                 location::nearby::proto::connections::Medium,
                 NearbyDevice::Type) {})
          .has_value());
  ASSERT_TRUE(awdl_server.IsAdvertising(service_id));
  ASSERT_TRUE(awdl_server.IsAcceptingConnections(service_id));

  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl, false);
  awdl_server.StopPcpAdvertising(server_client);
  EXPECT_TRUE(awdl_server.IsAdvertising(service_id));
  EXPECT_TRUE(awdl_server.IsAcceptingConnections(service_id));

  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl, true);
  awdl_server.StopPcpAdvertising(server_client);
  EXPECT_FALSE(awdl_server.IsAdvertising(service_id));
  EXPECT_FALSE(awdl_server.IsAcceptingConnections(service_id));
}

TEST_F(AwdlTest, StartPcpAdvertisingFailsWhenStartAcceptingConnectionsFails) {
  env_.Start();
  ClientProxy server_client;
  Awdl awdl_server;
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  PcpAdvertisingParams params{
      .service_id = "",
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      awdl_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  EXPECT_FALSE(awdl_server.IsAcceptingConnections(""));
}

TEST_F(AwdlTest, StartPcpAdvertisingCleansUpWhenStartAdvertisingFails) {
  env_.Start();
  ClientProxy server_client;
  Awdl awdl_server;
  absl::Cleanup stop_env = [this] { env_.Stop(); };
  std::string service_id(kServiceID);
  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray(std::string(kEndpointName)),
      .pcp = Pcp::kP2pCluster,
  };
  ASSERT_TRUE(
      awdl_server
          .StartPcpAdvertising(
              server_client, params,
              [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                 location::nearby::proto::connections::Medium,
                 NearbyDevice::Type) {})
          .has_value());
  ASSERT_TRUE(awdl_server.IsAdvertising(service_id));
  ASSERT_TRUE(awdl_server.StopAcceptingConnections(service_id));
  ASSERT_FALSE(awdl_server.IsAcceptingConnections(service_id));

  // Starting PCP advertising again starts accepting connections, then fails in
  // StartAdvertising (duplicate) and cleans up the listener.
  ErrorOr<location::nearby::proto::connections::Medium> result =
      awdl_server.StartPcpAdvertising(
          server_client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                CLIENT_AWDL_DUPLICATE_ADVERTISING);
  EXPECT_FALSE(awdl_server.IsAcceptingConnections(service_id));

  EXPECT_TRUE(awdl_server.StopAdvertising(service_id));
}

#endif  // !defined(_WIN32)

// Verifies that AwdlStub reports AWDL operations as unavailable via
// AwdlInterface.
#if defined(_WIN32)
TEST(AwdlWindowsTest, IsStubbedOnWindows) {
  std::unique_ptr<AwdlInterface> awdl_ptr = CreateAwdl();
  ASSERT_NE(awdl_ptr, nullptr);
  AwdlInterface& awdl = *awdl_ptr;

  EXPECT_FALSE(awdl.IsAvailable());

  NsdServiceInfo nsd_service_info;
  ErrorOr<bool> advertise_result =
      awdl.StartAdvertising("service_id", nsd_service_info);
  ASSERT_TRUE(advertise_result.has_error());
  EXPECT_EQ(advertise_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);
  EXPECT_FALSE(awdl.StopAdvertising("service_id"));
  EXPECT_FALSE(awdl.IsAdvertising("service_id"));

  ErrorOr<bool> discover_result = awdl.StartDiscovery("service_id", {});
  ASSERT_TRUE(discover_result.has_error());
  EXPECT_EQ(discover_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);
  EXPECT_FALSE(awdl.StopDiscovery("service_id"));
  EXPECT_FALSE(awdl.IsDiscovering("service_id"));

  ErrorOr<bool> accept_result =
      awdl.StartAcceptingConnections("service_id", "channel_name", {});
  ASSERT_TRUE(accept_result.has_error());
  EXPECT_EQ(accept_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);

  api::PskInfo psk_info;
  ErrorOr<bool> accept_psk_result = awdl.StartAcceptingConnections(
      "service_id", "channel_name", psk_info, {});
  ASSERT_TRUE(accept_psk_result.has_error());
  EXPECT_EQ(accept_psk_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);
  EXPECT_FALSE(awdl.StopAcceptingConnections("service_id"));
  EXPECT_FALSE(awdl.IsAcceptingConnections("service_id"));

  CancellationFlag cancellation_flag;
  ErrorOr<std::unique_ptr<EndpointChannel>> connect_result = awdl.Connect(
      "service_id", "channel_name", nsd_service_info, &cancellation_flag);
  ASSERT_TRUE(connect_result.has_error());
  EXPECT_EQ(connect_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);

  ErrorOr<std::unique_ptr<EndpointChannel>> connect_psk_result = awdl.Connect(
      "service_id", nsd_service_info, psk_info, &cancellation_flag);
  ASSERT_TRUE(connect_psk_result.has_error());
  EXPECT_EQ(connect_psk_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);

  AwdlInterface::AwdlCredential credential = awdl.GetCredentials("service_id");
  EXPECT_TRUE(credential.service_name.empty());
  EXPECT_TRUE(credential.service_type.empty());
  EXPECT_TRUE(credential.password.empty());

  EXPECT_EQ(awdl.CreateBwuHandler(nullptr), nullptr);

  EXPECT_FALSE(awdl.IsPcpEnabled());
  ClientProxy client;
  PcpAdvertisingParams pcp_params{
      .service_id = "service_id",
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> pcp_advertise_result =
      awdl.StartPcpAdvertising(
          client, pcp_params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(pcp_advertise_result.has_error());
  EXPECT_EQ(pcp_advertise_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE);
  awdl.StopPcpAdvertising(client);
}
#endif  // defined(_WIN32)

}  // namespace
}  // namespace nearby::connections
