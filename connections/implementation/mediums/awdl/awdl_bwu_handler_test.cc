// Copyright 2026 Google LLC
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
#include "connections/implementation/mediums/awdl/awdl_bwu_handler.h"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/mediums/awdl/awdl.h"
#include "connections/implementation/mediums/awdl/awdl_endpoint_channel.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/service_id_constants.h"
#include "connections/strategy.h"
#include "internal/platform/awdl.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/awdl.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/implementation/psk_info.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/mock_input_stream.h"
#include "internal/platform/mock_output_stream.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/output_stream.h"

namespace nearby {

class MockAwdlSocket : public api::AwdlSocket {
 public:
  MOCK_METHOD(InputStream&, GetInputStream, (), (override));
  MOCK_METHOD(OutputStream&, GetOutputStream, (), (override));
  MOCK_METHOD(Exception, Close, (), (override));
};

class MockAwdlServerSocket : public api::AwdlServerSocket {
 public:
  MOCK_METHOD(std::string, GetIPAddress, (), (const, override));
  MOCK_METHOD(int, GetPort, (), (const, override));
  MOCK_METHOD(std::unique_ptr<api::AwdlSocket>, Accept, (), (override));
  MOCK_METHOD(Exception, Close, (), (override));
};

class MockAwdlMedium : public api::AwdlMedium {
 public:
  MOCK_METHOD(bool, IsNetworkConnected, (), (const, override));
  MOCK_METHOD(bool, StartAdvertising, (const NsdServiceInfo& nsd_service_info),
              (override));
  MOCK_METHOD(bool, StopAdvertising, (const NsdServiceInfo& nsd_service_info),
              (override));
  MOCK_METHOD(bool, StartDiscovery,
              (const std::string& service_type,
               DiscoveredServiceCallback callback),
              (override));
  MOCK_METHOD(bool, StopDiscovery, (const std::string& service_type),
              (override));
  MOCK_METHOD(std::unique_ptr<api::AwdlSocket>, ConnectToService,
              (const NsdServiceInfo& remote_service_info,
               CancellationFlag* cancellation_flag),
              (override));
  MOCK_METHOD(std::unique_ptr<api::AwdlSocket>, ConnectToService,
              (const NsdServiceInfo& remote_service_info,
               const api::PskInfo& psk_info,
               CancellationFlag* cancellation_flag),
              (override));
  MOCK_METHOD(std::unique_ptr<api::AwdlServerSocket>, ListenForService,
              (int port), (override));
  MOCK_METHOD(std::unique_ptr<api::AwdlServerSocket>, ListenForService,
              (const api::PskInfo& psk_info, int port), (override));
  MOCK_METHOD((std::optional<std::pair<std::int32_t, std::int32_t>>),
              GetDynamicPortRange, (), (override));
};

MockAwdlMedium* awdl_medium_mock = nullptr;

namespace connections {
namespace {

using ::location::nearby::connections::BandwidthUpgradeNegotiationFrame;
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::V1Frame;
using ::location::nearby::proto::connections::OperationResultCode;
using ::testing::_;
using ::testing::ByMove;
using ::protobuf_matchers::EqualsProto;
using ::testing::MockFunction;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::StrictMock;

constexpr absl::string_view kServiceId{"service_id"};
constexpr absl::string_view kEndpointId{"endpoint_id"};
constexpr absl::string_view kServiceName{"awdl_srv"};
constexpr absl::string_view kPassword{"password123"};
constexpr absl::string_view kChannelName{"channel_name"};

std::string ExpectedUpgradeServiceType() {
  return Utils::GenerateServiceType(
      absl::StrCat(WrapInitiatorUpgradeServiceId(kServiceId), "_AWDL"));
}

bool IsUppercaseHexOfLength(absl::string_view value, size_t expected_length) {
  if (value.size() != expected_length) {
    return false;
  }
  for (unsigned char ch : value) {
    if (!std::isdigit(ch) && (ch < 'A' || ch > 'F')) {
      return false;
    }
  }
  return true;
}

std::unique_ptr<MockAwdlServerSocket> CreateStubAwdlServerSocket() {
  auto awdl_server_socket = std::make_unique<MockAwdlServerSocket>();
  EXPECT_CALL(*awdl_server_socket, GetPort()).WillRepeatedly(Return(8080));
  EXPECT_CALL(*awdl_server_socket, Accept()).WillOnce(Return(ByMove(nullptr)));
  EXPECT_CALL(*awdl_server_socket, Close())
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  return awdl_server_socket;
}

class AwdlBwuHandlerTest : public ::testing::Test {
 protected:
  AwdlBwuHandlerTest()
      : handler_(static_cast<Awdl*>(&mediums_.GetAwdl()),
                 incoming_connection_callback_.AsStdFunction()) {}

