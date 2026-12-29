// Copyright 2020-2022 Google LLC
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

#include "connections/implementation/internal_payload_factory.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/internal_payload.h"
#include "connections/implementation/proto/offline_wire_formats.pb.h"
#include "connections/payload.h"
#include "connections/payload_type.h"
#include "internal/base/file_path.h"
#include "internal/base/files.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/file.h"
#include "internal/platform/input_stream.h"
#include "internal/platform/logging.h"
#include "internal/platform/pipe.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {
namespace connections {
namespace {

using ::location::nearby::connections::PayloadTransferFrame;
constexpr char kText[] = "data chunk";

class InternalPayloadFactoryTest : public ::testing::Test {
 protected:
  void TearDown() override {
    NearbyFlags::GetInstance().ResetOverridedValues();
  }
};

TEST_F(InternalPayloadFactoryTest, CanCreateInternalPayloadFromBytePayload) {
  ByteArray data(kText);
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(Payload{data});
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  EXPECT_EQ(internal_payload->GetType(),
            PayloadTransferFrame::PayloadHeader::BYTES);
  EXPECT_EQ(internal_payload->GetTotalSize(), ByteArray(kText).size());
  EXPECT_EQ(internal_payload->DetachNextChunk(512), ByteArray(kText));
  EXPECT_TRUE(internal_payload->DetachNextChunk(512).Empty());
}

TEST_F(InternalPayloadFactoryTest, CanCreateInternalPayloadFromStreamPayload) {
  auto [input, output] = CreatePipe();
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(Payload(std::move(input)));
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  EXPECT_EQ(internal_payload->GetType(),
            PayloadTransferFrame::PayloadHeader::STREAM);
  EXPECT_EQ(internal_payload->GetTotalSize(), kPayloadIndeterminateSize);
  ASSERT_TRUE(output->Write(kText).Ok());
  ASSERT_TRUE(output->Close().Ok());
  EXPECT_EQ(internal_payload->DetachNextChunk(512), ByteArray(kText));
}

#if defined(NEARBY_CHROMIUM)
TEST_F(InternalPayloadFactoryTest, CanCreateInternalPayloadFromFilePayload) {
  Payload::Id payload_id = Payload::GenerateId();
  InputFile inputFile(payload_id);
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(Payload{payload_id, std::move(inputFile)});
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  EXPECT_EQ(internal_payload->GetType(),
            PayloadTransferFrame::PayloadHeader::FILE);
  EXPECT_EQ(internal_payload->GetId(), payload_id);
}
#endif  // !defined(NEARBY_CHROMIUM)

TEST_F(InternalPayloadFactoryTest, CanCreateInternalPayloadFromByteMessage) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  std::int64_t payload_chunk_offset = 0;
  ByteArray data(kText);
  PayloadTransferFrame::PayloadChunk payload_chunk;
  payload_chunk.set_offset(payload_chunk_offset);
  payload_chunk.set_body(std::string(std::move(data)));
  payload_chunk.set_flags(0);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::BYTES);
  header.set_id(12345);
  header.set_total_size(512);
  *frame.mutable_payload_chunk() = std::move(payload_chunk);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  EXPECT_EQ(internal_payload->GetType(),
            PayloadTransferFrame::PayloadHeader::BYTES);
  EXPECT_EQ(internal_payload->GetTotalSize(), ByteArray(kText).size());
  EXPECT_TRUE(internal_payload->AttachNextChunk("").Ok());
  Payload payload = internal_payload->ReleasePayload();
  EXPECT_EQ(payload.AsFile(), nullptr);
  EXPECT_EQ(payload.AsStream(), nullptr);
  EXPECT_EQ(payload.AsBytes(), ByteArray(kText));
}

TEST_F(InternalPayloadFactoryTest, CanCreateInternalPayloadFromStreamMessage) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::STREAM);
  header.set_id(12345);
  header.set_total_size(0);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  EXPECT_NE(internal_payload, nullptr);
  {
    Payload payload = internal_payload->ReleasePayload();
    EXPECT_EQ(payload.AsFile(), nullptr);
    EXPECT_NE(payload.AsStream(), nullptr);
    EXPECT_EQ(payload.AsBytes(), ByteArray());
    EXPECT_EQ(payload.GetType(), PayloadType::kStream);
  }
  // Verifies that we can close InternalPayload after releasing (and destroying)
  // the payload
  internal_payload->Close();
}

