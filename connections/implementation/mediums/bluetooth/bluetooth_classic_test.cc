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

#if !defined(__APPLE__)
#include "connections/implementation/mediums/bluetooth/bluetooth_classic.h"
#endif  // !defined(__APPLE__)

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/bluetooth_device_name.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/bluetooth/bluetooth_classic_interface.h"  // IWYU pragma: keep
#include "connections/implementation/mediums/bluetooth_radio.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/interop/device.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/bluetooth_classic.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/os_name.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

IncomingConnectionCallback NoOpIncomingCallback() {
  return [](ClientProxy*, ByteArray, std::unique_ptr<EndpointChannel>,
            location::nearby::proto::connections::Medium, NearbyDevice::Type) {
  };
}

#if !defined(__APPLE__)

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
constexpr absl::string_view kDeviceName{"Simulated BT device #1"};
constexpr absl::string_view kServiceId1{"service ID 1"};
constexpr absl::string_view kServiceId2{"service ID 2"};
constexpr absl::string_view kChannelName{"Channel name"};
constexpr absl::string_view kChannelName2{"Channel name2"};

class FakeBluetoothClassicMedium final : public BluetoothClassicMedium {
 public:
  explicit FakeBluetoothClassicMedium(BluetoothAdapter& adapter)
      : BluetoothClassicMedium(adapter) {}

  BluetoothSocket ConnectToService(
      BluetoothDevice& remote_device, const std::string& service_uuid,
      CancellationFlag* cancellation_flag) override {
    if (cancel_) {
      cancellation_flag->Cancel();
    }

    return BluetoothClassicMedium::ConnectToService(remote_device, service_uuid,
                                                    cancellation_flag);
  }

  void CancelDuringConnectToService() { cancel_ = true; }

 private:
  bool cancel_ = false;
};

class TestBluetoothClassic : public BluetoothClassic {
 public:
  TestBluetoothClassic(BluetoothRadio& radio,
                       std::unique_ptr<BluetoothClassicMedium> medium)
      : BluetoothClassic(radio, std::move(medium)) {}

  int connect_attempts_count(std::string service_id) {
    return service_id_to_connect_attempts_count_map_[service_id];
  }
};

class BluetoothClassicTest : public ::testing::TestWithParam<FeatureFlags> {
 protected:
  using DiscoveryCallback = BluetoothClassicMedium::DiscoveryCallback;

  void SetUp() override {
    env_.Start();
    radio_a_ = std::make_unique<BluetoothRadio>();
    radio_b_ = std::make_unique<BluetoothRadio>();
    auto medium_a = std::make_unique<FakeBluetoothClassicMedium>(
        radio_a_->GetBluetoothAdapter());
    auto medium_b = std::make_unique<FakeBluetoothClassicMedium>(
        radio_b_->GetBluetoothAdapter());
    medium_a_ = medium_a.get();
    medium_b_ = medium_b.get();
    bt_a_ =
        std::make_unique<TestBluetoothClassic>(*radio_a_, std::move(medium_a));
    bt_b_ =
        std::make_unique<TestBluetoothClassic>(*radio_b_, std::move(medium_b));
    radio_a_->GetBluetoothAdapter().SetName("Device-A");
    radio_b_->GetBluetoothAdapter().SetName("Device-B");
    radio_a_->Enable();
    radio_b_->Enable();
    env_.Sync();
  }

  void TearDown() override {
    env_.Sync(false);
    radio_a_->Disable();
    radio_b_->Disable();
    bt_a_.reset();
    bt_b_.reset();
    env_.Sync(false);
    radio_a_.reset();
    radio_b_.reset();
    env_.Stop();
  }

  MediumEnvironment& env_{MediumEnvironment::Instance()};

  std::unique_ptr<BluetoothRadio> radio_a_;
  std::unique_ptr<BluetoothRadio> radio_b_;
  FakeBluetoothClassicMedium* medium_a_ = nullptr;
  FakeBluetoothClassicMedium* medium_b_ = nullptr;
  std::unique_ptr<TestBluetoothClassic> bt_a_;
  std::unique_ptr<TestBluetoothClassic> bt_b_;
};

TEST_P(BluetoothClassicTest, CanNotTurnOnDiscoverability) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothClassic& bt_client = *bt_a_;

  // Cannot turn on discoverability to an empty device name.
  EXPECT_FALSE(bt_client.TurnOnDiscoverability(""));

  // Cannot turn on discoverability when radio is disabled.
  radio_for_client.Disable();
  EXPECT_FALSE(bt_client.TurnOnDiscoverability(std::string(kDeviceName)));
  radio_for_client.Enable();

  // Cannot connect when discovery is running.
  EXPECT_TRUE(bt_client.TurnOnDiscoverability(std::string(kDeviceName)));
  env_.Sync();
  EXPECT_FALSE(bt_client.TurnOnDiscoverability(std::string(kDeviceName)));
}

TEST_P(BluetoothClassicTest, CanNotConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothClassic& bt_client = *bt_a_;

  // Cannot connect to an empty service id.
  CancellationFlag flag;
  BluetoothDevice discovered_device;
  std::string channel_name(kChannelName);
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      bt_client.Connect(discovered_device, "", "", channel_name, &flag);

  EXPECT_TRUE(channel_for_client_result.has_error());

  // Cannot connect when radio is disabled.
  radio_for_client.Disable();
  channel_for_client_result = bt_client.Connect(
      discovered_device, std::string(kServiceId1), "", channel_name, &flag);
  EXPECT_TRUE(channel_for_client_result.has_error());
  radio_for_client.Enable();

  // Cannot connect when adapter is disabled.
  radio_for_client.GetBluetoothAdapter().SetStatus(
      BluetoothAdapter::Status::kDisabled);
  channel_for_client_result = bt_client.Connect(
      discovered_device, std::string(kServiceId1), "", channel_name, &flag);
  EXPECT_TRUE(channel_for_client_result.has_error());
}

