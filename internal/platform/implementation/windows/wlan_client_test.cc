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
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

namespace nearby::windows {

class WlanClientTest : public ::testing::Test {
 protected:
  static HANDLE MakeFakeHandle(std::uintptr_t value) {
    return reinterpret_cast<HANDLE>(value);
  }

  static PWLAN_INTERFACE_INFO_LIST AllocateInterfaceList(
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

  static WLAN_RADIO_STATE* AllocateRadioState(const WLAN_RADIO_STATE& source) {
    auto* state = static_cast<WLAN_RADIO_STATE*>(
        ::WlanAllocateMemory(sizeof(WLAN_RADIO_STATE)));
    std::memcpy(state, &source, sizeof(WLAN_RADIO_STATE));
    return state;
  }

  static WLAN_RADIO_STATE* AllocateRadioState(
      DOT11_RADIO_STATE software_state, DOT11_RADIO_STATE hardware_state) {
    WLAN_RADIO_STATE state{};
    state.dwNumberOfPhys = 1;
    state.PhyRadioState[0].dot11SoftwareRadioState = software_state;
    state.PhyRadioState[0].dot11HardwareRadioState = hardware_state;
    return AllocateRadioState(state);
  }

  std::vector<WlanClient::InterfaceInfo> PopulateInterfaceInfos(
      PWLAN_INTERFACE_INFO_LIST interfaces) const {
    return wlan_client_.PopulateInterfaceInfos(interfaces);
  }

  WlanClient wlan_client_;
};

TEST_F(WlanClientTest, Initialize) {
  // Forge machines don't have wifi.
  EXPECT_FALSE(wlan_client_.Initialize());
  EXPECT_EQ(wlan_client_.GetHandle(), nullptr);
}

TEST_F(WlanClientTest, InitializeFailsWhenOpenHandleReturnsNull) {
  int close_calls = 0;
  {
    WlanClient client(WlanClient::WlanApi{
        .open_handle = [](DWORD, PVOID, PDWORD, PHANDLE handle) -> DWORD {
          *handle = nullptr;
          return ERROR_SUCCESS;
        },
        .close_handle = [&close_calls](HANDLE, PVOID) -> DWORD {
          ++close_calls;
          return ERROR_SUCCESS;
        },
    });
    EXPECT_FALSE(client.Initialize());
    EXPECT_EQ(client.GetHandle(), nullptr);
  }
  EXPECT_EQ(close_calls, 0);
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

TEST_F(WlanClientTest, IsInterfaceRadioOnPhyStates) {
  HANDLE fake_handle = MakeFakeHandle(0x1111);
  WLAN_RADIO_STATE current_state{};

  WlanClient client(WlanClient::WlanApi{
      .open_handle = [fake_handle](DWORD, PVOID, PDWORD,
                                   PHANDLE handle) -> DWORD {
        *handle = fake_handle;
        return ERROR_SUCCESS;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .query_interface = [&current_state](HANDLE, const GUID*, WLAN_INTF_OPCODE,
                                          PVOID, PDWORD data_size, PVOID* data,
                                          PWLAN_OPCODE_VALUE_TYPE) -> DWORD {
        *data_size = sizeof(WLAN_RADIO_STATE);
        *data = AllocateRadioState(current_state);
        return ERROR_SUCCESS;
      },
  });
  ASSERT_TRUE(client.Initialize());

  current_state = {};
  current_state.dwNumberOfPhys = 0;
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));

  current_state.dwNumberOfPhys = 1;
  current_state.PhyRadioState[0].dot11SoftwareRadioState =
      dot11_radio_state_off;
  current_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));