TEST_F(InternalPayloadFactoryTest, CanCreateInternalPayloadFromFileMessage) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(512);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  EXPECT_NE(internal_payload, nullptr);
  Payload payload = internal_payload->ReleasePayload();
  EXPECT_NE(payload.AsFile(), nullptr);
  EXPECT_EQ(payload.AsStream(), nullptr);
  EXPECT_EQ(payload.AsBytes(), ByteArray());
  EXPECT_EQ(payload.GetType(), PayloadType::kFile);
}

TEST_F(InternalPayloadFactoryTest,
       InternalPayloadFromFileMessageWithoutIdReturnsNullptr) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_total_size(512);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  EXPECT_TRUE(result.has_error());
}

TEST_F(InternalPayloadFactoryTest,
       CanCreateInternalPayloadFromFileMessageWithFileNameNotSet) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(512);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  EXPECT_NE(internal_payload, nullptr);
  Payload payload = internal_payload->ReleasePayload();
  EXPECT_EQ(payload.GetFileName(), "12345");
}

TEST_F(InternalPayloadFactoryTest,
       CanCreateInternalPayloadFromFileMessageWithFileNameSet) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(512);
  header.set_file_name("test.file.name");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  EXPECT_NE(internal_payload, nullptr);
  Payload payload = internal_payload->ReleasePayload();
  EXPECT_EQ(payload.GetFileName(), "test.file.name");
}

TEST_F(InternalPayloadFactoryTest,
       VerifyFilePayloadFileNameParentFolderAndLastModifiedTime) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(512);
  header.set_file_name("test_file_name");
  header.set_parent_folder("test_parent_folder");
  int64_t time_millis = absl::ToUnixMillis(absl::Now());
  header.set_last_modified_timestamp_millis(time_millis);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  Payload payload = internal_payload->ReleasePayload();
  EXPECT_EQ(payload.GetFileName(), "test_file_name");
  EXPECT_EQ(payload.GetParentFolder(), "test_parent_folder");
  // Allow for a 1ms error in the timestamp. This is due to the time being
  // converted to a double for the proto and then back to a time.
  EXPECT_LE(
      std::abs(absl::ToUnixMillis(payload.GetLastModifiedTime()) - time_millis),
      1);
}

TEST_F(InternalPayloadFactoryTest,
       VerifyFilePayloadFileNameParentFolderSanitized) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(512);
  header.set_file_name("bad\\test_file_name");
  header.set_parent_folder("bad/../../test_parent_folder");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  Payload payload = internal_payload->ReleasePayload();
  EXPECT_EQ(payload.GetFileName(), "test_file_name");
  EXPECT_EQ(payload.GetParentFolder(), "bad/test_parent_folder");
}

TEST_F(InternalPayloadFactoryTest,
       VerifyOutgoingFilePayloadFileNameParentFolderAndLastModifiedTime) {
  std::string file_path =
      absl::StrCat(::testing::TempDir(), "/test_outgoing_file_name");
  {
    OutputFile out_file(file_path);
    ASSERT_TRUE(out_file.IsValid());
    ASSERT_TRUE(out_file.Write(kText).Ok());
    ASSERT_TRUE(out_file.Close().Ok());
  }
  Payload payload("test_parent_folder", "test_outgoing_file_name",
                  InputFile(file_path));
  absl::Time expected_last_modified_time = payload.GetLastModifiedTime();
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(std::move(payload));
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  EXPECT_EQ(internal_payload->GetFileName(), "test_outgoing_file_name");
  EXPECT_EQ(internal_payload->GetParentFolder(), "test_parent_folder");
  EXPECT_EQ(internal_payload->GetLastModifiedTime(),
            expected_last_modified_time);
}

TEST_F(InternalPayloadFactoryTest,
       CreateInternalPayloadFailsIfFileCannotBeCreated) {
  PayloadTransferFrame frame;
  // /dev/null is a special file, no sub directories can be created
  std::string path = "/dev/null";
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(512);
  header.set_file_name("test.file.name");
  header.set_parent_folder("Downloads2");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_TRUE(result.has_error());
}

