// Copyright 2021-2023 Google LLC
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

#include "connections/implementation/base_pcp_handler.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "securegcm/ukey2_handshake.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/analytics/connection_attempt_metadata_params.h"
#include "connections/implementation/analytics/operation_result_with_medium.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/connections_authentication_transport.h"
#include "connections/implementation/encryption_runner.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/advertisements/advertisement_util.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/mediums/utils.h"
#include "connections/implementation/offline_frames.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/params.h"
#include "connections/status.h"
#include "connections/v3/connection_listening_options.h"
#include "connections/v3/listeners.h"
#include "internal/flags/nearby_flags.h"
#include "internal/interop/authentication_status.h"
#include "internal/interop/device.h"
#include "internal/interop/device_provider.h"
#include "internal/platform/base64_utils.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/bluetooth_connection_info.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancelable_alarm.h"
#include "internal/platform/connection_info.h"
#include "internal/platform/crypto.h"
#include "internal/platform/exception.h"
#include "internal/platform/feature_flags.h"
#include "internal/platform/future.h"
#include "internal/platform/implementation/system_clock.h"
#include "internal/platform/implementation/upgrade_address_info.h"
#include "internal/platform/implementation/wifi.h"
#include "internal/platform/logging.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/prng.h"
#include "internal/platform/runnable.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"
#include "internal/platform/wifi.h"
#include "internal/platform/wifi_aware_connection_info.h"
#include "internal/platform/wifi_lan_connection_info.h"

namespace nearby::connections {

namespace {
using ::location::nearby::connections::ConnectionRequestFrame;
using ::location::nearby::connections::ConnectionResponseFrame;
using ::location::nearby::connections::ConnectionsDevice;
using ::location::nearby::connections::MediumMetadata;
using ::location::nearby::connections::OfflineFrame;
using ::location::nearby::connections::PresenceDevice;
using ::location::nearby::connections::V1Frame;
using ::location::nearby::proto::connections::OperationResultCode;
using ::location::nearby::proto::connections::WifiDirectAuthType;
using ::nearby::analytics::AnalyticsRecorder;
using ::nearby::analytics::OperationResultWithMedium;
using ::securegcm::UKey2Handshake;

constexpr int kEndpointCancelAlarmTimeout = 10;
constexpr int kConnectionTokenLength = 8;

std::string AuthenticationStatusToString(nearby::AuthenticationStatus status) {
  switch (status) {
    case AuthenticationStatus::kUnknown:
      return "unknown";
    case AuthenticationStatus::kSuccess:
      return "success";
    case AuthenticationStatus::kFailure:
      return "failure";
  }
}

// Formats `bytes` the same way as Java's Arrays.toString(byte[]), e.g.
// "[0, 127, -128, -1]". Java bytes are signed, so each byte is converted to
// int8_t rather than relying on the platform-dependent signedness of `char`.
std::string ToJavaByteArrayString(const ByteArray& bytes) {
  return absl::StrCat("[",
                      absl::StrJoin(bytes, ", ",
                                    [](std::string* out, char byte) {
                                      absl::StrAppend(
                                          out, static_cast<int8_t>(byte));
                                    }),
                      "]");
}

// Returns the 8-character connection token that both sides of a connection
// log to analytics, derived from the raw UKEY2 authentication token.
//
// This matches Android's PcpManager#getHashedConnectionToken(), which hashes
// the UTF-8 bytes of Java's Arrays.toString(byte[]) instead of the raw bytes,
// so that both sides of a cross-platform connection (e.g. Windows and Android)
// log the same token.
std::string GetHashedConnectionToken(const ByteArray& token_bytes) {
  return nearby::Base64Utils::Encode(
             Crypto::Sha256(ToJavaByteArrayString(token_bytes)))
      .substr(0, kConnectionTokenLength);
}

}  // namespace

BasePcpHandler::BasePcpHandler(Mediums* mediums,
                               EndpointManager* endpoint_manager,
                               EndpointChannelManager* channel_manager,
                               BwuManager* bwu_manager, Pcp pcp)
    : mediums_(mediums),
      endpoint_manager_(endpoint_manager),
      channel_manager_(channel_manager),
      pcp_(pcp),
      bwu_manager_(bwu_manager) {}

BasePcpHandler::~BasePcpHandler() {
  VLOG(1) << __func__;
  Shutdown();
}

void BasePcpHandler::Shutdown() {
  if (closed_.Set(true)) return;
  LOG(INFO) << "Initiating shutdown of BasePcpHandler(" << strategy_.GetName()
            << ")";
  DisconnectFromEndpointManager();
  // Stop all the ongoing Runnables (as gracefully as possible).
  LOG(INFO) << "BasePcpHandler(" << strategy_.GetName()
            << ") is bringing down executors.";

  serial_executor_.Execute(
      "shutdown-pending-connections", [this]() RUN_ON_PCP_HANDLER_THREAD() {
        active_advertising_client_ids_.clear();
        active_listening_client_ids_.clear();
        active_discovering_client_ids_.clear();
        pending_connections_.clear();
        pending_alarms_.clear();
        endpoint_lost_by_medium_alarms_.clear();
      });
  serial_executor_.Shutdown();

  encryption_runner_.Shutdown();

  // Stop discovery of Bluetooth Classic.
  mediums_->GetBluetoothClassic().StopAllDiscovery();

  alarm_executor_.Shutdown();
  LOG(INFO) << "BasePcpHandler(" << strategy_.GetName() << ") has shut down.";
}

void BasePcpHandler::DisconnectFromEndpointManager() {
  if (stop_.Set(true)) return;
  LOG(INFO) << "BasePcpHandler(" << strategy_.GetName()
            << ") unregister from EPM.";
  // Unregister ourselves from EPM message dispatcher.
  endpoint_manager_->UnregisterFrameProcessor(V1Frame::CONNECTION_RESPONSE,
                                              this);
}

void BasePcpHandler::CancelPendingConnections(
    ClientProxy* absl_nonnull client) {
  const std::int64_t client_id = client->GetClientId();
  std::vector<std::string> pending_alarm_endpoints;
  absl::Notification notification;
  bool scheduled = RunOnPcpHandlerThread(
      "cancel-pending-connections",
      [this, client, client_id, &pending_alarm_endpoints,
       &notification]() RUN_ON_PCP_HANDLER_THREAD() {
        active_advertising_client_ids_.erase(client_id);
        active_listening_client_ids_.erase(client_id);
        active_discovering_client_ids_.erase(client_id);
        OnClientCancelled(client_id);
        for (auto it = pending_connections_.begin();
             it != pending_connections_.end();) {
          if (it->second.client == client) {
            LOG(INFO) << "Cancelling pending connection for client "
                      << client_id << "; endpoint_id=" << it->first;
            pending_connections_.erase(it++);
          } else {
            ++it;
          }
        }
        for (auto it = pending_alarms_.begin(); it != pending_alarms_.end();) {
          if (it->second.client_id == client_id) {
            LOG(INFO) << "Cancelling delayed-close alarm for client "
                      << client_id << "; endpoint_id=" << it->first;
            pending_alarm_endpoints.push_back(it->first);
            pending_alarms_.erase(it++);
          } else {
            ++it;
          }
        }
        CancelEndpointLostByMediumAlarms(client_id);
        notification.Notify();
      });
  if (scheduled) {
    notification.WaitForNotification();
  }
  for (const std::string& endpoint_id : pending_alarm_endpoints) {
    endpoint_manager_->UnregisterEndpoint(client, endpoint_id);
  }
}

std::pair<Status, std::vector<ConnectionInfoVariant>>
BasePcpHandler::StartListeningForIncomingConnections(
    ClientProxy* client, absl::string_view service_id,
    v3::ConnectionListeningOptions options,
    v3::ConnectionListener connection_listener) {
  Future<std::pair<Status, std::vector<ConnectionInfoVariant>>> response;
  RunOnPcpHandlerThread(
      "start-listening-for-incoming-conn",
      [this, client, service_id, options, &response,
       connection_listener = std::move(
           connection_listener)]() RUN_ON_PCP_HANDLER_THREAD() mutable {
        StartOperationResult result = StartListeningForIncomingConnectionsImpl(
            client, service_id, client->GetLocalEndpointId(), options);
        if (!result.status.Ok()) {
          response.Set({result.status, {}});
          return;
        }
        active_listening_client_ids_.insert(client->GetClientId());
        client->StartedListeningForIncomingConnections(
            service_id, GetStrategy(), std::move(connection_listener), options);
        response.Set(
            {result.status, GetConnectionInfoFromResult(service_id, result)});
      });
  return response.Get().GetResult();
}

std::vector<ConnectionInfoVariant> BasePcpHandler::GetConnectionInfoFromResult(
    absl::string_view service_id, StartOperationResult result) {
  std::vector<ConnectionInfoVariant> connection_infos;
  for (const auto& medium : result.mediums) {
    if (medium == location::nearby::proto::connections::BLUETOOTH) {
      BluetoothConnectionInfo info(mediums_->GetBluetoothClassic().GetAddress(),
                                   "", {});
      connection_infos.push_back(info);
    } else if (medium == location::nearby::proto::connections::BLE) {
      // TODO(b/284311319): Add relevant information.
      BleConnectionInfo info("", "", "", {});
      connection_infos.push_back(info);
    } else if (medium == location::nearby::proto::connections::WIFI_LAN) {
      api::UpgradeAddressInfo upgrade_candidates =
          mediums_->GetWifiLan().GetUpgradeAddressCandidates(
              std::string(service_id));
      // Only use IPv4 address.  IPv4 addresses are always at the end of the
      // list.
      std::vector<char> ip_address;
      int port = 0;
      if (!upgrade_candidates.address_candidates.empty()) {
        ip_address = upgrade_candidates.address_candidates.back().address;
        if (ip_address.size() == 4) {
          port = upgrade_candidates.address_candidates.back().port;
        }
      }
      WifiLanConnectionInfo info(
          std::string(ip_address.begin(), ip_address.end()),
          absl::StrCat(absl::Hex(port, absl::kZeroPad16)), "", {});
      connection_infos.push_back(info);
    } else if (medium == location::nearby::proto::connections::WIFI_AWARE_R4) {
      if (NearbyFlags::GetInstance().GetBoolFlag(
              config_package_nearby::nearby_connections_feature::
                  kEnableWifiAware)) {
        // The name StartListeningForIncomingConnectionsImpl() published for
        // this service ID via WifiAware::StartAcceptingConnections().
        WifiAwareConnectionInfo info(
            Utils::GenerateWifiAwareServiceName(service_id), {});
        connection_infos.push_back(info);
      }
    }
  }
  return connection_infos;
}

void BasePcpHandler::StopListeningForIncomingConnections(ClientProxy* client) {
  absl::Notification notification;
  if (RunOnPcpHandlerThread(
          "stop-listening-for-incoming-conn",
          [this, client, &notification]() RUN_ON_PCP_HANDLER_THREAD() {
            active_listening_client_ids_.erase(client->GetClientId());
            StopListeningForIncomingConnectionsImpl(client);
            client->StoppedListeningForIncomingConnections();
            notification.Notify();
          })) {
    notification.WaitForNotification();
  }
}

Status BasePcpHandler::StartAdvertising(
    ClientProxy* client, const std::string& service_id,
    const AdvertisingOptions& advertising_options,
    const ConnectionRequestInfo& info) {
  Future<Status> response;

  AdvertisingOptions compatible_advertising_options =
      advertising_options.CompatibleOptions();
  StripOutUnavailableMediums(compatible_advertising_options);
  LOG(INFO) << "StartAdvertising with supported mediums: "
            << GetStringValueOfSupportedMediums(compatible_advertising_options);

  RunOnPcpHandlerThread(
      "start-advertising",
      [this, client, &service_id, &info, &compatible_advertising_options,
       &response]() RUN_ON_PCP_HANDLER_THREAD() {
        if (compatible_advertising_options.force_new_endpoint_id) {
          client->ClearCachedLocalEndpointId();
        }
        if (ShouldEnterStableEndpointIdMode(compatible_advertising_options)) {
          client->EnterStableEndpointIdMode();
        }

        if (client->IsDctEnabled()) {
          // Update the device name.
          std::optional<std::string> device_name =
              nearby::connections::advertisements::ReadDeviceName(
                  info.endpoint_info);
          if (device_name.has_value()) {
            client->UpdateDctDeviceName(device_name.value());
          } else {
            LOG(ERROR) << "DCT only supports everyone mode for now.";
          }
        }

        auto result = StartAdvertisingImpl(
            client, service_id, client->GetLocalEndpointId(),
            info.endpoint_info, compatible_advertising_options);
        if (!result.status.Ok()) {
          client->ExitStableEndpointIdMode();
          response.Set(result.status);
          return;
        }

        // Now that we've succeeded, mark the client as advertising.
        // Save the advertising options for local reference in later process
        // like upgrading bandwidth.
        active_advertising_client_ids_.insert(client->GetClientId());
        advertising_listener_ = info.listener;
        std::optional<bool> is_extended_advertisement_supported =
            mediums_->GetBle().IsAvailable()
                ? std::optional<bool>(
                      mediums_->GetBle().IsExtendedAdvertisementsAvailable())
                : std::nullopt;
        std::optional<int> connected_ap_frequency = std::nullopt;
        if (mediums_->GetWifi().IsAvailable()) {
          const auto& wifi_info = mediums_->GetWifi().GetInformation();
          if (wifi_info.is_connected && wifi_info.ap_frequency > 0) {
            connected_ap_frequency = wifi_info.ap_frequency;
          }
        }
        client->StartedAdvertising(
            service_id, GetStrategy(), info.listener,
            absl::MakeSpan(result.mediums),
            result.operation_result_with_mediums,
            compatible_advertising_options, is_extended_advertisement_supported,
            connected_ap_frequency, /*is_nfc_available=*/std::nullopt);
        client->UpdateLocalEndpointInfo(info.endpoint_info.string_data());
        response.Set({Status::kSuccess});
      });
  return WaitForResult(absl::StrCat("StartAdvertising(", service_id, ")"),
                       client->GetClientId(), &response);
}

void BasePcpHandler::StopAdvertising(ClientProxy* client) {
  LOG(INFO) << "StopAdvertising local_endpoint_id="
            << client->GetLocalEndpointId();
  absl::Notification notification;
  if (RunOnPcpHandlerThread(
          "stop-advertising",
          [this, client, &notification]() RUN_ON_PCP_HANDLER_THREAD() {
            active_advertising_client_ids_.erase(client->GetClientId());
            StopAdvertisingImpl(client);
            client->StoppedAdvertising();
            notification.Notify();
          })) {
    notification.WaitForNotification();
  }
}

std::string BasePcpHandler::GetStringValueOfSupportedMediums(
    const ConnectionOptions& connection_options) const {
  std::ostringstream result;
  OptionsAllowed(connection_options.allowed, result);
  return result.str();
}

std::string BasePcpHandler::GetStringValueOfSupportedMediums(
    const AdvertisingOptions& advertising_options) const {
  std::ostringstream result;
  OptionsAllowed(advertising_options.allowed, result);
  return result.str();
}

std::string BasePcpHandler::GetStringValueOfSupportedMediums(
    const DiscoveryOptions& discovery_options) const {
  std::ostringstream result;
  OptionsAllowed(discovery_options.allowed, result);
  return result.str();
}

void BasePcpHandler::OptionsAllowed(const BooleanMediumSelector& allowed,
                                    std::ostringstream& result) const {
  result << "{ ";
  if (allowed.bluetooth) {
    result << location::nearby::proto::connections::Medium_Name(
                  Medium::BLUETOOTH)
           << " ";
  }
  if (allowed.ble) {
    result << location::nearby::proto::connections::Medium_Name(Medium::BLE)
           << " ";
  }
  if (allowed.web_rtc) {
    result << location::nearby::proto::connections::Medium_Name(Medium::WEB_RTC)
           << " ";
  }
  if (allowed.wifi_aware_r4) {
    result << location::nearby::proto::connections::Medium_Name(
                  Medium::WIFI_AWARE_R4)
           << " ";
  }
  if (allowed.wifi_lan) {
    result << location::nearby::proto::connections::Medium_Name(
                  Medium::WIFI_LAN)
           << " ";
  }
  if (allowed.wifi_hotspot) {
    result << location::nearby::proto::connections::Medium_Name(
                  Medium::WIFI_HOTSPOT)
           << " ";
  }
  if (allowed.wifi_direct) {
    result << location::nearby::proto::connections::Medium_Name(
                  Medium::WIFI_DIRECT)
           << " ";
  }
  if (allowed.awdl) {
    result << location::nearby::proto::connections::Medium_Name(Medium::AWDL)
           << " ";
  }
  result << "}";
}

bool BasePcpHandler::ShouldEnterHighVisibilityMode(
    const AdvertisingOptions& advertising_options) {
  return !advertising_options.low_power &&
         advertising_options.allowed.bluetooth;
}

bool BasePcpHandler::ShouldEnterStableEndpointIdMode(
    const AdvertisingOptions& advertising_options) {
  if (advertising_options.use_stable_endpoint_id) {
    return true;
  } else if (advertising_options.low_power) {
    return false;
  } else {
    return true;
  }
}

BooleanMediumSelector BasePcpHandler::ComputeIntersectionOfSupportedMediums(
    const PendingConnectionInfo& pending_connection_info) {
  absl::flat_hash_set<Medium> intersection;
  auto their_mediums = pending_connection_info.supported_mediums;
  // If no supported mediums were set, use the default upgrade medium.
  if (their_mediums.empty()) {
    their_mediums.push_back(GetDefaultUpgradeMedium());
  }
  // TODO(b/268243340): Add Supported Medium field to ConnectionResponseFrame
  if (pending_connection_info.is_incoming) {
    for (auto medium : their_mediums) {
      LOG(INFO) << "Their supported medium name: "
                << location::nearby::proto::connections::Medium_Name(medium);
    }
  } else {
    LOG(INFO)
        << "Current ConnectionResponseFrame from host has no Supported Mediums "
           "field, so use calculated default medium instead.";
  }

  for (Medium my_medium : GetConnectionMediumsByPriority()) {
    LOG(INFO) << "Our supported medium name: "
              << location::nearby::proto::connections::Medium_Name(my_medium);
    if (std::find(their_mediums.begin(), their_mediums.end(), my_medium) !=
        their_mediums.end()) {
      // We use advertising options as a proxy to whether or not the local
      // client does want to enable a WebRTC upgrade.
      if (my_medium == location::nearby::proto::connections::Medium::WEB_RTC) {
        AdvertisingOptions advertising_options =
            pending_connection_info.client->GetAdvertisingOptions();

        if (!advertising_options.enable_webrtc_listening &&
            !advertising_options.allowed.web_rtc) {
          // The local client does not allow WebRTC for listening or upgrades,
          // ignore.
          continue;
        }
      }
      if (my_medium ==
          location::nearby::proto::connections::Medium::WIFI_DIRECT) {
        auto remote_supported_wifi_direct_auth_types =
            pending_connection_info.connection_options.connection_info
                .supported_wifi_direct_auth_types;
        LOG(INFO) << "Remote supported WifiDirect auth types: "
                  << absl::StrJoin(
                         remote_supported_wifi_direct_auth_types, ", ",
                         [](std::string* out, int auth_type) {
                           absl::StrAppend(
                               out,
                               WifiDirectAuthType_Name(
                                   static_cast<WifiDirectAuthType>(auth_type)));
                         });
        auto local_supported_wifi_direct_auth_types =
            mediums_->GetWifiDirect().GetSupportedWifiDirectAuthTypes();
        LOG(INFO) << "Local supported WifiDirect auth types: "
                  << absl::StrJoin(
                         local_supported_wifi_direct_auth_types, ", ",
                         [](std::string* out, int auth_type) {
                           absl::StrAppend(
                               out,
                               WifiDirectAuthType_Name(
                                   static_cast<WifiDirectAuthType>(auth_type)));
                         });
        bool found_common_auth_type = false;
        for (const auto& auth_type : local_supported_wifi_direct_auth_types) {
          if (auth_type == WifiDirectAuthType::WIFI_DIRECT_TYPE_UNKNOWN) {
            continue;
          }
          if (std::find(remote_supported_wifi_direct_auth_types.begin(),
                        remote_supported_wifi_direct_auth_types.end(),
                        auth_type) !=
              remote_supported_wifi_direct_auth_types.end()) {
            LOG(INFO) << "Found common WifiDirect auth type: "
                      << WifiDirectAuthType_Name(auth_type);
            mediums_->GetWifiDirect().SetPreferredWifiDirectAuthType(auth_type);
            found_common_auth_type = true;
            break;
          }
        }
        if (!found_common_auth_type) {
          LOG(INFO) << "No common WifiDirect auth type found, skip WifiDirect.";
          continue;
        }
      }

      intersection.emplace(my_medium);
    }
  }

  // Not using designated initializers here since the VS C++ compiler errors
  // out indicating that MediumSelector<bool> is not an aggregate
  BooleanMediumSelector mediumSelector{};
  mediumSelector.bluetooth = intersection.contains(Medium::BLUETOOTH);
  mediumSelector.ble = intersection.contains(Medium::BLE);
  mediumSelector.web_rtc = intersection.contains(Medium::WEB_RTC);
  mediumSelector.wifi_aware = intersection.contains(Medium::WIFI_AWARE);
  mediumSelector.wifi_lan = intersection.contains(Medium::WIFI_LAN);
  mediumSelector.wifi_hotspot = intersection.contains(Medium::WIFI_HOTSPOT);
  mediumSelector.wifi_direct = intersection.contains(Medium::WIFI_DIRECT);
  mediumSelector.awdl = intersection.contains(Medium::AWDL);
  mediumSelector.wifi_aware_r4 = intersection.contains(Medium::WIFI_AWARE_R4);
  return mediumSelector;
}

Status BasePcpHandler::StartDiscovery(ClientProxy* client,
                                      const std::string& service_id,
                                      const DiscoveryOptions& discovery_options,
                                      DiscoveryListener listener) {
  Future<Status> response;
  DiscoveryOptions stripped_discovery_options = discovery_options;
  StripOutUnavailableMediums(stripped_discovery_options);
  LOG(INFO) << "StartDiscovery with supported mediums:"
            << GetStringValueOfSupportedMediums(stripped_discovery_options);
  RunOnPcpHandlerThread(
      "start-discovery",
      [this, client, service_id, stripped_discovery_options,
       listener = std::move(listener), &response]() RUN_ON_PCP_HANDLER_THREAD()
          ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_) mutable {
            // Ask the implementation to attempt to start discovery.
            auto result = StartDiscoveryImpl(client, service_id,
                                             stripped_discovery_options);
            if (!result.status.Ok()) {
              response.Set(result.status);
              return;
            }
            active_discovering_client_ids_.insert(client->GetClientId());

            // Now that we've succeeded, mark the client as discovering and
            // clear out any old endpoints we had discovered.
            {
              absl::MutexLock lock(discovered_endpoint_mutex_);
              discovered_endpoints_.clear();
            }
            std::optional<bool> is_extended_advertisement_supported =
                mediums_->GetBle().IsAvailable()
                    ? std::optional<bool>(
                          mediums_->GetBle()
                              .IsExtendedAdvertisementsAvailable())
                    : std::nullopt;
            std::optional<int> connected_ap_frequency = std::nullopt;
            if (mediums_->GetWifi().IsAvailable()) {
              const auto& wifi_info = mediums_->GetWifi().GetInformation();
              if (wifi_info.is_connected && wifi_info.ap_frequency > 0) {
                connected_ap_frequency = wifi_info.ap_frequency;
              }
            }
            client->StartedDiscovery(service_id, GetStrategy(),
                                     std::move(listener),
                                     absl::MakeSpan(result.mediums),
                                     result.operation_result_with_mediums,
                                     stripped_discovery_options,
                                     is_extended_advertisement_supported,
                                     connected_ap_frequency,
                                     /*is_nfc_available=*/std::nullopt);
            response.Set({Status::kSuccess});
          });
  return WaitForResult(absl::StrCat("StartDiscovery(", service_id, ")"),
                       client->GetClientId(), &response);
}