  current_state.PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_on;
  current_state.PhyRadioState[0].dot11HardwareRadioState =
      dot11_radio_state_off;
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));

  current_state.PhyRadioState[0].dot11SoftwareRadioState = dot11_radio_state_on;
  current_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
  EXPECT_TRUE(client.IsInterfaceRadioOn(GUID_NULL));

  current_state.dwNumberOfPhys = 2;
  current_state.PhyRadioState[0].dot11SoftwareRadioState =
      dot11_radio_state_off;
  current_state.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
  current_state.PhyRadioState[1].dot11SoftwareRadioState = dot11_radio_state_on;
  current_state.PhyRadioState[1].dot11HardwareRadioState = dot11_radio_state_on;
  EXPECT_TRUE(client.IsInterfaceRadioOn(GUID_NULL));

  // Unknown radio state is treated as not off.
  current_state = {};
  current_state.dwNumberOfPhys = 1;
  current_state.PhyRadioState[0].dot11SoftwareRadioState =
      dot11_radio_state_unknown;
  current_state.PhyRadioState[0].dot11HardwareRadioState =
      dot11_radio_state_unknown;
  EXPECT_TRUE(client.IsInterfaceRadioOn(GUID_NULL));

  // dwNumberOfPhys exceeding WLAN_MAX_PHY_INDEX is clamped safely without
  // reading past PhyRadioState[WLAN_MAX_PHY_INDEX - 1].
  current_state = {};
  current_state.dwNumberOfPhys = WLAN_MAX_PHY_INDEX + 10;
  for (DWORD i = 0; i < WLAN_MAX_PHY_INDEX; ++i) {
    current_state.PhyRadioState[i].dot11SoftwareRadioState =
        dot11_radio_state_off;
    current_state.PhyRadioState[i].dot11HardwareRadioState =
        dot11_radio_state_off;
  }
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));
}

TEST_F(WlanClientTest, UninitializedHasReadyWifiInterfaceReturnsFalse) {
  EXPECT_FALSE(wlan_client_.HasReadyWifiInterface());
  EXPECT_FALSE(wlan_client_.IsInterfaceRadioOn(GUID_NULL));
  EXPECT_TRUE(wlan_client_.GetInterfaceInfos().empty());
  EXPECT_EQ(wlan_client_.GetHandle(), nullptr);
}

TEST_F(WlanClientTest, GetInterfaceInfosPopulatesRadioOnAndHandlesErrors) {
  static constexpr GUID kOnGuid = {
      0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0, 1}};
  static constexpr GUID kOffGuid = {
      0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0, 2}};
  HANDLE fake_handle = MakeFakeHandle(0x1234);
  DWORD enum_result = ERROR_SUCCESS;
  int close_calls = 0;

  {
    WlanClient client(WlanClient::WlanApi{
        .open_handle = [fake_handle](DWORD, PVOID, PDWORD,
                                     PHANDLE handle) -> DWORD {
          *handle = fake_handle;
          return ERROR_SUCCESS;
        },
        .close_handle = [fake_handle, &close_calls](HANDLE handle,
                                                    PVOID) -> DWORD {
          EXPECT_EQ(handle, fake_handle);
          ++close_calls;
          return ERROR_SUCCESS;
        },
        .enum_interfaces = [fake_handle, &enum_result](
                               HANDLE handle, PVOID,
                               PWLAN_INTERFACE_INFO_LIST* list) -> DWORD {
          EXPECT_EQ(handle, fake_handle);
          if (enum_result != ERROR_SUCCESS) {
            return enum_result;
          }
          *list = AllocateInterfaceList(
              {{kOffGuid, wlan_interface_state_disconnected},
               {kOnGuid, wlan_interface_state_connected}});
          return ERROR_SUCCESS;
        },
        .query_interface = [](HANDLE, const GUID* guid, WLAN_INTF_OPCODE, PVOID,
                              PDWORD data_size, PVOID* data,
                              PWLAN_OPCODE_VALUE_TYPE) -> DWORD {
          *data_size = sizeof(WLAN_RADIO_STATE);
          *data = (*guid == kOnGuid) ? AllocateRadioState(dot11_radio_state_on,
                                                          dot11_radio_state_on)
                                     : AllocateRadioState(dot11_radio_state_off,
                                                          dot11_radio_state_on);
          return ERROR_SUCCESS;
        },
    });

    ASSERT_TRUE(client.Initialize());

    // GetInterfaceInfos returns all interfaces with their radio_on state
    // populated.
    std::vector<WlanClient::InterfaceInfo> infos = client.GetInterfaceInfos();
    ASSERT_EQ(infos.size(), 2);
    EXPECT_EQ(infos[0].guid, kOffGuid);
    EXPECT_TRUE(infos[0].ready);
    EXPECT_FALSE(infos[0].radio_on);
    EXPECT_EQ(infos[1].guid, kOnGuid);
    EXPECT_TRUE(infos[1].ready);
    EXPECT_TRUE(infos[1].radio_on);

    // WlanEnumInterfaces failure returns empty vector.
    enum_result = ERROR_INVALID_HANDLE;
    EXPECT_TRUE(client.GetInterfaceInfos().empty());
  }

  EXPECT_EQ(close_calls, 1);
}