#if defined(NEARBY_CHROMIUM)
void CreateFileWithContents(Payload::Id payload_id,
                            absl::string_view contents) {
  OutputFile file(payload_id);
  EXPECT_TRUE(file.Write(contents).Ok());
  EXPECT_TRUE(file.Close().Ok());
}

TEST_F(InternalPayloadFactoryTest,
       SkipToOffset_FilePayloadValidOffset_SkipsOffset) {
  absl::string_view contents("0123456789");
  constexpr size_t kOffset = 4;
  size_t size_after_skip = contents.size() - kOffset;
  Payload::Id payload_id = Payload::GenerateId();
  CreateFileWithContents(payload_id, contents);
  InputFile inputFile(payload_id);
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> internal_payload_result =
      CreateOutgoingInternalPayload(Payload{payload_id, std::move(inputFile)});
  ASSERT_FALSE(internal_payload_result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(internal_payload_result.value());
  EXPECT_NE(internal_payload, nullptr);

  ExceptionOr<size_t> result = internal_payload->SkipToOffset(kOffset);

  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.GetResult(), kOffset);
  EXPECT_EQ(internal_payload->GetTotalSize(), contents.size());
  ByteArray contents_after_skip =
      internal_payload->DetachNextChunk(size_after_skip);
  EXPECT_EQ(contents_after_skip, ByteArray("456789"));
}
#endif  // defined(NEARBY_CHROMIUM)

TEST_F(InternalPayloadFactoryTest,
       SkipToOffsetForBytesPayloadFailsIfOffsetIsTooLarge) {
  ByteArray data(kText);
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(Payload{data});
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);
  EXPECT_EQ(internal_payload->SkipToOffset(1024).exception(), Exception::kIo);
}

TEST_F(InternalPayloadFactoryTest,
       SkipToOffset_StreamPayloadValidOffset_SkipsOffset) {
  absl::string_view contents("0123456789");
  constexpr size_t kOffset = 6;
  auto [input, output] = CreatePipe();
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> internal_payload_result =
      CreateOutgoingInternalPayload(Payload(std::move(input)));
  ASSERT_FALSE(internal_payload_result.has_error());
  std::unique_ptr<OutgoingInternalPayload> internal_payload =
      std::move(internal_payload_result.value());
  EXPECT_NE(internal_payload, nullptr);
  output->Write(contents);

  ExceptionOr<size_t> result = internal_payload->SkipToOffset(kOffset);

  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.GetResult(), kOffset);
  EXPECT_EQ(internal_payload->GetTotalSize(), -1);
  ByteArray contents_after_skip = internal_payload->DetachNextChunk(512);
  EXPECT_EQ(contents_after_skip, ByteArray("6789"));
}

TEST_F(InternalPayloadFactoryTest, IncomingFilePayloadBehavesCorrectly) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  const int64_t total_size = 512;
  header.set_total_size(total_size);
  header.set_file_name("test_file_name");
  header.set_parent_folder("test_parent_folder");
  header.set_last_modified_timestamp_millis(1234567890);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  EXPECT_EQ(internal_payload->GetType(),
            PayloadTransferFrame::PayloadHeader::FILE);
  EXPECT_EQ(internal_payload->GetTotalSize(), total_size);

  // Attach a chunk.
  std::string chunk1 = "chunk1";
  ASSERT_TRUE(internal_payload->AttachNextChunk(chunk1).Ok());

  // Attach another chunk.
  std::string chunk2 = "chunk2";
  ASSERT_TRUE(internal_payload->AttachNextChunk(chunk2).Ok());

  // Close payload by attaching empty chunk.
  ASSERT_TRUE(internal_payload->AttachNextChunk("").Ok());

  // Verify file content.
  Payload payload = internal_payload->ReleasePayload();
  InputFile* input_file = payload.AsFile();
  ASSERT_NE(input_file, nullptr);
  std::string expected_content_str = chunk1 + chunk2;
  ByteArray expected_content(expected_content_str);
  ExceptionOr<ByteArray> file_content =
      input_file->Read(expected_content.size());
  input_file->Close();
  ASSERT_TRUE(file_content.ok());
  EXPECT_EQ(file_content.result(), expected_content);
}

