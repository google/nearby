// Copyright 2020 Google LLC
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

#include "connections/implementation/mediums/wifi_lan.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/strings/escaping.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/mediums/wifi_lan_bwu_handler.h"
#include "connections/implementation/mediums/wifi_lan_endpoint_channel.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/implementation/wifi_lan_service_info.h"
#include "connections/status.h"
#include "internal/interop/device.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/exception.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/upgrade_address_info.h"
#include "internal/platform/logging.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/service_address.h"
#include "internal/platform/wifi_lan.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

namespace {
using location::nearby::proto::connections::OperationResultCode;

WifiLan::AcceptedConnectionCallback MakeAcceptedConnectionCallback(
    ClientProxy& client, std::string local_endpoint_id,
    NearbyDevice::Type device_type,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  return [client_ptr = &client,
          local_endpoint_id = std::move(local_endpoint_id), device_type,
          on_incoming = std::move(on_incoming)](const std::string& service_id,
                                                WifiLanSocket socket) {
    auto channel = std::make_unique<WifiLanEndpointChannel>(
        service_id, /*channel_name=*/local_endpoint_id, socket);
    ByteArray remote_service_name_byte{local_endpoint_id};
    on_incoming(client_ptr, std::move(remote_service_name_byte),
                std::move(channel),
                location::nearby::proto::connections::Medium::WIFI_LAN,
                device_type);
  };
}
}  // namespace

WifiLan::~WifiLan() {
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

bool WifiLan::IsAvailable() const {
  absl::MutexLock lock(mutex_);

  return IsAvailableLocked();
}

bool WifiLan::IsAvailableLocked() const { return medium_.IsValid(); }

ErrorOr<bool> WifiLan::StartAdvertising(const std::string& service_id,
                                        NsdServiceInfo& nsd_service_info,
                                        AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't turn on WifiLan advertising. WifiLan is not available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_LAN_NOT_AVAILABLE)};
  }

  if (!nsd_service_info.IsValid()) {
    LOG(INFO)
        << "Refusing to turn on WifiLan advertising. nsd_service_info is not "
           "valid.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_NSD_NOT_AVAILABLE)};
  }

  if (IsAdvertisingLocked(service_id)) {
    LOG(INFO)
        << "Failed to WifiLan advertise because we're already advertising.";
    return {Error(OperationResultCode::CLIENT_WIFI_LAN_DUPLICATE_ADVERTISING)};
  }
  nsd_service_info.SetServiceType(Utils::GenerateServiceType(service_id));
  const auto& it = server_sockets_.find(service_id);
  std::string mdns_service_name = nsd_service_info.GetServiceName();
  int port = 0;
  if (it != server_sockets_.end()) {
    port = it->second.GetPort();
  } else {
    if (!mdns_service_name.empty() &&
        mdns_service_name == last_mdns_service_name_) {
      VLOG(1) << __func__
              << " reusing server port number: " << last_server_port_;
      port = last_server_port_;
    }
    ErrorOr<int> port_result = StartAcceptingConnectionsLocked(
        service_id, port, std::move(callback));
    if (port_result.has_error()) {
      return {port_result.error()};
    }
    port = port_result.value();
  }
  nsd_service_info.SetPort(port);
  if (!medium_.StartAdvertising(nsd_service_info)) {
    LOG(INFO) << "Failed to turn on WifiLan advertising with nsd_service_info="
              << &nsd_service_info
              << ", service_name=" << nsd_service_info.GetServiceName()
              << ", service_id=" << service_id;
    StopAcceptingConnectionsLocked(service_id);
    return {Error(
        OperationResultCode::CONNECTIVITY_WIFI_LAN_START_ADVERTISING_FAILURE)};
  }
  last_mdns_service_name_ = std::move(mdns_service_name);
  last_server_port_ = port;

  LOG(INFO) << "Turned on WifiLan advertising with nsd_service_info="
            << &nsd_service_info
            << ", service_name=" << nsd_service_info.GetServiceName()
            << ", service_id=" << service_id;
  advertising_info_.Add(service_id, std::move(nsd_service_info));
  return {true};
}

