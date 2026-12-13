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

#include "connections/implementation/payload_manager.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/connection_options.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/fake_endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/simulation_user.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/payload.h"
#include "connections/status.h"
#include "internal/base/file_path.h"
#include "internal/base/files.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/file.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/medium_environment.h"
#include "internal/platform/pipe.h"
#include "proto/connections_enums.pb.h"

namespace nearby {
namespace connections {
namespace {
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::PayloadTransferFrame;
using ::location::nearby::proto::connections::DisconnectionReason;
using ::location::nearby::proto::connections::Medium;
using ::testing::AllOf;
using ::testing::HasSubstr;

constexpr size_t kChunkSize = 64 * 1024;
constexpr absl::string_view kServiceId = "service-id";
constexpr absl::string_view kDeviceA = "device-a";
constexpr absl::string_view kDeviceB = "device-b";
constexpr absl::string_view kMessage = "message";
constexpr absl::Duration kProgressTimeout = absl::Milliseconds(1000);
constexpr absl::Duration kDefaultTimeout = absl::Milliseconds(1000);

constexpr BooleanMediumSelector kTestCases[] = {
    BooleanMediumSelector{
        .ble = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
    },
    BooleanMediumSelector{
        .wifi_lan = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
        .ble = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
        .wifi_lan = true,
    },
    BooleanMediumSelector{
        .ble = true,
        .wifi_lan = true,
    },
    BooleanMediumSelector{
        .bluetooth = true,
        .ble = true,
        .wifi_lan = true,
    },
};

class PayloadSimulationUser : public SimulationUser {
 public:
  explicit PayloadSimulationUser(
      absl::string_view name,
      BooleanMediumSelector allowed = BooleanMediumSelector(),
      SetSafeToDisconnect set_safe_to_disconnect =
          SetSafeToDisconnect(/*safe_to_disconnect=*/true,
                              /*safe_to_disconnect_version=*/5))
      : SimulationUser(std::string(name), allowed, set_safe_to_disconnect) {}
  ~PayloadSimulationUser() override {
    LOG(INFO) << "PayloadSimulationUser: [down] name=" << info_.data();
    // SystemClock::Sleep(kDefaultTimeout);
  }

  Payload& GetPayload() { return payload_; }
  void SendPayload(Payload payload) {
    sender_payload_id_ = payload.GetId();
    pm_.SendPayload(&client_, {discovered_.endpoint_id}, std::move(payload));
  }

  void ReceivePayload(Payload payload, std::string from_payload_id) {
    PayloadTransferFrame::PayloadHeader header;
    header.set_id(payload.GetId());
    header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
    header.set_total_size(payload.AsBytes().size());
    header.set_file_name("test_file.txt");
    header.set_parent_folder("");
    PayloadTransferFrame::PayloadChunk chunk;
    chunk.set_body(payload.AsBytes().data());
    chunk.set_offset(payload.GetOffset());
    chunk.set_flags(1);

    OfflineFrame offline_frame;

    std::string bytes = parser::ForDataPayloadTransfer(header, chunk);
    offline_frame.ParseFromString(bytes);

    pm_.OnIncomingFrame(offline_frame, from_payload_id, &client_,
                        Medium::WIFI_HOTSPOT);
  }

  void SetCustomSavePath(const std::string& path) {
    pm_.SetCustomSavePath(&client_, path);
  }

  void ReceiveFileChunk(Payload::Id payload_id, absl::string_view file_name,
                        int64_t total_size, int64_t offset,
                        absl::string_view body, int32_t flags) {
    PayloadTransferFrame::PayloadHeader header;
    header.set_id(payload_id);
    header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
    header.set_total_size(total_size);
    header.set_file_name(std::string(file_name));
    header.set_parent_folder("");
    PayloadTransferFrame::PayloadChunk chunk;
    chunk.set_body(std::string(body));
    chunk.set_offset(offset);
    chunk.set_flags(flags);

    OfflineFrame offline_frame;
    std::string bytes = parser::ForDataPayloadTransfer(header, chunk);
    offline_frame.ParseFromString(bytes);

    pm_.OnIncomingFrame(offline_frame, discovered_.endpoint_id, &client_,
                        Medium::WIFI_LAN);
  }