TEST_F(InternalPayloadFactoryTest, IncomingStreamPayloadBehavesCorrectly) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::STREAM);
  header.set_id(12345);
  header.set_total_size(0);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  EXPECT_EQ(internal_payload->GetType(),
            PayloadTransferFrame::PayloadHeader::STREAM);
  EXPECT_EQ(internal_payload->GetTotalSize(), -1);

  // Attach a chunk.
  std::string chunk1 = "chunk1";
  ASSERT_TRUE(internal_payload->AttachNextChunk(chunk1).Ok());

  // Attach another chunk.
  std::string chunk2 = "chunk2";
  ASSERT_TRUE(internal_payload->AttachNextChunk(chunk2).Ok());

  // Close payload by attaching empty chunk.
  ASSERT_TRUE(internal_payload->AttachNextChunk("").Ok());

  Payload payload = internal_payload->ReleasePayload();
  InputStream* input_stream = payload.AsStream();
  ASSERT_NE(input_stream, nullptr);

  // Read from input stream to verify.
  std::string result_str;
  while (true) {
    ExceptionOr<ByteArray> chunk = input_stream->Read(1024);
    ASSERT_TRUE(chunk.ok());
    if (chunk.result().Empty()) break;
    result_str.append(chunk.result().data(), chunk.result().size());
  }
  ByteArray result_bytes(result_str);
  std::string expected_content_str = chunk1 + chunk2;
  ByteArray expected_content(expected_content_str);
  EXPECT_EQ(result_bytes, expected_content);
  input_stream->Close();
}

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadExceedingTotalSizeIsTruncated) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  const int64_t total_size = 10;
  header.set_total_size(total_size);
  header.set_file_name("test_file_size_exceeded");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  std::string chunk1 = "123456789012345";  // exceeds 10 bytes: truncate
  EXPECT_TRUE(internal_payload->AttachNextChunk(chunk1).Ok());
  std::string chunk2 = "";  // Empty chunk to end payload
  EXPECT_TRUE(internal_payload->AttachNextChunk(chunk2).Ok());

  // Verify file content.
  Payload payload = internal_payload->ReleasePayload();
  InputFile* input_file = payload.AsFile();
  ASSERT_NE(input_file, nullptr);
  std::string expected_content_str = "1234567890";
  ByteArray expected_content(expected_content_str);
  ExceptionOr<ByteArray> file_content =
      input_file->Read(expected_content.size());
  input_file->Close();
  ASSERT_TRUE(file_content.ok());
  EXPECT_EQ(file_content.result(), expected_content);
}

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadExceedingTotalSizeIsRejected) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      true);
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  const int64_t total_size = 10;
  header.set_total_size(total_size);
  header.set_file_name("test_file_size_exceeded");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  std::string chunk1 = "1234567890";  // 10 bytes: allowed
  EXPECT_TRUE(internal_payload->AttachNextChunk(chunk1).Ok());

  std::string chunk2 = "1";  // Exceeds 10 bytes total_size: rejected
  EXPECT_TRUE(internal_payload->AttachNextChunk(chunk2).Raised(Exception::kIo));
#if !defined(NEARBY_CHROMIUM)
  FilePath file_path = FilePath(path).append(FilePath(header.file_name()));
  EXPECT_FALSE(Files::FileExists(file_path));
#endif  // !defined(NEARBY_CHROMIUM)
}

TEST_F(InternalPayloadFactoryTest,
       CreateIncomingFilePayloadRejectsNegativeTotalSize) {
  const std::string path = ::testing::TempDir();
  for (int64_t bad_size :
       {int64_t{-1}, std::numeric_limits<int64_t>::min()}) {
    PayloadTransferFrame frame;
    frame.set_packet_type(PayloadTransferFrame::DATA);
    auto& header = *frame.mutable_payload_header();
    header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
    header.set_id(12346);
    header.set_total_size(bad_size);
    const std::string file_name =
        absl::StrCat("negative_total_size_", bad_size == -1 ? "m1" : "min");
    header.set_file_name(file_name);

    ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
        CreateIncomingInternalPayload(frame, path);
    EXPECT_TRUE(result.has_error());
#if !defined(NEARBY_CHROMIUM)
    EXPECT_FALSE(
        Files::FileExists(FilePath(path).append(FilePath(file_name))));
#endif  // !defined(NEARBY_CHROMIUM)
  }
}

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadWithZeroTotalSizeRejectsNonEmptyChunk) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      true);
  const std::string path = ::testing::TempDir();
  PayloadTransferFrame frame;
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12347);
  header.set_total_size(0);
  header.set_file_name("zero_total_size_file");

  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  EXPECT_TRUE(result.value()->AttachNextChunk("a").Raised(Exception::kIo));