bool WifiLan::StopAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (!IsAdvertisingLocked(service_id)) {
    LOG(INFO) << "Can't turn off WifiLan advertising; it is already off";
    return false;
  }

  LOG(INFO) << "Turned off WifiLan advertising with service_id=" << service_id;
  bool ret =
      medium_.StopAdvertising(*advertising_info_.GetServiceInfo(service_id));
  // Reset our bundle of advertising state to mark that we're no longer
  // advertising for specific service_id.
  advertising_info_.Remove(service_id);
  return ret;
}

bool WifiLan::IsAdvertising(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  return IsAdvertisingLocked(service_id);
}

bool WifiLan::IsAdvertisingLocked(const std::string& service_id) {
  return advertising_info_.Existed(service_id);
}

ErrorOr<bool> WifiLan::StartDiscovery(const std::string& service_id,
                                      DiscoveredServiceCallback callback) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to start WifiLan discovering with empty service_id.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO)
        << "Can't discover WifiLan services because WifiLan isn't available.";
    return {Error(
        OperationResultCode::MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }

  if (IsDiscoveringLocked(service_id)) {
    LOG(INFO)
        << "Refusing to start discovery of WifiLan services because another "
           "discovery is already in-progress.";
    return {Error(OperationResultCode::CLIENT_WIFI_LAN_DUPLICATE_DISCOVERING)};
  }

  std::string service_type = Utils::GenerateServiceType(service_id);
  bool ret =
      medium_.StartDiscovery(service_id, service_type, std::move(callback));
  if (!ret) {
    LOG(INFO) << "Failed to start discovery of WifiLan services.";
    return {Error(
        OperationResultCode::CONNECTIVITY_WIFI_LAN_START_DISCOVERY_FAILURE)};
  }

  LOG(INFO) << "Turned on WifiLan discovering with service_id=" << service_id;
  // Mark the fact that we're currently performing a WifiLan discovering.
  discovering_info_.Add(service_id);
  return {true};
}

bool WifiLan::StopDiscovery(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  if (!IsDiscoveringLocked(service_id)) {
    LOG(INFO) << "Can't turn off WifiLan discovering because we never started "
                 "discovering.";
    return false;
  }

  std::string service_type = Utils::GenerateServiceType(service_id);
  LOG(INFO) << "Turned off WifiLan discovering with service_id=" << service_id
            << ", service_type=" << service_type;
  bool ret = medium_.StopDiscovery(service_type);
  discovering_info_.Remove(service_id);
  return ret;
}

bool WifiLan::IsDiscovering(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsDiscoveringLocked(service_id);
}

bool WifiLan::IsDiscoveringLocked(const std::string& service_id) {
  return discovering_info_.Existed(service_id);
}

ErrorOr<int> WifiLan::StartAcceptingConnectionsLocked(
    const std::string& service_id, int port,
    AcceptedConnectionCallback callback) {
  auto port_range = medium_.GetDynamicPortRange();
  // Generate an exact port here on server socket; if platform doesn't provide
  // range of port then assign 0 to let platform decide it.
  if (port_range.has_value() &&
      (port_range->first > 0 && port_range->first <= 65535 &&
       port_range->second > 0 && port_range->second <= 65535 &&
       port_range->first <= port_range->second)) {
    port = GeneratePort(service_id, port_range.value());
  }
  WifiLanServerSocket server_socket = medium_.ListenForService(port);
  if (!server_socket.IsValid()) {
    LOG(INFO) << "Failed to start accepting WifiLan connections for service_id="
              << service_id;
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_WIFI_LAN_SERVER_SOCKET_CREATION)};
  }

  // Mark the fact that there's an in-progress WifiLan server accepting
  // connections.
  auto owned_server_socket =
      server_sockets_.insert({service_id, std::move(server_socket)})
          .first->second;

  port = owned_server_socket.GetPort();
  // Start the accept loop on a dedicated thread - this stays alive and
  // listening for new incoming connections until StopAcceptingConnections() is
  // invoked.
  accept_loops_runner_.Execute(
      "wifi-lan-accept", [callback = std::move(callback),
                          server_socket = std::move(owned_server_socket),
                          service_id]() mutable {
        while (true) {
          WifiLanSocket client_socket = server_socket.Accept();
          if (!client_socket.IsValid()) {
            server_socket.Close();
            break;
          }
          LOG(INFO) << "Accepted connection for " << service_id;
          bool callback_called = false;
          if (callback && !callback_called) {
            LOG(INFO) << "Call back triggered for physical socket.";
            callback(service_id, std::move(client_socket));
          }
        }
      });

  return {port};
}