  void SetUp() override {
    // By default, network is connected.
    ON_CALL(*awdl_medium_mock, IsNetworkConnected())
        .WillByDefault(Return(true));
  }

  Mediums mediums_;
  MockFunction<void(ClientProxy*,
                    std::unique_ptr<BwuHandler::IncomingSocketConnection>)>
      incoming_connection_callback_;
  AwdlBwuHandler handler_;
  MockInputStream mock_input_stream_;
  MockOutputStream mock_output_stream_;
};

TEST_F(AwdlBwuHandlerTest,
       CreateUpgradedEndpointChannel_InvalidCredentials_Fails) {
  ClientProxy client;
  BandwidthUpgradeNegotiationFrame::UpgradePathInfo path_info;
  path_info.mutable_awdl_credentials();  // Empty credentials

  auto result =
      static_cast<BwuHandler*>(&handler_)->CreateUpgradedEndpointChannel(
          &client, "service_id", "endpoint_id", path_info);

  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::CONNECTIVITY_AWDL_INVALID_CREDENTIAL);
}

TEST_F(AwdlBwuHandlerTest, CreateUpgradedEndpointChannel_Success) {
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointId));
  MockInputStream input_stream;
  MockOutputStream output_stream;
  auto awdl_socket = std::make_unique<MockAwdlSocket>();
  EXPECT_CALL(*awdl_socket, GetInputStream())
      .WillRepeatedly(ReturnRef(input_stream));
  EXPECT_CALL(*awdl_socket, GetOutputStream())
      .WillRepeatedly(ReturnRef(output_stream));

  EXPECT_CALL(*awdl_medium_mock, StartDiscovery(_, _))
      .WillOnce([](const std::string& service_type,
                   api::AwdlMedium::DiscoveredServiceCallback callback) {
        NsdServiceInfo service_info;
        service_info.SetServiceName(std::string(kServiceName));
        service_info.SetServiceType(service_type);
        if (callback.service_discovered_cb) {
          NsdServiceInfo service_info_copy = service_info;
          callback.service_discovered_cb(service_info_copy);
        }
        return true;
      });
  EXPECT_CALL(*awdl_medium_mock, StopDiscovery(_))
      .Times(1)
      .WillRepeatedly(Return(true));
  EXPECT_CALL(*awdl_medium_mock, ConnectToService(_, _, _))
      .WillOnce(Return(ByMove(std::move(awdl_socket))));

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_awdl_credentials();
  credentials->set_service_name(kServiceName);
  credentials->set_service_type(ExpectedUpgradeServiceType());
  credentials->set_password(kPassword);

  auto result =
      static_cast<BwuHandler*>(&handler_)->CreateUpgradedEndpointChannel(
          &client, std::string(kServiceId), std::string(kEndpointId),
          path_info);

  EXPECT_TRUE(result.has_value());
  EXPECT_FALSE(mediums_.GetAwdl().IsDiscovering(
      WrapInitiatorUpgradeServiceId(kServiceId)));
}

class AwdlBwuHandlerNormalizedServiceTypeTest
    : public AwdlBwuHandlerTest,
      public ::testing::WithParamInterface<absl::string_view> {};

