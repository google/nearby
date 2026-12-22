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

#include "internal/platform/implementation/windows/wifi_hotspot_native.h"

// clang-format off
#include <windows.h>
#include <wlanapi.h>
#include <cguid.h>
// clang-format on

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "internal/platform/implementation/windows/wlan_client.h"

namespace nearby::windows {

class WifiHotspotNativeTest : public ::testing::Test {
 protected:
  static WifiHotspotNative CreateWifiHotspotNative(
      WlanClient::WlanApi wlan_api) {
    return WifiHotspotNative(std::move(wlan_api));
  }
};

namespace {

constexpr GUID kGuid1 = {
    0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0, 1}};
constexpr GUID kGuid2 = {
    0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0, 2}};
constexpr GUID kGuid3 = {
    0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0, 3}};
constexpr GUID kGuid4 = {
    0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0, 4}};

HANDLE MakeFakeHandle(std::uintptr_t value) {
  return reinterpret_cast<HANDLE>(value);
}

PWLAN_INTERFACE_INFO_LIST AllocateInterfaceList(
    const std::vector<std::pair<GUID, WLAN_INTERFACE_STATE>>& entries) {
  size_t alloc_size = sizeof(WLAN_INTERFACE_INFO_LIST) +
                      entries.size() * sizeof(WLAN_INTERFACE_INFO);
  auto* list = reinterpret_cast<PWLAN_INTERFACE_INFO_LIST>(
      ::WlanAllocateMemory(alloc_size));
  std::memset(list, 0, alloc_size);
  list->dwNumberOfItems = entries.size();
  for (size_t i = 0; i < entries.size(); ++i) {
    list->InterfaceInfo[i].InterfaceGuid = entries[i].first;
    list->InterfaceInfo[i].isState = entries[i].second;
  }
  return list;
}

WLAN_RADIO_STATE* AllocateRadioState(DOT11_RADIO_STATE software_state,
                                     DOT11_RADIO_STATE hardware_state) {
  auto* state = static_cast<WLAN_RADIO_STATE*>(
      ::WlanAllocateMemory(sizeof(WLAN_RADIO_STATE)));
  std::memset(state, 0, sizeof(WLAN_RADIO_STATE));
  state->dwNumberOfPhys = 1;
  state->PhyRadioState[0].dot11SoftwareRadioState = software_state;
  state->PhyRadioState[0].dot11HardwareRadioState = hardware_state;
  return state;
}

TEST_F(WifiHotspotNativeTest, ReturnsNullWhenInitializeFails) {
  int enum_calls = 0;

  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [](DWORD, PVOID, PDWORD, PHANDLE) -> DWORD {
        return ERROR_SERVICE_NOT_ACTIVE;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .enum_interfaces = [&enum_calls](HANDLE, PVOID,
                                       PWLAN_INTERFACE_INFO_LIST*) -> DWORD {
        ++enum_calls;
        return ERROR_SUCCESS;
      },
  });

  EXPECT_EQ(hotspot_native.GetInterfaceGuid(), GUID_NULL);
  EXPECT_EQ(enum_calls, 0);
}

TEST_F(WifiHotspotNativeTest, ReturnsNullWhenEnumInterfacesFails) {
  const HANDLE handle1 = MakeFakeHandle(0x1001);

  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [handle1](DWORD, PVOID, PDWORD, PHANDLE handle) -> DWORD {
        *handle = handle1;
        return ERROR_SUCCESS;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .enum_interfaces = [](HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*)
          -> DWORD { return ERROR_INVALID_HANDLE; },
  });

  EXPECT_EQ(hotspot_native.GetInterfaceGuid(), GUID_NULL);
}

TEST_F(WifiHotspotNativeTest, SkipsUnreadyAndRadioOffInterfaces) {
  const HANDLE handle1 = MakeFakeHandle(0x1002);
  std::vector<std::pair<GUID, WLAN_INTERFACE_STATE>> interfaces;

  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [handle1](DWORD, PVOID, PDWORD, PHANDLE handle) -> DWORD {
        *handle = handle1;
        return ERROR_SUCCESS;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .enum_interfaces = [&interfaces](
                             HANDLE, PVOID,
                             PWLAN_INTERFACE_INFO_LIST* list) -> DWORD {
        *list = AllocateInterfaceList(interfaces);
        return ERROR_SUCCESS;
      },
      .query_interface = [](HANDLE, const GUID* guid, WLAN_INTF_OPCODE, PVOID,
                            PDWORD data_size, PVOID* data,
                            PWLAN_OPCODE_VALUE_TYPE) -> DWORD {
        *data_size = sizeof(WLAN_RADIO_STATE);
        if (*guid == kGuid2) {
          *data =
              AllocateRadioState(dot11_radio_state_off, dot11_radio_state_on);
        } else if (*guid == kGuid3) {
          *data =
              AllocateRadioState(dot11_radio_state_on, dot11_radio_state_off);
        } else {
          *data =
              AllocateRadioState(dot11_radio_state_on, dot11_radio_state_on);
        }
        return ERROR_SUCCESS;
      },
  });

  // Populate interfaces after construction so startup
  // RemoveCreatedWlanProfile() is not called with the fake handle.
  interfaces = {
      {kGuid1, wlan_interface_state_not_ready},
      {kGuid2, wlan_interface_state_disconnected},
      {kGuid3, wlan_interface_state_connected},
      {kGuid4, wlan_interface_state_disconnected},
  };

  // kGuid1 is not ready; kGuid2 has software radio off; kGuid3 has hardware
  // radio off; kGuid4 is both ready and radio on.
  EXPECT_EQ(hotspot_native.GetInterfaceGuid(), kGuid4);
}

TEST_F(WifiHotspotNativeTest, ReturnsNullWhenNoInterfaceQualifies) {
  const HANDLE handle1 = MakeFakeHandle(0x1003);
  std::vector<std::pair<GUID, WLAN_INTERFACE_STATE>> interfaces = {
      {kGuid1, wlan_interface_state_not_ready},
      {kGuid2, wlan_interface_state_disconnected},
  };

  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [handle1](DWORD, PVOID, PDWORD, PHANDLE handle) -> DWORD {
        *handle = handle1;
        return ERROR_SUCCESS;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .enum_interfaces = [&interfaces](
                             HANDLE, PVOID,
                             PWLAN_INTERFACE_INFO_LIST* list) -> DWORD {
        *list = AllocateInterfaceList(interfaces);
        return ERROR_SUCCESS;
      },
      .query_interface = [](HANDLE, const GUID* guid, WLAN_INTF_OPCODE, PVOID,
                            PDWORD data_size, PVOID* data,
                            PWLAN_OPCODE_VALUE_TYPE) -> DWORD {
        *data_size = sizeof(WLAN_RADIO_STATE);
        *data = (*guid == kGuid1) ? AllocateRadioState(dot11_radio_state_on,
                                                       dot11_radio_state_on)
                                  : AllocateRadioState(dot11_radio_state_off,
                                                       dot11_radio_state_on);
        return ERROR_SUCCESS;
      },
  });

  EXPECT_EQ(hotspot_native.GetInterfaceGuid(), GUID_NULL);

  interfaces.clear();
  EXPECT_EQ(hotspot_native.GetInterfaceGuid(), GUID_NULL);
}

}  // namespace
}  // namespace nearby::windows
