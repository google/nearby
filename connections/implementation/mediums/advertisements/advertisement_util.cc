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

#include "connections/implementation/mediums/advertisements/advertisement_util.h"

#include <cstdint>
#include <optional>
#include <string>

#include "absl/strings/string_view.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/stream_reader.h"

namespace nearby::connections::advertisements {
namespace {
constexpr uint8_t kFakeEncryptionSize = 16;
constexpr absl::string_view kFakeEncryptionKey =
    "\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f";

std::optional<std::string> SanitizeDeviceNameUtf8(const ByteArray& bytes) {
  const auto* data = reinterpret_cast<const uint8_t*>(bytes.data());
  const size_t n = bytes.size();
  size_t i = 0;
  while (i < n) {
    const uint8_t b0 = data[i];
    if (b0 <= 0x7F) {
      ++i;
      continue;
    }
    size_t seq_len = 0;
    uint8_t min_b1 = 0x80;
    uint8_t max_b1 = 0xBF;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
      seq_len = 2;
    } else if (b0 == 0xE0) {
      seq_len = 3;
      min_b1 = 0xA0;
    } else if ((b0 >= 0xE1 && b0 <= 0xEC) || (b0 >= 0xEE && b0 <= 0xEF)) {
      seq_len = 3;
    } else if (b0 == 0xED) {
      seq_len = 3;
      max_b1 = 0x9F;
    } else if (b0 == 0xF0) {
      seq_len = 4;
      min_b1 = 0x90;
    } else if (b0 >= 0xF1 && b0 <= 0xF3) {
      seq_len = 4;
    } else if (b0 == 0xF4) {
      seq_len = 4;
      max_b1 = 0x8F;
    } else {
      return std::nullopt;
    }

    const size_t available = n - i;
    if (available < seq_len) {
      if (available >= 2 && (data[i + 1] < min_b1 || data[i + 1] > max_b1)) {
        return std::nullopt;
      }
      for (size_t k = 2; k < available; ++k) {
        if ((data[i + k] & 0xC0) != 0x80) {
          return std::nullopt;
        }
      }
      break;
    }

    if (data[i + 1] < min_b1 || data[i + 1] > max_b1) {
      return std::nullopt;
    }
    for (size_t k = 2; k < seq_len; ++k) {
      if ((data[i + k] & 0xC0) != 0x80) {
        return std::nullopt;
      }
    }
    i += seq_len;
  }

  if (i == 0) {
    return std::nullopt;
  }
  return std::string(bytes.data(), i);
}
}  // namespace

// Should always match the protocol implementation to read device name.
// LINT.IfChange
std::optional<std::string> ReadDeviceName(const ByteArray& endpoint_info) {
  StreamReader reader(&endpoint_info);
  std::optional<uint8_t> version = reader.ReadBits(3);
  if (!version.has_value() || *version > 1) {
    return std::nullopt;
  }

  std::optional<uint8_t> has_device_name = reader.ReadBits(1);
  if (!has_device_name.has_value() || *has_device_name == 1) {
    return std::nullopt;
  }

  std::optional<uint8_t> device_type = reader.ReadBits(4);
  if (!device_type.has_value()) {
    return std::nullopt;
  }

  if (!reader.ReadBytes(16).has_value()) {
    return std::nullopt;
  }

  std::optional<uint8_t> device_length = reader.ReadUint8();
  if (!device_length.has_value() || *device_length == 0) {
    return std::nullopt;
  }

  std::optional<ByteArray> device_name = reader.ReadBytes(*device_length);
  if (!device_name.has_value()) {
    return std::nullopt;
  }

  return SanitizeDeviceNameUtf8(*device_name);
}

std::string BuildEndpointInfo(const std::string& device_name) {
  std::string endpoint_info;
  endpoint_info.reserve(18 + device_name.size());
  // VERSION | HAS_DEVICE_NAME | DEVICE_TYPE
  endpoint_info.push_back(0x22);
  // salt and encrypted_metadata_key
  endpoint_info.append(kFakeEncryptionKey.data(), kFakeEncryptionSize);
  endpoint_info.push_back(device_name.size());
  endpoint_info.append(device_name);
  return endpoint_info;
}
// LINT.ThenChange(//depot/google3/third_party/nearby/sharing/advertisement.cc)

}  // namespace nearby::connections::advertisements
