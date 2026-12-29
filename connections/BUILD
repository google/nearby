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

package_group(
    name = "partners",
    # keep sorted
    packages = [
        # Add partner to use Nearby Connections
    ],
)

cc_library(
    name = "core",
    srcs = [
        "core.cc",
    ],
    hdrs = [
        "core.h",
    ],
    copts = ["-DCORE_ADAPTER_DLL"],
    visibility = [
        ":partners",
        "//ambient/nearby/testing/connection/mdc/ios/snippet:__pkg__",
        "//chrome/chromeos/assistant/data_migration/lib:__pkg__",
        "//connections:__subpackages__",
        "//location/nearby/testing:__subpackages__",
        "//sharing:__subpackages__",
    ],
    deps = [
        ":core_types",
        "//connections/implementation:client_proxy",
        "//connections/implementation:internal",
        "//connections/implementation:service_id_constants",
        "//connections/implementation/analytics",
        "//connections/v3:v3_types",
        "//internal/interop:device",
        "//internal/platform:base",
        "//internal/platform:logging",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@abseil-cpp//absl/types:span",
    ],
)

cc_library(
    name = "core_types",
    srcs = [
        "advertising_options.cc",
        "connection_options.cc",
        "discovery_options.cc",
        "payload.cc",
        "status.cc",
        "strategy.cc",
    ],
    hdrs = [
        "advertising_options.h",
        "connection_options.h",
        "discovery_options.h",
        "listeners.h",
        "medium_selector.h",
        "options_base.h",
        "out_of_band_connection_metadata.h",
        "params.h",
        "payload.h",
        "payload_type.h",
        "power_level.h",
        "status.h",
        "strategy.h",
    ],
    copts = ["-DCORE_ADAPTER_DLL"],
    visibility = [
        ":partners",
        "//ambient/nearby/testing/connection/mdc/ios/snippet:__pkg__",
        "//chrome/chromeos/assistant/data_migration/lib:__pkg__",
        "//connections:__subpackages__",
        "//location/nearby/testing:__subpackages__",
        "//sharing:__subpackages__",
    ],
    deps = [
        "//connections/implementation/proto:offline_wire_formats_cc_proto",
        "//internal/interop:authentication_status",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:mac_address",
        "//internal/platform:util",
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/random",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/time",
    ],
)

cc_test(
    name = "core_test",
    size = "small",
    srcs = [
        "core_test.cc",
        "listeners_test.cc",
        "medium_selector_test.cc",
        "payload_test.cc",
        "status_test.cc",
        "strategy_test.cc",
    ],
    shard_count = 16,
    deps = [
        ":core",
        ":core_types",
        "//connections/implementation:internal_test",
        "//connections/v3:v3_types",
        "//internal/interop:device",
        "//internal/platform:base",
        "//internal/platform:comm",
        "//internal/platform:logging",
        "//internal/platform:types",
        "//internal/platform/implementation/g3",  # build_cleaner: keep
        "//proto:connections_enums_cc_proto",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/synchronization",
        "@com_github_protobuf_matchers//protobuf-matchers",
        "@googletest//:gtest_main",
    ],
)
