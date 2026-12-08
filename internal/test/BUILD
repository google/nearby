# Copyright 2023 Google LLC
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
    name = "test",
    srcs = [
        "fake_clock.cc",
        "test_single_thread_executor.cc",
    ],
    hdrs = [
        "fake_clock.h",
        "fake_device_info.h",
        "fake_http_client.h",
        "fake_http_client_factory.h",
        "test_single_thread_executor.h",
    ],
    visibility = ["//visibility:public"],
    deps = [
        "//internal/base:file_path",
        "//internal/base:files",
        "//internal/network:types",
        "//internal/platform:base",
        "//internal/platform:types",
        "//internal/platform/implementation:platform",
        "//internal/platform/implementation:types",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/base:nullability",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
    ],
)

cc_test(
    name = "test_test",
    size = "small",
    timeout = "short",
    srcs = [
        "fake_clock_test.cc",
        "fake_device_info_test.cc",
        "fake_http_client_test.cc",
        "test_single_thread_executor_test.cc",
    ],
    shard_count = 8,
    deps = [
        ":test",
        "//internal/base:file_path",
        "//internal/base:files",
        "//internal/network:types",
        "//internal/network:url",
        "//internal/platform/implementation:platform_impl",
        "//internal/platform/implementation:types",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
