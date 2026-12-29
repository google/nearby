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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_WEAVE_CONNECTION_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_WEAVE_CONNECTION_H_

#include <cstdint>
#include <memory>
#include <string>

#include "absl/base/nullability.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/uuid.h"
#include "internal/weave/connection.h"

namespace nearby {
namespace windows {

// Copresence / Weave BLE GATT Service UUID:
// 0000FEF3-0000-1000-8000-00805F9B34FB
inline constexpr Uuid kWeaveServiceUuid(0x0000FEF300001000ULL,
                                        0x800000805F9B34FBULL);

// Weave BLE GATT Client -> Server characteristic UUID (Write):
// 00000100-0004-1000-8000-001A11000101
inline constexpr Uuid kWeaveClientToServerCharacteristicUuid(
    0x0000010000041000ULL, 0x8000001A11000101ULL);

// Weave BLE GATT Server -> Client characteristic UUID (Indicate):
// 00000100-0004-1000-8000-001A11000102
inline constexpr Uuid kWeaveServerToClientCharacteristicUuid(
    0x0000010000041000ULL, 0x8000001A11000102ULL);

inline constexpr int kWeaveAttHeaderSize = 3;
inline constexpr int kWeaveMinPacketSize = 20;
inline constexpr int kWeaveMaxPacketSize = 512;

// Clamps a BLE GATT payload size into the supported Weave packet size range.
int ClampWeavePacketSize(int payload_size);

// WinRT BLE GATT client-side weave::Connection.
// Connects to a remote peer's 0xFEF3 Weave service, negotiates ATT MTU via
// GattSession, subscribes to RX indications, and writes packets to TX.
class WinRtWeaveClientConnection : public weave::Connection {
 public:
  // Opens a GATT connection to `bluetooth_address`, discovers the Weave
  // service and TX/RX characteristics, queries the negotiated MTU, and
  // subscribes for RX indications. `cancellation_flag` is optional (may be
  // null) and is only observed for the duration of `Open()`. Returns nullptr on
  // failure or cancellation.
  static absl_nullable std::unique_ptr<WinRtWeaveClientConnection> Open(
      uint64_t bluetooth_address,
      CancellationFlag* absl_nullable cancellation_flag);

  ~WinRtWeaveClientConnection() override;

  WinRtWeaveClientConnection(const WinRtWeaveClientConnection&) = delete;
  WinRtWeaveClientConnection& operator=(const WinRtWeaveClientConnection&) =
      delete;

  void Initialize(weave::ConnectionCallback callback) override;
  int GetMaxPacketSize() const override;
  void Transmit(std::string packet) override;
  void Close() override;

 private:
  class State;
  explicit WinRtWeaveClientConnection(std::shared_ptr<State> state);

  std::shared_ptr<State> state_;
};

}  // namespace windows
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_WEAVE_CONNECTION_H_