TEST_P(BluetoothClassicTest, CannotStartAcceptingConnections) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothClassicInterface& bt_client = *bt_a_;

  // Cannot start accepting connections to an empty service ID.
  EXPECT_FALSE(bt_client.StartAcceptingConnections(
      "", [&](const std::string& service_id,
              std::unique_ptr<EndpointChannel> channel) {}));

  // Cannot start accepting connections  when radio is disabled.
  radio_for_client.Disable();
  EXPECT_FALSE(bt_client.StartAcceptingConnections(
      std::string(kServiceId1),
      [&](const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {}));
  radio_for_client.Enable();

  // Cannot start accepting connections  when it is already accepting.
  EXPECT_FALSE(bt_client.IsAcceptingConnections(std::string(kServiceId1)));
  EXPECT_TRUE(bt_client.StartAcceptingConnections(
      std::string(kServiceId1),
      [&](const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {}));
  EXPECT_TRUE(bt_client.IsAcceptingConnections(std::string(kServiceId1)));
  env_.Sync();
  EXPECT_FALSE(bt_client.StartAcceptingConnections(
      std::string(kServiceId1),
      [&](const std::string& service_id,
          std::unique_ptr<EndpointChannel> channel) {}));
}

TEST_P(BluetoothClassicTest, CannotStopAcceptingConnections) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothClassic& bt_client = *bt_a_;

  // Cannot stop accepting connections to an empty service ID.
  EXPECT_FALSE(bt_client.StopAcceptingConnections(""));

  // Cannot stop accepting connections  when service ID is not accepting.
  EXPECT_FALSE(bt_client.StopAcceptingConnections(std::string(kServiceId1)));
}

TEST_P(BluetoothClassicTest, CannotStartDiscovery) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothClassic& bt_client = *bt_a_;

  // Cannot start discovery when service ID is empty.
  EXPECT_FALSE(bt_client.StartDiscovery("", {}));

  // Cannot start discovery when radio is disabled.
  radio_for_client.Disable();
  EXPECT_FALSE(bt_client.StartDiscovery(std::string(kServiceId1), {}));
  radio_for_client.Enable();

  // Cannot  start discovery when it is already discovering.
  EXPECT_TRUE(bt_client.StartDiscovery(std::string(kServiceId1), {}));
  EXPECT_FALSE(bt_client.StartDiscovery(std::string(kServiceId1), {}));
}

TEST_P(BluetoothClassicTest, CanConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothRadio& radio_for_server = *radio_b_;
  BluetoothClassic& bt_client = *bt_a_;
  BluetoothClassicInterface& bt_server = *bt_b_;

  EXPECT_TRUE(radio_for_client.IsEnabled());
  EXPECT_TRUE(radio_for_server.IsEnabled());

  EXPECT_TRUE(bt_server.TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_for_server.GetBluetoothAdapter().GetName(),
            std::string(kDeviceName));
  absl::Notification latch;
  BluetoothDevice discovered_device;
  EXPECT_TRUE(bt_client.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Discovered device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_server.TurnOffDiscoverability());
  ASSERT_TRUE(discovered_device.IsValid());
  std::unique_ptr<EndpointChannel> channel_for_server;
  absl::Notification accept_latch;
  EXPECT_TRUE(bt_server.StartAcceptingConnections(
      std::string(kServiceId1), [&](const std::string& service_id,
                                    std::unique_ptr<EndpointChannel> channel) {
        channel_for_server = std::move(channel);
        accept_latch.Notify();
      }));
  CancellationFlag flag;
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      bt_client.Connect(discovered_device, std::string(kServiceId1), "",
                        std::string(kChannelName), &flag);
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
  EXPECT_TRUE(channel_for_server);
  EXPECT_TRUE(channel_for_client_result.has_value());
  EXPECT_TRUE(channel_for_client_result.value());
  EXPECT_EQ(channel_for_server->GetName(), "Device-A");
  EXPECT_EQ(channel_for_client_result.value()->GetName(), kChannelName);
}

TEST_P(BluetoothClassicTest, CanCancelBeforeConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothRadio& radio_for_server = *radio_b_;
  TestBluetoothClassic& bt_client = *bt_a_;
  BluetoothClassicInterface& bt_server = *bt_b_;

  EXPECT_TRUE(radio_for_client.IsEnabled());
  EXPECT_TRUE(radio_for_server.IsEnabled());

  EXPECT_TRUE(bt_server.TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_for_server.GetBluetoothAdapter().GetName(),
            std::string(kDeviceName));
  absl::Notification latch;
  BluetoothDevice discovered_device;
  EXPECT_TRUE(bt_client.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch, &discovered_device](BluetoothDevice& device) {
                LOG(INFO) << "Discovered device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                discovered_device = device;
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_server.TurnOffDiscoverability());
  ASSERT_TRUE(discovered_device.IsValid());
  std::unique_ptr<EndpointChannel> channel_for_server;
  absl::Notification accept_latch;
  EXPECT_TRUE(bt_server.StartAcceptingConnections(
      std::string(kServiceId1), [&](const std::string& service_id,
                                    std::unique_ptr<EndpointChannel> channel) {
        channel_for_server = std::move(channel);
        accept_latch.Notify();
      }));
  CancellationFlag flag(true);
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      bt_client.Connect(discovered_device, std::string(kServiceId1), "",
                        std::string(kChannelName), &flag);
  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
    EXPECT_TRUE(channel_for_server);
    EXPECT_TRUE(channel_for_client_result.has_value());
    EXPECT_TRUE(channel_for_client_result.value());
    EXPECT_EQ(channel_for_server->GetName(), "Device-A");
    EXPECT_EQ(channel_for_client_result.value()->GetName(), kChannelName);
  } else {
    EXPECT_FALSE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
    EXPECT_FALSE(channel_for_server);
    EXPECT_TRUE(channel_for_client_result.has_error());

    // Expect an invalid socket from stopping during the first attempt to
    // connect, because `Connect` returned immediately when it checked for
    // cancellation.
    EXPECT_EQ(1, bt_client.connect_attempts_count(std::string(kServiceId1)));
  }
}

