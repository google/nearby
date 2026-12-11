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

#include "connections/implementation/base_pcp_handler.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/analytics/connection_attempt_metadata_params.h"
#include "connections/implementation/analytics/mock_analytics_recorder.h"
#include "connections/implementation/base_endpoint_channel.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/encryption_runner.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/mock_device.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/proto/offline_wire_formats.pb.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/params.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/authentication_status.h"
#include "internal/interop/authentication_transport.h"
#include "internal/interop/device.h"
#include "internal/interop/device_provider.h"
#include "internal/platform/base64_utils.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/crypto.h"
#include "internal/platform/exception.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/future.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/pipe.h"
#include "internal/platform/thread_checker.h"
#include "proto/connections_enums.pb.h"
#include "proto/connections_enums.proto.h"

namespace nearby::connections {
namespace {

using ::location::nearby::connections::OsInfo;
using ::location::nearby::proto::connections::Medium;
using ::location::nearby::proto::connections::OperationResultCode;
using ::testing::_;
using ::testing::AtLeast;
using ::testing::Field;
using ::testing::IsNull;
using ::testing::Matcher;
using ::testing::MockFunction;
using ::testing::NiceMock;
using ::testing::Pointee;
using ::testing::Return;
using ::testing::StrictMock;

constexpr absl::string_view kTestEndpointId = "REMOTETEST";

constexpr std::array<char, 6> kFakeMacAddress = {'a', 'b', 'c', 'd', 'e', 'f'};

// Computes the connection token the way Android's
// PcpManager#getHashedConnectionToken() does: the first 8 characters of the
// URL-safe Base64 SHA-256 hash of Java's Arrays.toString(byte[]) applied to the
// raw UKEY2 authentication token, e.g. "[0, 127, -128, -1]".
std::string ComputeAndroidConnectionToken(const ByteArray& raw_auth_token) {
  std::vector<std::string> java_bytes;
  java_bytes.reserve(raw_auth_token.size());
  for (char byte : raw_auth_token) {
    java_bytes.push_back(absl::StrCat(static_cast<int8_t>(byte)));
  }
  std::string java_string =
      absl::StrCat("[", absl::StrJoin(java_bytes, ", "), "]");
  return Base64Utils::Encode(Crypto::Sha256(java_string)).substr(0, 8);
}

constexpr BooleanMediumSelector kTestCases[] = {
    BooleanMediumSelector{},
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
        .web_rtc = true,
        .wifi_lan = true,
    },
};

class FakePresenceDevice : public NearbyDevice {
 public:
  std::string GetEndpointId() const override { return "LOCALTEST"; }
  MOCK_METHOD(std::vector<ConnectionInfoVariant>, GetConnectionInfos, (),
              (const, override));
  MOCK_METHOD(NearbyDevice::Type, GetType, (), (const, override));
  MOCK_METHOD(std::string, ToProtoBytes, (), (const, override));
};

class FakePresenceDeviceProvider : public NearbyDeviceProvider {
 public:
  const NearbyDevice* GetLocalDevice() override { return &local_device_; }
  AuthenticationStatus AuthenticateAsInitiator(
      const NearbyDevice& remote_device, absl::string_view shared_secret,
      const AuthenticationTransport& authentication_transport) const override {
    authenticate_as_initiator_called_ = true;
    return authentication_status_;
  }

  void SetAuthenticationStatus(AuthenticationStatus status) {
    authentication_status_ = status;
  }

  FakePresenceDevice local_device_;
  mutable bool authenticate_as_initiator_called_ = false;

 private:
  AuthenticationStatus authentication_status_ = AuthenticationStatus::kSuccess;
};

class MockEndpointChannel : public BaseEndpointChannel {
 public:
  explicit MockEndpointChannel(std::unique_ptr<InputStream> reader,
                               std::unique_ptr<OutputStream> writer)
      : BaseEndpointChannel("service_id", "channel", reader.get(),
                            writer.get()),
        input_stream_(std::move(reader)),
        output_stream_(std::move(writer)) {}

  ExceptionOr<ByteArray> DoRead() { return BaseEndpointChannel::Read(); }
  Exception DoWrite(absl::string_view data) {
    if (broken_write_) {
      return {Exception::kFailed};
    }
    return BaseEndpointChannel::Write(data);
  }
  absl::Time DoGetLastReadTimestamp() {
    return BaseEndpointChannel::GetLastReadTimestamp();
  }

  MOCK_METHOD(ExceptionOr<ByteArray>, Read, (), (override));
  MOCK_METHOD(Exception, Write, (absl::string_view data), (override));
  MOCK_METHOD(void, CloseImpl, (), (override));
  MOCK_METHOD(location::nearby::proto::connections::Medium, GetMedium, (),
              (const, override));
  MOCK_METHOD(std::string, GetType, (), (const, override));
  MOCK_METHOD(std::string, GetName, (), (const, override));
  MOCK_METHOD(bool, IsPaused, (), (const, override));
  MOCK_METHOD(void, Pause, (), (override));
  MOCK_METHOD(void, Resume, (), (override));
  MOCK_METHOD(absl::Time, GetLastReadTimestamp, (), (const, override));

  bool broken_write_{false};

 private:
  std::unique_ptr<InputStream> input_stream_;
  std::unique_ptr<OutputStream> output_stream_;
};

class MockPcpHandler : public BasePcpHandler {
 public:
  using DiscoveredEndpoint = BasePcpHandler::DiscoveredEndpoint;

  MockPcpHandler(Mediums* m, EndpointManager* em, EndpointChannelManager* ecm,
                 BwuManager* bwu)
      : BasePcpHandler(m, em, ecm, bwu, Pcp::kP2pCluster) {}

  ~MockPcpHandler() override { Shutdown(); }

  void Shutdown() { BasePcpHandler::Shutdown(); }

  void ShutdownSerialExecutor() { ShutdownSerialExecutorForTesting(); }

  // Expose protected inner types of a base type for mocking.
  using BasePcpHandler::ConnectImplResult;
  using BasePcpHandler::DiscoveredEndpoint;
  using BasePcpHandler::StartOperationResult;

  MOCK_METHOD(Strategy, GetStrategy, (), (const, override));
  MOCK_METHOD(Pcp, GetPcp, (), (const, override));
  MOCK_METHOD(bool, CanSendOutgoingConnection, (ClientProxy * client),
              (const, override));
  MOCK_METHOD(bool, CanReceiveIncomingConnection, (ClientProxy * client),
              (const, override));
  MOCK_METHOD(StartOperationResult, StartAdvertisingImpl,
              (ClientProxy * client, const std::string& service_id,
               const std::string& local_endpoint_id,
               const ByteArray& local_endpoint_info,
               const AdvertisingOptions& advertising_options),
              (override));
  MOCK_METHOD(Status, StopAdvertisingImpl, (ClientProxy * client), (override));
  MOCK_METHOD(StartOperationResult, StartDiscoveryImpl,
              (ClientProxy * client, const std::string& service_id,
               const DiscoveryOptions& discovery_options),
              (override));
  MOCK_METHOD(Status, StopDiscoveryImpl, (ClientProxy * client), (override));
  MOCK_METHOD(StartOperationResult, StartListeningForIncomingConnectionsImpl,
              (ClientProxy * client_proxy, absl::string_view service_id,
               absl::string_view local_endpoint_id,
               v3::ConnectionListeningOptions options),
              (override));
  MOCK_METHOD(void, StopListeningForIncomingConnectionsImpl,
              (ClientProxy * client_proxy), (override));
  MOCK_METHOD(Status, InjectEndpointImpl,
              (ClientProxy * client, const std::string& service_id,
               const OutOfBandConnectionMetadata& metadata),
              (override));
  MOCK_METHOD(ConnectImplResult, ConnectImpl,
              (ClientProxy * client, DiscoveredEndpoint* endpoint), (override));
  MOCK_METHOD(location::nearby::proto::connections::Medium,
              GetDefaultUpgradeMedium, (), (override));
  MOCK_METHOD(StartOperationResult, UpdateAdvertisingOptionsImpl,
              (ClientProxy*, absl::string_view, absl::string_view,
               absl::string_view, const AdvertisingOptions&),
              (override));
  MOCK_METHOD(StartOperationResult, UpdateDiscoveryOptionsImpl,
              (ClientProxy*, absl::string_view, absl::string_view,
               absl::string_view, const DiscoveryOptions&),
              (override));

  std::vector<location::nearby::proto::connections::Medium>
  GetConnectionMediumsByPriority() override {
    return std::vector<location::nearby::proto::connections::Medium>{
        location::nearby::proto::connections::WIFI_LAN,
        location::nearby::proto::connections::WEB_RTC,
        location::nearby::proto::connections::BLUETOOTH,
        location::nearby::proto::connections::BLE};
  }

  // Mock adapters for protected non-virtual methods of a base class.
  template <typename Fn>
  auto RunSyncOnPcpHandlerThread(const std::string& name, Fn&& fn) {
    using ReturnType = std::invoke_result_t<Fn&>;
    if (GetPcpHandlerThread()->IsRunningOnExecutor()) {
      return [&fn]() ABSL_NO_THREAD_SAFETY_ANALYSIS -> ReturnType {
        return fn();
      }();
    }
    absl::Notification done;
    if constexpr (std::is_void_v<ReturnType>) {
      if (RunOnPcpHandlerThread(
              name, [this, &fn, &done]() RUN_ON_PCP_HANDLER_THREAD() {
                NEARBY_DCHECK_ON_EXECUTOR(*GetPcpHandlerThread());
                fn();
                done.Notify();
              })) {
        done.WaitForNotification();
      }
    } else {
      ReturnType result{};
      if (RunOnPcpHandlerThread(
              name, [this, &fn, &result, &done]() RUN_ON_PCP_HANDLER_THREAD() {
                NEARBY_DCHECK_ON_EXECUTOR(*GetPcpHandlerThread());
                result = fn();
                done.Notify();
              })) {
        done.WaitForNotification();
      }
      return result;
    }
  }

  void OnEndpointFound(ClientProxy* client,
                       std::shared_ptr<DiscoveredEndpoint> endpoint) {
    RunSyncOnPcpHandlerThread(
        "OnEndpointFound", [this, client, endpoint = std::move(endpoint)]()
                               RUN_ON_PCP_HANDLER_THREAD() mutable {
                                 BasePcpHandler::OnEndpointFound(
                                     client, std::move(endpoint));
                               });
  }
  void OnEndpointLost(ClientProxy* client, const DiscoveredEndpoint& endpoint) {
    RunSyncOnPcpHandlerThread(
        "OnEndpointLost",
        [this, client, &endpoint]() RUN_ON_PCP_HANDLER_THREAD() {
          BasePcpHandler::OnEndpointLost(client, endpoint);
        });
  }
  void OnInstantLost(ClientProxy* client,
                     std::shared_ptr<DiscoveredEndpoint> endpoint) {
    RunSyncOnPcpHandlerThread(
        "OnInstantLost",
        [this, client, endpoint = std::move(endpoint)]()
            RUN_ON_PCP_HANDLER_THREAD() {
              BasePcpHandler::OnInstantLost(client, endpoint->endpoint_id,
                                            endpoint->endpoint_info);
            });
  }
  bool HasDiscoveredEndpoint(absl::string_view endpoint_id) {
    return BasePcpHandler::HasDiscoveredEndpoint(endpoint_id);
  }
  std::vector<BasePcpHandler::DiscoveredEndpoint*> GetDiscoveredEndpoints(
      const std::string& endpoint_id) {
    return BasePcpHandler::GetDiscoveredEndpoints(endpoint_id);
  }

  std::vector<BasePcpHandler::DiscoveredEndpoint*> GetDiscoveredEndpoints(
      location::nearby::proto::connections::Medium medium) {
    return BasePcpHandler::GetDiscoveredEndpoints(medium);
  }

  int GetEndpointLostByMediumAlarmsCount() {
    Future<int> alarms_count;
    RunOnPcpHandlerThread(
        "GetEndpointLostByMediumAlarmsCount",
        [this, alarms_count]() RUN_ON_PCP_HANDLER_THREAD() mutable {
          alarms_count.Set(
              BasePcpHandler::GetEndpointLostByMediumAlarmsCount());
        });
    return alarms_count.Get().result();
  }

  int GetPendingAlarmsCountForTesting() {
    Future<int> alarms_count;
    RunOnPcpHandlerThread(
        "GetPendingAlarmsCountForTesting",
        [this, alarms_count]() RUN_ON_PCP_HANDLER_THREAD() mutable {
          alarms_count.Set(BasePcpHandler::GetPendingAlarmsCountForTesting());
        });
    return alarms_count.Get().result();
  }

  bool IsAcceptingIncomingConnections(std::int64_t client_id) {
    Future<bool> accepting;
    RunOnPcpHandlerThread(
        "IsAcceptingIncomingConnections",
        [this, client_id, accepting]() RUN_ON_PCP_HANDLER_THREAD() mutable {
          accepting.Set(
              BasePcpHandler::IsAcceptingIncomingConnections(client_id));
        });
    return accepting.Get().result();
  }

  void ScheduleDelayedCloseAlarm(ClientProxy* client,
                                 absl::string_view endpoint_id) {
    absl::Notification done;
    RunOnPcpHandlerThread(
        "ScheduleDelayedCloseAlarm",
        [this, client, endpoint_id = std::string(endpoint_id), &done]()
            RUN_ON_PCP_HANDLER_THREAD() {
              BasePcpHandler::ScheduleDelayedCloseAlarm(client, endpoint_id);
              done.Notify();
            });
    done.WaitForNotification();
  }

  void StartEndpointLostByMediumAlarms(
      ClientProxy* client,
      location::nearby::proto::connections::Medium medium) {
    RunOnPcpHandlerThread("StartEndpointLostByMediumAlarms",
                          [this, client, medium]() RUN_ON_PCP_HANDLER_THREAD() {
                            BasePcpHandler::StartEndpointLostByMediumAlarms(
                                client, medium);
                          });
  }

  void StopEndpointLostByMediumAlarm(
      std::int64_t client_id, absl::string_view endpoint_id,
      location::nearby::proto::connections::Medium medium) {
    RunOnPcpHandlerThread("StopEndpointLostByMediumAlarm",
                          [this, client_id,
                           endpoint_id = std::string(endpoint_id),
                           medium]() RUN_ON_PCP_HANDLER_THREAD() {
                            BasePcpHandler::StopEndpointLostByMediumAlarm(
                                client_id, endpoint_id, medium);
                          });
  }

  std::vector<location::nearby::proto::connections::Medium> GetDiscoveryMediums(
      ClientProxy* client) {
    auto allowed = client->GetDiscoveryOptions().CompatibleOptions().allowed;
    return GetMediumsFromSelector(allowed);
  }

  std::vector<location::nearby::proto::connections::Medium>
  GetMediumsFromSelector(BooleanMediumSelector allowed) {
    return allowed.GetMediums(true);
  }

  std::vector<ConnectionInfoVariant> GetConnectionInfoFromResult(
      absl::string_view service_id,
      BasePcpHandler::StartOperationResult result) {
    return BasePcpHandler::GetConnectionInfoFromResult(service_id, result);
  }

  Exception OnIncomingConnection(
      ClientProxy* client, const ByteArray& remote_endpoint_info,
      std::unique_ptr<EndpointChannel> endpoint_channel,
      location::nearby::proto::connections::Medium medium,
      NearbyDevice::Type listening_device_type) {
    absl::Notification done;
    Exception result{Exception::kFailed};
    RunOnPcpHandlerThread(
        "OnIncomingConnection",
        [this, client, remote_endpoint_info,
         endpoint_channel = std::move(endpoint_channel), medium,
         listening_device_type, &result,
         &done]() RUN_ON_PCP_HANDLER_THREAD() mutable {
          result = BasePcpHandler::OnIncomingConnection(
              client, remote_endpoint_info, std::move(endpoint_channel), medium,
              listening_device_type);
          done.Notify();
        });
    done.WaitForNotification();
    return result;
  }

  bool NeedsToTurnOffAdvertisingMedium(
      location::nearby::proto::connections::Medium medium,
      const AdvertisingOptions& old_options,
      const AdvertisingOptions& new_options) {
    return BasePcpHandler::NeedsToTurnOffAdvertisingMedium(medium, old_options,
                                                           new_options);
  }

  bool NeedsToTurnOffDiscoveryMedium(
      location::nearby::proto::connections::Medium medium,
      const DiscoveryOptions& old_options,
      const DiscoveryOptions& new_options) {
    return BasePcpHandler::NeedsToTurnOffDiscoveryMedium(medium, old_options,
                                                         new_options);
  }
  void StripOutWifiHotspotMedium(ConnectionInfo& connection_info) {
    BasePcpHandler::StripOutWifiHotspotMedium(connection_info);
  }