#if !defined(NEARBY_CHROMIUM)
  EXPECT_FALSE(
      Files::FileExists(FilePath(path).append(FilePath(header.file_name()))));
#endif  // !defined(NEARBY_CHROMIUM)
}

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadWithLargeTotalSizeAcceptsChunk) {
  const std::string path = ::testing::TempDir();
  PayloadTransferFrame frame;
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12348);
  header.set_total_size(int64_t{5} << 30);
  header.set_file_name("large_total_size_file");

  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  EXPECT_TRUE(result.value()->AttachNextChunk("hello").Ok());
  EXPECT_TRUE(result.value()->AttachNextChunk("").Ok());
#if !defined(NEARBY_CHROMIUM)
  Files::RemoveFile(FilePath(path).append(FilePath(header.file_name())));
#endif  // !defined(NEARBY_CHROMIUM)
}

#if !defined(NEARBY_CHROMIUM)
TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadDeletesFileWhenClosedBeforeCompletion) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      true);
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(10);
  header.set_file_name("incomplete_incoming_file.txt");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  FilePath file_path = FilePath(path).append(FilePath(header.file_name()));
  EXPECT_TRUE(Files::FileExists(file_path));
  EXPECT_TRUE(internal_payload->AttachNextChunk("12345").Ok());
  EXPECT_TRUE(Files::FileExists(file_path));

  // Closing before the empty final chunk is received must delete the file.
  internal_payload->Close();
  EXPECT_FALSE(Files::FileExists(file_path));
}

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadKeepsFileWhenClosedBeforeCompletionAndFlagDisabled) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      false);
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(10);
  header.set_file_name("incomplete_incoming_file_kept.txt");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  FilePath file_path = FilePath(path).append(FilePath(header.file_name()));
  EXPECT_TRUE(Files::FileExists(file_path));
  EXPECT_TRUE(internal_payload->AttachNextChunk("12345").Ok());
  EXPECT_TRUE(Files::FileExists(file_path));

  internal_payload->Close();
  EXPECT_TRUE(Files::FileExists(file_path));
  Files::RemoveFile(file_path);
}

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadKeepsFileWhenClosedAfterCompletion) {
  PayloadTransferFrame frame;
  std::string path = ::testing::TempDir();
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(5);
  header.set_file_name("complete_incoming_file.txt");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, path);
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> internal_payload =
      std::move(result.value());
  ASSERT_NE(internal_payload, nullptr);

  FilePath file_path = FilePath(path).append(FilePath(header.file_name()));
  EXPECT_TRUE(internal_payload->AttachNextChunk("12345").Ok());
  EXPECT_TRUE(internal_payload->AttachNextChunk("").Ok());
  internal_payload->Close();
  EXPECT_TRUE(Files::FileExists(file_path));
  Files::RemoveFile(file_path);
}
#endif  // !defined(NEARBY_CHROMIUM)

class CountingInputStream : public InputStream {
 public:
  explicit CountingInputStream(int* close_count) : close_count_(close_count) {}

  ExceptionOr<ByteArray> Read(std::int64_t size) override {
    return ExceptionOr<ByteArray>{ByteArray{}};
  }

  Exception Close() override {
    ++(*close_count_);
    return {Exception::kSuccess};
  }

 private:
  int* const close_count_;
};

TEST_F(InternalPayloadFactoryTest, CloseIsIdempotentForOutgoingBytesPayload) {
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(Payload{ByteArray(kText)});
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> payload = std::move(result.value());
  payload->Close();
  payload->Close();
}

// Verifies underlying stream Close() is called once even when DetachNextChunk
// hits EOF and Close() is called multiple times.
TEST_F(InternalPayloadFactoryTest, CloseIsIdempotentForOutgoingStreamPayload) {
  int close_count = 0;
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(
          Payload(std::make_unique<CountingInputStream>(&close_count)));
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> payload = std::move(result.value());
  EXPECT_TRUE(payload->DetachNextChunk(1024).Empty());
  payload->Close();
  payload->Close();
  EXPECT_EQ(close_count, 1);
}

