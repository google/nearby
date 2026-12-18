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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WIFI_LAN_MDNS_INTERFACE_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WIFI_LAN_MDNS_INTERFACE_H_

#include <string>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"

namespace nearby::windows {

// Interface for advertising a Wi-Fi LAN service over Windows mDNS (DNS-SD).
// Implementations must be thread-safe.
class WifiLanMdnsInterface {
 public:
  virtual ~WifiLanMdnsInterface() = default;

  // Starts advertising the mDNS service with the given `service_name`,
  // `service_type`, listening `port`, and optional `text_records`.
  // Returns true if advertising was started (or initiated asynchronously), or
  // false on error or if a service is already started.
  virtual bool StartMdnsService(
      absl::string_view service_name, absl::string_view service_type, int port,
      const absl::flat_hash_map<std::string, std::string>& text_records) = 0;

  // Stops advertising the currently active mDNS service.
  // Returns true if advertising was stopped (or no service was started), or
  // false if stopping failed.
  virtual bool StopMdnsService() = 0;
};

}  // namespace nearby::windows

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WIFI_LAN_MDNS_INTERFACE_H_
