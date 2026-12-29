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

#include "connections/implementation/mediums/awdl/awdl.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/awdl/awdl_bwu_handler.h"
#include "connections/implementation/mediums/awdl/awdl_endpoint_channel.h"
#include "connections/implementation/mediums/awdl/awdl_interface.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/wifi_lan_service_info.h"
#include "connections/status.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/awdl.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/psk_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/nsd_service_info.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {
namespace {

using location::nearby::proto::connections::OperationResultCode;
constexpr absl::string_view kAwdlServiceIdSuffixForServiceType = "_AWDL";

}  // namespace

Awdl::~Awdl() {
  // Destructor is not taking locks, but methods it is calling are.
  while (!discovering_info_.service_ids.empty()) {
    StopDiscovery(*discovering_info_.service_ids.begin());
  }
  while (!server_sockets_.empty()) {
    StopAcceptingConnections(server_sockets_.begin()->first);
  }
  while (!advertising_info_.nsd_service_infos.empty()) {
    StopAdvertising(advertising_info_.nsd_service_infos.begin()->first);
  }

  // All the AcceptLoopRunnable objects in here should already have gotten an
  // opportunity to shut themselves down cleanly in the calls to
  // StopAcceptingConnections() above.
  accept_loops_runner_.Shutdown();
}

bool Awdl::IsAvailable() const {
  absl::MutexLock lock(mutex_);

  return IsAvailableLocked();
}

bool Awdl::IsAvailableLocked() const { return medium_.IsValid(); }

ErrorOr<bool> Awdl::StartAdvertising(const std::string& service_id,
                                     NsdServiceInfo& nsd_service_info) {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't turn on Awdl advertising. Awdl is not available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE)};
  }

  if (!nsd_service_info.IsValid()) {
    LOG(INFO)
        << "Refusing to turn on Awdl advertising. nsd_service_info is not "
           "valid.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_NSD_NOT_AVAILABLE)};
  }

  if (IsAdvertisingLocked(service_id)) {
    LOG(INFO) << "Failed to Awdl advertise because we're already advertising.";
    return {Error(OperationResultCode::CLIENT_AWDL_DUPLICATE_ADVERTISING)};
  }

  if (!IsAcceptingConnectionsLocked(service_id)) {
    LOG(INFO) << "Failed to turn on Awdl advertising with nsd_service_info="
              << &nsd_service_info
              << ", service_name=" << nsd_service_info.GetServiceName()
              << ", service_id=" << service_id
              << ". Should accept connections before advertising.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_AWDL_CONNECTION_REQUEST)};
  }

  nsd_service_info.SetServiceType(Utils::GenerateServiceType(
      absl::StrCat(service_id, kAwdlServiceIdSuffixForServiceType)));
  const auto& it = server_sockets_.find(service_id);
  if (it != server_sockets_.end()) {
    nsd_service_info.SetIPAddress(it->second.GetIPAddress());
    nsd_service_info.SetPort(it->second.GetPort());
  }
  if (!medium_.StartAdvertising(nsd_service_info)) {
    LOG(INFO) << "Failed to turn on Awdl advertising with nsd_service_info="
              << &nsd_service_info
              << ", service_name=" << nsd_service_info.GetServiceName()
              << ", service_id=" << service_id;
    return {Error(
        OperationResultCode::CONNECTIVITY_AWDL_START_ADVERTISING_FAILURE)};
  }

  LOG(INFO) << "Turned on Awdl advertising with nsd_service_info="
            << &nsd_service_info
            << ", service_name=" << nsd_service_info.GetServiceName()
            << ", service_id=" << service_id;
  advertising_info_.Add(service_id, std::move(nsd_service_info));
  return {true};
}

bool Awdl::StopAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (!IsAdvertisingLocked(service_id)) {
    LOG(INFO) << "Can't turn off Awdl advertising; it is already off";
    return false;
  }

  LOG(INFO) << "Turned off Awdl advertising with service_id=" << service_id;
  bool ret =
      medium_.StopAdvertising(*advertising_info_.GetServiceInfo(service_id));
  // Reset our bundle of advertising state to mark that we're no longer
  // advertising for specific service_id.
  advertising_info_.Remove(service_id);
  return ret;
}

bool Awdl::IsAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  return IsAdvertisingLocked(service_id);
}

