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

#include "connections/implementation/mediums/wifi_aware/wifi_aware.h"

#include <memory>
#include <string>
#include <utility>
#include <variant>

#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/mediums/wifi_aware/wifi_aware_bwu_handler.h"
#include "connections/implementation/mediums/wifi_aware/wifi_aware_endpoint_channel.h"
#include "connections/implementation/mediums/wifi_aware/wifi_aware_interface.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/upgrade_address_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/wifi_aware.h"
#include "internal/platform/wifi_aware_service_info.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

std::string WifiAware::GenerateServiceName(absl::string_view service_id) {
  return Utils::GenerateWifiAwareServiceName(service_id);
}

WifiAware::~WifiAware() {
  while (!discovering_info_.empty()) {
    StopDiscovery(*discovering_info_.begin());
  }
  while (!server_sockets_.empty()) {
    StopAcceptingConnections(server_sockets_.begin()->first);
  }
  while (!advertising_info_.empty()) {
    StopAdvertising(advertising_info_.begin()->first);
  }
  accept_loops_runner_.Shutdown();
}

bool WifiAware::IsAvailable() const {
  absl::MutexLock lock(mutex_);
  return IsAvailableLocked();
}

bool WifiAware::IsPublisherAvailable() const {
  absl::MutexLock lock(mutex_);
  return IsAvailableLocked() && medium_.IsPublisherSupported();
}

bool WifiAware::IsSubscriberAvailable() const {
  absl::MutexLock lock(mutex_);
  return IsAvailableLocked() && medium_.IsSubscriberSupported();
}

bool WifiAware::IsAvailableLocked() const {
  if (!NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kEnableWifiAware)) {
    return false;
  }
  return medium_.IsValid();
}

ErrorOr<bool> WifiAware::StartAdvertising(
    const std::string& service_id, absl::string_view channel_name,
    const WifiAwareServiceInfo& wifi_aware_service_info,
    AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    LOG(INFO)
        << "Can't turn on WifiAware advertising. WifiAware is not available.";
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }

  if (IsAdvertisingLocked(service_id)) {
    LOG(INFO)
        << "Failed to WifiAware advertise because we're already advertising.";
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      NEARBY_WIFI_AWARE_OPERATION_REGISTERED_FAILED)};
  }

  auto accept_result = StartAcceptingConnectionsLocked(service_id, channel_name,
                                                       std::move(callback));
  if (accept_result.has_error()) {
    return accept_result;
  }

  WifiAwareServiceInfo wifi_aware_service_info_copy(wifi_aware_service_info);
  wifi_aware_service_info_copy.SetPort(0);

  if (!medium_.StartAdvertising(wifi_aware_service_info_copy)) {
    LOG(INFO) << "Failed to turn on WifiAware advertising for service_id="
              << service_id;
    StopAcceptingConnectionsLocked(service_id);
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      CONNECTIVITY_WIFI_AWARE_START_ADVERTISING_FAILURE)};
  }

  LOG(INFO) << "Turned on WifiAware advertising for service_id=" << service_id;
  advertising_info_.emplace(service_id,
                            std::move(wifi_aware_service_info_copy));
  return {true};
}

bool WifiAware::StopAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  auto it = advertising_info_.find(service_id);
  if (it == advertising_info_.end()) {
    LOG(INFO) << "Can't turn off WifiAware advertising; it is already off";
    return false;
  }

  LOG(INFO) << "Turned off WifiAware advertising for service_id=" << service_id;
  bool ret = medium_.StopAdvertising(it->second);
  advertising_info_.erase(it);
  StopAcceptingConnectionsLocked(service_id);
  return ret;
}

bool WifiAware::IsAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsAdvertisingLocked(service_id);
}

bool WifiAware::IsAdvertisingLocked(absl::string_view service_id) {
  return advertising_info_.contains(service_id);
}

ErrorOr<bool> WifiAware::StartDiscovery(const std::string& service_id,
                                        DiscoveredServiceCallback callback) {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }

  if (IsDiscoveringLocked(service_id)) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      NEARBY_WIFI_AWARE_OPERATION_REGISTERED_FAILED)};
  }

  if (medium_.StartDiscovery(service_id, std::move(callback))) {
    LOG(INFO) << "Turned on WifiAware discovering for service_id="
              << service_id;
    discovering_info_.insert(service_id);
    return {true};
  } else {
    LOG(INFO) << "Failed to start discovery of WifiAware services.";
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      CONNECTIVITY_WIFI_AWARE_START_DISCOVERY_FAILURE)};
  }
}

