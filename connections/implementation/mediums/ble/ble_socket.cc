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

#include "connections/implementation/mediums/ble/ble_socket.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "absl/cleanup/cleanup.h"
#include "absl/status/statusor.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/ble_l2cap_packet.h"
#include "connections/implementation/mediums/ble/ble_packet.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/ble.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/byte_utils.h"
#include "internal/platform/exception.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/runnable.h"
#include "internal/platform/thread_timer.h"

namespace nearby {
namespace connections {
namespace mediums {

using ::location::nearby::proto::connections::Medium;

ExceptionOr<ByteArray> BleInputStream::Read(std::int64_t size) {
  return source_.Read(size);
}

Exception BleInputStream::Close() { return source_.Close(); }

Exception BleOutputStream::Write(absl::string_view data) {
  if (NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kRefactorBleL2cap)) {
    if (!payload_length_) {
      return {Exception::kFailed};
    }
    // Prepend the packet length to the data.
    std::string packet_str =
        absl::StrCat(std::string(byte_utils::IntToBytes(payload_length_)),
                     data);
    payload_length_ = 0;

    // Prepend the service id hash to the data with the payload length.
    absl::StatusOr<BlePacket> ble_packet_status_or =
        BlePacket::CreateDataPacket(service_id_hash_,
                                    ByteArray(std::move(packet_str)));
    if (!ble_packet_status_or.ok()) {
      return {Exception::kFailed};
    }
    ByteArray serialized(ble_packet_status_or.value());
    const std::int64_t payload_bytes = static_cast<std::int64_t>(data.size());
    bool reserved_ack_bytes = false;
    if (transport_mode_ == TransportMode::kL2cap) {
      reserved_ack_bytes = ReserveUnackedBytes(payload_bytes);
    }
    Exception write_result = source_.Write(serialized.AsStringView());
    if (reserved_ack_bytes) {
      if (write_result.Ok()) {
        WaitForAckWindow();
      } else {
        ReleaseUnackedBytes(payload_bytes);
      }
    }
    return write_result;
  } else {
    return source_.Write(data);
  }
}

Exception BleOutputStream::Flush() { return source_.Flush(); }

Exception BleOutputStream::Close() {
  {
    absl::MutexLock lock(ack_mutex_);
    is_closed_ = true;
    unacked_bytes_ = 0;
    ack_cond_.SignalAll();
  }
  return source_.Close();
}

void BleOutputStream::OnPacketAcknowledgement(int received_size) {
  absl::MutexLock lock(ack_mutex_);
  remote_supports_ack_ = true;
  if (is_closed_ || received_size <= 0) {
    return;
  }
  unacked_bytes_ = std::max<std::int64_t>(0, unacked_bytes_ - received_size);
  if (unacked_bytes_ <= max_unacked_bytes_) {
    ack_cond_.SignalAll();
  }
}

void BleOutputStream::SetL2capFlowControlForTesting(
    std::int64_t max_unacked_bytes, absl::Duration ack_wait_timeout) {
  absl::MutexLock lock(ack_mutex_);
  max_unacked_bytes_ = max_unacked_bytes;
  ack_wait_timeout_ = ack_wait_timeout;
}

bool BleOutputStream::ReserveUnackedBytes(std::int64_t bytes) {
  absl::MutexLock lock(ack_mutex_);
  if (is_closed_ ||
      (remote_supports_ack_.has_value() && !*remote_supports_ack_)) {
    return false;
  }
  unacked_bytes_ += bytes;
  return true;
}

void BleOutputStream::ReleaseUnackedBytes(std::int64_t bytes) {
  absl::MutexLock lock(ack_mutex_);
  if (is_closed_) {
    return;
  }
  unacked_bytes_ = std::max<std::int64_t>(0, unacked_bytes_ - bytes);
  if (unacked_bytes_ <= max_unacked_bytes_) {
    ack_cond_.SignalAll();
  }
}

void BleOutputStream::WaitForAckWindow() {
  absl::MutexLock lock(ack_mutex_);
  if (is_closed_ ||
      (remote_supports_ack_.has_value() && !*remote_supports_ack_) ||
      unacked_bytes_ <= max_unacked_bytes_) {
    return;
  }
  absl::Time deadline = absl::Now() + ack_wait_timeout_;
  while (!is_closed_ &&
         (!remote_supports_ack_.has_value() || *remote_supports_ack_) &&
         unacked_bytes_ > max_unacked_bytes_) {
    if (ack_cond_.WaitWithDeadline(&ack_mutex_, deadline)) {
      if (!remote_supports_ack_.has_value()) {
        LOG(WARNING) << "Timed out waiting for L2CAP PACKET_ACKNOWLEDGEMENT; "
                        "disabling ACK backpressure for this socket.";
        remote_supports_ack_ = false;
        unacked_bytes_ = 0;
      }
      break;
    }
  }
}

Exception BleOutputStream::WriteControlPacket(const ByteArray& data) {
  return source_.Write(data.AsStringView());
}

Exception BleOutputStream::WritePayloadLength(int payload_length) {
  if (payload_length_ != 0) {
    return {Exception::kFailed};
  }
  // Store the payload length to be prepended to the data later.
  payload_length_ = payload_length;
  return {Exception::kSuccess};
}

BleSocket::BleSocket(const ByteArray& service_id_hash,
                     std::unique_ptr<BleInputStream> ble_input_stream,
                     std::unique_ptr<BleOutputStream> ble_output_stream,
                     nearby::BleSocket ble_socket)
    : service_id_hash_(service_id_hash),
      ble_input_stream_(std::move(ble_input_stream)),
      ble_output_stream_(std::move(ble_output_stream)),
      ble_socket_(std::move(ble_socket)) {}

BleSocket::BleSocket(const ByteArray& service_id_hash,
                     std::unique_ptr<BleInputStream> ble_input_stream,
                     std::unique_ptr<BleOutputStream> ble_output_stream,
                     nearby::BleL2capSocket l2cap_socket)
    : service_id_hash_(service_id_hash),
      ble_input_stream_(std::move(ble_input_stream)),
      ble_output_stream_(std::move(ble_output_stream)),
      l2cap_socket_(std::move(l2cap_socket)) {}

BleSocket::~BleSocket() { Close(); }

InputStream& BleSocket::GetInputStream() {
  absl::MutexLock lock(mutex_);
  if (closed_ || !ble_input_stream_) {
    LOG(FATAL) << "GetInputStream() called on a closed or invalid BleSocket.";
  }

  return *ble_input_stream_;
}

OutputStream& BleSocket::GetOutputStream() {
  absl::MutexLock lock(mutex_);
  if (closed_ || !ble_output_stream_) {
    LOG(FATAL) << "GetOutputStream() called on a closed or invalid BleSocket.";
  }

  return *ble_output_stream_;
}

void BleSocket::SetL2capFlowControlForTesting(std::int64_t max_unacked_bytes,
                                              absl::Duration ack_wait_timeout) {
  absl::MutexLock lock(mutex_);
  if (ble_output_stream_) {
    ble_output_stream_->SetL2capFlowControlForTesting(max_unacked_bytes,
                                                      ack_wait_timeout);
  }
}

void BleSocket::SetL2capValidationTimeoutForTesting(absl::Duration timeout) {
  absl::MutexLock lock(mutex_);
  l2cap_validation_timeout_ = timeout;
}

Exception BleSocket::Close() {
  Exception result;
  {
    absl::MutexLock lock(mutex_);
    result = CloseLocked();
  }
  serial_executor_.Shutdown();
  validation_timer_executor_.Shutdown();
  return result;
}

Exception BleSocket::CloseLocked() {
  if (closed_) {
    return {Exception::kSuccess};
  }
  closed_ = true;
  // Keep `ble_input_stream_` and `ble_output_stream_` alive until `~BleSocket()`
  // so concurrent callers woken from `WaitForAckWindow()` do not suffer a
  // use-after-free on `ack_mutex_` / `ack_cond_`.
  if (ble_input_stream_) {
    ble_input_stream_->Close();
  }
  if (ble_output_stream_) {
    ble_output_stream_->Close();
  }
  Medium medium = GetMediumLocked();
  switch (medium) {
    case Medium::BLE:
      return ble_socket_.Close();
    case Medium::BLE_L2CAP:
      return l2cap_socket_.Close();
    default:
      LOG(FATAL) << "Socket close on unknown medium.";
      break;
  }
  return {Exception::kIo};
}

nearby::BlePeripheral& BleSocket::GetRemotePeripheral() {
  absl::MutexLock lock(mutex_);
  Medium medium = GetMediumLocked();
  switch (medium) {
    case Medium::BLE:
      return ble_socket_.GetRemotePeripheral();
    case Medium::BLE_L2CAP:
      return l2cap_socket_.GetRemotePeripheral();
    default:
      LOG(FATAL) << "BleSocket has no valid underlying socket.";
      break;
  }
}

bool BleSocket::IsValid() const {
  absl::MutexLock lock(mutex_);
  Medium medium = GetMediumLocked();
  switch (medium) {
    case Medium::BLE:
      return ble_socket_.IsValid();
    case Medium::BLE_L2CAP:
      return l2cap_socket_.IsValid();
    default:
      LOG(FATAL) << "BleSocket has no valid underlying socket.";
      break;
  }
}

Medium BleSocket::GetMedium() const {
  absl::MutexLock lock(mutex_);
  return GetMediumLocked();
}

Medium BleSocket::GetMediumLocked() const {
  if (ble_socket_.IsValid()) {
    return Medium::BLE;
  }
  if (l2cap_socket_.IsValid()) {
    return Medium::BLE_L2CAP;
  }
  return Medium::UNKNOWN_MEDIUM;
}

ExceptionOr<ByteArray> BleSocket::DispatchPacket() {
  std::shared_ptr<BleInputStream> input_stream;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || !ble_input_stream_) {
      return Exception::kFailed;
    }
    input_stream = ble_input_stream_;
  }

