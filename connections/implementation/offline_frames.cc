// Copyright 2020 Google LLC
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

#include "connections/implementation/offline_frames.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/strings/string_view.h"
#include "connections/connection_options.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/offline_frames_validator.h"
#include "connections/implementation/proto/offline_wire_formats.pb.h"
#include "connections/medium_selector.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/exception.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/service_address.h"

namespace nearby::connections::parser {
namespace {

using ExceptionOrOfflineFrame =
    ExceptionOr<::location::nearby::connections::OfflineFrame>;
using ::location::nearby::connections::BandwidthUpgradeNegotiationFrame;
using ::location::nearby::connections::BandwidthUpgradeRetryFrame;
using ::location::nearby::connections::ConnectionRequestFrame;
using ::location::nearby::connections::ConnectionResponseFrame;
using ::location::nearby::connections::KeepAliveFrame;
using ::location::nearby::connections::LocationHint;
using ::location::nearby::connections::MediumRole;
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::OsInfo;
using ::location::nearby::connections::PayloadTransferFrame;
using ::location::nearby::connections::V1Frame;

Medium BandwidthUpgradeRetryMediumToMedium(
    BandwidthUpgradeRetryFrame::Medium medium) {
  switch (medium) {
    case BandwidthUpgradeRetryFrame::BLUETOOTH:
      return Medium::BLUETOOTH;
    case BandwidthUpgradeRetryFrame::WIFI_HOTSPOT:
      return Medium::WIFI_HOTSPOT;
    case BandwidthUpgradeRetryFrame::BLE:
      return Medium::BLE;
    case BandwidthUpgradeRetryFrame::BLE_L2CAP:
      return Medium::BLE_L2CAP;
    case BandwidthUpgradeRetryFrame::WIFI_LAN:
      return Medium::WIFI_LAN;
    case BandwidthUpgradeRetryFrame::WIFI_AWARE:
      return Medium::WIFI_AWARE;
    case BandwidthUpgradeRetryFrame::WIFI_AWARE_R4:
      return Medium::WIFI_AWARE_R4;
    case BandwidthUpgradeRetryFrame::NFC:
      return Medium::NFC;
    case BandwidthUpgradeRetryFrame::WIFI_DIRECT:
      return Medium::WIFI_DIRECT;
    case BandwidthUpgradeRetryFrame::WEB_RTC:
      return Medium::WEB_RTC;
    case BandwidthUpgradeRetryFrame::WEB_RTC_NON_CELLULAR:
      return Medium::WEB_RTC_NON_CELLULAR;
    case BandwidthUpgradeRetryFrame::USB:
      return Medium::USB;
    case BandwidthUpgradeRetryFrame::AWDL:
      return Medium::AWDL;
    default:
      return Medium::UNKNOWN_MEDIUM;
  }
}

}  // namespace

ExceptionOrOfflineFrame FromBytes(absl::string_view bytes) {
  OfflineFrame frame;

  if (frame.ParseFromString(bytes)) {
    Exception validation_exception = EnsureValidOfflineFrame(frame);
    if (validation_exception.Raised()) {
      return ExceptionOrOfflineFrame(validation_exception);
    }
    return ExceptionOrOfflineFrame(std::move(frame));
  } else {
    return ExceptionOrOfflineFrame(Exception::kInvalidProtocolBuffer);
  }
}

V1Frame::FrameType GetFrameType(const OfflineFrame& frame) {
  if ((frame.version() == OfflineFrame::V1) && frame.has_v1()) {
    return frame.v1().type();
  }

  return V1Frame::UNKNOWN_FRAME_TYPE;
}

std::string ForConnectionRequestConnections(
    const location::nearby::connections::ConnectionsDevice&
        proto_connections_device,
    const ConnectionInfo& connection_info) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::CONNECTION_REQUEST);
  auto* connection_request = v1_frame->mutable_connection_request();
  if (proto_connections_device.has_endpoint_id()) {
    connection_request->mutable_connections_device()->MergeFrom(
        proto_connections_device);
  }
  if (!connection_info.local_endpoint_id.empty()) {
    connection_request->set_endpoint_id(connection_info.local_endpoint_id);
  }
  if (!connection_info.local_endpoint_info.Empty()) {
    connection_request->set_endpoint_name(
        connection_info.local_endpoint_info.string_data());
    connection_request->set_endpoint_info(
        connection_info.local_endpoint_info.string_data());
  }
  connection_request->set_nonce(connection_info.nonce);
  auto* medium_metadata = connection_request->mutable_medium_metadata();
  medium_metadata->set_supports_5_ghz(connection_info.supports_5_ghz);
  if (!connection_info.bssid.empty())
    medium_metadata->set_bssid(connection_info.bssid);
  medium_metadata->set_ap_frequency(connection_info.ap_frequency);
  // Do not set ip_address in metadata since we don't know which interface or
  // address family will be used for connection.
  if (NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kEnableDynamicRoleSwitch) &&
      connection_info.medium_role.has_value()) {
    medium_metadata->mutable_medium_role()->MergeFrom(
        connection_info.medium_role.value());
  }
  if (!connection_info.supported_wifi_direct_auth_types.empty()) {
    for (const auto& auth_type :
         connection_info.supported_wifi_direct_auth_types) {
      medium_metadata->add_supported_wifi_direct_auth_types(
          WFDAuthTypeToMediumMetadataWFDAuthType(auth_type));
    }
  }
  if (!connection_info.supported_mediums.empty()) {
    for (const auto& medium : connection_info.supported_mediums) {
      connection_request->add_mediums(MediumToConnectionRequestMedium(medium));
    }
  }
  if (connection_info.keep_alive_interval_millis > 0) {
    connection_request->set_keep_alive_interval_millis(
        connection_info.keep_alive_interval_millis);
  }
  if (connection_info.keep_alive_timeout_millis > 0) {
    connection_request->set_keep_alive_timeout_millis(
        connection_info.keep_alive_timeout_millis);
  }

  return frame.SerializeAsString();
}

