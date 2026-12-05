// Copyright 2025 Google LLC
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

#include "connections/implementation/mediums/awdl/awdl_bwu_handler.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/functional/bind_front.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "connections/implementation/base_bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/awdl/awdl.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/service_id_constants.h"
#include "internal/base/masker.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/crypto.h"
#include "internal/platform/implementation/psk_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/nsd_service_info.h"

namespace nearby {
namespace connections {

namespace {
using ::location::nearby::connections::BandwidthUpgradeNegotiationFrame;
using ::location::nearby::proto::connections::OperationResultCode;

constexpr absl::Duration kAwdlDiscoveryTimeout = absl::Seconds(5);
constexpr int kServiceNameLength = 8;
constexpr int kPasswordLength = 16;
constexpr absl::string_view kPskIdentity = "AwdlUpgradeMedium";
constexpr absl::string_view kAwdlServiceIdSuffixForServiceType = "_AWDL";

// Returns a sub-view of `service_type` without trailing "." or ".local".
absl::string_view NormalizeServiceType(
    absl::string_view service_type ABSL_ATTRIBUTE_LIFETIME_BOUND) {
  service_type = absl::StripSuffix(service_type, ".");
  if (absl::EndsWithIgnoreCase(service_type, ".local")) {
    service_type.remove_suffix(absl::string_view(".local").size());
  }
  return absl::StripSuffix(service_type, ".");
}

bool ServiceTypesMatch(absl::string_view discovered_service_type,
                       absl::string_view expected_service_type) {
  absl::string_view normalized_expected =
      NormalizeServiceType(expected_service_type);
  return !normalized_expected.empty() &&
         absl::EqualsIgnoreCase(NormalizeServiceType(discovered_service_type),
                                normalized_expected);
}

std::string GenerateExpectedServiceType(absl::string_view upgrade_service_id) {
  return Utils::GenerateServiceType(
      absl::StrCat(upgrade_service_id, kAwdlServiceIdSuffixForServiceType));
}

std::string GenerateRandomHexString(size_t num_bytes) {
  std::vector<uint8_t> random_bytes(num_bytes);
  nearby::RandBytes(absl::MakeSpan(random_bytes));
  std::string hex;
  hex.reserve(num_bytes * 2);
  for (uint8_t byte : random_bytes) {
    absl::StrAppendFormat(&hex, "%02X", byte);
  }
  return hex;
}
}  // namespace

AwdlBwuHandler::AwdlBwuHandler(
    Awdl* absl_nonnull awdl_medium,
    IncomingConnectionCallback incoming_connection_callback)
    : BaseBwuHandler(std::move(incoming_connection_callback)),
      awdl_medium_(*awdl_medium) {}

// Called by BWU target. Retrieves a new medium info from incoming message,
// and establishes connection over AWDL using this info.
ErrorOr<std::unique_ptr<EndpointChannel>>
AwdlBwuHandler::CreateUpgradedEndpointChannel(
    ClientProxy* client, const std::string& service_id,
    const std::string& endpoint_id,
    const BandwidthUpgradeNegotiationFrame::UpgradePathInfo&
        upgrade_path_info) {
  std::string upgrade_service_id = WrapInitiatorUpgradeServiceId(service_id);
  if (!upgrade_path_info.has_awdl_credentials()) {
    return {Error(OperationResultCode::CONNECTIVITY_AWDL_INVALID_CREDENTIAL)};
  }

  const BandwidthUpgradeNegotiationFrame::UpgradePathInfo::AwdlCredentials&
      awdl_credentials = upgrade_path_info.awdl_credentials();

  std::string service_name = awdl_credentials.service_name();
  std::string service_type = awdl_credentials.service_type();
  std::string password = awdl_credentials.password();
  if (service_name.empty() || password.empty() ||
      !ServiceTypesMatch(service_type,
                         GenerateExpectedServiceType(upgrade_service_id))) {
    LOG(ERROR) << "Failed to upgrade AWDL due to invalid credentials.";
    return {Error(OperationResultCode::CONNECTIVITY_AWDL_INVALID_CREDENTIAL)};
  }

  LOG(INFO) << "Attempting to connect to "
            << "AWDL (service_name:" << service_name
            << ", service_type:" << service_type
            << ", password:" << masker::Mask(password) << ") for endpoint "
            << endpoint_id;

  api::PskInfo psk_info = {
      .identity = std::string(kPskIdentity),
      .password = password,
  };

  LOG(INFO) << "Start to discover the AWDL service "
               "(service_name:"
            << service_name << ", service_type:" << service_type
            << ") for endpoint " << endpoint_id;

  struct DiscoveryState {
    absl::Notification notification;
    std::atomic<bool> notified = false;
    std::string discovered_service_type;
  };
  auto discovery_state = std::make_shared<DiscoveryState>();

  // Needs to discover the upgrade service before connecting to it.
  if (!awdl_medium_.StartDiscovery(
          upgrade_service_id,
          {
              .service_discovered_cb =
                  [service_name, service_type, discovery_state](
                      const NsdServiceInfo& service_info,
                      const std::string& service_id) {
                    if (service_info.GetServiceName() == service_name &&
                        // Defense-in-depth behind AwdlMedium exact service_type
                        // map dispatch.
                        ServiceTypesMatch(service_info.GetServiceType(),
                                          service_type) &&
                        !discovery_state->notified.exchange(
                            true, std::memory_order_acq_rel)) {
                      discovery_state->discovered_service_type =
                          service_info.GetServiceType();
                      LOG(INFO) << "Discovered the "
                                << "AWDL service (service_name:" << service_name
                                << ", service_type:"
                                << discovery_state->discovered_service_type
                                << ") successfully";
                      discovery_state->notification.Notify();
                    }
                  },
              .service_lost_cb = [](NsdServiceInfo service_info,
                                    const std::string& service_id) {},
          })) {
    LOG(ERROR) << "Failed to discover the AWDL service (service_name:"
               << service_name << ", service_type:" << service_type
               << ") for endpoint " << endpoint_id;
    return {Error(
        OperationResultCode::NEARBY_AWDL_ENDPOINT_CHANNEL_CREATION_FAILURE)};
  }

  if (!discovery_state->notification.WaitForNotificationWithTimeout(
          kAwdlDiscoveryTimeout)) {
    LOG(ERROR) << "Failed to discover the AWDL service (service_name:"
               << service_name << ", service_type:" << service_type
               << ") due to timeout.";
    awdl_medium_.StopDiscovery(upgrade_service_id);
    return {Error(
        OperationResultCode::NEARBY_AWDL_ENDPOINT_CHANNEL_CREATION_FAILURE)};
  }

  // Use the locally discovered service type so Apple Bonjour endpoints receive
  // the local "_<HASH>._tcp." type without any remote ".local" suffix.
  NsdServiceInfo nsd_service_info{};
  nsd_service_info.SetServiceName(service_name);
  nsd_service_info.SetServiceType(discovery_state->discovered_service_type);

  LOG(INFO) << "Discovered the AWDL service "
               "(service_name:"
            << service_name
            << ", service_type:" << nsd_service_info.GetServiceType()
            << ") for endpoint " << endpoint_id;

  std::shared_ptr<CancellationFlag> cancellation_flag =
      client->GetCancellationFlag(endpoint_id);
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_result =
      awdl_medium_.Connect(upgrade_service_id, nsd_service_info, psk_info,
                           cancellation_flag.get());
  if (channel_result.has_error()) {
    LOG(ERROR) << "Failed to connect to the AWDL service (service_name:"
               << service_name << ", service_type:" << service_type
               << ") for endpoint " << endpoint_id;
    awdl_medium_.StopDiscovery(upgrade_service_id);
    return {Error(channel_result.error().operation_result_code().value())};
  }

  LOG(INFO) << "Connected to AWDL service (service_name:" << service_name
            << ", service_type:" << service_type
            << ") successfully while upgrading endpoint " << endpoint_id;
  awdl_medium_.StopDiscovery(upgrade_service_id);
  return {std::move(channel_result.value())};
}

// Called by BWU initiator. Set up AWDL upgraded medium for this endpoint,
// and returns a upgrade path info (service_name, port) for remote party to
// perform discovery.
std::string AwdlBwuHandler::HandleInitializeUpgradedMediumForEndpoint(
    ClientProxy* client, const std::string& upgrade_service_id,
    const std::string& endpoint_id) {
  if (!awdl_medium_.IsAcceptingConnections(upgrade_service_id)) {
    api::PskInfo psk_info = {
        .identity = std::string(kPskIdentity),
        .password = GeneratePassword(),
    };
    if (!awdl_medium_.StartAcceptingConnections(
            upgrade_service_id, /*channel_name=*/upgrade_service_id, psk_info,
            absl::bind_front(&AwdlBwuHandler::OnIncomingAwdlConnection, this,
                             client))) {
      LOG(ERROR) << "Failed to initiate the AWDL upgrade for "
                 << "service " << upgrade_service_id << " and endpoint "
                 << endpoint_id
                 << " because it failed to start listening for incoming AWDL "
                    "connections.";
      return {};
    }

    // Need to advertise the service.
    nsd_service_info_ = NsdServiceInfo();
    nsd_service_info_.SetServiceName(GenerateServiceName());
    nsd_service_info_.SetServiceType(
        GenerateExpectedServiceType(upgrade_service_id));

    if (!awdl_medium_.StartAdvertising(upgrade_service_id, nsd_service_info_)) {
      LOG(ERROR) << "Failed to initiate the AWDL upgrade for "
                 << "service " << upgrade_service_id << " and endpoint "
                 << endpoint_id << " because it failed to start advertising.";
      awdl_medium_.StopAcceptingConnections(upgrade_service_id);
      return {};
    }

    LOG(INFO) << "Started listening for incoming AWDL connections while "
                 "upgrading endpoint "
              << endpoint_id;
  }

  // Note: Credentials are not populated until StartAcceptingConnections() is
  // called and the server socket is created. Be careful moving this codeblock
  // around.
  Awdl::AwdlCredential credential =
      awdl_medium_.GetCredentials(upgrade_service_id);
  std::string service_name = credential.service_name;
  std::string service_type = credential.service_type;
  std::string password = credential.password;

  LOG(INFO) << "Retrieved AWDL credentials. service_name: " << service_name
            << " and service_type: " << service_type
            << " and password: " << masker::Mask(password);

  return parser::ForBwuAwdlPathAvailable(
      service_name, service_type, password,
      /*supports_disabling_encryption=*/false);
}

void AwdlBwuHandler::HandleRevertInitiatorStateForService(
    const std::string& upgrade_service_id) {
  awdl_medium_.StopAdvertising(upgrade_service_id);
  awdl_medium_.StopAcceptingConnections(upgrade_service_id);
  LOG(INFO) << "Reverted all states for "
            << "upgrade service ID " << upgrade_service_id << " successfully.";
}

// Accept Connection Callback.
void AwdlBwuHandler::OnIncomingAwdlConnection(
    ClientProxy* client, const std::string& upgrade_service_id,
    std::unique_ptr<EndpointChannel> channel) {
  LOG(INFO) << "Accepted connection for upgrade service ID "
            << upgrade_service_id;
  auto connection =
      std::make_unique<IncomingSocketConnection>(std::move(channel));
  NotifyOnIncomingConnection(client, std::move(connection));
}

std::string AwdlBwuHandler::GenerateServiceName() {
  return GenerateRandomHexString(kServiceNameLength);
}

std::string AwdlBwuHandler::GeneratePassword() {
  return GenerateRandomHexString(kPasswordLength);
}

}  // namespace connections
}  // namespace nearby