  ExceptionOr<ByteArray> read_bytes =
      input_stream->ReadExactly(BlePacket::kServiceIdHashLength);
  int consecutive_control_packets = 0;
  while (read_bytes.ok()) {
    ByteArray read_bytes_result = read_bytes.result();
    if (read_bytes_result.size() != BlePacket::kServiceIdHashLength) {
      return Exception::kIo;
    }
    if (BlePacket::IsControlPacketBytes(read_bytes_result)) {
      if (++consecutive_control_packets > kMaxConsecutiveControlPackets) {
        LOG(WARNING) << "Exceeded maximum consecutive BLE control packets ("
                     << kMaxConsecutiveControlPackets << ").";
        return Exception::kFailed;
      }
      ExceptionOr<ByteArray> handle_result =
          ProcessBleControlPacket(input_stream);
      if (!handle_result.ok()) {
        return handle_result;
      }
      read_bytes = input_stream->ReadExactly(BlePacket::kServiceIdHashLength);
    } else {
      absl::MutexLock lock(mutex_);
      if (read_bytes_result != service_id_hash_) {
        LOG(WARNING)
            << "Received data packet with incorrect service ID hash. Expected: "
            << absl::BytesToHexString(service_id_hash_.string_data())
            << ", Received: "
            << absl::BytesToHexString(read_bytes_result.string_data());
        return Exception::kFailed;
      }
      break;
    }
  }
  return read_bytes;
}

