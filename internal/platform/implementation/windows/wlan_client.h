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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WLAN_CLIENT_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WLAN_CLIENT_H_

#include <windows.h>
#include <wlanapi.h>
#include <coguid.h>

#include <functional>
#include <vector>

namespace nearby::windows {

// A wrapper for Windows wlan client handle and some APIs.
class WlanClient {
 public:
  struct InterfaceInfo {
    // Whether the interface is connected to an AP.
    bool connected = false;
    // Whether the interface is ready to use.
    bool ready = false;
    // Interface GUID of the WLAN interface.
    GUID guid = GUID_NULL;
    // Whether the interface has at least one PHY not reported off (falling back
    // to true only when radio state is unsupported via ERROR_NOT_SUPPORTED).
    bool radio_on = false;
  };

  // Injectable Windows WLAN API hooks for testing. Any unset callbacks default
  // to the real Windows WLAN API implementations.
  struct WlanApi {
    std::function<DWORD(DWORD, PVOID, PDWORD, PHANDLE)> open_handle;
    std::function<DWORD(HANDLE, PVOID)> close_handle;
    std::function<DWORD(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*)>
        enum_interfaces;
    std::function<DWORD(HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID, PDWORD,
                        PVOID*, PWLAN_OPCODE_VALUE_TYPE)>
        query_interface;
  };

  WlanClient();
  explicit WlanClient(WlanApi wlan_api);
  WlanClient(const WlanClient&) = delete;
  WlanClient& operator=(const WlanClient&) = delete;
  ~WlanClient();

  // Initializes the wlan client handle. Returns true if successful.
  // If the client has already been initialized, this is a no-op.
  bool Initialize();

  // Returns the wlan client handle.
  // If the client has not been initialized, this returns nullptr.
  HANDLE GetHandle() const { return wifi_; }

  // Returns the state of all WLAN interfaces, including each interface's live
  // `radio_on` state.
  // If the client has not been initialized or enumeration fails, this returns
  // an empty vector.
  std::vector<InterfaceInfo> GetInterfaceInfos() const;

  // Returns true if `interface_guid` has at least one PHY not reported off,
  // false if the client is uninitialized or returns an invalid buffer, and
  // falls back to true only when WlanQueryInterface returns
  // ERROR_NOT_SUPPORTED.
  bool IsInterfaceRadioOn(const GUID& interface_guid) const;

  // Returns true if at least one WLAN interface is ready and its radio is not
  // reported off (falling back to true only if radio state is unsupported).
  bool HasReadyWifiInterface() const;

  // Initializes a temporary WlanClient and returns whether any WLAN interface
  // is ready with its radio not reported off (falling back to true only if
  // radio state is unsupported).
  static bool IsWifiRadioReady();

 private:
  friend class WlanClientTest;

  std::vector<InterfaceInfo> PopulateInterfaceInfos(
      PWLAN_INTERFACE_INFO_LIST interfaces) const;

  const WlanApi wlan_api_;
  HANDLE wifi_ = nullptr;
};

}  // namespace nearby::windows

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WLAN_CLIENT_H_