void BasePcpHandler::StopDiscovery(ClientProxy* client) {
  absl::Notification notification;
  if (RunOnPcpHandlerThread(
          "stop-discovery",
          [this, client, &notification]() RUN_ON_PCP_HANDLER_THREAD() {
            StopDiscoveryImpl(client);
            active_discovering_client_ids_.erase(client->GetClientId());
            CancelEndpointLostByMediumAlarms(client->GetClientId());
            client->StoppedDiscovery();
            notification.Notify();
          })) {
    notification.WaitForNotification();
  }
}

void BasePcpHandler::InjectEndpoint(
    ClientProxy* client, const std::string& service_id,
    const OutOfBandConnectionMetadata& metadata) {
  absl::Notification notification;
  if (RunOnPcpHandlerThread(
          "inject-endpoint", [this, client, service_id, metadata,
                              &notification]() RUN_ON_PCP_HANDLER_THREAD() {
            InjectEndpointImpl(client, service_id, metadata);
            notification.Notify();
          })) {
    notification.WaitForNotification();
  }
}

Status BasePcpHandler::WaitForResult(const std::string& method_name,
                                     std::int64_t client_id,
                                     Future<Status>* future) {
  if (!future) {
    LOG(INFO) << "No future to wait for; return with error";
    return {Status::kError};
  }
  LOG(INFO) << "Waiting for future to complete: " << method_name;
  ExceptionOr<Status> result = future->Get();
  if (!result.ok()) {
    LOG(INFO) << "Future:[" << method_name
              << "] completed with exception:" << result.exception();
    return {Status::kError};
  }
  LOG(INFO) << "Future:[" << method_name
            << "] completed with status:" << result.result().value;
  return result.result();
}

bool BasePcpHandler::RunOnPcpHandlerThread(const std::string& name,
                                           Runnable runnable) {
  if (closed_.Get()) {
    LOG(WARNING) << "Skip to run PCP Handler task " << name
                 << " due to PCP Handler is closed";
    return false;
  }

  return serial_executor_.Execute(name, std::move(runnable));
}

EncryptionRunner::ResultListener BasePcpHandler::GetResultListener(
    std::shared_ptr<EndpointChannel> endpoint_channel) {
  std::weak_ptr<EndpointChannel> weak_channel = endpoint_channel;

  return {
      .on_success_cb =
          [this, weak_channel](const std::string& endpoint_id,
                               std::unique_ptr<UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token) {
            auto channel = weak_channel.lock();
            if (!channel) return;

            RunOnPcpHandlerThread(
                "encryption-success",
                [this, endpoint_id, weak_channel, raw_ukey2 = ukey2.release(),
                 auth_token, raw_auth_token]()
                    RUN_ON_PCP_HANDLER_THREAD() mutable {
                      std::unique_ptr<UKey2Handshake> ukey2(raw_ukey2);
                      auto channel = weak_channel.lock();
                      if (!channel) return;
                      OnEncryptionSuccessRunnable(endpoint_id, std::move(ukey2),
                                                  auth_token, raw_auth_token,
                                                  channel);
                    });
          },
      .on_failure_cb =
          [this, weak_channel](const std::string& endpoint_id) {
            auto channel = weak_channel.lock();
            if (!channel) return;

            RunOnPcpHandlerThread(
                "encryption-failure",
                [this, endpoint_id, weak_channel]()
                    RUN_ON_PCP_HANDLER_THREAD() {
                      auto channel = weak_channel.lock();
                      if (!channel) return;
                      LOG(ERROR)
                          << "Encryption failed for endpoint_id=" << endpoint_id
                          << " on medium="
                          << location::nearby::proto::connections::Medium_Name(
                                 channel->GetMedium());
                      OnEncryptionFailureRunnable(endpoint_id, channel);
                    });
          },
  };
}