bool WifiAware::StopDiscovery(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (discovering_info_.erase(service_id) == 0) {
    return false;
  }

  LOG(INFO) << "Turned off WifiAware discovering for service_id=" << service_id;
  medium_.StopDiscovery(service_id);
  return true;
}

bool WifiAware::IsDiscovering(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsDiscoveringLocked(service_id);
}

bool WifiAware::IsDiscoveringLocked(absl::string_view service_id) {
  return discovering_info_.contains(service_id);
}

ErrorOr<bool> WifiAware::StartAcceptingConnections(
    const std::string& service_id, absl::string_view channel_name,
    AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }

  if (IsAcceptingConnectionsLocked(service_id)) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      NEARBY_WIFI_AWARE_OPERATION_REGISTERED_FAILED)};
  }

  return StartAcceptingConnectionsLocked(service_id, channel_name,
                                         std::move(callback));
}

bool WifiAware::StopAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return StopAcceptingConnectionsLocked(service_id);
}

bool WifiAware::IsAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsAcceptingConnectionsLocked(service_id);
}

bool WifiAware::IsAcceptingConnectionsLocked(const std::string& service_id) {
  return server_sockets_.contains(service_id);
}

ErrorOr<bool> WifiAware::StartAcceptingConnectionsLocked(
    const std::string& service_id, absl::string_view channel_name,
    AcceptedConnectionCallback callback) {
  if (medium_.StartPublishing(GenerateServiceName(service_id))) {
    LOG(INFO) << "WifiAware successfully started publishing";

    WifiAwareServerSocket server_socket = medium_.ListenForService(0);
    if (!server_socket.IsValid()) {
      LOG(INFO)
          << "Failed to start accepting WifiAware connections for service_id="
          << service_id;
      if (server_sockets_.empty()) {
        medium_.StopPublishing();
      }
      return {
          Error(location::nearby::proto::connections::OperationResultCode::
                    CONNECTIVITY_WIFI_AWARE_SERVER_SOCKET_CREATION_FAILURE)};
    }

    auto owned_server_socket =
        server_sockets_.insert({service_id, std::move(server_socket)})
            .first->second;

    accept_loops_runner_.Execute(
        "wifi-aware-accept",
        [callback = std::move(callback),
         server_socket = std::move(owned_server_socket), service_id,
         channel_name = std::string(channel_name)]() mutable {
          while (true) {
            WifiAwareSocket client_socket = server_socket.Accept();
            if (!client_socket.IsValid()) {
              server_socket.Close();
              break;
            }
            if (callback) {
              auto channel = std::make_unique<WifiAwareEndpointChannel>(
                  service_id, channel_name, std::move(client_socket));
              callback(service_id, std::move(channel));
            }
          }
        });

    return {true};
  } else {
    LOG(ERROR) << "WifiAware failed to start publishing";
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      CONNECTIVITY_WIFI_AWARE_UPDATE_PUBLISH_FAILURE)};
  }
}

bool WifiAware::StopAcceptingConnectionsLocked(const std::string& service_id) {
  auto it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    return false;
  }

  WifiAwareServerSocket& listening_socket = it->second;
  listening_socket.Close();
  server_sockets_.erase(it);

  if (server_sockets_.empty()) {
    medium_.StopPublishing();
  }
  return true;
}

bool WifiAware::IsPublishing() {
  absl::MutexLock lock(mutex_);
  return medium_.IsPublishing();
}

bool WifiAware::StartPublishing(absl::string_view service_name) {
  absl::MutexLock lock(mutex_);
  return medium_.StartPublishing(std::string(service_name));
}

bool WifiAware::StopPublishing() {
  absl::MutexLock lock(mutex_);
  return medium_.StopPublishing();
}

bool WifiAware::IsSubscribing() {
  absl::MutexLock lock(mutex_);
  return medium_.IsSubscribing();
}

bool WifiAware::StartSubscribing(absl::string_view service_name) {
  absl::MutexLock lock(mutex_);
  return medium_.StartSubscribing(std::string(service_name));
}

bool WifiAware::StopSubscribing() {
  absl::MutexLock lock(mutex_);
  return medium_.StopSubscribing();
}