std::string ForConnectionRequestPresence(
    const location::nearby::connections::PresenceDevice& proto_presence_device,
    const ConnectionInfo& connection_info) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::CONNECTION_REQUEST);
  auto* connection_request = v1_frame->mutable_connection_request();
  if (!connection_info.local_endpoint_id.empty()) {
    connection_request->set_endpoint_id(proto_presence_device.endpoint_id());
  }
  if (!connection_info.local_endpoint_info.Empty()) {
    connection_request->set_endpoint_name(
        connection_info.local_endpoint_info.string_data());
    connection_request->set_endpoint_info(
        connection_info.local_endpoint_info.string_data());
  }
  connection_request->mutable_presence_device()->MergeFrom(
      proto_presence_device);
  connection_request->set_nonce(connection_info.nonce);
  auto* medium_metadata = connection_request->mutable_medium_metadata();
  medium_metadata->set_supports_5_ghz(connection_info.supports_5_ghz);
  if (!connection_info.bssid.empty())
    medium_metadata->set_bssid(connection_info.bssid);
  medium_metadata->set_ap_frequency(connection_info.ap_frequency);
  // Do not set ip_address in metadata since we don't know which interface or
  // address family will be used for connection.
  if (!connection_info.supported_mediums.empty()) {
    for (const auto& medium : connection_info.supported_mediums) {
      connection_request->add_mediums(MediumToConnectionRequestMedium(medium));
    }
  }
  if (connection_info.keep_alive_interval_millis > 0) {
    connection_request->set_keep_alive_interval_millis(
        connection_info.keep_alive_interval_millis);
  }
  if (connection_info.keep_alive_timeout_millis > 0) {
    connection_request->set_keep_alive_timeout_millis(
        connection_info.keep_alive_timeout_millis);
  }

  return frame.SerializeAsString();
}

