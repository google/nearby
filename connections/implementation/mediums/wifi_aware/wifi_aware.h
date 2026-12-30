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

#ifndef CORE_INTERNAL_MEDIUMS_WIFI_AWARE_WIFI_AWARE_H_
#define CORE_INTERNAL_MEDIUMS_WIFI_AWARE_WIFI_AWARE_H_

#include <memory>
#include <optional>
#include <string>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/mediums/wifi_aware/wifi_aware_interface.h"
#include "connections/implementation/pcp_medium_types.h"
#include "connections/v3/connection_listening_options.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/expected.h"
#include "internal/platform/implementation/upgrade_address_info.h"
#include "internal/platform/multi_thread_executor.h"
#include "internal/platform/wifi_aware.h"
#include "internal/platform/wifi_aware_service_info.h"

namespace nearby::connections {

class WifiAware : public WifiAwareInterface {
 public:
  using DiscoveredServiceCallback = WifiAwareMedium::DiscoveredServiceCallback;

  // Callback that is invoked when a new connection is accepted.
  using AcceptedConnectionCallback = absl::AnyInvocable<void(
      const std::string& service_id, std::unique_ptr<EndpointChannel> channel)>;

  WifiAware() = default;
  ~WifiAware();

  // Returns the Wi-Fi Aware service name Nearby publishes and subscribes to
  // for |service_id|. Like the Wi-Fi LAN and AWDL mDNS service types, it is
  // derived from the service ID the client passed in (see
  // Utils::GenerateServiceType()), so Nearby Connections never hardcodes a
  // client specific name; pass the upgrade service ID for bandwidth upgrades.
  // iOS clients must declare the derived name under WiFiAwareServices in their
  // Info.plist ahead of time, as they already declare the Wi-Fi LAN and AWDL
  // service types under NSBonjourServices.
  //
  // Equivalent to Utils::GenerateWifiAwareServiceName(), which code that must
  // also build where this medium is stubbed out (Windows) should call instead.
  static std::string GenerateServiceName(absl::string_view service_id);

  // Returns true, if WifiAware communications are supported by a platform.
  bool IsAvailable() const override ABSL_LOCKS_EXCLUDED(mutex_);

  // Enables WifiAware advertising.
  ErrorOr<bool> StartAdvertising(
      const std::string& service_id,
      absl::string_view channel_name,
      const WifiAwareServiceInfo& wifi_aware_service_info,
      AcceptedConnectionCallback callback) override ABSL_LOCKS_EXCLUDED(mutex_);