TEST_P(BluetoothClassicTest, CanCancelDuringConnect) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothRadio& radio_for_server = *radio_b_;
  TestBluetoothClassic& bt_client = *bt_a_;
  BluetoothClassicInterface& bt_server = *bt_b_;

  // Simulate the flag being cancelled during connection attempt.
  medium_a_->CancelDuringConnectToService();

  EXPECT_TRUE(radio_for_client.IsEnabled());
  EXPECT_TRUE(radio_for_server.IsEnabled());

  EXPECT_TRUE(bt_server.TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_for_server.GetBluetoothAdapter().GetName(),
            std::string(kDeviceName));
  absl::Notification latch;
  BluetoothDevice discovered_device;
  EXPECT_TRUE(bt_client.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Discovered device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_server.TurnOffDiscoverability());
  ASSERT_TRUE(discovered_device.IsValid());
  std::unique_ptr<EndpointChannel> channel_for_server;
  absl::Notification accept_latch;
  EXPECT_TRUE(bt_server.StartAcceptingConnections(
      std::string(kServiceId1), [&](const std::string& service_id,
                                    std::unique_ptr<EndpointChannel> channel) {
        channel_for_server = std::move(channel);
        accept_latch.Notify();
      }));
  CancellationFlag flag;
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client_result =
      bt_client.Connect(discovered_device, std::string(kServiceId1), "",
                        std::string(kChannelName), &flag);
  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
    EXPECT_TRUE(channel_for_server);
    EXPECT_TRUE(channel_for_client_result.has_value());
    EXPECT_TRUE(channel_for_client_result.value());
    EXPECT_EQ(channel_for_server->GetName(), "Device-A");
    EXPECT_EQ(channel_for_client_result.value()->GetName(), kChannelName);
  } else {
    EXPECT_FALSE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
    EXPECT_FALSE(channel_for_server);
    EXPECT_TRUE(channel_for_client_result.has_error());

    // Since the flag was cancelled during the initial `AttemptToConnect`,
    // except only one attempt instead of the usual three, because the
    // cancellation flag should short-circuit the lengthy connection attempts
    // during shutdown. Because of the way the iteration happens, the check for
    // is cancelled happens after the counter has already been incremented, but
    // before the attempt actually occurs.
    EXPECT_EQ(2, bt_client.connect_attempts_count(std::string(kServiceId1)));
  }
}

TEST_P(BluetoothClassicTest, CanCancelDuringConnect_MultipleEndpoints) {
  FeatureFlags feature_flags = GetParam();
  env_.SetFeatureFlags(feature_flags);

  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothRadio& radio_for_server = *radio_b_;
  TestBluetoothClassic& bt_client = *bt_a_;
  BluetoothClassicInterface& bt_server = *bt_b_;
  EXPECT_TRUE(radio_for_client.IsEnabled());
  EXPECT_TRUE(radio_for_server.IsEnabled());

  EXPECT_TRUE(bt_server.TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_for_server.GetBluetoothAdapter().GetName(),
            std::string(kDeviceName));
  absl::Notification latch;
  BluetoothDevice discovered_device;
  EXPECT_TRUE(bt_client.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Discovered device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_server.TurnOffDiscoverability());
  ASSERT_TRUE(discovered_device.IsValid());
  std::unique_ptr<EndpointChannel> channel_for_server1;
  std::unique_ptr<EndpointChannel> channel_for_server2;
  absl::Notification accept_latch;

  EXPECT_TRUE(bt_server.StartAcceptingConnections(
      std::string(kServiceId1), [&](const std::string& service_id,
                                    std::unique_ptr<EndpointChannel> channel) {
        channel_for_server1 = std::move(channel);
        accept_latch.Notify();
      }));
  CancellationFlag flag;
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client1_result =
      bt_client.Connect(discovered_device, std::string(kServiceId1), "",
                        std::string(kChannelName), &flag);

  // Simulate the flag being cancelled during connection attempt to a different
  // endpoint.
  medium_a_->CancelDuringConnectToService();
  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));

  absl::Notification accept_latch2;
  EXPECT_TRUE(bt_server.StartAcceptingConnections(
      std::string(kServiceId2), [&](const std::string& service_id,
                                    std::unique_ptr<EndpointChannel> channel) {
        channel_for_server2 = std::move(channel);
        accept_latch2.Notify();
      }));

  CancellationFlag flag2;
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_for_client2_result =
      bt_client.Connect(discovered_device, std::string(kServiceId2), "",
                        std::string(kChannelName2), &flag2);

  // If FeatureFlag is disabled, Cancelled is false as no-op.
  if (!feature_flags.enable_cancellation_flag) {
    EXPECT_TRUE(accept_latch2.WaitForNotificationWithTimeout(kWaitDuration));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId2)));
    EXPECT_TRUE(channel_for_server1);
    EXPECT_TRUE(channel_for_server2);
    EXPECT_TRUE(channel_for_client1_result.has_value());
    EXPECT_TRUE(channel_for_client1_result.value());
    EXPECT_TRUE(channel_for_client2_result.has_value());
    EXPECT_TRUE(channel_for_client2_result.value());
    EXPECT_EQ(channel_for_server1->GetName(), "Device-A");
    EXPECT_EQ(channel_for_server2->GetName(), "Device-A");
    EXPECT_EQ(channel_for_client1_result.value()->GetName(), kChannelName);
    EXPECT_EQ(channel_for_client2_result.value()->GetName(), kChannelName2);
  } else {
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
    EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId2)));
    EXPECT_TRUE(channel_for_client1_result.has_value());
    EXPECT_TRUE(channel_for_client1_result.value());
    EXPECT_TRUE(channel_for_client2_result.has_error());

    // Since the flag was cancelled during the initial `AttemptToConnect`,
    // except only one attempt instead of the usual three, because the
    // cancellation flag should short-circuit the lengthy connection attempts
    // during shutdown. Because of the way the iteration happens, the check for
    // is cancelled happens after the counter has already been incremented, but
    // before the attempt actually occurs.
    EXPECT_EQ(2, bt_client.connect_attempts_count(std::string(kServiceId2)));

    // With the first service name, we expect one attempt count since it
    // succeeded.
    EXPECT_EQ(1, bt_client.connect_attempts_count(std::string(kServiceId1)));
  }
}

