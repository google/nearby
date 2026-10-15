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

#include "connections/implementation/offline_service_controller.h"

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mock_device.h"
#include "connections/implementation/offline_simulation_user.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/payload.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "connections/v3/listeners.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/pipe.h"
#include "proto/connections_enums.proto.h"

namespace nearby {
namespace connections {
namespace {

using ::testing::Eq;
constexpr size_t kChunkSize = 64 * 1024;
constexpr std::array<char, 6> kFakeMacAddress = {'a', 'b', 'c', 'd', 'e', 'f'};
constexpr absl::string_view kServiceId = "service-id";
constexpr absl::string_view kDeviceA = "device-a";
constexpr absl::string_view kDeviceB = "device-b";
constexpr absl::string_view kMessage = "message";
constexpr absl::Duration kDefaultTimeout = absl::Milliseconds(1500);
// Use long timeout for operations that must not time out.
constexpr absl::Duration kLongTimeout = absl::Seconds(10);
// Use short timeout for operations that we expect to time out.
constexpr absl::Duration kShortTimeout = absl::Milliseconds(100);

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

class OfflineServiceControllerTest
    : public ::testing::TestWithParam<BooleanMediumSelector> {
 protected:
  void SetUp() override {
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::
            kEnableSafeToDisconnect,
        false);
  }
  bool SetupConnection(OfflineSimulationUser& user_a,
                       OfflineSimulationUser& user_b) {
    user_a.StartAdvertising(std::string(kServiceId), &connect_latch_a_);
    user_b.StartDiscovery(std::string(kServiceId), &discover_latch_);
    EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
    EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
    EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
    EXPECT_FALSE(user_b.GetDiscovered().endpoint_id.empty());
    LOG(INFO) << "EP-B: [discovered] " << user_b.GetDiscovered().endpoint_id;
    user_b.RequestConnection(&connect_latch_b_);
    EXPECT_TRUE(connect_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
    EXPECT_TRUE(connect_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
    EXPECT_FALSE(user_a.GetDiscovered().endpoint_id.empty());
    LOG(INFO) << "EP-A: [discovered] " << user_a.GetDiscovered().endpoint_id;
    LOG(INFO) << "Both users discovered their peers.";
    user_a.AcceptConnection(&accept_latch_a_);
    user_b.AcceptConnection(&accept_latch_b_);
    EXPECT_TRUE(accept_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
    EXPECT_TRUE(accept_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
    LOG(INFO) << "Both users reached connected state.";
    return user_a.IsConnected() && user_b.IsConnected();
  }

  absl::Notification discover_latch_;
  absl::Notification lost_latch_;
  absl::Notification connect_latch_a_;
  absl::Notification connect_latch_b_;
  absl::Notification accept_latch_a_;
  absl::Notification accept_latch_b_;
  absl::Notification payload_latch_;
  MediumEnvironment& env_ = MediumEnvironment::Instance();
};

TEST_P(OfflineServiceControllerTest, CanCreateOne) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanCreateMany) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanStartAdvertising) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_FALSE(user_a.IsAdvertising());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsAdvertising());
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanStartDiscoveryBeforeAdvertising) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_FALSE(user_b.IsDiscovering());
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_b.IsDiscovering());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanStartDiscoveryAfterAdvertising) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_FALSE(user_b.IsDiscovering());
  EXPECT_FALSE(user_b.IsAdvertising());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsAdvertising());
  EXPECT_TRUE(user_b.IsDiscovering());
  EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanStopAdvertising) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_FALSE(user_a.IsAdvertising());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsAdvertising());
  user_a.StopAdvertising();
  EXPECT_FALSE(user_a.IsAdvertising());
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_,
                                    &lost_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_b.IsDiscovering());
  bool discovered =
      discover_latch_.WaitForNotificationWithTimeout(kDefaultTimeout);
  if (discovered) {
    // There are rare cases (1/1000) that advertisement data has been captured
    // by discovery device before advertising is stopped. So we need to check if
    // lost_cb has grabbed the event in the end to prove the advertising service
    // is stopped.
    EXPECT_TRUE(lost_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  }
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanStopDiscovery) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_FALSE(user_b.IsDiscovering());
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_b.IsDiscovering());
  user_b.StopDiscovery();
  EXPECT_FALSE(user_b.IsDiscovering());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_FALSE(discover_latch_.WaitForNotificationWithTimeout(kShortTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanConnect) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_THAT(
      user_a.StartAdvertising(std::string(kServiceId), &connect_latch_a_),
      Eq(Status{Status::kSuccess}));
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_THAT(user_b.RequestConnection(&connect_latch_b_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(connect_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_TRUE(connect_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanConnectV3) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_THAT(
      user_a.StartAdvertising(std::string(kServiceId), &connect_latch_a_),
      Eq(Status{Status::kSuccess}));
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  auto remote_device = MockNearbyDevice();
  ON_CALL(remote_device, GetEndpointId)
      .WillByDefault(testing::Return(user_b.GetDiscovered().endpoint_id));
  EXPECT_THAT(user_b.RequestConnectionV3(&connect_latch_b_, remote_device),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(connect_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_TRUE(connect_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanAcceptConnection) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  EXPECT_THAT(
      user_a.StartAdvertising(std::string(kServiceId), &connect_latch_a_),
      Eq(Status{Status::kSuccess}));
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_THAT(user_b.RequestConnection(&connect_latch_b_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(connect_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_TRUE(connect_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_THAT(user_a.AcceptConnection(&accept_latch_a_),
              Eq(Status{Status::kSuccess}));
  EXPECT_THAT(user_b.AcceptConnection(&accept_latch_b_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(accept_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_TRUE(accept_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_TRUE(user_a.IsConnected());
  EXPECT_TRUE(user_b.IsConnected());
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanRejectConnection) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  absl::Notification reject_latch;
  EXPECT_THAT(
      user_a.StartAdvertising(std::string(kServiceId), &connect_latch_a_),
      Eq(Status{Status::kSuccess}));
  EXPECT_THAT(user_b.StartDiscovery(std::string(kServiceId), &discover_latch_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(discover_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_THAT(user_b.RequestConnection(&connect_latch_b_),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(connect_latch_a_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_TRUE(connect_latch_b_.WaitForNotificationWithTimeout(kLongTimeout));
  user_a.ExpectRejectedConnection(reject_latch);
  EXPECT_THAT(user_b.RejectConnection(nullptr), Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(reject_latch.WaitForNotificationWithTimeout(kLongTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanSendBytePayload) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  user_b.ExpectPayload(payload_latch_);
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  ByteArray message(std::string{kMessage});
  user_a.SendPayload(Payload(message));
  EXPECT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  EXPECT_EQ(user_b.GetPayload().AsBytes(), message);
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanSendStreamPayload) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  user_b.ExpectPayload(payload_latch_);
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  auto [input, tx] = CreatePipe();
  user_a.SendPayload(Payload(std::move(input)));
  tx->Write(kMessage);
  EXPECT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  ASSERT_NE(user_b.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_b.GetPayload().AsStream();
  ASSERT_TRUE(user_b.WaitForProgress(
      [size = kMessage.size()](const PayloadProgressInfo& info) -> bool {
        return info.bytes_transferred >= size;
      },
      kLongTimeout));
  EXPECT_EQ(rx.Read(kChunkSize).result().AsStringView(), kMessage);
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanCancelStreamPayload) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  user_b.ExpectPayload(payload_latch_);
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  auto [input, tx] = CreatePipe();
  user_a.SendPayload(Payload(std::move(input)));
  tx->Write(kMessage);
  EXPECT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kLongTimeout));
  ASSERT_NE(user_b.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_b.GetPayload().AsStream();
  ASSERT_TRUE(user_b.WaitForProgress(
      [size = kMessage.size()](const PayloadProgressInfo& info) -> bool {
        return info.bytes_transferred >= size;
      },
      kLongTimeout));
  EXPECT_EQ(rx.Read(kChunkSize).result().AsStringView(), kMessage);
  user_b.CancelPayload();
  absl::Time start_time = SystemClock::ElapsedRealtime();
  while (true) {
    if (!tx->Write(kMessage).Ok()) break;
    absl::Duration run_time = SystemClock::ElapsedRealtime() - start_time;
    if (run_time >= kLongTimeout) {
      EXPECT_LT(run_time, kLongTimeout);
      break;
    }
    SystemClock::Sleep(absl::Milliseconds(1));
  }
  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) -> bool {
        return info.status == PayloadProgressInfo::Status::kCanceled;
      },
      kLongTimeout));
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, CanDisconnect) {
  env_.Start();
  absl::Notification disconnect_latch;
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  OfflineSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  LOG(INFO) << "Disconnecting";
  user_b.ExpectDisconnect(disconnect_latch);
  user_b.Disconnect();
  EXPECT_TRUE(disconnect_latch.WaitForNotificationWithTimeout(kLongTimeout));
  LOG(INFO) << "Disconnected";
  EXPECT_FALSE(user_b.IsConnected());
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, TestUpdateAdvertisingOptions) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  EXPECT_FALSE(user_a.IsAdvertising());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsAdvertising());
  LOG(INFO) << "Started advertising";
  AdvertisingOptions new_options = {
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      true,   // low_power
  };
  EXPECT_THAT(user_a.UpdateAdvertisingOptions(kServiceId, new_options),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsAdvertising());
  LOG(INFO) << "Updated advertising options";
  user_a.StopAdvertising();
  LOG(INFO) << "Stopped advertising";
  user_a.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, TestNoUpdateAdvertisingOptionsAfterStop) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  EXPECT_FALSE(user_a.IsAdvertising());
  EXPECT_THAT(user_a.StartAdvertising(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsAdvertising());
  AdvertisingOptions new_options = {
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      true,   // low_power
  };
  user_a.Stop();
  EXPECT_THAT(user_a.UpdateAdvertisingOptions(kServiceId, new_options),
              Eq(Status{Status::kOutOfOrderApiCall}));
  EXPECT_FALSE(user_a.IsAdvertising());
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, TestUpdateDiscoveryOptions) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  EXPECT_FALSE(user_a.IsDiscovering());
  EXPECT_THAT(user_a.StartDiscovery(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsDiscovering());
  DiscoveryOptions new_options = {
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      true,   // is_out_of_band_connection
      "",     // fast_advertisement_service_uuid
      true,   // low_power
  };
  EXPECT_THAT(user_a.UpdateDiscoveryOptions(kServiceId, new_options),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsDiscovering());
  user_a.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, TestNoUpdateDiscoveryOptionsAfterStop) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  EXPECT_FALSE(user_a.IsDiscovering());
  EXPECT_THAT(user_a.StartDiscovery(std::string(kServiceId), nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsDiscovering());
  DiscoveryOptions new_options = {
      {
          Strategy::kP2pCluster,
          GetParam(),
      },
      false,  // auto_upgrade_bandwidth
      false,  // enforce_topology_constraints
      true,   // is_out_of_band_connection
      "",     // fast_advertisement_service_uuid
      true,   // low_power
  };
  user_a.Stop();
  EXPECT_FALSE(user_a.IsDiscovering());
  EXPECT_THAT(user_a.UpdateDiscoveryOptions(kServiceId, new_options),
              Eq(Status{Status::kOutOfOrderApiCall}));
  EXPECT_FALSE(user_a.IsDiscovering());
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest,
       StartAndStopListeningForIncomingConnections) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  v3::ConnectionListener listener;
  v3::ConnectionListeningOptions options;

  // Test StartListeningForIncomingConnections
  auto result = user_a.StartListeningForIncomingConnections(
      std::string(kServiceId), listener, options);
  EXPECT_EQ(result.first.Ok(), Status::kSuccess);
  // In a real scenario, we'd verify that listening has started.
  // Here, we just ensure the call doesn't fail.

  // Test StopListeningForIncomingConnections
  user_a.StopListeningForIncomingConnections();
  // Verify that calling Stop after Start works.

  user_a.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, InitiateBandwidthUpgrade) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  std::string endpoint_id = "test_endpoint";
  // Verify that calling InitiateBandwidthUpgrade does not cause issues.
  user_a.InitiateBandwidthUpgrade(endpoint_id);
  // The effect of InitiateBwuForEndpoint is internal to BwuManager,
  // so we primarily test that the call completes without error.
  user_a.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, SetCustomSavePath) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  std::string test_path = "/tmp/nearby_test_path";
  // Verify that calling SetCustomSavePath does not cause issues.
  user_a.SetCustomSavePath(test_path);
  // In a real scenario, we would verify that payloads are saved to this path,
  // but OfflineSimulationUser doesn't expose this. The test ensures the call
  // is handled.
  user_a.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, ShutdownBwuManagerExecutors) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  // Verify that calling ShutdownBwuManagerExecutors does not cause issues.
  user_a.ShutdownBwuManagerExecutors();
  // This method is primarily for internal cleanup; we ensure it can be called.
  user_a.Stop();
  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, TestNoStartListeningAfterStop) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());
  v3::ConnectionListener listener;
  v3::ConnectionListeningOptions options;

  user_a.Stop();

  auto result = user_a.StartListeningForIncomingConnections(
      std::string(kServiceId), listener, options);
  EXPECT_EQ(result.first.value, Status::kOutOfOrderApiCall);

  env_.Stop();
}

TEST_P(OfflineServiceControllerTest, TestNoStopListeningAfterStop) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA, GetParam());

  user_a.Stop();

  // Verify that calling StopListening after Stop does not crash.
  user_a.StopListeningForIncomingConnections();

  env_.Stop();
}

INSTANTIATE_TEST_SUITE_P(ParametrisedOfflineServiceControllerTest,
                         OfflineServiceControllerTest,
                         ::testing::ValuesIn(kTestCases));

// Verifies that InjectEndpoint() can be run successfully; does not test the
// full connection flow given that normal discovery/advertisement is skipped.
// Note: Not parameterized because InjectEndpoint only works over Bluetooth.
TEST_F(OfflineServiceControllerTest, InjectEndpoint) {
  env_.Start();
  OfflineSimulationUser user_a(kDeviceA,
                               BooleanMediumSelector{.bluetooth = true});
  EXPECT_THAT(user_a.StartDiscovery(std::string(kServiceId),
                                    /*found_latch=*/nullptr),
              Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(user_a.IsDiscovering());
  user_a.InjectEndpoint(
      std::string(kServiceId),
      OutOfBandConnectionMetadata{
          .medium = Medium::BLUETOOTH,
          .remote_bluetooth_mac_address = ByteArray(kFakeMacAddress),
      });
  user_a.Stop();
  env_.Stop();
}

struct EnvStopGuard {
  MediumEnvironment* env;
  ~EnvStopGuard() { env->Stop(); }
};

struct ControllerStopGuard {
  OfflineServiceController* controller;
  ~ControllerStopGuard() { controller->Stop(); }
};

struct SessionTeardownGuard {
  OfflineServiceController* controller;
  std::unique_ptr<ClientProxy>* client;
  ~SessionTeardownGuard() {
    if (*client != nullptr) {
      controller->FinishClientSession(client->get());
      client->reset();
    }
  }
};

TEST_F(OfflineServiceControllerTest, FinishClientSession) {
  env_.Start();
  EnvStopGuard stop_env{&env_};
  absl::Notification discovered;
  absl::Notification initiated_a;
  absl::Notification initiated_b;
  std::string endpoint_id;

  auto client_a = std::make_unique<ClientProxy>();
  auto client_b = std::make_unique<ClientProxy>();
  OfflineServiceController controller_a(BwuManager::Config{});
  ControllerStopGuard stop_a{&controller_a};
  OfflineServiceController controller_b(BwuManager::Config{});
  ControllerStopGuard stop_b{&controller_b};
  SessionTeardownGuard teardown_a{&controller_a, &client_a};
  SessionTeardownGuard teardown_b{&controller_b, &client_b};

  const BooleanMediumSelector ble_only{.ble = true};
  AdvertisingOptions adv_options{{Strategy::kP2pCluster, ble_only}};
  adv_options.auto_upgrade_bandwidth = false;
  DiscoveryOptions disc_options{{Strategy::kP2pCluster, ble_only}};
  ConnectionOptions conn_options{{Strategy::kP2pCluster, ble_only}};
  conn_options.auto_upgrade_bandwidth = false;
  conn_options.keep_alive_interval_millis = 5000;
  conn_options.keep_alive_timeout_millis = 30000;

  EXPECT_THAT(controller_a.StartAdvertising(
                  client_a.get(), std::string(kServiceId), adv_options,
                  {
                      .endpoint_info = ByteArray(std::string(kDeviceA)),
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
              Eq(Status{Status::kSuccess}));
  EXPECT_THAT(
      controller_b.StartDiscovery(
          client_b.get(), std::string(kServiceId), disc_options,
          {
              .endpoint_found_cb = [&](const std::string& id, const ByteArray&,
                                       const std::string&) {
                if (!discovered.HasBeenNotified()) {
                  endpoint_id = id;
                  discovered.Notify();
                }
              },
          }),
      Eq(Status{Status::kSuccess}));
  ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(kLongTimeout));

  client_b->AddCancellationFlag(endpoint_id);
  EXPECT_THAT(controller_b.RequestConnection(
                  client_b.get(), endpoint_id,
                  {
                      .endpoint_info = ByteArray(std::string(kDeviceB)),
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
              Eq(Status{Status::kSuccess}));
  ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(kLongTimeout));
  ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(kLongTimeout));

  // Guard: nullptr must be a safe no-op while active.
  controller_b.FinishClientSession(nullptr);
  EXPECT_TRUE(client_b->IsDiscovering());

  // Active teardown: stops discovery, cancels pending connections, disconnects
  // pending/connected endpoints, flushes EndpointManager, and cancels/drains
  // BWU upgrades without shutting down shared executors. Destroy each
  // ClientProxy immediately afterward while controllers remain active so ASan
  // catches any dangling references.
  controller_b.FinishClientSession(client_b.get());
  EXPECT_FALSE(client_b->IsDiscovering());
  EXPECT_THAT(controller_b.AcceptConnection(client_b.get(), endpoint_id, {}),
              Eq(Status{Status::kEndpointUnknown}));
  EXPECT_TRUE(client_b->GetPendingConnectedEndpoints().empty());
  EXPECT_TRUE(client_b->GetConnectedEndpoints().empty());
  client_b.reset();

  controller_a.FinishClientSession(client_a.get());
  EXPECT_FALSE(client_a->IsAdvertising());
  client_a.reset();

  // Post-Stop() guards: must be safe no-ops after Stop().
  ClientProxy stopped_client;
  controller_b.Stop();
  controller_b.FinishClientSession(nullptr);
  controller_b.FinishClientSession(&stopped_client);

  controller_a.Stop();
}

TEST_F(OfflineServiceControllerTest,
       FinishClientSessionStopsListeningForIncomingConnections) {
  env_.Start();
  EnvStopGuard stop_env{&env_};
  ClientProxy client;
  OfflineServiceController controller(BwuManager::Config{});
  ControllerStopGuard stop_controller{&controller};
  v3::ConnectionListeningOptions options{
      .strategy = Strategy::kP2pCluster,
      .enable_ble_listening = false,
      .enable_bluetooth_listening = true,
      .enable_wlan_listening = false,
      .enable_wifi_aware_listening = false,
  };

  auto [status, _] = controller.StartListeningForIncomingConnections(
      &client, kServiceId, v3::ConnectionListener{}, options);
  ASSERT_THAT(status, Eq(Status{Status::kSuccess}));
  EXPECT_TRUE(client.IsListeningForIncomingConnections());

  controller.FinishClientSession(&client);
  EXPECT_FALSE(client.IsListeningForIncomingConnections());

  controller.Stop();
}

TEST_F(OfflineServiceControllerTest,
       FinishClientSessionDrainsInFlightStreamPayloadBeforeClientDestruction) {
  env_.Start();
  EnvStopGuard stop_env{&env_};
  absl::Notification discovered;
  absl::Notification initiated_a;
  absl::Notification initiated_b;
  absl::Notification accepted_a;
  absl::Notification accepted_b;
  absl::Notification payload_received;
  std::string endpoint_id_on_b;
  std::string endpoint_id_on_a;

  auto client_a = std::make_unique<ClientProxy>();
  auto client_b = std::make_unique<ClientProxy>();
  OfflineServiceController controller_a(BwuManager::Config{});
  ControllerStopGuard stop_a{&controller_a};
  OfflineServiceController controller_b(BwuManager::Config{});
  ControllerStopGuard stop_b{&controller_b};
  SessionTeardownGuard teardown_a{&controller_a, &client_a};
  SessionTeardownGuard teardown_b{&controller_b, &client_b};

  const BooleanMediumSelector ble_only{.ble = true};
  AdvertisingOptions adv_options{{Strategy::kP2pCluster, ble_only}};
  adv_options.auto_upgrade_bandwidth = false;
  DiscoveryOptions disc_options{{Strategy::kP2pCluster, ble_only}};
  ConnectionOptions conn_options{{Strategy::kP2pCluster, ble_only}};
  conn_options.auto_upgrade_bandwidth = false;
  conn_options.keep_alive_interval_millis = 5000;
  conn_options.keep_alive_timeout_millis = 30000;

  ASSERT_THAT(controller_a.StartAdvertising(
                  client_a.get(), std::string(kServiceId), adv_options,
                  {
                      .endpoint_info = ByteArray(std::string(kDeviceA)),
                      .listener = {
                          .initiated_cb = [&](const std::string& id,
                                              const ConnectionResponseInfo&) {
                            if (!initiated_a.HasBeenNotified()) {
                              endpoint_id_on_a = id;
                              initiated_a.Notify();
                            }
                          },
                          .accepted_cb = [&](const std::string&) {
                            if (!accepted_a.HasBeenNotified()) {
                              accepted_a.Notify();
                            }
                          },
                      },
                  }),
              Eq(Status{Status::kSuccess}));
  ASSERT_THAT(
      controller_b.StartDiscovery(
          client_b.get(), std::string(kServiceId), disc_options,
          {
              .endpoint_found_cb = [&](const std::string& id, const ByteArray&,
                                       const std::string&) {
                if (!discovered.HasBeenNotified()) {
                  endpoint_id_on_b = id;
                  discovered.Notify();
                }
              },
          }),
      Eq(Status{Status::kSuccess}));
  ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(kLongTimeout));

  client_b->AddCancellationFlag(endpoint_id_on_b);
  ASSERT_THAT(controller_b.RequestConnection(
                  client_b.get(), endpoint_id_on_b,
                  {
                      .endpoint_info = ByteArray(std::string(kDeviceB)),
                      .listener = {
                          .initiated_cb = [&](const std::string&,
                                              const ConnectionResponseInfo&) {
                            if (!initiated_b.HasBeenNotified()) {
                              initiated_b.Notify();
                            }
                          },
                          .accepted_cb = [&](const std::string&) {
                            if (!accepted_b.HasBeenNotified()) {
                              accepted_b.Notify();
                            }
                          },
                      },
                  },
                  conn_options),
              Eq(Status{Status::kSuccess}));
  ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(kLongTimeout));
  ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(kLongTimeout));

  ASSERT_THAT(controller_a.AcceptConnection(client_a.get(), endpoint_id_on_a,
                                            PayloadListener{}),
              Eq(Status{Status::kSuccess}));
  ASSERT_THAT(
      controller_b.AcceptConnection(
          client_b.get(), endpoint_id_on_b,
          PayloadListener{
              .payload_cb =
                  [&](absl::string_view, Payload) {
                    if (!payload_received.HasBeenNotified()) {
                      payload_received.Notify();
                    }
                  },
          }),
      Eq(Status{Status::kSuccess}));
  ASSERT_TRUE(accepted_a.WaitForNotificationWithTimeout(kLongTimeout));
  ASSERT_TRUE(accepted_b.WaitForNotificationWithTimeout(kLongTimeout));

  // Start a stream payload from client_a and keep the write end open so
  // OutgoingPayloadManager's stream executor stays blocked in-flight while
  // FinishClientSession tears down client_a.
  auto [input, tx] = CreatePipe();
  ASSERT_TRUE(tx->Write(kMessage).Ok());
  controller_a.SendPayload(client_a.get(), {endpoint_id_on_a},
                           Payload(std::move(input)));
  ASSERT_TRUE(payload_received.WaitForNotificationWithTimeout(kLongTimeout));

  // Tearing down and immediately destroying client_a must drain all
  // EndpointManager workers, OutgoingPayloadManager executors, status updates,
  // and trailing DiscardEndpoint tasks without UAF.
  controller_a.FinishClientSession(client_a.get());
  client_a.reset();

  tx->Close();
  controller_b.FinishClientSession(client_b.get());
  client_b.reset();
}

TEST_F(OfflineServiceControllerTest,
       FinishClientSessionKeepsBwuManagerAliveForSubsequentSession) {
  env_.Start();
  EnvStopGuard stop_env{&env_};
  BwuManager::Config bwu_config;
  bwu_config.allow_upgrade_to.bluetooth = true;
  OfflineServiceController controller_a(bwu_config);
  ControllerStopGuard stop_a{&controller_a};
  OfflineServiceController controller_b(bwu_config);
  ControllerStopGuard stop_b{&controller_b};

  const BooleanMediumSelector ble_only{.ble = true};
  const BooleanMediumSelector ble_and_bt{.bluetooth = true, .ble = true};
  AdvertisingOptions adv_options{{Strategy::kP2pCluster, ble_only}};
  adv_options.auto_upgrade_bandwidth = false;
  DiscoveryOptions disc_options{{Strategy::kP2pCluster, ble_only}};
  ConnectionOptions conn_options{{Strategy::kP2pCluster, ble_and_bt}};
  conn_options.auto_upgrade_bandwidth = false;
  conn_options.keep_alive_interval_millis = 5000;
  conn_options.keep_alive_timeout_millis = 30000;

  // Session 1: establish a connection and tear it down via FinishClientSession.
  {
    absl::Notification discovered;
    absl::Notification initiated_a;
    absl::Notification initiated_b;
    absl::Notification accepted_a;
    absl::Notification accepted_b;
    std::string endpoint_id_on_a;
    std::string endpoint_id_on_b;

    auto client_a1 = std::make_unique<ClientProxy>();
    auto client_b1 = std::make_unique<ClientProxy>();
    SessionTeardownGuard teardown_a1{&controller_a, &client_a1};
    SessionTeardownGuard teardown_b1{&controller_b, &client_b1};
    ASSERT_THAT(
        controller_a.StartAdvertising(
            client_a1.get(), std::string(kServiceId), adv_options,
            {
                .endpoint_info = ByteArray(std::string(kDeviceA)),
                .listener = {
                    .initiated_cb = [&](const std::string& id,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_a.HasBeenNotified()) {
                        endpoint_id_on_a = id;
                        initiated_a.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_a.HasBeenNotified()) {
                        accepted_a.Notify();
                      }
                    },
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_THAT(
        controller_b.StartDiscovery(
            client_b1.get(), std::string(kServiceId), disc_options,
            {
                .endpoint_found_cb = [&](const std::string& id,
                                         const ByteArray&, const std::string&) {
                  if (!discovered.HasBeenNotified()) {
                    endpoint_id_on_b = id;
                    discovered.Notify();
                  }
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(kLongTimeout));

    client_b1->AddCancellationFlag(endpoint_id_on_b);
    ASSERT_THAT(
        controller_b.RequestConnection(
            client_b1.get(), endpoint_id_on_b,
            {
                .endpoint_info = ByteArray(std::string(kDeviceB)),
                .listener = {
                    .initiated_cb = [&](const std::string&,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_b.HasBeenNotified()) {
                        initiated_b.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_b.HasBeenNotified()) {
                        accepted_b.Notify();
                      }
                    },
                },
            },
            conn_options),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_THAT(controller_a.AcceptConnection(client_a1.get(), endpoint_id_on_a,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_THAT(controller_b.AcceptConnection(client_b1.get(), endpoint_id_on_b,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(accepted_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(accepted_b.WaitForNotificationWithTimeout(kLongTimeout));

    controller_a.FinishClientSession(client_a1.get());
    client_a1.reset();
    controller_b.FinishClientSession(client_b1.get());
    client_b1.reset();
  }

  // Session 2 on the same OfflineServiceControllers: BwuManager executors must
  // still be running so a bandwidth upgrade (BLE -> Bluetooth) succeeds.
  {
    absl::Notification discovered;
    absl::Notification initiated_a;
    absl::Notification initiated_b;
    absl::Notification accepted_a;
    absl::Notification accepted_b;
    absl::Notification upgraded_a;
    absl::Notification upgraded_b;
    std::string endpoint_id_on_a;
    std::string endpoint_id_on_b;

    AdvertisingOptions adv_options_v2{{Strategy::kP2pCluster, ble_and_bt}};
    adv_options_v2.auto_upgrade_bandwidth = false;

    auto client_a2 = std::make_unique<ClientProxy>();
    auto client_b2 = std::make_unique<ClientProxy>();
    SessionTeardownGuard teardown_a2{&controller_a, &client_a2};
    SessionTeardownGuard teardown_b2{&controller_b, &client_b2};
    ASSERT_THAT(
        controller_a.StartAdvertising(
            client_a2.get(), std::string(kServiceId), adv_options_v2,
            {
                .endpoint_info = ByteArray(std::string(kDeviceA)),
                .listener = {
                    .initiated_cb = [&](const std::string& id,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_a.HasBeenNotified()) {
                        endpoint_id_on_a = id;
                        initiated_a.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_a.HasBeenNotified()) {
                        accepted_a.Notify();
                      }
                    },
                    .bandwidth_changed_cb = [&](const std::string&,
                                                Medium medium) {
                      if (medium == Medium::BLUETOOTH &&
                          !upgraded_a.HasBeenNotified()) {
                        upgraded_a.Notify();
                      }
                    },
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_THAT(
        controller_b.StartDiscovery(
            client_b2.get(), std::string(kServiceId), disc_options,
            {
                .endpoint_found_cb = [&](const std::string& id,
                                         const ByteArray&, const std::string&) {
                  if (!discovered.HasBeenNotified()) {
                    endpoint_id_on_b = id;
                    discovered.Notify();
                  }
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(kLongTimeout));

    client_b2->AddCancellationFlag(endpoint_id_on_b);
    ASSERT_THAT(
        controller_b.RequestConnection(
            client_b2.get(), endpoint_id_on_b,
            {
                .endpoint_info = ByteArray(std::string(kDeviceB)),
                .listener = {
                    .initiated_cb = [&](const std::string&,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_b.HasBeenNotified()) {
                        initiated_b.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_b.HasBeenNotified()) {
                        accepted_b.Notify();
                      }
                    },
                    .bandwidth_changed_cb = [&](const std::string&,
                                                Medium medium) {
                      if (medium == Medium::BLUETOOTH &&
                          !upgraded_b.HasBeenNotified()) {
                        upgraded_b.Notify();
                      }
                    },
                },
            },
            conn_options),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_THAT(controller_a.AcceptConnection(client_a2.get(), endpoint_id_on_a,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_THAT(controller_b.AcceptConnection(client_b2.get(), endpoint_id_on_b,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(accepted_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(accepted_b.WaitForNotificationWithTimeout(kLongTimeout));

    controller_a.InitiateBandwidthUpgrade(client_a2.get(), endpoint_id_on_a);
    EXPECT_TRUE(upgraded_a.WaitForNotificationWithTimeout(kLongTimeout));
    EXPECT_TRUE(upgraded_b.WaitForNotificationWithTimeout(kLongTimeout));

    controller_a.FinishClientSession(client_a2.get());
    client_a2.reset();
    controller_b.FinishClientSession(client_b2.get());
    client_b2.reset();
  }
}

TEST_F(OfflineServiceControllerTest,
       FinishClientSessionDuringInProgressUpgradeAllowsSubsequentUpgrade) {
  env_.Start();
  EnvStopGuard stop_env{&env_};
  BwuManager::Config bwu_config;
  bwu_config.allow_upgrade_to.bluetooth = true;
  OfflineServiceController controller_a(bwu_config);
  ControllerStopGuard stop_a{&controller_a};
  OfflineServiceController controller_b(bwu_config);
  ControllerStopGuard stop_b{&controller_b};

  const BooleanMediumSelector ble_only{.ble = true};
  const BooleanMediumSelector ble_and_bt{.bluetooth = true, .ble = true};
  AdvertisingOptions adv_options{{Strategy::kP2pCluster, ble_and_bt}};
  adv_options.auto_upgrade_bandwidth = false;
  DiscoveryOptions disc_options{{Strategy::kP2pCluster, ble_only}};
  ConnectionOptions conn_options{{Strategy::kP2pCluster, ble_and_bt}};
  conn_options.auto_upgrade_bandwidth = false;
  conn_options.keep_alive_interval_millis = 5000;
  conn_options.keep_alive_timeout_millis = 30000;

  // Session 1: initiate a BLE -> Bluetooth upgrade and immediately tear down
  // via FinishClientSession without waiting for upgrade completion, then
  // destroy both ClientProxy instances while controllers stay alive.
  {
    absl::Notification discovered;
    absl::Notification initiated_a;
    absl::Notification initiated_b;
    absl::Notification accepted_a;
    absl::Notification accepted_b;
    std::string endpoint_id_on_a;
    std::string endpoint_id_on_b;

    auto client_a1 = std::make_unique<ClientProxy>();
    auto client_b1 = std::make_unique<ClientProxy>();
    SessionTeardownGuard teardown_a1{&controller_a, &client_a1};
    SessionTeardownGuard teardown_b1{&controller_b, &client_b1};
    ASSERT_THAT(
        controller_a.StartAdvertising(
            client_a1.get(), std::string(kServiceId), adv_options,
            {
                .endpoint_info = ByteArray(std::string(kDeviceA)),
                .listener = {
                    .initiated_cb = [&](const std::string& id,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_a.HasBeenNotified()) {
                        endpoint_id_on_a = id;
                        initiated_a.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_a.HasBeenNotified()) {
                        accepted_a.Notify();
                      }
                    },
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_THAT(
        controller_b.StartDiscovery(
            client_b1.get(), std::string(kServiceId), disc_options,
            {
                .endpoint_found_cb = [&](const std::string& id,
                                         const ByteArray&, const std::string&) {
                  if (!discovered.HasBeenNotified()) {
                    endpoint_id_on_b = id;
                    discovered.Notify();
                  }
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(kLongTimeout));

    client_b1->AddCancellationFlag(endpoint_id_on_b);
    ASSERT_THAT(
        controller_b.RequestConnection(
            client_b1.get(), endpoint_id_on_b,
            {
                .endpoint_info = ByteArray(std::string(kDeviceB)),
                .listener = {
                    .initiated_cb = [&](const std::string&,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_b.HasBeenNotified()) {
                        initiated_b.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_b.HasBeenNotified()) {
                        accepted_b.Notify();
                      }
                    },
                },
            },
            conn_options),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_THAT(controller_a.AcceptConnection(client_a1.get(), endpoint_id_on_a,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_THAT(controller_b.AcceptConnection(client_b1.get(), endpoint_id_on_b,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(accepted_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(accepted_b.WaitForNotificationWithTimeout(kLongTimeout));

    // Kick off the upgrade and tear down immediately while it is in progress.
    controller_a.InitiateBandwidthUpgrade(client_a1.get(), endpoint_id_on_a);
    controller_a.FinishClientSession(client_a1.get());
    client_a1.reset();
    controller_b.FinishClientSession(client_b1.get());
    client_b1.reset();
  }

  // Session 2 on the same kServiceId and OfflineServiceController instances:
  // initiator state from Session 1 must have been reverted so a new BLE ->
  // Bluetooth bandwidth upgrade succeeds without UAF.
  {
    absl::Notification discovered;
    absl::Notification initiated_a;
    absl::Notification initiated_b;
    absl::Notification accepted_a;
    absl::Notification accepted_b;
    absl::Notification upgraded_a;
    absl::Notification upgraded_b;
    std::string endpoint_id_on_a;
    std::string endpoint_id_on_b;

    auto client_a2 = std::make_unique<ClientProxy>();
    auto client_b2 = std::make_unique<ClientProxy>();
    SessionTeardownGuard teardown_a2{&controller_a, &client_a2};
    SessionTeardownGuard teardown_b2{&controller_b, &client_b2};
    ASSERT_THAT(
        controller_a.StartAdvertising(
            client_a2.get(), std::string(kServiceId), adv_options,
            {
                .endpoint_info = ByteArray(std::string(kDeviceA)),
                .listener = {
                    .initiated_cb = [&](const std::string& id,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_a.HasBeenNotified()) {
                        endpoint_id_on_a = id;
                        initiated_a.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_a.HasBeenNotified()) {
                        accepted_a.Notify();
                      }
                    },
                    .bandwidth_changed_cb = [&](const std::string&,
                                                Medium medium) {
                      if (medium == Medium::BLUETOOTH &&
                          !upgraded_a.HasBeenNotified()) {
                        upgraded_a.Notify();
                      }
                    },
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_THAT(
        controller_b.StartDiscovery(
            client_b2.get(), std::string(kServiceId), disc_options,
            {
                .endpoint_found_cb = [&](const std::string& id,
                                         const ByteArray&, const std::string&) {
                  if (!discovered.HasBeenNotified()) {
                    endpoint_id_on_b = id;
                    discovered.Notify();
                  }
                },
            }),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(discovered.WaitForNotificationWithTimeout(kLongTimeout));

    client_b2->AddCancellationFlag(endpoint_id_on_b);
    ASSERT_THAT(
        controller_b.RequestConnection(
            client_b2.get(), endpoint_id_on_b,
            {
                .endpoint_info = ByteArray(std::string(kDeviceB)),
                .listener = {
                    .initiated_cb = [&](const std::string&,
                                        const ConnectionResponseInfo&) {
                      if (!initiated_b.HasBeenNotified()) {
                        initiated_b.Notify();
                      }
                    },
                    .accepted_cb = [&](const std::string&) {
                      if (!accepted_b.HasBeenNotified()) {
                        accepted_b.Notify();
                      }
                    },
                    .bandwidth_changed_cb = [&](const std::string&,
                                                Medium medium) {
                      if (medium == Medium::BLUETOOTH &&
                          !upgraded_b.HasBeenNotified()) {
                        upgraded_b.Notify();
                      }
                    },
                },
            },
            conn_options),
        Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(initiated_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(initiated_b.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_THAT(controller_a.AcceptConnection(client_a2.get(), endpoint_id_on_a,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_THAT(controller_b.AcceptConnection(client_b2.get(), endpoint_id_on_b,
                                              PayloadListener{}),
                Eq(Status{Status::kSuccess}));
    ASSERT_TRUE(accepted_a.WaitForNotificationWithTimeout(kLongTimeout));
    ASSERT_TRUE(accepted_b.WaitForNotificationWithTimeout(kLongTimeout));

    controller_a.InitiateBandwidthUpgrade(client_a2.get(), endpoint_id_on_a);
    EXPECT_TRUE(upgraded_a.WaitForNotificationWithTimeout(kLongTimeout));
    EXPECT_TRUE(upgraded_b.WaitForNotificationWithTimeout(kLongTimeout));

    controller_a.FinishClientSession(client_a2.get());
    client_a2.reset();
    controller_b.FinishClientSession(client_b2.get());
    client_b2.reset();
  }
}

}  // namespace
}  // namespace connections
}  // namespace nearby
