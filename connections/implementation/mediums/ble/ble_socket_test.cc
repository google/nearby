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
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble/ble_l2cap_packet.h"
#include "connections/implementation/mediums/ble/ble_packet.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/ble.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/byte_utils.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/output_stream.h"
#include "internal/platform/single_thread_executor.h"
#include "proto/connections_enums.pb.h"

namespace nearby {
namespace connections {
namespace mediums {
namespace {

using ::location::nearby::proto::connections::Medium;

constexpr absl::string_view kServiceIdHash{"\x0a\x0b\x0c"};

class FakeInputStream : public InputStream {
 public:
  ExceptionOr<ByteArray> Read(std::int64_t size) override {
    absl::MutexLock lock(mutex_);
    if (exception_on_read_) {
      return ExceptionOr<ByteArray>(Exception::kIo);
    }
    if (buffer_.empty()) {
      if (eof_on_empty_) {
        return ExceptionOr<ByteArray>{ByteArray{}};
      }
      return ExceptionOr<ByteArray>(Exception::kIo);
    }
    size_t read_size = std::min(static_cast<size_t>(size), buffer_.size());
    ByteArray result{buffer_.data(), read_size};
    buffer_.erase(0, read_size);
    return ExceptionOr<ByteArray>{result};
  }
  Exception Close() override { return {Exception::kSuccess}; }

  void Append(const ByteArray& data) {
    absl::MutexLock lock(mutex_);
    absl::StrAppend(&buffer_, std::string(data));
  }

  void SetExceptionOnRead(bool exception_on_read) {
    absl::MutexLock lock(mutex_);
    exception_on_read_ = exception_on_read;
  }

  void SetEofOnEmpty(bool eof_on_empty) {
    absl::MutexLock lock(mutex_);
    eof_on_empty_ = eof_on_empty;
  }

 private:
  absl::Mutex mutex_;
  std::string buffer_;
  bool exception_on_read_ = false;
  bool eof_on_empty_ = false;
};

class FakeOutputStream : public OutputStream {
 public:
  Exception Write(absl::string_view data) override {
    std::function<void()> on_write;
    {
      absl::MutexLock lock(mutex_);
      if (exception_on_write_) {
        return {Exception::kIo};
      }
      absl::StrAppend(&buffer_, data);
      on_write = on_write_;
    }
    if (on_write) {
      on_write();
    }
    return {Exception::kSuccess};
  }
  Exception Flush() override { return {Exception::kSuccess}; }
  Exception Close() override { return {Exception::kSuccess}; }
  std::string GetPayload() {
    absl::MutexLock lock(mutex_);
    return buffer_;
  }
  void Clear() {
    absl::MutexLock lock(mutex_);
    buffer_.clear();
  }
  void SetExceptionOnWrite(bool exception_on_write) {
    absl::MutexLock lock(mutex_);
    exception_on_write_ = exception_on_write;
  }
  void SetOnWrite(std::function<void()> on_write) {
    absl::MutexLock lock(mutex_);
    on_write_ = std::move(on_write);
  }

 private:
  absl::Mutex mutex_;
  std::string buffer_;
  bool exception_on_write_ = false;
  std::function<void()> on_write_;
};

class FakeBleSocketImpl : public api::ble::BleSocket {
 public:
  FakeBleSocketImpl(InputStream& input_stream, OutputStream& output_stream)
      : input_stream_(input_stream), output_stream_(output_stream) {}

  api::ble::BlePeripheral::UniqueId GetRemotePeripheralId() override {
    return {};
  }
  InputStream& GetInputStream() override { return input_stream_; }
  OutputStream& GetOutputStream() override { return output_stream_; }
  Exception Close() override {
    closed_ = true;
    return close_exception_;
  }

  bool IsClosed() const { return closed_; }
  void SetCloseException(Exception exception) { close_exception_ = exception; }

 private:
  InputStream& input_stream_;
  OutputStream& output_stream_;
  bool closed_ = false;
  Exception close_exception_ = {Exception::kSuccess};
};

class FakeBleL2capSocketImpl : public api::ble::BleL2capSocket {
 public:
  FakeBleL2capSocketImpl(InputStream& input_stream, OutputStream& output_stream)
      : input_stream_(input_stream), output_stream_(output_stream) {}

  api::ble::BlePeripheral::UniqueId GetRemotePeripheralId() override {
    return {};
  }
  InputStream& GetInputStream() override { return input_stream_; }
  OutputStream& GetOutputStream() override { return output_stream_; }
  Exception Close() override {
    closed_ = true;
    return close_exception_;
  }

  bool IsClosed() const { return closed_; }
  void SetCloseException(Exception exception) { close_exception_ = exception; }