ExceptionOr<std::int32_t> BleSocket::ReadPayloadLength() {
  constexpr int kMaxConsecutiveZeroLengthL2capFrames = 16;
  int payload_length = 0;
  std::shared_ptr<BleInputStream> input_stream;
  Medium medium = Medium::UNKNOWN_MEDIUM;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || !ble_input_stream_) {
      return {Exception::kIo};
    }
    input_stream = ble_input_stream_;
    medium = GetMediumLocked();
  }

  for (int skipped = 0; skipped <= kMaxConsecutiveZeroLengthL2capFrames;
       ++skipped) {
    ExceptionOr<ByteArray> read_bytes =
        input_stream->ReadExactly(sizeof(std::int32_t));
    if (!read_bytes.ok()) {
      return read_bytes.exception();
    }
    if (read_bytes.result().size() != sizeof(std::int32_t)) {
      return {Exception::kIo};
    }

    payload_length = byte_utils::BytesToInt(std::move(read_bytes.result()));
    if (payload_length < 0 || payload_length > BlePacket::kMaxFrameSize) {
      LOG(WARNING) << "Invalid BLE payload length: " << payload_length;
      return {Exception::kIo};
    }
    if (medium == Medium::BLE_L2CAP && payload_length == 0) {
      // Ref b/385228954: L2CAP teardown/framing races can emit a 0-length
      // garbage frame. Skip bounded zero-length frames without acknowledging.
      LOG(WARNING)
          << "Skipping 0-length garbage L2CAP frame in ReadPayloadLength.";
      if (skipped == kMaxConsecutiveZeroLengthL2capFrames) {
        return {Exception::kIo};
      }
      ExceptionOr<ByteArray> next_dispatch = DispatchPacket();
      if (!next_dispatch.ok()) {
        return next_dispatch.exception();
      }
      continue;
    }

    if (medium == Medium::BLE_L2CAP) {
      Exception send_ack_result = SendPacketAcknowledgement(payload_length);
      if (!send_ack_result.Ok()) {
        LOG(WARNING) << "Failed to send packet acknowledgement.";
      }
    }
    return ExceptionOr<std::int32_t>(payload_length);
  }
  return {Exception::kIo};
}