TEST_P(AwdlBwuHandlerNormalizedServiceTypeTest,
       CreateUpgradedEndpointChannel_NormalizedServiceType_UsesDiscoveredType) {
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointId));
  std::string local_service_type = ExpectedUpgradeServiceType();
  std::string remote_service_type =
      absl::StrCat(absl::StripSuffix(local_service_type, "."), GetParam());
  MockInputStream input_stream;
  MockOutputStream output_stream;
  auto awdl_socket = std::make_unique<MockAwdlSocket>();
  EXPECT_CALL(*awdl_socket, GetInputStream())
      .WillRepeatedly(ReturnRef(input_stream));
  EXPECT_CALL(*awdl_socket, GetOutputStream())
      .WillRepeatedly(ReturnRef(output_stream));

  EXPECT_CALL(*awdl_medium_mock, StartDiscovery(_, _))
      .WillOnce([](const std::string& service_type,
                   api::AwdlMedium::DiscoveredServiceCallback callback) {
        NsdServiceInfo service_info;
        service_info.SetServiceName(std::string(kServiceName));
        service_info.SetServiceType(service_type);
        if (callback.service_discovered_cb) {
          callback.service_discovered_cb(service_info);
        }
        return true;
      });
  EXPECT_CALL(*awdl_medium_mock, StopDiscovery(_))
      .Times(1)
      .WillRepeatedly(Return(true));
  std::string connected_service_type;
  EXPECT_CALL(*awdl_medium_mock, ConnectToService(_, _, _))
      .WillOnce([&](const NsdServiceInfo& remote_service_info,
                    const api::PskInfo&, CancellationFlag*) {
        connected_service_type = remote_service_info.GetServiceType();
        return std::move(awdl_socket);
      });

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_awdl_credentials();
  credentials->set_service_name(kServiceName);
  credentials->set_service_type(remote_service_type);
  credentials->set_password(kPassword);

  auto result =
      static_cast<BwuHandler*>(&handler_)->CreateUpgradedEndpointChannel(
          &client, std::string(kServiceId), std::string(kEndpointId),
          path_info);

  EXPECT_TRUE(result.has_value());
  EXPECT_EQ(connected_service_type, local_service_type);
}

INSTANTIATE_TEST_SUITE_P(Suffixes, AwdlBwuHandlerNormalizedServiceTypeTest,
                         ::testing::Values<absl::string_view>(".LOCAL.",
                                                              ".local", ""));

struct InvalidCredentialTestCase {
  absl::string_view service_name;
  std::optional<absl::string_view> service_type;
  absl::string_view password;
};

class AwdlBwuHandlerInvalidCredentialTest
    : public AwdlBwuHandlerTest,
      public ::testing::WithParamInterface<InvalidCredentialTestCase> {};

TEST_P(
    AwdlBwuHandlerInvalidCredentialTest,
    CreateUpgradedEndpointChannel_InvalidCredentialsOrType_FailsImmediately) {
  const InvalidCredentialTestCase& test_case = GetParam();
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointId));

  EXPECT_CALL(*awdl_medium_mock, StartDiscovery(_, _)).Times(0);
  EXPECT_CALL(*awdl_medium_mock, ConnectToService(_, _, _)).Times(0);

  BandwidthUpgradeNegotiationFrame::UpgradePathInfo path_info;
  auto* credentials = path_info.mutable_awdl_credentials();
  credentials->set_service_name(test_case.service_name);
  credentials->set_service_type(
      test_case.service_type.value_or(ExpectedUpgradeServiceType()));
  credentials->set_password(test_case.password);

  auto result =
      static_cast<BwuHandler*>(&handler_)->CreateUpgradedEndpointChannel(
          &client, std::string(kServiceId), std::string(kEndpointId),
          path_info);

  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            OperationResultCode::CONNECTIVITY_AWDL_INVALID_CREDENTIAL);
}

INSTANTIATE_TEST_SUITE_P(
    InvalidCases, AwdlBwuHandlerInvalidCredentialTest,
    ::testing::Values(
        InvalidCredentialTestCase{.service_name = kServiceName,
                                  .service_type = "_MISMATCH123._tcp.",
                                  .password = kPassword},
        InvalidCredentialTestCase{.service_name = kServiceName,
                                  .service_type = ".local.",
                                  .password = kPassword},
        InvalidCredentialTestCase{.service_name = kServiceName,
                                  .service_type = "",
                                  .password = kPassword},
        InvalidCredentialTestCase{.service_name = "",
                                  .service_type = std::nullopt,
                                  .password = kPassword},
        InvalidCredentialTestCase{.service_name = kServiceName,
                                  .service_type = std::nullopt,
                                  .password = ""}));

TEST_F(AwdlBwuHandlerTest,
       InitializeUpgradedMediumForEndpoint_StartAcceptingConnectionsFails) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointId));

  EXPECT_CALL(*awdl_medium_mock, ListenForService(_, 0))
      .WillOnce(Return(ByMove(nullptr)));

  std::string result = handler_.InitializeUpgradedMediumForEndpoint(
      &client, std::string(kServiceId), std::string(kEndpointId));

  EXPECT_TRUE(result.empty());
  MediumEnvironment::Instance().Stop();
}