 private:
  InputStream& input_stream_;
  OutputStream& output_stream_;
  bool closed_ = false;
  Exception close_exception_ = {Exception::kSuccess};
};

class BleSocketBleMediumTest : public ::testing::Test {
 protected:
  void SetUp() override {
    nearby::BlePeripheral peripheral;

    auto fake_socket_impl = std::make_unique<FakeBleSocketImpl>(
        fake_input_stream_, fake_output_stream_);
    fake_socket_impl_ = fake_socket_impl.get();

    nearby::BleSocket platform_socket(peripheral, std::move(fake_socket_impl));

    socket_ = BleSocket::CreateWithBleSocket(
        std::move(platform_socket), ByteArray(std::string(kServiceIdHash)));
    ASSERT_NE(socket_, nullptr);
  }

  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

  FakeInputStream fake_input_stream_;
  FakeOutputStream fake_output_stream_;
  FakeBleSocketImpl* fake_socket_impl_;
  std::unique_ptr<BleSocket> socket_;
};

TEST_F(BleSocketBleMediumTest, CloseSucceeds) {
  EXPECT_TRUE(socket_->Close().Ok());
}

TEST_F(BleSocketBleMediumTest, CloseFails_PropagatesException) {
  fake_socket_impl_->SetCloseException({Exception::kIo});

  Exception result = socket_->Close();

  EXPECT_EQ(result.value, Exception::kIo);
}

TEST_F(BleSocketBleMediumTest, GetInputStreamReturnsSameStreamInstance) {
  InputStream& stream1 = socket_->GetInputStream();
  InputStream& stream2 = socket_->GetInputStream();

  EXPECT_EQ(&stream1, &stream2);
}

TEST_F(BleSocketBleMediumTest, GetOutputStreamReturnsSameStreamInstance) {
  OutputStream& stream1 = socket_->GetOutputStream();
  OutputStream& stream2 = socket_->GetOutputStream();

  EXPECT_EQ(&stream1, &stream2);
}

TEST_F(BleSocketBleMediumTest, GetRemotePeripheralReturnsSameInstance) {
  nearby::BlePeripheral& peripheral1 = socket_->GetRemotePeripheral();
  nearby::BlePeripheral& peripheral2 = socket_->GetRemotePeripheral();

  EXPECT_EQ(&peripheral1, &peripheral2);
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithCorrectServiceIdHash) {
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));
  auto result = socket_->DispatchPacket();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result(), ByteArray(std::string(kServiceIdHash)));
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithWrongServiceIdHash) {
  fake_input_stream_.Append(ByteArray("\x01\x02\x03"));
  auto result = socket_->DispatchPacket();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithControlPacket) {
  auto control_packet_status = BlePacket::CreateControlIntroductionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(control_packet_status.ok());
  BlePacket control_packet = control_packet_status.value();
  fake_input_stream_.Append(ByteArray(control_packet));
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));

  auto result = socket_->DispatchPacket();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result(), ByteArray(std::string(kServiceIdHash)));
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithReadError) {
  fake_input_stream_.SetExceptionOnRead(true);
  auto result = socket_->DispatchPacket();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithControlLength0x80Fails) {
  // Control packet prefix, followed by a 4-byte block whose last byte (0x80)
  // has the varint continuation bit set, followed by 0x80 bytes of body.
  fake_input_stream_.Append(ByteArray("\x00\x00\x00", 3));
  fake_input_stream_.Append(ByteArray("\x08\x01\x12\x80", 4));
  fake_input_stream_.Append(ByteArray(std::string(0x80, 'a')));

  auto result = socket_->DispatchPacket();

  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
  // The packet is rejected before the body is read.
  auto remaining = fake_input_stream_.Read(0x80);
  ASSERT_TRUE(remaining.ok());
  EXPECT_EQ(remaining.result(), ByteArray(std::string(0x80, 'a')));
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithControlLength0xFFFails) {
  fake_input_stream_.Append(ByteArray("\x00\x00\x00", 3));
  fake_input_stream_.Append(ByteArray("\x08\x01\x12\xff", 4));
  fake_input_stream_.Append(ByteArray(std::string(0xff, 'a')));

  auto result = socket_->DispatchPacket();

  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
  // The packet is rejected before the body is read.
  auto remaining = fake_input_stream_.Read(0xff);
  ASSERT_TRUE(remaining.ok());
  EXPECT_EQ(remaining.result(), ByteArray(std::string(0xff, 'a')));
}

TEST_F(BleSocketBleMediumTest, DispatchPacketWithZeroControlLengthFails) {
  // No body follows; a zero length must fail fast instead of issuing Read(0).
  fake_input_stream_.Append(ByteArray("\x00\x00\x00", 3));
  fake_input_stream_.Append(ByteArray("\x08\x01\x12\x00", 4));

  auto result = socket_->DispatchPacket();

  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
}

