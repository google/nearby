// Copyright 2024 Google LLC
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

#include "connections/implementation/mediums/ble/instant_on_lost_manager.h"

#include <list>
#include <memory>
#include <string>

#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/escaping.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/implementation/mediums/ble/ble_utils.h"
#include "connections/implementation/mediums/ble/instant_on_lost_advertisement.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/platform.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/thread_checker.h"

namespace nearby {
namespace connections {
namespace mediums {
namespace {

constexpr absl::string_view kServiceIdA = "A";
constexpr absl::string_view kServiceIdB = "B";
constexpr absl::string_view kServiceIdC = "C";
constexpr absl::string_view kData1 = "\x01\x02\x03";
constexpr absl::string_view kData2 = "\x04\x05\x06";
constexpr absl::string_view kData3 = "\x07\x08\x09";
constexpr absl::string_view kData4 = "\x10\x11\x12";
constexpr absl::string_view kData5 = "\x13\x14\x15";
constexpr absl::string_view kData6 = "\x16\x17\x18";

constexpr absl::Duration kOnLostAdvertisingDuration = absl::Milliseconds(2100);

class InstantOnLostManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    MediumEnvironment::Instance().SetBleExtendedAdvertisementsAvailable(true);
    instant_on_lost_manager_ = std::make_unique<InstantOnLostManager>();
  }

  void TearDown() override { instant_on_lost_manager_->Shutdown(); }

  InstantOnLostManager& instant_on_lost_manager() {
    return *instant_on_lost_manager_;
  }

 private:
  std::unique_ptr<InstantOnLostManager> instant_on_lost_manager_;
};

TEST_F(InstantOnLostManagerTest, StartOnLostAdvertisingAfterStopAdvertising) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  absl::SleepFor(kOnLostAdvertisingDuration);
  EXPECT_FALSE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
}

TEST_F(InstantOnLostManagerTest, NoOnLostAdvertisingWhenAdvertiseAgain) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  EXPECT_FALSE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
}

TEST_F(InstantOnLostManagerTest, MultipleAdvertisingOnSameServiceId) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 1);
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData2.data(), kData2.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 2);
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData3.data(), kData3.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 3);
}

TEST_F(InstantOnLostManagerTest, MaximumOnLostHashesInOnLostAdvertising) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData2.data(), kData2.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData3.data(), kData3.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdB), ByteArray(kData4.data(), kData4.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdB));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdB), ByteArray(kData5.data(), kData5.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdB));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdC), ByteArray(kData6.data(), kData6.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdC));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 5);
}

TEST_F(InstantOnLostManagerTest, ShutdownMultipleTimes) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  EXPECT_TRUE(instant_on_lost_manager().Shutdown());
  EXPECT_FALSE(instant_on_lost_manager().Shutdown());
}

TEST_F(InstantOnLostManagerTest, AdvertisingOnShutdownManager) {
  instant_on_lost_manager().Shutdown();
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_FALSE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
}

TEST_F(InstantOnLostManagerTest, RemoveExpiredOnLostAdvertisement) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 1);
  absl::SleepFor(absl::Milliseconds(1050));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData2.data(), kData2.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 2);
  absl::SleepFor(absl::Milliseconds(1050));
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData3.data(), kData3.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 2);
}

TEST_F(InstantOnLostManagerTest, AppleMaxHashCountFitsMacOsLocalNameLimit) {
  int apple_max =
      InstantOnLostManager::GetMaxAdvertisingOnLostHashCount(api::OSName::kApple);
  EXPECT_EQ(apple_max, 3);
  EXPECT_EQ(InstantOnLostManager::GetMaxAdvertisingOnLostHashCount(
                api::OSName::kLinux),
            InstantOnLostAdvertisement::kMaxHashCount);

  InstantOnLostManager apple_manager(apple_max);
  apple_manager.OnAdvertisingStarted(std::string(kServiceIdA),
                                     ByteArray(kData1.data(), kData1.size()));
  apple_manager.OnAdvertisingStopped(std::string(kServiceIdA));
  apple_manager.OnAdvertisingStarted(std::string(kServiceIdA),
                                     ByteArray(kData2.data(), kData2.size()));
  apple_manager.OnAdvertisingStopped(std::string(kServiceIdA));
  apple_manager.OnAdvertisingStarted(std::string(kServiceIdA),
                                     ByteArray(kData3.data(), kData3.size()));
  apple_manager.OnAdvertisingStopped(std::string(kServiceIdA));
  apple_manager.OnAdvertisingStarted(std::string(kServiceIdB),
                                     ByteArray(kData4.data(), kData4.size()));
  apple_manager.OnAdvertisingStopped(std::string(kServiceIdB));

  std::list<std::string> hashes = apple_manager.GetOnLostHashesForTesting();
  EXPECT_EQ(hashes.size(), 3);
  absl::StatusOr<InstantOnLostAdvertisement> on_lost_adv =
      InstantOnLostAdvertisement::CreateFromHashes(hashes);
  ASSERT_TRUE(on_lost_adv.ok());
  std::string encoded = absl::WebSafeBase64Escape(on_lost_adv->ToBytes());
  EXPECT_LE(encoded.size(), 20);
  apple_manager.Shutdown();
}

