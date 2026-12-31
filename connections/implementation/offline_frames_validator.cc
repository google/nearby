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

#include "connections/implementation/offline_frames_validator.h"

#include <cstddef>
#include <cstdint>
#include <regex>  //NOLINT
#include <string>

#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/proto/offline_wire_formats.pb.h"
#include "connections/medium_selector.h"
#include "internal/platform/exception.h"
#include "internal/platform/logging.h"
#include "internal/platform/service_address.h"
#include "sharing/internal/base/utf_string_conversions.h"

namespace nearby {
namespace connections {

namespace parser {
namespace {

using PayloadChunk =
    ::location::nearby::connections::PayloadTransferFrame::PayloadChunk;
using ControlMessage =
    ::location::nearby::connections::PayloadTransferFrame::ControlMessage;
using ClientIntroduction = ::location::nearby::connections::
    BandwidthUpgradeNegotiationFrame::ClientIntroduction;
using WifiHotspotCredentials = UpgradePathInfo::WifiHotspotCredentials;
using WifiLanSocket = UpgradePathInfo::WifiLanSocket;
using WifiAwareCredentials = UpgradePathInfo::WifiAwareCredentials;
using WifiAwareR4Credentials = UpgradePathInfo::WifiAwareR4Credentials;
using WifiDirectCredentials = UpgradePathInfo::WifiDirectCredentials;
using AwdlCredentials = UpgradePathInfo::AwdlCredentials;
using BluetoothCredentials = UpgradePathInfo::BluetoothCredentials;
using WebRtcCredentials = UpgradePathInfo::WebRtcCredentials;
using Medium = ::nearby::connections::Medium;
using ::location::nearby::connections::BandwidthUpgradeNegotiationFrame;
using ::location::nearby::connections::BandwidthUpgradeRetryFrame;
using ::location::nearby::connections::ConnectionRequestFrame;
using ::location::nearby::connections::ConnectionResponseFrame;
using ::location::nearby::connections::PayloadTransferFrame;
using ::location::nearby::connections::V1Frame;

constexpr absl::string_view kIpv4PatternString{
    "^([01]?\\d\\d?|2[0-4]\\d|25[0-5])\\."
    "([01]?\\d\\d?|2[0-4]\\d|25[0-5])\\."
    "([01]?\\d\\d?|2[0-4]\\d|25[0-5])\\."
    "([01]?\\d\\d?|2[0-4]\\d|25[0-5])$"};
constexpr absl::string_view kWifiDirectSsidPatternString{
    "^DIRECT-[a-zA-Z0-9]{2}.*$"};
constexpr int kWifiDirectSsidMaxLength = 32;
constexpr int kWifiPasswordSsidMinLength = 8;
constexpr int kWifiPasswordSsidMaxLength = 64;
// For Windows Wifi Direct based on WinRT Windows.Devices.WiFiDirect, user can't
// choose pin when pairing with the other device. Instead, When GO is created, a
// pin is created by OS. But at this stage, BWU has already sent device name as
// credential to GC for connection. Current BWU design has no way to send second
// ForBwuWifiDirectPathAvailable frame with pin as crdential to GC. To avoid
// major change in BWU structure, we decided to use ConfirmOnly(Push Button) for
// WPS, so no pin is required, the min length should be 0.
constexpr int kWifiDirectPinMinLength = 0;
constexpr int kWifiDirectPinMaxLength = 16;

inline bool WithinRange(int value, int min, int max) {
  return value >= min && value <= max;
}

bool IsValidWifiLanServiceAddress(const ServiceAddress& service_address) {
  return !service_address.IsLoopbackAddress() &&
         !service_address.IsLinkLocalAddress();
}

Exception EnsureValidConnectionRequestFrame(
    const ConnectionRequestFrame& frame) {
  if (frame.endpoint_id().empty()) return {Exception::kInvalidProtocolBuffer};
  if (frame.endpoint_name().empty()) return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be
  // null-checked for this frame. Parameter checking (eg. must be within this
  // range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidConnectionResponseFrame(
    const ConnectionResponseFrame& frame) {
  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidPayloadTransferDataFrame(const PayloadChunk& payload_chunk,
                                              std::int64_t totalSize) {
  if (!payload_chunk.has_flags()) {
    LOG(ERROR) << "Missing payload chunk flags";
    return {Exception::kInvalidProtocolBuffer};
  }

  // Special case. The body can be null iff the chunk is flagged as the last
  // chunk.
  bool is_last_chunk = (payload_chunk.flags() &
                        PayloadTransferFrame::PayloadChunk::LAST_CHUNK) != 0;
  if (!payload_chunk.has_body() && !is_last_chunk) {
    LOG(ERROR) << "Missing payload chunk body";
    return {Exception::kInvalidProtocolBuffer};
  }
  if (!payload_chunk.has_offset() || payload_chunk.offset() < 0) {
    LOG(ERROR) << "Invalid payload chunk offset";
    return {Exception::kInvalidProtocolBuffer};
  }
  if (totalSize != kPayloadIndeterminateSize &&
      totalSize < payload_chunk.offset()) {
    LOG(ERROR) << "Payload chunk offset > totalSize";
    return {Exception::kInvalidProtocolBuffer};
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidPayloadTransferControlFrame(
    const ControlMessage& control_message, std::int64_t totalSize) {
  if (!control_message.has_offset() || control_message.offset() < 0) {
    LOG(ERROR) << "Invalid control message offset";
    return {Exception::kInvalidProtocolBuffer};
  }
  if (totalSize != kPayloadIndeterminateSize &&
      totalSize < control_message.offset()) {
    LOG(ERROR) << "Control message offset > totalSize";
    return {Exception::kInvalidProtocolBuffer};
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

bool CheckForIllegalCharacters(absl::string_view toBeValidated,
                               const absl::string_view illegalPatterns[],
                               size_t illegalPatternsSize) {
  if (toBeValidated.empty()) {
    return false;
  }

  // Null bytes are rejected to prevent null-byte injection attacks. C-style
  // APIs (like system file operations) treat '\0' as a string terminator,
  // whereas C++ strings can contain them. This discrepancy can lead to
  // validation bypasses (e.g., validating "file.sh\0.png" as a PNG but
  // creating "file.sh" on disk).
  if (absl::StrContains(toBeValidated, '\0') ||
      !nearby::utils::IsStringUtf8(toBeValidated)) {
    return true;
  }

  for (int index = 0; index < illegalPatternsSize; index++) {
    if (absl::StrContains(toBeValidated, illegalPatterns[index])) {
      return true;
    }
  }
  return false;
}

Exception EnsureValidPayloadTransferFrame(const PayloadTransferFrame& frame) {
  if (!frame.has_payload_header()) {
    LOG(ERROR) << "Missing payload header";
    return {Exception::kInvalidProtocolBuffer};
  }
  if (frame.packet_type() == PayloadTransferFrame::PAYLOAD_ACK) {
    // Phone side code doesn't set "total_size" for "payload_header", so skip
    // checking it.
    return {Exception::kSuccess};
  }
  if (!frame.payload_header().has_total_size() ||
      (frame.payload_header().total_size() < 0 &&
       frame.payload_header().total_size() != kPayloadIndeterminateSize)) {
    LOG(ERROR) << "Invalid payload header size";
    return {Exception::kInvalidProtocolBuffer};
  }
  if (frame.payload_header().has_type() &&
      frame.payload_header().type() ==
          location::nearby::connections::PayloadTransferFrame::PayloadHeader::
              FILE) {
    if (frame.payload_header().has_file_name()) {
      const std::string& file_name = frame.payload_header().file_name();
      if (CheckForIllegalCharacters(file_name, kIllegalFileNamePatterns,
                                    kIllegalFileNamePatternsSize)) {
        LOG(ERROR) << "File name (hex) " << absl::BytesToHexString(file_name)
                   << " has illegal characters or invalid UTF-8";
        return {Exception::kIllegalCharacters};
      }
    }
    if (frame.payload_header().has_parent_folder()) {
      const std::string& parent_folder = frame.payload_header().parent_folder();
      if (CheckForIllegalCharacters(parent_folder, kIllegalParentFolderPatterns,
                                    kIllegalParentFolderPatternsSize)) {
        LOG(ERROR) << "Parent folder (hex) "
                   << absl::BytesToHexString(parent_folder)
                   << " has illegal characters or invalid UTF-8";
        return {Exception::kIllegalCharacters};
      }
    }
  }
  if (!frame.has_packet_type()) {
    LOG(ERROR) << "Missing packet type";
    return {Exception::kInvalidProtocolBuffer};
  }
  switch (frame.packet_type()) {
    case PayloadTransferFrame::DATA:
      if (frame.has_payload_chunk()) {
        return EnsureValidPayloadTransferDataFrame(
            frame.payload_chunk(), frame.payload_header().total_size());
      }
      LOG(ERROR) << "Missing payload chunk";
      return {Exception::kInvalidProtocolBuffer};

    case PayloadTransferFrame::CONTROL:
      if (frame.has_control_message()) {
        return EnsureValidPayloadTransferControlFrame(
            frame.control_message(), frame.payload_header().total_size());
      }
      LOG(ERROR) << "Missing control message";
      return {Exception::kInvalidProtocolBuffer};

    default:
      break;
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeWifiHotspotPathAvailableFrame(
    const WifiHotspotCredentials& wifi_hotspot_credentials) {
  if (!wifi_hotspot_credentials.has_ssid())
    return {Exception::kInvalidProtocolBuffer};
  if (!wifi_hotspot_credentials.has_password() ||
      !WithinRange(wifi_hotspot_credentials.password().length(),
                   kWifiPasswordSsidMinLength, kWifiPasswordSsidMaxLength))
    return {Exception::kInvalidProtocolBuffer};

  if ((!wifi_hotspot_credentials.has_gateway() ||
       wifi_hotspot_credentials.gateway().empty()) &&
      wifi_hotspot_credentials.address_candidates_size() == 0) {
    return {Exception::kInvalidProtocolBuffer};
  }

  const std::regex ip4_pattern(std::string(kIpv4PatternString).c_str());
  if (wifi_hotspot_credentials.has_gateway() &&
      !wifi_hotspot_credentials.gateway().empty()) {
    if (!(std::regex_match(wifi_hotspot_credentials.gateway(), ip4_pattern))) {
      return {Exception::kInvalidProtocolBuffer};
    }
    if (!wifi_hotspot_credentials.has_port() ||
        !WithinRange(wifi_hotspot_credentials.port(), 1, 65535)) {
      return {Exception::kInvalidProtocolBuffer};
    }
  }

  for (const auto& address_candidate :
       wifi_hotspot_credentials.address_candidates()) {
    ServiceAddress service_address;
    if (!ServiceAddressFromProto(address_candidate, service_address)) {
      return {Exception::kInvalidProtocolBuffer};
    }
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeWifiLanPathAvailableFrame(
    const WifiLanSocket& wifi_lan_socket) {
  if ((!wifi_lan_socket.has_ip_address() || wifi_lan_socket.wifi_port() <= 0) &&
      wifi_lan_socket.address_candidates_size() == 0) {
    return {Exception::kInvalidProtocolBuffer};
  }

  if (wifi_lan_socket.has_ip_address()) {
    location::nearby::connections::ServiceAddress proto;
    proto.set_ip_address(wifi_lan_socket.ip_address());
    proto.set_port(wifi_lan_socket.wifi_port());
    ServiceAddress service_address;
    if (!ServiceAddressFromProto(proto, service_address)) {
      return {Exception::kInvalidProtocolBuffer};
    }
    if (!IsValidWifiLanServiceAddress(service_address)) {
      return {Exception::kInvalidProtocolBuffer};
    }
  }

  for (const auto& address_candidate : wifi_lan_socket.address_candidates()) {
    ServiceAddress service_address;
    if (!ServiceAddressFromProto(address_candidate, service_address)) {
      return {Exception::kInvalidProtocolBuffer};
    }
    if (!IsValidWifiLanServiceAddress(service_address)) {
      return {Exception::kInvalidProtocolBuffer};
    }
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeWifiAwarePathAvailableFrame(
    const WifiAwareCredentials& wifi_aware_credentials) {
  if (!wifi_aware_credentials.has_service_id())
    return {Exception::kInvalidProtocolBuffer};
  if (!wifi_aware_credentials.has_service_info())
    return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeWifiAwareR4PathAvailableFrame(
    const WifiAwareR4Credentials& wifi_aware_r4_credentials) {
  if (!wifi_aware_r4_credentials.has_service_id())
    return {Exception::kInvalidProtocolBuffer};
  if (!wifi_aware_r4_credentials.has_service_info())
    return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeWifiDirectPathAvailableFrame(
    const WifiDirectCredentials& wifi_direct_credentials) {
  if (!wifi_direct_credentials.has_frequency() ||
      wifi_direct_credentials.frequency() < -1)
    return {Exception::kInvalidProtocolBuffer};

  const std::regex ssid_pattern(
      std::string(kWifiDirectSsidPatternString).c_str());
  bool ssid_valid =
      wifi_direct_credentials.has_ssid() &&
      wifi_direct_credentials.ssid().length() <= kWifiDirectSsidMaxLength &&
      std::regex_match(wifi_direct_credentials.ssid(), ssid_pattern);
  bool password_valid =
      wifi_direct_credentials.has_password() &&
      WithinRange(wifi_direct_credentials.password().length(),
                  kWifiPasswordSsidMinLength, kWifiPasswordSsidMaxLength);
  bool device_name_valid =
      wifi_direct_credentials.has_device_name() &&
      wifi_direct_credentials.device_name().length() < kWifiDirectSsidMaxLength;
  bool pin_valid =
      wifi_direct_credentials.has_pin() &&
      WithinRange(wifi_direct_credentials.pin().length(),
                  kWifiDirectPinMinLength, kWifiDirectPinMaxLength);

  if ((ssid_valid && password_valid) || (device_name_valid && pin_valid))
    return {Exception::kSuccess};
  return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
}

Exception EnsureValidBandwidthUpgradeBluetoothPathAvailableFrame(
    const BluetoothCredentials& bluetooth_credentials) {
  if (!bluetooth_credentials.has_service_name())
    return {Exception::kInvalidProtocolBuffer};
  if (!bluetooth_credentials.has_mac_address())
    return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeWebRtcPathAvailableFrame(
    const WebRtcCredentials& web_rtc_credentials) {
  if (!web_rtc_credentials.has_peer_id())
    return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

bool IsValidAwdlCredentialField(absl::string_view value) {
  return !value.empty() && !absl::StrContains(value, '\0') &&
         nearby::utils::IsStringUtf8(value);
}

Exception EnsureValidBandwidthUpgradeAwdlPathAvailableFrame(
    const AwdlCredentials& awdl_credentials) {
  if (!IsValidAwdlCredentialField(awdl_credentials.service_name()) ||
      !IsValidAwdlCredentialField(awdl_credentials.service_type()) ||
      !IsValidAwdlCredentialField(awdl_credentials.password())) {
    return {Exception::kInvalidProtocolBuffer};
  }

  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradePathAvailableFrame(
    const UpgradePathInfo& upgrade_path_info) {
  if (!upgrade_path_info.has_medium())
    return {Exception::kInvalidProtocolBuffer};
  switch (static_cast<Medium>(upgrade_path_info.medium())) {
    case Medium::WIFI_HOTSPOT:
      if (upgrade_path_info.has_wifi_hotspot_credentials()) {
        return EnsureValidBandwidthUpgradeWifiHotspotPathAvailableFrame(
            upgrade_path_info.wifi_hotspot_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::WIFI_LAN:
      if (upgrade_path_info.has_wifi_lan_socket()) {
        return EnsureValidBandwidthUpgradeWifiLanPathAvailableFrame(
            upgrade_path_info.wifi_lan_socket());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::WIFI_AWARE:
      if (upgrade_path_info.has_wifi_aware_credentials()) {
        return EnsureValidBandwidthUpgradeWifiAwarePathAvailableFrame(
            upgrade_path_info.wifi_aware_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::WIFI_AWARE_R4:
      if (upgrade_path_info.has_wifi_aware_r4_credentials()) {
        return EnsureValidBandwidthUpgradeWifiAwareR4PathAvailableFrame(
            upgrade_path_info.wifi_aware_r4_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::WIFI_DIRECT:
      if (upgrade_path_info.has_wifi_direct_credentials()) {
        return EnsureValidBandwidthUpgradeWifiDirectPathAvailableFrame(
            upgrade_path_info.wifi_direct_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::BLUETOOTH:
      if (upgrade_path_info.has_bluetooth_credentials()) {
        return EnsureValidBandwidthUpgradeBluetoothPathAvailableFrame(
            upgrade_path_info.bluetooth_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::WEB_RTC:
      if (upgrade_path_info.has_web_rtc_credentials()) {
        return EnsureValidBandwidthUpgradeWebRtcPathAvailableFrame(
            upgrade_path_info.web_rtc_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    case Medium::AWDL:
      if (upgrade_path_info.has_awdl_credentials()) {
        return EnsureValidBandwidthUpgradeAwdlPathAvailableFrame(
            upgrade_path_info.awdl_credentials());
      }
      return {Exception::kInvalidProtocolBuffer};

    default:
      break;
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeClientIntroductionFrame(
    const ClientIntroduction& client_introduction) {
  if (!client_introduction.has_endpoint_id())
    return {Exception::kInvalidProtocolBuffer};

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeNegotiationFrame(
    const BandwidthUpgradeNegotiationFrame& frame) {
  if (!frame.has_event_type()) return {Exception::kInvalidProtocolBuffer};

  switch (frame.event_type()) {
    case BandwidthUpgradeNegotiationFrame::UPGRADE_PATH_AVAILABLE:
      if (frame.has_upgrade_path_info()) {
        return EnsureValidBandwidthUpgradePathAvailableFrame(
            frame.upgrade_path_info());
      }
      return {Exception::kInvalidProtocolBuffer};

    case BandwidthUpgradeNegotiationFrame::CLIENT_INTRODUCTION:
      if (frame.has_client_introduction()) {
        return EnsureValidBandwidthUpgradeClientIntroductionFrame(
            frame.client_introduction());
      }
      return {Exception::kInvalidProtocolBuffer};

    default:
      break;
  }

  // For backwards compatibility reasons, no other fields should be null-checked
  // for this frame. Parameter checking (eg. must be within this range) is fine.
  return {Exception::kSuccess};
}

Exception EnsureValidBandwidthUpgradeRetryFrame(
    const BandwidthUpgradeRetryFrame& frame) {
  // An empty `supported_medium` list (`supported_medium_size() == 0`) is valid:
  // `is_request = true` frames omit mediums when querying the peer, and
  // empty-list updates are accepted and treated as a no-op by the receiver.
  //
  // Reject duplicates instead of enforcing an arbitrary length cap, and reject
  // `UNKNOWN_MEDIUM` (0) as well as deprecated/reserved `MDNS` (1; omitted from
  // `BandwidthUpgradeRetryFrame::Medium`, so `Medium_IsValid(1)` is false). For
  // wire frames, the proto2 closed enum routes unknown values to unknown
  // fields; the `Medium_IsValid` check below also guards in-memory frames
  // against out-of-range shifts into `seen_mediums`.
  static_assert(BandwidthUpgradeRetryFrame::Medium_MIN >= 0 &&
                    BandwidthUpgradeRetryFrame::Medium_MAX < 64,
                "Update seen_mediums bitmask width for new Medium values.");
  uint64_t seen_mediums = 0;
  for (int medium : frame.supported_medium()) {
    if (!BandwidthUpgradeRetryFrame::Medium_IsValid(medium) ||
        medium == BandwidthUpgradeRetryFrame::UNKNOWN_MEDIUM) {
      LOG(ERROR) << "Invalid supported medium in bandwidth upgrade retry: "
                 << medium;
      return {Exception::kInvalidProtocolBuffer};
    }
    const uint64_t bit = uint64_t{1} << medium;
    if ((seen_mediums & bit) != 0) {
      LOG(ERROR) << "Duplicate supported medium in bandwidth upgrade retry: "
                 << medium;
      return {Exception::kInvalidProtocolBuffer};
    }
    seen_mediums |= bit;
  }
  return {Exception::kSuccess};
}

}  // namespace

Exception EnsureValidOfflineFrame(
    const location::nearby::connections::OfflineFrame& offline_frame) {
  V1Frame::FrameType frame_type = GetFrameType(offline_frame);
  switch (frame_type) {
    case V1Frame::CONNECTION_REQUEST:
      if (offline_frame.has_v1() &&
          offline_frame.v1().has_connection_request()) {
        return EnsureValidConnectionRequestFrame(
            offline_frame.v1().connection_request());
      }
      LOG(ERROR) << "Missing connection request";
      return {Exception::kInvalidProtocolBuffer};

    case V1Frame::CONNECTION_RESPONSE:
      if (offline_frame.has_v1() &&
          offline_frame.v1().has_connection_response()) {
        return EnsureValidConnectionResponseFrame(
            offline_frame.v1().connection_response());
      }
      LOG(ERROR) << "Missing connection response";
      return {Exception::kInvalidProtocolBuffer};

    case V1Frame::PAYLOAD_TRANSFER:
      if (offline_frame.has_v1() && offline_frame.v1().has_payload_transfer()) {
        return EnsureValidPayloadTransferFrame(
            offline_frame.v1().payload_transfer());
      }
      LOG(ERROR) << "Missing payload transfer";
      return {Exception::kInvalidProtocolBuffer};

    case V1Frame::BANDWIDTH_UPGRADE_NEGOTIATION:
      if (offline_frame.has_v1() &&
          offline_frame.v1().has_bandwidth_upgrade_negotiation()) {
        return EnsureValidBandwidthUpgradeNegotiationFrame(
            offline_frame.v1().bandwidth_upgrade_negotiation());
      }
      LOG(ERROR) << "Missing bandwidth upgrade negotiation";
      return {Exception::kInvalidProtocolBuffer};

    case V1Frame::BANDWIDTH_UPGRADE_RETRY:
      if (offline_frame.has_v1() &&
          offline_frame.v1().has_bandwidth_upgrade_retry()) {
        return EnsureValidBandwidthUpgradeRetryFrame(
            offline_frame.v1().bandwidth_upgrade_retry());
      }
      LOG(ERROR) << "Missing bandwidth upgrade retry";
      return {Exception::kInvalidProtocolBuffer};

    case V1Frame::KEEP_ALIVE:
    case V1Frame::UNKNOWN_FRAME_TYPE:
    default:
      // Nothing to check for these frames.
      break;
  }
  return {Exception::kSuccess};
}

}  // namespace parser
}  // namespace connections
}  // namespace nearby
