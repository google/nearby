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

#include <windows.h>
#include <wlanapi.h>

#include <cstddef>
#include <vector>

#include "internal/platform/implementation/windows/scoped_wlan_memory.h"
#include "internal/platform/logging.h"

namespace nearby::windows {

WlanClient::~WlanClient() {
  if (wifi_ != nullptr) {
    WlanCloseHandle(wifi_, /*pReserved=*/nullptr);
  }
}

bool WlanClient::Initialize() {
  if (wifi_ != nullptr) {
    return true;
  }
  DWORD client_version = 2;
  DWORD negotiated_version = 0;
  DWORD result = 0;

  result = WlanOpenHandle(client_version, /*pReserved=*/nullptr,
                          &negotiated_version, &wifi_);
  if (result == ERROR_SUCCESS) {
    return true;
  }
  LOG(INFO) << "WlanOpenHandle failed with error: " << result;
  return false;
}

std::vector<WlanClient::InterfaceInfo> WlanClient::PopulateInterfaceInfos(
    PWLAN_INTERFACE_INFO_LIST interfaces) const {
  if (interfaces == nullptr) {
    return {};
  }
  std::vector<InterfaceInfo> interface_infos;
  for (int i = 0; i < interfaces->dwNumberOfItems; ++i) {
    bool connected =
        interfaces->InterfaceInfo[i].isState == wlan_interface_state_connected;
    bool ready =
        interfaces->InterfaceInfo[i].isState != wlan_interface_state_not_ready;
    interface_infos.push_back(
        {connected, ready, interfaces->InterfaceInfo[i].InterfaceGuid});
  }
  return interface_infos;
}

std::vector<WlanClient::InterfaceInfo> WlanClient::GetInterfaceInfos() const {
  if (wifi_ == nullptr) {
    LOG(ERROR) << "WlanClient is not initialized.";
    return {};
  }
  ScopedWlanMemory<WLAN_INTERFACE_INFO_LIST> interfaces;
  DWORD result =
      WlanEnumInterfaces(wifi_, /*pReserved=*/nullptr, interfaces.OutParam());
  if (result != ERROR_SUCCESS) {
    LOG(ERROR) << "Failed to enum WLAN interfaces.";
    return {};
  }
  return PopulateInterfaceInfos(interfaces.get());
}

bool WlanClient::IsRadioOn(const WLAN_RADIO_STATE& radio_state,
                           DWORD data_size) {
  constexpr DWORD kPhyArrayOffset = offsetof(WLAN_RADIO_STATE, PhyRadioState);
  if (data_size < kPhyArrayOffset) {
    return false;
  }
  DWORD max_phys_in_buffer =
      (data_size - kPhyArrayOffset) / sizeof(WLAN_PHY_RADIO_STATE);
  DWORD num_phys = radio_state.dwNumberOfPhys;
  if (num_phys > WLAN_MAX_PHY_INDEX) {
    num_phys = WLAN_MAX_PHY_INDEX;
  }
  if (num_phys > max_phys_in_buffer) {
    num_phys = max_phys_in_buffer;
  }
  for (DWORD i = 0; i < num_phys; ++i) {
    const WLAN_PHY_RADIO_STATE& phy = radio_state.PhyRadioState[i];
    if (phy.dot11SoftwareRadioState != dot11_radio_state_off &&
        phy.dot11HardwareRadioState != dot11_radio_state_off) {
      return true;
    }
  }
  LOG(INFO) << "IsRadioOn: false";
  return false;
}

bool WlanClient::IsInterfaceRadioOn(const GUID& interface_guid) const {
  if (wifi_ == nullptr) {
    return false;
  }
  DWORD data_size = 0;
  PVOID raw_radio_state = nullptr;
  DWORD result = WlanQueryInterface(
      wifi_, &interface_guid, wlan_intf_opcode_radio_state,
      /*pReserved=*/nullptr, &data_size, &raw_radio_state,
      /*pWlanOpcodeValueType=*/nullptr);
  ScopedWlanMemory<WLAN_RADIO_STATE> radio_state(
      static_cast<WLAN_RADIO_STATE*>(raw_radio_state));
  if (result != ERROR_SUCCESS) {
    LOG(WARNING) << "WlanQueryInterface(radio_state) failed with error: "
                 << result << ", data_size: " << data_size;
    // Fall back to interface ready state only if radio state is unsupported.
    return result == ERROR_NOT_SUPPORTED;
  }
  if (radio_state.get() == nullptr ||
      data_size < offsetof(WLAN_RADIO_STATE, PhyRadioState)) {
    LOG(WARNING) << "WlanQueryInterface(radio_state) returned invalid buffer, "
                 << "data_size: " << data_size;
    return false;
  }
  return IsRadioOn(*radio_state.get(), data_size);
}

bool WlanClient::HasReadyWifiInterface() const {
  for (const InterfaceInfo& info : GetInterfaceInfos()) {
    if (info.ready && IsInterfaceRadioOn(info.guid)) {
      return true;
    }
  }
  return false;
}

bool WlanClient::IsWifiRadioReady() {
  WlanClient wlan_client;
  return wlan_client.Initialize() && wlan_client.HasReadyWifiInterface();
}

}  // namespace nearby::windows