TEST_F(BleSocketBleMediumTest, ReadPayloadLengthSuccess) {
  constexpr int kPayloadLength = 12345;
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(kPayloadLength)));
  auto result = socket_->ReadPayloadLength();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result(), kPayloadLength);
}

TEST_F(BleSocketBleMediumTest, ReadPayloadLengthReadError) {
  fake_input_stream_.SetExceptionOnRead(true);
  auto result = socket_->ReadPayloadLength();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleSocketBleMediumTest, ReadPayloadLengthAfterClose) {
  socket_->Close();
  auto result = socket_->ReadPayloadLength();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleSocketBleMediumTest,
       ReadPayloadLengthReturnsZeroOnBleMediumWithoutSkipping) {
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(0)));
  auto result = socket_->ReadPayloadLength();
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.result(), 0);
}

TEST_F(BleSocketBleMediumTest, WritePayloadLengthSuccess) {
  constexpr int kPayloadLength = 12345;
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleSocketBleMediumTest, WritePayloadLengthAfterClose) {
  constexpr int kPayloadLength = 12345;
  socket_->Close();
  EXPECT_FALSE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleSocketBleMediumTest, WritePayloadLengthFailsIfCalledTwice) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  constexpr int kPayloadLength = 12345;
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
  EXPECT_FALSE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleSocketBleMediumTest, WritePayloadLengthSucceedsIfCalledAfterWrite) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  constexpr int kPayloadLength = 12345;
  absl::string_view payload = "payload";
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
  EXPECT_TRUE(socket_->GetOutputStream().Write(payload).Ok());
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleSocketBleMediumTest, IsValid) {
  EXPECT_TRUE(socket_->IsValid());
  EXPECT_TRUE(socket_->Close().Ok());
  EXPECT_TRUE(socket_->IsValid());
}

TEST_F(BleSocketBleMediumTest, SendIntroductionSuccess) {
  EXPECT_TRUE(socket_->SendIntroduction().Ok());
  auto intro_packet = BlePacket::CreateControlIntroductionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(intro_packet.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*intro_packet)));
}

TEST_F(BleSocketBleMediumTest, SendIntroductionAfterClose) {
  socket_->Close();
  EXPECT_FALSE(socket_->SendIntroduction().Ok());
}

TEST_F(BleSocketBleMediumTest, SendIntroductionWriteFails) {
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->SendIntroduction().Ok());
}

TEST_F(BleSocketBleMediumTest, GetMedium) {
  EXPECT_EQ(socket_->GetMedium(), Medium::BLE);
}

TEST_F(BleSocketBleMediumTest, SendDisconnectionSuccess) {
  EXPECT_TRUE(socket_->SendDisconnection().Ok());
  auto disconnection_packet = BlePacket::CreateControlDisconnectionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(disconnection_packet.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*disconnection_packet)));
}

TEST_F(BleSocketBleMediumTest, SendDisconnectionAfterClose) {
  socket_->Close();
  EXPECT_FALSE(socket_->SendDisconnection().Ok());
}

TEST_F(BleSocketBleMediumTest, SendDisconnectionWriteFails) {
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->SendDisconnection().Ok());
}

TEST_F(BleSocketBleMediumTest, SendPacketAcknowledgementSuccess) {
  constexpr int kReceivedSize = 100;
  EXPECT_TRUE(socket_->SendPacketAcknowledgement(kReceivedSize).Ok());
  auto ack_packet = BlePacket::CreateControlPacketAcknowledgementPacket(
      ByteArray(std::string(kServiceIdHash)), kReceivedSize);
  ASSERT_TRUE(ack_packet.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*ack_packet)));
}

TEST_F(BleSocketBleMediumTest, SendPacketAcknowledgementAfterClose) {
  constexpr int kReceivedSize = 100;
  socket_->Close();
  EXPECT_FALSE(socket_->SendPacketAcknowledgement(kReceivedSize).Ok());
}

TEST_F(BleSocketBleMediumTest, SendPacketAcknowledgementWriteFails) {
  constexpr int kReceivedSize = 100;
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->SendPacketAcknowledgement(kReceivedSize).Ok());
}

class BleL2capSocketBleMediumTest : public ::testing::Test {
 protected:
  void SetUp() override {
    nearby::BlePeripheral peripheral;
    auto fake_l2cap_socket_impl = std::make_unique<FakeBleL2capSocketImpl>(
        fake_input_stream_, fake_output_stream_);

    fake_l2cap_socket_impl_ = fake_l2cap_socket_impl.get();

    nearby::BleL2capSocket platform_l2cap_socket(
        peripheral, std::move(fake_l2cap_socket_impl));

    socket_ = BleSocket::CreateWithL2capSocket(
        std::move(platform_l2cap_socket),
        ByteArray(std::string(kServiceIdHash)));
    ASSERT_NE(socket_, nullptr);
  }

  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