  Status CancelPayload() {
    if (sender_payload_id_) {
      return pm_.CancelPayload(&client_, sender_payload_id_);
    } else {
      return pm_.CancelPayload(&client_, payload_.GetId());
    }
  }

  bool IsConnected() const {
    return client_.IsConnectedToEndpoint(discovered_.endpoint_id);
  }

  void DisconnectEndpoint(
      DisconnectionReason reason = DisconnectionReason::REMOTE_DISCONNECTION) {
    auto barrier = std::make_shared<absl::Notification>();
    pm_.OnEndpointDisconnect(&client_, std::string(kServiceId),
                             discovered_.endpoint_id, barrier, reason);
    EXPECT_TRUE(barrier->WaitForNotificationWithTimeout(kDefaultTimeout));
  }

 protected:
  Payload::Id sender_payload_id_ = 0;
};

class PayloadManagerTest
    : public ::testing::TestWithParam<BooleanMediumSelector> {
 protected:
  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
  }

  bool SetupConnection(PayloadSimulationUser& user_a,
                       PayloadSimulationUser& user_b) {
    user_a.StartAdvertising(std::string(kServiceId), &connection_latch_a_);
    user_b.StartDiscovery(std::string(kServiceId), &discovery_latch_);
    EXPECT_TRUE(
        discovery_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
    EXPECT_EQ(user_b.GetDiscovered().service_id, kServiceId);
    EXPECT_EQ(user_b.GetDiscovered().endpoint_info, user_a.GetInfo());
    EXPECT_FALSE(user_b.GetDiscovered().endpoint_id.empty());
    LOG(INFO) << "EP-B: [discovered] " << user_b.GetDiscovered().endpoint_id;
    user_b.RequestConnection(&connection_latch_b_);
    EXPECT_TRUE(
        connection_latch_a_.WaitForNotificationWithTimeout(kDefaultTimeout));
    EXPECT_TRUE(
        connection_latch_b_.WaitForNotificationWithTimeout(kDefaultTimeout));
    EXPECT_FALSE(user_a.GetDiscovered().endpoint_id.empty());
    LOG(INFO) << "EP-A: [discovered] " << user_a.GetDiscovered().endpoint_id;
    LOG(INFO) << "Both users discovered their peers.";
    user_a.AcceptConnection(&accept_latch_a_);
    user_b.AcceptConnection(&accept_latch_b_);
    EXPECT_TRUE(
        accept_latch_a_.WaitForNotificationWithTimeout(kDefaultTimeout));
    EXPECT_TRUE(
        accept_latch_b_.WaitForNotificationWithTimeout(kDefaultTimeout));
    LOG(INFO) << "Both users reached connected state.";
    return user_a.IsConnected() && user_b.IsConnected();
  }

  absl::Notification discovery_latch_;
  absl::Notification connection_latch_a_;
  absl::Notification connection_latch_b_;
  absl::Notification accept_latch_a_;
  absl::Notification accept_latch_b_;
  absl::Notification payload_latch_;
  MediumEnvironment& env_{MediumEnvironment::Instance()};
};

TEST_P(PayloadManagerTest, CanCreateOne) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  env_.Stop();
}

TEST_P(PayloadManagerTest, CanCreateMultiple) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  env_.Stop();
}

TEST_P(PayloadManagerTest, CanSendBytePayload) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  user_a.ExpectPayload(payload_latch_);
  user_b.SendPayload(Payload(ByteArray{std::string(kMessage)}));
  EXPECT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  EXPECT_EQ(user_a.GetPayload().AsBytes(), ByteArray(std::string(kMessage)));
  LOG(INFO) << "Test completed.";

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, CanSendFilePayload) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  std::string src_file_path =
      absl::StrCat(::testing::TempDir(), "/test_send_file_src.txt");
  {
    OutputFile out_file(src_file_path);
    ASSERT_TRUE(out_file.IsValid());
    ASSERT_TRUE(out_file.Write(kMessage).Ok());
    ASSERT_TRUE(out_file.Close().Ok());
  }

  user_a.GetClient().OverrideSavePath(user_a.GetDiscovered().endpoint_id,
                                      ::testing::TempDir());
  user_a.ExpectPayload(payload_latch_);
  user_b.SendPayload(Payload("parent_folder", "test_send_file_dst.txt",
                             InputFile(src_file_path)));
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.status == PayloadProgressInfo::Status::kSuccess;
      },
      kProgressTimeout));
  ASSERT_NE(user_a.GetPayload().AsFile(), nullptr);
  EXPECT_EQ(user_a.GetPayload().GetFileName(), "test_send_file_dst.txt");
  EXPECT_EQ(user_a.GetPayload().GetParentFolder(), "parent_folder");
  user_a.GetPayload().AsFile()->Close();

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, PayloadId0IsError) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  user_a.ExpectPayload(payload_latch_);
  user_b.SendPayload(Payload(0, ByteArray{std::string(kMessage)}));
  EXPECT_FALSE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, CanSendStreamPayload) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  auto [input, tx] = CreatePipe();
  user_a.ExpectPayload(payload_latch_);
  // The first write to the output stream will send the first PAYLOAD_TRANSFER
  // packet with payload info and message data.
  tx->Write(kMessage);

  user_b.SendPayload(Payload(std::move(input)));
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  ASSERT_NE(user_a.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_a.GetPayload().AsStream();
  LOG(INFO) << "Stream extracted.";

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= kMessage.size();
      },
      kProgressTimeout));
  ByteArray result = rx.Read(kChunkSize).result();
  EXPECT_EQ(result.AsStringView(), kMessage);
  LOG(INFO) << "Packet 1 handled.";

  tx->Write(kMessage);
  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= 2 * kMessage.size();
      },
      kProgressTimeout));
  ByteArray result2 = rx.Read(kChunkSize).result();
  EXPECT_EQ(result2.AsStringView(), kMessage);
  LOG(INFO) << "Packet 2 handled.";

  rx.Close();
  tx->Close();
  LOG(INFO) << "Test completed.";
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, CanCancelPayloadOnReceiverSide) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  auto [input, tx] = CreatePipe();
  user_a.ExpectPayload(payload_latch_);
  tx->Write(kMessage);

  user_b.SendPayload(Payload(std::move(input)));
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  ASSERT_NE(user_a.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_a.GetPayload().AsStream();
  LOG(INFO) << "Stream extracted.";

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= kMessage.size();
      },
      kProgressTimeout));
  ByteArray result = rx.Read(kChunkSize).result();
  EXPECT_EQ(result.AsStringView(), kMessage);
  LOG(INFO) << "Packet 1 handled.";

  EXPECT_EQ(user_a.CancelPayload(), Status{Status::kSuccess});
  LOG(INFO) << "Stream canceled on receiver side.";

  // Sender will only handle cancel event if it is sending.
  // Once cancel is handled, write will fail.
  int count = 0;
  while (true) {
    if (!tx->Write(kMessage).Ok()) break;
    SystemClock::Sleep(kDefaultTimeout);
    count++;
  }
  ASSERT_LE(count, 10);

  EXPECT_TRUE(user_a.WaitForProgress(
      [status = PayloadProgressInfo::Status::kCanceled](
          const PayloadProgressInfo& info) { return info.status == status; },
      kProgressTimeout));
  LOG(INFO) << "Stream cancelation received.";

  tx->Close();
  rx.Close();

  LOG(INFO) << "Test completed.";
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, CanCancelPayloadOnSenderSide) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  auto [input, tx] = CreatePipe();
  user_a.ExpectPayload(payload_latch_);
  tx->Write(kMessage);

  user_b.SendPayload(Payload(std::move(input)));
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  ASSERT_NE(user_a.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_a.GetPayload().AsStream();
  LOG(INFO) << "Stream extracted.";

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= kMessage.size();
      },
      kProgressTimeout));
  ByteArray result = rx.Read(kChunkSize).result();
  EXPECT_EQ(result.AsStringView(), kMessage);
  LOG(INFO) << "Packet 1 handled.";

  EXPECT_EQ(user_b.CancelPayload(), Status{Status::kSuccess});
  LOG(INFO) << "Stream canceled on sender side.";

  // Sender will only handle cancel event if it is sending.
  // Once cancel is handled, write will fail.
  int count = 0;
  while (true) {
    if (!tx->Write(kMessage).Ok()) break;
    SystemClock::Sleep(kDefaultTimeout);
    count++;
  }
  ASSERT_LE(count, 10);

  EXPECT_TRUE(user_a.WaitForProgress(
      [status = PayloadProgressInfo::Status::kCanceled](
          const PayloadProgressInfo& info) { return info.status == status; },
      kProgressTimeout));
  LOG(INFO) << "Stream cancelation received.";

  tx->Close();
  rx.Close();

  LOG(INFO) << "Test completed.";
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, SendPayloadWithSkip_StreamPayload) {
  constexpr size_t kOffset = 3;
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));
  auto [input, tx] = CreatePipe();
  user_a.ExpectPayload(payload_latch_);
  // The first write to the output stream will send the first PAYLOAD_TRANSFER
  // packet with payload info and message data.
  tx->Write(kMessage);

  Payload payload(std::move(input));
  payload.SetOffset(kOffset);
  user_b.SendPayload(std::move(payload));
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  ASSERT_NE(user_a.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_a.GetPayload().AsStream();
  LOG(INFO) << "Stream extracted.";

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= kMessage.size() - kOffset;
      },
      kProgressTimeout));
  ByteArray result = rx.Read(kChunkSize).result();
  EXPECT_EQ(result, ByteArray("sage"));
  LOG(INFO) << "Packet 1 handled.";

  tx->Write(kMessage);
  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= 2 * kMessage.size() - kOffset;
      },
      kProgressTimeout));
  ByteArray result2 = rx.Read(kChunkSize).result();
  EXPECT_EQ(result2.AsStringView(), kMessage);
  LOG(INFO) << "Packet 2 handled.";

  rx.Close();
  tx->Close();
  LOG(INFO) << "Test completed.";
  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest,
       SendStreamPayload_SendsPayloadReceivedAck_WhenEnabled) {
  env_.Start();
  PayloadSimulationUser user_a(
      kDeviceA, GetParam(),
      SetSafeToDisconnect(/*safe_to_disconnect=*/true,
                          /*safe_to_disconnect_version=*/6));
  PayloadSimulationUser user_b(
      kDeviceB, GetParam(),
      SetSafeToDisconnect(/*safe_to_disconnect=*/true,
                          /*safe_to_disconnect_version=*/6));
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  auto [input, tx] = CreatePipe();
  user_a.ExpectPayload(payload_latch_);
  tx->Write(kMessage);

  user_b.SendPayload(Payload(std::move(input)));
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));
  ASSERT_NE(user_a.GetPayload().AsStream(), nullptr);
  InputStream& rx = *user_a.GetPayload().AsStream();

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.bytes_transferred >= kMessage.size();
      },
      kProgressTimeout));
  ByteArray result = rx.Read(kChunkSize).result();
  EXPECT_EQ(result.AsStringView(), kMessage);

  // Close the write end of the pipe, which sends the last chunk.
  // With payload_received_ack enabled, this triggers SendPayloadReceivedAck
  // and concurrent destruction of PendingPayload on the receiver side.
  rx.Close();
  tx->Close();

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.status == PayloadProgressInfo::Status::kSuccess;
      },
      kProgressTimeout));

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, OfflineFrame_BeforeConnected_ShouldDrop) {
  env_.Start();
  PayloadSimulationUser user(kDeviceB, GetParam());
  auto [input, tx] = CreatePipe();
  tx->Write(kMessage);
  Payload payload(std::move(input));
  user.ReceivePayload(std::move(payload), "1234");
  ASSERT_EQ(user.GetPayload().AsStream(), nullptr);
  user.Stop();
  env_.Stop();
}