TEST_F(InternalPayloadFactoryTest, CloseIsIdempotentForIncomingStreamPayload) {
  PayloadTransferFrame frame;
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::STREAM);
  header.set_id(12345);
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, ::testing::TempDir());
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> payload = std::move(result.value());
  EXPECT_TRUE(payload->AttachNextChunk("").Ok());
  payload->Close();
  payload->Close();
}

TEST_F(InternalPayloadFactoryTest, CloseIsIdempotentForIncomingFilePayload) {
  PayloadTransferFrame frame;
  frame.set_packet_type(PayloadTransferFrame::DATA);
  auto& header = *frame.mutable_payload_header();
  header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
  header.set_id(12345);
  header.set_total_size(10);
  header.set_file_name("test_close_idempotent_incoming");
  ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
      CreateIncomingInternalPayload(frame, ::testing::TempDir());
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<IncomingInternalPayload> payload = std::move(result.value());
  EXPECT_TRUE(payload->AttachNextChunk("").Ok());
  payload->Close();
  payload->Close();
}

TEST_F(InternalPayloadFactoryTest, CloseIsIdempotentForOutgoingFilePayload) {
  std::string file_path =
      absl::StrCat(::testing::TempDir(), "/test_close_idempotent_outgoing");
  {
    OutputFile out_file(file_path);
    ASSERT_TRUE(out_file.IsValid());
    ASSERT_TRUE(out_file.Write(kText).Ok());
    ASSERT_TRUE(out_file.Close().Ok());
  }
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(
          Payload("", "test_close_idempotent_outgoing", InputFile(file_path)));
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> payload = std::move(result.value());
  EXPECT_EQ(payload->DetachNextChunk(1024), ByteArray(kText));
  EXPECT_TRUE(payload->DetachNextChunk(1024).Empty());
  payload->Close();
  payload->Close();
}

#if !defined(NEARBY_CHROMIUM)
constexpr absl::Duration kDefaultTimeout = absl::Seconds(5);

class IncomingFilePayloadConcurrentCloseTest
    : public InternalPayloadFactoryTest,
      public ::testing::WithParamInterface<bool> {};

TEST_P(IncomingFilePayloadConcurrentCloseTest,
       ConcurrentAttachAndCloseIsSynchronized) {
  const bool delete_incomplete_file = GetParam();
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      delete_incomplete_file);
  constexpr int kIterations = 100;
  constexpr int kChunksPerIteration = 32;
  const std::string chunk(64 * 1024, 'a');
  const std::string temp_dir = ::testing::TempDir();
  SingleThreadExecutor closer_executor;

  for (int i = 0; i < kIterations; ++i) {
    const std::string file_name =
        absl::StrCat("concurrent_close_", delete_incomplete_file ? "del_" : "",
                     i, ".bin");
    PayloadTransferFrame frame;
    frame.set_packet_type(PayloadTransferFrame::DATA);
    auto& header = *frame.mutable_payload_header();
    header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
    header.set_id(20000 + i);
    header.set_total_size(int64_t{kChunksPerIteration} * chunk.size() * 2);
    header.set_file_name(file_name);

    ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
        CreateIncomingInternalPayload(frame, temp_dir);
    ASSERT_FALSE(result.has_error());
    std::unique_ptr<IncomingInternalPayload> payload =
        std::move(result.value());
    ASSERT_NE(payload, nullptr);

    // Close released InputFile immediately so only IncomingFileInternalPayload
    // holds a file handle.
    Payload released = payload->ReleasePayload();
    if (released.AsFile() != nullptr) {
      released.AsFile()->Close();
    }

    absl::Notification closer_ready;
    absl::Notification start_close;
    absl::Notification close_done;
    CHECK(closer_executor.Execute("close-payload", [&]() {
      closer_ready.Notify();
      CHECK(start_close.WaitForNotificationWithTimeout(kDefaultTimeout));
      payload->Close();
      close_done.Notify();
    }));
    CHECK(closer_ready.WaitForNotificationWithTimeout(kDefaultTimeout));

    start_close.Notify();
    for (int k = 0; k < kChunksPerIteration; ++k) {
      if (payload->AttachNextChunk(chunk).Raised()) {
        break;
      }
    }
    CHECK(close_done.WaitForNotificationWithTimeout(kDefaultTimeout));
    // Subsequent calls after concurrent Close() must fail cleanly.
    EXPECT_TRUE(payload->AttachNextChunk(chunk).Raised(Exception::kIo));
    payload.reset();

    FilePath file_path = FilePath(temp_dir).append(FilePath(file_name));
    if (delete_incomplete_file) {
      EXPECT_FALSE(Files::FileExists(file_path));
    } else {
      EXPECT_TRUE(Files::FileExists(file_path));
      Files::RemoveFile(file_path);
    }
  }
  closer_executor.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(DeleteIncompleteFile,
                         IncomingFilePayloadConcurrentCloseTest,
                         ::testing::Bool());