  bool HasOutgoingConnectionsForTest(ClientProxy* client) {
    return RunSyncOnPcpHandlerThread(
        "HasOutgoingConnections",
        [this, client]() RUN_ON_PCP_HANDLER_THREAD() {
          return BasePcpHandler::HasOutgoingConnections(client);
        });
  }

  bool HasIncomingConnectionsForTest(ClientProxy* client) {
    return RunSyncOnPcpHandlerThread(
        "HasIncomingConnections",
        [this, client]() RUN_ON_PCP_HANDLER_THREAD() {
          return BasePcpHandler::HasIncomingConnections(client);
        });
  }
};

class MockContext {
 public:
  explicit MockContext(std::atomic_int* destroyed = nullptr)
      : destroyed_{destroyed} {}
  MockContext(MockContext&& other) { *this = std::move(other); }
  MockContext& operator=(MockContext&& other) {
    destroyed_ = other.destroyed_;
    other.destroyed_ = nullptr;
    return *this;
  }

  ~MockContext() {
    if (destroyed_) (*destroyed_)++;
  }

 private:
  std::atomic_int* destroyed_;
};

struct MockDiscoveredEndpoint : public MockPcpHandler::DiscoveredEndpoint {
  MockDiscoveredEndpoint(DiscoveredEndpoint endpoint, MockContext context)
      : DiscoveredEndpoint(std::move(endpoint)), context(std::move(context)) {}

  MockContext context;
};

class SetSafeToDisconnect {
 public:
  explicit SetSafeToDisconnect(bool safe_to_disconnect) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::
            kEnableSafeToDisconnect,
        safe_to_disconnect);
  }
};

class BasePcpHandlerTest
    : public ::testing::TestWithParam<BooleanMediumSelector> {
 protected:
  struct MockConnectionListener {
    StrictMock<MockFunction<void(const std::string& endpoint_id,
                                 const ConnectionResponseInfo& info)>>
        initiated_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id)>> accepted_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id,
                                 const Status& status)>>
        rejected_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id)>>
        disconnected_cb;
    StrictMock<
        MockFunction<void(const std::string& endpoint_id, Medium medium)>>
        bandwidth_changed_cb;
  };
  struct MockDiscoveryListener {
    StrictMock<MockFunction<void(const std::string& endpoint_id,
                                 const ByteArray& endpoint_info,
                                 const std::string& service_id)>>
        endpoint_found_cb;
    StrictMock<MockFunction<void(const std::string& endpoint_id)>>
        endpoint_lost_cb;
    StrictMock<
        MockFunction<void(const std::string& endpoint_id, DistanceInfo info)>>
        endpoint_distance_changed_cb;
  };

  BasePcpHandlerTest() {
    client_ = std::make_unique<ClientProxy>(CreateAnalyticsRecorder());
  }

  void SetUp() override {
    MacAddress::FromString("12:34:56:78:9a:bc", remote_mac_address_);
  }

  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
    env_.Stop();
  }

  std::unique_ptr<analytics::AnalyticsRecorder> CreateAnalyticsRecorder() {
    auto recorder = std::make_unique<analytics::MockAnalyticsRecorder>();
    mock_analytics_recorder_ptr_ = recorder.get();
    return recorder;
  }

  void StartAdvertising(ClientProxy* client, MockPcpHandler* pcp_handler,
                        BooleanMediumSelector allowed = GetParam()) {
    AdvertisingOptions advertising_options{
        {
            Strategy::kP2pCluster,
            allowed,
        },
        true,  // auto_upgrade_bandwidth
        true,  // enforce_topology_constraints
    };
    StartAdvertisingWithOptions(client, pcp_handler, advertising_options);
  }

  void StartAdvertisingWithOptions(ClientProxy* client,
                                   MockPcpHandler* pcp_handler,
                                   AdvertisingOptions advertising_options) {
    std::string service_id{"service"};
    ConnectionRequestInfo info{
        .endpoint_info = ByteArray{"remote_endpoint_name"},
        .listener = connection_listener_,
    };
    EXPECT_CALL(*pcp_handler, StartAdvertisingImpl(client, service_id, _,
                                                   info.endpoint_info, _))
        .WillOnce(Return(MockPcpHandler::StartOperationResult{
            .status = {Status::kSuccess},
            .mediums = pcp_handler->GetMediumsFromSelector(
                advertising_options.allowed),
        }));
    EXPECT_EQ(pcp_handler->StartAdvertising(client, service_id,
                                            advertising_options, info),
              Status{Status::kSuccess});
    EXPECT_TRUE(client->IsAdvertising());
    EXPECT_EQ(client->GetLocalEndpointInfo(), info.endpoint_info.string_data());
  }

  void UpdateAdvertisingOptions(ClientProxy* client,
                                MockPcpHandler* pcp_handler,
                                AdvertisingOptions new_options,
                                Status expected_status) {
    EXPECT_CALL(*pcp_handler, UpdateAdvertisingOptionsImpl)
        .WillOnce(Return(MockPcpHandler::StartOperationResult{
            .status = expected_status,
            .mediums = pcp_handler->GetMediumsFromSelector(new_options.allowed),
        }));
    pcp_handler->UpdateAdvertisingOptions(client, "service", new_options);
  }

  void StartDiscovery(ClientProxy* client, MockPcpHandler* pcp_handler,
                      BooleanMediumSelector allowed = GetParam()) {
    DiscoveryOptions discovery_options{
        {
            Strategy::kP2pCluster,
            allowed,
        },
        true,  // auto_upgrade_bandwidth
        true,  // enforce_topology_constraints
    };
    StartDiscoveryWithOptions(client, pcp_handler, discovery_options);
  }

  void StartDiscoveryWithOptions(ClientProxy* client,
                                 MockPcpHandler* pcp_handler,
                                 const DiscoveryOptions& discovery_options) {
    std::string service_id("service");
    EXPECT_CALL(*pcp_handler, StartDiscoveryImpl(client, service_id, _))
        .WillOnce(Return(MockPcpHandler::StartOperationResult{
            .status = {Status::kSuccess},
            .mediums =
                pcp_handler->GetMediumsFromSelector(discovery_options.allowed),
        }));
    EXPECT_EQ(pcp_handler->StartDiscovery(client, service_id, discovery_options,
                                          GetDiscoveryListener()),
              Status{Status::kSuccess});
    EXPECT_TRUE(client->IsDiscovering());
    for (const auto& discovered_medium :
         pcp_handler->GetDiscoveryMediums(client)) {
      EXPECT_TRUE(
          pcp_handler->GetDiscoveredEndpoints(discovered_medium).empty());
    }
  }

  void UpdateDiscoveryOptions(ClientProxy* client, MockPcpHandler* pcp_handler,
                              DiscoveryOptions new_options,
                              Status expected_status) {
    EXPECT_CALL(*pcp_handler, UpdateDiscoveryOptionsImpl)
        .WillOnce(Return(MockPcpHandler::StartOperationResult{
            .status = expected_status,
            .mediums = pcp_handler->GetMediumsFromSelector(new_options.allowed),
        }));
    pcp_handler->UpdateDiscoveryOptions(client, "service", new_options);
  }

  template <typename VerifyFn>
  void RunStripAwdlFlagTest(bool enable_awdl, VerifyFn verify_fn) {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableAwdl,
        enable_awdl);
    env_.Start();
    ClientProxy client;
    Mediums m;
    EndpointChannelManager ecm;
    EndpointManager em(&ecm);
    BwuManager bwu(m, em, ecm, {}, {});
    MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
    verify_fn(&client, &pcp_handler);
    pcp_handler.DisconnectFromEndpointManager();
    bwu.Shutdown();
    env_.Stop();
  }

  // Creates a pair of connected mock channels (channel_a <-> channel_b).
  //
  // By default (`drop_first_write = true`), the first write on `channel_a` is
  // dropped. Outgoing connection tests (`RequestConnection`) need this because
  // the initiator sends a ConnectionRequest frame first, while the test peer on
  // `channel_b` jumps straight to the encryption handshake without reading it.
  //
  // Incoming connection tests (`OnIncomingConnection`) should pass
  // `drop_first_write = false` so `OnIncomingConnection` can read that initial
  // ConnectionRequest frame from the pipe.
  std::pair<std::unique_ptr<MockEndpointChannel>,
            std::unique_ptr<MockEndpointChannel>>
  SetupConnection(location::nearby::proto::connections::Medium medium,
                  bool drop_first_write = true) {
    auto [input_a, output_a] = CreatePipe();
    auto [input_b, output_b] = CreatePipe();
    auto channel_a = std::make_unique<MockEndpointChannel>(std::move(input_a),
                                                           std::move(output_b));
    auto channel_b = std::make_unique<MockEndpointChannel>(std::move(input_b),
                                                           std::move(output_a));
    ON_CALL(mock_device_, GetType)
        .WillByDefault(Return(NearbyDevice::Type::kUnknownDevice));
    ON_CALL(mock_device_, GetEndpointId)
        .WillByDefault(Return(std::string(kTestEndpointId)));
    EXPECT_CALL(*channel_a, Read())
        .WillRepeatedly(
            [channel = channel_a.get()]() { return channel->DoRead(); });
    if (drop_first_write) {
      // On initiator (A) side, we drop the first write, since this is a
      // connection establishment packet, and we don't have the peer entity,
      // just the peer channel. The rest of the exchange must happen for the
      // benefit of DH key exchange.
      EXPECT_CALL(*channel_a, Write(_))
          .WillOnce([](absl::string_view data) {
            auto frame = parser::FromBytes(data);
            EXPECT_TRUE(frame.ok());
            EXPECT_EQ(
                parser::GetFrameType(frame.result()),
                location::nearby::connections::V1Frame::CONNECTION_REQUEST);
            return Exception{Exception::kSuccess};
          })
          .WillRepeatedly([channel = channel_a.get()](absl::string_view data) {
            return channel->DoWrite(data);
          });
    } else {
      // For incoming connection tests, keep the first write so that
      // OnIncomingConnection() can read the initial ConnectionRequest packet
      // from the peer channel.
      EXPECT_CALL(*channel_a, Write(_))
          .WillRepeatedly([channel = channel_a.get()](absl::string_view data) {
            return channel->DoWrite(data);
          });
    }
    EXPECT_CALL(*channel_a, GetMedium).WillRepeatedly(Return(medium));
    EXPECT_CALL(*channel_a, GetLastReadTimestamp)
        .WillRepeatedly(Return(absl::Now()));
    EXPECT_CALL(*channel_a, IsPaused).WillRepeatedly(Return(false));
    EXPECT_CALL(*channel_b, Read())
        .WillRepeatedly(
            [channel = channel_b.get()]() { return channel->DoRead(); });
    EXPECT_CALL(*channel_b, Write(_))
        .WillRepeatedly([channel = channel_b.get()](absl::string_view data) {
          return channel->DoWrite(data);
        });
    EXPECT_CALL(*channel_b, GetMedium).WillRepeatedly(Return(medium));
    EXPECT_CALL(*channel_b, GetLastReadTimestamp)
        .WillRepeatedly(Return(absl::Now()));
    EXPECT_CALL(*channel_b, IsPaused).WillRepeatedly(Return(false));
    return std::make_pair(std::move(channel_a), std::move(channel_b));
  }

  std::pair<std::unique_ptr<MockEndpointChannel>,
            std::unique_ptr<MockEndpointChannel>>
  SetupConnectionForConnectFailure(
      location::nearby::proto::connections::Medium medium) {  // NOLINT
    auto [input_a, output_a] = CreatePipe();
    auto [input_b, output_b] = CreatePipe();
    auto channel_a = std::make_unique<MockEndpointChannel>(std::move(input_a),
                                                           std::move(output_b));
    auto channel_b = std::make_unique<MockEndpointChannel>(std::move(input_b),
                                                           std::move(output_a));
    ON_CALL(mock_device_, GetType)
        .WillByDefault(Return(NearbyDevice::Type::kUnknownDevice));
    ON_CALL(mock_device_, GetEndpointId)
        .WillByDefault(Return(std::string(kTestEndpointId)));
    // On initiator (A) side, we drop the first write, since this is a
    // connection establishment packet, and we don't have the peer entity, just
    // the peer channel. The rest of the exchange must happen for the benefit of
    // DH key exchange.
    EXPECT_CALL(*channel_a, Read())
        .WillRepeatedly(
            [channel = channel_a.get()]() { return channel->DoRead(); });
    EXPECT_CALL(*channel_a, GetMedium).WillRepeatedly(Return(medium));
    EXPECT_CALL(*channel_a, GetLastReadTimestamp)
        .WillRepeatedly(Return(absl::Now()));
    EXPECT_CALL(*channel_a, IsPaused).WillRepeatedly(Return(false));
    EXPECT_CALL(*channel_b, Read())
        .WillRepeatedly(
            [channel = channel_b.get()]() { return channel->DoRead(); });
    EXPECT_CALL(*channel_b, Write(_))
        .WillRepeatedly([channel = channel_b.get()](absl::string_view data) {
          return channel->DoWrite(data);
        });
    EXPECT_CALL(*channel_b, GetMedium).WillRepeatedly(Return(medium));
    EXPECT_CALL(*channel_b, GetLastReadTimestamp)
        .WillRepeatedly(Return(absl::Now()));
    EXPECT_CALL(*channel_b, IsPaused).WillRepeatedly(Return(false));
    return std::make_pair(std::move(channel_a), std::move(channel_b));
  }

  void RequestConnection(
      const std::string& endpoint_id,
      std::unique_ptr<MockEndpointChannel> channel_a,
      std::shared_ptr<MockEndpointChannel> channel_b, ClientProxy* client,
      MockPcpHandler* pcp_handler,
      location::nearby::proto::connections::Medium connect_medium,
      std::atomic_int* flag = nullptr,
      Status expected_result = {Status::kSuccess}) {
    ConnectionRequestInfo info{
        .endpoint_info = ByteArray{"ABCD"},
        .listener = connection_listener_,
    };
    ConnectionOptions connection_options{
        .remote_bluetooth_mac_address = remote_mac_address_,
        .keep_alive_interval_millis =
            FeatureFlags::GetInstance().GetFlags().keep_alive_interval_millis,
        .keep_alive_timeout_millis =
            FeatureFlags::GetInstance().GetFlags().keep_alive_timeout_millis,
    };
    EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
    EXPECT_CALL(*pcp_handler, CanSendOutgoingConnection)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*pcp_handler, GetStrategy)
        .WillRepeatedly(Return(Strategy::kP2pCluster));
    if (expected_result == Status{Status::kSuccess}) {
      EXPECT_CALL(mock_connection_listener_.initiated_cb, Call)
          .WillOnce([this](const std::string& endpoint_id,
                           const ConnectionResponseInfo& info) {
            last_connection_response_info_ = info;
          });
    }
    // Simulate successful discovery.
    auto encryption_runner = std::make_unique<EncryptionRunner>();
    auto allowed_mediums = pcp_handler->GetDiscoveryMediums(client);

    EXPECT_CALL(*pcp_handler, ConnectImpl)
        .WillOnce([&channel_a, connect_medium](
                      ClientProxy* client,
                      MockPcpHandler::DiscoveredEndpoint* endpoint) {
          return MockPcpHandler::ConnectImplResult{
              .medium = connect_medium,
              .status = {Status::kSuccess},
              .endpoint_channel = std::move(channel_a),
          };
        });

    for (const auto& discovered_medium : allowed_mediums) {
      pcp_handler->OnEndpointFound(
          client,
          std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
              {
                  endpoint_id,
                  info.endpoint_info,
                  "service",
                  discovered_medium,
                  WebRtcState::kUndefined,
              },
              MockContext{flag},
          }));
    }
    // Run peer crypto in advance, if channel_b is provided.
    // Otherwise stay in not-encrypted state.
    if (channel_b != nullptr) {
      encryption_runner->StartServer(/*client_id=*/1, endpoint_id, channel_b,
                                     {});
    }
    EXPECT_EQ(pcp_handler->RequestConnection(client, endpoint_id, info,
                                             connection_options),
              expected_result);
    LOG(INFO) << "Stopping Encryption Runner";
  }

  void RequestConnectionV3(
      const NearbyDevice& remote_device,
      std::unique_ptr<MockEndpointChannel> channel_a,
      std::shared_ptr<MockEndpointChannel> channel_b, ClientProxy* client,
      MockPcpHandler* pcp_handler,
      location::nearby::proto::connections::Medium connect_medium,
      FakePresenceDeviceProvider* fake_presence_device_provider,
      std::atomic_int* flag = nullptr,
      Status expected_result = {Status::kSuccess},
      AuthenticationStatus expected_authentication_status =
          AuthenticationStatus::kSuccess) {
    ConnectionRequestInfo info{
        .endpoint_info = ByteArray{"ABCD"},
        .listener = connection_listener_,
    };
    ConnectionOptions connection_options{
        .remote_bluetooth_mac_address = remote_mac_address_,
        .keep_alive_interval_millis =
            FeatureFlags::GetInstance().GetFlags().keep_alive_interval_millis,
        .keep_alive_timeout_millis =
            FeatureFlags::GetInstance().GetFlags().keep_alive_timeout_millis,
    };
    EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
    EXPECT_CALL(*pcp_handler, CanSendOutgoingConnection)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*pcp_handler, GetStrategy)
        .WillRepeatedly(Return(Strategy::kP2pCluster));
    if (expected_result == Status{Status::kSuccess}) {
      EXPECT_CALL(mock_connection_listener_.initiated_cb, Call)
          .WillOnce([&](const std::string& endpoint_id,
                        const ConnectionResponseInfo& info) {
            EXPECT_EQ(info.authentication_status,
                      expected_authentication_status);
            EXPECT_TRUE(fake_presence_device_provider
                            ->authenticate_as_initiator_called_);
          });
    }
    // Simulate successful discovery.
    auto encryption_runner = std::make_unique<EncryptionRunner>();
    auto allowed_mediums = pcp_handler->GetDiscoveryMediums(client);

    EXPECT_CALL(*pcp_handler, ConnectImpl)
        .WillRepeatedly([&channel_a, connect_medium](
                            ClientProxy* client,
                            MockPcpHandler::DiscoveredEndpoint* endpoint) {
          return MockPcpHandler::ConnectImplResult{
              .medium = connect_medium,
              .status = {Status::kSuccess},
              .endpoint_channel = std::move(channel_a),
          };
        });

    for (const auto& discovered_medium : allowed_mediums) {
      pcp_handler->OnEndpointFound(
          client,
          std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
              {
                  remote_device.GetEndpointId(),
                  info.endpoint_info,
                  "service",
                  discovered_medium,
                  WebRtcState::kUndefined,
              },
              MockContext{flag},
          }));
    }
    // Run peer crypto in advance, if channel_b is provided.
    // Otherwise stay in not-encrypted state.
    if (channel_b != nullptr) {
      encryption_runner->StartServer(
          /*client_id=*/1, remote_device.GetEndpointId(), channel_b, {});
    }
    EXPECT_EQ(pcp_handler->RequestConnectionV3(client, remote_device, info,
                                               connection_options),
              expected_result);
  }

  void RequestConnectionWifiLanFail(
      const std::string& endpoint_id,
      std::unique_ptr<MockEndpointChannel> channel_a,
      std::shared_ptr<MockEndpointChannel> channel_b, ClientProxy* client,
      MockPcpHandler* pcp_handler, std::atomic_int* flag = nullptr,
      Status expected_result = {Status::kSuccess}) {
    ConnectionRequestInfo info{
        .endpoint_info = ByteArray{"ABCD"},
        .listener = connection_listener_,
    };
    ConnectionOptions connection_options{
        .remote_bluetooth_mac_address = remote_mac_address_,
        .keep_alive_interval_millis =
            FeatureFlags::GetInstance().GetFlags().keep_alive_interval_millis,
        .keep_alive_timeout_millis =
            FeatureFlags::GetInstance().GetFlags().keep_alive_timeout_millis,
    };
    EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
    EXPECT_CALL(*pcp_handler, CanSendOutgoingConnection)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*pcp_handler, GetStrategy)
        .WillRepeatedly(Return(Strategy::kP2pCluster));
    if (expected_result == Status{Status::kSuccess}) {
      EXPECT_CALL(mock_connection_listener_.initiated_cb, Call).Times(1);
    }
    // Simulate successful discovery.
    auto encryption_runner = std::make_unique<EncryptionRunner>();
    auto allowed_mediums = pcp_handler->GetDiscoveryMediums(client);

    EXPECT_CALL(*pcp_handler, ConnectImpl)
        .WillRepeatedly(
            [&channel_a](ClientProxy* client,
                         MockPcpHandler::DiscoveredEndpoint* endpoint) {
              if (endpoint->medium ==
                  location::nearby::proto::connections::WIFI_LAN) {
                LOG(INFO) << "Connect with Medium WIFI_LAN failed.";
                return MockPcpHandler::ConnectImplResult{
                    .medium = endpoint->medium,
                    .status = {Status::kError},
                    .endpoint_channel = nullptr,
                };
              } else {
                LOG(INFO) << "Connect with Medium: "
                          << location::nearby::proto::connections::Medium_Name(
                                 endpoint->medium);
                return MockPcpHandler::ConnectImplResult{
                    .medium = endpoint->medium,
                    .status = {Status::kSuccess},
                    .endpoint_channel = std::move(channel_a),
                };
              }
            });

    for (const auto& discovered_medium : allowed_mediums) {
      pcp_handler->OnEndpointFound(
          client,
          std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
              {
                  endpoint_id,
                  info.endpoint_info,
                  "service",
                  discovered_medium,
                  WebRtcState::kUndefined,
              },
              MockContext{flag},
          }));
    }
    // Run peer crypto in advance, if channel_b is provided.
    // Otherwise stay in not-encrypted state.
    if (channel_b != nullptr) {
      encryption_runner->StartServer(/*client_id=*/1, endpoint_id, channel_b,
                                     {});
    }
    EXPECT_EQ(pcp_handler->RequestConnection(client, endpoint_id, info,
                                             connection_options),
              expected_result);
    LOG(INFO) << "Stopping Encryption Runner";
  }

  void RequestConnectionWithNullChannel(
      OperationResultCode operation_result_code) {
    Mediums m;
    EndpointChannelManager ecm;
    EndpointManager em(&ecm);
    BwuManager bwu(m, em, ecm, {}, {});
    MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

    StartDiscovery(client_.get(), &pcp_handler,
                   BooleanMediumSelector{.bluetooth = true});

    ConnectionRequestInfo info{
        .endpoint_info = ByteArray{"ABCD"},
        .listener = connection_listener_,
    };
    ConnectionOptions connection_options{
        .remote_bluetooth_mac_address = remote_mac_address_,
    };
    EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
    EXPECT_CALL(pcp_handler, CanSendOutgoingConnection)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(pcp_handler, GetStrategy)
        .WillRepeatedly(Return(Strategy::kP2pCluster));

    pcp_handler.OnEndpointFound(
        client_.get(),
        std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
            {
                std::string(kTestEndpointId),
                info.endpoint_info,
                "service",
                Medium::BLUETOOTH,
                WebRtcState::kUndefined,
            },
            MockContext{},
        }));

    EXPECT_CALL(pcp_handler, ConnectImpl)
        .WillOnce(Return(MockPcpHandler::ConnectImplResult{
            .medium = Medium::BLUETOOTH,
            .status = {Status::kError},
            .operation_result_code = operation_result_code,
            .endpoint_channel = nullptr,
        }));

    EXPECT_EQ(pcp_handler.RequestConnection(client_.get(),
                                            std::string(kTestEndpointId), info,
                                            connection_options),
              Status{Status::kError});

    bwu.Shutdown();
    pcp_handler.DisconnectFromEndpointManager();
  }

  MockConnectionListener mock_connection_listener_;
  // The info passed to `initiated_cb` by the last successful
  // RequestConnection().
  ConnectionResponseInfo last_connection_response_info_;
  MockDiscoveryListener mock_discovery_listener_;
  ConnectionListener connection_listener_{
      .initiated_cb = mock_connection_listener_.initiated_cb.AsStdFunction(),
      .accepted_cb = mock_connection_listener_.accepted_cb.AsStdFunction(),
      .rejected_cb = mock_connection_listener_.rejected_cb.AsStdFunction(),
      .disconnected_cb =
          mock_connection_listener_.disconnected_cb.AsStdFunction(),
      .bandwidth_changed_cb =
          mock_connection_listener_.bandwidth_changed_cb.AsStdFunction(),
  };
  DiscoveryListener GetDiscoveryListener() {
    return DiscoveryListener{
        .endpoint_found_cb =
            mock_discovery_listener_.endpoint_found_cb.AsStdFunction(),
        .endpoint_lost_cb =
            mock_discovery_listener_.endpoint_lost_cb.AsStdFunction(),
        .endpoint_distance_changed_cb =
            mock_discovery_listener_.endpoint_distance_changed_cb
                .AsStdFunction(),
    };
  }

  SetSafeToDisconnect set_safe_to_disconnect_{true};
  MediumEnvironment& env_ = MediumEnvironment::Instance();
  NiceMock<MockNearbyDevice> mock_device_;
  MacAddress remote_mac_address_;
  nearby::analytics::MockAnalyticsRecorder* mock_analytics_recorder_ptr_;
  std::unique_ptr<ClientProxy> client_;
};