bool Awdl::IsAdvertisingLocked(const std::string& service_id) {
  return advertising_info_.Existed(service_id);
}

ErrorOr<bool> Awdl::StartDiscovery(const std::string& service_id,
                                   DiscoveredServiceCallback callback) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to start Awdl discovering with empty service_id.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't discover Awdl services because Awdl isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE)};
  }

  if (IsDiscoveringLocked(service_id)) {
    LOG(INFO) << "Refusing to start discovery of Awdl services because another "
                 "discovery is already in-progress.";
    return {Error(OperationResultCode::CLIENT_AWDL_DUPLICATE_DISCOVERING)};
  }

  std::string service_type = Utils::GenerateServiceType(
      absl::StrCat(service_id, kAwdlServiceIdSuffixForServiceType));
  bool ret =
      medium_.StartDiscovery(service_id, service_type, std::move(callback));
  if (!ret) {
    LOG(INFO) << "Failed to start discovery of Awdl services.";
    return {
        Error(OperationResultCode::CONNECTIVITY_AWDL_START_DISCOVERY_FAILURE)};
  }

  LOG(INFO) << "Turned on Awdl discovering with service_id=" << service_id;
  // Mark the fact that we're currently performing a Awdl discovering.
  discovering_info_.Add(service_id);
  return {true};
}

bool Awdl::StopDiscovery(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (!IsDiscoveringLocked(service_id)) {
    LOG(INFO) << "Can't turn off Awdl discovering because we never started "
                 "discovering.";
    return false;
  }

  std::string service_type = Utils::GenerateServiceType(
      absl::StrCat(service_id, kAwdlServiceIdSuffixForServiceType));
  LOG(INFO) << "Turned off Awdl discovering with service_id=" << service_id
            << ", service_type=" << service_type;
  bool ret = medium_.StopDiscovery(service_type);
  discovering_info_.Remove(service_id);
  return ret;
}

bool Awdl::IsDiscovering(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsDiscoveringLocked(service_id);
}

bool Awdl::IsDiscoveringLocked(const std::string& service_id) {
  return discovering_info_.Existed(service_id);
}

ErrorOr<bool> Awdl::StartAcceptingConnections(
    const std::string& service_id, const std::string& channel_name,
    AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);
  return InternalStartAcceptingConnections(service_id, channel_name,
                                           std::nullopt, std::move(callback));
}

ErrorOr<bool> Awdl::StartAcceptingConnections(
    const std::string& service_id, const std::string& channel_name,
    const api::PskInfo& psk_info, AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);
  ErrorOr<bool> result = InternalStartAcceptingConnections(
      service_id, channel_name, psk_info, std::move(callback));

  if (result.has_value() && result.value()) {
    listening_info_.Add(service_id, psk_info);
  }

  return result;
}

bool Awdl::StopAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO) << "Unable to stop accepting Awdl connections because "
                 "the service_id is empty.";
    return false;
  }

  const auto& it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    LOG(INFO) << "Can't stop accepting Awdl connections for " << service_id
              << " because it was never started.";
    return false;
  }

  listening_info_.Remove(service_id);

  // Closing the AwdlServerSocket will kick off the suicide of the thread
  // in accept_loops_thread_pool_ that blocks on AwdlServerSocket.accept().
  // That may take some time to complete, but there's no particular reason to
  // wait around for it.
  auto item = server_sockets_.extract(it);

  // Store a handle to the AwdlServerSocket, so we can use it after
  // removing the entry from server_sockets_; making it scoped
  // is a bonus that takes care of deallocation before we leave this method.
  AwdlServerSocket& listening_socket = item.mapped();

  // Regardless of whether or not we fail to close the existing
  // AwdlServerSocket, remove it from server_sockets_ so that it
  // frees up this service for another round.

  // Finally, close the AwdlServerSocket.
  if (!listening_socket.Close().Ok()) {
    LOG(INFO) << "Failed to close Awdl server socket for service_id="
              << service_id;
    return false;
  }

  return true;
}

bool Awdl::IsAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsAcceptingConnectionsLocked(service_id);
}

bool Awdl::IsAcceptingConnectionsLocked(const std::string& service_id) {
  return server_sockets_.find(service_id) != server_sockets_.end();
}