std::string ForConnectionResponse(std::int32_t status, const OsInfo& os_info,
                                  const std::string& device_name) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::CONNECTION_RESPONSE);
  auto* sub_frame = v1_frame->mutable_connection_response();

  // For backward compatibility, here still sets both status and response
  // parameters until the response feature is roll out in all supported
  // devices.
  sub_frame->set_status(status);
  sub_frame->set_response(status == Status::kSuccess
                              ? ConnectionResponseFrame::ACCEPT
                              : ConnectionResponseFrame::REJECT);
  *sub_frame->mutable_os_info() = os_info;
  sub_frame->set_multiplex_socket_bitmask(0);
  sub_frame->set_safe_to_disconnect_version(
      NearbyFlags::GetInstance().GetInt64Flag(
          config_package_nearby::nearby_connections_feature::
              kSafeToDisconnectVersion));
  sub_frame->set_wifi_direct_device_name(device_name);

  return frame.SerializeAsString();
}

std::string ForDataPayloadTransfer(
    const PayloadTransferFrame::PayloadHeader& header,
    const PayloadTransferFrame::PayloadChunk& chunk) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::PAYLOAD_TRANSFER);
  auto* sub_frame = v1_frame->mutable_payload_transfer();
  sub_frame->set_packet_type(PayloadTransferFrame::DATA);
  *sub_frame->mutable_payload_header() = header;
  *sub_frame->mutable_payload_chunk() = chunk;

  return frame.SerializeAsString();
}

std::string ForControlPayloadTransfer(
    const PayloadTransferFrame::PayloadHeader& header,
    const PayloadTransferFrame::ControlMessage& control) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::PAYLOAD_TRANSFER);
  auto* sub_frame = v1_frame->mutable_payload_transfer();
  sub_frame->set_packet_type(PayloadTransferFrame::CONTROL);
  *sub_frame->mutable_payload_header() = header;
  *sub_frame->mutable_control_message() = control;

  return frame.SerializeAsString();
}

std::string ForPayloadAckPayloadTransfer(std::int64_t payload_id) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::PAYLOAD_TRANSFER);
  auto* sub_frame = v1_frame->mutable_payload_transfer();
  sub_frame->set_packet_type(PayloadTransferFrame::PAYLOAD_ACK);

  PayloadTransferFrame::PayloadHeader header;
  header.set_id(payload_id);
  header.set_total_size(kPayloadIndeterminateSize);
  *sub_frame->mutable_payload_header() = header;

  return frame.SerializeAsString();
}

std::string ForBwuWifiHotspotPathAvailable(
    BandwidthUpgradeNegotiationFrame::UpgradePathInfo::WifiHotspotCredentials
        credentials,
    bool supports_disabling_encryption) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::WIFI_HOTSPOT);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  upgrade_path_info->set_supports_disabling_encryption(
      supports_disabling_encryption);
  auto* wifi_hotspot_credentials =
      upgrade_path_info->mutable_wifi_hotspot_credentials();
  *wifi_hotspot_credentials = std::move(credentials);
  return frame.SerializeAsString();
}

std::string ForBwuWifiLanPathAvailable(
    const std::vector<ServiceAddress>& addresses) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::WIFI_LAN);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  auto* wifi_lan_socket = upgrade_path_info->mutable_wifi_lan_socket();
  if (!addresses.empty()) {
    // For compatibility with Android versions, only use IPv4 address.
    // IPv4 addresses are always at the end of the list.
    const auto& last_address = addresses.back();
    if (last_address.address.size() == 4) {
      wifi_lan_socket->set_ip_address(std::string(last_address.address.begin(),
                                                  last_address.address.end()));
      wifi_lan_socket->set_wifi_port(last_address.port);
    }
    for (const auto& address : addresses) {
      ServiceAddressToProto(address,
                            *(wifi_lan_socket->add_address_candidates()));
      VLOG(1) << "ForBwuWifiLanPathAvailable: " << address;
    }
  }
  return frame.SerializeAsString();
}