EncryptionRunner::ResultListener BasePcpHandler::GetResultListenerV3(
    const NearbyDeviceProvider& device_provider,
    const NearbyDevice& remote_device,
    std::shared_ptr<EndpointChannel> endpoint_channel) {
  std::weak_ptr<EndpointChannel> weak_channel = endpoint_channel;

  return {
      .on_success_cb =
          [this, &device_provider, &remote_device, weak_channel](
              const std::string& endpoint_id,
              std::unique_ptr<UKey2Handshake> ukey2,
              const std::string& auth_token, const ByteArray& raw_auth_token) {
            auto channel = weak_channel.lock();
            if (!channel) return;

            RunOnPcpHandlerThread(
                "encryption-success",
                [this, &device_provider, &remote_device, weak_channel,
                 raw_ukey2 = ukey2.release(), auth_token, raw_auth_token]()
                    RUN_ON_PCP_HANDLER_THREAD() mutable {
                      std::unique_ptr<UKey2Handshake> ukey2(raw_ukey2);
                      auto channel = weak_channel.lock();
                      if (!channel) return;
                      OnEncryptionSuccessRunnableV3(
                          remote_device, std::move(ukey2), auth_token,
                          raw_auth_token, channel, device_provider);
                    });
          },
      .on_failure_cb =
          [this, weak_channel](const std::string& endpoint_id) {
            auto channel = weak_channel.lock();
            if (!channel) return;

            RunOnPcpHandlerThread(
                "encryption-failure",
                [this, endpoint_id, weak_channel]()
                    RUN_ON_PCP_HANDLER_THREAD() {
                      auto channel = weak_channel.lock();
                      if (!channel) return;
                      LOG(ERROR)
                          << "Encryption failed for endpoint_id=" << endpoint_id
                          << " on medium="
                          << location::nearby::proto::connections::Medium_Name(
                                 channel->GetMedium());
                      OnEncryptionFailureRunnable(endpoint_id, channel);
                    });
          },
  };
}

void BasePcpHandler::OnEncryptionSuccessRunnableV3(
    const NearbyDevice& remote_device, std::unique_ptr<UKey2Handshake> ukey2,
    absl::string_view auth_token, const ByteArray& raw_auth_token,
    std::shared_ptr<EndpointChannel> endpoint_channel,
    const NearbyDeviceProvider& device_provider) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  // Quick fail if we've been removed from pending connections while we were
  // busy running UKEY2.
  // TODO(b/316421187): Add test coverage
  auto it = pending_connections_.find(remote_device.GetEndpointId());
  if (it == pending_connections_.end()) {
    LOG(ERROR)
        << __func__
        << ": Connection not found on UKEY negotination complete; endpoint_id="
        << remote_device.GetEndpointId();
    return;
  }

  BasePcpHandler::PendingConnectionInfo& pending_connection_info = it->second;
  // Verify pointer equality to avoid accidental action on superseded
  // channels.
  if (endpoint_channel != pending_connection_info.channel) {
    return;
  }
  // TODO(b/300149127): Add test coverage.
  if (!ukey2) {
    // Fail early, if there is no crypto context.
    ProcessPreConnectionInitiationFailure(
        pending_connection_info.client, pending_connection_info.medium,
        remote_device.GetEndpointId(), pending_connection_info.channel.get(),
        pending_connection_info.is_incoming, /*log_failure=*/true,
        pending_connection_info.start_time, {Status::kEndpointIoError},
        OperationResultCode::NEARBY_AUTHENTICATION_FAILURE,
        pending_connection_info.result.lock().get());
    return;
  }

  // For the Nearby Presence MVP on ChromeOS, only outgoing connections are
  // support in the RequestConnectionV3() API, and this is enforced below with
  // an early return. This means `OnEncryptionSuccessRunnableV3()` only needs to
  // authenticate in the initiator role (as opposed to responder). In order to
  // support incoming connections post MVP, the responder role needs to be
  // implemented, and triggered appropriately here.
  //
  // TODO(b/305004353): Authenticate the connection in the responder role for
  // outgoing connections.
  if (pending_connection_info.is_incoming) {
    LOG(ERROR) << __func__ << ": only outgoing connections are supported";
    ProcessPreConnectionInitiationFailure(
        pending_connection_info.client, pending_connection_info.medium,
        remote_device.GetEndpointId(), pending_connection_info.channel.get(),
        pending_connection_info.is_incoming, /*log_failure=*/true,
        pending_connection_info.start_time, {Status::kConnectionRejected},
        OperationResultCode::DETAIL_UNKNOWN,
        pending_connection_info.result.lock().get());
    return;
  }

  VLOG(1) << __func__
          << ": beginning authentication to the remote device as an initiator";
  ConnectionsAuthenticationTransport connections_authentication_transport =
      ConnectionsAuthenticationTransport(endpoint_channel);
  pending_connection_info.authentication_status =
      device_provider.AuthenticateAsInitiator(
          /*remote_device=*/remote_device,
          /*shared_secret=*/auth_token,
          /*authentication_transport=*/connections_authentication_transport);
  LOG(INFO) << __func__ << ": authentication result = "
            << AuthenticationStatusToString(
                   pending_connection_info.authentication_status);

  RegisterDeviceAfterEncryptionSuccess(
      /*endpoint_id=*/remote_device.GetEndpointId(),
      /*ukey2=*/std::move(ukey2), /*auth_token=*/auth_token,
      /*raw_auth_token=*/raw_auth_token,
      /*pending_connection_info=*/pending_connection_info);
}

void BasePcpHandler::OnEncryptionSuccessRunnable(
    const std::string& endpoint_id, std::unique_ptr<UKey2Handshake> ukey2,
    const std::string& auth_token, const ByteArray& raw_auth_token,
    std::shared_ptr<EndpointChannel> endpoint_channel) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  // Quick fail if we've been removed from pending connections while we were
  // busy running UKEY2.
  // TODO(b/316421187): Add test coverage
  auto it = pending_connections_.find(endpoint_id);
  if (it == pending_connections_.end()) {
    LOG(INFO)
        << "Connection not found on UKEY negotination complete; endpoint_id="
        << endpoint_id;
    return;
  }

  BasePcpHandler::PendingConnectionInfo& pending_connection_info = it->second;

  // Verify pointer equality to avoid accidental action on superseded
  // channels.
  if (endpoint_channel != pending_connection_info.channel) {
    return;
  }

  if (!ukey2) {
    // Fail early, if there is no crypto context.
    ProcessPreConnectionInitiationFailure(
        pending_connection_info.client, pending_connection_info.medium,
        endpoint_id, pending_connection_info.channel.get(),
        pending_connection_info.is_incoming, /*log_failure=*/true,
        pending_connection_info.start_time, {Status::kEndpointIoError},
        OperationResultCode::NEARBY_AUTHENTICATION_FAILURE,
        pending_connection_info.result.lock().get());
    return;
  }

  RegisterDeviceAfterEncryptionSuccess(
      /*endpoint_id=*/endpoint_id,
      /*ukey2=*/std::move(ukey2), /*auth_token=*/auth_token,
      /*raw_auth_token=*/raw_auth_token,
      /*pending_connection_info=*/pending_connection_info);
}

void BasePcpHandler::RegisterDeviceAfterEncryptionSuccess(
    std::string_view endpoint_id, std::unique_ptr<UKey2Handshake> ukey2,
    std::string_view auth_token, const ByteArray& raw_auth_token,
    BasePcpHandler::PendingConnectionInfo& pending_connection_info) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  pending_connection_info.SetCryptoContext(std::move(ukey2));
  pending_connection_info.connection_token =
      GetHashedConnectionToken(raw_auth_token);
  LOG(INFO) << "Register encrypted connection; wait for response; endpoint_id="
            << endpoint_id;

  // Set ourselves up so that we receive all acceptance/rejection messages
  endpoint_manager_->RegisterFrameProcessor(V1Frame::CONNECTION_RESPONSE, this);

  ConnectionOptions connection_options =
      pending_connection_info.connection_options;
  connection_options.allowed =
      ComputeIntersectionOfSupportedMediums(pending_connection_info);

  // Now we register our endpoint so that we can listen for both sides to
  // accept.
  LogConnectionAttemptSuccess(std::string(endpoint_id),
                              pending_connection_info);
  endpoint_manager_->RegisterEndpoint(
      pending_connection_info.client, std::string(endpoint_id),
      {
          .remote_endpoint_info = pending_connection_info.remote_endpoint_info,
          .authentication_token = std::string(auth_token),
          .raw_authentication_token = raw_auth_token,
          .is_incoming_connection = pending_connection_info.is_incoming,
          .authentication_status =
              pending_connection_info.authentication_status,
      },
      connection_options, std::move(pending_connection_info.channel),
      pending_connection_info.listener,
      pending_connection_info.connection_token);

  if (auto future_status = pending_connection_info.result.lock()) {
    LOG(INFO) << "Connection established; Finalising future OK.";
    future_status->Set({Status::kSuccess});
    pending_connection_info.result.reset();
  }
}

void BasePcpHandler::OnEncryptionFailureRunnable(
    const std::string& endpoint_id,
    std::shared_ptr<EndpointChannel> endpoint_channel) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  auto it = pending_connections_.find(endpoint_id);
  if (it == pending_connections_.end()) {
    LOG(INFO)
        << "Connection not found on UKEY negotiation complete; endpoint_id="
        << endpoint_id;
    return;
  }

  BasePcpHandler::PendingConnectionInfo& pending_connection_info = it->second;

  // Verify pointer equality to avoid accidental action on superseded
  // channels.
  if (endpoint_channel != pending_connection_info.channel) {
    LOG(INFO) << "Not destroying channel [mismatch]: passed="
              << endpoint_channel->GetName()
              << "; expected=" << pending_connection_info.channel->GetName();
    return;
  }

  ProcessPreConnectionInitiationFailure(
      pending_connection_info.client, pending_connection_info.medium,
      endpoint_id, pending_connection_info.channel.get(),
      pending_connection_info.is_incoming, /*log_failure=*/true,
      pending_connection_info.start_time, {Status::kEndpointIoError},
      OperationResultCode::NEARBY_ENCRYPTION_FAILURE,
      pending_connection_info.result.lock().get());
}

ConnectionInfo BasePcpHandler::FillConnectionInfo(
    ClientProxy* client, const ConnectionRequestInfo& info,
    const ConnectionOptions& connection_options) {
  ConnectionInfo connection_info;
  connection_info.local_endpoint_id = client->GetLocalEndpointId();
  connection_info.local_endpoint_info = info.endpoint_info;
  connection_info.nonce = Prng().NextInt32();
  if (mediums_->GetWifi().IsAvailable()) {
    connection_info.supports_5_ghz =
        mediums_->GetWifi().GetCapability().supports_5_ghz;

    api::WifiInformation& wifi_info = mediums_->GetWifi().GetInformation();
    connection_info.bssid = wifi_info.bssid;
    connection_info.ap_frequency = wifi_info.ap_frequency;
    if (NearbyFlags::GetInstance().GetBoolFlag(
            config_package_nearby::nearby_connections_feature::
                kEnableDynamicRoleSwitch)) {
      LOG(INFO) << "kEnableDynamicRoleSwitch is enabled";
      connection_info.medium_role.emplace(
          bwu_manager_->GetLocalMediumRole(client));
    }
    LOG(INFO) << "Query for WIFI information: is_supports_5_ghz="
              << connection_info.supports_5_ghz
              << "; bssid=" << connection_info.bssid
              << "; ap_frequency=" << connection_info.ap_frequency << "Mhz";
  }
  // Don't advertise mediums that the local BwuManager won't upgrade to,
  // otherwise the remote may pick them and the upgrade would fail.
  connection_info.supported_mediums =
      bwu_manager_->StripOutDisallowedUpgradeMediums(
          GetSupportedConnectionMediumsByPriority(connection_options));
  if (NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kEnableWifiDirect)) {
    connection_info.supported_wifi_direct_auth_types =
        mediums_->GetWifiDirect().GetSupportedWifiDirectAuthTypes();
    VLOG(1) << "Set SupportedWifiDirectAuthTypes for WIFI_DIRECT: "
            << absl::StrJoin(connection_info.supported_wifi_direct_auth_types,
                             ",");
  } else {
    connection_info.supported_wifi_direct_auth_types = {};
  }

  if (!NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_connections_feature::
              kEnableWifiHotspotClient) ||
      connection_options.non_disruptive_hotspot_mode) {
    // Remove Wi-Fi Hotspot if WiFi LAN is available.
    StripOutWifiHotspotMedium(connection_info);
  }

  connection_info.keep_alive_interval_millis =
      connection_options.keep_alive_interval_millis;
  connection_info.keep_alive_timeout_millis =
      connection_options.keep_alive_timeout_millis;
  return connection_info;
}