TEST_F(AwdlBwuHandlerTest, InitializeUpgradedMediumForEndpoint_Success) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  // The reason for putting ClientProxy inside a C++ { } block so it destructs
  // before the simulated clock is restored. Otherwise, the simulated clock
  // would stopped before ClientProxy went out of scope, causing its destructor
  // to log the session duration using the real system clock. If 1 or more
  // real-world milliseconds elapsed between the test start and test end, this
  // duration evaluated to something > 0.
  {
    ClientProxy client;
    client.AddCancellationFlag(std::string(kEndpointId));
    client.StartedAdvertising(
        std::string(kServiceId), Strategy::kP2pPointToPoint, {}, /*mediums=*/{},
        /*operation_result_with_mediums=*/{},
        AdvertisingOptions{{.strategy = Strategy::kP2pPointToPoint}});

    auto awdl_server_socket = std::make_unique<MockAwdlServerSocket>();
    auto* awdl_server_socket_ptr = awdl_server_socket.get();
    EXPECT_CALL(*awdl_server_socket_ptr, GetPort())
        .WillRepeatedly(Return(8080));
    EXPECT_CALL(*awdl_server_socket_ptr, Accept())
        .WillOnce(Return(ByMove(nullptr)));
    EXPECT_CALL(*awdl_server_socket_ptr, Close())
        .WillRepeatedly(Return(Exception{Exception::kSuccess}));

    EXPECT_CALL(*awdl_medium_mock, ListenForService(_, 0))
        .WillOnce(Return(ByMove(std::move(awdl_server_socket))));

    std::string captured_service_name;
    std::string captured_service_type;
    EXPECT_CALL(*awdl_medium_mock, StartAdvertising(_))
        .WillOnce([&](const NsdServiceInfo& nsd_service_info) {
          captured_service_name = nsd_service_info.GetServiceName();
          captured_service_type = nsd_service_info.GetServiceType();
          return true;
        });

    std::string result = handler_.InitializeUpgradedMediumForEndpoint(
        &client, std::string(kServiceId), std::string(kEndpointId));

    EXPECT_FALSE(result.empty());
    OfflineFrame expected_frame;
    expected_frame.set_version(OfflineFrame::V1);
    expected_frame.mutable_v1()->set_type(
        V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
    auto* bwu_frame =
        expected_frame.mutable_v1()->mutable_bandwidth_upgrade_negotiation();
    bwu_frame->set_event_type(
        BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
    auto* upgrade_path_info = bwu_frame->mutable_upgrade_path_info();
    upgrade_path_info->set_medium(
        BandwidthUpgradeNegotiationFrame::UpgradePathInfo::AWDL);
    upgrade_path_info->set_supports_client_introduction_ack(true);
    upgrade_path_info->set_supports_disabling_encryption(false);
    auto* awdl_credentials = upgrade_path_info->mutable_awdl_credentials();
    awdl_credentials->set_service_name(captured_service_name);
    awdl_credentials->set_service_type(captured_service_type);

    // The password is automatically generated and set in the handle start, we
    // can obtain it from the credential Since we mock StartAcceptingConnections
    // instead of using real awdl, GetPskInfo won't work perfectly. However
    // InitializeUpgradedMediumForEndpoint internally calls
    // parser::ForBwuAwdlPathAvailable which puts the generated password. We
    // will extract it from result directly to build expected frame.
    OfflineFrame result_frame;
    EXPECT_TRUE(result_frame.ParseFromString(result));
    awdl_credentials->set_password(result_frame.v1()
                                       .bandwidth_upgrade_negotiation()
                                       .upgrade_path_info()
                                       .awdl_credentials()
                                       .password());

    EXPECT_THAT(result_frame, EqualsProto(expected_frame));

    handler_.RevertInitiatorState();
  }
  MediumEnvironment::Instance().Stop();
}

TEST_F(AwdlBwuHandlerTest,
       InitializeUpgradedMediumForEndpoint_GeneratesDistinctHexCredentials) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  {
    ClientProxy client;
    client.AddCancellationFlag(std::string(kEndpointId));

    EXPECT_CALL(*awdl_medium_mock, ListenForService(_, 0))
        .WillOnce(Return(ByMove(CreateStubAwdlServerSocket())))
        .WillOnce(Return(ByMove(CreateStubAwdlServerSocket())));
    EXPECT_CALL(*awdl_medium_mock, StartAdvertising(_))
        .Times(2)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*awdl_medium_mock, StopAdvertising(_))
        .Times(2)
        .WillRepeatedly(Return(true));

    std::string first_bytes = handler_.InitializeUpgradedMediumForEndpoint(
        &client, std::string(kServiceId), std::string(kEndpointId));
    handler_.RevertInitiatorState();
    std::string second_bytes = handler_.InitializeUpgradedMediumForEndpoint(
        &client, std::string(kServiceId), std::string(kEndpointId));
    handler_.RevertInitiatorState();

    OfflineFrame first_frame;
    OfflineFrame second_frame;
    ASSERT_TRUE(first_frame.ParseFromString(first_bytes));
    ASSERT_TRUE(second_frame.ParseFromString(second_bytes));
    const auto& first_creds = first_frame.v1()
                                  .bandwidth_upgrade_negotiation()
                                  .upgrade_path_info()
                                  .awdl_credentials();
    const auto& second_creds = second_frame.v1()
                                   .bandwidth_upgrade_negotiation()
                                   .upgrade_path_info()
                                   .awdl_credentials();
    EXPECT_TRUE(IsUppercaseHexOfLength(first_creds.service_name(), 16));
    EXPECT_TRUE(IsUppercaseHexOfLength(second_creds.service_name(), 16));
    EXPECT_TRUE(IsUppercaseHexOfLength(first_creds.password(), 32));
    EXPECT_TRUE(IsUppercaseHexOfLength(second_creds.password(), 32));
    EXPECT_NE(first_creds.service_name(), second_creds.service_name());
    EXPECT_NE(first_creds.password(), second_creds.password());
  }
  MediumEnvironment::Instance().Stop();
}

