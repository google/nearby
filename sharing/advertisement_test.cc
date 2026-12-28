// Copyright 2024 Google LLC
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

#include "sharing/advertisement.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "absl/types/span.h"
#include "sharing/advertisement_capabilities.h"
#include "sharing/common/nearby_share_enums.h"

namespace nearby {
namespace sharing {
namespace {

constexpr uint8_t kQrCodeTlvData[]{
    0x01,  // QrCode TLV type.
    0x0f,  // QrCode data length.
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
    0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,  // QR Code data.
};

constexpr absl::Span<const uint8_t> kQrCodeTlvBytes =
    absl::MakeConstSpan(kQrCodeTlvData);

struct TestParameters {
  std::vector<uint8_t> salt;
  std::vector<uint8_t> encrypted_metadata_key;
  ShareTargetType target_type;
  std::optional<std::string> target_name;
  int vendor_id;
  AdvertisementCapabilities capabilities;
};

class AdvertisementTest : public testing::TestWithParam<TestParameters> {};

TEST_P(AdvertisementTest, TestAdvertisementRoundTrip) {
  auto params = GetParam();
  auto advertisement = Advertisement::NewInstance(
      params.salt, params.encrypted_metadata_key, params.target_type,
      params.target_name, params.vendor_id, params.capabilities);
  auto bytes = advertisement->ToEndpointInfo();
  auto advertisement_from_bytes = Advertisement::FromEndpointInfo(bytes);
  EXPECT_EQ(*advertisement_from_bytes, *advertisement);
}

TEST(BadAdvertisementTest, TestTlvParsingOnAdvertisement) {
  AdvertisementCapabilities capabilities{};
  auto advertisement = Advertisement::NewInstance(
      std::vector<uint8_t>(Advertisement::kSaltSize),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize),
      ShareTargetType::kLaptop, std::nullopt, /*vendor_id=*/1, capabilities);
  auto bytes = advertisement->ToEndpointInfo();
  // Add a TLV field for QR code.
  bytes.insert(bytes.end(), kQrCodeTlvBytes.begin(), kQrCodeTlvBytes.end());
  auto advertisement_from_bytes = Advertisement::FromEndpointInfo(bytes);
  EXPECT_EQ(*advertisement_from_bytes, *advertisement);
}

TEST(AdvertisementParsingTest, PreservesVersionOne) {
  Advertisement v2_ad(
      /*version=*/1, std::vector<uint8_t>(Advertisement::kSaltSize, 0x11),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                           0x22),
      ShareTargetType::kPhone, "Pixel", /*vendor_id=*/0,
      AdvertisementCapabilities{});
  auto bytes = v2_ad.ToEndpointInfo();
  auto parsed = Advertisement::FromEndpointInfo(bytes);
  ASSERT_NE(parsed, nullptr);
  EXPECT_EQ(parsed->version(), 1);
  EXPECT_EQ(*parsed, v2_ad);
}

TEST(AdvertisementParsingTest, SalvagesTruncatedTrailingUtf8DeviceName) {
  // "Caf" + first byte of 2-byte UTF-8 'é' (0xC3 0xA9).
  std::string truncated_name = "Caf\xC3";
  auto ad = Advertisement::NewInstance(
      std::vector<uint8_t>(Advertisement::kSaltSize, 0x01),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                           0x02),
      ShareTargetType::kPhone, truncated_name, /*vendor_id=*/0,
      AdvertisementCapabilities{});
  ASSERT_NE(ad, nullptr);
  auto parsed = Advertisement::FromEndpointInfo(ad->ToEndpointInfo());
  ASSERT_NE(parsed, nullptr);
  EXPECT_EQ(parsed->device_name(), "Caf");
}

TEST(AdvertisementParsingTest, RejectsInteriorInvalidUtf8DeviceName) {
  // Invalid byte 0xFF in the interior of the name must be rejected.
  std::string invalid_name = "Ca\xFF" "fe";
  auto ad = Advertisement::NewInstance(
      std::vector<uint8_t>(Advertisement::kSaltSize, 0x01),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                           0x02),
      ShareTargetType::kPhone, invalid_name, /*vendor_id=*/0,
      AdvertisementCapabilities{});
  ASSERT_NE(ad, nullptr);
  EXPECT_EQ(Advertisement::FromEndpointInfo(ad->ToEndpointInfo()), nullptr);
}

TEST(AdvertisementParsingTest, RejectsAllTruncatedUtf8DeviceName) {
  // Entire name is an incomplete 3-byte sequence: nothing left after salvage.
  std::string only_partial = "\xE2\x82";
  auto ad = Advertisement::NewInstance(
      std::vector<uint8_t>(Advertisement::kSaltSize, 0x01),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                           0x02),
      ShareTargetType::kPhone, only_partial, /*vendor_id=*/0,
      AdvertisementCapabilities{});
  ASSERT_NE(ad, nullptr);
  EXPECT_EQ(Advertisement::FromEndpointInfo(ad->ToEndpointInfo()), nullptr);
}

