# Copyright 2020 Google LLC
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
    name = "ble_advertisement_header",
    srcs = ["ble_advertisement_header.cc"],
    hdrs = ["ble_advertisement_header.h"],
    visibility = [
        "//connections/implementation:__subpackages__",
        "//internal/platform/implementation/windows:__pkg__",
    ],
    deps = [
        "//connections/implementation/flags:connections_flags",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:logging",
        "//internal/platform:util",
        "@abseil-cpp//absl/strings",
    ],
)

cc_library(
    name = "bloom_filter",
    srcs = ["bloom_filter.cc"],
    hdrs = ["bloom_filter.h"],
    visibility = [
        "//connections/implementation:__subpackages__",
        "//internal/platform/implementation/windows:__pkg__",
    ],
    deps = [
        "//internal/platform:base",
        "//internal/platform:logging",
        "@aappleby_smhasher//:libmurmur3",
        "@abseil-cpp//absl/numeric:int128",
        "@abseil-cpp//absl/strings",
    ],
)

cc_library(
    name = "ble_packet",
    srcs = ["ble_packet.cc"],
    hdrs = ["ble_packet.h"],
    visibility = [
        "//connections/implementation:__subpackages__",
        "//internal/platform/implementation/windows:__pkg__",
    ],
    deps = [
        "//internal/platform:base",
        "//internal/platform:logging",
        "//internal/platform:util",
        "//proto/mediums:ble_frames_cc_proto",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
    ],
)

cc_library(
    name = "ble_socket",
    srcs = ["ble_socket.cc"],
    hdrs = ["ble_socket.h"],
    visibility = ["//connections/implementation:__subpackages__"],
    deps = [
        ":ble",
        ":ble_packet",
        "//connections/implementation/flags:connections_flags",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:types",
        "//internal/platform:util",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
    ],
)

cc_test(
    name = "ble_socket_test",
    srcs = ["ble_socket_test.cc"],
    deps = [
        ":ble",
        ":ble_packet",
        ":ble_socket",
        "//connections/implementation/flags:connections_flags",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:util",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation/g3",  # buildcleaner: keep
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "ble",
    srcs = [
        "advertisement_read_result.cc",
        "ble_advertisement.cc",
        "ble_l2cap_packet.cc",
        "ble_utils.cc",
        "discovered_peripheral_tracker.cc",
        "instant_on_lost_advertisement.cc",
        "instant_on_lost_manager.cc",
    ],
    hdrs = [
        "advertisement_read_result.h",
        "ble_advertisement.h",
        "ble_l2cap_packet.h",
        "ble_utils.h",
        "discovered_peripheral_callback.h",
        "discovered_peripheral_tracker.h",
        "instant_on_lost_advertisement.h",
        "instant_on_lost_manager.h",
    ],
    copts = ["-DCORE_ADAPTER_DLL"],
    visibility = [
        "//connections/implementation:__subpackages__",
    ],
    deps = [
        ":ble_advertisement_header",
        ":ble_packet",
        ":bloom_filter",
        "//connections/implementation:ble_advertisement",
        "//connections/implementation:types",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums:lost_entity_tracker",
        "//connections/implementation/mediums:utils",
        "//connections/implementation/mediums/advertisements:dct_advertisement",
        "//connections/implementation/mediums/advertisements:util",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:thread_timer",
        "//internal/platform:types",
        "//internal/platform:util",
        "//internal/platform:uuid",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:types",
        "//proto/mediums:ble_frames_cc_proto",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:str_format",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
    ],
)

cc_test(
    name = "ble_test",
    srcs = [
        "advertisement_read_result_test.cc",
        "ble_advertisement_header_test.cc",
        "ble_advertisement_test.cc",
        "ble_l2cap_packet_test.cc",
        "ble_packet_test.cc",
        "ble_utils_test.cc",
        "bloom_filter_test.cc",
        "discovered_peripheral_tracker_test.cc",
        "instant_on_lost_advertisement_test.cc",
        "instant_on_lost_manager_test.cc",
    ],
    deps = [
        ":ble",
        ":ble_advertisement_header",
        ":ble_packet",
        ":bloom_filter",
        "//connections/implementation:types",
        "//connections/implementation/mediums:utils",
        "//connections/implementation/mediums/advertisements:dct_advertisement",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:mac_address",
        "//internal/platform:test_util",
        "//internal/platform:types",
        "//internal/platform:uuid",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation/g3",  # buildcleaner: keep
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/hash:hash_testing",
        "@abseil-cpp//absl/memory",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