std::string ForBwuAwdlPathAvailable(const std::string& service_name,
                                    const std::string& service_type,
                                    const std::string& password,
                                    bool supports_disabling_encryption) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::AWDL);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  upgrade_path_info->set_supports_disabling_encryption(
      supports_disabling_encryption);
  auto* awdl_socket = upgrade_path_info->mutable_awdl_credentials();
  awdl_socket->set_service_name(service_name);
  awdl_socket->set_service_type(service_type);
  awdl_socket->set_password(password);

  return frame.SerializeAsString();
}

std::string ForBwuWifiAwarePathAvailable(const std::string& service_id,
                                         const std::string& service_info,
                                         const std::string& password,
                                         bool supports_disabling_encryption) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::WIFI_AWARE);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  upgrade_path_info->set_supports_disabling_encryption(
      supports_disabling_encryption);
  auto* wifi_aware_credentials =
      upgrade_path_info->mutable_wifi_aware_credentials();
  wifi_aware_credentials->set_service_id(service_id);
  wifi_aware_credentials->set_service_info(service_info);
  if (!password.empty()) wifi_aware_credentials->set_password(password);

  return frame.SerializeAsString();
}

std::string ForBwuWifiAwareR4PathAvailable(absl::string_view service_id,
                                           absl::string_view service_info,
                                           absl::string_view pmk,
                                           std::int32_t port,
                                           absl::string_view advertised_name,
                                           bool supports_disabling_encryption) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::WIFI_AWARE_R4);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  upgrade_path_info->set_supports_disabling_encryption(
      supports_disabling_encryption);
  auto* wifi_aware_r4_credentials =
      upgrade_path_info->mutable_wifi_aware_r4_credentials();
  wifi_aware_r4_credentials->set_service_id(service_id);
  wifi_aware_r4_credentials->set_service_info(service_info);
  wifi_aware_r4_credentials->set_pmk(pmk);
  wifi_aware_r4_credentials->set_port(port);
  if (!advertised_name.empty()) {
    wifi_aware_r4_credentials->set_advertised_name(advertised_name);
  }

  return frame.SerializeAsString();
}

std::string ForBwuWifiDirectPathAvailable(
    const std::string& ssid, const std::string& password, std::int32_t port,
    std::int32_t frequency, bool supports_disabling_encryption,
    const std::string& gateway, const std::string& device_name,
    const std::string& pin) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::WIFI_DIRECT);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  upgrade_path_info->set_supports_disabling_encryption(
      supports_disabling_encryption);
  auto* wifi_direct_credentials =
      upgrade_path_info->mutable_wifi_direct_credentials();
  wifi_direct_credentials->set_ssid(ssid);
  wifi_direct_credentials->set_password(password);
  wifi_direct_credentials->set_port(port);
  wifi_direct_credentials->set_frequency(frequency);
  wifi_direct_credentials->set_gateway(gateway);
  wifi_direct_credentials->set_device_name(device_name);
  wifi_direct_credentials->set_pin(pin);

  return frame.SerializeAsString();
}

std::string ForBwuBluetoothPathAvailable(const std::string& service_id,
                                         MacAddress mac_address) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::BLUETOOTH);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  auto* bluetooth_credentials =
      upgrade_path_info->mutable_bluetooth_credentials();
  bluetooth_credentials->set_mac_address(mac_address.ToString());
  bluetooth_credentials->set_service_name(service_id);

  return frame.SerializeAsString();
}

std::string ForBwuWebrtcPathAvailable(const std::string& peer_id,
                                      const LocationHint& location_hint) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(UpgradePathInfo::WEB_RTC);
  upgrade_path_info->set_supports_client_introduction_ack(true);
  auto* webrtc_credentials = upgrade_path_info->mutable_web_rtc_credentials();
  webrtc_credentials->set_peer_id(peer_id);
  auto* local_location_hint = webrtc_credentials->mutable_location_hint();
  *local_location_hint = location_hint;

  return frame.SerializeAsString();
}

std::string ForBwuLastWrite() {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::LAST_WRITE_TO_PRIOR_CHANNEL);

  return frame.SerializeAsString();
}

std::string ForBwuSafeToClose() {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::SAFE_TO_CLOSE_PRIOR_CHANNEL);

  return frame.SerializeAsString();
}