INSTANTIATE_TEST_SUITE_P(ParametrisedBluetoothClassicTest, BluetoothClassicTest,
                         ::testing::ValuesIn(kTestCases));

TEST_F(BluetoothClassicTest, CanConstructValidObject) {
  EXPECT_TRUE(bt_a_->IsMediumValid());
  EXPECT_TRUE(bt_a_->IsAdapterValid());
  EXPECT_TRUE(bt_a_->IsAvailable());
  EXPECT_TRUE(bt_b_->IsMediumValid());
  EXPECT_TRUE(bt_b_->IsAdapterValid());
  EXPECT_TRUE(bt_b_->IsAvailable());
  EXPECT_NE(&radio_a_->GetBluetoothAdapter(), &radio_b_->GetBluetoothAdapter());
}

TEST_F(BluetoothClassicTest, CanStartAdvertising) {
  EXPECT_TRUE(bt_a_->TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_a_->GetBluetoothAdapter().GetName(), kDeviceName);
}

TEST_F(BluetoothClassicTest, CanStopAdvertising) {
  EXPECT_TRUE(bt_a_->TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_a_->GetBluetoothAdapter().GetName(), kDeviceName);
  EXPECT_TRUE(bt_a_->TurnOffDiscoverability());
}

TEST_F(BluetoothClassicTest, CanStartDiscovery) {
  EXPECT_TRUE(bt_a_->TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_a_->GetBluetoothAdapter().GetName(), kDeviceName);
  absl::Notification latch;
  EXPECT_TRUE(bt_b_->StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch](BluetoothDevice& device) {
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_a_->TurnOffDiscoverability());
}

TEST_F(BluetoothClassicTest, CanStopDiscovery) {
  absl::Notification latch;
  EXPECT_TRUE(bt_a_->StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch](BluetoothDevice& device) {
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_FALSE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_a_->StopDiscovery(std::string(kServiceId1)));
}

