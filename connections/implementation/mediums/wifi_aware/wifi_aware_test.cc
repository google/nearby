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

#include "connections/implementation/mediums/wifi_aware/wifi_aware.h"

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
#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/service_id_constants.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/implementation/wifi_lan_service_info.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/device.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/wifi_aware_service_info.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

using ::testing::ElementsAre;
using ::testing::EndsWith;
using ::testing::IsEmpty;
using ::testing::MatchesRegex;
using ::testing::Not;

constexpr char kServiceId[] = "A";

// The name is what the remote device (possibly Android) subscribes to and what
// an iOS client declares in its Info.plist, so pin the exact derivation:
//   "_" + UPPERHEX(SHA-256(service_id + "_AWARE")[0:6]) + "._tcp"
TEST(WifiAwareTest, GenerateServiceNameIsPinned) {
  // SHA-256("A_AWARE") = 93d474a2a379...
  EXPECT_EQ(WifiAware::GenerateServiceName("A"), "_93D474A2A379._tcp");
  // SHA-256("A_UPGRADE_AWARE") = 646124107dd7...; the bandwidth upgrade form.
  EXPECT_EQ(WifiAware::GenerateServiceName("A_UPGRADE"), "_646124107DD7._tcp");
}

// Apple's WiFiAwareServices keys and Android's NAN service names have no
// trailing dot, unlike the mDNS service types.
TEST(WifiAwareTest, GenerateServiceNameHasNoTrailingDot) {
  EXPECT_THAT(WifiAware::GenerateServiceName(kServiceId),
              MatchesRegex("_[0-9A-F]{12}\\._tcp"));
  EXPECT_THAT(WifiAware::GenerateServiceName(kServiceId), Not(EndsWith(".")));
}

TEST(WifiAwareTest, GenerateServiceNameDiffersFromWifiLanServiceType) {
  const std::string wifi_lan_type = Utils::GenerateServiceType(kServiceId);
  EXPECT_NE(WifiAware::GenerateServiceName(kServiceId),
            wifi_lan_type.substr(0, wifi_lan_type.size() - 1));
}

// The initiator derives the name from the upgrade service ID it is handed; the
// responder only has the plain service ID and wraps it itself. Both must land
// on the same name.
TEST(WifiAwareTest, GenerateServiceNameAgreesBetweenInitiatorAndResponder) {
  const std::string upgrade_service_id =
      WrapInitiatorUpgradeServiceId(kServiceId);
  EXPECT_EQ(WifiAware::GenerateServiceName(upgrade_service_id),
            WifiAware::GenerateServiceName(
                WrapInitiatorUpgradeServiceId(kServiceId)));
  EXPECT_NE(WifiAware::GenerateServiceName(upgrade_service_id),
            WifiAware::GenerateServiceName(kServiceId));
}

TEST(WifiAwareTest, ConnectToEndpointReturnsErrorOnWrongEndpoint) {
  WifiAware wifi_aware;
  ClientProxy client;
  DiscoveredEndpoint wrong_endpoint(
      "ABCD", ByteArray("endpoint_info"), kServiceId,
      location::nearby::proto::connections::Medium::WIFI_AWARE_R4,
      WebRtcState::kUnconnectable);

  EXPECT_EQ(wifi_aware.GetMedium(),
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  ConnectResult result = wifi_aware.ConnectToEndpoint(client, wrong_endpoint);
  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_EQ(result.status, Status{Status::kError});
  EXPECT_EQ(result.endpoint_channel, nullptr);
}

TEST(WifiAwareTest, ConnectToEndpointReturnsWifiAwareErrorWhenUnavailable) {
  WifiAware wifi_aware;
  ClientProxy client;
  WifiAwareServiceInfo service_info;
  service_info.SetServiceName("service_name");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), kServiceId,
      location::nearby::proto::connections::Medium::WIFI_AWARE_R4,
      WebRtcState::kUnconnectable,
      WifiAwareEndpointInfo{.service_info = service_info});

  ConnectResult result = wifi_aware.ConnectToEndpoint(client, endpoint);
  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_EQ(result.status, Status{Status::kWifiAwareError});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE);
  EXPECT_EQ(result.endpoint_channel, nullptr);
}

