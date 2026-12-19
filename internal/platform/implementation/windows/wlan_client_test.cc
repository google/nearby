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

#include "internal/platform/implementation/windows/wlan_client.h"

#include <cstddef>
#include <vector>

#include "gtest/gtest.h"

namespace nearby::windows {

class WlanClientTest : public ::testing::Test {
 protected:
  std::vector<WlanClient::InterfaceInfo> PopulateInterfaceInfos(
      PWLAN_INTERFACE_INFO_LIST interfaces) const {
    return wlan_client_.PopulateInterfaceInfos(interfaces);
  }

  static bool IsRadioOn(const WLAN_RADIO_STATE& radio_state,
                        DWORD data_size = sizeof(WLAN_RADIO_STATE)) {
    return WlanClient::IsRadioOn(radio_state, data_size);
  }

  WlanClient wlan_client_;
};

TEST_F(WlanClientTest, Initialize) {
  // Forge machines don't have wifi.
  EXPECT_FALSE(wlan_client_.Initialize());
  EXPECT_EQ(wlan_client_.GetHandle(), nullptr);
}

TEST_F(WlanClientTest, PopulateInterfaceInfos) {
  int num_of_items = 3;
  PWLAN_INTERFACE_INFO_LIST interfaces =
      reinterpret_cast<PWLAN_INTERFACE_INFO_LIST>(
          ::WlanAllocateMemory(sizeof(WLAN_INTERFACE_INFO_LIST) +
                               num_of_items * sizeof(WLAN_INTERFACE_INFO)));
  interfaces->dwNumberOfItems = num_of_items;
  interfaces->InterfaceInfo[0].isState = wlan_interface_state_connected;
  interfaces->InterfaceInfo[1].isState = wlan_interface_state_not_ready;
  interfaces->InterfaceInfo[2].isState = wlan_interface_state_disconnected;
  std::vector<WlanClient::InterfaceInfo> interface_infos =
      PopulateInterfaceInfos(interfaces);
  EXPECT_EQ(interface_infos.size(), 3);
  EXPECT_TRUE(interface_infos[0].connected);
  EXPECT_TRUE(interface_infos[0].ready);
  EXPECT_FALSE(interface_infos[1].connected);
  EXPECT_FALSE(interface_infos[1].ready);
  EXPECT_FALSE(interface_infos[2].connected);
  EXPECT_TRUE(interface_infos[2].ready);
  ::WlanFreeMemory(interfaces);
}

TEST_F(WlanClientTest, IsRadioOn) {
  WLAN_RADIO_STATE radio_state{};
  radio_state.dwNumberOfPhys = 0;
  EXPECT_FALSE(IsRadioOn(radio_state));

  radio_state.dwNumberOfPhys = 1;
  radio_state.PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_off;
  radio_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
  EXPECT_FALSE(IsRadioOn(radio_state));

  radio_state.PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_on;
  radio_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_off;
  EXPECT_FALSE(IsRadioOn(radio_state));

  radio_state.PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_on;
  radio_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
  EXPECT_TRUE(IsRadioOn(radio_state));

  radio_state.dwNumberOfPhys = 2;
  radio_state.PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_off;
  radio_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
  radio_state.PhyRadioState[1].dot11SoftwareRadioState = dot11_radio_state_on;
  radio_state.PhyRadioState[1].dot11HardwareRadioState = dot11_radio_state_on;
  EXPECT_TRUE(IsRadioOn(radio_state));

  // Truncated buffer containing only the first (off) PHY must not read PHY 1.
  EXPECT_FALSE(
      IsRadioOn(radio_state, offsetof(WLAN_RADIO_STATE, PhyRadioState) +
                                 sizeof(WLAN_PHY_RADIO_STATE)));
  // Buffer smaller than the PhyRadioState array header returns false.
  EXPECT_FALSE(
      IsRadioOn(radio_state, offsetof(WLAN_RADIO_STATE, PhyRadioState) - 1));

  // Unknown radio state is treated as not off.
  WLAN_RADIO_STATE unknown_radio_state{};
  unknown_radio_state.dwNumberOfPhys = 1;
  unknown_radio_state.PhyRadioState[0].dot11SoftwareRadioState =
      dot11_radio_state_unknown;
  unknown_radio_state.PhyRadioState[0].dot11HardwareRadioState =
      dot11_radio_state_unknown;
  EXPECT_TRUE(IsRadioOn(unknown_radio_state));

  // dwNumberOfPhys exceeding WLAN_MAX_PHY_INDEX is clamped safely without
  // reading past PhyRadioState[WLAN_MAX_PHY_INDEX - 1].
  WLAN_RADIO_STATE all_off_state{};
  all_off_state.dwNumberOfPhys = WLAN_MAX_PHY_INDEX + 10;
  for (DWORD i = 0; i < WLAN_MAX_PHY_INDEX; ++i) {
    all_off_state.PhyRadioState[i].dot11SoftwareRadioState =
        dot11_radio_state_off;
    all_off_state.PhyRadioState[i].dot11HardwareRadioState =
        dot11_radio_state_off;
  }
  EXPECT_FALSE(IsRadioOn(all_off_state, sizeof(WLAN_RADIO_STATE) + 1024));
}

TEST_F(WlanClientTest, UninitializedHasReadyWifiInterfaceReturnsFalse) {
  EXPECT_FALSE(wlan_client_.HasReadyWifiInterface());
}

}  // namespace nearby::windows
