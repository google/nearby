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
    name = "mediums",
    srcs = [
        "ble.cc",
        "ble_endpoint_channel.cc",
        "ble_l2cap_endpoint_channel.cc",
        "mediums.cc",
        "wifi_lan.cc",
        "wifi_lan_bwu_handler.cc",
        "wifi_lan_endpoint_channel.cc",
    ],
    hdrs = [
        "ble.h",
        "ble_endpoint_channel.h",
        "ble_l2cap_endpoint_channel.h",
        "mediums.h",
        "wifi.h",
        "wifi_lan.h",
        "wifi_lan_bwu_handler.h",
        "wifi_lan_endpoint_channel.h",
    ],
    local_defines = select({
        "//:webrtc_enabled": [],
        "//conditions:default": ["NO_WEBRTC"],
    }),
    visibility = [
        "//connections/implementation:__subpackages__",
    ],
    deps = [
        ":bluetooth_radio",
        ":utils",
        ":webrtc",
        "//connections:core_types",
        "//connections/implementation:ble_advertisement",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation:pcp_medium",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:types",
        "//connections/implementation:wifi_lan_service_info",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums/advertisements:dct_advertisement",
        "//connections/implementation/mediums/advertisements:util",
        "//connections/implementation/mediums/awdl",
        "//connections/implementation/mediums/ble",
        "//connections/implementation/mediums/ble:ble_advertisement_header",
        "//connections/implementation/mediums/ble:ble_socket",
        "//connections/implementation/mediums/ble:bloom_filter",
        "//connections/implementation/mediums/bluetooth",
        "//connections/implementation/mediums/wifi_aware",
        "//connections/implementation/mediums/wifi_direct",
        "//connections/implementation/mediums/wifi_hotspot",
        "//connections/v3:v3_types",
        "//internal/flags:nearby_flags",
        "//internal/interop:device",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:mac_address",
        "//internal/platform:thread_timer",
        "//internal/platform:types",
        "//internal/platform:uuid",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:platform",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/algorithm:container",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:btree",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/functional:bind_front",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@abseil-cpp//absl/types:optional",
    ] + select({
        "//:webrtc_enabled": [
            "//connections/implementation/mediums/webrtc:webrtc_impl",
        ],
        "//conditions:default": [],
    }),
)

cc_library(
    name = "bluetooth_radio",
    srcs = ["bluetooth_radio.cc"],
    hdrs = ["bluetooth_radio.h"],
    visibility = [
        "//connections/implementation:__pkg__",
        "//connections/implementation/mediums/bluetooth:__pkg__",
    ],
    deps = [
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:types",
    ],
)

cc_library(
    name = "lost_entity_tracker",
    hdrs = ["lost_entity_tracker.h"],
    visibility = [
        "//connections/implementation/mediums/ble:__pkg__",
    ],
    deps = [
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/synchronization",
    ],
)

cc_library(
    name = "utils",
    srcs = ["utils.cc"],
    hdrs = ["utils.h"],
    visibility = [
        "//connections/implementation:__pkg__",
        "//connections/implementation/mediums:__subpackages__",
        "//internal/platform/implementation/windows:__pkg__",
    ],
    deps = [
        "//internal/platform:base",
        "//internal/platform:types",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:str_format",
        "@abseil-cpp//absl/strings:string_view",
    ],
)

cc_library(
    name = "webrtc",
    hdrs = ["webrtc.h"],
    visibility = ["//connections/implementation:__subpackages__"],
    deps = ["//connections/implementation:bwu_handler"],
)

cc_test(
    name = "core_internal_mediums_test",
    size = "small",
    srcs = [
        "ble_test.cc",
        "bluetooth_radio_test.cc",
        "lost_entity_tracker_test.cc",
        "utils_test.cc",
        "wifi_lan_test.cc",
        "wifi_test.cc",
    ],
    shard_count = 16,
    deps = [
        ":bluetooth_radio",
        ":lost_entity_tracker",
        ":mediums",
        ":utils",
        "//connections:core_types",
        "//connections/implementation:ble_advertisement",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:types",
        "//connections/implementation:wifi_lan_service_info",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums/ble",
        "//connections/implementation/mediums/ble:ble_socket",
        "//connections/implementation/mediums/bluetooth",
        "//connections/v3:v3_types",
        "//internal/flags:nearby_flags",
        "//internal/interop:device",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:mac_address",
        "//internal/platform:test_util",
        "//internal/platform:types",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:types",
        "//internal/platform/implementation/g3",  # build_cleaner: keep
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "bwu_handler_test",
    size = "small",
    srcs = [
        "wifi_lan_bwu_handler_test.cc",
    ],
    deps = [
        ":mediums",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:mock_platform",
        "//internal/platform:test_util",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:platform",
        "//internal/platform/implementation/g3",  # build_cleaner: keep
        "@abseil-cpp//absl/strings:string_view",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