#if !defined(NEARBY_CHROMIUM)
TEST_P(PayloadManagerTest, CancelIncompleteIncomingFilePayloadDeletesFile) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      true);
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  std::string temp_dir = ::testing::TempDir();
  user_a.SetCustomSavePath(temp_dir);
  user_a.ExpectPayload(payload_latch_);

  constexpr Payload::Id kPayloadId = 98765;
  constexpr absl::string_view kFileName = "incomplete_canceled_file.txt";
  user_a.ReceiveFileChunk(kPayloadId, kFileName, kMessage.size() * 2,
                          /*offset=*/0, kMessage, /*flags=*/0);

  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));

  FilePath file_path = FilePath(temp_dir).append(FilePath(kFileName));
  EXPECT_TRUE(Files::FileExists(file_path));

  EXPECT_EQ(user_a.CancelPayload(), Status{Status::kSuccess});
  EXPECT_FALSE(Files::FileExists(file_path));

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

TEST_P(PayloadManagerTest, DuplicateIncomingPayloadIdFailsPayload) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      true);
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  std::string temp_dir = ::testing::TempDir();
  user_a.SetCustomSavePath(temp_dir);
  user_a.ExpectPayload(payload_latch_);

  constexpr Payload::Id kPayloadId = 98766;
  constexpr absl::string_view kFileName1 = "dup_id_file_1.txt";
  constexpr absl::string_view kFileName2 = "dup_id_file_2.txt";
  user_a.ReceiveFileChunk(kPayloadId, kFileName1, kMessage.size() * 2,
                          /*offset=*/0, kMessage, /*flags=*/0);
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));

  FilePath file_path1 = FilePath(temp_dir).append(FilePath(kFileName1));
  FilePath file_path2 = FilePath(temp_dir).append(FilePath(kFileName2));
  EXPECT_TRUE(Files::FileExists(file_path1));

  // Receiving another initial chunk with the same payload ID must be treated as
  // a payload error, failing the payload and deleting the incomplete file
  // without disconnecting the endpoint.
  user_a.ReceiveFileChunk(kPayloadId, kFileName2, kMessage.size() * 2,
                          /*offset=*/0, kMessage, /*flags=*/0);

  EXPECT_TRUE(user_a.WaitForProgress(
      [](const PayloadProgressInfo& info) {
        return info.status == PayloadProgressInfo::Status::kFailure;
      },
      kProgressTimeout));
  EXPECT_TRUE(user_a.IsConnected());
  EXPECT_FALSE(Files::FileExists(file_path1));
  EXPECT_FALSE(Files::FileExists(file_path2));

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}
#endif  // !defined(NEARBY_CHROMIUM)