ErrorOr<bool> WifiLan::StartAcceptingConnections(
    const std::string& service_id, AcceptedConnectionCallback callback) {
  absl::MutexLock lock(mutex_);

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to start accepting WifiLan connections; "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't start accepting WifiLan connections [service_id="
              << service_id << "]; WifiLan not available.";
    return {Error(
        OperationResultCode::MEDIUM_UNAVAILABLE_WIFI_AWARE_NOT_AVAILABLE)};
  }

  if (IsAcceptingConnectionsLocked(service_id)) {
    LOG(INFO) << "Refusing to start accepting WifiLan connections [service="
              << service_id
              << "]; WifiLan server is already in-progress with the same name.";
    return {Error(OperationResultCode::
                      CLIENT_DUPLICATE_ACCEPTING_LAN_CONNECTION_REQUEST)};
  }
  ErrorOr<int> port = StartAcceptingConnectionsLocked(service_id, /*port=*/0,
                                                      std::move(callback))
                          .has_error();
  if (port.has_error()) {
    return {port.error()};
  }
  return {true};
}

bool WifiLan::StopAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);

  return StopAcceptingConnectionsLocked(service_id);
}

bool WifiLan::StopAcceptingConnectionsLocked(const std::string& service_id) {
  if (service_id.empty()) {
    LOG(INFO) << "Unable to stop accepting WifiLan connections because "
                 "the service_id is empty.";
    return false;
  }

  const auto& it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    LOG(INFO) << "Can't stop accepting WifiLan connections for " << service_id
              << " because it was never started.";
    return false;
  }

  // Closing the WifiLanServerSocket will kick off the suicide of the thread
  // in accept_loops_thread_pool_ that blocks on WifiLanServerSocket.accept().
  // That may take some time to complete, but there's no particular reason to
  // wait around for it.
  auto item = server_sockets_.extract(it);
  // ### Note: service_id should no longer be used after this as it was passed
  // as a reference to the key in the server_sockets_ map.  It is still
  // available as item.key().

  // Store a handle to the WifiLanServerSocket, so we can use it after
  // removing the entry from server_sockets_; making it scoped
  // is a bonus that takes care of deallocation before we leave this method.
  WifiLanServerSocket& listening_socket = item.mapped();

  // Regardless of whether or not we fail to close the existing
  // WifiLanServerSocket, remove it from server_sockets_ so that it
  // frees up this service for another round.

  // Finally, close the WifiLanServerSocket.
  if (!listening_socket.Close().Ok()) {
    LOG(INFO) << "Failed to close WifiLan server socket for service_id="
              << item.key();
    return false;
  }

  return true;
}

bool WifiLan::IsAcceptingConnections(const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  return IsAcceptingConnectionsLocked(service_id);
}

bool WifiLan::IsAcceptingConnectionsLocked(const std::string& service_id) {
  return server_sockets_.find(service_id) != server_sockets_.end();
}