  FakeInputStream fake_input_stream_;
  FakeOutputStream fake_output_stream_;
  FakeBleL2capSocketImpl* fake_l2cap_socket_impl_;
  std::unique_ptr<BleSocket> socket_;
};

TEST_F(BleL2capSocketBleMediumTest, CloseSucceeds) {
  EXPECT_TRUE(socket_->Close().Ok());
}

TEST_F(BleL2capSocketBleMediumTest, CloseFails_PropagatesException) {
  fake_l2cap_socket_impl_->SetCloseException({Exception::kIo});

  Exception result = socket_->Close();

  EXPECT_EQ(result.value, Exception::kIo);
}

TEST_F(BleL2capSocketBleMediumTest, GetInputStreamReturnsSameStreamInstance) {
  InputStream& stream1 = socket_->GetInputStream();
  InputStream& stream2 = socket_->GetInputStream();

  EXPECT_EQ(&stream1, &stream2);
}

TEST_F(BleL2capSocketBleMediumTest, GetOutputStreamReturnsSameStreamInstance) {
  OutputStream& stream1 = socket_->GetOutputStream();
  OutputStream& stream2 = socket_->GetOutputStream();

  EXPECT_EQ(&stream1, &stream2);
}

TEST_F(BleL2capSocketBleMediumTest, GetRemotePeripheralReturnsSameInstance) {
  nearby::BlePeripheral& peripheral1 = socket_->GetRemotePeripheral();
  nearby::BlePeripheral& peripheral2 = socket_->GetRemotePeripheral();

  EXPECT_EQ(&peripheral1, &peripheral2);
}

TEST_F(BleL2capSocketBleMediumTest, DispatchPacketWithCorrectServiceIdHash) {
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));
  auto result = socket_->DispatchPacket();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result(), ByteArray(std::string(kServiceIdHash)));
}

TEST_F(BleL2capSocketBleMediumTest, DispatchPacketWithWrongServiceIdHash) {
  fake_input_stream_.Append(ByteArray("\x01\x02\x03"));
  auto result = socket_->DispatchPacket();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
}

TEST_F(BleL2capSocketBleMediumTest, DispatchPacketWithControlPacket) {
  auto control_packet_status = BlePacket::CreateControlIntroductionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(control_packet_status.ok());
  BlePacket control_packet = control_packet_status.value();
  fake_input_stream_.Append(ByteArray(control_packet));
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));

  auto result = socket_->DispatchPacket();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result(), ByteArray(std::string(kServiceIdHash)));
}

TEST_F(BleL2capSocketBleMediumTest, DispatchPacketWithReadError) {
  fake_input_stream_.SetExceptionOnRead(true);
  auto result = socket_->DispatchPacket();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleL2capSocketBleMediumTest, ReadPayloadLengthSuccess) {
  constexpr int kPayloadLength = 12345;
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(kPayloadLength)));
  auto result = socket_->ReadPayloadLength();
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.result(), kPayloadLength);
}

TEST_F(BleL2capSocketBleMediumTest, ReadPayloadLengthReadError) {
  fake_input_stream_.SetExceptionOnRead(true);
  auto result = socket_->ReadPayloadLength();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleL2capSocketBleMediumTest, ReadPayloadLengthAfterClose) {
  socket_->Close();
  auto result = socket_->ReadPayloadLength();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleL2capSocketBleMediumTest, WritePayloadLengthSuccess) {
  constexpr int kPayloadLength = 12345;
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleL2capSocketBleMediumTest, WritePayloadLengthAfterClose) {
  constexpr int kPayloadLength = 12345;
  socket_->Close();
  EXPECT_FALSE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleL2capSocketBleMediumTest, WritePayloadLengthFailsIfCalledTwice) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  constexpr int kPayloadLength = 12345;
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
  EXPECT_FALSE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       WritePayloadLengthSucceedsIfCalledAfterWrite) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  constexpr int kPayloadLength = 12345;
  absl::string_view payload = "payload";
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
  EXPECT_TRUE(socket_->GetOutputStream().Write(payload).Ok());
  EXPECT_TRUE(socket_->WritePayloadLength(kPayloadLength).Ok());
}

TEST_F(BleL2capSocketBleMediumTest, IsValid) {
  EXPECT_TRUE(socket_->IsValid());
  EXPECT_TRUE(socket_->Close().Ok());
  EXPECT_TRUE(socket_->IsValid());
}

TEST_F(BleL2capSocketBleMediumTest, SendIntroductionSuccess) {
  EXPECT_TRUE(socket_->SendIntroduction().Ok());
  auto intro_packet = BlePacket::CreateControlIntroductionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(intro_packet.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*intro_packet)));
}