TEST(WifiAwareTest, IsPcpEnabledRequiresBothFlags) {
  absl::Cleanup reset_flags = [] {
    NearbyFlags::GetInstance().ResetOverridedValues();
  };
  WifiAware wifi_aware;
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwarePcp, true);
  EXPECT_FALSE(wifi_aware.IsPcpEnabled());

  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwarePcp,
      false);
  EXPECT_FALSE(wifi_aware.IsPcpEnabled());

  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwarePcp, true);
  EXPECT_TRUE(wifi_aware.IsPcpEnabled());
}

TEST(WifiAwareTest, StartPcpAdvertisingFailsWithInvalidServiceInfo) {
  WifiAware wifi_aware;
  ClientProxy client;
  PcpAdvertisingParams params{
      .service_id = kServiceId,
      .local_endpoint_id = "INVALID_TOO_LONG",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      wifi_aware.StartPcpAdvertising(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_WIFI_AWARE_ADVERTISE_TO_BYTES_FAILURE);
}

TEST(WifiAwareTest, StartPcpAdvertisingReturnsErrorWhenUnavailable) {
  WifiAware wifi_aware;
  ClientProxy client;
  PcpAdvertisingParams params{
      .service_id = kServiceId,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      wifi_aware.StartPcpAdvertising(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE);
}

class StubEndpointChannel final : public EndpointChannel {
 public:
  explicit StubEndpointChannel(std::string name) : name_(std::move(name)) {}

  ExceptionOr<ByteArray> Read() override { return {Exception::kFailed}; }
  ExceptionOr<ByteArray> ReadWithTimeout(absl::Duration) override {
    return {Exception::kFailed};
  }
  Exception Write(absl::string_view) override { return {Exception::kFailed}; }
  Exception WriteWithTimeout(absl::string_view, absl::Duration) override {
    return {Exception::kFailed};
  }
  void Close() override {}
  void Close(location::nearby::proto::connections::DisconnectionReason)
      override {}
  void Close(location::nearby::proto::connections::DisconnectionReason,
             nearby::analytics::SafeDisconnectionResult) override {}
  bool IsClosed() const override { return false; }
  std::string GetType() const override { return "WIFI_AWARE"; }
  std::string GetServiceId() const override { return kServiceId; }
  std::string GetName() const override { return name_; }
  location::nearby::proto::connections::Medium GetMedium() const override {
    return location::nearby::proto::connections::Medium::WIFI_AWARE_R4;
  }
  location::nearby::proto::connections::ConnectionTechnology GetTechnology()
      const override {
    return location::nearby::proto::connections::ConnectionTechnology::
        CONNECTION_TECHNOLOGY_UNKNOWN_TECHNOLOGY;
  }
  location::nearby::proto::connections::ConnectionBand GetBand()
      const override {
    return location::nearby::proto::connections::ConnectionBand::
        CONNECTION_BAND_UNKNOWN_BAND;
  }
  int GetFrequency() const override { return 0; }
  int GetTryCount() const override { return 0; }
  int GetMaxTransmitPacketSize() const override { return 0; }
  void EnableEncryption(std::shared_ptr<EncryptionContext>) override {}
  void DisableEncryption() override {}
  bool IsEncrypted() override { return false; }
  ExceptionOr<ByteArray> TryDecrypt(const ByteArray&) override {
    return {Exception::kFailed};
  }
  bool IsPaused() const override { return false; }
  void Pause() override {}
  void Resume() override {}
  absl::Time GetLastReadTimestamp() const override { return absl::UnixEpoch(); }
  absl::Time GetLastWriteTimestamp() const override {
    return absl::UnixEpoch();
  }
  uint32_t GetNextKeepAliveSeqNo() const override { return 0; }
  void SetAnalyticsRecorder(analytics::AnalyticsRecorder*,
                            const std::string&) override {}
  void SetLocalEndpointId(const std::string&) override {}
  std::string GetLocalEndpointId() const override { return ""; }

 private:
  std::string name_;
};

class StubbedWifiAware : public WifiAware {
 public:
  ErrorOr<bool> StartAdvertising(
      const std::string& service_id, absl::string_view channel_name,
      const WifiAwareServiceInfo& wifi_aware_service_info,
      AcceptedConnectionCallback callback) override {
    started_service_id_ = service_id;
    started_channel_name_ = std::string(channel_name);
    started_service_info_ = wifi_aware_service_info;
    accepted_callback_ = std::move(callback);
    return {true};
  }

  bool StopAdvertising(const std::string& service_id) override {
    stopped_advertising_service_ids_.push_back(service_id);
    return true;
  }

  bool StopAcceptingConnections(const std::string& service_id) override {
    accepting_service_ids_.erase(service_id);
    stopped_accepting_service_ids_.push_back(service_id);
    return true;
  }

  ErrorOr<bool> StartAcceptingConnections(
      const std::string& service_id, absl::string_view channel_name,
      AcceptedConnectionCallback callback) override {
    if (start_accepting_error_.has_value()) {
      return {*start_accepting_error_};
    }
    accepting_service_ids_.insert(service_id);
    started_service_id_ = service_id;
    started_channel_name_ = std::string(channel_name);
    accepted_callback_ = std::move(callback);
    return {true};
  }

  void set_start_accepting_error(std::optional<Error> error) {
    start_accepting_error_ = error;
  }

  bool IsAcceptingConnections(const std::string& service_id) override {
    return accepting_service_ids_.contains(service_id);
  }

  const std::string& started_service_id() const { return started_service_id_; }
  const std::string& started_channel_name() const {
    return started_channel_name_;
  }
  const WifiAwareServiceInfo& started_service_info() const {
    return started_service_info_;
  }
  AcceptedConnectionCallback& accepted_callback() { return accepted_callback_; }
  const std::vector<std::string>& stopped_advertising_service_ids() const {
    return stopped_advertising_service_ids_;
  }
  const std::vector<std::string>& stopped_accepting_service_ids() const {
    return stopped_accepting_service_ids_;
  }

 private:
  std::string started_service_id_;
  std::string started_channel_name_;
  WifiAwareServiceInfo started_service_info_;
  AcceptedConnectionCallback accepted_callback_;
  std::vector<std::string> stopped_advertising_service_ids_;
  std::vector<std::string> stopped_accepting_service_ids_;
  absl::flat_hash_set<std::string> accepting_service_ids_;
  std::optional<Error> start_accepting_error_;
};

TEST(WifiAwareTest, StartPcpAdvertisingSuccessForwardsIncomingConnection) {
  ClientProxy* received_client = nullptr;
  ByteArray received_endpoint_info;
  std::unique_ptr<EndpointChannel> received_channel;
  location::nearby::proto::connections::Medium received_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type received_device_type = NearbyDevice::Type::kUnknownDevice;

  StubbedWifiAware wifi_aware;
  ClientProxy client;
  PcpAdvertisingParams params{
      .service_id = kServiceId,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
      .device_type = NearbyDevice::Type::kPresenceDevice,
  };

  ErrorOr<location::nearby::proto::connections::Medium> result =
      wifi_aware.StartPcpAdvertising(
          client, params,
          [&received_client, &received_endpoint_info, &received_channel,
           &received_medium, &received_device_type](
              ClientProxy* cb_client, ByteArray remote_endpoint_info,
              std::unique_ptr<EndpointChannel> channel,
              location::nearby::proto::connections::Medium medium,
              NearbyDevice::Type device_type) {
            received_client = cb_client;
            received_endpoint_info = std::move(remote_endpoint_info);
            received_channel = std::move(channel);
            received_medium = medium;
            received_device_type = device_type;
          });
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(),
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_EQ(wifi_aware.started_service_id(), kServiceId);
  EXPECT_EQ(wifi_aware.started_channel_name(), "ABCD");
  ASSERT_TRUE(wifi_aware.started_service_info().IsValid());
  WifiLanServiceInfo parsed_service_info(
      static_cast<NsdServiceInfo>(wifi_aware.started_service_info()));
  ASSERT_TRUE(parsed_service_info.IsValid());
  EXPECT_EQ(parsed_service_info.GetVersion(), WifiLanServiceInfo::Version::kV1);
  EXPECT_EQ(parsed_service_info.GetPcp(), Pcp::kP2pCluster);
  EXPECT_EQ(parsed_service_info.GetEndpointId(), "ABCD");
  EXPECT_EQ(parsed_service_info.GetServiceIdHash(),
            Utils::Sha256Hash(kServiceId,
                              WifiLanServiceInfo::kServiceIdHashLength));
  EXPECT_EQ(parsed_service_info.GetEndpointInfo(), ByteArray("endpoint_info"));
  EXPECT_EQ(parsed_service_info.GetWebRtcState(), WebRtcState::kConnectable);
  ASSERT_TRUE(wifi_aware.accepted_callback());

  wifi_aware.accepted_callback()(
      kServiceId, std::make_unique<StubEndpointChannel>("REMOTE_CHANNEL"));
  EXPECT_EQ(received_client, &client);
  EXPECT_EQ(received_endpoint_info, ByteArray("REMOTE_CHANNEL"));
  EXPECT_NE(received_channel, nullptr);
  EXPECT_EQ(received_medium,
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_EQ(received_device_type, NearbyDevice::Type::kPresenceDevice);
}

TEST(WifiAwareTest, StopPcpAdvertisingRespectsEnableWifiAwareFlag) {
  absl::Cleanup reset_flags = [] {
    NearbyFlags::GetInstance().ResetOverridedValues();
  };
  StubbedWifiAware wifi_aware;
  ClientProxy client;
  client.StartedAdvertising(kServiceId, Strategy::kP2pCluster, {}, {}, {});

  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      false);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwarePcp, true);
  wifi_aware.StopPcpAdvertising(client);
  EXPECT_TRUE(wifi_aware.stopped_advertising_service_ids().empty());
  EXPECT_TRUE(wifi_aware.stopped_accepting_service_ids().empty());

  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwarePcp,
      false);
  wifi_aware.StopPcpAdvertising(client);
  EXPECT_THAT(wifi_aware.stopped_advertising_service_ids(),
              ElementsAre(kServiceId));
  EXPECT_THAT(wifi_aware.stopped_accepting_service_ids(),
              ElementsAre(kServiceId));
}