TEST_F(BluetoothClassicTest, CanDiscoverDeviceChanges) {
  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothRadio& radio_for_server = *radio_b_;
  BluetoothClassic& bt_client = *bt_a_;
  BluetoothClassic& bt_server = *bt_b_;

  EXPECT_TRUE(radio_for_client.IsEnabled());
  EXPECT_TRUE(radio_for_server.IsEnabled());

  EXPECT_TRUE(bt_server.TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_for_server.GetBluetoothAdapter().GetName(), kDeviceName);
  absl::Notification discovered_latch;
  absl::Notification rename_latch;
  absl::Notification lost_latch;
  BluetoothDevice discovered_device;
  EXPECT_TRUE(bt_client.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&discovered_latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Discovered device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                if (!discovered_latch.HasBeenNotified()) {
                  discovered_latch.Notify();
                }
              },
          .device_name_changed_cb =
              [&rename_latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Rename device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                if (!rename_latch.HasBeenNotified()) {
                  rename_latch.Notify();
                }
              },
          .device_lost_cb =
              [&lost_latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Lost device=" << device.GetName()
                          << ", impl=" << &device.GetImpl();
                if (!lost_latch.HasBeenNotified()) {
                  lost_latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(discovered_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(radio_for_server.GetBluetoothAdapter().SetName("new_name"));
  EXPECT_TRUE(rename_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(radio_for_server.Disable());
  EXPECT_TRUE(lost_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_client.StopDiscovery(std::string(kServiceId1)));
}

TEST_F(BluetoothClassicTest, CanStartAcceptingConnections) {
  BluetoothRadio& radio_for_client = *radio_a_;
  BluetoothRadio& radio_for_server = *radio_b_;
  BluetoothClassic& bt_client = *bt_a_;
  BluetoothClassicInterface& bt_server = *bt_b_;

  EXPECT_TRUE(radio_for_client.IsEnabled());
  EXPECT_TRUE(radio_for_server.IsEnabled());

  EXPECT_TRUE(bt_server.TurnOnDiscoverability(std::string(kDeviceName)));
  EXPECT_EQ(radio_for_server.GetBluetoothAdapter().GetName(), kDeviceName);
  absl::Notification latch;
  BluetoothDevice discovered_device;
  EXPECT_TRUE(bt_client.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb =
              [&latch, &discovered_device](BluetoothDevice& device) {
                discovered_device = device;
                LOG(INFO) << "Discovered device=" << device.GetName()
                          << ",impl=" << &device.GetImpl();
                if (!latch.HasBeenNotified()) {
                  latch.Notify();
                }
              },
      }));
  EXPECT_TRUE(latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_TRUE(bt_server.TurnOffDiscoverability());
  EXPECT_TRUE(discovered_device.IsValid());
  EXPECT_TRUE(
      bt_server.StartAcceptingConnections(std::string(kServiceId1), {}));
  // Allow StartAcceptingConnections do something, before stopping it.
  // This is best effort, because no callbacks are invoked in this scenario.
  SystemClock::Sleep(kWaitDuration);
  EXPECT_TRUE(bt_server.StopAcceptingConnections(std::string(kServiceId1)));
  EXPECT_TRUE(bt_client.StopDiscovery(std::string(kServiceId1)));
}

TEST_F(BluetoothClassicTest, CheckDiscoveryingStatus) {
  BluetoothClassic& bluetooth_classic = *bt_a_;

  EXPECT_FALSE(bluetooth_classic.IsDiscovering(std::string(kServiceId1)));
  EXPECT_TRUE(bluetooth_classic.StartDiscovery(
      std::string(kServiceId1),
      {
          .device_discovered_cb = [](BluetoothDevice& device) {},
      }));
  EXPECT_TRUE(bluetooth_classic.IsDiscovering(std::string(kServiceId1)));
  EXPECT_TRUE(bluetooth_classic.StopDiscovery(std::string(kServiceId1)));
  EXPECT_FALSE(bluetooth_classic.IsDiscovering(std::string(kServiceId1)));
  EXPECT_FALSE(bluetooth_classic.StopDiscovery(std::string(kServiceId1)));
}

TEST_F(BluetoothClassicTest, GetMacAddress) {
  EXPECT_TRUE(bt_a_->GetAddress().IsSet());
  radio_a_->Disable();
  EXPECT_FALSE(bt_a_->GetAddress().IsSet());
}

TEST_F(BluetoothClassicTest, GetRemoteDevice) {
  EXPECT_EQ(bt_a_->GetRemoteDevice(radio_b_->GetBluetoothAdapter().GetAddress())
                .GetAddress(),
            radio_b_->GetBluetoothAdapter().GetAddress());
  radio_a_->Disable();
  EXPECT_FALSE(
      bt_a_->GetRemoteDevice(radio_b_->GetBluetoothAdapter().GetAddress())
          .IsValid());
}

TEST_F(BluetoothClassicTest, ConnectToEndpointSucceeds) {
  BluetoothClassic& bt_client = *bt_a_;
  BluetoothClassic& bt_server = *bt_b_;
  ClientProxy client;
  std::string service_id(kServiceId1);

  absl::Notification accept_latch;
  std::unique_ptr<EndpointChannel> channel_for_server;
  ASSERT_TRUE(
      bt_server
          .StartAcceptingConnections(
              service_id,
              [&](const std::string& service_id,
                  std::unique_ptr<EndpointChannel> channel) {
                channel_for_server = std::move(channel);
                accept_latch.Notify();
              },
              /*for_upgrade=*/false)
          .has_value());

  MacAddress server_mac = radio_b_->GetBluetoothAdapter().GetAddress();
  BluetoothDevice remote_device = bt_client.GetRemoteDevice(server_mac);
  ASSERT_TRUE(remote_device.IsValid());

  client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), service_id,
      location::nearby::proto::connections::Medium::BLUETOOTH,
      WebRtcState::kConnectable,
      BluetoothEndpointInfo{
          .bluetooth_device = remote_device,
          .mac_address = server_mac,
          .device_identity =
              BluetoothEndpointInfo::GetDeviceIdentity(remote_device),
      });
  EXPECT_EQ(bt_client.GetMedium(),
            location::nearby::proto::connections::Medium::BLUETOOTH);
  ConnectResult result = bt_client.ConnectToEndpoint(client, endpoint);

  EXPECT_TRUE(accept_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_EQ(result.status, Status{Status::kSuccess});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                DETAIL_SUCCESS);
  ASSERT_NE(result.endpoint_channel, nullptr);
  EXPECT_EQ(result.endpoint_channel->GetMedium(),
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_EQ(result.endpoint_channel->GetName(), "ABCD");

  EXPECT_TRUE(bt_server.StopAcceptingConnections(service_id));
}

TEST_F(BluetoothClassicTest, ConnectToEndpointReturnsErrorOnWrongEndpoint) {
  ClientProxy client;
  DiscoveredEndpoint wrong_endpoint(
      "ABCD", ByteArray("endpoint_info"), std::string(kServiceId1),
      location::nearby::proto::connections::Medium::BLUETOOTH,
      WebRtcState::kUnconnectable);

  ConnectResult result = bt_a_->ConnectToEndpoint(client, wrong_endpoint);
  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_EQ(result.status, Status{Status::kError});
  EXPECT_EQ(result.endpoint_channel, nullptr);
}

TEST_F(BluetoothClassicTest, ConnectToEndpointReturnsBluetoothErrorOnFailure) {
  ClientProxy client;
  MacAddress server_mac = radio_b_->GetBluetoothAdapter().GetAddress();
  BluetoothDevice remote_device = bt_a_->GetRemoteDevice(server_mac);
  ASSERT_TRUE(remote_device.IsValid());

  client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), std::string(kServiceId1),
      location::nearby::proto::connections::Medium::BLUETOOTH,
      WebRtcState::kUnconnectable,
      BluetoothEndpointInfo{
          .bluetooth_device = remote_device,
          .mac_address = server_mac,
          .device_identity =
              BluetoothEndpointInfo::GetDeviceIdentity(remote_device),
      });
  // Server is not accepting connections, so ConnectToEndpoint fails.
  ConnectResult result = bt_a_->ConnectToEndpoint(client, endpoint);
  EXPECT_EQ(result.medium,
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_EQ(result.status, Status{Status::kBluetoothError});
  EXPECT_EQ(result.operation_result_code,
            location::nearby::proto::connections::OperationResultCode::
                DEVICE_STATE_ERROR_UNFINISHED_UPGRADE_ATTEMPTS);
  EXPECT_EQ(result.endpoint_channel, nullptr);
}

TEST_F(BluetoothClassicTest, StartAndStopPcpAdvertising) {
  ClientProxy server_client;
  ClientProxy other_client;
  ClientProxy connecting_client;
  std::string service_id(kServiceId1);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});
  other_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                  {});

  const bool expect_legacy_ble =
      api::ImplementationPlatform::GetCurrentOS() == api::OSName::kChromeOS ||
      api::ImplementationPlatform::GetCurrentOS() == api::OSName::kLinux;

  bool legacy_start_called = false;
  std::string legacy_start_service_id;
  std::string legacy_start_endpoint_id;
  std::string legacy_start_fast_uuid;
  bool legacy_stop_called = false;
  std::string legacy_stop_service_id;

  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  ByteArray accepted_endpoint_info;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type accepted_device_type = NearbyDevice::Type::kUnknownDevice;

  // Clear legacy callbacks and destroy `bt_b_` (joining `accept_loops_runner_`)
  // before stack locals captured by callbacks unwind.
  absl::Cleanup cleanup_bt = [this] {
    if (bt_b_ != nullptr) {
      bt_b_->SetLegacyBleAdvertisingCallbacks(nullptr, nullptr);
      bt_b_.reset();
    }
  };

  bt_b_->SetLegacyBleAdvertisingCallbacks(
      [&legacy_start_called, &legacy_start_service_id,
       &legacy_start_endpoint_id, &legacy_start_fast_uuid](
          const std::string& cb_service_id,
          const std::string& cb_local_endpoint_id,
          const std::string& cb_fast_uuid) {
        legacy_start_called = true;
        legacy_start_service_id = cb_service_id;
        legacy_start_endpoint_id = cb_local_endpoint_id;
        legacy_start_fast_uuid = cb_fast_uuid;
        return true;
      },
      [&legacy_stop_called, &legacy_stop_service_id](
          const std::string& cb_service_id) {
        legacy_stop_called = true;
        legacy_stop_service_id = cb_service_id;
      });

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
      .web_rtc_state = WebRtcState::kConnectable,
      .device_type = NearbyDevice::Type::kPresenceDevice,
  };
  ErrorOr<location::nearby::proto::connections::Medium> start_result =
      bt_b_->StartPcpAdvertising(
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
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_TRUE(bt_b_->IsAcceptingConnections(service_id));
  EXPECT_EQ(legacy_start_called, expect_legacy_ble);
  if (expect_legacy_ble) {
    EXPECT_EQ(legacy_start_service_id, service_id);
    EXPECT_EQ(legacy_start_endpoint_id, "ABCD");
    EXPECT_TRUE(legacy_start_fast_uuid.empty());
  }

  BluetoothDeviceName advertised_name(
      radio_b_->GetBluetoothAdapter().GetName());
  ASSERT_TRUE(advertised_name.IsValid());
  EXPECT_EQ(advertised_name.GetVersion(), BluetoothDeviceName::Version::kV1);
  EXPECT_EQ(advertised_name.GetPcp(), Pcp::kP2pCluster);
  EXPECT_EQ(advertised_name.GetEndpointId(), "ABCD");
  EXPECT_EQ(advertised_name.GetServiceIdHash(),
            Utils::Sha256Hash(service_id,
                              BluetoothDeviceName::kServiceIdHashLength));
  EXPECT_EQ(advertised_name.GetEndpointInfo(), ByteArray("endpoint_info"));
  EXPECT_EQ(advertised_name.GetWebRtcState(), WebRtcState::kConnectable);

  MacAddress server_mac = bt_b_->GetAddress();
  BluetoothDevice remote_device = bt_a_->GetRemoteDevice(server_mac);
  ASSERT_TRUE(remote_device.IsValid());
  connecting_client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), service_id,
      location::nearby::proto::connections::Medium::BLUETOOTH,
      WebRtcState::kConnectable,
      BluetoothEndpointInfo{
          .bluetooth_device = remote_device,
          .mac_address = server_mac,
          .device_identity =
              BluetoothEndpointInfo::GetDeviceIdentity(remote_device),
      });
  ConnectResult connect_result =
      bt_a_->ConnectToEndpoint(connecting_client, endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_endpoint_info, ByteArray(accepted_channel->GetName()));
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_EQ(accepted_device_type, NearbyDevice::Type::kPresenceDevice);

  // Stopping with a different client does not stop legacy BLE or
  // discoverability, though it stops accepting connections for the service_id.
  bt_b_->StopPcpAdvertising(other_client);
  EXPECT_FALSE(legacy_stop_called);
  EXPECT_EQ(radio_b_->GetBluetoothAdapter().GetScanMode(),
            BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));

  bt_b_->StopPcpAdvertising(server_client);
  EXPECT_EQ(legacy_stop_called, expect_legacy_ble);
  if (expect_legacy_ble) {
    EXPECT_EQ(legacy_stop_service_id, service_id);
  }
  EXPECT_EQ(radio_b_->GetBluetoothAdapter().GetName(), "Device-B");
  EXPECT_NE(radio_b_->GetBluetoothAdapter().GetScanMode(),
            BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));
}