TEST_F(BleL2capSocketBleMediumTest, SendIntroductionAfterClose) {
  socket_->Close();
  EXPECT_FALSE(socket_->SendIntroduction().Ok());
}

TEST_F(BleL2capSocketBleMediumTest, SendIntroductionWriteFails) {
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->SendIntroduction().Ok());
}

TEST_F(BleL2capSocketBleMediumTest, GetMedium) {
  EXPECT_EQ(socket_->GetMedium(), Medium::BLE_L2CAP);
}

TEST_F(BleL2capSocketBleMediumTest, SendDisconnectionSuccess) {
  EXPECT_TRUE(socket_->SendDisconnection().Ok());
  auto disconnection_packet = BlePacket::CreateControlDisconnectionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(disconnection_packet.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*disconnection_packet)));
}

TEST_F(BleL2capSocketBleMediumTest, SendDisconnectionAfterClose) {
  socket_->Close();
  EXPECT_FALSE(socket_->SendDisconnection().Ok());
}

TEST_F(BleL2capSocketBleMediumTest, SendDisconnectionWriteFails) {
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->SendDisconnection().Ok());
}

TEST_F(BleL2capSocketBleMediumTest, SendPacketAcknowledgementSuccess) {
  constexpr int kReceivedSize = 100;
  EXPECT_TRUE(socket_->SendPacketAcknowledgement(kReceivedSize).Ok());
  auto ack_packet = BlePacket::CreateControlPacketAcknowledgementPacket(
      ByteArray(std::string(kServiceIdHash)), kReceivedSize);
  ASSERT_TRUE(ack_packet.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*ack_packet)));
}

TEST_F(BleL2capSocketBleMediumTest, SendPacketAcknowledgementAfterClose) {
  constexpr int kReceivedSize = 100;
  socket_->Close();
  EXPECT_FALSE(socket_->SendPacketAcknowledgement(kReceivedSize).Ok());
}