TEST_F(InternalPayloadFactoryTest,
       IncomingFilePayloadConcurrentCompleteAndClose) {
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::
          kDeleteIncompleteIncomingFile,
      true);
  constexpr int kIterations = 50;
  const std::string temp_dir = ::testing::TempDir();
  SingleThreadExecutor closer_executor;

  for (int i = 0; i < kIterations; ++i) {
    const std::string file_name =
        absl::StrCat("concurrent_complete_", i, ".bin");
    PayloadTransferFrame frame;
    frame.set_packet_type(PayloadTransferFrame::DATA);
    auto& header = *frame.mutable_payload_header();
    header.set_type(PayloadTransferFrame::PayloadHeader::FILE);
    header.set_id(21000 + i);
    header.set_total_size(5);
    header.set_file_name(file_name);

    ErrorOr<std::unique_ptr<IncomingInternalPayload>> result =
        CreateIncomingInternalPayload(frame, temp_dir);
    ASSERT_FALSE(result.has_error());
    std::unique_ptr<IncomingInternalPayload> payload =
        std::move(result.value());
    ASSERT_TRUE(payload->AttachNextChunk("12345").Ok());
    Payload released = payload->ReleasePayload();
    if (released.AsFile() != nullptr) {
      released.AsFile()->Close();
    }

    absl::Notification closer_ready;
    absl::Notification start_close;
    absl::Notification close_done;
    CHECK(closer_executor.Execute("close-payload", [&]() {
      closer_ready.Notify();
      CHECK(start_close.WaitForNotificationWithTimeout(kDefaultTimeout));
      payload->Close();
      close_done.Notify();
    }));
    CHECK(closer_ready.WaitForNotificationWithTimeout(kDefaultTimeout));

    start_close.Notify();
    Exception complete_result = payload->AttachNextChunk("");
    CHECK(close_done.WaitForNotificationWithTimeout(kDefaultTimeout));
    payload.reset();

    FilePath file_path = FilePath(temp_dir).append(FilePath(file_name));
    if (complete_result.Ok()) {
      EXPECT_TRUE(Files::FileExists(file_path));
      Files::RemoveFile(file_path);
    } else {
      EXPECT_TRUE(complete_result.Raised(Exception::kIo));
      EXPECT_FALSE(Files::FileExists(file_path));
    }
  }
  closer_executor.Shutdown();
}

TEST_F(InternalPayloadFactoryTest, OutgoingFilePayloadConcurrentDetachAndClose) {
  constexpr int kIterations = 50;
  constexpr int kChunksPerIteration = 16;
  constexpr int kChunkSize = 64 * 1024;
  const std::string file_path =
      absl::StrCat(::testing::TempDir(), "/outgoing_concurrent_close.bin");
  {
    OutputFile out_file(file_path);
    ASSERT_TRUE(out_file.IsValid());
    const std::string data(kChunksPerIteration * kChunkSize, 'b');
    ASSERT_TRUE(out_file.Write(data).Ok());
    ASSERT_TRUE(out_file.Close().Ok());
  }
  SingleThreadExecutor closer_executor;
  for (int i = 0; i < kIterations; ++i) {
    ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
        CreateOutgoingInternalPayload(
            Payload("", "outgoing_concurrent_close.bin", InputFile(file_path)));
    ASSERT_FALSE(result.has_error());
    std::unique_ptr<OutgoingInternalPayload> payload =
        std::move(result.value());
    ASSERT_NE(payload, nullptr);

    absl::Notification closer_ready;
    absl::Notification start_close;
    absl::Notification close_done;
    CHECK(closer_executor.Execute("close-outgoing", [&]() {
      closer_ready.Notify();
      CHECK(start_close.WaitForNotificationWithTimeout(kDefaultTimeout));
      payload->Close();
      close_done.Notify();
    }));
    CHECK(closer_ready.WaitForNotificationWithTimeout(kDefaultTimeout));

    start_close.Notify();
    for (int k = 0; k < kChunksPerIteration; ++k) {
      if (payload->DetachNextChunk(kChunkSize).Empty()) {
        break;
      }
    }
    CHECK(close_done.WaitForNotificationWithTimeout(kDefaultTimeout));
    EXPECT_TRUE(payload->DetachNextChunk(kChunkSize).Empty());
  }
  closer_executor.Shutdown();
  Files::RemoveFile(FilePath(file_path));
}