Status BasePcpHandler::RequestConnection(
    ClientProxy* client, const std::string& endpoint_id,
    const ConnectionRequestInfo& info,
    const ConnectionOptions& connection_options) {
  auto result = std::make_shared<Future<Status>>();
  LOG(INFO) << "RequestConnection with supported mediums: "
            << GetStringValueOfSupportedMediums(connection_options);
  RunOnPcpHandlerThread(
      "request-connection",
      [this, client, &info, connection_options, endpoint_id,
       result]() RUN_ON_PCP_HANDLER_THREAD() {
        absl::Time start_time = SystemClock::ElapsedRealtime();

        if (!HasDiscoveredEndpoint(endpoint_id)) {
          LOG(INFO) << "Discovered endpoint not found: endpoint_id="
                    << endpoint_id;
          result->Set({Status::kEndpointUnknown});
          return;
        }

        if (connection_options.remote_bluetooth_mac_address.IsSet()) {
          if (AppendRemoteBluetoothMacAddressEndpoint(
                  endpoint_id, connection_options.remote_bluetooth_mac_address,
                  client->GetDiscoveryOptions()))
            LOG(INFO)
                << "Appended remote Bluetooth MAC Address endpoint ["
                << connection_options.remote_bluetooth_mac_address.ToString()
                << "]";
        }

        if (AppendWebRTCEndpoint(endpoint_id, client->GetDiscoveryOptions()))
          LOG(INFO) << "Appended Web RTC endpoint.";

        auto discovered_endpoints = GetDiscoveredEndpoints(endpoint_id);
        std::unique_ptr<EndpointChannel> channel;
        ConnectImplResult connect_impl_result;
        DiscoveredEndpoint* connected_endpoint = nullptr;

        for (auto connect_endpoint : discovered_endpoints) {
          if (!MediumSupportedByClientOptions(connect_endpoint->medium,
                                              connection_options))
            continue;
          connect_impl_result = ConnectImpl(client, connect_endpoint);
          if (connect_impl_result.status.Ok()) {
            channel = std::move(connect_impl_result.endpoint_channel);
            connected_endpoint = connect_endpoint;
            break;
          }
        }

        Medium channel_medium =
            channel ? channel->GetMedium() : Medium::UNKNOWN_MEDIUM;
        if (channel == nullptr || connected_endpoint == nullptr) {
          LOG(INFO) << "Endpoint channel not available: endpoint_id="
                    << endpoint_id;
          ProcessPreConnectionInitiationFailure(
              client, channel_medium, endpoint_id, channel.get(),
              /*is_incoming=*/false, /*log_failure=*/true, start_time,
              connect_impl_result.status,
              connect_impl_result.operation_result_code, result.get());
          return;
        }

        LOG(INFO) << "In requestConnection(), wrote ConnectionRequestFrame "
                     "to endpoint_id="
                  << endpoint_id;

        client->OnRequestConnection(GetStrategy(), endpoint_id,
                                    connection_options);

        ConnectionInfo connection_info =
            FillConnectionInfo(client, info, connection_options);

        const NearbyDevice* local_device = client->GetLocalDevice();
        Exception write_exception = WriteConnectionRequestFrame(
            local_device->GetType(), local_device->ToProtoBytes(),
            connection_info, channel.get());
        if (!write_exception.Ok()) {
          LOG(INFO) << "Failed to send connection request: endpoint_id="
                    << endpoint_id;
          ProcessPreConnectionInitiationFailure(
              client, channel_medium, endpoint_id, channel.get(),
              /*is_incoming=*/false, /*log_failure=*/true, start_time,
              {Status::kEndpointIoError},
              AnalyticsRecorder::GetChannelIoErrorResultCodeFromMedium(
                  channel_medium),
              result.get());
          return;
        }

        LOG(INFO) << "Adding connection to pending set: endpoint_id="
                  << endpoint_id;

        // We've successfully connected to the device, and are now about to jump
        // on to the EncryptionRunner thread to start running our encryption
        // protocol. We'll mark ourselves as pending in case we get another call
        // to RequestConnection or OnIncomingConnection, so that we can cancel
        // the connection if needed.
        // Not using designated initializers here since the VS C++ compiler
        // errors out indicating that MediumSelector<bool> is not an aggregate
        // TODO(b/300149127): Add test coverage to `PendingConnectionInfo`
        // fields.
        PendingConnectionInfo pending_connection_info{};
        pending_connection_info.client = client;
        pending_connection_info.remote_endpoint_info =
            connected_endpoint->endpoint_info;
        pending_connection_info.nonce = connection_info.nonce;
        pending_connection_info.is_incoming = false;
        pending_connection_info.start_time = start_time;
        pending_connection_info.listener = info.listener;
        pending_connection_info.connection_options = connection_options;
        pending_connection_info.result = result;
        pending_connection_info.medium = channel->GetMedium();
        pending_connection_info.channel = std::move(channel);

        std::shared_ptr<EndpointChannel> channel_to_close_on_failure =
            pending_connection_info.channel;
        auto [it, inserted] = pending_connections_.emplace(
            endpoint_id, std::move(pending_connection_info));
        if (!inserted) {
          LOG(ERROR) << "Failed to add outgoing connection to pending set; "
                        "endpoint_id="
                     << endpoint_id
                     << ". Likely a collision with an existing pending "
                        "connection.";
          if (channel_to_close_on_failure) {
            channel_to_close_on_failure->Close(
                location::nearby::proto::connections::DisconnectionReason::
                    IO_ERROR);
          }
          result->Set({Status::kEndpointIoError});
          return;
        }
        std::shared_ptr<EndpointChannel> endpoint_channel = it->second.channel;

        LOG(INFO) << "Initiating secure connection: endpoint_id="
                  << endpoint_id;
        // Next, we'll set up encryption. When it's done, our future will return
        // and RequestConnection() will finish.
        encryption_runner_.StartClient(client->GetClientId(), endpoint_id,
                                       endpoint_channel,
                                       GetResultListener(endpoint_channel));
      });
  LOG(INFO) << "Waiting for connection to complete: endpoint_id="
            << endpoint_id;
  auto status =
      WaitForResult(absl::StrCat("RequestConnection(", endpoint_id, ")"),
                    client->GetClientId(), result.get());
  LOG(INFO) << "Wait is complete: endpoint_id=" << endpoint_id
            << "; status=" << status.value;
  return status;
}

Status BasePcpHandler::RequestConnectionV3(
    ClientProxy* client, const NearbyDevice& remote_device,
    const ConnectionRequestInfo& info,
    const ConnectionOptions& connection_options) {
  auto result = std::make_shared<Future<Status>>();
  std::string endpoint_id = remote_device.GetEndpointId();
  RunOnPcpHandlerThread(
      "request-connection-v3",
      [this, client, &info, connection_options, &remote_device,
       result]() RUN_ON_PCP_HANDLER_THREAD() {
        absl::Time start_time = SystemClock::ElapsedRealtime();
        std::string endpoint_id = remote_device.GetEndpointId();

        auto connection_request_verification_status =
            VerifyConnectionRequest(endpoint_id, client);
        if (!connection_request_verification_status.Ok()) {
          result->Set(connection_request_verification_status);
          return;
        }

        if (!HasDiscoveredEndpoint(endpoint_id)) {
          LOG(INFO) << "Discovered endpoint not found: endpoint_id="
                    << endpoint_id;
          result->Set({Status::kEndpointUnknown});
          return;
        }

        if (connection_options.remote_bluetooth_mac_address.IsSet()) {
          if (AppendRemoteBluetoothMacAddressEndpoint(
                  endpoint_id, connection_options.remote_bluetooth_mac_address,
                  client->GetDiscoveryOptions()))
            LOG(INFO)
                << "Appended remote Bluetooth MAC Address endpoint ["
                << connection_options.remote_bluetooth_mac_address.ToString()
                << "]";
        }

        if (AppendWebRTCEndpoint(endpoint_id, client->GetDiscoveryOptions()))
          LOG(INFO) << "Appended Web RTC endpoint.";

        auto discovered_endpoints = GetDiscoveredEndpoints(endpoint_id);
        std::unique_ptr<EndpointChannel> channel;
        ConnectImplResult connect_impl_result;
        DiscoveredEndpoint* connected_endpoint = nullptr;

        for (auto connect_endpoint : discovered_endpoints) {
          if (!MediumSupportedByClientOptions(connect_endpoint->medium,
                                              connection_options))
            continue;
          LOG(INFO) << "Try to connect with endpoint(id=" << endpoint_id
                    << ") by Medium: "
                    << location::nearby::proto::connections::Medium_Name(
                           connect_endpoint->medium);
          connect_impl_result = ConnectImpl(client, connect_endpoint);
          if (connect_impl_result.status.Ok()) {
            channel = std::move(connect_impl_result.endpoint_channel);
            connected_endpoint = connect_endpoint;
            break;
          }
        }

        Medium channel_medium =
            channel ? channel->GetMedium() : Medium::UNKNOWN_MEDIUM;
        if (channel == nullptr || connected_endpoint == nullptr) {
          LOG(INFO) << "Endpoint channel not available: endpoint_id="
                    << endpoint_id;
          ProcessPreConnectionInitiationFailure(
              client, channel_medium, endpoint_id, channel.get(),
              /*is_incoming=*/false, /*log_failure=*/true, start_time,
              connect_impl_result.status,
              connect_impl_result.operation_result_code, result.get());
          return;
        }

        LOG(INFO) << "In requestConnectionV3(), wrote ConnectionRequestFrame "
                     "to endpoint_id="
                  << endpoint_id;

        client->OnRequestConnection(GetStrategy(), endpoint_id,
                                    connection_options);

        ConnectionInfo connection_info =
            FillConnectionInfo(client, info, connection_options);

        const NearbyDevice* local_device = client->GetLocalDevice();
        Exception write_exception = WriteConnectionRequestFrame(
            local_device->GetType(), local_device->ToProtoBytes(),
            connection_info, channel.get());

        if (!write_exception.Ok()) {
          LOG(INFO) << "Failed to send connection request: endpoint_id="
                    << endpoint_id;
          ProcessPreConnectionInitiationFailure(
              client, channel_medium, endpoint_id, channel.get(),
              /*is_incoming=*/false, /*log_failure=*/true, start_time,
              {Status::kEndpointIoError},
              AnalyticsRecorder::GetChannelIoErrorResultCodeFromMedium(
                  channel_medium),
              result.get());
          return;
        }

        LOG(INFO) << "Adding connection to pending set: endpoint_id="
                  << endpoint_id;

        // We've successfully connected to the device, and are now about to jump
        // on to the EncryptionRunner thread to start running our encryption
        // protocol. We'll mark ourselves as pending in case we get another call
        // to RequestConnection or OnIncomingConnection, so that we can cancel
        // the connection if needed.
        // Not using designated initializers here since the VS C++ compiler
        // errors out indicating that MediumSelector<bool> is not an aggregate
        // For the Nearby Presence MVP on ChromeOS, only outgoing connections
        // are supported in the RequestConnectionV3() API.
        PendingConnectionInfo pending_connection_info{};
        pending_connection_info.client = client;
        pending_connection_info.remote_endpoint_info =
            connected_endpoint->endpoint_info;
        pending_connection_info.nonce = connection_info.nonce;
        pending_connection_info.is_incoming = false;
        pending_connection_info.start_time = start_time;
        pending_connection_info.listener = info.listener;
        pending_connection_info.connection_options = connection_options;
        pending_connection_info.result = result;
        pending_connection_info.medium = channel->GetMedium();
        pending_connection_info.channel = std::move(channel);

        std::shared_ptr<EndpointChannel> channel_to_close_on_failure =
            pending_connection_info.channel;
        auto [it, inserted] = pending_connections_.emplace(
            endpoint_id, std::move(pending_connection_info));
        if (!inserted) {
          LOG(ERROR) << "Failed to add outgoing connection to pending set; "
                        "endpoint_id="
                     << endpoint_id
                     << ". Likely a collision with an existing pending "
                        "connection.";
          if (channel_to_close_on_failure) {
            channel_to_close_on_failure->Close(
                location::nearby::proto::connections::DisconnectionReason::
                    IO_ERROR);
          }
          result->Set({Status::kEndpointIoError});
          return;
        }
        std::shared_ptr<EndpointChannel> endpoint_channel = it->second.channel;

        LOG(INFO) << "Initiating secure connection: endpoint_id="
                  << endpoint_id;
        // Next, we'll set up encryption and authenticate the remote device.
        // When it's done, our future will return and RequestConnectionV3()
        // will finish.
        encryption_runner_.StartClient(
            client->GetClientId(), endpoint_id, endpoint_channel,
            GetResultListenerV3(*(client->GetLocalDeviceProvider()),
                                remote_device, endpoint_channel));
      });
  LOG(INFO) << "Waiting for connection to complete: endpoint_id="
            << endpoint_id;
  auto status =
      WaitForResult(absl::StrCat("RequestConnectionV3(", endpoint_id, ")"),
                    client->GetClientId(), result.get());
  LOG(INFO) << "Wait is complete: endpoint_id=" << endpoint_id
            << "; status=" << status.value;
  return status;
}

bool BasePcpHandler::MediumSupportedByClientOptions(
    const location::nearby::proto::connections::Medium& medium,
    const ConnectionOptions& connection_options) const {
  for (auto supported_medium : connection_options.GetMediums()) {
    if (medium == supported_medium) {
      return true;
    }
  }
  return false;
}

// Get ordered supported connection medium based on local advertising/discovery
// option.
std::vector<location::nearby::proto::connections::Medium>
BasePcpHandler::GetSupportedConnectionMediumsByPriority(
    const ConnectionOptions& local_connection_option) {
  std::vector<location::nearby::proto::connections::Medium>
      supported_mediums_by_priority;
  for (auto medium_by_priority : GetConnectionMediumsByPriority()) {
    if (MediumSupportedByClientOptions(medium_by_priority,
                                       local_connection_option)) {
      supported_mediums_by_priority.push_back(medium_by_priority);
    }
  }
  return supported_mediums_by_priority;
}

void BasePcpHandler::StripOutUnavailableMediums(
    AdvertisingOptions& advertising_options) {
  BooleanMediumSelector& allowed = advertising_options.allowed;

  if (allowed.bluetooth) {
    allowed.bluetooth = mediums_->GetBluetoothClassic().IsAvailable();
  }
  if (allowed.ble) {
    allowed.ble = mediums_->GetBle().IsAvailable();
  }
  if (allowed.web_rtc) {
    allowed.web_rtc = mediums_->GetWebRtc().IsAvailable();
  }
  if (allowed.wifi_lan) {
    allowed.wifi_lan = mediums_->GetWifiLan().IsAvailable();
  }
  if (allowed.wifi_hotspot) {
    allowed.wifi_hotspot = mediums_->GetWifiHotspot().IsAPAvailable();
  }
  if (allowed.wifi_direct) {
    allowed.wifi_direct = mediums_->GetWifiDirect().IsGOAvailable();
  }
  if (allowed.awdl) {
    allowed.awdl =
        NearbyFlags::GetInstance().GetBoolFlag(
            config_package_nearby::nearby_connections_feature::kEnableAwdl) &&
        mediums_->GetAwdl().IsAvailable();
  }
  // Legacy Wi-Fi Aware is promoted to Wi-Fi Aware R4.
  if (allowed.wifi_aware || allowed.wifi_aware_r4) {
    allowed.wifi_aware_r4 = mediums_->GetWifiAware().IsAvailable();
    allowed.wifi_aware = false;
  }
}

OperationResultWithMedium
BasePcpHandler::GetOperationResultWithMediumByResultCode(
    ClientProxy* client, location::nearby::proto::connections::Medium medium,
    int update_index,
    location::nearby::proto::connections::OperationResultCode
        operation_result_code,
    location::nearby::proto::connections::ConnectionMode connection_mode) {
  OperationResultWithMedium operation_result_with_medium;
  operation_result_with_medium.set_medium(medium);
  operation_result_with_medium.set_result_code(operation_result_code);
  operation_result_with_medium.set_result_category(
      client->GetAnalyticsRecorder().GetOperationResultCategory(
          operation_result_code));
  operation_result_with_medium.set_connection_mode(connection_mode);
  operation_result_with_medium.set_update_index(update_index);

  return operation_result_with_medium;
}

