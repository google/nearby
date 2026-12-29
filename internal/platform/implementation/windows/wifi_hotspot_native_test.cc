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
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/implementation/windows/wlan_client.h"

namespace nearby::windows {

class WifiHotspotNativeTest : public ::testing::Test {
 protected:
  static WifiHotspotNative CreateWifiHotspotNative(
      WlanClient::WlanApi wlan_api) {
    return WifiHotspotNative(std::move(wlan_api));
  }

  static std::optional<std::wstring> BuildWlanProfile(
      const WifiHotspotNative& hotspot_native, absl::string_view ssid,
      absl::string_view password) {
    return hotspot_native.BuildWlanProfile(ssid, password);
  }

  static bool SetWlanProfile(WifiHotspotNative& hotspot_native,
                             GUID interface_guid, absl::string_view ssid,
                             absl::string_view password) {
    absl::MutexLock lock(hotspot_native.mutex_);
    return hotspot_native.SetWlanProfile(interface_guid, ssid, password);
  }
};

namespace {

using ::testing::HasSubstr;
using ::testing::Not;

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

TEST_F(WifiHotspotNativeTest, BuildWlanProfileEncodesSsidAsHex) {
  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [](DWORD, PVOID, PDWORD, PHANDLE) -> DWORD {
        return ERROR_SERVICE_NOT_ACTIVE;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
  });

  std::optional<std::wstring> profile =
      BuildWlanProfile(hotspot_native, "DIRECT-AB", "pass1234");
  ASSERT_TRUE(profile.has_value());
  EXPECT_THAT(*profile, HasSubstr(L"<hex>4449524543542D4142</hex>"));
  EXPECT_THAT(*profile, HasSubstr(L"<keyMaterial>pass1234</keyMaterial>"));
}

TEST_F(WifiHotspotNativeTest, BuildWlanProfileEscapesXmlCharacters) {
  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [](DWORD, PVOID, PDWORD, PHANDLE) -> DWORD {
        return ERROR_SERVICE_NOT_ACTIVE;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
  });

  std::optional<std::wstring> profile =
      BuildWlanProfile(hotspot_native, "A<B>&\"'C", "p&<\"'>1234");
  ASSERT_TRUE(profile.has_value());
  // SSID is encoded strictly as hex, never raw XML text.
  EXPECT_THAT(*profile, HasSubstr(L"<hex>413C423E26222743</hex>"));
  EXPECT_THAT(*profile, Not(HasSubstr(L"A<B>")));
  EXPECT_THAT(*profile,
              HasSubstr(
                  L"<keyMaterial>p&amp;&lt;&quot;&apos;&gt;1234</keyMaterial>"));
}

TEST_F(WifiHotspotNativeTest, BuildWlanProfileValidatesSsidAndPassphrase) {
  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [](DWORD, PVOID, PDWORD, PHANDLE) -> DWORD {
        return ERROR_SERVICE_NOT_ACTIVE;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
  });

  // Invalid SSID lengths: empty and > 32 bytes.
  EXPECT_EQ(BuildWlanProfile(hotspot_native, "", "validpass"), std::nullopt);
  EXPECT_EQ(BuildWlanProfile(hotspot_native, std::string(33, 'a'), "validpass"),
            std::nullopt);
  EXPECT_TRUE(
      BuildWlanProfile(hotspot_native, std::string(32, 'a'), "validpass")
          .has_value());

  // Invalid passphrases: < 8 chars, > 63 chars, control or non-ASCII bytes.
  EXPECT_EQ(BuildWlanProfile(hotspot_native, "TestSsid", "1234567"),
            std::nullopt);
  EXPECT_EQ(
      BuildWlanProfile(hotspot_native, "TestSsid", std::string(64, 'p')),
      std::nullopt);
  EXPECT_EQ(BuildWlanProfile(hotspot_native, "TestSsid", "pass\n1234"),
            std::nullopt);
  EXPECT_EQ(BuildWlanProfile(hotspot_native, "TestSsid",
                             absl::string_view("pass\0" "1234", 9)),
            std::nullopt);
  EXPECT_EQ(BuildWlanProfile(hotspot_native, "TestSsid", "pass\x80" "1234"),
            std::nullopt);
  EXPECT_TRUE(
      BuildWlanProfile(hotspot_native, "TestSsid", std::string(63, 'p'))
          .has_value());
}

TEST_F(WifiHotspotNativeTest, SetWlanProfileReturnsFalseOnInvalidCredentials) {
  WifiHotspotNative hotspot_native = CreateWifiHotspotNative({
      .open_handle = [](DWORD, PVOID, PDWORD, PHANDLE) -> DWORD {
        return ERROR_SERVICE_NOT_ACTIVE;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
  });

  EXPECT_FALSE(SetWlanProfile(hotspot_native, kGuid1, "", "validpass"));
  EXPECT_FALSE(SetWlanProfile(hotspot_native, kGuid1, "TestSsid", "short"));
}

}  // namespace
}  // namespace nearby::windows