TEST_F(AwdlBwuHandlerTest, OnIncomingAwdlConnection_Success) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointId));

  auto awdl_server_socket = std::make_unique<MockAwdlServerSocket>();
  auto* awdl_server_socket_ptr = awdl_server_socket.get();
  EXPECT_CALL(*awdl_server_socket_ptr, Close())
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*awdl_server_socket_ptr, Accept())
      .WillOnce([this]() {
        auto awdl_socket = std::make_unique<MockAwdlSocket>();
        EXPECT_CALL(*awdl_socket, GetInputStream())
            .WillRepeatedly(ReturnRef(mock_input_stream_));
        EXPECT_CALL(*awdl_socket, GetOutputStream())
            .WillRepeatedly(ReturnRef(mock_output_stream_));
        return awdl_socket;
      })
      .WillRepeatedly([]() {
        absl::SleepFor(absl::Seconds(5));
        return nullptr;
      });

  EXPECT_CALL(*awdl_medium_mock, ListenForService(_, 0))
      .WillOnce(Return(ByMove(std::move(awdl_server_socket))));
  EXPECT_CALL(*awdl_medium_mock, StartAdvertising(_)).WillOnce(Return(true));

  absl::Notification latch;
  EXPECT_CALL(incoming_connection_callback_, Call(&client, _))
      .WillOnce([&latch](ClientProxy* client,
                         std::unique_ptr<BwuHandler::IncomingSocketConnection>
                             connection) { latch.Notify(); });

  std::string result = handler_.InitializeUpgradedMediumForEndpoint(
      &client, std::string(kServiceId), std::string(kEndpointId));
  EXPECT_FALSE(result.empty());

  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(absl::Seconds(5)));

  handler_.RevertInitiatorState();
  MediumEnvironment::Instance().Stop();
}

TEST_F(AwdlBwuHandlerTest, HandleRevertInitiatorStateForService_Success) {
  MediumEnvironment::Instance().Start({.use_simulated_clock = true});
  ClientProxy client;
  client.AddCancellationFlag(std::string(kEndpointId));

  auto awdl_server_socket = std::make_unique<MockAwdlServerSocket>();
  auto* awdl_server_socket_ptr = awdl_server_socket.get();
  EXPECT_CALL(*awdl_server_socket_ptr, Close())
      .WillRepeatedly(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*awdl_server_socket_ptr, Accept()).WillRepeatedly([]() {
    absl::SleepFor(absl::Seconds(10));
    return nullptr;
  });

  EXPECT_CALL(*awdl_medium_mock, ListenForService(_, 0))
      .WillOnce(Return(ByMove(std::move(awdl_server_socket))));
  EXPECT_CALL(*awdl_medium_mock, StartAdvertising(_)).WillOnce(Return(true));
  EXPECT_CALL(*awdl_medium_mock, StopAdvertising(_)).WillOnce(Return(true));

  handler_.InitializeUpgradedMediumForEndpoint(&client, std::string(kServiceId),
                                               std::string(kEndpointId));

  handler_.RevertInitiatorState();
  MediumEnvironment::Instance().Stop();
}