TEST_P(PayloadManagerTest,
       EndpointDisconnectDuringIncomingPayloadFailsAtLastChunkOffset) {
  env_.Start();
  PayloadSimulationUser user_a(kDeviceA, GetParam());
  PayloadSimulationUser user_b(kDeviceB, GetParam());
  ASSERT_TRUE(SetupConnection(user_a, user_b));

  std::string temp_dir = ::testing::TempDir();
  user_a.SetCustomSavePath(temp_dir);
  user_a.ExpectPayload(payload_latch_);

  constexpr Payload::Id kPayloadId = 98767;
  constexpr absl::string_view kFileName = "disconnect_mid_transfer.txt";
  const int64_t kTotalSize = kMessage.size() * 3;

  user_a.ReceiveFileChunk(kPayloadId, kFileName, kTotalSize,
                          /*offset=*/0, kMessage, /*flags=*/0);
  ASSERT_TRUE(payload_latch_.WaitForNotificationWithTimeout(kDefaultTimeout));

  const int64_t kSecondChunkOffset = kMessage.size();
  user_a.ReceiveFileChunk(kPayloadId, kFileName, kTotalSize,
                          /*offset=*/kSecondChunkOffset, kMessage, /*flags=*/0);

  user_a.DisconnectEndpoint();

  EXPECT_TRUE(user_a.WaitForProgress(
      [&](const PayloadProgressInfo& info) {
        return info.status == PayloadProgressInfo::Status::kFailure &&
               info.bytes_transferred == kSecondChunkOffset;
      },
      kProgressTimeout));

  user_a.Stop();
  user_b.Stop();
  env_.Stop();
}