TEST_F(InternalPayloadFactoryTest, OutgoingFilePayloadSkipAfterCloseFails) {
  const std::string file_path =
      absl::StrCat(::testing::TempDir(), "/outgoing_skip_after_close.bin");
  {
    OutputFile out_file(file_path);
    ASSERT_TRUE(out_file.IsValid());
    ASSERT_TRUE(out_file.Write("0123456789").Ok());
    ASSERT_TRUE(out_file.Close().Ok());
  }
  ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
      CreateOutgoingInternalPayload(
          Payload("", "outgoing_skip_after_close.bin", InputFile(file_path)));
  ASSERT_FALSE(result.has_error());
  std::unique_ptr<OutgoingInternalPayload> payload = std::move(result.value());
  payload->Close();
  EXPECT_EQ(payload->SkipToOffset(4).exception(), Exception::kIo);
  EXPECT_TRUE(payload->DetachNextChunk(10).Empty());
  Files::RemoveFile(FilePath(file_path));
}

TEST_F(InternalPayloadFactoryTest, OutgoingFilePayloadConcurrentSkipAndClose) {
  constexpr int kIterations = 100;
  constexpr int kSkipsPerIteration = 32;
  constexpr size_t kStepSize = 1024;
  constexpr absl::Duration kDefaultTimeout = absl::Seconds(5);
  const std::string file_path =
      absl::StrCat(::testing::TempDir(), "/outgoing_concurrent_skip_close.bin");
  {
    OutputFile out_file(file_path);
    ASSERT_TRUE(out_file.IsValid());
    const std::string data(kSkipsPerIteration * kStepSize, 'c');
    ASSERT_TRUE(out_file.Write(data).Ok());
    ASSERT_TRUE(out_file.Close().Ok());
  }
  SingleThreadExecutor closer_executor;
  for (int i = 0; i < kIterations; ++i) {
    ErrorOr<std::unique_ptr<OutgoingInternalPayload>> result =
        CreateOutgoingInternalPayload(Payload(
            "", "outgoing_concurrent_skip_close.bin", InputFile(file_path)));
    ASSERT_FALSE(result.has_error());
    std::unique_ptr<OutgoingInternalPayload> payload =
        std::move(result.value());
    ASSERT_NE(payload, nullptr);

    absl::Notification closer_ready;
    absl::Notification start_close;
    absl::Notification close_done;
    CHECK(closer_executor.Execute("close-outgoing-skip", [&]() {
      closer_ready.Notify();
      CHECK(start_close.WaitForNotificationWithTimeout(kDefaultTimeout));
      payload->Close();
      close_done.Notify();
    }));
    CHECK(closer_ready.WaitForNotificationWithTimeout(kDefaultTimeout));

    start_close.Notify();
    for (int k = 1; k <= kSkipsPerIteration; ++k) {
      if (!payload->SkipToOffset(static_cast<size_t>(k) * kStepSize).ok()) {
        break;
      }
    }
    CHECK(close_done.WaitForNotificationWithTimeout(kDefaultTimeout));
    EXPECT_EQ(payload->SkipToOffset(kStepSize).exception(), Exception::kIo);
  }
  closer_executor.Shutdown();
  Files::RemoveFile(FilePath(file_path));
}
#endif  // !defined(NEARBY_CHROMIUM)

}  // namespace
}  // namespace connections
}  // namespace nearby