std::string ForBwuIntroduction(const std::string& endpoint_id,
                               const std::string& last_endpoint_id,
                               bool supports_disabling_encryption) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::CLIENT_INTRODUCTION);
  auto* client_introduction = sub_frame->mutable_client_introduction();
  client_introduction->set_endpoint_id(endpoint_id);
  client_introduction->set_supports_disabling_encryption(
      supports_disabling_encryption);
  if (!last_endpoint_id.empty()) {
    client_introduction->set_last_endpoint_id(last_endpoint_id);
  }

  return frame.SerializeAsString();
}

std::string ForBwuIntroductionAck() {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::CLIENT_INTRODUCTION_ACK);

  return frame.SerializeAsString();
}

std::string ForBwuFailure(const UpgradePathInfo& info) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(BandwidthUpgradeNegotiationFrame::UPGRADE_FAILURE);
  *sub_frame->mutable_upgrade_path_info() = info;

  return frame.SerializeAsString();
}

std::string ForBwuPathRequest(Medium medium, const std::vector<Medium>& mediums,
                              const MediumRole& medium_role,
                              bool supports_5_ghz) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION);
  auto* sub_frame = v1_frame->mutable_bandwidth_upgrade_negotiation();
  sub_frame->set_event_type(
      BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_REQUEST);
  auto* upgrade_path_info = sub_frame->mutable_upgrade_path_info();
  upgrade_path_info->set_medium(MediumToUpgradePathInfoMedium(medium));
  auto* upgrade_path_request =
      upgrade_path_info->mutable_upgrade_path_request();
  for (const auto& medium : mediums) {
    upgrade_path_request->add_mediums(MediumToUpgradePathInfoMedium(medium));
  }
  LOG(INFO) << "ForBwuPathRequest: supports_5_ghz: " << supports_5_ghz;
  upgrade_path_request->mutable_medium_meta_data()->set_supports_5_ghz(
      supports_5_ghz);
  auto* role =
      upgrade_path_request->mutable_medium_meta_data()->mutable_medium_role();
  role->MergeFrom(medium_role);

  return frame.SerializeAsString();
}

std::string ForKeepAlive() {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::KEEP_ALIVE);
  v1_frame->mutable_keep_alive();

  return frame.SerializeAsString();
}

std::string ForKeepAlive(bool ack, uint32_t seq_num) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::KEEP_ALIVE);
  KeepAliveFrame* keep_alive = v1_frame->mutable_keep_alive();
  keep_alive->set_ack(ack);
  keep_alive->set_seq_num(seq_num);
  return frame.SerializeAsString();
}

std::string ForDisconnection(bool request_safe_to_disconnect,
                             bool ack_safe_to_disconnect) {
  OfflineFrame frame;

  frame.set_version(OfflineFrame::V1);
  auto* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::DISCONNECTION);
  auto* disconnection = v1_frame->mutable_disconnection();
  disconnection->set_request_safe_to_disconnect(request_safe_to_disconnect);
  disconnection->set_ack_safe_to_disconnect(ack_safe_to_disconnect);

  return frame.SerializeAsString();
}

UpgradePathInfo::Medium MediumToUpgradePathInfoMedium(Medium medium) {
  switch (medium) {
    case Medium::MDNS:
      return UpgradePathInfo::MDNS;
    case Medium::BLUETOOTH:
      return UpgradePathInfo::BLUETOOTH;
    case Medium::WIFI_HOTSPOT:
      return UpgradePathInfo::WIFI_HOTSPOT;
    case Medium::BLE:
      return UpgradePathInfo::BLE;
    case Medium::WIFI_LAN:
      return UpgradePathInfo::WIFI_LAN;
    case Medium::WIFI_AWARE:
      return UpgradePathInfo::WIFI_AWARE;
    case Medium::WIFI_AWARE_R4:
      return UpgradePathInfo::WIFI_AWARE_R4;
    case Medium::NFC:
      return UpgradePathInfo::NFC;
    case Medium::WIFI_DIRECT:
      return UpgradePathInfo::WIFI_DIRECT;
    case Medium::WEB_RTC:
      return UpgradePathInfo::WEB_RTC;
    case Medium::WEB_RTC_NON_CELLULAR:
      return UpgradePathInfo::WEB_RTC_NON_CELLULAR;
    case Medium::USB:
      return UpgradePathInfo::USB;
    case Medium::AWDL:
      return UpgradePathInfo::AWDL;
    default:
      return UpgradePathInfo::UNKNOWN_MEDIUM;
  }
}

