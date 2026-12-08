# Copyright 2024 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")

licenses(["notice"])

cc_library(
    name = "certificates",
    srcs = [
        "common.cc",
        "nearby_share_certificate_manager.cc",
        "nearby_share_certificate_manager_impl.cc",
        "nearby_share_certificate_storage.cc",
        "nearby_share_certificate_storage_impl.cc",
        "nearby_share_decrypted_public_certificate.cc",
        "nearby_share_encrypted_metadata_key.cc",
        "nearby_share_private_certificate.cc",
    ],
    hdrs = [
        "common.h",
        "constants.h",
        "nearby_share_certificate_manager.h",
        "nearby_share_certificate_manager_impl.h",
        "nearby_share_certificate_storage.h",
        "nearby_share_certificate_storage_impl.h",
        "nearby_share_decrypted_public_certificate.h",
        "nearby_share_encrypted_metadata_key.h",
        "nearby_share_private_certificate.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        "//google/nearby/identity/v1:resources_cc_proto",
        "//google/nearby/identity/v1:rpcs_cc_proto",
        "//google/protobuf:timestamp_cc_proto",
        "//internal/base",
        "//internal/base:file_path",
        "//internal/crypto_cros",
        "//internal/flags:nearby_flags",
        "//internal/platform:mac_address",
        "//internal/platform:types",
        "//location/nearby/sharing/lib/account:account_manager",
        "//location/nearby/sharing/lib/rpc:sharing_rpc_client",
        "//location/nearby/sharing/lib/sync:sync_manager",
        "//sharing/flags/generated:generated_flags",
        "//sharing/internal/api:platform",
        "//sharing/internal/base",
        "//sharing/internal/public:logging",
        "//sharing/internal/public:pref_names",
        "//sharing/internal/public:types",
        "//sharing/local_device_data",
        "//sharing/proto:enums_cc_proto",
        "//sharing/proto:share_cc_proto",
        "//sharing/scheduling",
        "//util/hash:highway_fingerprint",
        "@abseil-cpp//absl/algorithm",
        "@abseil-cpp//absl/algorithm:container",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:btree",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/memory",
        "@abseil-cpp//absl/random",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@abseil-cpp//absl/types:span",
        "@gloop//gloop/util/time:protoutil",
    ],
)

cc_library(
    name = "test_support",
    testonly = True,
    srcs = [
        "fake_nearby_share_certificate_manager.cc",
        "fake_nearby_share_certificate_storage.cc",
        "test_util.cc",
    ],
    hdrs = [
        "fake_nearby_share_certificate_manager.h",
        "fake_nearby_share_certificate_storage.h",
        "test_util.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":certificates",
        "//internal/base:bluetooth_address",
        "//internal/base:file_path",
        "//internal/crypto_cros",
        "//location/nearby/sharing/lib/rpc:sharing_rpc_client",
        "//sharing/common:enum",
        "//sharing/internal/api:platform",
        "//sharing/internal/public:types",
        "//sharing/local_device_data",
        "//sharing/proto:enums_cc_proto",
        "//sharing/proto:share_cc_proto",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@abseil-cpp//absl/types:span",
    ],
)

cc_test(
    name = "certificates_test",
    srcs = [
        "common_test.cc",
        "nearby_share_certificate_manager_impl_test.cc",
        "nearby_share_certificate_storage_impl_test.cc",
        "nearby_share_decrypted_public_certificate_test.cc",
        "nearby_share_private_certificate_test.cc",
    ],
    deps = [
        ":certificates",
        ":test_support",
        "//google/nearby/identity/v1:resources_cc_proto",
        "//google/nearby/identity/v1:rpcs_cc_proto",
        "//internal/flags:nearby_flags",
        "//internal/platform:mac_address",
        "//internal/platform/implementation:platform_impl",
        "//internal/test",
        "//location/nearby/sharing/lib/account:account_manager",
        "//location/nearby/sharing/lib/account:fake_account_manager",
        "//location/nearby/sharing/lib/rpc:fake_nearby_share_client",
        "//location/nearby/sharing/lib/sync:sync_binding_prefs_cc_proto",
        "//location/nearby/sharing/lib/sync:sync_manager",
        "//sharing/common:enum",
        "//sharing/flags/generated:generated_flags",
        "//sharing/internal/api:mock_sharing_platform",
        "//sharing/internal/api:platform",
        "//sharing/internal/public:pref_names",
        "//sharing/internal/test:nearby_test",
        "//sharing/local_device_data:test_support",
        "//sharing/proto:enums_cc_proto",
        "//sharing/proto:share_cc_proto",
        "//sharing/scheduling",
        "//sharing/scheduling:test_support",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/time",
        "@abseil-cpp//absl/types:span",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@gloop//gloop/util/time:protoutil",
        "@googletest//:gtest_main",
    ],
)
