// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_PCP_MEDIUM_H_
#define THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_PCP_MEDIUM_H_

#include <optional>

#include "absl/base/nullability.h"
#include "absl/strings/string_view.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/status.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/platform/expected.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

// Common interface for per-medium PCP operations so PCP handlers do not need
// medium-specific knowledge.
class PcpMedium {
 public:
  virtual ~PcpMedium() = default;

  virtual location::nearby::proto::connections::Medium GetMedium() const = 0;

  // Returns the medium-specific Status code to report on PCP operation errors.
  virtual Status GetErrorStatus() const { return {Status::kError}; }

  // Returns whether this medium is enabled for PCP operations (advertising,
  // discovery, and listening) according to feature flags.
  virtual bool IsPcpEnabled() const { return true; }

  // Returns whether this medium supports advertising when `low_power` is set
  // in AdvertisingOptions.
  virtual bool SupportsLowPowerAdvertising() const { return false; }

  // Starts listening for incoming connections and advertising on this medium
  // for `client`. `client` must remain alive until StopPcpAdvertising()
  // completes (or advertising fails). Returns GetMedium() on success,
  // UNKNOWN_MEDIUM if advertising was reverted without a fatal medium error,
  // or Error(OperationResultCode) on failure.
  virtual ErrorOr<location::nearby::proto::connections::Medium>
  StartPcpAdvertising(ClientProxy& client, const PcpAdvertisingParams& params,
                      absl_nonnull IncomingConnectionCallback on_incoming) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      DETAIL_UNKNOWN)};
  }

  // Stops advertising and accepting incoming connections for the service ID
  // returned by `client.GetAdvertisingServiceId()`. Callers must ensure
  // `client.StartedAdvertising(...)` was called for the active advertising
  // service ID before invoking this method.
  virtual void StopPcpAdvertising(ClientProxy& client) {}

  // Returns whether listening for incoming connections is enabled for this
  // medium in `options`.
  virtual bool IsListeningAllowed(
      const v3::ConnectionListeningOptions& options) const {
    return false;
  }

  // Starts listening for incoming connections on this medium for `client`.
  // `client` must remain alive until StopPcpListening() completes (or
  // listening fails). Returns std::nullopt if this medium is already accepting
  // connections or does not participate in listening, GetMedium() on success,
  // or Error(OperationResultCode) on failure.
  virtual std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
  StartPcpListening(ClientProxy& client, const PcpListeningParams& params,
                    absl_nonnull IncomingConnectionCallback on_incoming) {
    return std::nullopt;
  }

  // Stops listening for incoming connections for the service ID returned by
  // `client.GetListeningForIncomingConnectionsServiceId()`. Callers must ensure
  // `client.StartedListeningForIncomingConnections(...)` was called for the
  // active listening service ID before invoking this method.
  virtual void StopPcpListening(ClientProxy& client) {}

  // Returns whether this medium supports discovery when `low_power` is set in
  // DiscoveryOptions.
  virtual bool SupportsLowPowerDiscovery() const { return false; }

  // Starts discovery on this medium for `client`. `client` must remain alive
  // until StopPcpDiscovery() completes (or discovery fails). Returns
  // std::nullopt if discovery was paused or skipped without recording an
  // operation result, GetMedium() on success, or Error(OperationResultCode) on
  // failure.
  virtual std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
  StartPcpDiscovery(ClientProxy& client, const PcpDiscoveryParams& params,
                    PcpDiscoveryCallbacks callbacks) {
    return std::nullopt;
  }

  // Stops discovery on this medium for `client` and `service_id`.
  virtual void StopPcpDiscovery(ClientProxy& client,
                                absl::string_view service_id) {}

  // Establishes an outgoing connection to `endpoint` on behalf of `client`.
  //
  // On success, returns a ConnectResult with `status` set to Status::kSuccess,
  // `medium` set to this medium, `operation_result_code` set to DETAIL_SUCCESS,
  // and a non-null `endpoint_channel`. On failure, returns a ConnectResult with
  // `medium` set to this medium, a non-success `status`, the failure
  // `operation_result_code`, and a null `endpoint_channel`.
  //
  // The default implementation returns Status::kError for mediums that do not
  // initiate outgoing connections.
  virtual ConnectResult ConnectToEndpoint(ClientProxy& client,
                                          DiscoveredEndpoint& endpoint) {
    return ConnectResult{
        .medium = GetMedium(),
        .status = {Status::kError},
    };
  }
};

}  // namespace nearby::connections

#endif  // THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_PCP_MEDIUM_H_
