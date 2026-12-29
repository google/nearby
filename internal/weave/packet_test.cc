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

#include <string>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/str_format.h"

namespace nearby {
namespace weave {

namespace {

constexpr absl::string_view kExtraData = "\x34\x56\x78";
constexpr absl::string_view kConnectionRequestExtraData = "thirteen char";
constexpr absl::string_view kConnectionConfirmExtraData = "fifteen char...";

TEST(PacketTest, PacketIsNotTriviallyConstructible) {
  EXPECT_FALSE(std::is_trivially_constructible<Packet>());
}

TEST(PacketTest, CreateErrorPacketTest) {
  Packet packet = Packet::CreateErrorPacket();
  EXPECT_TRUE(packet.IsControlPacket());
  EXPECT_EQ(packet.GetControlCommandNumber(),
            Packet::ControlPacketType::kControlError);
  EXPECT_EQ(packet.GetPayload().size(), 0);
}

TEST(PacketTest, CreateConnectionConfirmPacketGoodTest) {
  Packet packet =
      Packet::CreateConnectionConfirmPacket(1, 15, kConnectionConfirmExtraData)
          .value();
  EXPECT_TRUE(packet.IsControlPacket());
  EXPECT_EQ(packet.GetControlCommandNumber(),
            Packet::ControlPacketType::kControlConnectionConfirm);
  ASSERT_EQ(packet.GetBytes().size(), 20);
  auto expected = absl::StrFormat("%c%c%c%c%c%s", 0b10000001, 0x00, 0x01, 0x00,
                                  0x0F, kConnectionConfirmExtraData);
  EXPECT_EQ(packet.GetBytes(), expected);
}

TEST(PacketTest, CreateConnectionConfirmPacketBadTest) {
  EXPECT_FALSE(Packet::CreateConnectionConfirmPacket(
                   /*selected_protocol_version=*/1, /*selected_packet_size=*/15,
                   "> than fifteen..")
                   .ok());
}

TEST(PacketTest, CreateConnectionRequestGoodPacketTest) {
  Packet packet = Packet::CreateConnectionRequestPacket(
                      0x0001, 0x0001, 0x000F, kConnectionRequestExtraData)
                      .value();
  EXPECT_TRUE(packet.IsControlPacket());
  EXPECT_EQ(packet.GetControlCommandNumber(),
            Packet::ControlPacketType::kControlConnectionRequest);
  ASSERT_EQ(packet.GetPayload().size(), 19);
  ASSERT_EQ(packet.GetBytes().size(), 20);
  auto expected = absl::StrCat(
      absl::StrFormat("%c%c%c%c%c%c%c%s", 0b10000000, 0x00, 0x01, 0x00, 0x01,
                      0x00, 0x0F, kConnectionRequestExtraData));
  EXPECT_EQ(packet.GetBytes(), expected);
}

TEST(PacketTest, CreateConnectionRequestBigProtocolVersionPacketTest) {
  ByteArray extraData = ByteArray(std::string(kExtraData));
  Packet packet =
      Packet::CreateConnectionRequestPacket(0x1001, 0x1001, 0x000F, kExtraData)
          .value();
  EXPECT_TRUE(packet.IsControlPacket());
  EXPECT_EQ(packet.GetControlCommandNumber(),
            Packet::ControlPacketType::kControlConnectionRequest);
  ASSERT_EQ(packet.GetPayload().size(), 9);
  ASSERT_EQ(packet.GetBytes().size(), 10);
  auto expected =
      absl::StrCat(absl::StrFormat("%c%c%c%c%c%c%c%s", 0b10000000, 0x10, 0x01,
                                   0x10, 0x01, 0x00, 0x0F, kExtraData));
  EXPECT_EQ(packet.GetBytes(), expected);
}

TEST(PacketTest, CreateConnectionRequestBadPacketTest) {
  EXPECT_FALSE(
      Packet::CreateConnectionRequestPacket(1, 1, 15, "> than 13 chr.").ok());
}

TEST(PacketTest, CreateDataPacketTest) {
  Packet packet =
      Packet::CreateDataPacket(false, false, ByteArray("big payload"));
  ASSERT_EQ(packet.GetBytes().size(), 12);
  EXPECT_TRUE(packet.IsDataPacket());
  EXPECT_FALSE(packet.IsFirstPacket());
  EXPECT_FALSE(packet.IsLastPacket());
  EXPECT_EQ(packet.GetPayload(), "big payload");
  EXPECT_EQ(packet.GetBytes().substr(1), "big payload");
  EXPECT_EQ(packet.GetPacketCounter(), 0);
}

TEST(PacketTest, SetPacketCounterTest) {
  Packet packet = Packet::CreateDataPacket(false, false, ByteArray("sample"));
  EXPECT_OK(packet.SetPacketCounter(1));
  EXPECT_EQ(packet.GetPacketCounter(), 1);
  EXPECT_THAT(packet.SetPacketCounter(Packet::kMaxPacketCounter + 1),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(packet.SetPacketCounter(-1),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(packet.SetPacketCounter(8),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PacketTest, StringifyTest) {
  Packet packet = Packet::CreateDataPacket(false, false, ByteArray("sample"));
  EXPECT_EQ(packet.ToString(),
            absl::StrFormat("Packet[header: 0b%08d + payload: %d bytes]",
                            0b00000000, 6));
}

TEST(PacketTest, CreateFirstPacketTest) {
  Packet packet = Packet::CreateDataPacket(
      /*is_first_packet=*/true, /*is_last_packet=*/false, ByteArray("sample"));
  EXPECT_FALSE(packet.IsControlPacket());
  EXPECT_TRUE(packet.IsFirstPacket());
  EXPECT_FALSE(packet.IsLastPacket());
  EXPECT_EQ(packet.GetPayload(), "sample");
}

TEST(PacketTest, CreateLastPacketTest) {
  Packet packet = Packet::CreateDataPacket(false, true, ByteArray("sample"));
  EXPECT_FALSE(packet.IsControlPacket());
  EXPECT_FALSE(packet.IsFirstPacket());
  EXPECT_TRUE(packet.IsLastPacket());
  EXPECT_EQ(packet.GetPayload(), "sample");
}

TEST(PacketTest, B12SetPacketCounterClearsPreviousCounterBits) {
  Packet packet = Packet::CreateDataPacket(false, false, ByteArray("sample"));
  ASSERT_OK(packet.SetPacketCounter(1));
  EXPECT_EQ(packet.GetPacketCounter(), 1);
  ASSERT_OK(packet.SetPacketCounter(2));
  EXPECT_EQ(packet.GetPacketCounter(), 2);
  ASSERT_OK(packet.SetPacketCounter(0));
  EXPECT_EQ(packet.GetPacketCounter(), 0);
}

TEST(PacketTest, B12FromBytesRejectsReservedDataBits) {
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x01", 1))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x02", 1))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x03", 1))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PacketTest, B12FromBytesRejectsInvalidControlCommandAndReservedBits) {
  // Command 0b11 is invalid.
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x83", 1))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  // Control bits 3..2 (0x0C) are reserved and must be zero.
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x84", 1))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x88", 1))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PacketTest, B12FromBytesRejectsInvalidControlPayloadSizes) {
  // Error control packet must have 0 payload bytes.
  EXPECT_THAT(Packet::FromBytes(ByteArray(std::string("\x82\x00", 2))),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  // ConnectionRequest max payload is 6 + 13 = 19 bytes (total 20).
  std::string oversized_request(1 + 20, '\x00');
  oversized_request[0] = static_cast<char>(0x80);
  EXPECT_THAT(Packet::FromBytes(ByteArray(oversized_request)),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
  // ConnectionConfirm max payload is 4 + 15 = 19 bytes (total 20).
  std::string oversized_confirm(1 + 20, '\x00');
  oversized_confirm[0] = static_cast<char>(0x81);
  EXPECT_THAT(Packet::FromBytes(ByteArray(oversized_confirm)),
              testing::status::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PacketTest, B12ControlPacketTypeToStringHandlesUnknownValue) {
  EXPECT_EQ(
      Packet::ControlPacketTypeToString(static_cast<Packet::ControlPacketType>(3)),
      "[Unknown]");
}

}  // namespace

}  // namespace weave
}  // namespace nearby
