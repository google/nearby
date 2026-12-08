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
    name = "flag_reader",
    hdrs = [
        "default_flag_reader.h",
        "flag.h",
        "flag_reader.h",
    ],
    visibility = [
        "//:__subpackages__",
        "//location/nearby/cpp/experiments:__subpackages__",
        "//location/nearby/cpp/sharing:__subpackages__",
    ],
    deps = ["@abseil-cpp//absl/strings"],
)

cc_library(
    name = "nearby_flags",
    srcs = [
        "nearby_flags.cc",
    ],
    hdrs = [
        "nearby_flags.h",
    ],
    # Flags should not be visible to external users. Only for internal use.
    visibility = [
        "//:__subpackages__",
        "//location/nearby/cpp:__subpackages__",
        "//location/nearby/testing:__subpackages__",
    ],
    deps = [
        ":flag_reader",
        "@abseil-cpp//absl/base:core_headers",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
    ],
)

cc_test(
    name = "nearby_flags_test",
    srcs = ["nearby_flags_test.cc"],
    deps = [
        ":flag_reader",
        ":nearby_flags",
        "@abseil-cpp//absl/strings",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)