Exception BleSocket::WritePayloadLength(int payload_length) {
  absl::MutexLock lock(mutex_);
  if (closed_ || !ble_output_stream_) {
    return {Exception::kIo};
  }
  return ble_output_stream_->WritePayloadLength(payload_length);
}

ExceptionOr<ByteArray> BleSocket::ProcessBleControlPacket(
    std::shared_ptr<BleInputStream> input_stream) {
  // Read the first 4 bytes (packet block 1).
  ExceptionOr<ByteArray> read_bytes = input_stream->ReadExactly(4);
  if (!read_bytes.ok()) {
    return read_bytes;
  }
  if (read_bytes.result().size() != 4) {
    return Exception::kFailed;
  }
  ByteArray packet_block_1 = read_bytes.result();

  // A control packet on the wire is the 3-byte "\x00\x00\x00" prefix (already
  // consumed by DispatchPacket()) followed by a serialized SocketControlFrame
  // (see BlePacket::CreateControlPacket() and BlePacket::operator ByteArray()).
  // The stream has no explicit length field for the frame, so the remaining
  // length is taken from the frame's wire encoding: data()[0] is the `type`
  // field tag, data()[1] its value, data()[2] the tag of the populated
  // sub-frame, and data()[3] the sub-frame's length as a protobuf varint. Only
  // single-byte varints (1..127) are accepted; values of 0x80 and above carry
  // the varint continuation bit and are rejected rather than misread.
  const std::uint8_t packet_block_2_size =
      static_cast<std::uint8_t>(packet_block_1.data()[3]);
  if (packet_block_2_size == 0 || packet_block_2_size >= 0x80) {
    return Exception::kFailed;
  }
  // Read the remaining bytes (packet block 2).
  read_bytes = input_stream->ReadExactly(packet_block_2_size);
  if (!read_bytes.ok()) {
    return read_bytes;
  }
  if (read_bytes.result().size() != packet_block_2_size) {
    return Exception::kFailed;
  }
  ByteArray packet_block_2 = read_bytes.result();

  // Concatenate the two packet blocks.
  std::string str1(packet_block_1);
  std::string str2(packet_block_2);
  std::string result_str = absl::StrCat(str1, str2);
  ByteArray packet_block = ByteArray(result_str);

  // Create the BlePacket from the concatenated packet block.
  absl::StatusOr<BlePacket> ble_packet_status_or =
      BlePacket::CreateControlPacket(packet_block);
  if (!ble_packet_status_or.ok()) {
    return Exception::kFailed;
  }
  BlePacket ble_packet = ble_packet_status_or.value();
  ble_packet.ParseControlPacketData(packet_block.AsStringView());
  if (!ble_packet.IsValid()) {
    return Exception::kFailed;
  }
  if (service_id_hash_ != ble_packet.GetServiceIdHash()) {
    return Exception::kFailed;
  }
  LOG(INFO) << "Received BLE Socket Control frame: "
            << BlePacket::SocketControlFrameTypeToString(
                   ble_packet.GetControlFrameType());
  if (ble_packet.GetControlFrameType() ==
      ::location::nearby::mediums::SocketControlFrame::DISCONNECTION) {
    Close();
    return Exception::kIo;
  }
  if (ble_packet.GetControlFrameType() ==
      ::location::nearby::mediums::SocketControlFrame::PACKET_ACKNOWLEDGEMENT) {
    absl::StatusOr<int> received_size =
        ble_packet.GetPacketAcknowledgementReceivedSize();
    if (received_size.ok()) {
      std::shared_ptr<BleOutputStream> output_stream;
      {
        absl::MutexLock lock(mutex_);
        if (!closed_) {
          output_stream = ble_output_stream_;
        }
      }
      if (output_stream) {
        output_stream->OnPacketAcknowledgement(*received_size);
      }
    }
  }
  return Exception::kSuccess;
}

