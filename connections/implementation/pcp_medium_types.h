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

// Shared data types for PCP handlers and medium implementations, including
// DiscoveredEndpoint (with per-medium payload variants) and ConnectResult.

#ifndef THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_PCP_MEDIUM_TYPES_H_
#define THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_PCP_MEDIUM_TYPES_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "connections/advertising_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/status.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/interop/device.h"
#include "internal/platform/ble.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/wifi_aware_service_info.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

// Bluetooth Classic discovery metadata for a remote endpoint.
struct BluetoothEndpointInfo {
  // Returns a non-dereferenced identity for `device`'s underlying
  // api::BluetoothDevice, or 0 if `device` is invalid. Must be called while
  // `device` is still valid.
  static std::uintptr_t GetDeviceIdentity(BluetoothDevice device) {
    return device.IsValid()
               ? reinterpret_cast<std::uintptr_t>(&device.GetImpl())
               : 0;
  }

  BluetoothDevice bluetooth_device;
  MacAddress mac_address;
  // Non-dereferenced identity of the underlying api::BluetoothDevice,
  // snapshotted while valid so endpoint retirement can match entries without
  // touching a potentially destroyed BluetoothDevice.
  std::uintptr_t device_identity = 0;
};

// BLE discovery metadata for a remote endpoint.
struct BleEndpointInfo {
  BlePeripheral ble_peripheral;
};

// AWDL discovery metadata for a remote endpoint.
struct AwdlEndpointInfo {
  NsdServiceInfo service_info;
};

// Wi-Fi LAN discovery metadata for a remote endpoint.
struct WifiLanEndpointInfo {
  NsdServiceInfo service_info;
};

// Wi-Fi Aware discovery metadata for a remote endpoint.
struct WifiAwareEndpointInfo {
  WifiAwareServiceInfo service_info;
};

// Marker payload indicating a discovered endpoint reachable over WebRTC.
struct WebRtcEndpointInfo {};

// Represents a remote endpoint discovered on a specific medium, carrying common
// identity/service fields and medium-specific connection metadata in
// `medium_info`.
struct DiscoveredEndpoint {
  using MediumInfo =
      std::variant<std::monostate, BluetoothEndpointInfo, BleEndpointInfo,
                   AwdlEndpointInfo, WifiLanEndpointInfo, WifiAwareEndpointInfo,
                   WebRtcEndpointInfo>;

  DiscoveredEndpoint(std::string endpoint_id, ByteArray endpoint_info,
                     std::string service_id,
                     location::nearby::proto::connections::Medium medium,
                     WebRtcState web_rtc_state,
                     MediumInfo medium_info = std::monostate{})
      : endpoint_id(std::move(endpoint_id)),
        endpoint_info(std::move(endpoint_info)),
        service_id(std::move(service_id)),
        medium(medium),
        web_rtc_state(web_rtc_state),
        medium_info(std::move(medium_info)) {}
  virtual ~DiscoveredEndpoint() = default;

  std::string endpoint_id;
  ByteArray endpoint_info;
  std::string service_id;
  location::nearby::proto::connections::Medium medium;
  WebRtcState web_rtc_state;
  MediumInfo medium_info;
};

// Result of an outgoing connection attempt to a DiscoveredEndpoint, holding the
// connected EndpointChannel on success or an error status and result code on
// failure.
struct ConnectResult {
  location::nearby::proto::connections::Medium medium =
      location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
  Status status = {Status::kError};
  location::nearby::proto::connections::OperationResultCode
      operation_result_code = location::nearby::proto::connections::
          OperationResultCode::DETAIL_UNKNOWN;
  std::unique_ptr<EndpointChannel> endpoint_channel;
};

// Invoked by a medium when an incoming connection is accepted during
// advertising or listening.
using IncomingConnectionCallback = absl::AnyInvocable<void(
    ClientProxy* client, ByteArray remote_endpoint_info,
    std::unique_ptr<EndpointChannel> channel,
    location::nearby::proto::connections::Medium medium,
    NearbyDevice::Type device_type) const>;

