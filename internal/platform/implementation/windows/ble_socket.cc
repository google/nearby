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

#include "internal/platform/implementation/windows/ble_socket.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/ble_packet.h"
#include "connections/implementation/mediums/utils.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/future.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/output_stream.h"
#include "internal/weave/connection.h"
#include "internal/weave/socket_callback.h"
#include "internal/weave/sockets/client_socket.h"
#include "internal/weave/sockets/server_socket.h"
#include "proto/mediums/ble_frames.pb.h"

namespace nearby {
namespace windows {

namespace {
using ::location::nearby::mediums::SocketControlFrame;
using ::nearby::connections::mediums::BlePacket;

constexpr absl::Duration kWriteTimeout = absl::Seconds(10);

ByteArray ComputeServiceIdHash(absl::string_view service_id) {
  if (service_id.empty()) {
    return ByteArray();
  }
  return connections::Utils::Sha256Hash(std::string(service_id),
                                        BlePacket::kServiceIdHashLength);
}
}  // namespace

absl_nullable std::unique_ptr<BleSocket> BleSocket::CreateClient(
    std::unique_ptr<weave::Connection> connection,
    api::ble::BlePeripheral::UniqueId remote_peripheral_id,
    absl::string_view service_id, size_t max_read_buffer_size) {
  if (connection == nullptr) {
    return nullptr;
  }
  return absl::WrapUnique(new BleSocket(
      std::move(connection), remote_peripheral_id, service_id,
      /*is_server=*/false, /*on_connected_cb=*/nullptr, max_read_buffer_size));
}

absl_nullable std::unique_ptr<BleSocket> BleSocket::CreateServer(
    std::unique_ptr<weave::Connection> connection,
    api::ble::BlePeripheral::UniqueId remote_peripheral_id,
    absl::string_view service_id, absl::AnyInvocable<void()> on_connected_cb,
    size_t max_read_buffer_size) {
  if (connection == nullptr) {
    return nullptr;
  }
  return absl::WrapUnique(new BleSocket(
      std::move(connection), remote_peripheral_id, service_id,
      /*is_server=*/true, std::move(on_connected_cb), max_read_buffer_size));
}

BleSocket::BleSocket(std::unique_ptr<weave::Connection> connection,
                     api::ble::BlePeripheral::UniqueId remote_peripheral_id,
                     absl::string_view service_id, bool is_server,
                     absl::AnyInvocable<void()> on_connected_cb,
                     size_t max_read_buffer_size)
    : remote_peripheral_id_(remote_peripheral_id),
      is_server_(is_server),
      use_ble_packet_framing_(!NearbyFlags::GetInstance().GetBoolFlag(
          connections::config_package_nearby::nearby_connections_feature::
              kRefactorBleL2cap)),
      max_read_buffer_size_(max_read_buffer_size),
      service_id_hash_(ComputeServiceIdHash(service_id)),
      on_connected_cb_(std::move(on_connected_cb)),
      connection_(std::move(connection)),
      input_stream_(*this),
      output_stream_(*this) {
  weave::SocketCallback callback{
      .on_connected_cb = [this]() { OnWeaveConnected(); },
      .on_disconnected_cb = [this]() { OnWeaveDisconnected(); },
      .on_receive_cb =
          [this](std::string data) { OnWeaveReceive(std::move(data)); },
      .on_error_cb = [this](absl::Status status) { OnWeaveError(status); },
  };
  std::unique_ptr<weave::BaseSocket> socket;
  if (is_server_) {
    socket = std::make_unique<weave::ServerSocket>(*connection_,
                                                   std::move(callback));
  } else {
    socket = std::make_unique<weave::ClientSocket>(*connection_,
                                                   std::move(callback));
  }
  weave::BaseSocket* socket_to_disconnect = nullptr;
  {
    absl::MutexLock lock(mutex_);
    weave_socket_ = std::move(socket);
    if (closed_) {
      socket_to_disconnect = weave_socket_.get();
    }
  }
  if (socket_to_disconnect != nullptr) {
    socket_to_disconnect->Disconnect();
  }
}

BleSocket::~BleSocket() {
  Close();
  // Always close `connection_` even when `closed_` was already set earlier
  // (e.g., from a callback thread), so transport subscriptions are detached
  // and in-flight callbacks drain before `weave_socket_` is destroyed.
  if (connection_ != nullptr) {
    connection_->Close();
  }
  // Destroy weave_socket_ before connection_ so its executor stops before
  // connection_ is torn down.
  std::unique_ptr<weave::BaseSocket> weave_socket;
  {
    absl::MutexLock lock(mutex_);
    weave_socket = std::move(weave_socket_);
  }
  weave_socket.reset();
  connection_.reset();
}

InputStream& BleSocket::GetInputStream() { return input_stream_; }

OutputStream& BleSocket::GetOutputStream() { return output_stream_; }

bool BleSocket::IsConnected() const {
  absl::MutexLock lock(mutex_);
  return connected_ && !closed_;
}

bool BleSocket::Connect(absl::Duration timeout) {
  weave::BaseSocket* socket = nullptr;
  {
    absl::MutexLock lock(mutex_);
    if (is_server_ || closed_ || connected_ || connecting_ ||
        weave_socket_ == nullptr) {
      return false;
    }
    connecting_ = true;
    socket = weave_socket_.get();
  }

  socket->Connect();

  bool is_connected = false;
  {
    absl::MutexLock lock(mutex_);
    absl::Time deadline = absl::Now() + timeout;
    while (!connected_ && !closed_) {
      if (cond_.WaitWithDeadline(&mutex_, deadline)) {
        break;
      }
    }
    is_connected = connected_ && !closed_;
  }
  if (!is_connected) {
    LOG(WARNING) << __func__
                 << ": Weave client handshake failed or timed out.";
    Close();
    return false;
  }

  if (use_ble_packet_framing_) {
    ByteArray service_id_hash;
    {
      absl::MutexLock lock(mutex_);
      service_id_hash = service_id_hash_;
    }
    absl::StatusOr<BlePacket> intro_packet =
        BlePacket::CreateControlIntroductionPacket(service_id_hash);
    if (!intro_packet.ok()) {
      LOG(ERROR) << __func__
                 << ": Failed to create BLE introduction packet: "
                 << intro_packet.status();
      Close();
      return false;
    }
    if (!SendWeaveMessage(ByteArray(*intro_packet)).Ok()) {
      LOG(WARNING) << __func__ << ": Failed to send BLE introduction packet.";
      Close();
      return false;
    }
  }
  return true;
}

Exception BleSocket::Close() {
  weave::BaseSocket* socket = nullptr;
  {
    absl::MutexLock lock(mutex_);
    if (closed_) {
      return {Exception::kSuccess};
    }
    closed_ = true;
    input_closed_ = true;
    output_closed_ = true;
    on_connected_cb_ = nullptr;
    if (active_write_future_.has_value()) {
      active_write_future_->SetException({Exception::kIo});
    }
    socket = weave_socket_.get();
    cond_.SignalAll();
  }

  if (socket != nullptr) {
    socket->Disconnect();
  }
  if (connection_ != nullptr) {
    connection_->Close();
  }
  return {Exception::kSuccess};
}

void BleSocket::OnWeaveConnected() {
  absl::AnyInvocable<void()> on_connected_cb;
  {
    absl::MutexLock lock(mutex_);
    if (closed_) {
      return;
    }
    connected_ = true;
    on_connected_cb = std::move(on_connected_cb_);
    cond_.SignalAll();
  }
  if (on_connected_cb != nullptr) {
    on_connected_cb();
  }
}

void BleSocket::OnWeaveDisconnected() {
  {
    absl::MutexLock lock(mutex_);
    closed_ = true;
    input_closed_ = true;
    output_closed_ = true;
    on_connected_cb_ = nullptr;
    if (active_write_future_.has_value()) {
      active_write_future_->SetException({Exception::kIo});
    }
    cond_.SignalAll();
  }
  if (connection_ != nullptr) {
    connection_->Close();
  }
}

bool BleSocket::TryAppendToReadBufferLocked(absl::string_view bytes) {
  if (bytes.size() > max_read_buffer_size_ ||
      read_buffer_.size() > max_read_buffer_size_ - bytes.size()) {
    LOG(WARNING) << __func__
                 << ": Read buffer limit exceeded; closing BLE socket.";
    return false;
  }
  read_buffer_.insert(read_buffer_.end(), bytes.begin(), bytes.end());
  cond_.SignalAll();
  return true;
}

bool BleSocket::HandleBlePacketLocked(const std::string& data) {
  BlePacket packet{ByteArray(data)};
  if (!packet.IsValid()) {
    LOG(WARNING) << __func__ << ": Received invalid BLE packet, discarding.";
    return false;
  }

  if (is_server_ && !received_intro_packet_) {
    if (!packet.IsControlPacket() ||
        packet.GetControlFrameType() != SocketControlFrame::INTRODUCTION) {
      LOG(WARNING) << __func__
                   << ": Expected BLE introduction packet, discarding.";
      return false;
    }
    if (service_id_hash_.Empty()) {
      ByteArray incoming_hash = packet.GetServiceIdHash();
      if (incoming_hash.size() != BlePacket::kServiceIdHashLength ||
          BlePacket::IsControlPacketBytes(incoming_hash)) {
        LOG(WARNING) << __func__
                     << ": BLE introduction has invalid service ID hash.";
        return true;
      }
      service_id_hash_ = std::move(incoming_hash);
    } else if (packet.GetServiceIdHash() != service_id_hash_) {
      LOG(WARNING) << __func__
                   << ": BLE introduction service ID hash mismatch.";
      return true;
    }
    received_intro_packet_ = true;
    return false;
  }

  if (packet.IsControlPacket()) {
    // Ignore PACKET_ACKNOWLEDGEMENT and duplicate INTRODUCTION frames.
    return packet.GetControlFrameType() == SocketControlFrame::DISCONNECTION;
  }

  if (packet.GetServiceIdHash() != service_id_hash_) {
    LOG(WARNING) << __func__
                 << ": Received BLE data packet with mismatched service "
                    "ID hash, discarding.";
    return false;
  }
  ByteArray payload = packet.GetData();
  return !TryAppendToReadBufferLocked(payload.AsStringView());
}

void BleSocket::OnWeaveReceive(std::string data) {
  bool should_close = false;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || input_closed_) {
      return;
    }
    if (!use_ble_packet_framing_) {
      should_close = !TryAppendToReadBufferLocked(data);
    } else {
      should_close = HandleBlePacketLocked(data);
    }
  }