ErrorOr<std::unique_ptr<EndpointChannel>> Awdl::Connect(
    const std::string& service_id, const std::string& channel_name,
    const NsdServiceInfo& service_info, CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  return InternalConnect(service_id, channel_name, service_info, std::nullopt,
                         cancellation_flag);
}

ErrorOr<std::unique_ptr<EndpointChannel>> Awdl::Connect(
    const std::string& service_id, const NsdServiceInfo& service_info,
    const api::PskInfo& psk_info, CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  return InternalConnect(service_id, /*channel_name=*/service_id, service_info,
                         psk_info, cancellation_flag);
}

Awdl::AwdlCredential Awdl::GetCredentials(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  AwdlCredential credential{};
  NsdServiceInfo* service_info = advertising_info_.GetServiceInfo(service_id);
  if (service_info == nullptr || !service_info->IsValid() ||
      service_info->GetServiceName().empty() ||
      service_info->GetServiceType().empty()) {
    return credential;
  }
  credential.service_name = service_info->GetServiceName();
  credential.service_type = service_info->GetServiceType();

  api::PskInfo* psk_info = listening_info_.GetPskInfo(service_id);
  if (psk_info == nullptr) {
    return credential;
  }
  credential.password = psk_info->password;
  return credential;
}

int Awdl::GeneratePort(const std::string& service_id,
                       std::pair<std::int32_t, std::int32_t> port_range) {
  const std::string service_id_hash =
      std::string(Utils::Sha256Hash(service_id, 4));

  std::uint32_t uint_of_service_id_hash =
      service_id_hash[0] << 24 | service_id_hash[1] << 16 |
      service_id_hash[2] << 8 | service_id_hash[3];

  return port_range.first +
         (uint_of_service_id_hash % (port_range.second - port_range.first));
}

ErrorOr<bool> Awdl::InternalStartAcceptingConnections(
    const std::string& service_id, const std::string& channel_name,
    const std::optional<api::PskInfo>& psk_info,
    AcceptedConnectionCallback callback) {
  if (service_id.empty()) {
    LOG(INFO) << "Refusing to start accepting Awdl connections; "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting Awdl connections [service_id="
              << service_id << "]; Awdl not available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE)};
  }

  if (IsAcceptingConnectionsLocked(service_id)) {
    LOG(INFO) << "Refusing to start accepting Awdl connections [service="
              << service_id
              << "]; Awdl server is already in-progress with the same name.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_AWDL_CONNECTION_REQUEST)};
  }

  auto port_range = medium_.GetDynamicPortRange();
  // Generate an exact port here on server socket; if platform doesn't provide
  // range of port then assign 0 to let platform decide it.
  int port = 0;
  if (port_range.has_value() &&
      (port_range->first > 0 && port_range->first <= 65535 &&
       port_range->second > 0 && port_range->second <= 65535 &&
       port_range->first <= port_range->second)) {
    port = GeneratePort(service_id, port_range.value());
  }
  AwdlServerSocket server_socket =
      psk_info.has_value() ? medium_.ListenForService(*psk_info, port)
                           : medium_.ListenForService(port);
  if (!server_socket.IsValid()) {
    LOG(INFO) << "Failed to start accepting Awdl connections for service_id="
              << service_id;
    return {Error(
        OperationResultCode::CLIENT_CANCELLATION_AWDL_SERVER_SOCKET_CREATION)};
  }

  // Mark the fact that there's an in-progress Awdl server accepting
  // connections.
  auto owned_server_socket =
      server_sockets_.insert({service_id, std::move(server_socket)})
          .first->second;

  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until StopAcceptingConnections() is
  // invoked.
  accept_loops_runner_.Execute(
      "awdl-accept",
      [this, callback = std::move(callback),
       server_socket = std::move(owned_server_socket), service_id, channel_name,
       for_upgrade = psk_info.has_value()]() mutable {
        while (true) {
          AwdlSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            server_socket.Close();
            break;
          }
          LOG(INFO) << "Accepted connection for " << service_id;
          if (callback) {
            LOG(INFO) << "Call back triggered for physical socket.";
            std::unique_ptr<EndpointChannel> channel;
            if (for_upgrade) {
              channel = std::make_unique<AwdlEndpointChannel>(
                  service_id, channel_name, std::move(client_socket), this,
                  /*is_outgoing=*/false);
            } else {
              channel = std::make_unique<AwdlEndpointChannel>(
                  service_id, channel_name, std::move(client_socket));
            }
            callback(service_id, std::move(channel));
          }
        }
      });

  return {true};
}