  // Disables WifiAware advertising.
  bool StopAdvertising(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsAdvertising(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Enables WifiAware discovery.
  ErrorOr<bool> StartDiscovery(const std::string& service_id,
                               DiscoveredServiceCallback callback) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Disables WifiAware discovery.
  bool StopDiscovery(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsDiscovering(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsPublishing() override ABSL_LOCKS_EXCLUDED(mutex_);
  // Publishes |service_name| (see GenerateServiceName()).
  bool StartPublishing(absl::string_view service_name) override
      ABSL_LOCKS_EXCLUDED(mutex_);
  bool StopPublishing() override ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsSubscribing() override ABSL_LOCKS_EXCLUDED(mutex_);
  // Subscribes to |service_name| (see GenerateServiceName()).
  bool StartSubscribing(absl::string_view service_name) override
      ABSL_LOCKS_EXCLUDED(mutex_);
  bool StopSubscribing() override ABSL_LOCKS_EXCLUDED(mutex_);

  // See api::WifiAwareMedium::SetExpectedPeerId(). Must be called before
  // StartSubscribing(), because that is where a platform decides whether it can
  // reach this peer with the pairings it already holds or has to ask the user
  // to pair first.
  void SetExpectedPeerId(absl::string_view peer_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Starts a worker thread, creates a WifiAware socket, associates it with a
  // service id, and publishes GenerateServiceName(service_id).
  ErrorOr<bool> StartAcceptingConnections(
      const std::string& service_id, absl::string_view channel_name,
      AcceptedConnectionCallback callback) override ABSL_LOCKS_EXCLUDED(mutex_);

  // Closes socket corresponding to a service id.
  bool StopAcceptingConnections(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsAcceptingConnections(const std::string& service_id) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // PCP usage (advertising, discovery, and listening for incoming connections)
  // requires both kEnableWifiAware and kEnableAwarePcp. StopPcpAdvertising()
  // gates on kEnableWifiAware alone, and bandwidth upgrades remain enabled
  // under kEnableWifiAware alone.
  bool IsPcpEnabled() const override;

  ErrorOr<location::nearby::proto::connections::Medium> StartPcpAdvertising(
      ClientProxy& client, const PcpAdvertisingParams& params,
      absl_nonnull IncomingConnectionCallback on_incoming) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  void StopPcpAdvertising(ClientProxy& client) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  bool IsListeningAllowed(
      const v3::ConnectionListeningOptions& options) const override {
    return options.enable_wifi_aware_listening;
  }

  std::optional<ErrorOr<location::nearby::proto::connections::Medium>>
  StartPcpListening(ClientProxy& client, const PcpListeningParams& params,
                    absl_nonnull IncomingConnectionCallback on_incoming)
      override ABSL_LOCKS_EXCLUDED(mutex_);

  void StopPcpListening(ClientProxy& client) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  ConnectResult ConnectToEndpoint(ClientProxy& client,
                                  DiscoveredEndpoint& endpoint) override
      ABSL_LOCKS_EXCLUDED(mutex_);

  // Establishes connection to WifiAware service.
  ErrorOr<std::unique_ptr<EndpointChannel>> Connect(
      const std::string& service_id,
      absl::string_view channel_name,
      const WifiAwareServiceInfo& service_info,
      CancellationFlag* cancellation_flag) override ABSL_LOCKS_EXCLUDED(mutex_);
  ErrorOr<std::unique_ptr<EndpointChannel>> Connect(
      const std::string& service_id, const std::string& service_name,
      const ByteArray& service_info, const std::string& passphrase, int port,
      CancellationFlag* cancellation_flag) override ABSL_LOCKS_EXCLUDED(mutex_);

  // Returns the list of ip address candidates that can be used to connect to
  // this device for bandwidth upgrade + port number the service is listening
  // on.
  api::UpgradeAddressInfo GetUpgradeAddressCandidates(
      const std::string& service_id) override ABSL_LOCKS_EXCLUDED(mutex_);

  std::unique_ptr<BwuHandler> CreateBwuHandler(
      BwuHandler::IncomingConnectionCallback incoming_connection_callback)
      override;

 private:
  static constexpr int kMaxConcurrentAcceptLoops = 5;

  bool IsAvailableLocked() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
  bool IsAdvertisingLocked(absl::string_view service_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
  bool IsDiscoveringLocked(absl::string_view service_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
  bool IsAcceptingConnectionsLocked(const std::string& service_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  ErrorOr<bool> StartAcceptingConnectionsLocked(
      const std::string& service_id, absl::string_view channel_name,
      AcceptedConnectionCallback callback)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
  bool StopAcceptingConnectionsLocked(const std::string& service_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  mutable absl::Mutex mutex_;
  WifiAwareMedium medium_ ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_map<std::string, WifiAwareServiceInfo> advertising_info_
      ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_set<std::string> discovering_info_ ABSL_GUARDED_BY(mutex_);

  MultiThreadExecutor accept_loops_runner_{kMaxConcurrentAcceptLoops};
  absl::flat_hash_map<std::string, WifiAwareServerSocket> server_sockets_
      ABSL_GUARDED_BY(mutex_);
};

}  // namespace nearby::connections

#endif  // CORE_INTERNAL_MEDIUMS_WIFI_AWARE_WIFI_AWARE_H_