  if (should_close) {
    Close();
  }
}

void BleSocket::OnWeaveError(absl::Status status) {
  LOG(WARNING) << __func__ << ": Weave socket error: " << status;
  Close();
}

ExceptionOr<ByteArray> BleSocket::ReadFromBuffer(std::int64_t size) {
  absl::MutexLock lock(mutex_);
  if (size == 0) {
    return (closed_ || input_closed_) ? ExceptionOr<ByteArray>(Exception::kIo)
                                      : ExceptionOr<ByteArray>(ByteArray());
  }
  while (read_buffer_.empty() && !closed_ && !input_closed_) {
    cond_.Wait(&mutex_);
  }
  if (read_buffer_.empty()) {
    return ExceptionOr<ByteArray>(Exception::kIo);
  }
  size_t bytes_to_read =
      size < 0 ? read_buffer_.size()
               : std::min<size_t>(static_cast<size_t>(size),
                                  read_buffer_.size());
  std::string result(bytes_to_read, '\0');
  for (size_t i = 0; i < bytes_to_read; ++i) {
    result[i] = read_buffer_.front();
    read_buffer_.pop_front();
  }
  return ExceptionOr<ByteArray>(ByteArray(std::move(result)));
}

Exception BleSocket::CloseInputStream() {
  absl::MutexLock lock(mutex_);
  input_closed_ = true;
  read_buffer_.clear();
  cond_.SignalAll();
  return {Exception::kSuccess};
}