ErrorOr<location::nearby::proto::connections::Medium>
WifiLan::StartPcpAdvertising(
    ClientProxy& client, const PcpAdvertisingParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  LOG(INFO) << "WifiLan::StartPcpAdvertising: service=" << params.service_id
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
  NsdServiceInfo nsd_service_info(service_info);
  if (!nsd_service_info.IsValid()) {
    LOG(WARNING) << "In WifiLan::StartPcpAdvertising("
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
    return {
        Error(OperationResultCode::NEARBY_WIFI_LAN_ADVERTISE_TO_BYTES_FAILURE)};
  }
  LOG(INFO) << "In WifiLan::StartPcpAdvertising("
            << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
            << "), client=" << client.GetClientId()
            << " generated WifiLanServiceInfo "
            << nsd_service_info.GetServiceName()
            << " with service_id=" << params.service_id;

  ErrorOr<bool> wifi_lan_result = StartAdvertising(
      params.service_id, nsd_service_info,
      MakeAcceptedConnectionCallback(client, params.local_endpoint_id,
                                     params.device_type,
                                     std::move(on_incoming)));
  if (wifi_lan_result.has_error()) {
    LOG(WARNING) << "In WifiLan::StartPcpAdvertising("
                 << absl::BytesToHexString(
                        params.local_endpoint_info.AsStringView())
                 << "), client=" << client.GetClientId()
                 << " couldn't advertise with WifiLanServiceInfo "
                 << nsd_service_info.GetServiceName();
    return {Error(wifi_lan_result.error().operation_result_code().value())};
  }
  VLOG(1) << "In WifiLan::StartPcpAdvertising("
          << absl::BytesToHexString(params.local_endpoint_info.AsStringView())
          << "), client=" << client.GetClientId()
          << " advertised with WifiLanServiceInfo "
          << nsd_service_info.GetServiceName();
  return {location::nearby::proto::connections::Medium::WIFI_LAN};
}

void WifiLan::StopPcpAdvertising(ClientProxy& client) {
  StopAdvertising(client.GetAdvertisingServiceId());
  StopAcceptingConnections(client.GetAdvertisingServiceId());
}

std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
WifiLan::StartPcpListening(
    ClientProxy& client, const PcpListeningParams& params,
    absl_nonnull IncomingConnectionCallback on_incoming) {
  CHECK(on_incoming != nullptr);
  if (IsAcceptingConnections(params.service_id)) {
    return std::nullopt;
  }
  ErrorOr<bool> wifi_lan_result = StartAcceptingConnections(
      params.service_id,
      MakeAcceptedConnectionCallback(client, params.local_endpoint_id,
                                     params.options.listening_endpoint_type,
                                     std::move(on_incoming)));
  if (wifi_lan_result.has_error()) {
    OperationResultCode result_code =
        wifi_lan_result.error().operation_result_code().value_or(
            OperationResultCode::DETAIL_UNKNOWN);
    LOG(WARNING)
        << "Failed to start listening for incoming connections on wifi_lan for "
           "service_id="
        << params.service_id << ", result_code=" << result_code;
    return ErrorOr<location::nearby::proto::connections::Medium>{
        Error(result_code)};
  }
  return ErrorOr<location::nearby::proto::connections::Medium>{
      location::nearby::proto::connections::Medium::WIFI_LAN};
}

void WifiLan::StopPcpListening(ClientProxy& client) {
  const std::string service_id =
      client.GetListeningForIncomingConnectionsServiceId();
  if (IsAcceptingConnections(service_id)) {
    if (!StopAcceptingConnections(service_id)) {
      LOG(WARNING) << "Unable to stop wifi lan from accepting connections.";
    }
  }
}