TEST_P(BasePcpHandlerTest, ConstructorDestructorWorks) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  SUCCEED();
  bwu.Shutdown();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, StartAdvertisingChangesState) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableDct, true);
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartAdvertising(client_.get(), &pcp_handler);
  bwu.Shutdown();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, StopAdvertisingChangesState) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartAdvertising(client_.get(), &pcp_handler);
  EXPECT_CALL(pcp_handler, StopAdvertisingImpl(client_.get())).Times(1);
  EXPECT_TRUE(client_->IsAdvertising());
  pcp_handler.StopAdvertising(client_.get());
  EXPECT_FALSE(client_->IsAdvertising());
  bwu.Shutdown();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, StartDiscoveryChangesState) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  bwu.Shutdown();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, StartDiscoveryFails) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  DiscoveryOptions discovery_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // is_out_of_band_connection,
      "",     // fast_advertisement_service_uuid
      true,   // low_power
  };
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kError},
          .mediums = {},
      }));
  EXPECT_EQ(
      pcp_handler.StartDiscovery(client_.get(), "service", discovery_options,
                                 GetDiscoveryListener()),
      Status{Status::kError});
  bwu.Shutdown();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, StopDiscoveryChangesState) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_.get())).Times(1);
  EXPECT_TRUE(client_->IsDiscovering());
  pcp_handler.StopDiscovery(client_.get());
  EXPECT_FALSE(client_->IsDiscovering());
  bwu.Shutdown();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, StartStopStartDiscoveryClearsEndpoints) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  pcp_handler.OnEndpointFound(
      client_.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {
              "DEFG",
              ByteArray("1"),
              "service",
              connect_medium,
              WebRtcState::kUndefined,
          },
          MockContext{nullptr},
      }));
  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_.get())).Times(1);
  pcp_handler.StopDiscovery(client_.get());
  EXPECT_FALSE(client_->IsDiscovering());
  StartDiscovery(client_.get(), &pcp_handler);
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, ShouldLostEndpointWhenReportInstantLost) {
  env_.Start({.use_simulated_clock = true});
  BooleanMediumSelector allowed{
      .bluetooth = true,
      .ble = true,
      .wifi_lan = true,
  };

  auto endpoint = std::make_shared<MockDiscoveredEndpoint>(
      MockDiscoveredEndpoint{{"ABCD", ByteArray("1234"), "service", Medium::BLE,
                              WebRtcState::kUndefined},
                             MockContext{nullptr}});

  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  pcp_handler.OnEndpointFound(client_.get(), endpoint);
  EXPECT_TRUE(pcp_handler.HasDiscoveredEndpoint("ABCD"));
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints("ABCD").size(), 1);
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call);
  pcp_handler.OnInstantLost(client_.get(), endpoint);
  EXPECT_FALSE(pcp_handler.HasDiscoveredEndpoint("ABCD"));
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints("ABCD").size(), 0);
  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_.get())).Times(1);
  pcp_handler.StopDiscovery(client_.get());
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, ShouldLostAllEndpointsWhenReportInstantLost) {
  env_.Start({.use_simulated_clock = true});
  BooleanMediumSelector allowed{
      .bluetooth = true,
      .ble = true,
      .wifi_lan = true,
  };

  auto endpoint = std::make_shared<MockDiscoveredEndpoint>(
      MockDiscoveredEndpoint{{"ABCD", ByteArray("1234"), "service", Medium::BLE,
                              WebRtcState::kUndefined},
                             MockContext{nullptr}});
  auto endpoint_bluetooth = std::make_shared<MockDiscoveredEndpoint>(
      MockDiscoveredEndpoint{{"ABCD", ByteArray("1234"), "service",
                              Medium::BLUETOOTH, WebRtcState::kUndefined},
                             MockContext{nullptr}});

  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  pcp_handler.OnEndpointFound(client_.get(), endpoint);
  pcp_handler.OnEndpointFound(client_.get(), endpoint_bluetooth);
  EXPECT_TRUE(pcp_handler.HasDiscoveredEndpoint("ABCD"));
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints("ABCD").size(), 2);
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call);
  pcp_handler.OnInstantLost(client_.get(), endpoint);
  EXPECT_FALSE(pcp_handler.HasDiscoveredEndpoint("ABCD"));
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints("ABCD").size(), 0);
  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_.get())).Times(1);
  pcp_handler.StopDiscovery(client_.get());
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, HasDiscoveredEndpoint) {
  env_.Start({.use_simulated_clock = true});
  BooleanMediumSelector allowed{
      .bluetooth = true,
      .ble = true,
  };

  auto endpoint_ble = std::make_shared<MockDiscoveredEndpoint>(
      MockDiscoveredEndpoint{{"ABCD", ByteArray("1234"), "service", Medium::BLE,
                              WebRtcState::kUndefined},
                             MockContext{nullptr}});
  auto endpoint_bt = std::make_shared<MockDiscoveredEndpoint>(
      MockDiscoveredEndpoint{{"ABCD", ByteArray("1234"), "service",
                              Medium::BLUETOOTH, WebRtcState::kUndefined},
                             MockContext{nullptr}});

  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler, allowed);

  EXPECT_FALSE(pcp_handler.HasDiscoveredEndpoint("ABCD"));
  EXPECT_FALSE(pcp_handler.HasDiscoveredEndpoint("UNKNOWN"));

  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  pcp_handler.OnEndpointFound(client_.get(), endpoint_ble);
  EXPECT_TRUE(pcp_handler.HasDiscoveredEndpoint("ABCD"));

  pcp_handler.OnEndpointFound(client_.get(), endpoint_bt);
  EXPECT_TRUE(pcp_handler.HasDiscoveredEndpoint("ABCD"));

  // Lose BLE endpoint, BT endpoint still exists
  pcp_handler.OnEndpointLost(client_.get(), *endpoint_ble);
  EXPECT_TRUE(pcp_handler.HasDiscoveredEndpoint("ABCD"));

  // Lose BT endpoint, no endpoints left
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call);
  pcp_handler.OnEndpointLost(client_.get(), *endpoint_bt);
  EXPECT_FALSE(pcp_handler.HasDiscoveredEndpoint("ABCD"));

  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_.get())).Times(1);
  pcp_handler.StopDiscovery(client_.get());
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, WifiMediumFailFallBackToBT) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
      .wifi_lan = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pCluster,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl(client_.get(), service_id, _))
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));

  EXPECT_EQ(
      pcp_handler.StartDiscovery(client_.get(), service_id, discovery_options,
                                 GetDiscoveryListener()),
      Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnectionWifiLanFail(endpoint_id, std::move(channel_a), channel_b,
                               client_.get(), &pcp_handler);
  LOG(INFO) << "RequestConnection complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, RequestConnectionChangesState) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnection("1234", std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);
  LOG(INFO) << "RequestConnection complete";
  EXPECT_TRUE(pcp_handler.HasOutgoingConnectionsForTest(client_.get()));
  EXPECT_FALSE(pcp_handler.HasIncomingConnectionsForTest(client_.get()));
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

// Verifies that the connection token registered for a new connection is derived
// from the raw UKEY2 authentication token the same way Android derives it, so
// that both sides of a cross-platform connection log the same token.
TEST_P(BasePcpHandlerTest, RequestConnectionSetsAndroidCompatibleToken) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnection("1234", std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);

  const ByteArray& raw_auth_token =
      last_connection_response_info_.raw_authentication_token;
  ASSERT_FALSE(raw_auth_token.Empty());
  EXPECT_EQ(client_->GetConnectionToken("1234"),
            ComputeAndroidConnectionToken(raw_auth_token));

  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, CanRequestConnectionPresence) {
  env_.Start();
  FakePresenceDeviceProvider provider;
  EXPECT_CALL(provider.local_device_, GetType)
      .WillRepeatedly(Return(NearbyDevice::Type::kPresenceDevice));
  EXPECT_CALL(provider.local_device_, ToProtoBytes).WillRepeatedly([]() {
    location::nearby::connections::PresenceDevice presence_device;
    presence_device.set_endpoint_id("TEST");
    presence_device.set_device_id(2468);
    presence_device.add_identity_type(1);
    presence_device.add_actions(1);
    presence_device.add_actions(2);
    presence_device.add_actions(3);
    presence_device.add_actions(4);
    presence_device.add_discovery_medium(
        location::nearby::connections::ConnectionRequestFrame::BLUETOOTH);
    std::string serialized = presence_device.SerializeAsString();
    EXPECT_FALSE(serialized.empty());
    return serialized;
  });
  client_->RegisterDeviceProvider(&provider);
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnection("1234", std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);
  LOG(INFO) << "RequestConnection complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
}