Exception BleSocket::WriteToSocket(absl::string_view data) {
  ByteArray payload;
  if (use_ble_packet_framing_) {
    ByteArray service_id_hash;
    {
      absl::MutexLock lock(mutex_);
      if (closed_ || output_closed_ || !connected_) {
        return {Exception::kIo};
      }
      service_id_hash = service_id_hash_;
    }
    absl::StatusOr<BlePacket> packet = BlePacket::CreateDataPacket(
        service_id_hash, ByteArray::FromStringView(data));
    if (!packet.ok()) {
      LOG(ERROR) << __func__
                 << ": Failed to create BLE data packet: " << packet.status();
      return {Exception::kIo};
    }
    payload = ByteArray(*packet);
  } else {
    payload = ByteArray::FromStringView(data);
  }
  return SendWeaveMessage(std::move(payload));
}

Exception BleSocket::CloseOutputStream() {
  absl::MutexLock lock(mutex_);
  output_closed_ = true;
  if (active_write_future_.has_value()) {
    active_write_future_->SetException({Exception::kIo});
  }
  cond_.SignalAll();
  return {Exception::kSuccess};
}

Exception BleSocket::SendWeaveMessage(ByteArray payload) {
  absl::MutexLock write_lock(write_mutex_);
  nearby::Future<absl::Status> write_future;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || output_closed_ || !connected_ || weave_socket_ == nullptr) {
      return {Exception::kIo};
    }
    write_future = weave_socket_->Write(std::move(payload));
    active_write_future_ = write_future;
  }

  ExceptionOr<absl::Status> result = write_future.Get(kWriteTimeout);

  {
    absl::MutexLock lock(mutex_);
    active_write_future_.reset();
  }

  if (!result.ok() || !result.result().ok()) {
    LOG(WARNING) << __func__ << ": Weave write failed.";
    Close();
    return {Exception::kIo};
  }
  return {Exception::kSuccess};
}

ExceptionOr<ByteArray> BleSocket::BleInputStream::Read(std::int64_t size) {
  return socket_.ReadFromBuffer(size);
}

Exception BleSocket::BleInputStream::Close() {
  return socket_.CloseInputStream();
}

Exception BleSocket::BleOutputStream::Write(absl::string_view data) {
  return socket_.WriteToSocket(data);
}

Exception BleSocket::BleOutputStream::Flush() { return {Exception::kSuccess}; }

Exception BleSocket::BleOutputStream::Close() {
  return socket_.CloseOutputStream();
}

}  // namespace windows
}  // namespace nearby
