load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")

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
licenses(["notice"])

cc_library(
    name = "crypto",
    srcs = [
        "crypto.cc",
    ],
    visibility = ["//internal/platform/implementation:__subpackages__"],
    deps = [
        "@abseil-cpp//absl/types:span",
        "@boringssl//:crypto",
    ],
)

cc_library(
    name = "posix_mutex",
    srcs = [
        "posix_mutex.cc",
    ],
    hdrs = [
        "posix_mutex.h",
    ],
    visibility = [
        "//internal/platform/implementation:__subpackages__",
    ],
    deps = ["//internal/platform/implementation:types"],
)

cc_library(
    name = "executor",
    hdrs = [
        "multi_thread_executor.h",
        "single_thread_executor.h",
    ],
    visibility = [
        "//internal/platform/implementation:__subpackages__",
    ],
    deps = [
        "//internal/platform:base",
        "//internal/platform/implementation:types",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@gloop//gloop/thread",
    ],
)

cc_test(
    name = "multi_thread_executor_test",
    size = "small",
    srcs = ["multi_thread_executor_test.cc"],
    deps = [
        ":executor",
        "//internal/platform:base",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "single_thread_executor_test",
    size = "small",
    srcs = ["single_thread_executor_test.cc"],
    deps = [
        ":executor",
        "//internal/platform:base",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "file",
    srcs = ["file.cc"],
    hdrs = ["file.h"],
    visibility = ["//internal/platform/implementation:__subpackages__"],
    deps = [
        "//internal/base:file_path",
        "//internal/base:files",
        "//internal/platform:base",
        "//internal/platform/implementation:types",
        "@abseil-cpp//absl/memory",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/time",
    ],
)

cc_test(
    name = "file_test",
    srcs = ["file_test.cc"],
    deps = [
        ":file",
        "//file/util:temp_path",
        "//internal/base:file_path",
        "//internal/platform:base",
        "@abseil-cpp//absl/strings",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