TEST_F(InstantOnLostManagerTest, ClampsInvalidMaxOnLostHashCount) {
  const std::string kServiceIdA = "service_a";
  const std::string kServiceIdB = "service_b";
  const std::string kData1 = "adv_payload_01";
  const std::string kData2 = "adv_payload_02";

  // 0 clamps to 1 (no pop_front UB on empty list).
  InstantOnLostManager zero_manager(/*max_on_lost_hash_count=*/0);
  zero_manager.OnAdvertisingStarted(kServiceIdA, ByteArray(kData1.data(), kData1.size()));
  zero_manager.OnAdvertisingStopped(kServiceIdA);
  zero_manager.OnAdvertisingStarted(kServiceIdB, ByteArray(kData2.data(), kData2.size()));
  zero_manager.OnAdvertisingStopped(kServiceIdB);
  EXPECT_EQ(zero_manager.GetOnLostHashesForTesting().size(), 1);
  zero_manager.Shutdown();

  // Negative value also clamps to 1.
  InstantOnLostManager neg_manager(/*max_on_lost_hash_count=*/-5);
  neg_manager.OnAdvertisingStarted(kServiceIdA, ByteArray(kData1.data(), kData1.size()));
  neg_manager.OnAdvertisingStopped(kServiceIdA);
  neg_manager.OnAdvertisingStarted(kServiceIdB, ByteArray(kData2.data(), kData2.size()));
  neg_manager.OnAdvertisingStopped(kServiceIdB);
  EXPECT_EQ(neg_manager.GetOnLostHashesForTesting().size(), 1);
  neg_manager.Shutdown();
}

}  // namespace

class InstantOnLostManagerTestPeer {
 public:
  static bool HasAdvertisingSession(InstantOnLostManager& manager) {
    absl::Notification done;
    bool has_session = false;
    manager.RunOnInstantOnLostThread("HasSession", [&]() {
      NEARBY_DCHECK_ON_EXECUTOR(manager.service_thread_);
      has_session = manager.advertising_session_ != nullptr;
      done.Notify();
    });
    done.WaitForNotification();
    return has_session;
  }

  static void ReplaceAdvertisingSession(
      InstantOnLostManager& manager,
      std::unique_ptr<api::ble::BleMedium::AdvertisingSession> session) {
    absl::Notification done;
    manager.RunOnInstantOnLostThread(
        "ReplaceSession",
        [&manager, session = std::move(session), &done]() mutable {
          NEARBY_DCHECK_ON_EXECUTOR(manager.service_thread_);
          manager.advertising_session_ = std::move(session);
          done.Notify();
        });
    done.WaitForNotification();
  }

  static bool CallStopOnLostAdvertising(InstantOnLostManager& manager) {
    absl::Notification done;
    bool stopped = false;
    manager.RunOnInstantOnLostThread("CallStop", [&]() {
      NEARBY_DCHECK_ON_EXECUTOR(manager.service_thread_);
      stopped = manager.StopOnLostAdvertising();
      done.Notify();
    });
    done.WaitForNotification();
    return stopped;
  }
};

namespace {

TEST_F(InstantOnLostManagerTest,
       UsesRaiiAdvertisingSessionStopAndHandlesFailurePaths) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  EXPECT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_TRUE(
      InstantOnLostManagerTestPeer::HasAdvertisingSession(
          instant_on_lost_manager()));

  // Inject an AdvertisingSession whose stop_advertising() fails, verify it is
  // invoked, returns false, and resets advertising_session_.
  int stop_calls = 0;
  InstantOnLostManagerTestPeer::ReplaceAdvertisingSession(
      instant_on_lost_manager(),
      std::make_unique<api::ble::BleMedium::AdvertisingSession>(
          api::ble::BleMedium::AdvertisingSession{
              .stop_advertising =
                  [&stop_calls]() {
                    ++stop_calls;
                    return absl::InternalError("stop failed");
                  },
          }));
  EXPECT_FALSE(InstantOnLostManagerTestPeer::CallStopOnLostAdvertising(
      instant_on_lost_manager()));
  EXPECT_EQ(stop_calls, 1);
  EXPECT_FALSE(
      InstantOnLostManagerTestPeer::HasAdvertisingSession(
          instant_on_lost_manager()));

  // When extended advertising is unavailable on a BleMedium,
  // OnAdvertisingStopped fails to start on-lost advertising.
  MediumEnvironment::Instance().SetBleExtendedAdvertisementsAvailable(false);
  InstantOnLostManager no_ext_manager;
  no_ext_manager.OnAdvertisingStarted(
      std::string(kServiceIdB), ByteArray(kData2.data(), kData2.size()));
  no_ext_manager.OnAdvertisingStopped(std::string(kServiceIdB));
  EXPECT_FALSE(no_ext_manager.IsOnLostAdvertisingForTesting());
  no_ext_manager.Shutdown();
  MediumEnvironment::Instance().SetBleExtendedAdvertisementsAvailable(true);
}

TEST_F(InstantOnLostManagerTest, B13PreemptOnLostAdvertisingStopsAndClears) {
  instant_on_lost_manager().OnAdvertisingStarted(
      std::string(kServiceIdA), ByteArray(kData1.data(), kData1.size()));
  instant_on_lost_manager().OnAdvertisingStopped(std::string(kServiceIdA));
  ASSERT_TRUE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  ASSERT_EQ(instant_on_lost_manager().GetOnLostHashesForTesting().size(), 1u);

  EXPECT_TRUE(instant_on_lost_manager().PreemptOnLostAdvertising());
  EXPECT_FALSE(instant_on_lost_manager().IsOnLostAdvertisingForTesting());
  EXPECT_TRUE(instant_on_lost_manager().GetOnLostHashesForTesting().empty());
}

}  // namespace
}  // namespace mediums
}  // namespace connections
}  // namespace nearby
