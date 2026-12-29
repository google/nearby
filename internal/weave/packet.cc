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

#include "internal/weave/packet.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "internal/platform/byte_array.h"

namespace nearby {
namespace weave {

namespace {
constexpr uint8_t kControlType = 0b10000000;
constexpr uint8_t kDataType = 0b00000000;
constexpr uint8_t kMaskPacketCounter = 0b01110000;
constexpr uint8_t kMaskControlCommandNumber = 0b00001111;
constexpr uint8_t kMaskDataReservedBits = 0b00000011;
constexpr int kConnectionRequestExtraDataSize = 13;
constexpr int kConnectionConfirmExtraDataSize = 15;
constexpr int kConnectionConfirmPacketHeaderLength = 4;
constexpr int kConnectionRequestPacketHeaderLength = 6;
constexpr int kConnectionRequestMaxPayloadLength =
    kConnectionRequestPacketHeaderLength + kConnectionRequestExtraDataSize;
constexpr int kConnectionConfirmMaxPayloadLength =
    kConnectionConfirmPacketHeaderLength + kConnectionConfirmExtraDataSize;
}  // namespace

absl::StatusOr<Packet> Packet::FromBytes(ByteArray bytes) {
  if (bytes.Empty()) {
    return absl::InvalidArgumentError(
        "Need at least one byte in this packet");
  }
  const uint8_t header = static_cast<uint8_t>(bytes.data()[0]);
  const size_t payload_size = bytes.size() - kPacketHeaderLength;
  if ((header & kControlType) == 0) {
    if ((header & kMaskDataReservedBits) != 0) {
      return absl::InvalidArgumentError(
          "Data packet has non-zero reserved header bits.");
    }
    return Packet(std::move(bytes));
  }
  const uint8_t command = header & kMaskControlCommandNumber;
  switch (static_cast<ControlPacketType>(command)) {
    case ControlPacketType::kControlConnectionRequest:
      if (payload_size > kConnectionRequestMaxPayloadLength) {
        return absl::InvalidArgumentError(
            "Connection request payload exceeds maximum 19 bytes.");
      }
      break;
    case ControlPacketType::kControlConnectionConfirm:
      if (payload_size > kConnectionConfirmMaxPayloadLength) {
        return absl::InvalidArgumentError(
            "Connection confirm payload exceeds maximum 19 bytes.");
      }
      break;
    case ControlPacketType::kControlError:
      if (payload_size != 0) {
        return absl::InvalidArgumentError(
            "Error control packet must have an empty payload.");
      }
      break;
    default:
      return absl::InvalidArgumentError(
          absl::StrFormat("Unknown control command number: %u", command));
  }
  return Packet(std::move(bytes));
}

Packet Packet::CreateDataPacket(bool is_first_packet, bool is_last_packet,
                                ByteArray payload) {
  int next_four_bits = ((is_first_packet ? kFirstPacketBit : 0) |
                        (is_last_packet ? kLastPacketBit : 0));
  Packet packet = Packet(ByteArray(kPacketHeaderLength + payload.size()));
  packet.SetHeader(/* is_control_packet = */ false, next_four_bits);
  payload.AsStringView().copy(packet.bytes_.data() + kPacketHeaderLength,
                              payload.size());
  return packet;
}

Packet Packet::CreateControlPacket(ControlPacketType command_number,
                                   int payload_size) {
  Packet packet = Packet(ByteArray(kPacketHeaderLength + payload_size));
  packet.SetHeader(/* is_control_packet = */ true,
                   static_cast<int>(command_number));
  return packet;
}

absl::StatusOr<Packet> Packet::CreateConnectionRequestPacket(
    int16_t min_protocol_version, int16_t max_protocol_version,
    int16_t max_packet_size, absl::string_view extra_data) {
  if (extra_data.size() > kConnectionRequestExtraDataSize) {
    return absl::InvalidArgumentError(
        "Connection request packet may contain at most 13 bytes of extra "
        "data.");
  }
  Packet packet = CreateControlPacket(
      ControlPacketType::kControlConnectionRequest,
      kConnectionRequestPacketHeaderLength + extra_data.size());

  // Create a string of length |kConnectionRequestPacketHeaderLength| filled
  // with char 0. This string is used to store raw binary data.
  std::string header_data(kConnectionRequestPacketHeaderLength, 0);

  // Put min_protocol_version into the header in big-endian order.
  header_data[0] = (0xFF & (min_protocol_version >> 8));
  header_data[1] = (0xFF & min_protocol_version);

  // Put max_protocol_version into the header in big-endian order.
  header_data[2] = (0xFF & (max_protocol_version >> 8));
  header_data[3] = (0xFF & max_protocol_version);

  // Put max_packet_size into the header in big-endian order.
  header_data[4] = (0xFF & (max_packet_size >> 8));
  header_data[5] = (0xFF & max_packet_size);

  // Finally, move to packet.
  header_data.copy(packet.bytes_.data() + kPacketHeaderLength,
                   header_data.size());

  // Copy extra_data.
  extra_data.copy(packet.bytes_.data() + kConnectionRequestPacketHeaderLength +
                      kPacketHeaderLength,
                  extra_data.size());
  return packet;
}

absl::StatusOr<Packet> Packet::CreateConnectionConfirmPacket(
    int16_t selected_protocol_version, int16_t selected_packet_size,
    absl::string_view extra_data) {
  if (extra_data.size() > kConnectionConfirmExtraDataSize) {
    return absl::InvalidArgumentError(
        "Connection confirm packet may contain at most 15 bytes of extra "
        "data.");
  }
  Packet packet = CreateControlPacket(
      ControlPacketType::kControlConnectionConfirm,
      kConnectionConfirmPacketHeaderLength + extra_data.size());
  // Create a string of length |kConnectionConfirmPacketHeaderLength| filled
  // with char 0. This string is used to store raw binary data.
  std::string header_data(kConnectionConfirmPacketHeaderLength, 0);

  // Put selected_protocol_version into the header in big-endian order.
  header_data[0] = (0xFF & (selected_protocol_version >> 8));
  header_data[1] = (0xFF & selected_protocol_version);

  // Put selected_packet_size into the header in big-endian order.
  header_data[2] = (0xFF & (selected_packet_size >> 8));
  header_data[3] = (0xFF & selected_packet_size);

  // Finally, move to packet.
  header_data.copy(packet.bytes_.data() + kPacketHeaderLength,
                   header_data.size());

  // Copy extra_data.
  extra_data.copy(packet.bytes_.data() + kConnectionConfirmPacketHeaderLength +
                      kPacketHeaderLength,
                  extra_data.size());
  return packet;
}

void Packet::SetHeader(bool is_control_packet, int last_four_bits) {
  bytes_[0] = (is_control_packet ? kControlType : kDataType) |
              (last_four_bits & 0b00001111);
}

bool Packet::IsDataPacket() const { return !IsControlPacket(); }

Packet::ControlPacketType Packet::GetControlCommandNumber() const {
  return (ControlPacketType)(bytes_[0] & kMaskControlCommandNumber);
}

int Packet::GetPacketCounter() const {
  if (bytes_.empty()) return 0;
  return (bytes_[0] & kMaskPacketCounter) >> 4;
}

absl::Status Packet::SetPacketCounter(int packetCounter) {
  if (packetCounter < 0 || packetCounter > kMaxPacketCounter) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Packet counter %d out of range", packetCounter));
  }
  uint8_t header = static_cast<uint8_t>(bytes_[0]);
  header = (header & static_cast<uint8_t>(~kMaskPacketCounter)) |
           (static_cast<uint8_t>(packetCounter << 4) & kMaskPacketCounter);
  bytes_[0] = static_cast<char>(header);
  return absl::OkStatus();
}

std::string Packet::ToString() {
  return absl::StrFormat("Packet[header: 0b%08d + payload: %d bytes]",
                         bytes_.front(), bytes_.size() - 1);
}

std::string Packet::ControlPacketTypeToString(ControlPacketType type) {
  switch (type) {
    case ControlPacketType::kControlConnectionRequest:
      return "[ConnectionRequest]";
    case ControlPacketType::kControlConnectionConfirm:
      return "[ConnectionConfirm]";
    case ControlPacketType::kControlError:
      return "[Error]";
    default:
      return "[Unknown]";
  }
}

}  // namespace weave
}  // namespace nearby