TEST_F(BluetoothClassicTest, StartPcpAdvertisingRevertsWhenLegacyBleFails) {
  ClientProxy server_client;
  std::string service_id(kServiceId1);
  server_client.StartedAdvertising(service_id, Strategy::kP2pCluster, {}, {},
                                   {});
  bt_b_->SetLegacyBleAdvertisingCallbacks(
      [](const std::string&, const std::string&, const std::string&) {
        return false;
      },
      [](const std::string&) {});

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      bt_b_->StartPcpAdvertising(server_client, params, NoOpIncomingCallback());
  ASSERT_TRUE(result.has_value());
  const bool expect_legacy_ble =
      api::ImplementationPlatform::GetCurrentOS() == api::OSName::kChromeOS ||
      api::ImplementationPlatform::GetCurrentOS() == api::OSName::kLinux;
  if (expect_legacy_ble) {
    EXPECT_EQ(result.value(),
              location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM);
    EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));
    EXPECT_NE(radio_b_->GetBluetoothAdapter().GetScanMode(),
              BluetoothAdapter::ScanMode::kConnectableDiscoverable);
  } else {
    EXPECT_EQ(result.value(),
              location::nearby::proto::connections::Medium::BLUETOOTH);
    EXPECT_TRUE(bt_b_->IsAcceptingConnections(service_id));
    EXPECT_EQ(radio_b_->GetBluetoothAdapter().GetScanMode(),
              BluetoothAdapter::ScanMode::kConnectableDiscoverable);
    bt_b_->StopPcpAdvertising(server_client);
    EXPECT_NE(radio_b_->GetBluetoothAdapter().GetScanMode(),
              BluetoothAdapter::ScanMode::kConnectableDiscoverable);
    EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));
  }
}