PayloadTransferFrame::PayloadHeader MakePayloadHeader(
    Payload::Id id, PayloadTransferFrame::PayloadHeader::PayloadType type) {
  PayloadTransferFrame::PayloadHeader header;
  header.set_id(id);
  header.set_type(type);
  return header;
}

TEST(PayloadManagerTransferSummaryTest, FormatsIncomingSummary) {
  EXPECT_EQ(
      PayloadManager::FormatTransferSummary(
          /*is_incoming=*/true, "ABCD",
          MakePayloadHeader(1234, PayloadTransferFrame::PayloadHeader::FILE),
          /*total_bytes=*/10 * 1024, /*start_offset=*/0, absl::Seconds(1),
          Medium::WIFI_LAN),
      "Received FILE payload: payload_id=1234, endpoint_id=ABCD, "
      "medium=WIFI_LAN, size=10240 bytes, duration=1000 ms, "
      "throughput=10 KB/s");
}

TEST(PayloadManagerTransferSummaryTest, FormatsOutgoingSummaryInMbps) {
  EXPECT_EQ(
      PayloadManager::FormatTransferSummary(
          /*is_incoming=*/false, "ABCD",
          MakePayloadHeader(1234, PayloadTransferFrame::PayloadHeader::BYTES),
          /*total_bytes=*/3 * 1024 * 1024 / 2, /*start_offset=*/0,
          absl::Seconds(1), Medium::BLUETOOTH),
      "Sent BYTES payload: payload_id=1234, endpoint_id=ABCD, "
      "medium=BLUETOOTH, size=1572864 bytes, duration=1000 ms, "
      "throughput=1.5 MB/s");
}