TEST_F(BleL2capSocketBleMediumTest, SendPacketAcknowledgementWriteFails) {
  constexpr int kReceivedSize = 100;
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->SendPacketAcknowledgement(kReceivedSize).Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationSuccess) {
  fake_input_stream_.Append(
      BleL2capPacket::ByteArrayForRequestDataConnection());
  EXPECT_TRUE(socket_->ProcessIncomingL2capPacketValidation().Ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(BleL2capPacket::ByteArrayForDataConnectionReady()));
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationReadFails) {
  fake_input_stream_.SetExceptionOnRead(true);
  EXPECT_FALSE(socket_->ProcessIncomingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationEofFails) {
  fake_input_stream_.SetEofOnEmpty(true);
  EXPECT_FALSE(socket_->ProcessIncomingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationTruncatedPacketAtEofFails) {
  fake_input_stream_.SetEofOnEmpty(true);
  fake_input_stream_.Append(ByteArray(std::string(
      1, static_cast<char>(BleL2capPacket::Command::kRequestAdvertisement))));
  EXPECT_FALSE(socket_->ProcessIncomingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessOutgoingL2capPacketValidationEofFails) {
  fake_input_stream_.SetEofOnEmpty(true);
  EXPECT_FALSE(socket_->ProcessOutgoingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationWrongPacket) {
  fake_input_stream_.Append(BleL2capPacket::ByteArrayForDataConnectionReady());
  EXPECT_FALSE(socket_->ProcessIncomingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationWriteFails) {
  fake_input_stream_.Append(
      BleL2capPacket::ByteArrayForRequestDataConnection());
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->ProcessIncomingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessIncomingL2capPacketValidationAfterClose) {
  socket_->Close();
  EXPECT_FALSE(socket_->ProcessIncomingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessOutgoingL2capPacketValidationSuccess) {
  fake_input_stream_.Append(BleL2capPacket::ByteArrayForDataConnectionReady());
  EXPECT_TRUE(socket_->ProcessOutgoingL2capPacketValidation().Ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(BleL2capPacket::ByteArrayForRequestDataConnection()));
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessOutgoingL2capPacketValidationWriteFails) {
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_FALSE(socket_->ProcessOutgoingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessOutgoingL2capPacketValidationReadFails) {
  fake_input_stream_.SetExceptionOnRead(true);
  EXPECT_FALSE(socket_->ProcessOutgoingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessOutgoingL2capPacketValidationWrongPacket) {
  fake_input_stream_.Append(
      BleL2capPacket::ByteArrayForRequestDataConnection());
  EXPECT_FALSE(socket_->ProcessOutgoingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ProcessOutgoingL2capPacketValidationAfterClose) {
  socket_->Close();
  EXPECT_FALSE(socket_->ProcessOutgoingL2capPacketValidation().Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ReadPayloadLengthSkipsZeroLengthL2capGarbagePrefix) {
  constexpr int kPayloadLength = 12345;
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(0)));
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(kPayloadLength)));

  auto result = socket_->ReadPayloadLength();
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.result(), kPayloadLength);

  // Only a single acknowledgement for kPayloadLength (never for 0) was sent.
  auto expected_ack = BlePacket::CreateControlPacketAcknowledgementPacket(
      ByteArray(std::string(kServiceIdHash)), kPayloadLength);
  ASSERT_TRUE(expected_ack.ok());
  EXPECT_EQ(fake_output_stream_.GetPayload(),
            std::string(ByteArray(*expected_ack)));
}

TEST_F(BleL2capSocketBleMediumTest, ReadPayloadLengthFailsOnTruncatedRead) {
  fake_input_stream_.SetEofOnEmpty(true);
  fake_input_stream_.Append(ByteArray("\x00\x01", 2));

  auto result = socket_->ReadPayloadLength();
  EXPECT_FALSE(result.ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       L2capWriteBlocksAboveAckWindowAndResumesOnPacketAcknowledgement) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  socket_->SetL2capFlowControlForTesting(/*max_unacked_bytes=*/16,
                                         absl::Seconds(2));

  std::string payload(20, 'x');
  ASSERT_TRUE(socket_->WritePayloadLength(payload.size()).Ok());

  absl::Notification write_done;
  Exception write_result{Exception::kFailed};
  SingleThreadExecutor writer;
  writer.Execute([&]() {
    write_result = socket_->GetOutputStream().Write(payload);
    write_done.Notify();
  });

  // The write exceeds the 16-byte ACK window, so it must wait for an ACK.
  EXPECT_FALSE(
      write_done.WaitForNotificationWithTimeout(absl::Milliseconds(80)));

  auto ack_packet = BlePacket::CreateControlPacketAcknowledgementPacket(
      ByteArray(std::string(kServiceIdHash)), /*received_size=*/20);
  ASSERT_TRUE(ack_packet.ok());
  fake_input_stream_.Append(ByteArray(*ack_packet));
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));
  auto dispatched = socket_->DispatchPacket();
  ASSERT_TRUE(dispatched.ok());

  EXPECT_TRUE(write_done.WaitForNotificationWithTimeout(absl::Seconds(1)));
  EXPECT_TRUE(write_result.Ok());
  writer.Shutdown();
}

TEST_F(BleL2capSocketBleMediumTest,
       L2capWriteFallsBackToUnackedModeOnAckTimeout) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  socket_->SetL2capFlowControlForTesting(/*max_unacked_bytes=*/8,
                                         absl::Milliseconds(50));

  std::string payload(16, 'y');
  ASSERT_TRUE(socket_->WritePayloadLength(payload.size()).Ok());
  EXPECT_TRUE(socket_->GetOutputStream().Write(payload).Ok());

  // After timeout marks the remote as non-ACKing, subsequent writes do not
  // wait.
  ASSERT_TRUE(socket_->WritePayloadLength(payload.size()).Ok());
  EXPECT_TRUE(socket_->GetOutputStream().Write(payload).Ok());
}

TEST_F(BleL2capSocketBleMediumTest,
       ReadPayloadLengthFailsAfterExceedingZeroLengthL2capLimit) {
  // 17 consecutive 0-length frames exceed the 16-frame skip bound.
  for (int i = 0; i < 17; ++i) {
    if (i > 0) {
      fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));
    }
    fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(0)));
  }

  auto result = socket_->ReadPayloadLength();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
}

TEST_F(BleL2capSocketBleMediumTest,
       CloseDuringWaitForAckWindowDoesNotCrashOrHang) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  socket_->SetL2capFlowControlForTesting(/*max_unacked_bytes=*/16,
                                         absl::Seconds(5));

  std::string payload(20, 'z');
  ASSERT_TRUE(socket_->WritePayloadLength(payload.size()).Ok());
  OutputStream& output_stream = socket_->GetOutputStream();

  absl::Notification write_done;
  SingleThreadExecutor writer;
  writer.Execute([&]() {
    (void)output_stream.Write(payload);
    write_done.Notify();
  });

  // Wait until the writer is blocked in WaitForAckWindow.
  EXPECT_FALSE(
      write_done.WaitForNotificationWithTimeout(absl::Milliseconds(80)));

  // Mirror BaseEndpointChannel::Close(): close output stream then socket_
  // concurrently while WaitForAckWindow is waking up.
  EXPECT_TRUE(output_stream.Close().Ok());
  EXPECT_TRUE(socket_->Close().Ok());

  EXPECT_TRUE(write_done.WaitForNotificationWithTimeout(absl::Seconds(1)));
  writer.Shutdown();
}