Exception BleSocket::SendIntroduction() {
  Exception result = {Exception::kFailed};
  absl::Notification notification;
  if (RunOnSocketThread([this, &notification, &result]() {
        absl::MutexLock lock(mutex_);
        if (closed_ || !ble_output_stream_) {
          notification.Notify();
          return;
        }

        absl::StatusOr<BlePacket> ble_packet_status_or =
            BlePacket::CreateControlIntroductionPacket(service_id_hash_);
        if (!ble_packet_status_or.ok()) {
          LOG(WARNING) << "Failed to create BLE introduction packet: "
                       << ble_packet_status_or.status();
          notification.Notify();
          return;
        }
        result = ble_output_stream_->WriteControlPacket(
            ByteArray(ble_packet_status_or.value()));
        if (!result.Ok()) {
          LOG(WARNING) << "Failed to write BLE introduction packet: "
                       << result.value;
        }
        notification.Notify();
      })) {
    notification.WaitForNotification();
  }
  return result;
}

Exception BleSocket::SendDisconnection() {
  Exception result = {Exception::kFailed};
  absl::Notification notification;
  if (RunOnSocketThread([this, &notification, &result]() {
        absl::MutexLock lock(mutex_);
        if (closed_ || !ble_output_stream_) {
          notification.Notify();
          return;
        }

        absl::StatusOr<BlePacket> ble_packet_status_or =
            BlePacket::CreateControlDisconnectionPacket(service_id_hash_);
        if (!ble_packet_status_or.ok()) {
          LOG(WARNING) << "Failed to create BLE control disconnection packet: "
                       << ble_packet_status_or.status();
          notification.Notify();
          return;
        }
        result = ble_output_stream_->WriteControlPacket(
            ByteArray(ble_packet_status_or.value()));
        if (!result.Ok()) {
          LOG(WARNING) << "Failed to write BLE control disconnection packet: "
                       << result.value;
        }
        notification.Notify();
      })) {
    notification.WaitForNotification();
  }
  return result;
}

