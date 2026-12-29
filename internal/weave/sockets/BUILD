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

cc_library(
    name = "sockets",
    srcs = [
        "client_socket.cc",
        "server_socket.cc",
    ],
    hdrs = [
        "client_socket.h",
        "initial_data_provider.h",
        "server_socket.h",
    ],
    visibility = [
        "//internal/platform/implementation/windows:__pkg__",
    ],
    deps = [
        "//internal/platform:logging",
        "//internal/platform:types",
        "//internal/weave",
        "@abseil-cpp//absl/random",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/strings:str_format",
    ],
)

cc_test(
    name = "sockets_test",
    srcs = [
        "client_socket_test.cc",
        "server_socket_test.cc",
    ],
    deps = [
        ":sockets",
        "//internal/platform:base",
        "//internal/platform:logging",
        "//internal/platform/implementation/g3",  # build_cleaner: keep
        "//internal/weave",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