TEST_F(BluetoothClassicTest, StartPcpAdvertisingFailsWithInvalidDeviceName) {
  ClientProxy server_client;
  std::string service_id(kServiceId1);
  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "INVALID_TOO_LONG",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      bt_b_->StartPcpAdvertising(server_client, params, NoOpIncomingCallback());
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_BLUETOOTH_ADVERTISE_TO_BYTES_FAILURE);
  EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));
}

TEST_F(BluetoothClassicTest,
       StartPcpAdvertisingFailsWhenStartAcceptingConnectionsFails) {
  ClientProxy server_client;
  PcpAdvertisingParams params{
      .service_id = "",
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      bt_b_->StartPcpAdvertising(server_client, params, NoOpIncomingCallback());
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                NEARBY_LOCAL_CLIENT_STATE_WRONG);
  EXPECT_FALSE(bt_b_->IsAcceptingConnections(""));
}

TEST_F(BluetoothClassicTest,
       StartPcpAdvertisingRollsBackWhenTurnOnDiscoverabilityFails) {
  ClientProxy server_client;
  std::string service_id(kServiceId1);
  // Already discoverable, so TurnOnDiscoverability fails with
  // CONNECTIVITY_BLUETOOTH_SCAN_FAILURE and rolls back the accept loop.
  ASSERT_TRUE(bt_b_->TurnOnDiscoverability("existing_device").has_value());

  PcpAdvertisingParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> result =
      bt_b_->StartPcpAdvertising(server_client, params, NoOpIncomingCallback());
  ASSERT_TRUE(result.has_error());
  EXPECT_EQ(result.error().operation_result_code().value(),
            location::nearby::proto::connections::OperationResultCode::
                CONNECTIVITY_BLUETOOTH_SCAN_FAILURE);
  EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));
  EXPECT_TRUE(bt_b_->TurnOffDiscoverability());
}

TEST_F(BluetoothClassicTest, IsListeningAllowedMatchesOptions) {
  v3::ConnectionListeningOptions options;
  options.enable_bluetooth_listening = true;
  EXPECT_TRUE(bt_a_->IsListeningAllowed(options));
  options.enable_bluetooth_listening = false;
  EXPECT_FALSE(bt_a_->IsListeningAllowed(options));
}