TEST(PayloadManagerTransferSummaryTest, ExcludesStartOffsetFromThroughput) {
  // Only the 10 KiB transferred after the start offset count towards the
  // throughput, but the full payload size is still reported.
  EXPECT_THAT(
      PayloadManager::FormatTransferSummary(
          /*is_incoming=*/false, "ABCD",
          MakePayloadHeader(1234, PayloadTransferFrame::PayloadHeader::FILE),
          /*total_bytes=*/30 * 1024, /*start_offset=*/20 * 1024,
          absl::Seconds(1), Medium::WIFI_LAN),
      AllOf(HasSubstr("size=30720 bytes"), HasSubstr("throughput=10 KB/s")));
}

TEST(PayloadManagerTransferSummaryTest,
     ThroughputIsNotAvailableWhenNoBytesTransferredAfterStart) {
  // E.g. a single-chunk incoming payload, whose only data chunk had already
  // been received when the transfer start was marked.
  EXPECT_THAT(
      PayloadManager::FormatTransferSummary(
          /*is_incoming=*/true, "ABCD",
          MakePayloadHeader(1234, PayloadTransferFrame::PayloadHeader::BYTES),
          /*total_bytes=*/100, /*start_offset=*/100, absl::Milliseconds(200),
          Medium::WIFI_LAN),
      AllOf(HasSubstr("size=100 bytes"), HasSubstr("duration=200 ms"),
            HasSubstr("throughput=N/A")));
}

TEST(PayloadManagerTransferSummaryTest,
     ThroughputIsNotAvailableWhenDurationIsZero) {
  EXPECT_THAT(
      PayloadManager::FormatTransferSummary(
          /*is_incoming=*/false, "ABCD",
          MakePayloadHeader(1234, PayloadTransferFrame::PayloadHeader::BYTES),
          /*total_bytes=*/100, /*start_offset=*/0, absl::ZeroDuration(),
          Medium::WIFI_LAN),
      AllOf(HasSubstr("duration=0 ms"), HasSubstr("throughput=N/A")));
}