namespace {

void OnPcpServiceDiscovered(ClientProxy* client_ptr, Pcp pcp,
                            const PcpDiscoveryCallbacks& callbacks,
                            const std::string& service_id,
                            NsdServiceInfo service_info) {
  if (!client_ptr->IsDiscovering()) {
    LOG(WARNING) << "Skipping discovery of NsdServiceInfo "
                 << service_info.GetServiceName()
                 << " because we are no longer discovering.";
    return;
  }
  WifiLanServiceInfo wifi_lan_service_info(service_info);
  if (!IsRecognizedWifiServiceEndpoint(service_id, pcp,
                                       wifi_lan_service_info)) {
    return;
  }
  VLOG(1) << "Found NsdServiceInfo " << service_info.GetServiceName()
          << " (with endpoint_id=" << wifi_lan_service_info.GetEndpointId()
          << " and endpoint_info="
          << absl::BytesToHexString(
                 wifi_lan_service_info.GetEndpointInfo().AsStringView())
          << ").";
  callbacks.on_endpoint_found(
      client_ptr,
      std::make_shared<DiscoveredEndpoint>(
          wifi_lan_service_info.GetEndpointId(),
          wifi_lan_service_info.GetEndpointInfo(), service_id,
          location::nearby::proto::connections::Medium::WIFI_LAN,
          wifi_lan_service_info.GetWebRtcState(),
          WifiLanEndpointInfo{
              .service_info = std::move(service_info),
          }));
}

void OnPcpServiceLost(ClientProxy* client_ptr, Pcp pcp,
                      const PcpDiscoveryCallbacks& callbacks,
                      const std::string& service_id,
                      const NsdServiceInfo& service_info) {
  if (!client_ptr->IsDiscovering()) {
    LOG(WARNING) << "Ignoring lost NsdServiceInfo "
                 << service_info.GetServiceName()
                 << " because we are no longer discovering.";
    return;
  }
  WifiLanServiceInfo wifi_lan_service_info(service_info);
  if (!IsRecognizedWifiServiceEndpoint(service_id, pcp,
                                       wifi_lan_service_info)) {
    return;
  }
  VLOG(1) << "Lost NsdServiceInfo " << service_info.GetServiceName()
          << " (with endpoint_id=" << wifi_lan_service_info.GetEndpointId()
          << " and endpoint_info="
          << absl::BytesToHexString(
                 wifi_lan_service_info.GetEndpointInfo().AsStringView())
          << ").";
  callbacks.on_endpoint_lost(
      client_ptr,
      DiscoveredEndpoint{
          wifi_lan_service_info.GetEndpointId(),
          wifi_lan_service_info.GetEndpointInfo(),
          service_id,
          location::nearby::proto::connections::Medium::WIFI_LAN,
          WebRtcState::kUndefined,
      });
}

}  // namespace

std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
WifiLan::StartPcpDiscovery(ClientProxy& client,
                           const PcpDiscoveryParams& params,
                           PcpDiscoveryCallbacks callbacks) {
  CHECK(callbacks.on_endpoint_found != nullptr);
  CHECK(callbacks.on_endpoint_lost != nullptr);
  CHECK(callbacks.post_task != nullptr);
  auto shared_callbacks =
      std::make_shared<const PcpDiscoveryCallbacks>(std::move(callbacks));
  ErrorOr<bool> result = StartDiscovery(
      params.service_id,
      {
          .service_discovered_cb =
              [client_ptr = &client, pcp = params.pcp, shared_callbacks](
                  NsdServiceInfo service_info, const std::string& service_id) {
                shared_callbacks->post_task(
                    "p2p-wifi-service-discovered",
                    [client_ptr, pcp, shared_callbacks, service_id,
                     service_info = std::move(service_info)]() mutable {
                      OnPcpServiceDiscovered(client_ptr, pcp, *shared_callbacks,
                                             service_id,
                                             std::move(service_info));
                    });
              },
          .service_lost_cb =
              [client_ptr = &client, pcp = params.pcp, shared_callbacks](
                  NsdServiceInfo service_info, const std::string& service_id) {
                LOG(INFO) << "WifiLan: [LOST, SCHED] service_info="
                          << &service_info
                          << ", service_name=" << service_info.GetServiceName();
                shared_callbacks->post_task(
                    "p2p-wifi-service-lost",
                    [client_ptr, pcp, shared_callbacks, service_id,
                     service_info = std::move(service_info)]() {
                      OnPcpServiceLost(client_ptr, pcp, *shared_callbacks,
                                       service_id, service_info);
                    });
              },
      });
  if (!result.has_error()) {
    LOG(INFO) << "In WifiLan::StartPcpDiscovery(), client="
              << client.GetClientId()
              << " started scanning for Wifi devices for service_id="
              << params.service_id;
    return ErrorOr<location::nearby::proto::connections::Medium>{
        location::nearby::proto::connections::Medium::WIFI_LAN};
  }
  OperationResultCode result_code =
      result.error().operation_result_code().value_or(
          OperationResultCode::DETAIL_UNKNOWN);
  LOG(INFO) << "In WifiLan::StartPcpDiscovery(), client="
            << client.GetClientId()
            << " couldn't start scanning on Wifi for service_id="
            << params.service_id << ", result_code=" << result_code;
  return ErrorOr<location::nearby::proto::connections::Medium>{
      Error(result_code)};
}

