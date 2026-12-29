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

#include "connections/medium_selector.h"

#include "gtest/gtest.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

TEST(BooleanMediumSelectorTest, IsAllowedReturnsFalseWhenAllDisabled) {
  constexpr BooleanMediumSelector selector;
  EXPECT_FALSE(selector.IsAllowed(Medium::AWDL));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_LAN));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_AWARE_R4));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_AWARE));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_DIRECT));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_HOTSPOT));
  EXPECT_FALSE(selector.IsAllowed(Medium::WEB_RTC));
  EXPECT_FALSE(selector.IsAllowed(Medium::WEB_RTC_NON_CELLULAR));
  EXPECT_FALSE(selector.IsAllowed(Medium::BLUETOOTH));
  EXPECT_FALSE(selector.IsAllowed(Medium::BLE));
  EXPECT_FALSE(selector.IsAllowed(Medium::UNKNOWN_MEDIUM));
  EXPECT_FALSE(selector.IsAllowed(Medium::USB));
}

TEST(BooleanMediumSelectorTest, IsAllowedReturnsTrueForEachEnabledMedium) {
  BooleanMediumSelector all_enabled = BooleanMediumSelector().SetAll(true);
  all_enabled.web_rtc_no_cellular = true;
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::AWDL));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WIFI_LAN));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WIFI_AWARE_R4));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WIFI_AWARE));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WIFI_DIRECT));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WIFI_HOTSPOT));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WEB_RTC));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::WEB_RTC_NON_CELLULAR));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::BLUETOOTH));
  EXPECT_TRUE(all_enabled.IsAllowed(Medium::BLE));
  // Unhandled mediums always return false even when SetAll(true).
  EXPECT_FALSE(all_enabled.IsAllowed(Medium::UNKNOWN_MEDIUM));
  EXPECT_FALSE(all_enabled.IsAllowed(Medium::USB));
}

TEST(BooleanMediumSelectorTest, IsAllowedMatchesIndividualFields) {
  BooleanMediumSelector selector;
  selector.awdl = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::AWDL));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_LAN));

  selector = BooleanMediumSelector();
  selector.wifi_lan = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WIFI_LAN));
  EXPECT_FALSE(selector.IsAllowed(Medium::AWDL));

  selector = BooleanMediumSelector();
  selector.wifi_aware_r4 = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WIFI_AWARE_R4));
  EXPECT_FALSE(selector.IsAllowed(Medium::WIFI_AWARE));

  selector = BooleanMediumSelector();
  selector.wifi_aware = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WIFI_AWARE));
  EXPECT_TRUE(selector.IsAllowed(Medium::WIFI_AWARE_R4));

  selector = BooleanMediumSelector();
  selector.wifi_direct = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WIFI_DIRECT));

  selector = BooleanMediumSelector();
  selector.wifi_hotspot = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WIFI_HOTSPOT));

  selector = BooleanMediumSelector();
  selector.web_rtc = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WEB_RTC));
  EXPECT_FALSE(selector.IsAllowed(Medium::WEB_RTC_NON_CELLULAR));

  selector = BooleanMediumSelector();
  selector.web_rtc_no_cellular = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::WEB_RTC_NON_CELLULAR));
  EXPECT_FALSE(selector.IsAllowed(Medium::WEB_RTC));

  selector = BooleanMediumSelector();
  selector.bluetooth = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::BLUETOOTH));
  EXPECT_FALSE(selector.IsAllowed(Medium::BLE));

  selector = BooleanMediumSelector();
  selector.ble = true;
  EXPECT_TRUE(selector.IsAllowed(Medium::BLE));
  EXPECT_FALSE(selector.IsAllowed(Medium::BLUETOOTH));
}

}  // namespace
}  // namespace nearby::connections
