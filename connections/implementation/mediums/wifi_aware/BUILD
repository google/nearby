# Copyright 2026 Google LLC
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
    name = "wifi_aware",
    textual_hdrs = ["wifi_aware_interface.h"],
    visibility = [
        "//connections/implementation:__pkg__",
        "//connections/implementation/mediums:__pkg__",
    ],
    deps = select({
        "@platforms//os:windows": [":wifi_aware_stub"],
        "//conditions:default": [":wifi_aware_internal"],
    }) + [
        # Direct deps of wifi_aware_interface.h are required by build_cleaner
        # and layering_check because it is listed in textual_hdrs.
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/strings:string_view",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform/implementation:comm",
        "//proto:connections_enums_cc_proto",
    ],
)

cc_library(
    name = "wifi_aware_interface",
    hdrs = ["wifi_aware_interface.h"],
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
        "@abseil-cpp//absl/strings:string_view",
    ],
)

cc_library(
    name = "wifi_aware_stub",
    srcs = ["wifi_aware_stub.cc"],
    hdrs = ["wifi_aware_stub.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":wifi_aware_interface",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium_types",
        "//connections/v3:v3_types",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform/implementation:comm",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/strings:string_view",
    ],
)

cc_library(
    name = "wifi_aware_internal",
    srcs = [
        "wifi_aware.cc",
        "wifi_aware_bwu_handler.cc",
        "wifi_aware_endpoint_channel.cc",
    ],
    hdrs = [
        "wifi_aware.h",
        "wifi_aware_bwu_handler.h",
        "wifi_aware_endpoint_channel.h",
    ],
    visibility = ["//visibility:private"],
    deps = [
        ":wifi_aware_interface",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:wifi_lan_service_info",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums:utils",
        "//connections/v3:v3_types",
        "//internal/flags:nearby_flags",
        "//internal/interop:device",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:types",
        "//internal/platform/implementation:comm",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/functional:bind_front",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
    ],
)

cc_test(
    name = "wifi_aware_test",
    size = "small",
    srcs = ["wifi_aware_test.cc"],
    deps = [
        ":wifi_aware_internal",
        "//connections:core_types",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:pcp_medium_types",
        "//connections/implementation:service_id_constants",
        "//connections/implementation:types",
        "//connections/implementation:wifi_lan_service_info",
        "//connections/implementation/analytics",
        "//connections/implementation/flags:connections_flags",
        "//connections/implementation/mediums:utils",
        "//connections/v3:v3_types",
        "//internal/flags:nearby_flags",
        "//internal/interop:device",
        "//internal/platform:base",
        "//internal/platform/implementation/g3",  # build_cleaner: keep
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