TEST_F(BluetoothClassicTest, StartAndStopPcpListening) {
  absl::Notification incoming_latch;
  ClientProxy* accepted_client = nullptr;
  ByteArray accepted_endpoint_info;
  std::unique_ptr<EndpointChannel> accepted_channel;
  location::nearby::proto::connections::Medium accepted_medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  NearbyDevice::Type accepted_device_type = NearbyDevice::Type::kUnknownDevice;

  BluetoothClassic& bt_client = *bt_a_;
  BluetoothClassic& bt_server = *bt_b_;
  ClientProxy server_client;
  ClientProxy connecting_client;
  absl::Cleanup cleanup_bt = [this] { bt_b_.reset(); };
  std::string service_id(kServiceId1);
  v3::ConnectionListeningOptions options;
  options.enable_bluetooth_listening = true;
  options.listening_endpoint_type = NearbyDevice::Type::kPresenceDevice;
  server_client.StartedListeningForIncomingConnections(
      service_id, Strategy::kP2pCluster, {}, options);

  PcpListeningParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
      .options = options,
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      start_result = bt_server.StartPcpListening(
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
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_TRUE(bt_server.IsAcceptingConnections(service_id));

  // Duplicate start while already accepting returns nullopt.
  EXPECT_EQ(
      bt_server.StartPcpListening(server_client, params, NoOpIncomingCallback()),
      std::nullopt);

  MacAddress server_mac = radio_b_->GetBluetoothAdapter().GetAddress();
  BluetoothDevice remote_device = bt_client.GetRemoteDevice(server_mac);
  ASSERT_TRUE(remote_device.IsValid());
  connecting_client.AddCancellationFlag("ABCD");
  DiscoveredEndpoint endpoint(
      "ABCD", ByteArray("endpoint_info"), service_id,
      location::nearby::proto::connections::Medium::BLUETOOTH,
      WebRtcState::kUnconnectable,
      BluetoothEndpointInfo{
          .bluetooth_device = remote_device,
          .mac_address = server_mac,
          .device_identity =
              BluetoothEndpointInfo::GetDeviceIdentity(remote_device),
      });
  ConnectResult connect_result =
      bt_client.ConnectToEndpoint(connecting_client, endpoint);
  EXPECT_EQ(connect_result.status, Status{Status::kSuccess});
  ASSERT_NE(connect_result.endpoint_channel, nullptr);

  ASSERT_TRUE(incoming_latch.WaitForNotificationWithTimeout(kWaitDuration));
  EXPECT_EQ(accepted_client, &server_client);
  ASSERT_NE(accepted_channel, nullptr);
  EXPECT_EQ(accepted_endpoint_info, ByteArray(accepted_channel->GetName()));
  EXPECT_EQ(accepted_medium,
            location::nearby::proto::connections::Medium::BLUETOOTH);
  EXPECT_EQ(accepted_device_type, NearbyDevice::Type::kPresenceDevice);

  connect_result.endpoint_channel->Close();
  accepted_channel->Close();
  bt_server.StopPcpListening(server_client);
  EXPECT_FALSE(bt_server.IsAcceptingConnections(service_id));
}

TEST_F(BluetoothClassicTest, StartPcpListeningReturnsErrorWhenRadioDisabled) {
  ASSERT_TRUE(radio_b_->Disable());
  ClientProxy server_client;
  std::string service_id(kServiceId1);
  PcpListeningParams params{
      .service_id = service_id,
      .local_endpoint_id = "ABCD",
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>> result =
      bt_b_->StartPcpListening(server_client, params, NoOpIncomingCallback());
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->has_error());
  EXPECT_EQ(result->error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                DEVICE_STATE_RADIO_ENABLING_FAILURE);
  EXPECT_FALSE(bt_b_->IsAcceptingConnections(service_id));
}

#endif  // !defined(__APPLE__)

// Verifies that BluetoothClassicStub reports all operations as unavailable via
// BluetoothClassicInterface.
#if defined(__APPLE__)
TEST(BluetoothClassicAppleTest, IsStubbedOnApple) {
  BluetoothRadio radio;
  std::unique_ptr<BluetoothClassicInterface> bluetooth_ptr =
      CreateBluetoothClassic(radio);
  ASSERT_NE(bluetooth_ptr, nullptr);
  BluetoothClassicInterface& bluetooth = *bluetooth_ptr;

  EXPECT_FALSE(bluetooth.IsAvailable());
  EXPECT_FALSE(bluetooth.IsMediumValid());
  EXPECT_FALSE(bluetooth.IsAdapterValid());
  EXPECT_FALSE(bluetooth.TurnOffDiscoverability());
  EXPECT_FALSE(bluetooth.StopDiscovery("service_id"));
  bluetooth.StopAllDiscovery();
  EXPECT_FALSE(bluetooth.IsDiscovering("service_id"));
  EXPECT_FALSE(bluetooth.IsAcceptingConnections("service_id"));
  EXPECT_FALSE(bluetooth.StopAcceptingConnections("service_id"));
  EXPECT_FALSE(bluetooth.GetAddress().IsSet());
  EXPECT_EQ(bluetooth.CreateBwuHandler(nullptr), nullptr);

  BluetoothDevice remote_device = bluetooth.GetRemoteDevice(MacAddress());
  EXPECT_FALSE(remote_device.IsValid());

  CancellationFlag cancellation_flag;
  ErrorOr<std::unique_ptr<EndpointChannel>> channel =
      bluetooth.Connect(remote_device, "service_id", "local_service_id",
                        "channel_name", &cancellation_flag);
  ASSERT_TRUE(channel.has_error());
  EXPECT_EQ(channel.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE);

  ErrorOr<bool> discoverability =
      bluetooth.TurnOnDiscoverability("test_device");
  ASSERT_TRUE(discoverability.has_error());
  EXPECT_EQ(discoverability.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE);

  ErrorOr<bool> discovery = bluetooth.StartDiscovery("service_id", {});
  ASSERT_TRUE(discovery.has_error());
  EXPECT_EQ(discovery.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE);

  ErrorOr<bool> accepting =
      bluetooth.StartAcceptingConnections("service_id", {});
  ASSERT_TRUE(accepting.has_error());
  EXPECT_EQ(accepting.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE);

  ClientProxy client;
  PcpAdvertisingParams pcp_params{
      .service_id = "service_id",
      .local_endpoint_id = "ABCD",
      .local_endpoint_info = ByteArray("endpoint_info"),
      .pcp = Pcp::kP2pCluster,
  };
  ErrorOr<location::nearby::proto::connections::Medium> pcp_advertise_result =
      bluetooth.StartPcpAdvertising(client, pcp_params, NoOpIncomingCallback());
  ASSERT_TRUE(pcp_advertise_result.has_error());
  EXPECT_EQ(pcp_advertise_result.error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE);
  bluetooth.StopPcpAdvertising(client);

  v3::ConnectionListeningOptions listening_options;
  listening_options.enable_bluetooth_listening = true;
  EXPECT_TRUE(bluetooth.IsListeningAllowed(listening_options));
  listening_options.enable_bluetooth_listening = false;
  EXPECT_FALSE(bluetooth.IsListeningAllowed(listening_options));

  PcpListeningParams listening_params{
      .service_id = "service_id",
      .local_endpoint_id = "ABCD",
  };
  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
      pcp_listen_result = bluetooth.StartPcpListening(client, listening_params,
                                                      NoOpIncomingCallback());
  ASSERT_TRUE(pcp_listen_result.has_value());
  ASSERT_TRUE(pcp_listen_result->has_error());
  EXPECT_EQ(pcp_listen_result->error().operation_result_code(),
            location::nearby::proto::connections::OperationResultCode::
                MEDIUM_UNAVAILABLE_BLUETOOTH_NOT_AVAILABLE);
  bluetooth.StopPcpListening(client);
}
#endif  // defined(__APPLE__)

}  // namespace
}  // namespace nearby::connections