Exception BleSocket::SendPacketAcknowledgement(int received_size) {
  Exception result = {Exception::kFailed};
  absl::Notification notification;
  if (RunOnSocketThread([this, &notification, &result, &received_size]() {
        absl::MutexLock lock(mutex_);
        if (closed_ || !ble_output_stream_) {
          notification.Notify();
          return;
        }

        absl::StatusOr<BlePacket> ble_packet_status_or =
            BlePacket::CreateControlPacketAcknowledgementPacket(
                service_id_hash_, received_size);
        if (!ble_packet_status_or.ok()) {
          LOG(WARNING)
              << "Failed to create BLE control packet acknowledgement packet: "
              << ble_packet_status_or.status();
          notification.Notify();
          return;
        }
        result = ble_output_stream_->WriteControlPacket(
            ByteArray(ble_packet_status_or.value()));
        if (!result.Ok()) {
          LOG(WARNING)
              << "Failed to write BLE control packet acknowledgement packet: "
              << result.value;
        }
        notification.Notify();
      })) {
    notification.WaitForNotification();
  }
  return result;
}

Exception BleSocket::ProcessIncomingL2capPacketValidation() {
  std::shared_ptr<BleInputStream> input_stream;
  std::shared_ptr<BleOutputStream> output_stream;
  nearby::BleL2capSocket l2cap_socket_copy;
  absl::Duration timeout = kDefaultL2capValidationTimeout;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || !ble_input_stream_) {
      return {Exception::kFailed};
    }
    input_stream = ble_input_stream_;
    output_stream = ble_output_stream_;
    l2cap_socket_copy = l2cap_socket_;
    timeout = l2cap_validation_timeout_;
  }

  struct ValidationTimeoutState {
    absl::Mutex mutex;
    bool finished ABSL_GUARDED_BY(mutex) = false;
    bool timed_out ABSL_GUARDED_BY(mutex) = false;
  };
  auto timer_state = std::make_shared<ValidationTimeoutState>();
  ThreadTimer timeout_timer(
      validation_timer_executor_, "incoming_l2cap_validation_timeout", timeout,
      [timer_state, input_stream, output_stream,
       l2cap_socket_copy = std::move(l2cap_socket_copy)]() mutable {
        {
          absl::MutexLock lock(timer_state->mutex);
          if (timer_state->finished) {
            return;
          }
          timer_state->timed_out = true;
        }
        LOG(WARNING) << "Incoming L2CAP packet validation timed out; closing.";
        if (input_stream) {
          input_stream->Close();
        }
        if (output_stream) {
          output_stream->Close();
        }
        if (l2cap_socket_copy.IsValid()) {
          l2cap_socket_copy.Close();
        }
      });
  absl::Cleanup stop_timer = [&timer_state, &timeout_timer]() {
    {
      absl::MutexLock lock(timer_state->mutex);
      timer_state->finished = true;
    }
    timeout_timer.Cancel();
  };

  absl::StatusOr<BleL2capPacket> ble_l2cap_packet_status_or =
      BleL2capPacket::CreateFromStream(*input_stream);
  if (!ble_l2cap_packet_status_or.ok()) {
    LOG(WARNING) << "Failed to create BleL2capPacket: "
                 << ble_l2cap_packet_status_or.status();
    return {Exception::kFailed};
  }

  // Make sure the packet is a data connection request.
  BleL2capPacket ble_l2cap_packet = ble_l2cap_packet_status_or.value();
  if (!ble_l2cap_packet.IsDataConnectionRequest()) {
    LOG(WARNING)
        << "Received an L2CAP packet that is not a data connection request.";
    return {Exception::kFailed};
  }

  // Send out the Command::kResponseDataConnectionReady packet.
  Exception result =
      SendL2capPacket(BleL2capPacket::ByteArrayForDataConnectionReady());
  if (!result.Ok()) {
    LOG(WARNING)
        << "Failed to send L2CAP data connection ready response packet: "
        << result.value;
    return result;
  }

  bool timed_out = false;
  {
    absl::MutexLock lock(timer_state->mutex);
    timer_state->finished = true;
    timed_out = timer_state->timed_out;
  }
  timeout_timer.Cancel();
  return timed_out ? Exception{Exception::kIo} : result;
}