TEST_F(BleL2capSocketBleMediumTest,
       L2capWriteDoesNotLoseCreditWhenAckArrivesDuringSourceWrite) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  socket_->SetL2capFlowControlForTesting(/*max_unacked_bytes=*/16,
                                         absl::Seconds(2));

  // Deliver the ACK synchronously while source_.Write() is still executing.
  bool ack_sent = false;
  absl::Cleanup clear_on_write = [this]() {
    fake_output_stream_.SetOnWrite(nullptr);
  };
  fake_output_stream_.SetOnWrite([&]() {
    if (ack_sent) {
      return;
    }
    ack_sent = true;
    auto ack_packet = BlePacket::CreateControlPacketAcknowledgementPacket(
        ByteArray(std::string(kServiceIdHash)), /*received_size=*/20);
    ASSERT_TRUE(ack_packet.ok());
    fake_input_stream_.Append(ByteArray(*ack_packet));
    fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));
    ASSERT_TRUE(socket_->DispatchPacket().ok());
  });

  std::string payload(20, 'a');
  ASSERT_TRUE(socket_->WritePayloadLength(payload.size()).Ok());

  absl::Notification first_write_done;
  Exception first_result{Exception::kFailed};
  std::string second_payload(12, 'b');
  absl::Notification second_write_done;
  Exception second_result{Exception::kFailed};
  SingleThreadExecutor writer;
  writer.Execute([&]() {
    first_result = socket_->GetOutputStream().Write(payload);
    first_write_done.Notify();
  });

  // Because unacked_bytes_ was reserved before source_.Write(), the in-flight
  // ACK credits it back and Write() completes immediately without hitting the
  // 2s timeout.
  EXPECT_TRUE(
      first_write_done.WaitForNotificationWithTimeout(absl::Milliseconds(500)));
  EXPECT_TRUE(first_result.Ok());
  fake_output_stream_.SetOnWrite(nullptr);

  // Subsequent write within the 16-byte window also proceeds immediately.
  ASSERT_TRUE(socket_->WritePayloadLength(second_payload.size()).Ok());
  writer.Execute([&]() {
    second_result = socket_->GetOutputStream().Write(second_payload);
    second_write_done.Notify();
  });
  EXPECT_TRUE(second_write_done.WaitForNotificationWithTimeout(
      absl::Milliseconds(500)));
  EXPECT_TRUE(second_result.Ok());
  writer.Shutdown();
}

TEST_F(BleL2capSocketBleMediumTest,
       L2capWriteRollsBackUnackedBytesOnWriteError) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kRefactorBleL2cap,
      true);
  socket_->SetL2capFlowControlForTesting(/*max_unacked_bytes=*/16,
                                         absl::Seconds(2));

  std::string large_payload(20, 'e');
  ASSERT_TRUE(socket_->WritePayloadLength(large_payload.size()).Ok());
  fake_output_stream_.SetExceptionOnWrite(true);
  EXPECT_EQ(socket_->GetOutputStream().Write(large_payload).value,
            Exception::kIo);

  // Failed write must release its reserved unacked bytes so a subsequent write
  // within the 16-byte window does not stall waiting for ACKs.
  fake_output_stream_.SetExceptionOnWrite(false);
  std::string small_payload(12, 's');
  ASSERT_TRUE(socket_->WritePayloadLength(small_payload.size()).Ok());
  absl::Notification write_done;
  Exception write_result{Exception::kFailed};
  SingleThreadExecutor writer;
  writer.Execute([&]() {
    write_result = socket_->GetOutputStream().Write(small_payload);
    write_done.Notify();
  });
  EXPECT_TRUE(
      write_done.WaitForNotificationWithTimeout(absl::Milliseconds(500)));
  EXPECT_TRUE(write_result.Ok());
  writer.Shutdown();
}

TEST_F(BleSocketBleMediumTest, B13ReadPayloadLengthDoesNotSendAckOnGattMedium) {
  constexpr int kPayloadLength = 1234;
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(kPayloadLength)));
  auto result = socket_->ReadPayloadLength();
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.result(), kPayloadLength);
  EXPECT_TRUE(fake_output_stream_.GetPayload().empty());
}

TEST_F(BleL2capSocketBleMediumTest,
       B13DispatchPacketClosesOnDisconnectionControlFrame) {
  auto disconnect = BlePacket::CreateControlDisconnectionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(disconnect.ok());
  fake_input_stream_.Append(ByteArray(*disconnect));
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));

  auto result = socket_->DispatchPacket();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kIo);
  EXPECT_TRUE(fake_l2cap_socket_impl_->IsClosed());
}

TEST_F(BleL2capSocketBleMediumTest,
       B13DispatchPacketRejectsConsecutiveControlPacketFlood) {
  auto intro = BlePacket::CreateControlIntroductionPacket(
      ByteArray(std::string(kServiceIdHash)));
  ASSERT_TRUE(intro.ok());
  for (int i = 0; i < 33; ++i) {
    fake_input_stream_.Append(ByteArray(*intro));
  }
  fake_input_stream_.Append(ByteArray(std::string(kServiceIdHash)));

  auto result = socket_->DispatchPacket();
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(result.exception(), Exception::kFailed);
}

