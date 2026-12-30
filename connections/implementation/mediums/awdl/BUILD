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
    name = "awdl",
    textual_hdrs = ["awdl_interface.h"],
    visibility = [
        "//connections/implementation:__pkg__",
        "//connections/implementation/mediums:__pkg__",
    ],
    deps = select({
        "@platforms//os:windows": [":awdl_stub"],
        "//conditions:default": [":awdl_internal"],
    }) + [
        "//connections/implementation:bwu_handler",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform/implementation:comm",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

cc_library(
    name = "awdl_interface",
    hdrs = ["awdl_interface.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform/implementation:comm",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

cc_library(
    name = "awdl_stub",
    srcs = ["awdl_stub.cc"],
    hdrs = ["awdl_stub.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":awdl_interface",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium_types",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform/implementation:comm",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/base:nullability",
    ],
)

cc_library(
    name = "awdl_internal",
    srcs = [
        "awdl.cc",
        "awdl_bwu_handler.cc",
        "awdl_endpoint_channel.cc",
    ],
    hdrs = [
        "awdl.h",
        "awdl_bwu_handler.h",
        "awdl_endpoint_channel.h",
    ],
    visibility = ["//visibility:private"],
    deps = [
        ":awdl_interface",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:service_id_constants",
        "//connections/implementation:wifi_lan_service_info",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums:utils",
        "//internal/base:masker",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:types",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:types",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/functional:bind_front",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:str_format",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@abseil-cpp//absl/types:span",
    ],
)

cc_test(
    name = "awdl_test",
    size = "small",
    srcs = [
        "awdl_test.cc",
    ],
    deps = [
        ":awdl_interface",
        "//connections:core_types",
        "//connections/implementation:client_proxy",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:types",
        "//connections/implementation:wifi_lan_service_info",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums:utils",
        "//internal/flags:nearby_flags",
        "//internal/interop:device",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/synchronization",
    ] + select({
        "@platforms//os:windows": [":awdl_stub"],
        "//conditions:default": [":awdl_internal"],
    }) + [
        "//connections/implementation:endpoint_channel",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:test_util",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:platform_impl",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "awdl_bwu_handler_test",
    size = "small",
    srcs = [
        "awdl_bwu_handler_test.cc",
    ],
    deps = select({
        "@platforms//os:windows": [":awdl_stub"],
        "//conditions:default": [":awdl_internal"],
    }) + [
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:service_id_constants",
        "//connections/implementation/mediums",
        "//connections/implementation/mediums:utils",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:mock_platform",
        "//internal/platform:test_util",
        "//internal/platform/implementation:comm",
        "//internal/platform/implementation:platform",
        "//internal/platform/implementation:platform_impl",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