Medium UpgradePathInfoMediumToMedium(UpgradePathInfo::Medium medium) {
  switch (medium) {
    case UpgradePathInfo::MDNS:
      return Medium::MDNS;
    case UpgradePathInfo::BLUETOOTH:
      return Medium::BLUETOOTH;
    case UpgradePathInfo::WIFI_HOTSPOT:
      return Medium::WIFI_HOTSPOT;
    case UpgradePathInfo::BLE:
      return Medium::BLE;
    case UpgradePathInfo::WIFI_LAN:
      return Medium::WIFI_LAN;
    case UpgradePathInfo::WIFI_AWARE:
      return Medium::WIFI_AWARE;
    case UpgradePathInfo::WIFI_AWARE_R4:
      return Medium::WIFI_AWARE_R4;
    case UpgradePathInfo::NFC:
      return Medium::NFC;
    case UpgradePathInfo::WIFI_DIRECT:
      return Medium::WIFI_DIRECT;
    case UpgradePathInfo::WEB_RTC:
      return Medium::WEB_RTC;
    case UpgradePathInfo::WEB_RTC_NON_CELLULAR:
      return Medium::WEB_RTC_NON_CELLULAR;
    case UpgradePathInfo::USB:
      return Medium::USB;
    case UpgradePathInfo::AWDL:
      return Medium::AWDL;
    default:
      return Medium::UNKNOWN_MEDIUM;
  }
}

ConnectionRequestFrame::Medium MediumToConnectionRequestMedium(Medium medium) {
  switch (medium) {
    case Medium::MDNS:
      return ConnectionRequestFrame::MDNS;
    case Medium::BLUETOOTH:
      return ConnectionRequestFrame::BLUETOOTH;
    case Medium::WIFI_HOTSPOT:
      return ConnectionRequestFrame::WIFI_HOTSPOT;
    case Medium::BLE:
      return ConnectionRequestFrame::BLE;
    case Medium::BLE_L2CAP:
      return ConnectionRequestFrame::BLE_L2CAP;
    case Medium::WIFI_LAN:
      return ConnectionRequestFrame::WIFI_LAN;
    case Medium::WIFI_AWARE:
      return ConnectionRequestFrame::WIFI_AWARE;
    case Medium::WIFI_AWARE_R4:
      return ConnectionRequestFrame::WIFI_AWARE_R4;
    case Medium::NFC:
      return ConnectionRequestFrame::NFC;
    case Medium::WIFI_DIRECT:
      return ConnectionRequestFrame::WIFI_DIRECT;
    case Medium::WEB_RTC:
      return ConnectionRequestFrame::WEB_RTC;
    case Medium::WEB_RTC_NON_CELLULAR:
      return ConnectionRequestFrame::WEB_RTC_NON_CELLULAR;
    case Medium::USB:
      return ConnectionRequestFrame::USB;
    case Medium::AWDL:
      return ConnectionRequestFrame::AWDL;
    default:
      return ConnectionRequestFrame::UNKNOWN_MEDIUM;
  }
}

