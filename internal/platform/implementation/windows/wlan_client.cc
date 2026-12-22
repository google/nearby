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

#include <utility>
#include <vector>

#include "internal/platform/implementation/windows/scoped_wlan_memory.h"
#include "internal/platform/logging.h"

namespace nearby::windows {
namespace {

WlanClient::WlanApi ResolveWlanApiDefaults(WlanClient::WlanApi wlan_api) {
  if (!wlan_api.open_handle) {
    wlan_api.open_handle = ::WlanOpenHandle;
  }
  if (!wlan_api.close_handle) {
    wlan_api.close_handle = ::WlanCloseHandle;
  }
  if (!wlan_api.enum_interfaces) {
    wlan_api.enum_interfaces = ::WlanEnumInterfaces;
  }
  if (!wlan_api.query_interface) {
    wlan_api.query_interface = ::WlanQueryInterface;
  }
  return wlan_api;
}

}  // namespace

WlanClient::WlanClient() : WlanClient(WlanApi{}) {}

WlanClient::WlanClient(WlanApi wlan_api)
    : wlan_api_(ResolveWlanApiDefaults(std::move(wlan_api))) {}

WlanClient::~WlanClient() {
  if (wifi_ != nullptr) {
    wlan_api_.close_handle(wifi_, /*pReserved=*/nullptr);
  }
}

bool WlanClient::Initialize() {
  if (wifi_ != nullptr) {
    return true;
  }
  DWORD client_version = 2;
  DWORD negotiated_version = 0;
  HANDLE handle = nullptr;
  DWORD result = wlan_api_.open_handle(client_version, /*pReserved=*/nullptr,
                                       &negotiated_version, &handle);
  if (result == ERROR_SUCCESS) {
    if (handle == nullptr) {
      LOG(ERROR) << "WlanOpenHandle succeeded with null handle.";
      return false;
    }
    wifi_ = handle;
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
        {.connected = connected,
         .ready = ready,
         .guid = interfaces->InterfaceInfo[i].InterfaceGuid});
  }
  return interface_infos;
}

std::vector<WlanClient::InterfaceInfo> WlanClient::GetInterfaceInfos() const {
  if (wifi_ == nullptr) {
    LOG(ERROR) << "WlanClient is not initialized.";
    return {};
  }
  ScopedWlanMemory<WLAN_INTERFACE_INFO_LIST> interfaces;
  DWORD result = wlan_api_.enum_interfaces(wifi_, /*pReserved=*/nullptr,
                                           interfaces.OutParam());
  if (result != ERROR_SUCCESS) {
    LOG(ERROR) << "Failed to enum WLAN interfaces with error: " << result;
    return {};
  }
  std::vector<InterfaceInfo> interface_infos =
      PopulateInterfaceInfos(interfaces.get());
  // `isState != wlan_interface_state_not_ready` alone is not sufficient to
  // determine whether a Wi-Fi interface is usable. On Windows 10/11, when Wi-Fi
  // is turned off via Settings / Quick Settings / Airplane Mode ("Software
  // Off") or a hardware switch on many drivers, the adapter stays enabled and
  // WlanEnumInterfaces commonly still reports
  // `wlan_interface_state_disconnected` (`ready == true`) while
  // `wlan_intf_opcode_radio_state` reports `dot11_radio_state_off`. Populate
  // `radio_on` here so callers that need an active Wi-Fi interface can check
  // `ready && radio_on` while adapter/LUID callers still see all interfaces.
  for (InterfaceInfo& info : interface_infos) {
    info.radio_on = IsInterfaceRadioOn(info.guid);
  }
  return interface_infos;
}

bool WlanClient::IsInterfaceRadioOn(const GUID& interface_guid) const {
  if (wifi_ == nullptr) {
    return false;
  }
  DWORD data_size = 0;
  ScopedWlanMemory<void> raw_radio_state;
  DWORD result = wlan_api_.query_interface(
      wifi_, &interface_guid, wlan_intf_opcode_radio_state,
      /*pReserved=*/nullptr, &data_size, raw_radio_state.OutParam(),
      /*pWlanOpcodeValueType=*/nullptr);
  if (result != ERROR_SUCCESS) {
    LOG(WARNING) << "WlanQueryInterface(radio_state) failed with error: "
                 << result << ", data_size: " << data_size;
    // Fall back to interface ready state only if radio state is unsupported.
    return result == ERROR_NOT_SUPPORTED;
  }
  const auto* radio_state =
      static_cast<const WLAN_RADIO_STATE*>(raw_radio_state.get());
  if (radio_state == nullptr || data_size < sizeof(WLAN_RADIO_STATE)) {
    LOG(WARNING) << "WlanQueryInterface(radio_state) returned invalid buffer, "
                 << "data_size: " << data_size;
    return false;
  }
  DWORD num_phys = radio_state->dwNumberOfPhys;
  if (num_phys > WLAN_MAX_PHY_INDEX) {
    num_phys = WLAN_MAX_PHY_INDEX;
  }
  for (DWORD i = 0; i < num_phys; ++i) {
    const WLAN_PHY_RADIO_STATE& phy = radio_state->PhyRadioState[i];
    if (phy.dot11SoftwareRadioState != dot11_radio_state_off &&
        phy.dot11HardwareRadioState != dot11_radio_state_off) {
      return true;
    }
  }
  return false;
}

bool WlanClient::HasReadyWifiInterface() const {
  for (const InterfaceInfo& info : GetInterfaceInfos()) {
    if (info.ready && info.radio_on) {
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
