# Copyright 2025 Google LLC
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
    name = "wifi_hotspot",
    textual_hdrs = ["wifi_hotspot.h"],
    visibility = [
        "//connections/implementation:__pkg__",
        "//connections/implementation/mediums:__pkg__",
    ],
    deps = [
        ":wifi_hotspot_internal",
    ],
)

cc_library(
    name = "wifi_hotspot_internal",
    srcs = [
        "wifi_hotspot.cc",
        "wifi_hotspot_bwu_handler.cc",
        "wifi_hotspot_endpoint_channel.cc",
    ],
    hdrs = [
        "wifi_hotspot.h",
        "wifi_hotspot_bwu_handler.h",
        "wifi_hotspot_endpoint_channel.h",
    ],
    visibility = ["//visibility:private"],
    deps = [
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation/proto:offline_wire_formats_cc_proto",
        "//internal/base:masker",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:types",
        "//internal/platform/flags:platform_flags",
        "//internal/platform/implementation:platform",
        "//internal/platform/implementation:wifi_utils",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/functional:bind_front",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
    ],
)

cc_test(
    name = "wifi_hotspot_test",
    size = "small",
    srcs = [
        "wifi_hotspot_test.cc",
    ],
    deps = [
        ":wifi_hotspot_internal",
        "//connections/implementation:endpoint_channel",
        "//internal/platform:base",
        "//internal/platform:cancellation_flag",
        "//internal/platform:comm",
        "//internal/platform:test_util",
        "//internal/platform:types",
        "//internal/platform/implementation:platform_impl",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "wifi_hotspot_bwu_handler_test",
    size = "small",
    srcs = [
        "wifi_hotspot_bwu_handler_test.cc",
    ],
    deps = [
        ":wifi_hotspot_internal",
        "//connections:core_types",
        "//connections/implementation:bwu_handler",
        "//connections/implementation:client_proxy",
        "//connections/implementation:endpoint_channel",
        "//connections/implementation:offline_frames",
        "//connections/implementation/mediums",
        "//internal/flags:nearby_flags",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:test_util",
        "//internal/platform:types",
        "//internal/platform/flags:platform_flags",
        "//internal/platform/implementation:platform_impl",
        "@abseil-cpp//absl/cleanup",
        "@abseil-cpp//absl/strings:string_view",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
