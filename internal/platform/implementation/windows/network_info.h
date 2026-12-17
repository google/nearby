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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_NETWORK_INFO_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_NETWORK_INFO_H_

// clang-format off
#include <winsock2.h>
#include <ifdef.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
// clang-format on

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/implementation/windows/socket_address.h"
#include "internal/platform/implementation/windows/wlan_client.h"

namespace nearby::windows {

// The type of the network interface.
enum InterfaceType {
  kEthernet,
  kWifi,
  kWifiHotspot,  // Wifi SoftAP interface
  kOther,
};

// Class to track network interfaces details.  These include the interface type,
// interface index, NET_LUID and IP addresses.
// This class is thread-safe.
class NetworkInfo {
 public:
  struct InterfaceInfo {
    uint64_t index;
    InterfaceType type;
    NET_LUID luid;
    std::vector<SocketAddress> ipv4_addresses;
    std::vector<SocketAddress> ipv6_addresses;
  };

  // Dependency-injection hooks for testing `Refresh()`. Callers must keep both
  // callbacks non-null.
  struct NetworkApi {
    std::function<ULONG(ULONG family, ULONG flags, PVOID reserved,
                        IP_ADAPTER_ADDRESSES* adapter_addresses,
                        PULONG size_pointer)>
        get_adapters_addresses = ::GetAdaptersAddresses;
    std::function<std::unique_ptr<uint8_t[]>(size_t size)> allocate_buffer =
        [](size_t size) {
          // `new (std::nothrow) uint8_t[]` avoids throwing `std::bad_alloc`
          // and skips zero-initializing every byte (unlike
          // `std::string::resize()` or `std::vector::resize()`).
          return std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[size]);
        };
  };

  NetworkInfo() = default;
  explicit NetworkInfo(NetworkApi network_api);

  // Returns the singleton instance of this class.
  static NetworkInfo& GetNetworkInfo();

  // Refreshes the network interfaces information keep by this class.
  // Returns true on success.
  bool Refresh();
  // Returns the network interfaces information.
  std::vector<InterfaceInfo> GetInterfaces() const;
  // Renews the IPv4 address for the given interface.
  // Returns true on success.
  bool RenewIpv4Address(NET_LUID luid) const;

 private:
  friend class NetworkInfoTest;

  static void AddIpUnicastAddresses(
      IP_ADAPTER_UNICAST_ADDRESS* unicast_addresses,
      NetworkInfo::InterfaceInfo& net_interface);

  // Lazily initializes the list of wlan interface LUIDs.  If `wifi_luids` is
  // not empty, it is assumed to be populated already.
  void GetWifiLuids(std::vector<ULONG64>& wifi_luids)
      ABSL_LOCKS_EXCLUDED(wlan_mutex_);

  const NetworkApi network_api_;
  absl::Mutex wlan_mutex_;
  WlanClient wlan_client_ ABSL_GUARDED_BY(wlan_mutex_);
  mutable absl::Mutex mutex_;
  std::vector<InterfaceInfo> interfaces_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace nearby::windows

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_NETWORK_INFO_H_
