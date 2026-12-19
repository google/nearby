// Copyright 2023 Google LLC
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

// Mendel flags, auto-generated. DO NOT EDIT.
#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_FLAGS_NEARBY_PLATFORM_FEATURE_FLAGS_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_FLAGS_NEARBY_PLATFORM_FEATURE_FLAGS_H_

#include <cstdint>

#include "absl/strings/string_view.h"
#include "internal/flags/flag.h"

namespace nearby {
namespace platform {
namespace config_package_nearby {

constexpr absl::string_view kConfigPackage = "nearby";

// The Nearby Platform features.
namespace nearby_platform_feature {
// Enable/Disable Intel PIe SDK to query/set WIFI feature.
constexpr auto kEnableIntelPieSdk =
    flags::Flag<bool>(kConfigPackage, "45428547", false);
// When true, casts IPv4 octets to uint8_t in
// WifiUtils::GetHumanReadableIpAddress (b/574971208).
constexpr auto kFixIpAddressUnsignedByteFormatting =
    flags::Flag<bool>(kConfigPackage, "45868915", false);
// The send buffer size of blocking socket.
constexpr auto kSocketSendBufferSize =
    flags::Flag<int64_t>(kConfigPackage, "45673785", 524288);
// When true, uses the async WifiLanMdns implementation that returns on
// DNS_REQUEST_PENDING and cancels pending registrations with
// DnsServiceRegisterCancel on stop (b/581502218).
constexpr auto kUseAsyncWifiLanMdns =
    flags::Flag<bool>(kConfigPackage, "45934861", false);
// The interval between 2 IP check attempts.
constexpr auto kWifiHotspotCheckIpIntervalMillis =
    flags::Flag<int64_t>(kConfigPackage, "45415885", 500);
// The maximum IP check times during Wi-Fi hotspot connection.
constexpr auto kWifiHotspotCheckIpMaxRetries =
    flags::Flag<int64_t>(kConfigPackage, "45415884", 10);
// The interval between 2 connectin attempts.
constexpr auto kWifiHotspotConnectionIntervalMillis =
    flags::Flag<int64_t>(kConfigPackage, "45415887", 2000);
// The maximum connection times to remote WiFi hotspot.
constexpr auto kWifiHotspotConnectionMaxRetries =
    flags::Flag<int64_t>(kConfigPackage, "45415886", 3);
// The connection timeout to remote Wi-Fi hotspot.
constexpr auto kWifiHotspotConnectionTimeoutMillis =
    flags::Flag<int64_t>(kConfigPackage, "45415888", 10000);
// The max retry times to scan WiFi hotspots.
constexpr auto kWifiHotspotScanMaxRetries =
    flags::Flag<int64_t>(kConfigPackage, "45415883", 3);

}  // namespace nearby_platform_feature
}  // namespace config_package_nearby
}  // namespace platform
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_FLAGS_NEARBY_PLATFORM_FEATURE_FLAGS_H_