TEST_P(BasePcpHandlerTest, CanRequestConnectionLegacy) {
  env_.Start();
  FakePresenceDeviceProvider provider;
  EXPECT_CALL(provider.local_device_, GetType)
      .WillRepeatedly(Return(NearbyDevice::Type::kUnknownDevice));
  EXPECT_CALL(provider.local_device_, ToProtoBytes);
  client_->RegisterDeviceProvider(&provider);
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnection("1234", std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);
  LOG(INFO) << "RequestConnection complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, RequestConnectionV3) {
  env_.Start();
  FakePresenceDeviceProvider provider;
  EXPECT_CALL(provider.local_device_, GetType)
      .WillRepeatedly(Return(NearbyDevice::Type::kUnknownDevice));
  EXPECT_CALL(provider.local_device_, ToProtoBytes);
  client_->RegisterDeviceProvider(&provider);
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnectionV3(mock_device_, std::move(channel_a), channel_b,
                      client_.get(), &pcp_handler, connect_medium, &provider);
  LOG(INFO) << "RequestConnectionV3 complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, RequestConnectionV3_AuthenticationFailure) {
  env_.Start();
  FakePresenceDeviceProvider provider;
  provider.SetAuthenticationStatus(AuthenticationStatus::kFailure);
  EXPECT_CALL(provider.local_device_, GetType)
      .WillRepeatedly(Return(NearbyDevice::Type::kUnknownDevice));
  EXPECT_CALL(provider.local_device_, ToProtoBytes);
  client_->RegisterDeviceProvider(&provider);
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnectionV3(
      mock_device_, std::move(channel_a), channel_b, client_.get(),
      &pcp_handler, connect_medium, &provider, /*flag=*/nullptr,
      /*expected_result=*/{Status::kSuccess},
      /*expected_authentication_status=*/AuthenticationStatus::kFailure);
  LOG(INFO) << "RequestConnectionV3 complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, RequestConnectionV3_ConnectImplFailure) {
  env_.Start();
  FakePresenceDeviceProvider provider;
  EXPECT_CALL(provider.local_device_, GetType)
      .WillRepeatedly(Return(NearbyDevice::Type::kUnknownDevice));
  client_->RegisterDeviceProvider(&provider);
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnectionForConnectFailure(connect_medium);
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  ConnectionRequestInfo info{
      .endpoint_info = ByteArray{"ABCD"},
      .listener = connection_listener_,
  };
  ConnectionOptions connection_options{
      .remote_bluetooth_mac_address = remote_mac_address_,
      .keep_alive_interval_millis =
          FeatureFlags::GetInstance().GetFlags().keep_alive_interval_millis,
      .keep_alive_timeout_millis =
          FeatureFlags::GetInstance().GetFlags().keep_alive_timeout_millis,
  };
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  EXPECT_CALL(pcp_handler, CanSendOutgoingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_CALL(pcp_handler, GetStrategy)
      .WillRepeatedly(Return(Strategy::kP2pCluster));
  // Simulate successful discovery.
  auto encryption_runner = std::make_unique<EncryptionRunner>();
  auto allowed_mediums = pcp_handler.GetDiscoveryMediums(client_.get());

  EXPECT_CALL(pcp_handler, ConnectImpl)
      .WillRepeatedly(
          [connect_medium](ClientProxy* client,
                           MockPcpHandler::DiscoveredEndpoint* endpoint) {
            return MockPcpHandler::ConnectImplResult{
                .medium = connect_medium,
                .status = {Status::kError},
                .endpoint_channel = nullptr,
            };
          });

  for (const auto& discovered_medium : allowed_mediums) {
    pcp_handler.OnEndpointFound(
        client_.get(),
        std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
            {
                mock_device_.GetEndpointId(),
                info.endpoint_info,
                "service",
                discovered_medium,
                WebRtcState::kUndefined,
            },
            MockContext{nullptr},
        }));
  }

  Status expected_result = {Status::kError};
  EXPECT_EQ(pcp_handler.RequestConnectionV3(client_.get(), mock_device_, info,
                                            connection_options),
            expected_result);
  LOG(INFO) << "RequestConnectionV3 complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, RequestConnection_ConnectImplFailure) {
  env_.Start();
  FakePresenceDeviceProvider provider;
  EXPECT_CALL(provider.local_device_, GetType)
      .WillRepeatedly(Return(NearbyDevice::Type::kUnknownDevice));
  client_->RegisterDeviceProvider(&provider);
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnectionForConnectFailure(connect_medium);
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  ConnectionRequestInfo info{
      .endpoint_info = ByteArray{"ABCD"},
      .listener = connection_listener_,
  };
  ConnectionOptions connection_options{
      .remote_bluetooth_mac_address = remote_mac_address_,
      .keep_alive_interval_millis =
          FeatureFlags::GetInstance().GetFlags().keep_alive_interval_millis,
      .keep_alive_timeout_millis =
          FeatureFlags::GetInstance().GetFlags().keep_alive_timeout_millis,
  };
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  EXPECT_CALL(pcp_handler, CanSendOutgoingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_CALL(pcp_handler, GetStrategy)
      .WillRepeatedly(Return(Strategy::kP2pCluster));
  // Simulate successful discovery.
  auto encryption_runner = std::make_unique<EncryptionRunner>();
  auto allowed_mediums = pcp_handler.GetDiscoveryMediums(client_.get());

  EXPECT_CALL(pcp_handler, ConnectImpl)
      .WillRepeatedly(
          [connect_medium](ClientProxy* client,
                           MockPcpHandler::DiscoveredEndpoint* endpoint) {
            return MockPcpHandler::ConnectImplResult{
                .medium = connect_medium,
                .status = {Status::kError},
                .endpoint_channel = nullptr,
            };
          });

  for (const auto& discovered_medium : allowed_mediums) {
    pcp_handler.OnEndpointFound(
        client_.get(),
        std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
            {
                std::string(kTestEndpointId),
                info.endpoint_info,
                "service",
                discovered_medium,
                WebRtcState::kUndefined,
            },
            MockContext{nullptr},
        }));
  }
  Status expected_result = {Status::kError};
  EXPECT_EQ(
      pcp_handler.RequestConnection(client_.get(), std::string(kTestEndpointId),
                                    info, connection_options),
      expected_result);
  LOG(INFO) << "RequestConnection complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, IoError_RequestConnectionV3Fails) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(AtLeast(1));
  EXPECT_CALL(*channel_b, CloseImpl).Times(AtLeast(1));
  channel_b->broken_write_ = true;
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnectionV3(mock_device_, std::move(channel_a), channel_b,
                      client_.get(), &pcp_handler, connect_medium, nullptr,
                      nullptr, {Status::kEndpointIoError});
  LOG(INFO) << "RequestConnectionV3 complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, IoError_RequestConnectionFails) {
  env_.Start();
  std::string endpoint_id{"1234"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(AtLeast(1));
  EXPECT_CALL(*channel_b, CloseImpl).Times(AtLeast(1));
  channel_b->broken_write_ = true;
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  RequestConnection(endpoint_id, std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium, nullptr,
                    {Status::kEndpointIoError});
  LOG(INFO) << "RequestConnection complete";
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, AcceptConnectionChangesState) {
  env_.Start();
  std::string endpoint_id{"1234"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  RequestConnection(endpoint_id, std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);
  LOG(INFO) << "Attempting to accept connection: id=" << endpoint_id;
  EXPECT_EQ(pcp_handler.AcceptConnection(client_.get(), endpoint_id, {}),
            Status{Status::kSuccess});
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
  LOG(INFO) << "Closing connection: id=" << endpoint_id;
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, RejectConnectionChangesState) {
  env_.Start();
  std::string endpoint_id{"1234"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(1);
  RequestConnection(endpoint_id, std::move(channel_pair.first), channel_b,
                    client_.get(), &pcp_handler, connect_medium);
  LOG(INFO) << "Attempting to reject connection: id=" << endpoint_id;
  EXPECT_EQ(pcp_handler.RejectConnection(client_.get(), endpoint_id),
            Status{Status::kSuccess});
  LOG(INFO) << "Closing connection: id=" << endpoint_id;
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, OnIncomingFrameChangesState) {
  env_.Start();
  std::string endpoint_id{"1234"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  RequestConnection(endpoint_id, std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);
  LOG(INFO) << "Attempting to accept connection: id=" << endpoint_id;
  EXPECT_CALL(mock_connection_listener_.accepted_cb, Call).Times(1);
  EXPECT_CALL(mock_connection_listener_.disconnected_cb, Call)
      .Times(AtLeast(0));
  EXPECT_EQ(pcp_handler.AcceptConnection(client_.get(), endpoint_id, {}),
            Status{Status::kSuccess});
  LOG(INFO) << "Simulating remote accept: id=" << endpoint_id;
  OsInfo os_info;
  auto frame = parser::FromBytes(
      parser::ForConnectionResponse(Status::kSuccess, os_info, "device_name"));
  EXPECT_CALL(mock_connection_listener_.bandwidth_changed_cb, Call).Times(1);
  pcp_handler.OnIncomingFrame(frame.result(), endpoint_id, client_.get(),
                              connect_medium);
  LOG(INFO) << "Closing connection: id=" << endpoint_id;
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, OnIncomingFrameDuplicateFrameDoesNotDeadlock) {
  env_.Start();
  std::string endpoint_id{"1234"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscovery(client_.get(), &pcp_handler);
  auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
  auto connect_medium = mediums[mediums.size() - 1];
  auto channel_pair = SetupConnection(connect_medium);
  auto& channel_a = channel_pair.first;
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_a, CloseImpl).Times(1);
  EXPECT_CALL(*channel_b, CloseImpl).Times(1);
  RequestConnection(endpoint_id, std::move(channel_a), channel_b, client_.get(),
                    &pcp_handler, connect_medium);
  LOG(INFO) << "Attempting to accept connection: id=" << endpoint_id;
  EXPECT_CALL(mock_connection_listener_.accepted_cb, Call).Times(1);
  EXPECT_CALL(mock_connection_listener_.disconnected_cb, Call)
      .Times(AtLeast(0));
  EXPECT_EQ(pcp_handler.AcceptConnection(client_.get(), endpoint_id, {}),
            Status{Status::kSuccess});
  LOG(INFO) << "Simulating remote accept: id=" << endpoint_id;
  OsInfo os_info;
  auto frame = parser::FromBytes(
      parser::ForConnectionResponse(Status::kSuccess, os_info, "device_name"));
  EXPECT_CALL(mock_connection_listener_.bandwidth_changed_cb, Call).Times(1);
  pcp_handler.OnIncomingFrame(frame.result(), endpoint_id, client_.get(),
                              connect_medium);
  LOG(INFO) << "Simulating duplicate remote accept: id=" << endpoint_id;
  pcp_handler.OnIncomingFrame(frame.result(), endpoint_id, client_.get(),
                              connect_medium);
  LOG(INFO) << "Closing connection: id=" << endpoint_id;
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, DestructorIsCalledOnProtocolEndpoint) {
  env_.Start();
  std::atomic_int destroyed_flag = 0;
  int mediums_count = 0;
  {
    std::string endpoint_id{"1234"};
    Mediums m;
    EndpointChannelManager ecm;
    EndpointManager em(&ecm);
    BwuManager bwu(m, em, ecm, {}, {});
    MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
    StartDiscovery(client_.get(), &pcp_handler);
    auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
    auto connect_medium = mediums[mediums.size() - 1];
    auto channel_pair = SetupConnection(connect_medium);
    auto& channel_a = channel_pair.first;
    std::shared_ptr<MockEndpointChannel> channel_b =
        std::move(channel_pair.second);
    EXPECT_CALL(*channel_a, CloseImpl).Times(1);
    EXPECT_CALL(*channel_b, CloseImpl).Times(1);
    RequestConnection(endpoint_id, std::move(channel_a), channel_b,
                      client_.get(), &pcp_handler, connect_medium,
                      &destroyed_flag);
    mediums_count = mediums.size();
    LOG(INFO) << "Attempting to accept connection: id=" << endpoint_id;
    EXPECT_EQ(pcp_handler.AcceptConnection(client_.get(), endpoint_id, {}),
              Status{Status::kSuccess});
    EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
    LOG(INFO) << "Closing connection: id=" << endpoint_id;
    channel_b->Close();
    bwu.Shutdown();
    pcp_handler.DisconnectFromEndpointManager();
  }
  EXPECT_EQ(destroyed_flag.load(), mediums_count);
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, MultipleMediumsProduceSingleEndpointLostEvent) {
  env_.Start();
  BooleanMediumSelector allowed = GetParam();
  if (allowed.Count(true) < 2) {
    // Ignore single-medium test cases, and implicit "all mediums" case.
    SUCCEED();
    return;
  }
  std::atomic_int destroyed_flag = 0;
  int mediums_count = 0;
  {
    std::string endpoint_id{"1234"};
    Mediums m;
    EndpointChannelManager ecm;
    EndpointManager em(&ecm);
    BwuManager bwu(m, em, ecm, {}, {});
    MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
    StartDiscovery(client_.get(), &pcp_handler);
    auto mediums = pcp_handler.GetDiscoveryMediums(client_.get());
    auto connect_medium = mediums[mediums.size() - 1];
    auto channel_pair = SetupConnection(connect_medium);
    auto& channel_a = channel_pair.first;
    std::shared_ptr<MockEndpointChannel> channel_b =
        std::move(channel_pair.second);
    EXPECT_CALL(*channel_a, CloseImpl).Times(1);
    EXPECT_CALL(*channel_b, CloseImpl).Times(1);
    EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call).Times(1);
    RequestConnection(endpoint_id, std::move(channel_a), channel_b,
                      client_.get(), &pcp_handler, connect_medium,
                      &destroyed_flag);
    auto allowed_mediums = pcp_handler.GetDiscoveryMediums(client_.get());
    mediums_count = allowed_mediums.size();
    LOG(INFO) << "Attempting to accept connection: id=" << endpoint_id;
    EXPECT_EQ(pcp_handler.AcceptConnection(client_.get(), endpoint_id, {}),
              Status{Status::kSuccess});
    EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));
    auto discovered_endpoints = pcp_handler.GetDiscoveredEndpoints(endpoint_id);
    ASSERT_FALSE(discovered_endpoints.empty());
    pcp_handler.OnEndpointLost(client_.get(), *discovered_endpoints.front());
    EXPECT_TRUE(pcp_handler.HasDiscoveredEndpoint(endpoint_id));
    for (const auto* endpoint :
         pcp_handler.GetDiscoveredEndpoints(endpoint_id)) {
      pcp_handler.OnEndpointLost(client_.get(), *endpoint);
    }
    EXPECT_FALSE(pcp_handler.HasDiscoveredEndpoint(endpoint_id));
    EXPECT_FALSE(client_->IsConnectedToEndpoint(endpoint_id));
    LOG(INFO) << "Closing connection: id=" << endpoint_id;
    channel_b->Close();
    bwu.Shutdown();
    pcp_handler.DisconnectFromEndpointManager();
  }
  EXPECT_EQ(destroyed_flag.load(), mediums_count);
  env_.Stop();
}

INSTANTIATE_TEST_SUITE_P(ParameterizedBasePcpHandlerTest, BasePcpHandlerTest,
                         ::testing::ValuesIn(kTestCases));

TEST_F(BasePcpHandlerTest, StripOutWifiHotspotMedium) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  ConnectionInfo connection_info;
  connection_info.supported_mediums = {Medium::WIFI_LAN, Medium::WIFI_HOTSPOT,
                                       Medium::BLUETOOTH};
  pcp_handler.StripOutWifiHotspotMedium(connection_info);
  EXPECT_THAT(
      connection_info.supported_mediums,
      ::testing::UnorderedElementsAre(Medium::WIFI_LAN, Medium::BLUETOOTH));

  ConnectionInfo connection_info2;
  connection_info2.supported_mediums = {Medium::WIFI_HOTSPOT,
                                        Medium::BLUETOOTH};
  pcp_handler.StripOutWifiHotspotMedium(connection_info2);
  EXPECT_THAT(
      connection_info2.supported_mediums,
      ::testing::UnorderedElementsAre(Medium::WIFI_HOTSPOT, Medium::BLUETOOTH));
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, StartDiscoveryStripsAwdlWhenFlagDisabled) {
  for (bool enable_awdl : {true, false}) {
    RunStripAwdlFlagTest(
        enable_awdl,
        [this, enable_awdl](ClientProxy* client, MockPcpHandler* pcp_handler) {
          DiscoveryOptions options{
              {Strategy::kP2pCluster,
               BooleanMediumSelector{.bluetooth = true, .awdl = true}},
          };
          StartDiscoveryWithOptions(client, pcp_handler, options);
          EXPECT_EQ(client->GetDiscoveryOptions().allowed.awdl, enable_awdl);
          EXPECT_TRUE(client->GetDiscoveryOptions().allowed.bluetooth);
        });
  }
}