Exception BleSocket::ProcessOutgoingL2capPacketValidation() {
  std::shared_ptr<BleInputStream> input_stream;
  std::shared_ptr<BleOutputStream> output_stream;
  nearby::BleL2capSocket l2cap_socket_copy;
  absl::Duration timeout = kDefaultL2capValidationTimeout;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || !ble_input_stream_) {
      return {Exception::kFailed};
    }
    input_stream = ble_input_stream_;
    output_stream = ble_output_stream_;
    l2cap_socket_copy = l2cap_socket_;
    timeout = l2cap_validation_timeout_;
  }

  struct ValidationTimeoutState {
    absl::Mutex mutex;
    bool finished ABSL_GUARDED_BY(mutex) = false;
    bool timed_out ABSL_GUARDED_BY(mutex) = false;
  };
  auto timer_state = std::make_shared<ValidationTimeoutState>();
  ThreadTimer timeout_timer(
      validation_timer_executor_, "outgoing_l2cap_validation_timeout", timeout,
      [timer_state, input_stream, output_stream,
       l2cap_socket_copy = std::move(l2cap_socket_copy)]() mutable {
        {
          absl::MutexLock lock(timer_state->mutex);
          if (timer_state->finished) {
            return;
          }
          timer_state->timed_out = true;
        }
        LOG(WARNING) << "Outgoing L2CAP packet validation timed out; closing.";
        if (input_stream) {
          input_stream->Close();
        }
        if (output_stream) {
          output_stream->Close();
        }
        if (l2cap_socket_copy.IsValid()) {
          l2cap_socket_copy.Close();
        }
      });
  absl::Cleanup stop_timer = [&timer_state, &timeout_timer]() {
    {
      absl::MutexLock lock(timer_state->mutex);
      timer_state->finished = true;
    }
    timeout_timer.Cancel();
  };

  // Send out the Command::kRequestDataConnection packet.
  Exception result = SendL2capPacket(
      BleL2capPacket::ByteArrayForRequestDataConnection());
  if (!result.Ok()) {
    LOG(WARNING) << "Failed to send L2CAP request data connection packet: "
                 << result.value;
    return result;
  }

  // Wait here for the Command::kResponseDataConnectionReady packet.
  absl::StatusOr<BleL2capPacket> ble_l2cap_packet_status_or =
      BleL2capPacket::CreateFromStream(*input_stream);
  if (!ble_l2cap_packet_status_or.ok()) {
    LOG(WARNING) << "Failed to create BleL2capPacket: "
                 << ble_l2cap_packet_status_or.status();
    return {Exception::kFailed};
  }
  BleL2capPacket ble_l2cap_packet = ble_l2cap_packet_status_or.value();
  if (!ble_l2cap_packet.IsDataConnectionReadyResponse()) {
    LOG(WARNING) << "Unexpected L2CAP packet received.";
    return {Exception::kFailed};
  }
  bool timed_out = false;
  {
    absl::MutexLock lock(timer_state->mutex);
    timer_state->finished = true;
    timed_out = timer_state->timed_out;
  }
  timeout_timer.Cancel();
  return timed_out ? Exception{Exception::kIo} : Exception{Exception::kSuccess};
}

Exception BleSocket::SendL2capPacket(const ByteArray& packet_byte) {
  Exception result = {Exception::kFailed};
  absl::Notification notification;
  if (RunOnSocketThread([this, &packet_byte, &notification, &result]() {
        absl::MutexLock lock(mutex_);
        if (closed_ || !ble_output_stream_) {
          notification.Notify();
          return;
        }
        result = ble_output_stream_->WriteControlPacket(packet_byte);
        if (!result.Ok()) {
          LOG(WARNING) << "Failed to write L2CAP packet: " << result.value;
        }
        notification.Notify();
      })) {
    notification.WaitForNotification();
  }
  return result;
}

bool BleSocket::RunOnSocketThread(Runnable runnable) {
  return serial_executor_.Execute(std::move(runnable));
}

}  // namespace mediums
}  // namespace connections
}  // namespace nearby