// Parameters for starting PCP-level advertising on a medium.
struct PcpAdvertisingParams {
  std::string service_id;
  std::string local_endpoint_id;
  ByteArray local_endpoint_info;
  Pcp pcp = Pcp::kUnknown;
  AdvertisingOptions advertising_options{};
  WebRtcState web_rtc_state = WebRtcState::kUnconnectable;
  NearbyDevice::Type device_type = NearbyDevice::Type::kConnectionsDevice;
};

// Parameters for starting PCP-level listening for incoming connections on a
// medium.
struct PcpListeningParams {
  std::string service_id;
  std::string local_endpoint_id;
  v3::ConnectionListeningOptions options{};
};

// Parameters for starting PCP-level discovery on a medium.
struct PcpDiscoveryParams {
  std::string service_id;
  Pcp pcp = Pcp::kUnknown;
  DiscoveryOptions discovery_options{};
  // Non-owning view of mediums already started for this discovery request; the
  // backing storage must remain valid for the duration of StartPcpDiscovery().
  absl::Span<const location::nearby::proto::connections::Medium>
      started_mediums;
};

// Callbacks passed from a PCP handler into PcpMedium::StartPcpDiscovery().
// Mediums must schedule endpoint callbacks (`on_endpoint_found`,
// `on_endpoint_lost`, `on_instant_lost`, and `retire_endpoints`) onto the PCP
// handler thread using `post_task`; invoking them from any other thread
// violates PCP handler thread affinity.
struct PcpDiscoveryCallbacks {
  // Reports a newly discovered valid remote endpoint. Must be invoked on the
  // PCP handler thread (scheduled via `post_task`). Required by all mediums.
  absl_nonnull absl::AnyInvocable<void(
      ClientProxy* client, std::shared_ptr<DiscoveredEndpoint> endpoint) const>
      on_endpoint_found;

  // Reports that a previously discovered remote endpoint was lost. Must be
  // invoked on the PCP handler thread (scheduled via `post_task`). Required by
  // all mediums.
  absl_nonnull absl::AnyInvocable<void(
      ClientProxy* client, const DiscoveredEndpoint& endpoint) const>
      on_endpoint_lost;

  // Reports an instant-lost event for a remote BLE peripheral. Must be invoked
  // on the PCP handler thread (scheduled via `post_task`). Required by mediums
  // that support instant-lost reporting (e.g., BLE); optional for other
  // mediums.
  absl_nullable absl::AnyInvocable<void(ClientProxy* client,
                                        const std::string& endpoint_id,
                                        const ByteArray& endpoint_info) const>
      on_instant_lost;

  // Retires previously discovered endpoints on `medium` matching
  // `should_retire` (for example, on Bluetooth device name change or device
  // loss), returning true if any endpoint was retired. Must be invoked on the
  // PCP handler thread (scheduled via `post_task`). Required by mediums that
  // retire endpoints by predicate (e.g., Bluetooth Classic); optional for other
  // mediums.
  absl_nullable absl::AnyInvocable<bool(
      ClientProxy* client, absl::string_view service_id,
      location::nearby::proto::connections::Medium medium,
      absl::FunctionRef<bool(const DiscoveredEndpoint&)> should_retire,
      absl::string_view reason) const>
      retire_endpoints;

  // May be called from any thread to schedule `task` (labeled with `name`) onto
  // the PCP handler thread. Mediums must use this to marshal discovery callback
  // processing onto the PCP handler thread. Required by all mediums.
  absl_nonnull absl::AnyInvocable<void(const std::string& name,
                                       absl::AnyInvocable<void()> task) const>
      post_task;

  // Optional thread-safe predicate (may be called from any thread, typically
  // checked inside a `post_task` callback) returning whether the owning PCP
  // handler has been stopped and queued discovery events should be dropped.
  absl_nullable absl::AnyInvocable<bool() const> is_stopped;
};

}  // namespace nearby::connections

#endif  // THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_PCP_MEDIUM_TYPES_H_