void BasePcpHandler::StripOutUnavailableMediums(
    DiscoveryOptions& discovery_options) {
  BooleanMediumSelector& allowed = discovery_options.allowed;

  if (allowed.bluetooth) {
    allowed.bluetooth = mediums_->GetBluetoothClassic().IsAvailable();
  }
  if (allowed.ble) {
    allowed.ble = mediums_->GetBle().IsAvailable();
  }
  if (allowed.web_rtc) {
    allowed.web_rtc = mediums_->GetWebRtc().IsAvailable();
  }
  if (allowed.wifi_lan) {
    allowed.wifi_lan = mediums_->GetWifiLan().IsAvailable();
  }
  if (allowed.wifi_hotspot) {
    allowed.wifi_hotspot = mediums_->GetWifi().IsAvailable() &&
                           mediums_->GetWifiHotspot().IsClientAvailable();
  }
  if (allowed.wifi_direct) {
    allowed.wifi_direct = mediums_->GetWifi().IsAvailable() &&
                          mediums_->GetWifiDirect().IsGCAvailable();
  }
  if (allowed.awdl) {
    allowed.awdl =
        NearbyFlags::GetInstance().GetBoolFlag(
            config_package_nearby::nearby_connections_feature::kEnableAwdl) &&
        mediums_->GetAwdl().IsAvailable();
  }
  // Legacy Wi-Fi Aware is promoted to Wi-Fi Aware R4.
  if (allowed.wifi_aware || allowed.wifi_aware_r4) {
    allowed.wifi_aware_r4 = mediums_->GetWifiAware().IsAvailable();
    allowed.wifi_aware = false;
  }
}

bool BasePcpHandler::HasDiscoveredEndpoint(absl::string_view endpoint_id) {
  absl::MutexLock lock(discovered_endpoint_mutex_);
  return discovered_endpoints_.contains(endpoint_id);
}

std::vector<BasePcpHandler::DiscoveredEndpoint*>
BasePcpHandler::GetDiscoveredEndpoints(const std::string& endpoint_id) {
  std::vector<BasePcpHandler::DiscoveredEndpoint*> result;
  absl::MutexLock lock(discovered_endpoint_mutex_);
  auto it = discovered_endpoints_.equal_range(endpoint_id);
  for (auto item = it.first; item != it.second; item++) {
    result.push_back(item->second.get());
  }
  std::sort(result.begin(), result.end(),
            [this](DiscoveredEndpoint* a, DiscoveredEndpoint* b) -> bool {
              return IsPreferred(*a, *b);
            });

  return result;
}

std::vector<BasePcpHandler::DiscoveredEndpoint*>
BasePcpHandler::GetDiscoveredEndpoints(
    location::nearby::proto::connections::Medium medium) {
  std::vector<BasePcpHandler::DiscoveredEndpoint*> result;
  absl::MutexLock lock(discovered_endpoint_mutex_);
  for (const auto& item : discovered_endpoints_) {
    if (item.second->medium == medium) {
      result.push_back(item.second.get());
    }
  }
  return result;
}

namespace {
std::string GetEndpointLostByMediumAlarmKey(std::int64_t client_id,
                                            absl::string_view endpoint_id,
                                            Medium medium) {
  return absl::StrCat(client_id, "_",
                      location::nearby::proto::connections::Medium_Name(medium),
                      "_", endpoint_id);
}
}  // namespace

void BasePcpHandler::StartEndpointLostByMediumAlarms(
    ClientProxy* client, location::nearby::proto::connections::Medium medium) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  const std::int64_t client_id = client->GetClientId();
  auto discovered_endpoints_medium = GetDiscoveredEndpoints(medium);
  for (const auto* discovered_endpoint : discovered_endpoints_medium) {
    std::string endpoint_id = discovered_endpoint->endpoint_id;
    std::string key =
        GetEndpointLostByMediumAlarmKey(client_id, endpoint_id, medium);
    endpoint_lost_by_medium_alarms_.insert_or_assign(
        key, PendingAlarm{
                 .client_id = client_id,
                 .timer = std::make_unique<ThreadTimer>(
                     serial_executor_,
                     absl::StrCat("EndpointLostByMediumAlarm_", key),
                     absl::Seconds(kEndpointCancelAlarmTimeout),
                     [this, client, endpoint_id, medium,
                      key]() RUN_ON_PCP_HANDLER_THREAD() {
                       if (endpoint_lost_by_medium_alarms_.erase(key) != 0) {
                         for (const auto* endpoint :
                              GetDiscoveredEndpoints(endpoint_id)) {
                           if (endpoint->medium == medium) {
                             OnEndpointLost(client, *endpoint);
                             break;
                           }
                         }
                       }
                     }),
             });
  }
}

void BasePcpHandler::StopEndpointLostByMediumAlarm(
    std::int64_t client_id, absl::string_view endpoint_id,
    location::nearby::proto::connections::Medium medium) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  endpoint_lost_by_medium_alarms_.erase(
      GetEndpointLostByMediumAlarmKey(client_id, endpoint_id, medium));
}

void BasePcpHandler::CancelEndpointLostByMediumAlarms(std::int64_t client_id) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  for (auto it = endpoint_lost_by_medium_alarms_.begin();
       it != endpoint_lost_by_medium_alarms_.end();) {
    if (it->second.client_id == client_id) {
      endpoint_lost_by_medium_alarms_.erase(it++);
    } else {
      ++it;
    }
  }
}

void BasePcpHandler::StripOutWifiHotspotMedium(
    ConnectionInfo& connection_info) {
  bool has_wifi_lan_or_wifi_aware = false;
  bool is_wifi_aware_enabled = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::kEnableWifiAware);
  for (auto medium : connection_info.supported_mediums) {
    // Older peers may still advertise legacy WIFI_AWARE instead of
    // WIFI_AWARE_R4, so check for both.
    if (medium == location::nearby::proto::connections::WIFI_LAN ||
        (is_wifi_aware_enabled &&
         (medium == location::nearby::proto::connections::WIFI_AWARE ||
          medium == location::nearby::proto::connections::WIFI_AWARE_R4))) {
      has_wifi_lan_or_wifi_aware = true;
      break;
    }
  }

  if (has_wifi_lan_or_wifi_aware) {
    connection_info.supported_mediums.erase(
        std::remove(connection_info.supported_mediums.begin(),
                    connection_info.supported_mediums.end(),
                    Medium::WIFI_HOTSPOT),
        connection_info.supported_mediums.end());
  }
}

bool BasePcpHandler::HasOutgoingConnections(ClientProxy* client) const {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  for (const auto& item : pending_connections_) {
    auto& connection = item.second;
    if (connection.client == client && !connection.is_incoming) {
      return true;
    }
  }
  return client->GetNumOutgoingConnections() > 0;
}

bool BasePcpHandler::HasIncomingConnections(ClientProxy* client) const {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  for (const auto& item : pending_connections_) {
    auto& connection = item.second;
    if (connection.client == client && connection.is_incoming) {
      return true;
    }
  }
  return client->GetNumIncomingConnections() > 0;
}

bool BasePcpHandler::CanSendOutgoingConnection(ClientProxy* client) const {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  return true;
}

bool BasePcpHandler::CanReceiveIncomingConnection(ClientProxy* client) const {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  return true;
}

Exception BasePcpHandler::WriteConnectionRequestFrame(
    NearbyDevice::Type device_type, absl::string_view device_proto_bytes,
    const ConnectionInfo& conection_info, EndpointChannel* endpoint_channel) {
  ConnectionsDevice connections_device_frame;
  PresenceDevice presence_device_frame;
  switch (device_type) {
    case NearbyDevice::kConnectionsDevice:
      if (connections_device_frame.ParseFromString(device_proto_bytes)) {
        return endpoint_channel->Write(parser::ForConnectionRequestConnections(
            connections_device_frame, conection_info));
      }
      return {Exception::kInvalidProtocolBuffer};
    case NearbyDevice::kPresenceDevice:
      if (presence_device_frame.ParseFromString(device_proto_bytes)) {
        return endpoint_channel->Write(parser::ForConnectionRequestPresence(
            presence_device_frame, conection_info));
      }
      return {Exception::kInvalidProtocolBuffer};
    default:
      // Legacy.
      return endpoint_channel->Write(
          parser::ForConnectionRequestConnections({}, conection_info));
  }
}

void BasePcpHandler::ProcessPreConnectionInitiationFailure(
    ClientProxy* client, Medium medium, const std::string& endpoint_id,
    EndpointChannel* channel, bool is_incoming, bool log_failure,
    absl::Time start_time, Status status,
    OperationResultCode operation_result_code, Future<Status>* result) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  if (channel != nullptr) {
    channel->Close();
  }

  if (result != nullptr) {
    LOG(INFO) << "Connection failed; aborting future";
    result->Set(status);
  }

  if (log_failure) {
    LogConnectionAttemptFailure(client, medium, endpoint_id, is_incoming,
                                start_time, channel, operation_result_code);
  }
  // result is hold inside a swapper, and saved in PendingConnectionInfo.
  // PendingConnectionInfo destructor will clear the memory of SettableFuture
  // shared_ptr for result.
  pending_connections_.erase(endpoint_id);
}

void BasePcpHandler::ProcessPreConnectionResultFailure(
    ClientProxy* client, const std::string& endpoint_id,
    bool should_call_disconnect_endpoint, const DisconnectionReason& reason) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  auto item = pending_connections_.extract(endpoint_id);
  if (should_call_disconnect_endpoint) {
    endpoint_manager_->DiscardEndpoint(client, endpoint_id, reason);
  }
  client->OnConnectionRejected(endpoint_id, {Status::kError});
}

Status BasePcpHandler::AcceptConnection(ClientProxy* client,
                                        const std::string& endpoint_id,
                                        PayloadListener payload_listener) {
  Future<Status> response;
  RunOnPcpHandlerThread(
      "accept-connection", [this, client, endpoint_id,
                            payload_listener = std::move(payload_listener),
                            &response]() RUN_ON_PCP_HANDLER_THREAD() mutable {
        VLOG(1) << "AcceptConnection: endpoint_id=" << endpoint_id;
        if (!pending_connections_.count(endpoint_id)) {
          LOG(INFO)
              << "AcceptConnection: no pending connection for endpoint_id="
              << endpoint_id;

          response.Set({Status::kEndpointUnknown});
          return;
        }
        auto& connection_info = pending_connections_[endpoint_id];

        // By this point in the flow, connection_info.channel has been
        // nulled out because ownership of that EndpointChannel was passed on to
        // EndpointChannelManager via a call to
        // EndpointManager::registerEndpoint(), so we now need to get access to
        // the EndpointChannel from the authoritative owner.
        std::shared_ptr<EndpointChannel> channel =
            channel_manager_->GetChannelForEndpoint(endpoint_id);
        if (channel == nullptr) {
          LOG(ERROR) << "Channel destroyed before Accept; bring down "
                        "connection: endpoint_id="
                     << endpoint_id;
          ProcessPreConnectionResultFailure(
              client, endpoint_id, /* should_call_disconnect_endpoint= */ true,
              DisconnectionReason::IO_ERROR);
          response.Set({Status::kEndpointUnknown});
          return;
        }

        Exception write_exception =
            channel->Write(parser::ForConnectionResponse(
                Status::kSuccess, client->GetLocalOsInfo(),
                client->GetLocalDeviceName()));
        if (!write_exception.Ok()) {
          LOG(INFO) << "AcceptConnection: failed to send response: endpoint_id="
                    << endpoint_id;
          ProcessPreConnectionResultFailure(
              client, endpoint_id, /* should_call_disconnect_endpoint= */ true,
              DisconnectionReason::IO_ERROR);
          response.Set({Status::kEndpointIoError});
          return;
        }

        LOG(INFO) << "AcceptConnection: accepting locally: endpoint_id="
                  << endpoint_id;
        connection_info.LocalEndpointAcceptedConnection(
            endpoint_id, std::move(payload_listener));
        EvaluateConnectionResult(client, endpoint_id,
                                 false /* can_close_immediately */);
        response.Set({Status::kSuccess});
      });

  return WaitForResult(absl::StrCat("AcceptConnection(", endpoint_id, ")"),
                       client->GetClientId(), &response);
}

Status BasePcpHandler::RejectConnection(ClientProxy* client,
                                        const std::string& endpoint_id) {
  Future<Status> response;
  RunOnPcpHandlerThread(
      "reject-connection",
      [this, client, endpoint_id, &response]() RUN_ON_PCP_HANDLER_THREAD() {
        LOG(INFO) << "RejectConnection: id=" << endpoint_id;
        if (!pending_connections_.count(endpoint_id)) {
          LOG(INFO)
              << "RejectConnection: no pending connection for endpoint_id="
              << endpoint_id;
          response.Set({Status::kEndpointUnknown});
          return;
        }
        auto& connection_info = pending_connections_[endpoint_id];

        // By this point in the flow, connection_info->endpoint_channel_ has
        // been nulled out because ownership of that EndpointChannel was passed
        // on to EndpointChannelManager via a call to
        // EndpointManager::registerEndpoint(), so we now need to get access to
        // the EndpointChannel from the authoritative owner.
        std::shared_ptr<EndpointChannel> channel =
            channel_manager_->GetChannelForEndpoint(endpoint_id);
        if (channel == nullptr) {
          LOG(ERROR)
              << "Channel destroyed before Reject; bring down connection: "
                 "endpoint_id="
              << endpoint_id;
          ProcessPreConnectionResultFailure(
              client, endpoint_id, /* should_call_disconnect_endpoint= */ true,
              DisconnectionReason::IO_ERROR);
          response.Set({Status::kEndpointUnknown});
          return;
        }

        Exception write_exception =
            channel->Write(parser::ForConnectionResponse(
                Status::kConnectionRejected, client->GetLocalOsInfo(),
                client->GetLocalDeviceName()));
        if (!write_exception.Ok()) {
          LOG(INFO) << "RejectConnection: failed to send response: endpoint_id="
                    << endpoint_id;
          ProcessPreConnectionResultFailure(
              client, endpoint_id, /* should_call_disconnect_endpoint= */ true,
              DisconnectionReason::IO_ERROR);
          response.Set({Status::kEndpointIoError});
          return;
        }

        LOG(INFO) << "RejectConnection: rejecting locally: endpoint_id="
                  << endpoint_id;
        connection_info.LocalEndpointRejectedConnection(endpoint_id);
        EvaluateConnectionResult(client, endpoint_id,
                                 false /* can_close_immediately */);
        response.Set({Status::kSuccess});
      });

  return WaitForResult(absl::StrCat("RejectConnection(", endpoint_id, ")"),
                       client->GetClientId(), &response);
}