TEST(WifiAwareTest, IsListeningAllowedMatchesOptions) {
  StubbedWifiAware wifi_aware;
  v3::ConnectionListeningOptions options;
  options.enable_wifi_aware_listening = true;
  EXPECT_TRUE(wifi_aware.IsListeningAllowed(options));
  options.enable_wifi_aware_listening = false;
  EXPECT_FALSE(wifi_aware.IsListeningAllowed(options));
}

TEST(WifiAwareTest, StartAndStopPcpListeningForwardsIncomingConnection) {
  StubbedWifiAware wifi_aware;
  ClientProxy client;
  v3::ConnectionListeningOptions options;
  options.enable_wifi_aware_listening = true;
  options.listening_endpoint_type = NearbyDevice::Type::kPresenceDevice;
  client.StartedListeningForIncomingConnections(
      kServiceId, Strategy::kP2pCluster, {}, options);

  PcpListeningParams params{
      .service_id = kServiceId,
      .local_endpoint_id = "ABCD",
      .options = options,
  };

  ClientProxy* received_client = nullptr;
  ByteArray received_endpoint_info;
  std::unique_ptr<EndpointChannel> received_channel;
  location::nearby::proto::connections::Medium received_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type received_device_type = NearbyDevice::Type::kUnknownDevice;

  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      wifi_aware.StartPcpListening(
          client, params,
          [&](ClientProxy* cb_client, ByteArray remote_endpoint_info,
              std::unique_ptr<EndpointChannel> channel,
              location::nearby::proto::connections::Medium medium,
              NearbyDevice::Type device_type) {
            received_client = cb_client;
            received_endpoint_info = std::move(remote_endpoint_info);
            received_channel = std::move(channel);
            received_medium = medium;
            received_device_type = device_type;
          });
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_value());
  EXPECT_EQ(result->value(),
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_EQ(wifi_aware.started_service_id(), kServiceId);
  EXPECT_EQ(wifi_aware.started_channel_name(), "ABCD");
  ASSERT_TRUE(wifi_aware.accepted_callback());

  // Duplicate start while already accepting returns nullopt.
  EXPECT_EQ(wifi_aware.StartPcpListening(
                client, params,
                [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
                   location::nearby::proto::connections::Medium,
                   NearbyDevice::Type) {}),
            std::nullopt);

  wifi_aware.accepted_callback()(kServiceId,
                                 std::make_unique<StubEndpointChannel>("ABCD"));
  EXPECT_EQ(received_client, &client);
  EXPECT_EQ(received_endpoint_info, ByteArray("ABCD"));
  EXPECT_NE(received_channel, nullptr);
  EXPECT_EQ(received_medium,
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_EQ(received_device_type, NearbyDevice::Type::kPresenceDevice);

  wifi_aware.StopPcpListening(client);
  EXPECT_THAT(wifi_aware.stopped_accepting_service_ids(),
              ElementsAre(kServiceId));
}

TEST(WifiAwareTest, StartPcpListeningPropagatesError) {
  StubbedWifiAware wifi_aware;
  ClientProxy client;
  PcpListeningParams params{
      .service_id = kServiceId,
      .local_endpoint_id = "ABCD",
  };

  wifi_aware.set_start_accepting_error(
      Error(location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE));
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      wifi_aware.StartPcpListening(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_error());
  EXPECT_EQ(result->error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE);
  EXPECT_FALSE(wifi_aware.IsAcceptingConnections(kServiceId));

  wifi_aware.set_start_accepting_error(Error());
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      fallback_result = wifi_aware.StartPcpListening(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(fallback_result.has_value());
  ASSERT_TRUE(fallback_result->has_error());
  EXPECT_EQ(fallback_result->error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                DETAIL_UNKNOWN);
  EXPECT_FALSE(wifi_aware.IsAcceptingConnections(kServiceId));
}

TEST(WifiAwareTest, StartAndStopPcpListeningCheckSpecificServiceId) {
  StubbedWifiAware wifi_aware;
  ASSERT_TRUE(
      wifi_aware.StartAcceptingConnections("other_service", "OTHER", {})
          .has_value());

  ClientProxy client;
  v3::ConnectionListeningOptions options;
  options.enable_wifi_aware_listening = true;
  client.StartedListeningForIncomingConnections(
      kServiceId, Strategy::kP2pCluster, {}, options);

  // StopPcpListening is a no-op when only a different service ID is accepting.
  wifi_aware.StopPcpListening(client);
  EXPECT_THAT(wifi_aware.stopped_accepting_service_ids(), IsEmpty());
  EXPECT_TRUE(wifi_aware.IsAcceptingConnections("other_service"));

  // StartPcpListening succeeds for kServiceId even while another service ID is
  // already accepting.
  PcpListeningParams params{
      .service_id = kServiceId,
      .local_endpoint_id = "ABCD",
      .options = options,
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      wifi_aware.StartPcpListening(
          client, params,
          [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
             location::nearby::proto::connections::Medium,
             NearbyDevice::Type) {});
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_value());
  EXPECT_EQ(result->value(),
            location::nearby::proto::connections::Medium::WIFI_AWARE_R4);
  EXPECT_TRUE(wifi_aware.IsAcceptingConnections(kServiceId));
  EXPECT_TRUE(wifi_aware.IsAcceptingConnections("other_service"));

  wifi_aware.StopPcpListening(client);
  EXPECT_THAT(wifi_aware.stopped_accepting_service_ids(),
              ElementsAre(kServiceId));
  EXPECT_FALSE(wifi_aware.IsAcceptingConnections(kServiceId));
  EXPECT_TRUE(wifi_aware.IsAcceptingConnections("other_service"));
}

}  // namespace
}  // namespace nearby::connections