TEST_F(BleL2capSocketBleMediumTest,
       B13ReadPayloadLengthRejectsNegativeAndOversizedPayloadLength) {
  fake_input_stream_.Append(ByteArray(byte_utils::IntToBytes(-1)));
  auto negative_result = socket_->ReadPayloadLength();
  EXPECT_FALSE(negative_result.ok());
  EXPECT_EQ(negative_result.exception(), Exception::kIo);

  fake_input_stream_.Append(
      ByteArray(byte_utils::IntToBytes((1024 * 1024) + 1)));
  auto oversized_result = socket_->ReadPayloadLength();
  EXPECT_FALSE(oversized_result.ok());
  EXPECT_EQ(oversized_result.exception(), Exception::kIo);
}

TEST(BleL2capValidationConcurrencyTest,
     B13CloseDuringBlockedL2capValidationDoesNotDeadlock) {
  class BlockingInputStream : public InputStream {
   public:
    ExceptionOr<ByteArray> Read(std::int64_t) override {
      if (!read_entered_.HasBeenNotified()) {
        read_entered_.Notify();
      }
      unblock_.WaitForNotification();
      return ExceptionOr<ByteArray>(Exception::kIo);
    }
    Exception Close() override {
      ForceUnblock();
      return {Exception::kSuccess};
    }
    void WaitForReadEntered() { read_entered_.WaitForNotification(); }
    void ForceUnblock() {
      if (!unblock_.HasBeenNotified()) {
        unblock_.Notify();
      }
    }

   private:
    absl::Notification read_entered_;
    absl::Notification unblock_;
  };

  BlockingInputStream input_stream;
  FakeOutputStream output_stream;
  nearby::BlePeripheral peripheral;
  auto impl = std::make_unique<FakeBleL2capSocketImpl>(input_stream,
                                                       output_stream);
  nearby::BleL2capSocket platform_socket(peripheral, std::move(impl));
  auto ble_socket = BleSocket::CreateWithL2capSocket(
      std::move(platform_socket), ByteArray(std::string(kServiceIdHash)));

  SingleThreadExecutor validation_runner;
  SingleThreadExecutor close_runner;
  absl::Notification validation_done;
  absl::Notification close_done;

  validation_runner.Execute([&]() {
    (void)ble_socket->ProcessIncomingL2capPacketValidation();
    validation_done.Notify();
  });
  input_stream.WaitForReadEntered();

  close_runner.Execute([&]() {
    (void)ble_socket->Close();
    close_done.Notify();
  });

  bool closed_promptly =
      close_done.WaitForNotificationWithTimeout(absl::Milliseconds(300));
  if (!closed_promptly) {
    // Unblock so teardown doesn't hang when demonstrating the deadlock bug.
    input_stream.ForceUnblock();
  }
  EXPECT_TRUE(closed_promptly);
  EXPECT_TRUE(
      validation_done.WaitForNotificationWithTimeout(absl::Seconds(1)));
  EXPECT_TRUE(close_done.WaitForNotificationWithTimeout(absl::Seconds(1)));
  validation_runner.Shutdown();
  close_runner.Shutdown();
}

TEST(BleL2capValidationConcurrencyTest,
     B13L2capValidationTimesOutOnStalledPeer) {
  class StallingInputStream : public InputStream {
   public:
    ExceptionOr<ByteArray> Read(std::int64_t) override {
      unblock_.WaitForNotification();
      return ExceptionOr<ByteArray>(Exception::kIo);
    }
    Exception Close() override {
      if (!unblock_.HasBeenNotified()) {
        unblock_.Notify();
      }
      return {Exception::kSuccess};
    }

   private:
    absl::Notification unblock_;
  };

  StallingInputStream input_stream;
  FakeOutputStream output_stream;
  nearby::BlePeripheral peripheral;
  auto impl =
      std::make_unique<FakeBleL2capSocketImpl>(input_stream, output_stream);
  nearby::BleL2capSocket platform_socket(peripheral, std::move(impl));
  auto ble_socket = BleSocket::CreateWithL2capSocket(
      std::move(platform_socket), ByteArray(std::string(kServiceIdHash)));
  ble_socket->SetL2capValidationTimeoutForTesting(absl::Milliseconds(50));

  EXPECT_FALSE(ble_socket->ProcessOutgoingL2capPacketValidation().Ok());
  EXPECT_TRUE(ble_socket->Close().Ok());
}

}  // namespace
}  // namespace mediums
}  // namespace connections
}  // namespace nearby