TEST(PayloadManagerUnitTest,
     CancelPayloadsForClientCancelsOnlyTargetClientAndDrainsStatusUpdates) {
  auto [input_a, tx_a] = CreatePipe();
  auto [input_b, tx_b] = CreatePipe();
  ASSERT_TRUE(tx_a->Write("hello-a").Ok());
  ASSERT_TRUE(tx_b->Write("hello-b").Ok());
  Payload payload_a(std::move(input_a));
  Payload payload_b(std::move(input_b));
  const Payload::Id payload_a_id = payload_a.GetId();
  const Payload::Id payload_b_id = payload_b.GetId();

  auto stream_a_started = std::make_shared<absl::Notification>();
  auto stream_a_canceled = std::make_shared<absl::Notification>();
  auto client_a = std::make_unique<ClientProxy>();
  auto client_b = std::make_unique<ClientProxy>();
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  PayloadManager pm(em);

  auto connect_client = [&](ClientProxy* client, const std::string& endpoint_id,
                            PayloadListener payload_listener) {
    ConnectionResponseInfo info{
        .remote_endpoint_info = ByteArray{"remote"},
        .authentication_token = "auth",
        .raw_authentication_token = ByteArray{"auth"},
        .is_incoming_connection = false,
    };
    client->OnConnectionInitiated(endpoint_id, info, ConnectionOptions{},
                                  ConnectionListener{}, "token");
    client->LocalEndpointAcceptedConnection(endpoint_id,
                                            std::move(payload_listener));
    client->RemoteEndpointAcceptedConnection(endpoint_id);
    client->OnConnectionAccepted(endpoint_id);
    auto channel = std::make_shared<FakeEndpointChannel>(
        Medium::WIFI_LAN, std::string(kServiceId));
    ecm.RegisterChannelForEndpoint(client, endpoint_id, std::move(channel));
  };

  connect_client(
      client_a.get(), "EP_A",
      PayloadListener{
          .payload_progress_cb =
              [payload_a_id, stream_a_started, stream_a_canceled](
                  absl::string_view, const PayloadProgressInfo& update) {
                if (update.payload_id != payload_a_id) {
                  return;
                }
                if (update.status == PayloadProgressInfo::Status::kInProgress &&
                    !stream_a_started->HasBeenNotified()) {
                  stream_a_started->Notify();
                } else if (update.status ==
                               PayloadProgressInfo::Status::kCanceled &&
                           !stream_a_canceled->HasBeenNotified()) {
                  stream_a_canceled->Notify();
                }
              },
      });
  connect_client(client_b.get(), "EP_B", PayloadListener{});

  pm.SendPayload(client_a.get(), {"EP_A"}, std::move(payload_a));
  ASSERT_TRUE(stream_a_started->WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Queue client_b's stream behind client_a's blocked stream.
  pm.SendPayload(client_b.get(), {"EP_B"}, std::move(payload_b));

  // Cancel only client_a: client_a's stream unblocks and status updates drain
  // so client_a can be destroyed without UAF, while client_b remains tracked.
  pm.CancelPayloadsForClient(client_a.get());
  EXPECT_TRUE(stream_a_canceled->HasBeenNotified());
  ecm.UnregisterChannelForEndpoint(
      "EP_A", DisconnectionReason::LOCAL_DISCONNECTION,
      analytics::SafeDisconnectionResult::kSafeDisconnection);
  client_a.reset();

  EXPECT_EQ(pm.CancelPayload(client_b.get(), payload_b_id),
            Status{Status::kSuccess});
  pm.CancelPayloadsForClient(client_b.get());
  ecm.UnregisterChannelForEndpoint(
      "EP_B", DisconnectionReason::LOCAL_DISCONNECTION,
      analytics::SafeDisconnectionResult::kSafeDisconnection);
  tx_a->Close();
  tx_b->Close();
}

TEST(PayloadManagerUnitTest,
     CancelPayloadsForClientAndOnEndpointDisconnectDoNotHangWhenExecutorStopped) {
  ClientProxy client;
  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  PayloadManager pm(em);

  pm.ShutdownStatusUpdateExecutorForTesting();
  pm.CancelPayloadsForClient(&client);

  auto barrier = std::make_shared<absl::Notification>();
  pm.OnEndpointDisconnect(&client, std::string(kServiceId), "EP_A", barrier,
                          DisconnectionReason::LOCAL_DISCONNECTION);
  EXPECT_TRUE(barrier->HasBeenNotified());
}

INSTANTIATE_TEST_SUITE_P(ParametrisedPayloadManagerTest, PayloadManagerTest,
                         ::testing::ValuesIn(kTestCases));

}  // namespace
}  // namespace connections
}  // namespace nearby