void WifiLan::StopPcpDiscovery(ClientProxy& client,
                               absl::string_view service_id) {
  StopDiscovery(std::string(service_id));
}

ConnectResult WifiLan::ConnectToEndpoint(ClientProxy& client,
                                         DiscoveredEndpoint& endpoint) {
  const auto* wifi_lan_info =
      std::get_if<WifiLanEndpointInfo>(&endpoint.medium_info);
  if (wifi_lan_info == nullptr) {
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::WIFI_LAN,
        .status = {Status::kError},
    };
  }
  LOG(INFO) << "Client " << client.GetClientId()
            << " is attempting to connect to endpoint(id="
            << endpoint.endpoint_id << ") over WifiLan.";
  std::shared_ptr<CancellationFlag> cancellation_flag =
      client.GetCancellationFlag(endpoint.endpoint_id);
  ErrorOr<WifiLanSocket> socket_result =
      Connect(endpoint.service_id, wifi_lan_info->service_info,
              cancellation_flag.get());
  if (socket_result.has_error()) {
    LOG(ERROR) << "In WifiLan::ConnectToEndpoint(), failed to connect to "
                  "service "
               << wifi_lan_info->service_info.GetServiceName()
               << " for endpoint(id=" << endpoint.endpoint_id << ").";
    return ConnectResult{
        .medium = location::nearby::proto::connections::Medium::WIFI_LAN,
        .status = {Status::kWifiLanError},
        .operation_result_code =
            socket_result.error().operation_result_code().value_or(
                OperationResultCode::DETAIL_UNKNOWN),
    };
  }
  LOG(INFO) << "In WifiLan::ConnectToEndpoint(), connect to service "
            << " socket=" << &socket_result.value().GetImpl()
            << " for endpoint(id=" << endpoint.endpoint_id << ").";

  auto channel = std::make_unique<WifiLanEndpointChannel>(
      endpoint.service_id, /*channel_name=*/endpoint.endpoint_id,
      socket_result.value());
  LOG(INFO) << "Client " << client.GetClientId()
            << " created WifiLan endpoint channel to endpoint(id="
            << endpoint.endpoint_id << ").";
  return ConnectResult{
      .medium = location::nearby::proto::connections::Medium::WIFI_LAN,
      .status = {Status::kSuccess},
      .operation_result_code = OperationResultCode::DETAIL_SUCCESS,
      .endpoint_channel = std::move(channel),
  };
}

ErrorOr<WifiLanSocket> WifiLan::Connect(const std::string& service_id,
                                        const NsdServiceInfo& service_info,
                                        CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  // Socket to return. To allow for NRVO to work, it has to be a single object.
  WifiLanSocket socket;

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to create client WifiLan socket because "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client WifiLan socket [service_id=" << service_id
              << "]; WifiLan isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_LAN_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(INFO) << "Can't create client WifiLan socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_LAN_OUTGOING_CONNECTION)};
  }

  ExceptionOr<WifiLanSocket> virtual_socket =
      ConnectWithMultiplexSocketLocked(service_id, service_info.GetIPAddress());
  if (virtual_socket.ok()) {
    return virtual_socket.result();
  }

  socket = medium_.ConnectToService(service_info, cancellation_flag);
  if (!socket.IsValid()) {
    LOG(INFO) << "Failed to Connect via WifiLan [service_id=" << service_id
              << "]";
    return {Error(
        OperationResultCode::CONNECTIVITY_LAN_CLIENT_SOCKET_CREATION_FAILURE)};
  } else {
    ExceptionOr<WifiLanSocket> virtual_socket =
        CreateOutgoingMultiplexSocketLocked(socket, service_id,
                                            service_info.GetIPAddress());
    if (virtual_socket.ok()) {
      LOG(INFO) << "Successfully connected via Multiplex WifiLan [service_id="
                << service_id << "]";
      return virtual_socket.result();
    }
  }

  LOG(INFO) << "Successfully connected via WifiLan [service_id=" << service_id
            << "]";
  return socket;
}

