// Copyright 2020-2021 Google LLC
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

#include "connections/implementation/pcp_manager.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/strings/string_view.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/injected_bluetooth_device_store.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/p2p_cluster_pcp_handler.h"
#include "connections/implementation/p2p_point_to_point_pcp_handler.h"
#include "connections/implementation/p2p_star_pcp_handler.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_handler.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/params.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "connections/v3/listeners.h"
#include "internal/interop/device.h"
#include "internal/platform/logging.h"

namespace nearby {
namespace connections {

PcpManager::PcpManager(
    Mediums& mediums, EndpointChannelManager& channel_manager,
    EndpointManager& endpoint_manager, BwuManager& bwu_manager,
    InjectedBluetoothDeviceStore& injected_bluetooth_device_store) {
  handlers_[Pcp::kP2pCluster] = std::make_unique<P2pClusterPcpHandler>(
      &mediums, &endpoint_manager, &channel_manager, &bwu_manager,
      injected_bluetooth_device_store);
  handlers_[Pcp::kP2pStar] = std::make_unique<P2pStarPcpHandler>(
      mediums, endpoint_manager, channel_manager, bwu_manager,
      injected_bluetooth_device_store);
  handlers_[Pcp::kP2pPointToPoint] =
      std::make_unique<P2pPointToPointPcpHandler>(
          mediums, endpoint_manager, channel_manager, bwu_manager,
          injected_bluetooth_device_store);
}

void PcpManager::DisconnectFromEndpointManager() {
  if (shutdown_.Set(true)) return;
  for (auto& item : handlers_) {
    if (!item.second) continue;
    item.second->DisconnectFromEndpointManager();
  }
}

PcpManager::~PcpManager() {
  LOG(INFO) << "Initiating shutdown of PcpManager.";
  DisconnectFromEndpointManager();
  LOG(INFO) << "PcpManager has shut down.";
}

Status PcpManager::StartAdvertising(
    ClientProxy* client, const std::string& service_id,
    const AdvertisingOptions& advertising_options,
    const ConnectionRequestInfo& info) {
  if (!SetCurrentPcpHandler(advertising_options.strategy)) {
    return {Status::kError};
  }

  client->SetWebRtcNonCellular(GetWebRtcNonCellular(
      advertising_options.CompatibleOptions().allowed.GetMediums(true)));

  PcpHandler* handler = current_;
  Status status =
      handler->StartAdvertising(client, service_id, advertising_options, info);
  if (status.Ok()) {
    advertising_handler_by_client_.insert_or_assign(client->GetClientId(),
                                                    handler);
  }
  return status;
}

void PcpManager::StopAdvertising(ClientProxy* client) {
  PcpHandler* handler = current_;
  if (auto it = advertising_handler_by_client_.find(client->GetClientId());
      it != advertising_handler_by_client_.end()) {
    handler = it->second;
    advertising_handler_by_client_.erase(it);
  }
  if (handler) {
    handler->StopAdvertising(client);
  }
}

Status PcpManager::StartDiscovery(ClientProxy* client,
                                  const std::string& service_id,
                                  const DiscoveryOptions& discovery_options,
                                  DiscoveryListener listener) {
  if (!SetCurrentPcpHandler(discovery_options.strategy)) {
    return {Status::kError};
  }

  PcpHandler* handler = current_;
  Status status = handler->StartDiscovery(client, service_id, discovery_options,
                                          std::move(listener));
  if (status.Ok()) {
    discovering_handler_by_client_.insert_or_assign(client->GetClientId(),
                                                    handler);
  }
  return status;
}

void PcpManager::StopDiscovery(ClientProxy* client) {
  PcpHandler* handler = current_;
  if (auto it = discovering_handler_by_client_.find(client->GetClientId());
      it != discovering_handler_by_client_.end()) {
    handler = it->second;
    discovering_handler_by_client_.erase(it);
  }
  if (handler) {
    handler->StopDiscovery(client);
  }
}

std::pair<Status, std::vector<ConnectionInfoVariant>>
PcpManager::StartListeningForIncomingConnections(
    ClientProxy* client, absl::string_view service_id,
    v3::ConnectionListener listener,
    const v3::ConnectionListeningOptions& options) {
  if (shutdown_) return {{Status::kOutOfOrderApiCall}, {}};
  if (!SetCurrentPcpHandler(options.strategy)) {
    return {{Status::kError}, {}};
  }
  PcpHandler* handler = current_;
  auto result = handler->StartListeningForIncomingConnections(
      client, service_id, options, std::move(listener));
  if (result.first.Ok()) {
    listening_handler_by_client_.insert_or_assign(client->GetClientId(),
                                                  handler);
  }
  return result;
}

void PcpManager::StopListeningForIncomingConnections(ClientProxy* client) {
  PcpHandler* handler = current_;
  if (auto it = listening_handler_by_client_.find(client->GetClientId());
      it != listening_handler_by_client_.end()) {
    handler = it->second;
    listening_handler_by_client_.erase(it);
  }
  if (handler) {
    handler->StopListeningForIncomingConnections(client);
  }
}

void PcpManager::InjectEndpoint(ClientProxy* client,
                                const std::string& service_id,
                                const OutOfBandConnectionMetadata& metadata) {
  if (current_) {
    current_->InjectEndpoint(client, service_id, metadata);
  }
}

Status PcpManager::RequestConnection(
    ClientProxy* client, const std::string& endpoint_id,
    const ConnectionRequestInfo& info,
    const ConnectionOptions& connection_options) {
  if (!current_) {
    return {Status::kOutOfOrderApiCall};
  }

  client->SetWebRtcNonCellular(
      GetWebRtcNonCellular(connection_options.GetMediums()));

  return current_->RequestConnection(client, endpoint_id, info,
                                     connection_options);
}

Status PcpManager::RequestConnectionV3(
    ClientProxy* client, const NearbyDevice& remote_device,
    const ConnectionRequestInfo& info,
    const ConnectionOptions& connection_options) {
  // TODO(b/300174495): Add test coverage for when |current_| is nullptr.
  if (!current_) {
    return {Status::kOutOfOrderApiCall};
  }

  return current_->RequestConnectionV3(client, remote_device, info,
                                       connection_options);
}

Status PcpManager::AcceptConnection(ClientProxy* client,
                                    const std::string& endpoint_id,
                                    PayloadListener payload_listener) {
  if (!current_) {
    return {Status::kOutOfOrderApiCall};
  }

  return current_->AcceptConnection(client, endpoint_id,
                                    std::move(payload_listener));
}

Status PcpManager::RejectConnection(ClientProxy* client,
                                    const std::string& endpoint_id) {
  if (!current_) {
    return {Status::kOutOfOrderApiCall};
  }

  return current_->RejectConnection(client, endpoint_id);
}

void PcpManager::CancelPendingConnections(ClientProxy* absl_nonnull client) {
  const std::int64_t client_id = client->GetClientId();
  advertising_handler_by_client_.erase(client_id);
  discovering_handler_by_client_.erase(client_id);
  listening_handler_by_client_.erase(client_id);
  for (auto& item : handlers_) {
    if (!item.second) continue;
    item.second->CancelPendingConnections(client);
  }
}

Status PcpManager::UpdateAdvertisingOptions(
    ClientProxy* client, absl::string_view service_id,
    const AdvertisingOptions& advertising_options) {
  PcpHandler* handler = current_;
  if (auto it = advertising_handler_by_client_.find(client->GetClientId());
      it != advertising_handler_by_client_.end()) {
    handler = it->second;
  }
  if (!handler) {
    return {Status::kOutOfOrderApiCall};
  }
  return handler->UpdateAdvertisingOptions(client, service_id,
                                           advertising_options);
}

Status PcpManager::UpdateDiscoveryOptions(
    ClientProxy* client, absl::string_view service_id,
    const DiscoveryOptions& discovery_options) {
  PcpHandler* handler = current_;
  if (auto it = discovering_handler_by_client_.find(client->GetClientId());
      it != discovering_handler_by_client_.end()) {
    handler = it->second;
  }
  if (!handler) {
    return {Status::kOutOfOrderApiCall};
  }
  return handler->UpdateDiscoveryOptions(client, service_id, discovery_options);
}

bool PcpManager::SetCurrentPcpHandler(Strategy strategy) {
  current_ = GetPcpHandler(StrategyToPcp(strategy));

  if (!current_) {
    LOG(ERROR) << "Failed to set current PCP handler: strategy="
               << strategy.GetName();
  }

  return current_;
}

PcpHandler* PcpManager::GetPcpHandler(Pcp pcp) const {
  auto item = handlers_.find(pcp);
  return item != handlers_.end() ? item->second.get() : nullptr;
}

bool PcpManager::GetWebRtcNonCellular(const std::vector<Medium>& mediums) {
  for (const auto& medium : mediums) {
    if (medium == Medium::WEB_RTC_NON_CELLULAR) {
      return true;
    }
  }
  return false;
}

}  // namespace connections
}  // namespace nearby