TEST(AdvertisementParsingTest, RejectsSurrogateAndOverlongUtf8DeviceName) {
  // UTF-16 surrogate U+D800 (ED A0 80) and overlong '/' (C0 AF) must fail.
  for (const std::string& bad :
       {std::string("A\xED\xA0\x80"), std::string("A\xC0\xAF"),
        std::string("A\xF4\x90\x80\x80")}) {
    auto ad = Advertisement::NewInstance(
        std::vector<uint8_t>(Advertisement::kSaltSize, 0x01),
        std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                             0x02),
        ShareTargetType::kPhone, bad, /*vendor_id=*/0,
        AdvertisementCapabilities{});
    ASSERT_NE(ad, nullptr);
    EXPECT_EQ(Advertisement::FromEndpointInfo(ad->ToEndpointInfo()), nullptr);
  }
}

TEST(AdvertisementParsingTest, PreservesValidMultiByteUtf8DeviceName) {
  std::string utf8_name = "Café Pixel 😀";
  auto ad = Advertisement::NewInstance(
      std::vector<uint8_t>(Advertisement::kSaltSize, 0x01),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                           0x02),
      ShareTargetType::kPhone, utf8_name, /*vendor_id=*/0,
      AdvertisementCapabilities{});
  ASSERT_NE(ad, nullptr);
  auto parsed = Advertisement::FromEndpointInfo(ad->ToEndpointInfo());
  ASSERT_NE(parsed, nullptr);
  EXPECT_EQ(parsed->device_name(), utf8_name);
}

TEST(AdvertisementParsingTest, IgnoresZeroPaddingTlv) {
  auto ad = Advertisement::NewInstance(
      std::vector<uint8_t>(Advertisement::kSaltSize, 0x01),
      std::vector<uint8_t>(Advertisement::kMetadataEncryptionKeyHashByteSize,
                           0x02),
      ShareTargetType::kLaptop, std::nullopt, /*vendor_id=*/0,
      AdvertisementCapabilities{});
  ASSERT_NE(ad, nullptr);
  auto bytes = ad->ToEndpointInfo();
  // Append zero-padding TLV (type=0, len=0) and a single trailing zero byte.
  bytes.push_back(0x00);
  bytes.push_back(0x00);
  bytes.push_back(0x00);
  auto parsed = Advertisement::FromEndpointInfo(bytes);
  ASSERT_NE(parsed, nullptr);
  EXPECT_EQ(*parsed, *ad);
}

INSTANTIATE_TEST_SUITE_P(
    ShareTargetTypes, AdvertisementTest,
    testing::Values(
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kLaptop,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kTablet,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kCar,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kFoldable,
                       .target_name = std::nullopt,
                       .vendor_id = 0}));
INSTANTIATE_TEST_SUITE_P(
    VendorIds, AdvertisementTest,
    testing::Values(
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = std::nullopt,
                       .vendor_id = 1}));
INSTANTIATE_TEST_SUITE_P(
    TargetNames, AdvertisementTest,
    testing::Values(
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = "Test device",
                       .vendor_id = 0}));

INSTANTIATE_TEST_SUITE_P(
    SaltAndKeyCombo, AdvertisementTest,
    testing::Values(
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kLaptop,
                       .target_name = std::nullopt,
                       .vendor_id = 0},
        TestParameters{
            .salt = std::vector<uint8_t>(Advertisement::kSaltSize, 255),
            .encrypted_metadata_key = std::vector<uint8_t>(
                Advertisement::kMetadataEncryptionKeyHashByteSize, 255),
            .target_type = ShareTargetType::kLaptop,
            .target_name = std::nullopt,
            .vendor_id = 0}));
INSTANTIATE_TEST_SUITE_P(
    Capabilities, AdvertisementTest,
    testing::Values(
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = std::nullopt,
                       .vendor_id = 0,
                       .capabilities = AdvertisementCapabilities{}},
        TestParameters{.salt = std::vector<uint8_t>(Advertisement::kSaltSize),
                       .encrypted_metadata_key = std::vector<uint8_t>(
                           Advertisement::kMetadataEncryptionKeyHashByteSize),
                       .target_type = ShareTargetType::kPhone,
                       .target_name = std::nullopt,
                       .vendor_id = 0,
                       .capabilities = AdvertisementCapabilities{
                           AdvertisementCapabilities::Capability::kFileSync}}));

}  // namespace
}  // namespace sharing
}  // namespace nearby
