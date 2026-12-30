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
    name = "bluetooth",
    textual_hdrs = ["bluetooth_classic_interface.h"],
    visibility = [
        "//connections/implementation:__pkg__",
        "//connections/implementation/mediums:__pkg__",
    ],
    deps = select({
        "//:apple": [":bluetooth_classic_stub"],
        "//conditions:default": [":bluetooth_internal"],
    }) + [
        "//connections/implementation:bwu_handler",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium",
        "//connections/implementation/mediums:bluetooth_radio",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:mac_address",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

cc_library(
    name = "bluetooth_classic_interface",
    hdrs = ["bluetooth_classic_interface.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium",
        "//connections/implementation/mediums:bluetooth_radio",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:mac_address",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

cc_library(
    name = "bluetooth_classic_stub",
    srcs = ["bluetooth_classic_stub.cc"],
    hdrs = ["bluetooth_classic_stub.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":bluetooth_classic_interface",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation/mediums:bluetooth_radio",
        "//connections/v3:v3_types",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:mac_address",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/base:nullability",
    ],
)

cc_library(
    name = "bluetooth_internal",
    srcs = [
        "bluetooth_bwu_handler.cc",
        "bluetooth_classic.cc",
        "bluetooth_endpoint_channel.cc",
    ],
    hdrs = [
        "bluetooth_bwu_handler.h",
        "bluetooth_classic.h",
        "bluetooth_endpoint_channel.h",
    ],
    visibility = ["//visibility:private"],
    deps = [
        ":bluetooth_classic_interface",
        "//connections:core_types",
        "//connections/implementation:bluetooth_device_name",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation/mediums:bluetooth_radio",
        "//connections/implementation/mediums:utils",
        "//connections/v3:v3_types",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:mac_address",
        "//internal/platform:types",
        "//internal/platform:uuid",
        "//internal/platform/implementation:platform",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/functional:bind_front",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
    ],
)

cc_test(
    name = "bluetooth_test",
    size = "small",
    srcs = [
        "bluetooth_bwu_handler_test.cc",
        "bluetooth_classic_test.cc",
    ],
    deps = [
        ":bluetooth_classic_interface",
        "//connections:core_types",
        "//connections/implementation:bluetooth_device_name",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:types",
        "//connections/implementation/mediums:utils",
        "//connections/v3:v3_types",
        "//internal/interop:device",
        "//internal/platform/implementation:platform",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/synchronization",
    ] + select({
        "//:apple": [":bluetooth_classic_stub"],
        "//conditions:default": [":bluetooth_internal"],
    }) + [
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation/mediums",
        "//connections/implementation/mediums:bluetooth_radio",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:mac_address",
        "//internal/platform:test_util",
        "//internal/platform:types",
        "//internal/platform/implementation:platform_impl",
        "//internal/platform/implementation:types",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