Medium ConnectionRequestMediumToMedium(ConnectionRequestFrame::Medium medium) {
  switch (medium) {
    case ConnectionRequestFrame::MDNS:
      return Medium::MDNS;
    case ConnectionRequestFrame::BLUETOOTH:
      return Medium::BLUETOOTH;
    case ConnectionRequestFrame::WIFI_HOTSPOT:
      return Medium::WIFI_HOTSPOT;
    case ConnectionRequestFrame::BLE:
      return Medium::BLE;
    case ConnectionRequestFrame::BLE_L2CAP:
      return Medium::BLE_L2CAP;
    case ConnectionRequestFrame::WIFI_LAN:
      return Medium::WIFI_LAN;
    case ConnectionRequestFrame::WIFI_AWARE:
      return Medium::WIFI_AWARE;
    case ConnectionRequestFrame::WIFI_AWARE_R4:
      return Medium::WIFI_AWARE_R4;
    case ConnectionRequestFrame::NFC:
      return Medium::NFC;
    case ConnectionRequestFrame::WIFI_DIRECT:
      return Medium::WIFI_DIRECT;
    case ConnectionRequestFrame::WEB_RTC:
      return Medium::WEB_RTC;
    case ConnectionRequestFrame::WEB_RTC_NON_CELLULAR:
      return Medium::WEB_RTC_NON_CELLULAR;
    case ConnectionRequestFrame::USB:
      return Medium::USB;
    case ConnectionRequestFrame::AWDL:
      return Medium::AWDL;
    default:
      return Medium::UNKNOWN_MEDIUM;
  }
}

std::vector<Medium> ConnectionRequestMediumsToMediums(
    const ConnectionRequestFrame& frame) {
  std::vector<Medium> result;
  for (const auto& int_medium : frame.mediums()) {
    result.push_back(ConnectionRequestMediumToMedium(
        static_cast<ConnectionRequestFrame::Medium>(int_medium)));
  }
  return result;
}

std::vector<Medium> BandwidthUpgradeRetryMediumsToMediums(
    const BandwidthUpgradeRetryFrame& frame) {
  std::vector<Medium> result;
  for (int int_medium : frame.supported_medium()) {
    Medium medium = BandwidthUpgradeRetryMediumToMedium(
        static_cast<BandwidthUpgradeRetryFrame::Medium>(int_medium));
    if (!absl::c_linear_search(result, medium)) {
      result.push_back(medium);
    }
  }
  return result;
}

MediumMetadata::WifiDirectAuthType WFDAuthTypeToMediumMetadataWFDAuthType(
    WifiDirectAuthType wifi_direct_auth_type) {
  switch (wifi_direct_auth_type) {
    case WifiDirectAuthType::WIFI_DIRECT_WITH_PASSWORD:
      return MediumMetadata::WIFI_DIRECT_WITH_PASSWORD;
    case WifiDirectAuthType::WIFI_DIRECT_WITH_DEVICE_NAME:
      return MediumMetadata::WIFI_DIRECT_WITH_DEVICE_NAME;
    default:
      return MediumMetadata::WIFI_DIRECT_TYPE_UNKNOWN;
  }
}

WifiDirectAuthType MediumMetadataWFDAuthTypeToWFDAuthType(
    MediumMetadata::WifiDirectAuthType wifi_direct_auth_type) {
  switch (wifi_direct_auth_type) {
    case MediumMetadata::WIFI_DIRECT_WITH_PASSWORD:
      return WifiDirectAuthType::WIFI_DIRECT_WITH_PASSWORD;
    case MediumMetadata::WIFI_DIRECT_WITH_DEVICE_NAME:
      return WifiDirectAuthType::WIFI_DIRECT_WITH_DEVICE_NAME;
    default:
      return WifiDirectAuthType::WIFI_DIRECT_TYPE_UNKNOWN;
  }
}

std::vector<WifiDirectAuthType> MediumMetadataWFDAuthTypesToWFDAuthTypes(
    const MediumMetadata& medium_metadata) {
  std::vector<WifiDirectAuthType> result;
  for (const auto& int_wifi_direct_auth_type :
       medium_metadata.supported_wifi_direct_auth_types()) {
    // The int_wifi_direct_auth_type is guaranteed to be a valid
    // MediumMetadata::WifiDirectAuthType by the proto spec.
    result.push_back(MediumMetadataWFDAuthTypeToWFDAuthType(
        static_cast<MediumMetadata::WifiDirectAuthType>(
            int_wifi_direct_auth_type)));
  }
  return result;
}

}  // namespace nearby::connections::parser