void WifiAware::SetExpectedPeerId(absl::string_view peer_id) {
  absl::MutexLock lock(mutex_);
  medium_.SetExpectedPeerId(std::string(peer_id));
}

ConnectResult WifiAware::ConnectToEndpoint(ClientProxy& client,
                                           DiscoveredEndpoint& endpoint) {
  const auto* wifi_aware_info =
      std::get_if<WifiAwareEndpointInfo>(&endpoint.medium_info);
  if (wifi_aware_info == nullptr) {
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::WIFI_AWARE_R4,
        .status = {Status::kError},
    };
  }
  LOG(INFO) << "Client " << client.GetClientId()
            << " is attempting to connect to endpoint(id="
            << endpoint.endpoint_id << ") over WifiAware.";
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_result = Connect(
      endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
      wifi_aware_info->service_info,
      client.GetCancellationFlag(endpoint.endpoint_id).get());
  if (channel_result.has_error()) {
    LOG(ERROR) << "In WifiAware::ConnectToEndpoint(), failed to connect to "
                  "service "
               << wifi_aware_info->service_info.GetServiceName()
               << " for endpoint(id=" << endpoint.endpoint_id << ").";
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::WIFI_AWARE_R4,
        .status = {Status::kWifiAwareError},
        .operation_result_code =
            channel_result.error().operation_result_code().value_or(
                location::nearby::proto::connections::OperationResultCode::
                    DETAIL_UNKNOWN),
    };
  }
  LOG(INFO) << "Client " << client.GetClientId()
            << " created WifiAware endpoint channel to endpoint(id="
            << endpoint.endpoint_id << ").";
  return ConnectResult{
      .medium = location::nearby::proto::connections::Medium::WIFI_AWARE_R4,
      .status = {Status::kSuccess},
      .operation_result_code = location::nearby::proto::connections::
          OperationResultCode::DETAIL_SUCCESS,
      .endpoint_channel = std::move(channel_result.value()),
  };
}

ErrorOr<std::unique_ptr<EndpointChannel>> WifiAware::Connect(
    const std::string& service_id, absl::string_view channel_name,
    const WifiAwareServiceInfo& service_info,
    CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  if (!IsAvailableLocked()) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }
  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    return {
        Error(location::nearby::proto::connections::OperationResultCode::
                  CLIENT_CANCELLATION_CANCEL_WIFI_AWARE_OUTGOING_CONNECTION)};
  }

  WifiAwareSocket socket =
      medium_.ConnectToService(service_info, cancellation_flag);
  if (!socket.IsValid()) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      CONNECTIVITY_WIFI_AWARE_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  auto channel = std::make_unique<WifiAwareEndpointChannel>(
      service_id, std::string(channel_name), std::move(socket));
  return {std::move(channel)};
}

ErrorOr<std::unique_ptr<EndpointChannel>> WifiAware::Connect(
    const std::string& service_id, const std::string& service_name,
    const ByteArray& service_info, const std::string& passphrase, int port,
    CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  if (!IsAvailableLocked()) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }
  if (cancellation_flag != nullptr && cancellation_flag->Cancelled()) {
    return {
        Error(location::nearby::proto::connections::OperationResultCode::
                  CLIENT_CANCELLATION_CANCEL_WIFI_AWARE_OUTGOING_CONNECTION)};
  }

  WifiAwareSocket socket = medium_.ConnectToService(
      service_name, service_info, passphrase, port, cancellation_flag);
  if (!socket.IsValid()) {
    return {Error(location::nearby::proto::connections::OperationResultCode::
                      CONNECTIVITY_WIFI_AWARE_CLIENT_SOCKET_CREATION_FAILURE)};
  }
  auto channel = std::make_unique<WifiAwareEndpointChannel>(
      service_id, /*channel_name=*/service_id, std::move(socket));
  return {std::move(channel)};
}

api::UpgradeAddressInfo WifiAware::GetUpgradeAddressCandidates(
    const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  const auto& it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    return {};
  }
  return medium_.GetUpgradeAddressCandidates(it->second);
}

std::unique_ptr<BwuHandler> WifiAware::CreateBwuHandler(
    BwuHandler::IncomingConnectionCallback incoming_connection_callback) {
  return std::make_unique<WifiAwareBwuHandler>(
      *this, std::move(incoming_connection_callback));
}

std::unique_ptr<WifiAwareInterface> CreateWifiAware() {
  return std::make_unique<WifiAware>();
}

}  // namespace nearby::connections
