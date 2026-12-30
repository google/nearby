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
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "absl/base/nullability.h"
#include "absl/strings/escaping.h"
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
#include "connections/implementation/wifi_lan_service_info.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/device.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/upgrade_address_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/wifi_aware.h"
#include "internal/platform/wifi_aware_service_info.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

WifiAwareInterface::AcceptedConnectionCallback MakeAcceptedConnectionCallback(
    ClientProxy& client, NearbyDevice::Type device_type,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  return [client_ptr = &client, device_type,
          on_incoming = std::move(on_incoming)](
             const std::string& service_id,
             std::unique_ptr<EndpointChannel> channel) {
    ByteArray remote_service_name_byte{channel->GetName()};
    on_incoming(client_ptr, std::move(remote_service_name_byte),
                std::move(channel),
                location::nearby::proto::connections::Medium::WIFI_AWARE_R4,
                device_type);
  };
}

}  // namespace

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

bool WifiAware::IsPcpEnabled() const {
  return NearbyFlags::GetInstance().GetBoolFlag(
             config_package_nearby::nearby_connections_feature::
                 kEnableWifiAware) &&
         NearbyFlags::GetInstance().GetBoolFlag(
             config_package_nearby::nearby_connections_feature::
                 kEnableAwarePcp);
}

ErrorOr<location::nearby::proto::connections::Medium>
WifiAware::StartPcpAdvertising(
    ClientProxy& client, const PcpAdvertisingParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  LOG(INFO) << "WifiAware::StartPcpAdvertising: service=" << params.service_id
            << ": start";
  const ByteArray service_id_hash = Utils::Sha256Hash(
      params.service_id, WifiLanServiceInfo::kServiceIdHashLength);
  WifiLanServiceInfo service_info{WifiLanServiceInfo::Version::kV1,
                                  params.pcp,
                                  params.local_endpoint_id,
                                  service_id_hash,
                                  params.local_endpoint_info,
                                  ByteArray{},
                                  params.web_rtc_state};
  WifiAwareServiceInfo wifi_aware_service_info(
      static_cast<NsdServiceInfo>(service_info));
  if (!wifi_aware_service_info.IsValid()) {
    LOG(WARNING) << "In WifiAware::StartPcpAdvertising("
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "), client=" << client.GetClientId()
                 << " failed to generate WifiAwareServiceInfo {version="
                 << static_cast<int>(WifiLanServiceInfo::Version::kV1)
                 << ", pcp=" << static_cast<int>(params.pcp)
                 << ", endpoint_id=" << params.local_endpoint_id
                 << ", service_id_hash="
                 << absl::BytesToHexString(service_id_hash.AsStringView())
                 << ", endpoint_info="
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "}.";
    return {
        Error(location::nearby::proto::connections::OperationResultCode::
                  NEARBY_WIFI_AWARE_ADVERTISE_TO_BYTES_FAILURE)};
  }
  LOG(INFO) << "In WifiAware::StartPcpAdvertising("
            << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
            << "), client=" << client.GetClientId()
            << " generated WifiAwareServiceInfo "
            << wifi_aware_service_info.GetServiceName()
            << " with service_id=" << params.service_id;

  ErrorOr<bool> wifi_aware_result = StartAdvertising(
      params.service_id, /*channel_name=*/params.local_endpoint_id,
      wifi_aware_service_info,
      MakeAcceptedConnectionCallback(client, params.device_type,
                                     std::move(on_incoming)));
  if (wifi_aware_result.has_error()) {
    LOG(WARNING) << "In WifiAware::StartPcpAdvertising("
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "), client=" << client.GetClientId()
                 << " couldn't advertise with WifiAwareServiceInfo "
                 << wifi_aware_service_info.GetServiceName();
    return {Error(wifi_aware_result.error().operation_result_code().value_or(
        location::nearby::proto::connections::OperationResultCode::
            DETAIL_UNKNOWN))};
  }
  VLOG(1) << "In WifiAware::StartPcpAdvertising("
          << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
          << "), client=" << client.GetClientId()
          << " advertised with WifiAwareServiceInfo "
          << wifi_aware_service_info.GetServiceName();
  return {location::nearby::proto::connections::Medium::WIFI_AWARE_R4};
}

void WifiAware::StopPcpAdvertising(ClientProxy& client) {
  if (!NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kEnableWifiAware)) {
    return;
  }
  StopAdvertising(client.GetAdvertisingServiceId());
  StopAcceptingConnections(client.GetAdvertisingServiceId());
}

std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
WifiAware::StartPcpListening(
    ClientProxy& client, const PcpListeningParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  if (IsAcceptingConnections(params.service_id)) {
    return std::nullopt;
  }
  ErrorOr<bool> wifi_aware_result = StartAcceptingConnections(
      params.service_id, /*channel_name=*/params.local_endpoint_id,
      MakeAcceptedConnectionCallback(client,
                                     params.options.listening_endpoint_type,
                                     std::move(on_incoming)));
  if (wifi_aware_result.has_error()) {
    location::nearby::proto::connections::OperationResultCode result_code =
        wifi_aware_result.error().operation_result_code().value_or(
            location::nearby::proto::connections::OperationResultCode::
                DETAIL_UNKNOWN);
    LOG(WARNING) << "Failed to start listening for incoming connections on "
                    "wifi_aware for service_id="
                 << params.service_id << ", result_code=" << result_code;
    return ErrorOr<location::nearby::proto::connections::Medium>{
        Error(result_code)};
  }
  return ErrorOr<location::nearby::proto::connections::Medium>{
      location::nearby::proto::connections::Medium::WIFI_AWARE_R4};
}

void WifiAware::StopPcpListening(ClientProxy& client) {
  const std::string service_id =
      client.GetListeningForIncomingConnectionsServiceId();
  if (IsAcceptingConnections(service_id)) {
    if (!StopAcceptingConnections(service_id)) {
      LOG(WARNING) << "Unable to stop wifi aware from accepting connections.";
    }
  }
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