TEST_F(AwdlBwuHandlerTest, GetUpgradeMedium_ReturnsAwdl) {
  auto* bwu_handler = static_cast<BwuHandler*>(&handler_);
  EXPECT_EQ(bwu_handler->GetUpgradeMedium(),
            location::nearby::proto::connections::Medium::AWDL);
}

TEST_F(AwdlBwuHandlerTest, OnEndpointDisconnect_DoesNotCrash) {
  ClientProxy client;
  auto* bwu_handler = static_cast<BwuHandler*>(&handler_);
  // This method is a no-op, just verifying it doesn't crash.
  bwu_handler->OnEndpointDisconnect(&client, std::string(kEndpointId));
}

class AwdlEndpointChannelTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ON_CALL(*awdl_medium_mock, IsNetworkConnected())
        .WillByDefault(Return(true));
    mock_socket_ = std::make_unique<StrictMock<MockAwdlSocket>>();
    EXPECT_CALL(*mock_socket_, GetInputStream())
        .WillRepeatedly(ReturnRef(mock_input_stream_));
    EXPECT_CALL(*mock_socket_, GetOutputStream())
        .WillRepeatedly(ReturnRef(mock_output_stream_));
  }

  std::unique_ptr<StrictMock<MockAwdlSocket>> mock_socket_;
  StrictMock<MockInputStream> mock_input_stream_;
  StrictMock<MockOutputStream> mock_output_stream_;
  Awdl awdl_medium_;
};

TEST_F(AwdlEndpointChannelTest, CloseImpl_StopsDiscoveryIfOutgoing) {
  EXPECT_CALL(*mock_socket_, Close())
      .WillOnce(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(mock_input_stream_, Close())
      .WillOnce(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(mock_output_stream_, Close())
      .WillOnce(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(*awdl_medium_mock, StartDiscovery(_, _)).WillOnce(Return(true));
  EXPECT_CALL(*awdl_medium_mock, StopDiscovery(_)).WillOnce(Return(true));
  awdl_medium_.StartDiscovery(std::string(kServiceId), {});

  AwdlEndpointChannel channel(
      std::string(kServiceId), std::string(kChannelName),
      AwdlSocket(std::move(mock_socket_)), &awdl_medium_,
      /*is_outgoing=*/true);

  channel.Close(location::nearby::proto::connections::DisconnectionReason::
                    UNKNOWN_DISCONNECTION_REASON);
}

TEST_F(AwdlEndpointChannelTest, CloseImpl_DoesNotStopDiscoveryIfIncoming) {
  EXPECT_CALL(*mock_socket_, Close())
      .WillOnce(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(mock_input_stream_, Close())
      .WillOnce(Return(Exception{Exception::kSuccess}));
  EXPECT_CALL(mock_output_stream_, Close())
      .WillOnce(Return(Exception{Exception::kSuccess}));

  AwdlEndpointChannel channel(
      std::string(kServiceId), std::string(kChannelName),
      AwdlSocket(std::move(mock_socket_)), &awdl_medium_,
      /*is_outgoing=*/false);

  channel.Close(location::nearby::proto::connections::DisconnectionReason::
                    UNKNOWN_DISCONNECTION_REASON);
}

TEST_F(AwdlEndpointChannelTest, EnableMultiplexSocket_CallsSocket) {
  AwdlEndpointChannel channel(
      std::string(kServiceId), std::string(kChannelName),
      AwdlSocket(std::move(mock_socket_)), &awdl_medium_,
      /*is_outgoing=*/true);

  EXPECT_TRUE(channel.EnableMultiplexSocket());
}

}  // namespace
}  // namespace connections
namespace api {

std::unique_ptr<AwdlMedium> ImplementationPlatform::CreateAwdlMedium() {
  auto medium = std::make_unique<MockAwdlMedium>();
  awdl_medium_mock = medium.get();
  return medium;
}

}  // namespace api
}  // namespace nearby

#endif  // !defined(_WIN32)