TEST_F(BasePcpHandlerTest, StartAdvertisingStripsAwdlWhenFlagDisabled) {
  for (bool enable_awdl : {true, false}) {
    RunStripAwdlFlagTest(
        enable_awdl,
        [this, enable_awdl](ClientProxy* client, MockPcpHandler* pcp_handler) {
          AdvertisingOptions options{
              {Strategy::kP2pCluster,
               BooleanMediumSelector{.bluetooth = true, .awdl = true}},
          };
          StartAdvertisingWithOptions(client, pcp_handler, options);
          EXPECT_EQ(client->GetAdvertisingOptions().allowed.awdl, enable_awdl);
          EXPECT_TRUE(client->GetAdvertisingOptions().allowed.bluetooth);
        });
  }
}

TEST_F(BasePcpHandlerTest, InjectEndpoint) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pPointToPoint,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call);
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl(client_.get(), service_id, _))
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));
  EXPECT_EQ(
      pcp_handler.StartDiscovery(client_.get(), service_id, discovery_options,
                                 GetDiscoveryListener()),
      Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  EXPECT_CALL(pcp_handler, InjectEndpointImpl(client_.get(), service_id, _))
      .WillOnce([&pcp_handler, &endpoint_id](
                    ClientProxy* client, const std::string& service_id,
                    const OutOfBandConnectionMetadata& metadata) {
        pcp_handler.OnEndpointFound(
            client,
            std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                {
                    endpoint_id,
                    /*endpoint_info=*/ByteArray{"ABCD"},
                    service_id,
                    Medium::BLUETOOTH,
                    WebRtcState::kUndefined,
                },
                MockContext{nullptr},
            }));
        return Status{Status::kSuccess};
      });
  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       TestEndpointInfoChangedWhenEndpointDiscoveredOnMultipleMediums) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
      .ble = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pPointToPoint,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };

  EXPECT_CALL(pcp_handler, StartDiscoveryImpl)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));

  EXPECT_EQ(
      pcp_handler.StartDiscovery(client_.get(), service_id, discovery_options,
                                 GetDiscoveryListener()),
      Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  ::testing::InSequence seq;
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call)
      .WillOnce([id = endpoint_id](const std::string& endpoint_id,
                                   const ByteArray& endpoint_info,
                                   const std::string& service_id) {
        EXPECT_EQ(endpoint_id, id);
        EXPECT_EQ(endpoint_info, ByteArray{"ABCD"});
      });

  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call)
      .WillOnce([id = endpoint_id](const std::string& endpoint_id) {
        EXPECT_EQ(endpoint_id, id);
      });

  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call)
      .WillOnce([id = endpoint_id](const std::string& endpoint_id,
                                   const ByteArray& endpoint_info,
                                   const std::string& service_id) {
        EXPECT_EQ(endpoint_id, id);
        EXPECT_EQ(endpoint_info, ByteArray{"ABCDEF"});
      });

  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call)
      .WillOnce([id = endpoint_id](const std::string& endpoint_id) {
        EXPECT_EQ(endpoint_id, id);
      });

  // Found endpoint on Bluetooth
  pcp_handler.OnEndpointFound(
      client_.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {
              endpoint_id,
              /*endpoint_info=*/ByteArray{"ABCD"},
              service_id,
              Medium::BLUETOOTH,
              WebRtcState::kUndefined,
          },
          MockContext{nullptr},
      }));
  // Found endpoint on BLE
  pcp_handler.OnEndpointFound(
      client_.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {
              endpoint_id,
              /*endpoint_info=*/ByteArray{"ABCD"},
              service_id,
              Medium::BLE,
              WebRtcState::kUndefined,
          },
          MockContext{nullptr},
      }));

  // Endpoint info changed on BLE
  pcp_handler.OnEndpointFound(
      client_.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {
              endpoint_id,
              /*endpoint_info=*/ByteArray{"ABCDEF"},
              service_id,
              Medium::BLE,
              WebRtcState::kUndefined,
          },
          MockContext{nullptr},
      }));

  pcp_handler.OnEndpointLost(client_.get(),
                             MockDiscoveredEndpoint{
                                 {
                                     endpoint_id,
                                     /*endpoint_info=*/ByteArray{"ABCDEF"},
                                     service_id,
                                     Medium::BLE,
                                     WebRtcState::kUndefined,
                                 },
                                 MockContext{nullptr},
                             });

  env_.Sync(false);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestStartStopEndpointLostAlarm) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pPointToPoint,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));
  EXPECT_EQ(pcp_handler.StartDiscovery(client_.get(), service_id,
                                       discovery_options, {}),
            Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  EXPECT_CALL(pcp_handler, InjectEndpointImpl)
      .WillOnce([&pcp_handler, &endpoint_id](
                    ClientProxy* client, const std::string& service_id,
                    const OutOfBandConnectionMetadata& metadata) {
        pcp_handler.OnEndpointFound(
            client,
            std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                {
                    endpoint_id,
                    /*endpoint_info=*/ByteArray{"ABCD"},
                    service_id,
                    Medium::BLUETOOTH,
                    WebRtcState::kUndefined,
                },
                MockContext{nullptr},
            }));
        return Status{Status::kSuccess};
      });
  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints(Medium::BLUETOOTH).size(), 1);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  pcp_handler.StartEndpointLostByMediumAlarms(client_.get(), Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  pcp_handler.StopEndpointLostByMediumAlarm(client_->GetClientId(), endpoint_id,
                                            Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestStartEndpointLostByMediumAlarms) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pPointToPoint,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));
  EXPECT_EQ(pcp_handler.StartDiscovery(client_.get(), service_id,
                                       discovery_options, {}),
            Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  EXPECT_CALL(pcp_handler, InjectEndpointImpl)
      .WillOnce([&pcp_handler, &endpoint_id](
                    ClientProxy* client, const std::string& service_id,
                    const OutOfBandConnectionMetadata& metadata) {
        pcp_handler.OnEndpointFound(
            client,
            std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                {
                    endpoint_id,
                    /*endpoint_info=*/ByteArray{"ABCD"},
                    service_id,
                    Medium::BLUETOOTH,
                    WebRtcState::kUndefined,
                },
                MockContext{nullptr},
            }));
        return Status{Status::kSuccess};
      });
  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints(Medium::BLUETOOTH).size(), 1);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  pcp_handler.StartEndpointLostByMediumAlarms(client_.get(), Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  absl::SleepFor(absl::Seconds(11));
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints(Medium::BLUETOOTH).size(), 0);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       TestStartEndpointLostByMediumAlarmsMultipleEndpoints) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id_1{"ABCD"};
  std::string endpoint_id_2{"EFGH"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pPointToPoint,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));
  EXPECT_EQ(pcp_handler.StartDiscovery(client_.get(), service_id,
                                       discovery_options, {}),
            Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  EXPECT_CALL(pcp_handler, InjectEndpointImpl)
      .WillOnce([&pcp_handler, &endpoint_id_1](
                    ClientProxy* client, const std::string& service_id,
                    const OutOfBandConnectionMetadata& metadata) {
        pcp_handler.OnEndpointFound(
            client,
            std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                {
                    endpoint_id_1,
                    /*endpoint_info=*/ByteArray{"ABCD"},
                    service_id,
                    Medium::BLUETOOTH,
                    WebRtcState::kUndefined,
                },
                MockContext{nullptr},
            }));
        return Status{Status::kSuccess};
      })
      .WillOnce([&pcp_handler, &endpoint_id_2](
                    ClientProxy* client, const std::string& service_id,
                    const OutOfBandConnectionMetadata& metadata) {
        pcp_handler.OnEndpointFound(
            client,
            std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                {
                    endpoint_id_2,
                    /*endpoint_info=*/ByteArray{"EFGH"},
                    service_id,
                    Medium::BLUETOOTH,
                    WebRtcState::kUndefined,
                },
                MockContext{nullptr},
            }));
        return Status{Status::kSuccess};
      });

  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });

  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints(Medium::BLUETOOTH).size(), 2);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  pcp_handler.StartEndpointLostByMediumAlarms(client_.get(), Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 2);
  absl::SleepFor(absl::Seconds(11));
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints(Medium::BLUETOOTH).size(), 0);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestEndpointFoundStopsAlarm) {
  env_.Start();
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{
      .bluetooth = true,
  };
  DiscoveryOptions discovery_options{
      {
          Strategy::kP2pPointToPoint,
          allowed,
      },
      false,  // auto_upgrade_bandwidth;
      false,  // enforce_topology_constraints;
  };
  EXPECT_CALL(pcp_handler, StartDiscoveryImpl)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kSuccess},
          .mediums = allowed.GetMediums(true),
      }));
  EXPECT_EQ(pcp_handler.StartDiscovery(client_.get(), service_id,
                                       discovery_options, {}),
            Status{Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());

  bool first_call = true;
  EXPECT_CALL(pcp_handler, InjectEndpointImpl)
      .Times(2)
      .WillRepeatedly([&pcp_handler, &endpoint_id, &first_call](
                          ClientProxy* client, const std::string& service_id,
                          const OutOfBandConnectionMetadata& metadata) {
        ByteArray endpoint_info;
        if (first_call) {
          endpoint_info = ByteArray("ABCD");
        } else {
          endpoint_info = ByteArray("ABCDE");
        }
        first_call = false;
        pcp_handler.OnEndpointFound(
            client,
            std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                {
                    endpoint_id,
                    endpoint_info,
                    service_id,
                    Medium::BLUETOOTH,
                    WebRtcState::kUndefined,
                },
                MockContext{nullptr},
            }));
        return Status{Status::kSuccess};
      });
  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  EXPECT_EQ(pcp_handler.GetDiscoveredEndpoints(Medium::BLUETOOTH).size(), 1);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  pcp_handler.StartEndpointLostByMediumAlarms(client_.get(), Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  pcp_handler.InjectEndpoint(
      client_.get(), service_id,
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  env_.Stop();
}

TEST_P(BasePcpHandlerTest, TestGetConnectionInfosFromMediums) {
  env_.Start();
  Mediums mediums;
  EndpointChannelManager endpoint_channel_manager;
  EndpointManager endpoint_manager(&endpoint_channel_manager);
  BwuManager bwu_manager(mediums, endpoint_manager, endpoint_channel_manager,
                         {}, {});
  MockPcpHandler pcp_handler(&mediums, &endpoint_manager,
                             &endpoint_channel_manager, &bwu_manager);
  BooleanMediumSelector selector = GetParam();
  // Flip on a medium we should not get info for.
  selector.web_rtc = true;
  std::vector<ConnectionInfoVariant> infos =
      pcp_handler.GetConnectionInfoFromResult(
          "service", {.mediums = selector.GetMediums(true)});
  // Make sure we don't count webrtc.
  EXPECT_EQ(infos.size(), selector.Count(true) - 1);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestCanStartListeningForIncomingConnections) {
  env_.Start();
  Mediums mediums;
  EndpointChannelManager endpoint_channel_manager;
  EndpointManager endpoint_manager(&endpoint_channel_manager);
  BwuManager bwu_manager(mediums, endpoint_manager, endpoint_channel_manager,
                         {}, {});
  MockPcpHandler pcp_handler(&mediums, &endpoint_manager,
                             &endpoint_channel_manager, &bwu_manager);
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .Times(1)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  v3::ConnectionListeningOptions options = {.strategy = Strategy::kP2pCluster,
                                            .enable_ble_listening = true,
                                            .enable_bluetooth_listening = true,
                                            .enable_wlan_listening = true};
  pcp_handler.StartListeningForIncomingConnections(client_.get(), "service",
                                                   options, {});
  EXPECT_TRUE(client_->IsListeningForIncomingConnections());
}

TEST_F(BasePcpHandlerTest, TestStartListeningForIncomingConnectionsBadStatus) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .Times(1)
      .WillOnce(Return(MockPcpHandler::StartOperationResult{
          .status = {Status::kAlreadyListening}}));
  v3::ConnectionListeningOptions options = {.strategy = Strategy::kP2pCluster,
                                            .enable_ble_listening = true,
                                            .enable_bluetooth_listening = true,
                                            .enable_wlan_listening = true};
  pcp_handler.StartListeningForIncomingConnections(client_.get(), "service",
                                                   options, {});
  EXPECT_FALSE(client_->IsListeningForIncomingConnections());
}

TEST_F(BasePcpHandlerTest, TestCanStopListeningForIncomingConnections) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .Times(1)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, StopListeningForIncomingConnectionsImpl).Times(1);
  v3::ConnectionListeningOptions options = {.strategy = Strategy::kP2pCluster,
                                            .enable_ble_listening = true,
                                            .enable_bluetooth_listening = true,
                                            .enable_wlan_listening = true};
  pcp_handler.StartListeningForIncomingConnections(client_.get(), "service",
                                                   options, {});
  pcp_handler.StopListeningForIncomingConnections(client_.get());
  EXPECT_FALSE(client_->IsListeningForIncomingConnections());
}

TEST_F(BasePcpHandlerTest,
       TestWifiLanStopListeningForIncomingConnectionsSuccessWhenStopped) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .Times(1)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, StopListeningForIncomingConnectionsImpl).Times(1);
  v3::ConnectionListeningOptions options = {.strategy = Strategy::kP2pCluster,
                                            .enable_ble_listening = true,
                                            .enable_bluetooth_listening = true,
                                            .enable_wlan_listening = true};
  pcp_handler.StartListeningForIncomingConnections(client_.get(), "service",
                                                   options, {});
  m.GetWifiLan().StopAcceptingConnections("service");
  pcp_handler.StopListeningForIncomingConnections(client_.get());
  EXPECT_FALSE(client_->IsListeningForIncomingConnections());
}