bool Awdl::IsPcpEnabled() const {
  return NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::kEnableAwdl);
}

ErrorOr<location::nearby::proto::connections::Medium> Awdl::StartPcpAdvertising(
    ClientProxy& client, const PcpAdvertisingParams& params,
    IncomingConnectionCallback on_incoming) {
  LOG(INFO) << "Awdl::StartPcpAdvertising: service=" << params.service_id
            << ": start";
  if (!IsAcceptingConnections(params.service_id)) {
    ErrorOr<bool> awdl_result = StartAcceptingConnections(
        params.service_id, /*channel_name=*/params.local_endpoint_id,
        [client_ptr = &client, device_type = params.device_type,
         on_incoming = std::move(on_incoming)](
            const std::string& service_id,
            std::unique_ptr<EndpointChannel> channel) {
          if (!on_incoming) {
            channel->Close();
            return;
          }
          ByteArray remote_service_name_byte{channel->GetName()};
          on_incoming(client_ptr, std::move(remote_service_name_byte),
                      std::move(channel),
                      location::nearby::proto::connections::Medium::AWDL,
                      device_type);
        });
    if (awdl_result.has_error()) {
      LOG(WARNING)
          << "In Awdl::StartPcpAdvertising("
          << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
          << "), client=" << client.GetClientId()
          << " failed to start listening for incoming Awdl connections "
             "to service_id="
          << params.service_id;
      return {Error(awdl_result.error().operation_result_code().value())};
    }
    LOG(INFO) << "In Awdl::StartPcpAdvertising("
              << absl::BytesToHexString(
                     params.local_endpoint_info.AsStringView())
              << "), client=" << client.GetClientId()
              << " started listening for incoming Awdl connections "
                 "to service_id = "
              << params.service_id;
  }

  const ByteArray service_id_hash = Utils::Sha256Hash(
      params.service_id, WifiLanServiceInfo::kServiceIdHashLength);
  WifiLanServiceInfo service_info{WifiLanServiceInfo::Version::kV1,
                                  params.pcp,
                                  params.local_endpoint_id,
                                  service_id_hash,
                                  params.local_endpoint_info,
                                  ByteArray{},
                                  params.web_rtc_state};
  NsdServiceInfo nsd_service_info(service_info);
  if (!nsd_service_info.IsValid()) {
    LOG(WARNING) << "In Awdl::StartPcpAdvertising("
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "), client=" << client.GetClientId()
                 << " failed to generate WifiLanServiceInfo {version="
                 << static_cast<int>(WifiLanServiceInfo::Version::kV1)
                 << ", pcp=" << static_cast<int>(params.pcp)
                 << ", endpoint_id=" << params.local_endpoint_id
                 << ", service_id_hash="
                 << absl::BytesToHexString(service_id_hash.AsStringView())
                 << ", endpoint_info="
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "}.";
    StopAcceptingConnections(params.service_id);
    return {Error(OperationResultCode::NEARBY_AWDL_ADVERTISE_TO_BYTES_FAILURE)};
  }
  LOG(INFO) << "In Awdl::StartPcpAdvertising("
            << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
            << "), client=" << client.GetClientId()
            << " generated WifiLanServiceInfo "
            << nsd_service_info.GetServiceName()
            << " with service_id=" << params.service_id;

  ErrorOr<bool> awdl_result =
      StartAdvertising(params.service_id, nsd_service_info);
  if (awdl_result.has_error()) {
    LOG(INFO) << "In Awdl::StartPcpAdvertising("
              << absl::BytesToHexString(
                     params.local_endpoint_info.AsStringView())
              << "), client=" << client.GetClientId()
              << " couldn't advertise with WifiLanServiceInfo "
              << nsd_service_info.GetServiceName();
    StopAcceptingConnections(params.service_id);
    return {Error(awdl_result.error().operation_result_code().value())};
  }
  LOG(INFO) << "In Awdl::StartPcpAdvertising("
            << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
            << "), client=" << client.GetClientId()
            << " advertised with WifiLanServiceInfo "
            << nsd_service_info.GetServiceName();
  return {location::nearby::proto::connections::Medium::AWDL};
}