void BasePcpHandler::OnIncomingFrame(
    OfflineFrame& frame, const std::string& endpoint_id, ClientProxy* client,
    location::nearby::proto::connections::Medium medium) {
  absl::Notification notification;
  bool scheduled = RunOnPcpHandlerThread(
      "incoming-frame",
      [this, client, endpoint_id, frame,
       &notification]() RUN_ON_PCP_HANDLER_THREAD() {
        absl::Cleanup release_caller = [&notification] {
          notification.Notify();
        };
        LOG(INFO) << "OnConnectionResponse: endpoint_id=" << endpoint_id;

        if (client->HasRemoteEndpointResponded(endpoint_id)) {
          LOG(INFO) << "OnConnectionResponse: already handled; endpoint_id="
                    << endpoint_id;
          return;
        }

        const ConnectionResponseFrame& connection_response =
            frame.v1().connection_response();

        // For backward compatible, here still check both status and
        // response parameters until the response feature is roll out in all
        // supported devices.
        bool accepted = false;
        if (connection_response.has_response()) {
          accepted =
              connection_response.response() == ConnectionResponseFrame::ACCEPT;
        } else {
          accepted = connection_response.status() == Status::kSuccess;
        }
        if (accepted) {
          LOG(INFO) << "OnConnectionResponse: remote accepted; endpoint_id="
                    << endpoint_id;
          client->RemoteEndpointAcceptedConnection(endpoint_id);
        } else {
          LOG(INFO) << "OnConnectionResponse: remote rejected; endpoint_id="
                    << endpoint_id
                    << "; status=" << connection_response.status();
          client->RemoteEndpointRejectedConnection(endpoint_id);
        }

        if (connection_response.has_os_info()) {
          client->SetRemoteOsInfo(endpoint_id, connection_response.os_info());
        }

        if (connection_response.has_safe_to_disconnect_version()) {
          LOG(INFO) << "[safe-to-disconnect]: endpoint_id=" << endpoint_id
                    << "; Version = "
                    << connection_response.safe_to_disconnect_version();
          client->SetRemoteSafeToDisconnectVersion(
              endpoint_id, connection_response.safe_to_disconnect_version());
        }
        channel_manager_->UpdateSafeToDisconnectForEndpoint(
            endpoint_id, client->IsSafeToDisconnectEnabled(endpoint_id));
        EvaluateConnectionResult(client, endpoint_id,
                                 /* can_close_immediately= */ true);

        if (connection_response.has_wifi_direct_device_name()) {
          client->SetRemoteDeviceName(
              endpoint_id, connection_response.wifi_direct_device_name());
        }
      });
  if (scheduled) {
    notification.WaitForNotification();
  }
}

void BasePcpHandler::OnEndpointDisconnect(
    ClientProxy* client, const std::string& service_id,
    const std::string& endpoint_id,
    std::shared_ptr<absl::Notification> barrier, DisconnectionReason reason) {
  if (stop_.Get()) {
    barrier->Notify();
    return;
  }
  if (!RunOnPcpHandlerThread(
          "on-endpoint-disconnect",
          [this, client, endpoint_id, barrier,
           reason]() RUN_ON_PCP_HANDLER_THREAD() {
            auto item = pending_alarms_.find(endpoint_id);
            if (item != pending_alarms_.end()) {
              pending_alarms_.erase(item);
            }
            ProcessPreConnectionResultFailure(
                client, endpoint_id,
                /* should_call_disconnect_endpoint= */ false, reason);
            barrier->Notify();
          })) {
    barrier->Notify();
  }
}

BluetoothDevice BasePcpHandler::GetRemoteBluetoothDevice(
    MacAddress remote_bluetooth_mac_address) {
  return mediums_->GetBluetoothClassic().GetRemoteDevice(
      remote_bluetooth_mac_address);
}

void BasePcpHandler::OnEndpointFound(
    ClientProxy* client, std::shared_ptr<DiscoveredEndpoint> endpoint) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  // Check if we've seen this endpoint ID before.
  std::string& endpoint_id = endpoint->endpoint_id;
  LOG(INFO) << "OnEndpointFound: id=" << endpoint_id << ", medium="
            << location::nearby::proto::connections::Medium_Name(
                   endpoint->medium)
            << " [enter]";
  absl::MutexLock lock(discovered_endpoint_mutex_);
  auto range = discovered_endpoints_.equal_range(endpoint->endpoint_id);
  bool is_range_empty = range.first == range.second;
  DiscoveredEndpoint* owned_endpoint = nullptr;
  for (auto& item = range.first; item != range.second; ++item) {
    auto& discovered_endpoint = item->second;
    if (client->IsDctEnabled()) {
      // Because the DCT endpoint info is mocked on BLE, we need to specially
      // handle it to avoid device refresh between different mediums.
      if (discovered_endpoint->medium == endpoint->medium) {
        LOG(INFO) << "Ignore the dup endpoint info on medium "
                  << location::nearby::proto::connections::Medium_Name(
                         endpoint->medium);
        return;
      }
    } else {
      if (discovered_endpoint->endpoint_info != endpoint->endpoint_info) {
        // Endpoint info should be same for an endpoint ID. If it is changed,
        // we should reset discovered endpoints of the endpoint ID, and use the
        // new endpoint info and medium as discovered endpoint.
        LOG(INFO) << "Endpoint info of endpoint " << endpoint_id
                  << " changed on medium "
                  << location::nearby::proto::connections::Medium_Name(
                         endpoint->medium);
        // Report endpoint lost
        client->OnEndpointLost(endpoint->service_id, endpoint->endpoint_id);
        // Reset discovered endpoints
        discovered_endpoints_.erase(item->first);
        // Add the endpoint as discovered endpoint.
        owned_endpoint =
            discovered_endpoints_.emplace(endpoint_id, std::move(endpoint))
                ->second.get();
        StopEndpointLostByMediumAlarm(client->GetClientId(),
                                      owned_endpoint->endpoint_id,
                                      owned_endpoint->medium);
        client->OnEndpointFound(
            owned_endpoint->service_id, owned_endpoint->endpoint_id,
            owned_endpoint->endpoint_info, owned_endpoint->medium);
        return;
      }
      if (discovered_endpoint->medium == endpoint->medium) {
        LOG(INFO) << "Ignore the dup endpoint info on medium "
                  << location::nearby::proto::connections::Medium_Name(
                         endpoint->medium);
        return;
      }
    }
  }

  owned_endpoint =
      discovered_endpoints_.emplace(endpoint_id, std::move(endpoint))
          ->second.get();

  LOG(INFO) << "Adding new medium for endpoint: endpoint_id=" << endpoint_id
            << "; medium="
            << location::nearby::proto::connections::Medium_Name(
                   owned_endpoint->medium);

  // Range is empty: this is the first endpoint we discovered so far.
  // Report this endpoint_id to client.
  if (is_range_empty) {
    // And, as it's the first time, report it to the client.
    client->OnEndpointFound(
        owned_endpoint->service_id, owned_endpoint->endpoint_id,
        owned_endpoint->endpoint_info, owned_endpoint->medium);
  }
}

void BasePcpHandler::OnEndpointLost(
    ClientProxy* client, const BasePcpHandler::DiscoveredEndpoint& endpoint) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  // Look up the DiscoveredEndpoint we have in our cache.
  LOG(INFO) << "OnEndpointLost: id=" << endpoint.endpoint_id << " on medium="
            << location::nearby::proto::connections::Medium_Name(
                   endpoint.medium);
  absl::MutexLock lock(discovered_endpoint_mutex_);
  auto range = discovered_endpoints_.equal_range(endpoint.endpoint_id);
  bool is_range_empty = range.first == range.second;
  if (is_range_empty) {
    LOG(INFO) << "No previous endpoint (nothing to lose): endpoint_id="
              << endpoint.endpoint_id;
    return;
  }
  int count = discovered_endpoints_.count(endpoint.endpoint_id);
  absl::btree_multimap<std::string,
                       std::shared_ptr<DiscoveredEndpoint>>::iterator item;
  for (item = range.first; item != range.second; ++item) {
    auto& discovered_endpoint = item->second;
    if (discovered_endpoint->medium != endpoint.medium) continue;

    // Validate that the cached endpoint has the same info as the one reported
    // as onLost. If the info differs, we still remove it. This likely means
    // that the remote device changed their info. We reported onFound for the
    // new info and are just now figuring out that we lost the old info.
    if (discovered_endpoint->endpoint_info != endpoint.endpoint_info) {
      LOG(INFO) << "Previous endpoint name mismatch; passed="
                << absl::BytesToHexString(endpoint.endpoint_info.data())
                << "; expected="
                << absl::BytesToHexString(
                       discovered_endpoint->endpoint_info.data());
    }
    LOG(INFO) << "Erase Endpoint " << endpoint.endpoint_id << " on Medium "
              << location::nearby::proto::connections::Medium_Name(
                     discovered_endpoint->medium);
    if (--count == 0) {
      client->OnEndpointLost(endpoint.service_id, endpoint.endpoint_id);
    }
    discovered_endpoints_.erase(item);
    break;
  }
}

void BasePcpHandler::OnInstantLost(ClientProxy* client,
                                   const std::string& endpoint_id,
                                   const ByteArray& endpoint_info) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  LOG(INFO) << "OnInstantLost: id=" << endpoint_id;
  std::vector<BasePcpHandler::DiscoveredEndpoint*> discovered_endpoints =
      GetDiscoveredEndpoints(endpoint_id);
  if (discovered_endpoints.empty()) {
    return;
  }

  for (auto& discovered_endpoint : discovered_endpoints) {
    if (discovered_endpoint->endpoint_info == endpoint_info) {
      OnEndpointLost(client, *discovered_endpoint);
    }
  }

  LOG(INFO) << "Reported lost endpoint " << endpoint_id << " on all mediums.";
}

Status BasePcpHandler::UpdateAdvertisingOptions(
    ClientProxy* client, absl::string_view service_id,
    const AdvertisingOptions& advertising_options) {
  Future<Status> status;
  RunOnPcpHandlerThread(
      "update-advertising-options",
      [this, client, service_id, advertising_options, &status]()
          RUN_ON_PCP_HANDLER_THREAD() mutable {
            StartOperationResult result = UpdateAdvertisingOptionsImpl(
                client, service_id, client->GetLocalEndpointId(),
                client->GetLocalEndpointInfo(), advertising_options);
            if (!result.status.Ok()) {
              status.Set(result.status);
              return;
            }
            client->UpdateAdvertisingOptions(advertising_options);
            status.Set({Status::kSuccess});
          });
  return status.Get().GetResult();
}

Status BasePcpHandler::UpdateDiscoveryOptions(
    ClientProxy* client, absl::string_view service_id,
    const DiscoveryOptions& discovery_options) {
  Future<Status> status;
  RunOnPcpHandlerThread(
      "update-discovery-options",
      [this, client, service_id, discovery_options, &status]()
          RUN_ON_PCP_HANDLER_THREAD() mutable {
            StartOperationResult result = UpdateDiscoveryOptionsImpl(
                client, service_id, client->GetLocalEndpointId(),
                client->GetLocalEndpointInfo(), discovery_options);
            if (!result.status.Ok()) {
              status.Set(result.status);
              return;
            }
            client->UpdateDiscoveryOptions(discovery_options);
            status.Set({Status::kSuccess});
          });
  return status.Get().GetResult();
}

bool BasePcpHandler::NeedsToTurnOffAdvertisingMedium(
    Medium medium, const AdvertisingOptions& old_options,
    const AdvertisingOptions& new_options) {
  auto old_enabled_mediums = old_options.allowed.GetMediums(/*value=*/true);
  auto new_disabled_mediums = new_options.allowed.GetMediums(/*value=*/false);
  return (std::find(old_enabled_mediums.begin(), old_enabled_mediums.end(),
                    medium) != old_enabled_mediums.end()) &&
         (std::find(new_disabled_mediums.begin(), new_disabled_mediums.end(),
                    medium) != new_disabled_mediums.end());
}

bool BasePcpHandler::NeedsToTurnOffDiscoveryMedium(
    Medium medium, const DiscoveryOptions& old_options,
    const DiscoveryOptions& new_options) {
  auto old_enabled_mediums = old_options.allowed.GetMediums(/*value=*/true);
  auto new_disabled_mediums = new_options.allowed.GetMediums(/*value=*/false);
  return (std::find(old_enabled_mediums.begin(), old_enabled_mediums.end(),
                    medium) != old_enabled_mediums.end()) &&
         (std::find(new_disabled_mediums.begin(), new_disabled_mediums.end(),
                    medium) != new_disabled_mediums.end());
}

bool BasePcpHandler::IsPreferred(
    const BasePcpHandler::DiscoveredEndpoint& new_endpoint,
    const BasePcpHandler::DiscoveredEndpoint& old_endpoint) {
  std::vector<location::nearby::proto::connections::Medium> mediums =
      GetConnectionMediumsByPriority();
  // Make sure the comparator is irreflexive, so we have a strict weak ordering.
  if (new_endpoint.medium != old_endpoint.medium) {
    // As we iterate through the list of mediums, we see if we run into the new
    // endpoint's medium or the old endpoint's medium first.
    for (const auto& medium : mediums) {
      if (medium == new_endpoint.medium) {
        // The new endpoint's medium came first. It's preferred!
        return true;
      }

      if (medium == old_endpoint.medium) {
        // The old endpoint's medium came first. Stick with the old endpoint!
        return false;
      }
    }
  }
  std::string medium_string;
  for (const auto& medium : mediums) {
    absl::StrAppend(&medium_string, medium, "; ");
  }
  LOG(ERROR) << "Failed to find either " << new_endpoint.medium << " or "
             << old_endpoint.medium
             << " in the list of locally supported mediums despite "
                "expecting to find both, when deciding which medium "
             << medium_string << " is preferred.";
  return false;
}

bool BasePcpHandler::IsAcceptingIncomingConnections(std::int64_t client_id) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  return active_advertising_client_ids_.contains(client_id) ||
         active_listening_client_ids_.contains(client_id);
}

bool BasePcpHandler::IsDiscoveringClient(std::int64_t client_id) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  return active_discovering_client_ids_.contains(client_id);
}