TEST_F(BasePcpHandlerTest, TestDeviceFilterForConnectionsWithUnknown) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kConnectionsDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "ABCD",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()->mutable_connection_request()->clear_connections_device();
  frame.mutable_v1()->mutable_connection_request()->clear_presence_device();
  ASSERT_FALSE(frame.v1().connection_request().has_connections_device());
  ASSERT_FALSE(frame.v1().connection_request().has_presence_device());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote endpoint"),
                      std::move(channel_pair.second), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());
  EXPECT_TRUE(pcp_handler.HasIncomingConnectionsForTest(client_.get()));
  EXPECT_FALSE(pcp_handler.HasOutgoingConnectionsForTest(client_.get()));
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestDeviceFilterForPresenceWithUnknown) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kPresenceDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "ABCD",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()->mutable_connection_request()->clear_connections_device();
  frame.mutable_v1()->mutable_connection_request()->clear_presence_device();
  ASSERT_FALSE(frame.v1().connection_request().has_connections_device());
  ASSERT_FALSE(frame.v1().connection_request().has_presence_device());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_EQ(pcp_handler
                .OnIncomingConnection(
                    client_.get(), ByteArray("remote endpoint"),
                    std::move(channel_pair.second), Medium::BLUETOOTH,
                    NearbyDevice::Type::kPresenceDevice)
                .value,
            Exception::Value::kIo);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestDeviceFilterForPresenceWithConnections) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kPresenceDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "ABCD",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()
      ->mutable_connection_request()
      ->mutable_connections_device()
      ->set_endpoint_id("ABCD");
  ASSERT_TRUE(frame.v1().connection_request().has_connections_device());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_EQ(pcp_handler
                .OnIncomingConnection(
                    client_.get(), ByteArray("remote endpoint"),
                    std::move(channel_pair.second), Medium::BLUETOOTH,
                    NearbyDevice::Type::kPresenceDevice)
                .value,
            Exception::Value::kIo);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestDeviceFilterForPresenceWithPresence) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kPresenceDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "ABCD",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()
      ->mutable_connection_request()
      ->mutable_presence_device()
      ->set_endpoint_id("ABCD");
  ASSERT_TRUE(frame.v1().connection_request().has_presence_device());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote endpoint"),
                      std::move(channel_pair.second), Medium::BLUETOOTH,
                      NearbyDevice::Type::kPresenceDevice)
                  .Ok());
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestDeviceFilterForConnectionsWithConnections) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kConnectionsDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "ABCD",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()
      ->mutable_connection_request()
      ->mutable_connections_device()
      ->set_endpoint_id("ABCD");
  ASSERT_TRUE(frame.v1().connection_request().has_connections_device());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote endpoint"),
                      std::move(channel_pair.second), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestDeviceFilterForConnectionsWithPresence) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kConnectionsDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "ABCD",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()
      ->mutable_connection_request()
      ->mutable_presence_device()
      ->set_endpoint_id("ABCD");
  ASSERT_TRUE(frame.v1().connection_request().has_presence_device());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_EQ(pcp_handler
                .OnIncomingConnection(
                    client_.get(), ByteArray("remote endpoint"),
                    std::move(channel_pair.second), Medium::BLUETOOTH,
                    NearbyDevice::Type::kConnectionsDevice)
                .value,
            Exception::Value::kIo);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, IncomingConnectionFailsWithEmptyEndpointId) {
  env_.Start({.use_simulated_clock = true});
  client_ = std::make_unique<ClientProxy>(CreateAnalyticsRecorder());
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kConnectionsDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_CALL(*mock_analytics_recorder_ptr_,
              OnStartedIncomingConnectionListening(_));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::string serialized_frame = parser::ForConnectionRequestConnections(
      {}, {
              .local_endpoint_id = "",
              .local_endpoint_info = ByteArray("local endpoint"),
          });
  // At this point the connection request doesn't have an endpoint ID field
  // set, so we do that here.
  location::nearby::connections::OfflineFrame frame;
  frame.ParseFromString(serialized_frame);
  frame.mutable_v1()->mutable_connection_request()->set_endpoint_id("");
  ASSERT_TRUE(frame.v1().connection_request().has_endpoint_id());
  channel_pair.first->Write(frame.SerializeAsString());
  EXPECT_CALL(*mock_analytics_recorder_ptr_, LogSession()).Times(3);
  EXPECT_CALL(*mock_analytics_recorder_ptr_, LogStartSession()).Times(3);
  EXPECT_CALL(
      *mock_analytics_recorder_ptr_,
      OnIncomingConnectionAttempt(
          location::nearby::proto::connections::INITIAL, Medium::BLUETOOTH,
          location::nearby::proto::connections::RESULT_ERROR, _, _, _));
  EXPECT_EQ(pcp_handler
                .OnIncomingConnection(
                    client_.get(), ByteArray("remote endpoint"),
                    std::move(channel_pair.second), Medium::BLUETOOTH,
                    NearbyDevice::Type::kConnectionsDevice)
                .value,
            Exception::Value::kIo);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, IncomingConnectionWithNoDataFailsWithoutLogging) {
  env_.Start({.use_simulated_clock = true});
  // Recreate ClientProxy so that AnalyticRecorder uses simulated clock.
  client_ = std::make_unique<ClientProxy>(CreateAnalyticsRecorder());
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  v3::ConnectionListeningOptions options = {
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = true,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = true,
      .listening_endpoint_type = NearbyDevice::Type::kConnectionsDevice};
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_CALL(*mock_analytics_recorder_ptr_,
              OnStartedIncomingConnectionListening(_));
  EXPECT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(client_.get(),
                                                        "service", options, {})
                  .first.Ok());
  ASSERT_TRUE(client_->IsListeningForIncomingConnections());
  ASSERT_TRUE(pcp_handler.CanReceiveIncomingConnection(client_.get()));
  auto [input_a, output_a] = CreatePipe();
  auto input_channel = std::make_unique<MockEndpointChannel>(
      std::move(input_a), std::move(output_a));
  EXPECT_CALL(*input_channel, Read())
      .WillRepeatedly(Return(ExceptionOr<ByteArray>(Exception::kNoData)));
  EXPECT_CALL(*mock_analytics_recorder_ptr_, LogSession()).Times(3);
  EXPECT_CALL(*mock_analytics_recorder_ptr_, LogStartSession()).Times(3);
  EXPECT_EQ(
      pcp_handler
          .OnIncomingConnection(client_.get(), ByteArray("remote endpoint"),
                                std::move(input_channel), Medium::BLUETOOTH,
                                NearbyDevice::Type::kConnectionsDevice)
          .value,
      Exception::Value::kNoData);
  client_.reset();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestNeedsToTurnOffAdvertisingMedium) {
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector old_meds{
      .bluetooth = true,
      .ble = true,
      .wifi_lan = false,
  };
  AdvertisingOptions old_opts, new_opts;
  old_opts.allowed = old_meds;
  BooleanMediumSelector new_meds{
      .bluetooth = false,
      .ble = true,
      .wifi_lan = false,
  };
  new_opts.allowed = new_meds;
  EXPECT_TRUE(pcp_handler.NeedsToTurnOffAdvertisingMedium(Medium::BLUETOOTH,
                                                          old_opts, new_opts));
  EXPECT_FALSE(pcp_handler.NeedsToTurnOffAdvertisingMedium(Medium::BLE,
                                                           old_opts, new_opts));
  EXPECT_FALSE(pcp_handler.NeedsToTurnOffAdvertisingMedium(Medium::WIFI_LAN,
                                                           old_opts, new_opts));
}

TEST_F(BasePcpHandlerTest, TestUpdateAdvertisingOptionsWorks) {
  env_.Start();
  AdvertisingOptions old_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      true,   // low_power
      false,  // enable_bluetooth_listening
  };
  AdvertisingOptions new_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // low_power
      true,   // enable_bluetooth_listening
  };
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartAdvertisingWithOptions(client_.get(), &pcp_handler, old_options);
  EXPECT_TRUE(client_->IsAdvertising());
  auto current_client_opts = client_->GetAdvertisingOptions();
  // check custom option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            old_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            old_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, old_options.low_power);
  EXPECT_EQ(current_client_opts.enable_bluetooth_listening,
            old_options.enable_bluetooth_listening);
  UpdateAdvertisingOptions(client_.get(), &pcp_handler, new_options,
                           {Status::kSuccess});
  EXPECT_TRUE(client_->IsAdvertising());
  current_client_opts = client_->GetAdvertisingOptions();
  // check new option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            new_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            new_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, new_options.low_power);
  EXPECT_EQ(current_client_opts.enable_bluetooth_listening,
            new_options.enable_bluetooth_listening);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestUpdateAdvertisingOptionsFailsWithBadStatus) {
  env_.Start();
  AdvertisingOptions old_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      true,   // low_power
      false,  // enable_bluetooth_listening
  };
  AdvertisingOptions new_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // low_power
      true,   // enable_bluetooth_listening
  };
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartAdvertisingWithOptions(client_.get(), &pcp_handler, old_options);
  EXPECT_TRUE(client_->IsAdvertising());
  auto current_client_opts = client_->GetAdvertisingOptions();
  // check custom option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            old_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            old_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, old_options.low_power);
  EXPECT_EQ(current_client_opts.enable_bluetooth_listening,
            old_options.enable_bluetooth_listening);
  UpdateAdvertisingOptions(client_.get(), &pcp_handler, new_options,
                           {Status::kBleError});
  EXPECT_TRUE(client_->IsAdvertising());
  current_client_opts = client_->GetAdvertisingOptions();
  // check new option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            old_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            old_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, old_options.low_power);
  EXPECT_EQ(current_client_opts.enable_bluetooth_listening,
            old_options.enable_bluetooth_listening);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestNeedsToTurnOffDiscoveryMedium) {
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector old_meds{
      .bluetooth = true,
      .ble = true,
      .wifi_lan = false,
  };
  DiscoveryOptions old_opts, new_opts;
  old_opts.allowed = old_meds;
  BooleanMediumSelector new_meds{
      .bluetooth = false,
      .ble = true,
      .wifi_lan = false,
  };
  new_opts.allowed = new_meds;
  EXPECT_TRUE(pcp_handler.NeedsToTurnOffDiscoveryMedium(Medium::BLUETOOTH,
                                                        old_opts, new_opts));
  EXPECT_FALSE(pcp_handler.NeedsToTurnOffDiscoveryMedium(Medium::BLE, old_opts,
                                                         new_opts));
  EXPECT_FALSE(pcp_handler.NeedsToTurnOffDiscoveryMedium(Medium::WIFI_LAN,
                                                         old_opts, new_opts));
}

TEST_F(BasePcpHandlerTest, TestUpdateDiscoveryOptionsWorks) {
  env_.Start();
  DiscoveryOptions old_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // is_out_of_band_connection,
      "",     // fast_advertisement_service_uuid
      false,  // low_power
  };
  DiscoveryOptions new_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // is_out_of_band_connection,
      "",     // fast_advertisement_service_uuid
      true,   // low_power
  };
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscoveryWithOptions(client_.get(), &pcp_handler, old_options);
  EXPECT_TRUE(client_->IsDiscovering());
  auto current_client_opts = client_->GetDiscoveryOptions();
  // check custom option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            old_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            old_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, old_options.low_power);
  EXPECT_EQ(current_client_opts.is_out_of_band_connection,
            old_options.is_out_of_band_connection);
  EXPECT_EQ(current_client_opts.fast_advertisement_service_uuid,
            old_options.fast_advertisement_service_uuid);
  UpdateDiscoveryOptions(client_.get(), &pcp_handler, new_options,
                         {Status::kSuccess});
  EXPECT_TRUE(client_->IsDiscovering());
  current_client_opts = client_->GetDiscoveryOptions();
  // check new option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            new_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            new_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, new_options.low_power);
  EXPECT_EQ(current_client_opts.is_out_of_band_connection,
            new_options.is_out_of_band_connection);
  EXPECT_EQ(current_client_opts.fast_advertisement_service_uuid,
            new_options.fast_advertisement_service_uuid);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestUpdateDiscoveryOptionsFailsWithBadStatus) {
  env_.Start();
  DiscoveryOptions old_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // is_out_of_band_connection,
      "",     // fast_advertisement_service_uuid
      false,  // low_power
  };
  DiscoveryOptions new_options{
      {},
      true,   // auto_upgrade_bandwidth
      true,   // enforce_topology_constraints
      false,  // is_out_of_band_connection,
      "",     // fast_advertisement_service_uuid
      true,   // low_power
  };
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartDiscoveryWithOptions(client_.get(), &pcp_handler, old_options);
  EXPECT_TRUE(client_->IsDiscovering());
  auto current_client_opts = client_->GetDiscoveryOptions();
  // check custom option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            old_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            old_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, old_options.low_power);
  EXPECT_EQ(current_client_opts.is_out_of_band_connection,
            old_options.is_out_of_band_connection);
  EXPECT_EQ(current_client_opts.fast_advertisement_service_uuid,
            old_options.fast_advertisement_service_uuid);
  UpdateDiscoveryOptions(client_.get(), &pcp_handler, new_options,
                         {Status::kBleError});
  EXPECT_TRUE(client_->IsDiscovering());
  current_client_opts = client_->GetDiscoveryOptions();
  // check new option parameters
  EXPECT_EQ(current_client_opts.auto_upgrade_bandwidth,
            old_options.auto_upgrade_bandwidth);
  EXPECT_EQ(current_client_opts.enforce_topology_constraints,
            old_options.enforce_topology_constraints);
  EXPECT_EQ(current_client_opts.low_power, old_options.low_power);
  EXPECT_EQ(current_client_opts.is_out_of_band_connection,
            old_options.is_out_of_band_connection);
  EXPECT_EQ(current_client_opts.fast_advertisement_service_uuid,
            old_options.fast_advertisement_service_uuid);
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, TestForceUpdateEndpointIdAdvertisingOption) {
  env_.Start();
  AdvertisingOptions use_old_endpoint_id_options{
      .auto_upgrade_bandwidth = true,
      .enforce_topology_constraints = true,
      .low_power = true,
      .enable_bluetooth_listening = false,
      .force_new_endpoint_id = false,
  };
  AdvertisingOptions use_new_endpoint_id_options{
      .auto_upgrade_bandwidth = true,
      .enforce_topology_constraints = true,
      .low_power = true,
      .enable_bluetooth_listening = false,
      .force_new_endpoint_id = true,
  };
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  std::string old_endpoint_id = client_->GetLocalEndpointId();
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  StartAdvertisingWithOptions(client_.get(), &pcp_handler,
                              use_old_endpoint_id_options);
  EXPECT_TRUE(client_->IsAdvertising());
  EXPECT_EQ(client_->GetLocalEndpointId(), old_endpoint_id);

  pcp_handler.StopAdvertising(client_.get());
  EXPECT_FALSE(client_->IsAdvertising());

  StartAdvertisingWithOptions(client_.get(), &pcp_handler,
                              use_new_endpoint_id_options);
  EXPECT_TRUE(client_->IsAdvertising());
  EXPECT_NE(client_->GetLocalEndpointId(), old_endpoint_id);
  env_.Stop();
}

TEST_P(BasePcpHandlerTest,
       FillConnectionInfo_kEnableDynamicRoleSwitch_Enabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);

  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  ConnectionRequestInfo request_info = {
      .endpoint_info = ByteArray("EndpointInfo"),
  };
  ConnectionOptions connection_options = {};

  // Call FillConnectionInfo with dynamic role switch enabled
  ConnectionInfo connection_info = pcp_handler.FillConnectionInfo(
      client_.get(), request_info, connection_options);

  // Verify that medium_role is set (populated) in connection_info!
  EXPECT_TRUE(connection_info.medium_role.has_value());

  bwu.Shutdown();
}

std::string CreateConnectionRequestFrame(absl::string_view endpoint_id,
                                         std::int32_t nonce) {
  location::nearby::connections::OfflineFrame frame;
  frame.set_version(location::nearby::connections::OfflineFrame::V1);
  auto& v1_frame = *frame.mutable_v1();
  v1_frame.set_type(
      location::nearby::connections::V1Frame::CONNECTION_REQUEST);
  auto& connection_request = *v1_frame.mutable_connection_request();
  connection_request.set_endpoint_id(endpoint_id);
  connection_request.set_endpoint_name("remote_endpoint_name");
  connection_request.set_nonce(nonce);
  return frame.SerializeAsString();
}

TEST_F(BasePcpHandlerTest,
       BreakTieWithSameNonceAfterChannelMovedClosesBoth) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));

  constexpr absl::string_view kEndpointId = "ABCD";
  constexpr std::int32_t kSameNonce = 12345;

  auto channel_pair_1 =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel_1 =
      std::move(channel_pair_1.first);
  auto& server_channel_1 = channel_pair_1.second;
  MockEndpointChannel* server_channel_1_ptr = server_channel_1.get();

  absl::Notification initiated_notification;
  EXPECT_CALL(mock_connection_listener_.initiated_cb,
              Call(std::string(kEndpointId), _))
      .WillOnce([&](const std::string&, const ConnectionResponseInfo&) {
        initiated_notification.Notify();
      });

  client_channel_1->Write(
      CreateConnectionRequestFrame(kEndpointId, kSameNonce));

  EncryptionRunner remote_crypto_1;
  remote_crypto_1.StartClient(/*client_id=*/1, std::string(kEndpointId),
                              client_channel_1, {});

  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel_1), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());
  ASSERT_TRUE(
      initiated_notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Send incoming Connection #2 with the same endpoint_id and same nonce
  // after Connection #1's channel has been moved to EndpointManager.
  auto channel_pair_2 =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel_2 =
      std::move(channel_pair_2.first);
  auto& server_channel_2 = channel_pair_2.second;

  client_channel_2->Write(
      CreateConnectionRequestFrame(kEndpointId, kSameNonce));

  EXPECT_CALL(*server_channel_1_ptr, CloseImpl());
  EXPECT_CALL(*server_channel_2, CloseImpl());
  EXPECT_CALL(mock_connection_listener_.rejected_cb,
              Call(std::string(kEndpointId), Status{Status::kError}));

  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel_2), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  client_channel_1->Close();
  client_channel_2->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       BreakTieWithHigherNonceAbortsPreviousPendingConnection) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));

  constexpr absl::string_view kEndpointId = "ABCD";
  constexpr std::int32_t kLowerNonce = 100;
  constexpr std::int32_t kHigherNonce = 200;

  auto channel_pair_1 =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel_1 =
      std::move(channel_pair_1.first);
  auto& server_channel_1 = channel_pair_1.second;
  MockEndpointChannel* server_channel_1_ptr = server_channel_1.get();

  absl::Notification initiated_notification_1;
  EXPECT_CALL(mock_connection_listener_.initiated_cb,
              Call(std::string(kEndpointId), _))
      .WillOnce([&](const std::string&, const ConnectionResponseInfo&) {
        initiated_notification_1.Notify();
      })
      .WillRepeatedly(Return());

  client_channel_1->Write(
      CreateConnectionRequestFrame(kEndpointId, kLowerNonce));

  EncryptionRunner remote_crypto_1;
  remote_crypto_1.StartClient(/*client_id=*/1, std::string(kEndpointId),
                              client_channel_1, {});

  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel_1), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());
  ASSERT_TRUE(initiated_notification_1.WaitForNotificationWithTimeout(
      absl::Seconds(5)));

  // ProcessTieBreakLoss() synchronously calls ProcessPreConnectionResultFailure
  // which invokes rejected_cb for the superseded post-encryption pending
  // connection (where pending_connection_info.channel is nullptr).
  EXPECT_CALL(*server_channel_1_ptr, CloseImpl());
  absl::Notification rejected_notification;
  EXPECT_CALL(mock_connection_listener_.rejected_cb,
              Call(std::string(kEndpointId), Status{Status::kError}))
      .WillOnce([&](const std::string&, const Status&) {
        rejected_notification.Notify();
      });

  auto channel_pair_2 =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel_2 =
      std::move(channel_pair_2.first);
  auto& server_channel_2 = channel_pair_2.second;

  client_channel_2->Write(
      CreateConnectionRequestFrame(kEndpointId, kHigherNonce));

  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel_2), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());
  EXPECT_TRUE(
      rejected_notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  client_channel_1->Close();
  client_channel_2->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       BreakTieWithLowerIncomingNonceAfterChannelMovedKeepsExistingConnection) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));

  constexpr absl::string_view kEndpointId = "ABCD";
  constexpr std::int32_t kHigherNonce = 200;
  constexpr std::int32_t kLowerNonce = 100;

  auto channel_pair_1 =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel_1 =
      std::move(channel_pair_1.first);
  auto& server_channel_1 = channel_pair_1.second;

  absl::Notification initiated_notification;
  EXPECT_CALL(mock_connection_listener_.initiated_cb,
              Call(std::string(kEndpointId), _))
      .WillOnce([&](const std::string&, const ConnectionResponseInfo&) {
        initiated_notification.Notify();
      });

  client_channel_1->Write(
      CreateConnectionRequestFrame(kEndpointId, kHigherNonce));

  EncryptionRunner remote_crypto_1;
  remote_crypto_1.StartClient(/*client_id=*/1, std::string(kEndpointId),
                              client_channel_1, {});

  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel_1), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());
  ASSERT_TRUE(
      initiated_notification.WaitForNotificationWithTimeout(absl::Seconds(5)));

  auto channel_pair_2 =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel_2 =
      std::move(channel_pair_2.first);
  auto& server_channel_2 = channel_pair_2.second;

  client_channel_2->Write(
      CreateConnectionRequestFrame(kEndpointId, kLowerNonce));

  EXPECT_CALL(*server_channel_2, CloseImpl());
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(0);

  EXPECT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel_2), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  EXPECT_EQ(
      pcp_handler.AcceptConnection(client_.get(), std::string(kEndpointId), {}),
      Status{Status::kSuccess});

  client_channel_1->Close();
  client_channel_2->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

