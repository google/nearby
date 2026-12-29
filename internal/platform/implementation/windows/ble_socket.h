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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_SOCKET_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_SOCKET_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/future.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/output_stream.h"
#include "internal/weave/base_socket.h"
#include "internal/weave/connection.h"

namespace nearby {
namespace windows {

// Weave-backed BLE socket implementation for Windows.
//
// Adapts an underlying `weave::Connection` (client or server GATT transport)
// into a blocking `api::ble::BleSocket` with `InputStream` / `OutputStream`
// semantics and Nearby BLE packet framing when `kRefactorBleL2cap` is false.
//
// Thread-safe: `Connect()`, `IsConnected()`, `Close()`, `InputStream::Read()`,
// `InputStream::Close()`, `OutputStream::Write()`, and `OutputStream::Close()`
// may be called concurrently across threads while Weave callbacks execute.
// Destruction must not race with active callers on this instance.
class BleSocket : public api::ble::BleSocket {
 public:
  // Default maximum unread bytes buffered before closing the socket.
  static constexpr size_t kDefaultMaxReadBufferSize = 4 * 1024 * 1024;

  // Creates an outgoing client BleSocket over `connection`, or returns nullptr
  // if `connection` is null. Call `Connect()` before reading or writing.
  static absl_nullable std::unique_ptr<BleSocket> CreateClient(
      std::unique_ptr<weave::Connection> connection,
      api::ble::BlePeripheral::UniqueId remote_peripheral_id,
      absl::string_view service_id,
      size_t max_read_buffer_size = kDefaultMaxReadBufferSize);

  // Creates an incoming server BleSocket over `connection`, or returns nullptr
  // if `connection` is null. If non-null, `on_connected_cb` is invoked on a
  // Weave callback thread once the Weave handshake completes.
  static absl_nullable std::unique_ptr<BleSocket> CreateServer(
      std::unique_ptr<weave::Connection> connection,
      api::ble::BlePeripheral::UniqueId remote_peripheral_id,
      absl::string_view service_id, absl::AnyInvocable<void()> on_connected_cb,
      size_t max_read_buffer_size = kDefaultMaxReadBufferSize);

  ~BleSocket() override;

  BleSocket(const BleSocket&) = delete;
  BleSocket& operator=(const BleSocket&) = delete;

  InputStream& GetInputStream() override;
  OutputStream& GetOutputStream() override;
  Exception Close() override ABSL_LOCKS_EXCLUDED(mutex_);
  api::ble::BlePeripheral::UniqueId GetRemotePeripheralId() override {
    return remote_peripheral_id_;
  }

  // Initiates the Weave client handshake and sends the BLE introduction frame
  // when BLE packet framing is handled at this layer. Returns true on success.
  bool Connect(absl::Duration timeout = absl::Seconds(10))
      ABSL_LOCKS_EXCLUDED(mutex_, write_mutex_);

  bool IsConnected() const ABSL_LOCKS_EXCLUDED(mutex_);

 private:
  class BleInputStream : public InputStream {
   public:
    explicit BleInputStream(BleSocket& socket) : socket_(socket) {}
    ~BleInputStream() override = default;
    ExceptionOr<ByteArray> Read(std::int64_t size) override;
    Exception Close() override;

   private:
    BleSocket& socket_;
  };

  class BleOutputStream : public OutputStream {
   public:
    explicit BleOutputStream(BleSocket& socket) : socket_(socket) {}
    ~BleOutputStream() override = default;

    Exception Write(absl::string_view data) override;
    Exception Flush() override;
    Exception Close() override;

   private:
    BleSocket& socket_;
  };

  BleSocket(std::unique_ptr<weave::Connection> connection,
            api::ble::BlePeripheral::UniqueId remote_peripheral_id,
            absl::string_view service_id, bool is_server,
            absl::AnyInvocable<void()> on_connected_cb,
            size_t max_read_buffer_size);

  void OnWeaveConnected() ABSL_LOCKS_EXCLUDED(mutex_);
  void OnWeaveDisconnected() ABSL_LOCKS_EXCLUDED(mutex_);
  void OnWeaveReceive(std::string data) ABSL_LOCKS_EXCLUDED(mutex_);
  void OnWeaveError(absl::Status status) ABSL_LOCKS_EXCLUDED(mutex_);

  bool HandleBlePacketLocked(const std::string& data)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
  bool TryAppendToReadBufferLocked(absl::string_view bytes)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  ExceptionOr<ByteArray> ReadFromBuffer(std::int64_t size)
      ABSL_LOCKS_EXCLUDED(mutex_);
  Exception CloseInputStream() ABSL_LOCKS_EXCLUDED(mutex_);
  Exception WriteToSocket(absl::string_view data)
      ABSL_LOCKS_EXCLUDED(mutex_, write_mutex_);
  Exception CloseOutputStream() ABSL_LOCKS_EXCLUDED(mutex_);
  Exception SendWeaveMessage(ByteArray payload)
      ABSL_LOCKS_EXCLUDED(mutex_, write_mutex_);

  const api::ble::BlePeripheral::UniqueId remote_peripheral_id_;
  const bool is_server_;
  const bool use_ble_packet_framing_;
  const size_t max_read_buffer_size_;

  mutable absl::Mutex mutex_;
  absl::CondVar cond_;
  absl::Mutex write_mutex_;

  ByteArray service_id_hash_ ABSL_GUARDED_BY(mutex_);
  bool received_intro_packet_ ABSL_GUARDED_BY(mutex_) = false;
  bool connecting_ ABSL_GUARDED_BY(mutex_) = false;
  bool connected_ ABSL_GUARDED_BY(mutex_) = false;
  bool closed_ ABSL_GUARDED_BY(mutex_) = false;
  bool input_closed_ ABSL_GUARDED_BY(mutex_) = false;
  bool output_closed_ ABSL_GUARDED_BY(mutex_) = false;
  std::deque<char> read_buffer_ ABSL_GUARDED_BY(mutex_);
  std::optional<nearby::Future<absl::Status>> active_write_future_
      ABSL_GUARDED_BY(mutex_);
  absl::AnyInvocable<void()> on_connected_cb_ ABSL_GUARDED_BY(mutex_);

  // `connection_` MUST be declared before `weave_socket_` so `weave_socket_`
  // is destroyed before the `weave::Connection` reference it holds.
  std::unique_ptr<weave::Connection> connection_;
  std::unique_ptr<weave::BaseSocket> weave_socket_ ABSL_GUARDED_BY(mutex_);

  BleInputStream input_stream_;
  BleOutputStream output_stream_;
};

}  // namespace windows
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_SOCKET_H_