Exception BasePcpHandler::OnIncomingConnection(
    ClientProxy* client, const ByteArray& remote_endpoint_info,
    std::unique_ptr<EndpointChannel> channel,
    location::nearby::proto::connections::Medium medium,
    NearbyDevice::Type listening_device_type) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  absl::Time start_time = SystemClock::ElapsedRealtime();

  //  Fixes an NPE in ClientProxy.OnConnectionAccepted. The crash happened when
  //  the client stopped advertising and we nulled out state, followed by an
  //  incoming connection where we attempted to check that state.
  if (!client->IsAdvertising() &&
      !client->IsListeningForIncomingConnections()) {
    LOG(WARNING) << "Ignoring incoming connection on medium "
                 << location::nearby::proto::connections::Medium_Name(
                        channel->GetMedium())
                 << " because client=" << client->GetClientId()
                 << " is no longer waiting for incoming connections.";
    return {Exception::kIo};
  }

  // Endpoints connecting to us will always tell us about themselves first.
  ExceptionOr<OfflineFrame> wrapped_frame =
      ReadConnectionRequestFrame(channel.get());

  if (!wrapped_frame.ok()) {
    if (wrapped_frame.exception()) {
      LOG(ERROR) << "Failed to parse incoming connection request; client="
                 << client->GetClientId() << "; device="
                 << absl::BytesToHexString(remote_endpoint_info.data())
                 << "with error: " << wrapped_frame.exception();
      // Do not log connection failure if no data is received from the channel.
      // This prevents logging Wifi connection failure when mDNS client connects
      // to test the connection.
      ProcessPreConnectionInitiationFailure(
          client, medium, /*endpoint_id=*/"", channel.get(),
          /*is_incoming=*/true,
          /*log_failure=*/wrapped_frame.exception() != Exception::kNoData,
          start_time, {Status::kError},
          AnalyticsRecorder::GetChannelIoErrorResultCodeFromMedium(medium),
          nullptr);
    }
    return wrapped_frame.GetException();
  }

  OfflineFrame& frame = wrapped_frame.result();
  const ConnectionRequestFrame& connection_request =
      frame.v1().connection_request();
  LOG(INFO) << "In onIncomingConnection("
            << location::nearby::proto::connections::Medium_Name(
                   channel->GetMedium())
            << ") for client=" << client->GetClientId()
            << ", read ConnectionRequestFrame from endpoint(id="
            << connection_request.endpoint_id() << ")";
  if (client->IsConnectedToEndpoint(connection_request.endpoint_id())) {
    LOG(ERROR) << "Incoming connection on medium "
               << location::nearby::proto::connections::Medium_Name(
                      channel->GetMedium())
               << " was denied because we're "
                  "already connected to endpoint(id="
               << connection_request.endpoint_id() << ").";
    return {Exception::kIo};
  }

  // If we've already sent out a connection request to this endpoint, then this
  // is where we need to decide which connection to break.
  if (BreakTie(client, connection_request.endpoint_id(),
               connection_request.nonce(), channel.get())) {
    return {Exception::kSuccess};
  }

  // If our child class says we can't accept any more incoming connections,
  // listen to them.
  if (client->ShouldEnforceTopologyConstraints() &&
      !CanReceiveIncomingConnection(client)) {
    LOG(ERROR) << "Incoming connections are currently disallowed.";
    return {Exception::kIo};
  }

  // Make sure we only accept connections from the device type we're explicitly
  // listening to.
  NearbyDevice::Type incoming_type =
      connection_request.has_connections_device()
          ? NearbyDevice::Type::kConnectionsDevice
      : connection_request.has_presence_device()
          ? NearbyDevice::Type::kPresenceDevice
          // Legacy clients will be treated as Connections devices.
          : NearbyDevice::Type::kConnectionsDevice;
  if (listening_device_type != incoming_type) {
    LOG(WARNING) << "Device requesting a connection is the wrong type."
                 << "Expected type: " << listening_device_type
                 << ", got type: " << incoming_type;
    return {Exception::kIo};
  }

  // The ConnectionRequest frame has two fields that both contain the
  // EndpointInfo. The legacy field stores it as a string while the newer field
  // stores it as a byte array. We'll attempt to grab from the newer field, but
  // will accept the older string if it's all that exists.
  const ByteArray endpoint_info{connection_request.has_endpoint_info()
                                    ? connection_request.endpoint_info()
                                    : connection_request.endpoint_name()};

  // Retrieve the keep-alive frame interval and timeout fields. If the frame
  // doesn't have those fields, we need to get them as default from feature
  // flags to prevent 0-values causing thread ill.
  ConnectionOptions connection_options;
  connection_options.keep_alive_interval_millis = 0;
  connection_options.keep_alive_timeout_millis = 0;
  if (connection_request.has_keep_alive_interval_millis() &&
      connection_request.has_keep_alive_timeout_millis()) {
    connection_options.keep_alive_interval_millis =
        connection_request.keep_alive_interval_millis();
    connection_options.keep_alive_timeout_millis =
        connection_request.keep_alive_timeout_millis();
  }
  if (connection_options.keep_alive_interval_millis == 0 ||
      connection_options.keep_alive_timeout_millis == 0 ||
      connection_options.keep_alive_interval_millis >=
          connection_options.keep_alive_timeout_millis) {
    LOG(WARNING) << "Incoming connection has wrong keep-alive frame interval="
                 << connection_options.keep_alive_interval_millis
                 << ", timeout=" << connection_options.keep_alive_timeout_millis
                 << " values; correct them as default.";
    FeatureFlags::Flags flags = FeatureFlags::GetInstance().GetFlags();
    connection_options.keep_alive_interval_millis =
        flags.keep_alive_interval_millis;
    connection_options.keep_alive_timeout_millis =
        flags.keep_alive_timeout_millis;
  }

  const MediumMetadata& medium_metadata = connection_request.medium_metadata();
  ConnectionInfo& connection_info = connection_options.connection_info;
  connection_info.supports_5_ghz = medium_metadata.supports_5_ghz();
  connection_info.bssid = medium_metadata.bssid();
  connection_info.ap_frequency = medium_metadata.ap_frequency();
  if (medium_metadata.has_medium_role()) {
    connection_info.medium_role.emplace(medium_metadata.medium_role());
  }
  if (medium_metadata.has_medium_role()) {
    LOG(INFO)
        << connection_request.endpoint_id()
        << "'s WIFI information: is_supports_5_ghz="
        << connection_info.supports_5_ghz << "; bssid=" << connection_info.bssid
        << "; ap_frequency=" << connection_info.ap_frequency
        << "Mhz; support_wifi_direct_group_owner="
        << medium_metadata.medium_role().support_wifi_direct_group_owner()
        << "; support_wifi_direct_group_client="
        << medium_metadata.medium_role().support_wifi_direct_group_client()
        << "; support_wifi_hotspot_host="
        << medium_metadata.medium_role().support_wifi_hotspot_host()
        << "; support_wifi_hotspot_client="
        << medium_metadata.medium_role().support_wifi_hotspot_client()
        << "; support_wifi_aware_publisher="
        << medium_metadata.medium_role().support_wifi_aware_publisher()
        << "; support_wifi_aware_subscriber="
        << medium_metadata.medium_role().support_wifi_aware_subscriber()
        << "; support_awdl_publisher="
        << medium_metadata.medium_role().support_awdl_publisher()
        << "; support_awdl_subscriber="
        << medium_metadata.medium_role().support_awdl_subscriber();
  } else {
    LOG(INFO) << connection_request.endpoint_id()
              << "'s WIFI information: is_supports_5_ghz="
              << connection_info.supports_5_ghz
              << "; bssid=" << connection_info.bssid
              << "; ap_frequency=" << connection_info.ap_frequency
              << "Mhz; has no mediumRole";
  }
  connection_info.supported_wifi_direct_auth_types =
      parser::MediumMetadataWFDAuthTypesToWFDAuthTypes(medium_metadata);
  if (!connection_info.supported_wifi_direct_auth_types.empty()) {
    LOG(INFO) << connection_request.endpoint_id()
              << "'s supported WifiDirect auth types: "
              << absl::StrJoin(
                     connection_info.supported_wifi_direct_auth_types, ", ",
                     [](std::string* out, int auth_type) {
                       absl::StrAppend(
                           out,
                           WifiDirectAuthType_Name(
                               static_cast<WifiDirectAuthType>(auth_type)));
                     });
  }

  // We've successfully connected to the device, and are now about to jump on to
  // the EncryptionRunner thread to start running our encryption protocol. We'll
  // mark ourselves as pending in case we get another call to RequestConnection
  // or OnIncomingConnection, so that we can cancel the connection if needed.
  // Not using designated initializers here since the VS C++ compiler errors
  // out indicating that MediumSelector<bool> is not an aggregate
  PendingConnectionInfo pending_connection_info{};
  pending_connection_info.client = client;
  pending_connection_info.remote_endpoint_info = endpoint_info;
  pending_connection_info.nonce = connection_request.nonce();
  pending_connection_info.is_incoming = true;
  pending_connection_info.start_time = start_time;
  pending_connection_info.listener =
      client->GetAdvertisingOrIncomingConnectionListener();
  pending_connection_info.connection_options = connection_options;
  pending_connection_info.supported_mediums =
      parser::ConnectionRequestMediumsToMediums(connection_request);
  pending_connection_info.medium = channel->GetMedium();
  pending_connection_info.channel = std::move(channel);

  auto [it, inserted] = pending_connections_.emplace(
      connection_request.endpoint_id(), std::move(pending_connection_info));
  // This should not happen since BreakTie() above should have checked that
  // the endpoint_id is not already in pending_connections_.
  if (!inserted) {
    LOG(ERROR) << "Failed to add incoming connection to pending set; "
                  "endpoint_id="
               << connection_request.endpoint_id()
               << ". Likely a collision with an existing pending connection.";
    return {Exception::kIo};
  }
  std::shared_ptr<EndpointChannel> endpoint_channel = it->second.channel;

  // Next, we'll set up encryption.
  encryption_runner_.StartServer(
      client->GetClientId(), connection_request.endpoint_id(), endpoint_channel,
      GetResultListener(endpoint_channel));
  return {Exception::kSuccess};
}

bool BasePcpHandler::BreakTie(ClientProxy* client,
                              const std::string& endpoint_id,
                              std::int32_t incoming_nonce,
                              EndpointChannel* endpoint_channel) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  auto it = pending_connections_.find(endpoint_id);
  if (it != pending_connections_.end()) {
    BasePcpHandler::PendingConnectionInfo& pending_connection_info = it->second;

    LOG(INFO) << "In onIncomingConnection("
              << location::nearby::proto::connections::Medium_Name(
                     endpoint_channel->GetMedium())
              << ") for client=" << client->GetClientId()
              << ", found a collision with endpoint " << endpoint_id
              << ". We've already sent a connection request to them with nonce "
              << pending_connection_info.nonce
              << ", but they're also trying to connect to us with nonce "
              << incoming_nonce;
    // Break the lowest connection. In the (extremely) rare case of a tie, break
    // both.
    if (pending_connection_info.nonce > incoming_nonce) {
      // Our connection won! Clean up their connection.
      endpoint_channel->Close();

      LOG(INFO) << "In onIncomingConnection("
                << location::nearby::proto::connections::Medium_Name(
                       endpoint_channel->GetMedium())
                << ") for client=" << client->GetClientId()
                << ", cleaned up the collision with endpoint " << endpoint_id
                << " by closing their channel.";
      return true;
    } else if (pending_connection_info.nonce < incoming_nonce) {
      // Aw, we lost. Clean up our connection, and then we'll let their
      // connection continue on.
      ProcessTieBreakLoss(client, endpoint_id, &pending_connection_info);
      LOG(INFO)
          << "In onIncomingConnection("
          << location::nearby::proto::connections::Medium_Name(
                 endpoint_channel->GetMedium())
          << ") for client=" << client->GetClientId()
          << ", cleaned up the collision with endpoint " << endpoint_id
          << " by closing our channel and notifying our client of the failure.";
    } else {
      // Oh. Huh. We both lost. Well, that's awkward. We'll clean up both and
      // just force the devices to retry.
      endpoint_channel->Close();
      ProcessTieBreakLoss(client, endpoint_id, &pending_connection_info);

      LOG(INFO)
          << "In onIncomingConnection("
          << location::nearby::proto::connections::Medium_Name(
                 endpoint_channel->GetMedium())
          << ") for client=" << client->GetClientId()
          << ", cleaned up the collision with endpoint " << endpoint_id
          << " by closing both channels. Our nonces were identical, so we "
             "couldn't decide which channel to use.";
      return true;
    }
  }

  return false;
}

Status BasePcpHandler::VerifyConnectionRequest(const std::string& endpoint_id,
                                               ClientProxy* client) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  // If we already have a pending connection, then we shouldn't allow any
  // more outgoing connections to this endpoint.
  if (pending_connections_.count(endpoint_id)) {
    LOG(INFO) << "In requestConnection(), connection requested with "
                 "endpoint(id="
              << endpoint_id
              << "), but we already have a pending connection with them.";
    return {Status::kAlreadyConnectedToEndpoint};
  }

  // If our child class says we can't send any more outgoing connections,
  // listen to them.
  if (client->ShouldEnforceTopologyConstraints() &&
      !CanSendOutgoingConnection(client)) {
    LOG(INFO) << "In requestConnection(), client=" << client->GetClientId()
              << " attempted a connection with endpoint(id=" << endpoint_id
              << "), but outgoing connections are disallowed";
    return {Status::kOutOfOrderApiCall};
  }
  return {Status::kSuccess};
}

void BasePcpHandler::ProcessTieBreakLoss(
    ClientProxy* client, const std::string& endpoint_id,
    BasePcpHandler::PendingConnectionInfo* pending_connection_info) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  ProcessPreConnectionInitiationFailure(
      client, pending_connection_info->medium, endpoint_id,
      pending_connection_info->channel.get(),
      pending_connection_info->is_incoming, /*log_failure=*/true,
      pending_connection_info->start_time, {Status::kEndpointIoError},
      OperationResultCode::CLIENT_PROCESS_TIE_BREAK_LOSS,
      pending_connection_info->result.lock().get());
  ProcessPreConnectionResultFailure(client, endpoint_id,
                                    /* should_call_disconnect_endpoint= */ true,
                                    DisconnectionReason::IO_ERROR);
}