// Verifies that FillConnectionInfo populates Wi-Fi Aware publisher and
// subscriber support in the connection's MediumRole when dynamic role switching
// and Wi-Fi Aware are enabled.
TEST_F(BasePcpHandlerTest,
       FillConnectionInfoPopulatesWifiAwareMediumRoleWhenAvailable) {
  env_.Stop();
  env_.Start({.wifi_aware_enabled = true});
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);
  client_->SetLocalOsType(location::nearby::connections::OsInfo::ANDROID);

  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  ConnectionRequestInfo request_info = {
      .endpoint_info = ByteArray("EndpointInfo"),
  };
  ConnectionOptions connection_options = {};

  ConnectionInfo connection_info = pcp_handler.FillConnectionInfo(
      client_.get(), request_info, connection_options);

  ASSERT_TRUE(connection_info.medium_role.has_value());
  EXPECT_TRUE(connection_info.medium_role->support_wifi_aware_publisher());
  EXPECT_TRUE(connection_info.medium_role->support_wifi_aware_subscriber());

  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
}

// Verifies that FillConnectionInfo disables Wi-Fi Aware publisher and
// subscriber support in the connection's MediumRole when the Wi-Fi Aware medium
// is unavailable in MediumEnvironment, even if the feature flags are enabled.
TEST_F(BasePcpHandlerTest,
       FillConnectionInfoSetsWifiAwareRolesDisabledWhenMediumUnavailable) {
  env_.Stop();
  env_.Start({.wifi_aware_enabled = false});
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch,
      true);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware,
      true);
  client_->SetLocalOsType(location::nearby::connections::OsInfo::ANDROID);

  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  ConnectionRequestInfo request_info = {
      .endpoint_info = ByteArray("EndpointInfo"),
  };
  ConnectionOptions connection_options = {};

  ConnectionInfo connection_info = pcp_handler.FillConnectionInfo(
      client_.get(), request_info, connection_options);

  ASSERT_TRUE(connection_info.medium_role.has_value());
  EXPECT_FALSE(connection_info.medium_role->support_wifi_aware_publisher());
  EXPECT_FALSE(connection_info.medium_role->support_wifi_aware_subscriber());

  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
}

// Raw UKEY2 authentication token with a known Android connection token.
// Covers 0x00, 0x7f (127), 0x80 (-128) and 0xff (-1) so that the signed-byte
// formatting of Java's Arrays.toString(byte[]) is exercised.
constexpr char kRawAuthToken[] =
    "\x00\x01\x7f\x80\x81\xfe\xff\x10\x20\x30\x40\x50\x60\x70\x90\xa0"
    "\xb0\xc0\xd0\xe0\xf0\x11\x22\x33\x44\x55\x66\x77\x88\x99\xaa\xbb";

// Pins ComputeAndroidConnectionToken() (used to check the token produced by
// RequestConnection() above) to the value Android's
// PcpManager#getHashedConnectionToken() derives from the same raw token: the
// first 8 characters of the URL-safe Base64 SHA-256 hash of
// "[0, 1, 127, -128, -127, -2, -1, 16, 32, ..., -86, -69]".
TEST(BasePcpHandlerConnectionTokenTest, ComputeTokenMatchesAndroid) {
  EXPECT_EQ(ComputeAndroidConnectionToken(
                ByteArray(kRawAuthToken, sizeof(kRawAuthToken) - 1)),
            "4Ys-bOWN");
}

// Verifies that an empty raw token is formatted as "[]", like Java's
// Arrays.toString(new byte[0]).
TEST(BasePcpHandlerConnectionTokenTest,
     ComputeTokenMatchesAndroidForEmptyToken) {
  EXPECT_EQ(ComputeAndroidConnectionToken(ByteArray()), "T1PNoYwr");
}

TEST_F(BasePcpHandlerTest,
       RequestConnectionLogsOperationResultCodeWhenChannelIsNull) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kPreserveNullChannelAttemptResultCode,
      true);
  constexpr OperationResultCode kExpectedResultCode =
      OperationResultCode::CONNECTIVITY_BT_CLIENT_SOCKET_CREATION_FAILURE;
  absl::Notification attempt_logged;
  EXPECT_CALL(
      *mock_analytics_recorder_ptr_,
      OnOutgoingConnectionAttempt(
          std::string(kTestEndpointId),
          location::nearby::proto::connections::INITIAL, Medium::UNKNOWN_MEDIUM,
          _, _, _,
          Pointee(Field(&ConnectionAttemptMetadataParams::operation_result_code,
                        kExpectedResultCode))))
      .WillOnce([&attempt_logged] { attempt_logged.Notify(); });

  RequestConnectionWithNullChannel(kExpectedResultCode);
  ASSERT_TRUE(attempt_logged.WaitForNotificationWithTimeout(absl::Seconds(5)));
}

TEST_F(BasePcpHandlerTest,
       RequestConnectionOmitsNullChannelMetadataWhenFlagDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kPreserveNullChannelAttemptResultCode,
      false);
  absl::Notification attempt_logged;
  EXPECT_CALL(
      *mock_analytics_recorder_ptr_,
      OnOutgoingConnectionAttempt(std::string(kTestEndpointId),
                                  location::nearby::proto::connections::INITIAL,
                                  Medium::UNKNOWN_MEDIUM, _, _, _, IsNull()))
      .WillOnce([&attempt_logged] { attempt_logged.Notify(); });

  RequestConnectionWithNullChannel(
      OperationResultCode::CONNECTIVITY_BT_CLIENT_SOCKET_CREATION_FAILURE);
  ASSERT_TRUE(attempt_logged.WaitForNotificationWithTimeout(absl::Seconds(5)));
}