void Awdl::StopPcpAdvertising(ClientProxy& client) {
  if (!IsPcpEnabled()) {
    return;
  }
  StopAdvertising(client.GetAdvertisingServiceId());
  StopAcceptingConnections(client.GetAdvertisingServiceId());
}

ConnectResult Awdl::ConnectToEndpoint(ClientProxy& client,
                                      DiscoveredEndpoint& endpoint) {
  const auto* awdl_info = std::get_if<AwdlEndpointInfo>(&endpoint.medium_info);
  if (awdl_info == nullptr) {
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::AWDL,
        .status = {Status::kError},
    };
  }
  LOG(INFO) << "Client " << client.GetClientId()
            << " is attempting to connect to endpoint(id="
            << endpoint.endpoint_id << ") over Awdl.";
  std::shared_ptr<CancellationFlag> cancellation_flag =
      client.GetCancellationFlag(endpoint.endpoint_id);
  ErrorOr<std::unique_ptr<EndpointChannel>> channel_result =
      Connect(endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
              awdl_info->service_info, cancellation_flag.get());
  if (channel_result.has_error()) {
    LOG(ERROR) << "In Awdl::ConnectToEndpoint(), failed to connect to service "
               << awdl_info->service_info.GetServiceName()
               << " for endpoint(id=" << endpoint.endpoint_id << ").";
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::AWDL,
        .status = {Status::kWifiLanError},
        .operation_result_code =
            channel_result.error().operation_result_code().value_or(
                OperationResultCode::DETAIL_UNKNOWN),
    };
  }
  LOG(INFO) << "Client " << client.GetClientId()
            << " created Awdl endpoint channel to endpoint(id="
            << endpoint.endpoint_id << ").";
  return ConnectResult{
      .medium = location::nearby::proto::connections::Medium::AWDL,
      .status = {Status::kSuccess},
      .operation_result_code = OperationResultCode::DETAIL_SUCCESS,
      .endpoint_channel = std::move(channel_result.value()),
  };
}

ErrorOr<std::unique_ptr<EndpointChannel>> Awdl::InternalConnect(
    const std::string& service_id, const std::string& channel_name,
    const NsdServiceInfo& service_info,
    const std::optional<api::PskInfo>& psk_info,
    CancellationFlag* cancellation_flag) {
  if (service_id.empty()) {
    LOG(INFO) << "Refusing to create client Awdl socket because "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client Awdl socket [service_id=" << service_id
              << "]; Awdl isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_AWDL_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(INFO) << "Can't create client Awdl socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_AWDL_OUTGOING_CONNECTION)};
  }

  if (service_info.GetServiceName().empty() ||
      service_info.GetServiceType().empty()) {
    LOG(INFO) << "Can't create client Awdl socket due to invalid service "
                 "information.";
    return {Error(OperationResultCode::CONNECTIVITY_AWDL_INVALID_CREDENTIAL)};
  }

  AwdlSocket socket =
      psk_info.has_value()
          ? medium_.ConnectToService(service_info, *psk_info, cancellation_flag)
          : medium_.ConnectToService(service_info, cancellation_flag);
  if (!socket.IsValid()) {
    LOG(INFO) << "Failed to Connect via Awdl [service_id=" << service_id << "]";
    return {Error(
        OperationResultCode::CONNECTIVITY_AWDL_CLIENT_SOCKET_CREATION_FAILURE)};
  }

  LOG(INFO) << "Successfully connected via Awdl [service_id=" << service_id
            << "]";
  std::unique_ptr<EndpointChannel> channel;
  if (psk_info.has_value()) {
    channel = std::make_unique<AwdlEndpointChannel>(service_id, channel_name,
                                                    std::move(socket), this,
                                                    /*is_outgoing=*/true);
  } else {
    channel = std::make_unique<AwdlEndpointChannel>(service_id, channel_name,
                                                    std::move(socket));
  }
  return std::move(channel);
}

std::unique_ptr<BwuHandler> Awdl::CreateBwuHandler(
    BwuHandler::IncomingConnectionCallback incoming_connection_callback) {
  return std::make_unique<AwdlBwuHandler>(
      this, std::move(incoming_connection_callback));
}

std::unique_ptr<AwdlInterface> CreateAwdl() {
  return std::make_unique<Awdl>();
}

}  // namespace nearby::connections