TEST_F(WlanClientTest, IsInterfaceRadioOnErrorAndBufferHandling) {
  HANDLE fake_handle = MakeFakeHandle(0x2345);
  DWORD query_result = ERROR_NOT_SUPPORTED;
  DWORD returned_size = 0;
  bool return_null_buffer = false;

  WlanClient client(WlanClient::WlanApi{
      .open_handle = [fake_handle](DWORD, PVOID, PDWORD,
                                   PHANDLE handle) -> DWORD {
        *handle = fake_handle;
        return ERROR_SUCCESS;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .query_interface = [&query_result, &returned_size, &return_null_buffer](
                             HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID,
                             PDWORD data_size, PVOID* data,
                             PWLAN_OPCODE_VALUE_TYPE) -> DWORD {
        if (query_result != ERROR_SUCCESS) {
          return query_result;
        }
        *data_size = returned_size;
        *data = return_null_buffer ? nullptr
                                   : AllocateRadioState(dot11_radio_state_on,
                                                        dot11_radio_state_on);
        return ERROR_SUCCESS;
      },
  });
  ASSERT_TRUE(client.Initialize());

  // ERROR_NOT_SUPPORTED falls back to true; other errors fail closed.
  EXPECT_TRUE(client.IsInterfaceRadioOn(GUID_NULL));
  query_result = ERROR_ACCESS_DENIED;
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));

  // Null or undersized buffers fail closed.
  query_result = ERROR_SUCCESS;
  return_null_buffer = true;
  returned_size = sizeof(WLAN_RADIO_STATE);
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));

  return_null_buffer = false;
  returned_size = sizeof(WLAN_RADIO_STATE) - 1;
  EXPECT_FALSE(client.IsInterfaceRadioOn(GUID_NULL));

  returned_size = sizeof(WLAN_RADIO_STATE);
  EXPECT_TRUE(client.IsInterfaceRadioOn(GUID_NULL));
}

TEST_F(WlanClientTest, HasReadyWifiInterfaceAcrossStates) {
  static constexpr GUID kGuid = {
      0x22222222, 0x3333, 0x4444, {0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0, 1}};
  HANDLE fake_handle = MakeFakeHandle(0x3456);
  WLAN_INTERFACE_STATE iface_state = wlan_interface_state_not_ready;
  DOT11_RADIO_STATE sw_state = dot11_radio_state_on;

  WlanClient client(WlanClient::WlanApi{
      .open_handle = [fake_handle](DWORD, PVOID, PDWORD,
                                   PHANDLE handle) -> DWORD {
        *handle = fake_handle;
        return ERROR_SUCCESS;
      },
      .close_handle = [](HANDLE, PVOID) -> DWORD { return ERROR_SUCCESS; },
      .enum_interfaces = [&iface_state](
                             HANDLE, PVOID,
                             PWLAN_INTERFACE_INFO_LIST* list) -> DWORD {
        *list = AllocateInterfaceList({{kGuid, iface_state}});
        return ERROR_SUCCESS;
      },
      .query_interface = [&sw_state](HANDLE, const GUID*, WLAN_INTF_OPCODE,
                                     PVOID, PDWORD data_size, PVOID* data,
                                     PWLAN_OPCODE_VALUE_TYPE) -> DWORD {
        *data_size = sizeof(WLAN_RADIO_STATE);
        *data = AllocateRadioState(sw_state, dot11_radio_state_on);
        return ERROR_SUCCESS;
      },
  });
  ASSERT_TRUE(client.Initialize());

  // Not ready + radio on -> false.
  EXPECT_FALSE(client.HasReadyWifiInterface());

  // Ready + radio off -> false.
  iface_state = wlan_interface_state_disconnected;
  sw_state = dot11_radio_state_off;
  EXPECT_FALSE(client.HasReadyWifiInterface());

  // Ready + radio on -> true.
  sw_state = dot11_radio_state_on;
  EXPECT_TRUE(client.HasReadyWifiInterface());
}

}  // namespace nearby::windows