TEST_F(
    BasePcpHandlerTest,
    CancelPendingConnectionsClosesChannelAndPreventsUafAfterClientDestroyed) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));

  constexpr absl::string_view kEndpointId = "ABCD";
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel =
      std::move(channel_pair.first);
  auto& server_channel = channel_pair.second;
  MockEndpointChannel* server_channel_ptr = server_channel.get();

  client_channel->Write(CreateConnectionRequestFrame(kEndpointId, /*nonce=*/1));

  EXPECT_CALL(*server_channel_ptr, CloseImpl());
  EXPECT_CALL(mock_connection_listener_.initiated_cb, Call).Times(0);

  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  pcp_handler.CancelPendingConnections(client_.get());
  em.UnregisterEndpointsForClient(client_.get());
  client_.reset();

  client_channel->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       ShutdownClosesPendingConnectionsBeforeEncryptionRunnerShutdown) {
  env_.Start();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));

  constexpr absl::string_view kEndpointId = "ABCD";
  auto channel_pair =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> client_channel =
      std::move(channel_pair.first);
  auto& server_channel = channel_pair.second;
  MockEndpointChannel* server_channel_ptr = server_channel.get();

  client_channel->Write(CreateConnectionRequestFrame(kEndpointId, /*nonce=*/1));

  EXPECT_CALL(*server_channel_ptr, CloseImpl());
  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(
                      client_.get(), ByteArray("remote_endpoint_name"),
                      std::move(server_channel), Medium::BLUETOOTH,
                      NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  pcp_handler.Shutdown();
  client_channel->Close();
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       StopDiscoveryCancelsEndpointLostByMediumAlarmsAndPreventsUaf) {
  env_.Start({.use_simulated_clock = true});
  std::string service_id{"service"};
  std::string endpoint_id{"ABCD"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{.bluetooth = true};
  StartDiscovery(client_.get(), &pcp_handler, allowed);

  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call).Times(1);
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call).Times(0);
  pcp_handler.OnEndpointFound(
      client_.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {
              endpoint_id,
              /*endpoint_info=*/ByteArray{"ABCD"},
              service_id,
              Medium::BLUETOOTH,
              WebRtcState::kUndefined,
          },
          MockContext{nullptr},
      }));

  pcp_handler.StartEndpointLostByMediumAlarms(client_.get(), Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_.get())).Times(1);
  pcp_handler.StopDiscovery(client_.get());
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);
  client_.reset();

  env_.FastForward(absl::Seconds(11));
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       CancelPendingConnectionsCancelsRejectedConnectionDelayedCloseAlarm) {
  env_.Start({.use_simulated_clock = true});
  std::string endpoint_id{"1234"};
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{.bluetooth = true};
  StartDiscovery(client_.get(), &pcp_handler, allowed);
  auto channel_pair = SetupConnection(Medium::BLUETOOTH);
  MockEndpointChannel* channel_a_ptr = channel_pair.first.get();
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(1);
  EXPECT_CALL(*channel_a_ptr, CloseImpl()).Times(1);
  RequestConnection(endpoint_id, std::move(channel_pair.first), channel_b,
                    client_.get(), &pcp_handler, Medium::BLUETOOTH);

  EXPECT_EQ(pcp_handler.RejectConnection(client_.get(), endpoint_id),
            Status{Status::kSuccess});
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);
  // RejectConnection removed the endpoint from ClientProxy::connections_ while
  // scheduling a delayed close alarm in pending_alarms_ and leaving the
  // EndpointManager workers active. CancelPendingConnections must cancel the
  // alarm and unregister the endpoint before ClientProxy is destroyed.
  pcp_handler.CancelPendingConnections(client_.get());
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 0);
  em.UnregisterEndpointsForClient(client_.get());
  client_.reset();

  env_.FastForward(absl::Seconds(5));
  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, DelayedCloseRejectedConnectionCleansUpPendingAlarm) {
  env_.Start({.use_simulated_clock = true});
  std::string endpoint_id{"1234"};
  absl::Notification channel_closed;
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);
  BooleanMediumSelector allowed{.bluetooth = true};
  StartDiscovery(client_.get(), &pcp_handler, allowed);
  auto channel_pair = SetupConnection(Medium::BLUETOOTH);
  MockEndpointChannel* channel_a_ptr = channel_pair.first.get();
  std::shared_ptr<MockEndpointChannel> channel_b =
      std::move(channel_pair.second);
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(1);
  EXPECT_CALL(*channel_a_ptr, CloseImpl()).WillOnce([&channel_closed]() {
    channel_closed.Notify();
  });
  RequestConnection(endpoint_id, std::move(channel_pair.first), channel_b,
                    client_.get(), &pcp_handler, Medium::BLUETOOTH);

  EXPECT_EQ(pcp_handler.RejectConnection(client_.get(), endpoint_id),
            Status{Status::kSuccess});
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);

  // Let the 2-second delayed close alarm fire normally and verify it erases
  // the entry from pending_alarms_ so a later CancelPendingConnections() does
  // not see a stale entry.
  env_.FastForward(absl::Seconds(3));
  ASSERT_TRUE(channel_closed.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 0);

  // Flush EndpointManager's serial executor so the in-flight DiscardEndpoint
  // task completes before destroying client_.
  pcp_handler.CancelPendingConnections(client_.get());
  em.UnregisterEndpointsForClient(client_.get());
  client_.reset();

  channel_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, CancelPendingConnectionsIsolatesOtherClients) {
  env_.Start({.use_simulated_clock = true});
  std::atomic<bool> server_pending_a_closed{false};
  std::atomic<bool> channel_rejected_a_closed{false};
  std::atomic<bool> server_pending_b_closed{false};
  absl::Notification channel_rejected_b_closed;
  absl::Notification endpoint_b_lost;
  ClientProxy* client_a = client_.get();
  auto client_b = std::make_unique<ClientProxy>();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  // Use BLUETOOTH for advertising/discovery so RequestConnection only registers
  // A222/B222 on BLUETOOTH, leaving BLE and WIFI_LAN exclusively for the
  // per-client endpoint_lost_by_medium_alarms_ below.
  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_a, &pcp_handler, allowed);
  StartAdvertising(client_b.get(), &pcp_handler, allowed);
  StartDiscovery(client_a, &pcp_handler, allowed);
  StartDiscovery(client_b.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));

  // 1. Pre-initiation pending connections for both clients.
  auto pending_pair_a =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> peer_pending_a =
      std::move(pending_pair_a.first);
  EXPECT_CALL(*pending_pair_a.second, CloseImpl())
      .WillOnce([&server_pending_a_closed]() {
        server_pending_a_closed.store(true, std::memory_order_release);
      });
  peer_pending_a->Write(CreateConnectionRequestFrame("AAAA", /*nonce=*/1));
  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(client_a, ByteArray("remote_a"),
                                        std::move(pending_pair_a.second),
                                        Medium::BLUETOOTH,
                                        NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  auto pending_pair_b =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> peer_pending_b =
      std::move(pending_pair_b.first);
  EXPECT_CALL(*pending_pair_b.second, CloseImpl())
      .WillOnce([&server_pending_b_closed]() {
        server_pending_b_closed.store(true, std::memory_order_release);
      });
  peer_pending_b->Write(CreateConnectionRequestFrame("BBBB", /*nonce=*/2));
  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(client_b.get(), ByteArray("remote_b"),
                                        std::move(pending_pair_b.second),
                                        Medium::BLUETOOTH,
                                        NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  // 2. Delayed-close pending_alarms_ for both clients.
  auto rejected_pair_a = SetupConnection(Medium::BLUETOOTH);
  std::shared_ptr<MockEndpointChannel> peer_rejected_a =
      std::move(rejected_pair_a.second);
  auto rejected_pair_b = SetupConnection(Medium::BLUETOOTH);
  std::shared_ptr<MockEndpointChannel> peer_rejected_b =
      std::move(rejected_pair_b.second);

  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(2);
  EXPECT_CALL(*rejected_pair_a.first, CloseImpl())
      .WillOnce([&channel_rejected_a_closed]() {
        channel_rejected_a_closed.store(true, std::memory_order_release);
      });
  EXPECT_CALL(*rejected_pair_b.first, CloseImpl())
      .WillOnce([&channel_rejected_b_closed]() {
        channel_rejected_b_closed.Notify();
      });

  RequestConnection("A222", std::move(rejected_pair_a.first), peer_rejected_a,
                    client_a, &pcp_handler, Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.RejectConnection(client_a, "A222"),
            Status{Status::kSuccess});

  RequestConnection("B222", std::move(rejected_pair_b.first), peer_rejected_b,
                    client_b.get(), &pcp_handler, Medium::BLUETOOTH);
  EXPECT_EQ(pcp_handler.RejectConnection(client_b.get(), "B222"),
            Status{Status::kSuccess});
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 2);

  // 3. endpoint_lost_by_medium_alarms_ for both clients on distinct mediums.
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call).Times(2);
  pcp_handler.OnEndpointFound(
      client_a, std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
                    {"A333", ByteArray{"A333"}, "service", Medium::BLE,
                     WebRtcState::kUndefined},
                    MockContext{nullptr},
                }));
  pcp_handler.OnEndpointFound(
      client_b.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {"B333", ByteArray{"B333"}, "service", Medium::WIFI_LAN,
           WebRtcState::kUndefined},
          MockContext{nullptr},
      }));
  pcp_handler.StartEndpointLostByMediumAlarms(client_a, Medium::BLE);
  pcp_handler.StartEndpointLostByMediumAlarms(client_b.get(), Medium::WIFI_LAN);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 2);

  // Cancel client_a only and free it. client_b's pending connection,
  // delayed-close alarm, and endpoint-lost alarm must remain intact.
  pcp_handler.CancelPendingConnections(client_a);
  em.UnregisterEndpointsForClient(client_a);
  client_.reset();

  EXPECT_TRUE(server_pending_a_closed.load(std::memory_order_acquire));
  EXPECT_TRUE(channel_rejected_a_closed.load(std::memory_order_acquire));
  EXPECT_FALSE(server_pending_b_closed.load(std::memory_order_acquire));
  EXPECT_FALSE(channel_rejected_b_closed.HasBeenNotified());
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  // Advancing simulated clock fires only client_b's alarms without touching the
  // destroyed client_a.
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call("B333"))
      .WillOnce([&endpoint_b_lost]() { endpoint_b_lost.Notify(); });
  env_.FastForward(absl::Seconds(11));
  ASSERT_TRUE(channel_rejected_b_closed.WaitForNotificationWithTimeout(
      absl::Seconds(5)));
  ASSERT_TRUE(endpoint_b_lost.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 0);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);

  pcp_handler.CancelPendingConnections(client_b.get());
  EXPECT_TRUE(server_pending_b_closed.load(std::memory_order_acquire));
  em.UnregisterEndpointsForClient(client_b.get());
  client_b.reset();

  peer_pending_a->Close();
  peer_pending_b->Close();
  peer_rejected_a->Close();
  peer_rejected_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       ReplacingAlarmsCancelsPreviousClientTimersAndFiresReplacements) {
  env_.Start({.use_simulated_clock = true});
  absl::Notification channel_b_closed;
  absl::Notification endpoint_b_lost;
  ClientProxy* client_a = client_.get();
  auto client_b = std::make_unique<ClientProxy>();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartDiscovery(client_a, &pcp_handler, allowed);
  StartDiscovery(client_b.get(), &pcp_handler, allowed);

  // Register an endpoint for client_b on "1234" so a replacement delayed-close
  // timer can close it when fired.
  auto channel_pair = SetupConnection(Medium::BLUETOOTH);
  std::shared_ptr<MockEndpointChannel> peer_channel =
      std::move(channel_pair.second);
  EXPECT_CALL(*channel_pair.first, CloseImpl()).WillOnce([&channel_b_closed]() {
    channel_b_closed.Notify();
  });
  RequestConnection("1234", std::move(channel_pair.first), peer_channel,
                    client_b.get(), &pcp_handler, Medium::BLUETOOTH);

  // Inject a BLE endpoint "ABCD" for endpoint-lost timer testing.
  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call).Times(1);
  pcp_handler.OnEndpointFound(
      client_b.get(),
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {"ABCD", ByteArray{"ABCD"}, "service", Medium::BLE,
           WebRtcState::kUndefined},
          MockContext{nullptr},
      }));

  // Arm both timers for client_a at t=0.
  pcp_handler.StartEndpointLostByMediumAlarms(client_a, Medium::BLE);
  pcp_handler.ScheduleDelayedCloseAlarm(client_a, "1234");
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);

  // Advance to t=1s, then arm client_b's timers for the same endpoint/medium.
  // `endpoint_lost_by_medium_alarms_` is keyed per (client_id, medium,
  // endpoint_id) so both clients coexist (count = 2), while `pending_alarms_`
  // is keyed by endpoint_id so client_b replaces client_a's entry (count = 1).
  env_.FastForward(absl::Seconds(1));
  pcp_handler.StartEndpointLostByMediumAlarms(client_b.get(), Medium::BLE);
  pcp_handler.ScheduleDelayedCloseAlarm(client_b.get(), "1234");
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 2);
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);

  // Cancel client_a's alarms and free client_a while keeping client_b's intact.
  pcp_handler.CancelPendingConnections(client_a);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);
  client_.reset();

  // At t=2s, client_a's cancelled delayed-close timer must not touch freed
  // client_a or erase/fire client_b's replacement timer. Also replace
  // client_b's own endpoint-lost timer so it now expires at t=12s instead of
  // t=11s.
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call("1234", _)).Times(1);
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call("ABCD"))
      .WillOnce([&endpoint_b_lost]() { endpoint_b_lost.Notify(); });
  env_.FastForward(absl::Seconds(1));
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);
  EXPECT_FALSE(channel_b_closed.HasBeenNotified());
  pcp_handler.StartEndpointLostByMediumAlarms(client_b.get(), Medium::BLE);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  // At t=3s, client_b's replacement delayed-close timer fires cleanly.
  env_.FastForward(absl::Seconds(1));
  ASSERT_TRUE(
      channel_b_closed.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 0);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  // At t=10s (client_a's cancelled timer) and t=11s (client_b's replaced first
  // timer), neither expired timer fires or touches freed client_a.
  env_.FastForward(absl::Seconds(8));
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  EXPECT_FALSE(endpoint_b_lost.HasBeenNotified());

  // At t=12s, client_b's replacement endpoint-lost timer fires cleanly.
  env_.FastForward(absl::Seconds(1));
  ASSERT_TRUE(endpoint_b_lost.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);

  pcp_handler.CancelPendingConnections(client_b.get());
  em.UnregisterEndpointsForClient(client_b.get());
  client_b.reset();

  peer_channel->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, CancelPendingConnectionsDoesNotHangAfterShutdown) {
  env_.Start({.use_simulated_clock = true});
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  pcp_handler.Shutdown();
  pcp_handler.CancelPendingConnections(client_.get());

  // Also cover the concurrent Shutdown() race where serial_executor_ is
  // already shut down before closed_ is observed by RunOnPcpHandlerThread().
  MockPcpHandler racing_handler(&m, &em, &ecm, &bwu);
  racing_handler.ShutdownSerialExecutor();
  racing_handler.CancelPendingConnections(client_.get());

  racing_handler.Shutdown();
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, PendingAlarmsMatchByClientIdNotPointerAddress) {
  env_.Start({.use_simulated_clock = true});
  std::optional<ClientProxy> client_slot;
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  ClientProxy* client_a = &client_slot.emplace();
  const std::uintptr_t client_a_addr =
      reinterpret_cast<std::uintptr_t>(client_a);
  const std::int64_t client_a_id = client_a->GetClientId();
  StartDiscovery(client_a, &pcp_handler, allowed);

  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call).Times(1);
  pcp_handler.OnEndpointFound(
      client_a,
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {"ABCD", ByteArray{"ABCD"}, "service", Medium::BLE,
           WebRtcState::kUndefined},
          MockContext{nullptr},
      }));
  pcp_handler.StartEndpointLostByMediumAlarms(client_a, Medium::BLE);
  pcp_handler.ScheduleDelayedCloseAlarm(client_a, "1234");
  ASSERT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);
  ASSERT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);

  // Destroy client_a and construct a new ClientProxy at the exact same address.
  // Because simulated time does not advance, client_a's timers do not fire.
  client_slot.reset();
  ClientProxy* client_b = &client_slot.emplace();
  ASSERT_EQ(reinterpret_cast<std::uintptr_t>(client_b), client_a_addr);
  ASSERT_NE(client_b->GetClientId(), client_a_id);

  // Neither StopEndpointLostByMediumAlarm, StopDiscovery, nor
  // CancelPendingConnections for client_b should match client_a's alarms solely
  // because the pointer address was reused.
  pcp_handler.StopEndpointLostByMediumAlarm(client_b->GetClientId(), "ABCD",
                                            Medium::BLE);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  StartDiscovery(client_b, &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, StopDiscoveryImpl(client_b)).Times(1);
  pcp_handler.StopDiscovery(client_b);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  pcp_handler.CancelPendingConnections(client_b);
  EXPECT_EQ(pcp_handler.GetPendingAlarmsCountForTesting(), 1);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  pcp_handler.Shutdown();
  client_slot.reset();
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest,
       StopEndpointLostByMediumAlarmOnlyStopsMatchingClient) {
  env_.Start({.use_simulated_clock = true});
  absl::Notification endpoint_a_lost;
  ClientProxy* client_a = client_.get();
  auto client_b = std::make_unique<ClientProxy>();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartDiscovery(client_a, &pcp_handler, allowed);
  StartDiscovery(client_b.get(), &pcp_handler, allowed);

  EXPECT_CALL(mock_discovery_listener_.endpoint_found_cb, Call).Times(2);
  pcp_handler.OnEndpointFound(
      client_a,
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {"ABCD", ByteArray{"ABCD"}, "service", Medium::BLE,
           WebRtcState::kUndefined},
          MockContext{nullptr},
      }));
  pcp_handler.OnEndpointFound(
      client_a,
      std::make_shared<MockDiscoveredEndpoint>(MockDiscoveredEndpoint{
          {"EFGH", ByteArray{"EFGH"}, "service", Medium::BLE,
           WebRtcState::kUndefined},
          MockContext{nullptr},
      }));

  pcp_handler.StartEndpointLostByMediumAlarms(client_a, Medium::BLE);
  ASSERT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 2);

  // Stopping alarms for client_b must leave client_a's alarms untouched.
  pcp_handler.StopEndpointLostByMediumAlarm(client_b->GetClientId(), "ABCD",
                                            Medium::BLE);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 2);

  // Stopping an alarm for client_a cancels only that endpoint's alarm.
  pcp_handler.StopEndpointLostByMediumAlarm(client_a->GetClientId(), "EFGH",
                                            Medium::BLE);
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 1);

  // Advancing simulated clock fires only client_a's unstopped "ABCD" alarm.
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call("ABCD"))
      .WillOnce([&endpoint_a_lost]() { endpoint_a_lost.Notify(); });
  EXPECT_CALL(mock_discovery_listener_.endpoint_lost_cb, Call("EFGH")).Times(0);
  env_.FastForward(absl::Seconds(11));
  ASSERT_TRUE(endpoint_a_lost.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_EQ(pcp_handler.GetEndpointLostByMediumAlarmsCount(), 0);

  pcp_handler.Shutdown();
  client_b.reset();
  bwu.Shutdown();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, HasPendingConnectionsScopedToClient) {
  env_.Start();
  ClientProxy* client_a = client_.get();
  auto client_b = std::make_unique<ClientProxy>();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  BooleanMediumSelector allowed{.bluetooth = true};
  StartDiscovery(client_a, &pcp_handler, allowed);
  StartAdvertising(client_b.get(), &pcp_handler, allowed);
  EXPECT_CALL(pcp_handler, CanReceiveIncomingConnection)
      .WillRepeatedly(Return(true));
  EXPECT_CALL(mock_connection_listener_.rejected_cb, Call).Times(AtLeast(0));

  // Pending outgoing connection for client_a only.
  auto outgoing_pair_a = SetupConnection(Medium::BLUETOOTH);
  std::shared_ptr<MockEndpointChannel> peer_outgoing_a =
      std::move(outgoing_pair_a.second);
  EXPECT_CALL(*outgoing_pair_a.first, CloseImpl()).Times(AtLeast(0));
  EXPECT_CALL(*peer_outgoing_a, CloseImpl()).Times(AtLeast(0));
  RequestConnection("A111", std::move(outgoing_pair_a.first), peer_outgoing_a,
                    client_a, &pcp_handler, Medium::BLUETOOTH);

  EXPECT_TRUE(pcp_handler.HasOutgoingConnectionsForTest(client_a));
  EXPECT_FALSE(pcp_handler.HasIncomingConnectionsForTest(client_a));
  EXPECT_FALSE(pcp_handler.HasOutgoingConnectionsForTest(client_b.get()));
  EXPECT_FALSE(pcp_handler.HasIncomingConnectionsForTest(client_b.get()));

  // Pending incoming connection for client_b only.
  auto incoming_pair_b =
      SetupConnection(Medium::BLUETOOTH, /*drop_first_write=*/false);
  std::shared_ptr<MockEndpointChannel> peer_incoming_b =
      std::move(incoming_pair_b.first);
  EXPECT_CALL(*incoming_pair_b.second, CloseImpl()).Times(AtLeast(0));
  EXPECT_CALL(*peer_incoming_b, CloseImpl()).Times(AtLeast(0));
  peer_incoming_b->Write(CreateConnectionRequestFrame("B111", /*nonce=*/1));
  ASSERT_TRUE(pcp_handler
                  .OnIncomingConnection(client_b.get(), ByteArray("remote_b"),
                                        std::move(incoming_pair_b.second),
                                        Medium::BLUETOOTH,
                                        NearbyDevice::Type::kConnectionsDevice)
                  .Ok());

  EXPECT_TRUE(pcp_handler.HasOutgoingConnectionsForTest(client_a));
  EXPECT_FALSE(pcp_handler.HasIncomingConnectionsForTest(client_a));
  EXPECT_FALSE(pcp_handler.HasOutgoingConnectionsForTest(client_b.get()));
  EXPECT_TRUE(pcp_handler.HasIncomingConnectionsForTest(client_b.get()));

  // Cancelling client_a clears only client_a's pending outgoing connection.
  pcp_handler.CancelPendingConnections(client_a);
  EXPECT_FALSE(pcp_handler.HasOutgoingConnectionsForTest(client_a));
  EXPECT_FALSE(pcp_handler.HasIncomingConnectionsForTest(client_a));
  EXPECT_FALSE(pcp_handler.HasOutgoingConnectionsForTest(client_b.get()));
  EXPECT_TRUE(pcp_handler.HasIncomingConnectionsForTest(client_b.get()));

  pcp_handler.CancelPendingConnections(client_b.get());
  em.UnregisterEndpointsForClient(client_b.get());
  client_b.reset();

  peer_outgoing_a->Close();
  peer_incoming_b->Close();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

TEST_F(BasePcpHandlerTest, ActiveIncomingClientsTrackedAcrossLifecycle) {
  env_.Start();
  ClientProxy* client_a = client_.get();
  auto client_b = std::make_unique<ClientProxy>();
  Mediums m;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(m, em, ecm, {}, {});
  MockPcpHandler pcp_handler(&m, &em, &ecm, &bwu);

  const std::int64_t client_a_id = client_a->GetClientId();
  const std::int64_t client_b_id = client_b->GetClientId();

  EXPECT_FALSE(pcp_handler.IsAcceptingIncomingConnections(client_a_id));
  EXPECT_FALSE(pcp_handler.IsAcceptingIncomingConnections(client_b_id));

  BooleanMediumSelector allowed{.bluetooth = true};
  StartAdvertising(client_a, &pcp_handler, allowed);
  StartAdvertising(client_b.get(), &pcp_handler, allowed);
  EXPECT_TRUE(pcp_handler.IsAcceptingIncomingConnections(client_a_id));
  EXPECT_TRUE(pcp_handler.IsAcceptingIncomingConnections(client_b_id));

  // Stopping advertising for client_a clears only client_a.
  EXPECT_CALL(pcp_handler, StopAdvertisingImpl(client_a))
      .WillOnce(Return(Status{Status::kSuccess}));
  pcp_handler.StopAdvertising(client_a);
  EXPECT_FALSE(pcp_handler.IsAcceptingIncomingConnections(client_a_id));
  EXPECT_TRUE(pcp_handler.IsAcceptingIncomingConnections(client_b_id));

  // V3 listening tracks client_a independently and clears on stop.
  v3::ConnectionListeningOptions listening_options{
      .strategy = Strategy::kP2pCluster,
      .enable_bluetooth_listening = true,
  };
  EXPECT_CALL(pcp_handler, StartListeningForIncomingConnectionsImpl)
      .WillOnce(Return(
          MockPcpHandler::StartOperationResult{.status = {Status::kSuccess}}));
  ASSERT_TRUE(pcp_handler
                  .StartListeningForIncomingConnections(
                      client_a, "service", listening_options, {})
                  .first.Ok());
  EXPECT_TRUE(pcp_handler.IsAcceptingIncomingConnections(client_a_id));

  EXPECT_CALL(pcp_handler, StopListeningForIncomingConnectionsImpl(client_a));
  pcp_handler.StopListeningForIncomingConnections(client_a);
  EXPECT_FALSE(pcp_handler.IsAcceptingIncomingConnections(client_a_id));

  // CancelPendingConnections also clears active incoming state for client_b
  // even if StopAdvertising was not called on this handler.
  pcp_handler.CancelPendingConnections(client_b.get());
  EXPECT_FALSE(pcp_handler.IsAcceptingIncomingConnections(client_b_id));

  client_b.reset();
  bwu.Shutdown();
  pcp_handler.DisconnectFromEndpointManager();
  env_.Stop();
}

}  // namespace
}  // namespace nearby::connections