ErrorOr<WifiLanSocket> WifiLan::Connect(const std::string& service_id,
                                        const ServiceAddress& service_address,
                                        CancellationFlag* cancellation_flag) {
  absl::MutexLock lock(mutex_);
  // Socket to return. To allow for NRVO to work, it has to be a single object.
  WifiLanSocket socket;

  if (service_id.empty()) {
    LOG(INFO) << "Refusing to create client WifiLan socket because "
                 "service_id is empty.";
    return {Error(OperationResultCode::NEARBY_LOCAL_CLIENT_STATE_WRONG)};
  }

  if (!IsAvailableLocked()) {
    LOG(INFO) << "Can't create client WifiLan socket [service_id=" << service_id
              << "]; WifiLan isn't available.";
    return {Error(OperationResultCode::MEDIUM_UNAVAILABLE_LAN_NOT_AVAILABLE)};
  }

  if (cancellation_flag->Cancelled()) {
    LOG(INFO) << "Can't create client WifiLan socket due to cancel.";
    return {Error(OperationResultCode::
                      CLIENT_CANCELLATION_CANCEL_LAN_OUTGOING_CONNECTION)};
  }

  ExceptionOr<WifiLanSocket> virtual_socket = ConnectWithMultiplexSocketLocked(
      service_id, std::string(service_address.address.begin(),
                              service_address.address.end()));
  if (virtual_socket.ok()) {
    return virtual_socket.result();
  }

  socket = medium_.ConnectToService(service_address, cancellation_flag);
  if (!socket.IsValid()) {
    LOG(INFO) << "Failed to Connect via WifiLan [service_id=" << service_id
              << "], [" << service_address << "]";
    return {Error(
        OperationResultCode::CONNECTIVITY_LAN_CLIENT_SOCKET_CREATION_FAILURE)};
  } else {
    ExceptionOr<WifiLanSocket> virtual_socket =
        CreateOutgoingMultiplexSocketLocked(
            socket, service_id,
            std::string(service_address.address.begin(),
                        service_address.address.end()));
    if (virtual_socket.ok()) {
      LOG(INFO) << "Successfully connected via Multiplex WifiLan [service_id="
                << service_id << "]";
      return virtual_socket.result();
    }
  }

  LOG(INFO) << "Successfully connected via WifiLan [service_id=" << service_id
            << "]";
  return socket;
}

ExceptionOr<WifiLanSocket> WifiLan::ConnectWithMultiplexSocketLocked(
    const std::string& service_id, const std::string& ip_address) {
  return ExceptionOr<WifiLanSocket>(Exception::kFailed);
}

ExceptionOr<WifiLanSocket> WifiLan::CreateOutgoingMultiplexSocketLocked(
    WifiLanSocket& socket, const std::string& service_id,
    const std::string& ip_address) {
  return ExceptionOr<WifiLanSocket>(Exception::kFailed);
}

api::UpgradeAddressInfo WifiLan::GetUpgradeAddressCandidates(
    const std::string& service_id) {
  absl::MutexLock lock(mutex_);
  const auto& it = server_sockets_.find(service_id);
  if (it == server_sockets_.end()) {
    return {};
  }
  return medium_.GetUpgradeAddressCandidates(it->second);
}

int WifiLan::GeneratePort(const std::string& service_id,
                          std::pair<std::int32_t, std::int32_t> port_range) {
  const std::string service_id_hash =
      std::string(Utils::Sha256Hash(service_id, 4));

  std::uint32_t uint_of_service_id_hash =
      service_id_hash[0] << 24 | service_id_hash[1] << 16 |
      service_id_hash[2] << 8 | service_id_hash[3];

  return port_range.first +
         (uint_of_service_id_hash % (port_range.second - port_range.first));
}

std::unique_ptr<BwuHandler> WifiLan::CreateBwuHandler(
    BwuHandler::IncomingConnectionCallback incoming_connection_callback) {
  absl::MutexLock lock(mutex_);
  return std::make_unique<WifiLanBwuHandler>(
      this, std::move(incoming_connection_callback));
}

}  // namespace nearby::connections