bool BasePcpHandler::AppendRemoteBluetoothMacAddressEndpoint(
    const std::string& endpoint_id, MacAddress remote_bluetooth_mac_address,
    const DiscoveryOptions& local_discovery_options) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  if (!local_discovery_options.allowed.bluetooth) {
    return false;
  }
  absl::MutexLock lock(discovered_endpoint_mutex_);

  auto it = discovered_endpoints_.equal_range(endpoint_id);
  if (it.first == it.second) {
    return false;
  }
  auto endpoint = it.first->second.get();
  for (auto item = it.first; item != it.second; item++) {
    if (item->second->medium ==
        location::nearby::proto::connections::Medium::BLUETOOTH) {
      LOG(INFO)
          << "Cannot append remote Bluetooth MAC Address endpoint, because "
             "the endpoint has already been found over Bluetooth ["
          << remote_bluetooth_mac_address.ToString() << "]";
      return false;
    }
  }

  auto remote_bluetooth_device =
      GetRemoteBluetoothDevice(remote_bluetooth_mac_address);
  if (!remote_bluetooth_device.IsValid()) {
    LOG(INFO)
        << "Cannot append remote Bluetooth MAC Address endpoint, because a "
           "valid Bluetooth device could not be derived ["
        << remote_bluetooth_mac_address.ToString() << "]";
    return false;
  }

  auto bluetooth_endpoint =
      std::make_shared<BluetoothEndpoint>(BluetoothEndpoint{
          {endpoint_id, endpoint->endpoint_info, endpoint->service_id,
           location::nearby::proto::connections::Medium::BLUETOOTH,
           WebRtcState::kUnconnectable},
          remote_bluetooth_device,
          remote_bluetooth_mac_address,
          BluetoothEndpoint::GetDeviceIdentity(remote_bluetooth_device),
      });

  discovered_endpoints_.emplace(endpoint_id, std::move(bluetooth_endpoint));
  return true;
}

bool BasePcpHandler::AppendWebRTCEndpoint(
    const std::string& endpoint_id,
    const DiscoveryOptions& local_discovery_options) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  if (!local_discovery_options.allowed.web_rtc) {
    return false;
  }
  absl::MutexLock lock(discovered_endpoint_mutex_);

  bool should_connect_web_rtc = false;
  auto it = discovered_endpoints_.equal_range(endpoint_id);
  if (it.first == it.second) return false;
  auto endpoint = it.first->second.get();
  for (auto item = it.first; item != it.second; item++) {
    if (item->second->web_rtc_state != WebRtcState::kUnconnectable) {
      should_connect_web_rtc = true;
      break;
    }
  }
  if (!should_connect_web_rtc) return false;

  auto webrtc_endpoint = std::make_shared<WebRtcEndpoint>(WebRtcEndpoint{
      {endpoint_id, endpoint->endpoint_info, endpoint->service_id,
       location::nearby::proto::connections::Medium::WEB_RTC,
       WebRtcState::kConnectable},
  });

  discovered_endpoints_.emplace(endpoint_id, std::move(webrtc_endpoint));
  return true;
}

void BasePcpHandler::EvaluateConnectionResult(ClientProxy* client,
                                              const std::string& endpoint_id,
                                              bool can_close_immediately) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  // Short-circuit immediately if we're not in an actionable state yet. We will
  // be called again once the other side has made their decision.
  bool is_connection_accepted = client->IsConnectionAccepted(endpoint_id);
  if (!is_connection_accepted && !client->IsConnectionRejected(endpoint_id)) {
    if (!client->HasLocalEndpointResponded(endpoint_id)) {
      LOG(INFO)
          << "ConnectionResult: local client did not respond; endpoint_id="
          << endpoint_id;
    } else if (!client->HasRemoteEndpointResponded(endpoint_id)) {
      LOG(INFO)
          << "ConnectionResult: remote client did not respond; endpoint_id="
          << endpoint_id;
    }
    return;
  }

  // Clean up the endpoint channel from our list of 'pending' connections. It's
  // no longer pending.
  auto it = pending_connections_.find(endpoint_id);
  if (it == pending_connections_.end()) {
    LOG(INFO) << "No pending connection to evaluate; endpoint_id="
              << endpoint_id;
    return;
  }

  auto pair = pending_connections_.extract(it);
  BasePcpHandler::PendingConnectionInfo& pending_connection_info =
      pair.mapped();
  std::shared_ptr<EndpointChannel> endpint_channel =
      channel_manager_->GetChannelForEndpoint(endpoint_id);
  if (endpint_channel == nullptr) {
    LOG(WARNING) << "No endpint channel for endpoint_id=" << endpoint_id;
    return;
  }

  Medium medium = endpint_channel->GetMedium();

  Status response_code;
  if (is_connection_accepted) {
    LOG(INFO) << "Pending connection accepted; endpoint_id=" << endpoint_id;
    response_code = {Status::kSuccess};

    // Both sides have accepted, so we can now start talking over encrypted
    // channels
    // Now, after both parties accepted connection (presumably after verifying &
    // matching security tokens), we are allowed to extract the shared key.
    auto ukey2 = std::move(pending_connection_info.ukey2);
    bool succeeded = ukey2->VerifyHandshake();
    CHECK(succeeded);  // If this fails, it's a UKEY2 protocol bug.
    auto context = ukey2->ToConnectionContext();
    CHECK(context);  // there is no way how this can fail, if Verify succeeded.
    // If it did, it's a UKEY2 protocol bug.

    if (!channel_manager_->EncryptChannelForEndpoint(endpoint_id,
                                                     std::move(context))) {
      response_code = {Status::kEndpointUnknown};
    }
  } else {
    LOG(INFO) << "Pending connection rejected; endpoint_id=" << endpoint_id;
    response_code = {Status::kConnectionRejected};
  }

  // If the connection failed, clean everything up and short circuit.
  if (!response_code.Ok()) {
    client->OnConnectionRejected(endpoint_id, response_code);

    // Clean up the channel in EndpointManager if it's no longer required.
    if (can_close_immediately) {
      endpoint_manager_->DiscardEndpoint(client, endpoint_id,
                                         DisconnectionReason::UNFINISHED);
    } else {
      ScheduleDelayedCloseAlarm(client, endpoint_id);
    }

    return;
  }

  client->GetAnalyticsRecorder().OnConnectionEstablished(
      endpoint_id, medium, pending_connection_info.connection_token);

  // Invoke the client callback to let it know of the connection result.
  client->OnConnectionAccepted(endpoint_id);

  // Report the current bandwidth to the client
  if (FeatureFlags::GetInstance()
          .GetFlags()
          .support_web_rtc_non_cellular_medium) {
    if (medium == Medium::WEB_RTC && !mediums_->GetWebRtc().IsUsingCellular()) {
      medium = Medium::WEB_RTC_NON_CELLULAR;
    }
  }
  client->OnBandwidthChanged(endpoint_id, medium);

  LOG(INFO) << "Connection accepted on Medium:"
            << location::nearby::proto::connections::Medium_Name(medium);

  // Kick off the bandwidth upgrade for incoming connections.
  if (pending_connection_info.is_incoming && client->AutoUpgradeBandwidth()) {
    bwu_manager_->InitiateBwuForEndpoint(client, endpoint_id);
  }
}

void BasePcpHandler::ScheduleDelayedCloseAlarm(ClientProxy* absl_nonnull client,
                                               absl::string_view endpoint_id) {
  NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
  pending_alarms_.insert_or_assign(
      std::string(endpoint_id),
      PendingAlarm{
          .client_id = client->GetClientId(),
          .timer = std::make_unique<ThreadTimer>(
              serial_executor_,
              "BasePcpHandler.evaluateConnectionResult() delayed close",
              kRejectedConnectionCloseDelay,
              [this, client, endpoint_id = std::string(endpoint_id)]()
                  RUN_ON_PCP_HANDLER_THREAD() {
                    pending_alarms_.erase(endpoint_id);
                    endpoint_manager_->DiscardEndpoint(
                        client, endpoint_id, DisconnectionReason::UNFINISHED);
                  }),
      });
}

ExceptionOr<OfflineFrame> BasePcpHandler::ReadConnectionRequestFrame(
    EndpointChannel* endpoint_channel) {
  if (endpoint_channel == nullptr) {
    return ExceptionOr<OfflineFrame>(Exception::kIo);
  }

  // To avoid a device connecting but never sending their introductory frame, we
  // time out the connection after a certain amount of time.
  CancelableAlarm timeout_alarm(
      absl::StrCat("PcpHandler(", this->GetStrategy().GetName(),
                   ")::ReadConnectionRequestFrame"),
      [endpoint_channel]() { endpoint_channel->Close(); },
      kConnectionRequestReadTimeout, &alarm_executor_);
  // Do a blocking read to try and find the ConnectionRequestFrame
  ExceptionOr<ByteArray> wrapped_bytes = endpoint_channel->Read();
  timeout_alarm.Cancel();

  if (!wrapped_bytes.ok()) {
    return ExceptionOr<OfflineFrame>(wrapped_bytes.exception());
  }

  ExceptionOr<OfflineFrame> wrapped_frame =
      parser::FromBytes(wrapped_bytes.result().AsStringView());
  if (wrapped_frame.GetException().Raised(Exception::kInvalidProtocolBuffer)) {
    return ExceptionOr<OfflineFrame>(Exception::kIo);
  }

  OfflineFrame& frame = wrapped_frame.result();
  if (V1Frame::CONNECTION_REQUEST != parser::GetFrameType(frame)) {
    return ExceptionOr<OfflineFrame>(Exception::kIo);
  }

  return wrapped_frame;
}

void BasePcpHandler::LogConnectionAttemptFailure(
    ClientProxy* client, Medium medium, const std::string& endpoint_id,
    bool is_incoming, absl::Time start_time, EndpointChannel* endpoint_channel,
    OperationResultCode operation_result_code) {
  location::nearby::proto::connections::ConnectionAttemptResult result =
      Cancelled(client, endpoint_id)
          ? location::nearby::proto::connections::RESULT_CANCELLED
          : location::nearby::proto::connections::RESULT_ERROR;
  std::unique_ptr<ConnectionAttemptMetadataParams>
      connections_attempt_metadata_params;
  if (endpoint_channel != nullptr) {
    connections_attempt_metadata_params =
        AnalyticsRecorder::BuildConnectionAttemptMetadataParams(
            endpoint_channel->GetTechnology(), endpoint_channel->GetBand(),
            endpoint_channel->GetFrequency(), endpoint_channel->GetTryCount());
    connections_attempt_metadata_params->operation_result_code =
        operation_result_code;
  } else if (NearbyFlags::GetInstance().GetBoolFlag(
                 config_package_nearby::nearby_connections_feature::
                     kPreserveNullChannelAttemptResultCode)) {
    connections_attempt_metadata_params =
        std::make_unique<ConnectionAttemptMetadataParams>();
    connections_attempt_metadata_params->operation_result_code =
        operation_result_code;
  }
  if (is_incoming) {
    client->GetAnalyticsRecorder().OnIncomingConnectionAttempt(
        location::nearby::proto::connections::INITIAL, medium, result,
        SystemClock::ElapsedRealtime() - start_time,
        /* connection_token= */ "", connections_attempt_metadata_params.get());
  } else {
    client->GetAnalyticsRecorder().OnOutgoingConnectionAttempt(
        endpoint_id, location::nearby::proto::connections::INITIAL, medium,
        result, SystemClock::ElapsedRealtime() - start_time,
        /* connection_token= */ "", connections_attempt_metadata_params.get());
  }
}

void BasePcpHandler::LogConnectionAttemptSuccess(
    const std::string& endpoint_id,
    const PendingConnectionInfo& pending_connection_info) {
  std::unique_ptr<ConnectionAttemptMetadataParams>
      connections_attempt_metadata_params;
  if (pending_connection_info.channel != nullptr) {
    connections_attempt_metadata_params =
        AnalyticsRecorder::BuildConnectionAttemptMetadataParams(
            pending_connection_info.channel->GetTechnology(),
            pending_connection_info.channel->GetBand(),
            pending_connection_info.channel->GetFrequency(),
            pending_connection_info.channel->GetTryCount());
    connections_attempt_metadata_params->operation_result_code =
        OperationResultCode::DETAIL_SUCCESS;
  } else {
    LOG(ERROR) << "PendingConnectionInfo channel is null for "
                  "LogConnectionAttemptSuccess. Bail out.";
    return;
  }

  if (pending_connection_info.is_incoming) {
    pending_connection_info.client->GetAnalyticsRecorder()
        .OnIncomingConnectionAttempt(
            location::nearby::proto::connections::INITIAL,
            pending_connection_info.medium,
            location::nearby::proto::connections::RESULT_SUCCESS,
            SystemClock::ElapsedRealtime() - pending_connection_info.start_time,
            pending_connection_info.connection_token,
            connections_attempt_metadata_params.get());
  } else {
    pending_connection_info.client->GetAnalyticsRecorder()
        .OnOutgoingConnectionAttempt(
            endpoint_id, location::nearby::proto::connections::INITIAL,
            pending_connection_info.medium,
            location::nearby::proto::connections::RESULT_SUCCESS,
            SystemClock::ElapsedRealtime() - pending_connection_info.start_time,
            pending_connection_info.connection_token,
            connections_attempt_metadata_params.get());
  }
}

bool BasePcpHandler::Cancelled(ClientProxy* client,
                               const std::string& endpoint_id) {
  if (endpoint_id.empty()) {
    return false;
  }

  return client->GetCancellationFlag(endpoint_id)->Cancelled();
}

///////////////////// BasePcpHandler::PendingConnectionInfo ///////////////////

void BasePcpHandler::PendingConnectionInfo::SetCryptoContext(
    std::unique_ptr<UKey2Handshake> ukey2) {
  this->ukey2 = std::move(ukey2);
}

BasePcpHandler::PendingConnectionInfo::~PendingConnectionInfo() {
  auto future_status = result.lock();
  if (future_status && !future_status->IsSet()) {
    LOG(INFO) << "Future was not set; destroying info";
    future_status->Set({Status::kError});
  }

  if (channel != nullptr) {
    channel->Close(
        location::nearby::proto::connections::DisconnectionReason::SHUTDOWN);
  }

  // Destroy crypto context now; for some reason, crypto context destructor
  // segfaults if it is not destroyed here.
  this->ukey2.reset();
}

void BasePcpHandler::PendingConnectionInfo::LocalEndpointAcceptedConnection(
    const std::string& endpoint_id, PayloadListener payload_listener) {
  client->LocalEndpointAcceptedConnection(endpoint_id,
                                          std::move(payload_listener));
}

void BasePcpHandler::PendingConnectionInfo::LocalEndpointRejectedConnection(
    const std::string& endpoint_id) {
  client->LocalEndpointRejectedConnection(endpoint_id);
}

}  // namespace nearby::connections
