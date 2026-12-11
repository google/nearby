// Copyright 2021 Google LLC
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

#ifndef CORE_INTERNAL_BWU_MANAGER_H_
#define CORE_INTERNAL_BWU_MANAGER_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/implementation/bwu_handler.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/mediums/ble.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/medium_selector.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/expected.h"
#include "internal/platform/runnable.h"
#include "internal/platform/scheduled_executor.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_timer.h"

namespace nearby {
namespace connections {

// Base class for managing the upgrade of endpoints to a different medium for
// communication (from whatever they were previously using).
//
// The sequencing of the upgrade protocol is as follows:
//   - Initiator sets up an upgrade path, sends
//     BANDWIDTH_UPGRADE_NEGOTIATION.UPGRADE_PATH_AVAILABLE to Responder over
//     the prior EndpointChannel.
//   - Responder joins the upgrade path, sends (possibly without encryption)
//     BANDWIDTH_UPGRADE_NEGOTIATION.CLIENT_INTRODUCTION over the new
//     EndpointChannel, and sends
//     BANDWIDTH_UPGRADE_NEGOTIATION.LAST_WRITE_TO_PRIOR_CHANNEL over the
//     prior EndpointChannel.
//   - Initiator receives BANDWIDTH_UPGRADE_NEGOTIATION.CLIENT_INTRODUCTION
//     over the newly-established EndpointChannel, and sends
//     BANDWIDTH_UPGRADE_NEGOTIATION.LAST_WRITE_TO_PRIOR_CHANNEL over the
//     prior EndpointChannel.
//   - Both wait to receive
//     BANDWIDTH_UPGRADE_NEGOTIATION.LAST_WRITE_TO_PRIOR_CHANNEL from the
//     other, and upon doing so, send
//     BANDWIDTH_UPGRADE_NEGOTIATION.SAFE_TO_CLOSE_PRIOR_CHANNEL to each other
//   - Both then wait to receive
//     BANDWIDTH_UPGRADE_NEGOTIATION.SAFE_TO_CLOSE_PRIOR_CHANNEL from the
//     other, and upon doing so, close the prior EndpointChannel.
class BwuManager : public EndpointManager::FrameProcessor {
 public:
  struct Config {
    BooleanMediumSelector allow_upgrade_to;
    absl::Duration bandwidth_upgrade_retry_delay;
    absl::Duration bandwidth_upgrade_retry_max_delay;
  };

  BwuManager(Mediums& mediums, EndpointManager& endpoint_manager,
             EndpointChannelManager& channel_manager,
             absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers,
             Config config);

  ~BwuManager() override;

  // Initiates the bandwidth upgrade and sends an UPGRADE_PATH_AVAILABLE
  // frame to the remote device (Responder). If |new_medium| is not provided,
  // the best available medium is chosen.
  void InitiateBwuForEndpoint(ClientProxy* client_proxy,
                              const std::string& endpoint_id,
                              Medium new_medium = Medium::UNKNOWN_MEDIUM);

  // == EndpointManager::FrameProcessor interface ==.
  // This is also an entry point for handling messages for both outbound and
  // inbound BWU protocol.
  // @EndpointManagerReaderThread
  void OnIncomingFrame(location::nearby::connections::OfflineFrame& frame,
                       const std::string& endpoint_id, ClientProxy* client,
                       Medium medium) override;

  // Cleans up in-progress upgrades after endpoint disconnection.
  // @EndpointManagerReaderThread
  void OnEndpointDisconnect(ClientProxy* client_proxy,
                            const std::string& service_id,
                            const std::string& endpoint_id,
                            std::shared_ptr<absl::Notification> barrier,
                            DisconnectionReason reason) override;

  void Shutdown();

  // After this is called, all tasks intended for the serial executor are
  // invoked immediately on the calling thread.
  void MakeSingleThreadedForTesting();

  // OnIncomingConnection is passed to the handlers during handler creation in
  // InitBwuHandlers. When explicitly passing handlers into the BwuManager
  // constructor, we need a way to invoke OnIncomingConnection.
  void InvokeOnIncomingConnectionForTesting(
      ClientProxy* client,
      std::unique_ptr<BwuHandler::IncomingSocketConnection> mutable_connection);

  // Shutdown the executors during Nearby Connections shutdown process before
  // Core objects destruction so that no task will be run/posted after
  // ClientProxy objects are deleted.
  void ShutdownExecutors();

  // Cancels any in-progress bandwidth upgrades and retry timers for `client`
  // and synchronously drains queued/trailing `BwuManager` tasks for `client`
  // without shutting down the executors, so subsequent sessions and other
  // clients can continue performing bandwidth upgrades. Callers tearing down
  // `client` should invoke this after
  // `EndpointManager::UnregisterEndpointsForClient(client)` so no reader
  // thread can enqueue additional BWU frames for `client`.
  void CancelUpgradesForClient(ClientProxy* absl_nonnull client);

  // Check if BWU is on going for a specific Endpoint
  bool IsUpgradeOngoing(const std::string& endpoint_id);
  Config GetConfig() const { return config_; }

  // Returns `mediums` without the ones this device refuses to upgrade to, so
  // that they are not advertised to the remote device in the
  // ConnectionRequest. Currently this removes WIFI_LAN and WIFI_HOTSPOT when
  // the matching `allow_upgrade_to` field is false (see kEnableWifiLanUpgrade
  // and kEnableWifiHotspotClient).
  std::vector<Medium> StripOutDisallowedUpgradeMediums(
      std::vector<Medium> mediums) const;

  // Returns the local endpoint's MediumRole populated from `mediums_`.
  location::nearby::connections::MediumRole GetLocalMediumRole(
      ClientProxy* client) const;

 private:
  enum class RoleSwitchState {
    kSwitching,
    kSwitched,
  };

  static constexpr absl::Duration kReadClientIntroductionFrameTimeout =
      absl::Seconds(5);

  void InitBwuHandlers();
  bool RunOnBwuManagerThread(const std::string& name, Runnable runnable);
  void CancelUpgradesForClientInternal(ClientProxy* absl_nonnull client,
                                       int64_t client_id);
  void InitiateBwuForEndpoint(ClientProxy* client,
                              const std::string& endpoint_id, Medium new_medium,
                              bool allow_role_switch);
  void RequestRoleSwitchForEndpoint(ClientProxy* client,
                                    const std::string& endpoint_id,
                                    EndpointChannel* channel,
                                    Medium channel_medium,
                                    Medium proposed_medium);
  void InitializeLocalUpgradeForEndpoint(ClientProxy* client,
                                         const std::string& endpoint_id,
                                         EndpointChannel* channel,
                                         BwuHandler* handler,
                                         Medium channel_medium,
                                         Medium proposed_medium,
                                         bool is_role_switched);
  bool IsRoleSwitched(const std::string& endpoint_id) const;
  bool IsRoleSwitching(const std::string& endpoint_id) const;
  std::vector<Medium> StripOutUnavailableMediums(
      ClientProxy* client, const std::string& endpoint_id,
      const std::vector<Medium>& mediums) const;
  Medium ChooseBestUpgradeMedium(ClientProxy* client,
                                 const std::string& endpoint_id,
                                 const std::vector<Medium>& mediums) const;

  // BaseBwuHandler

  // Processes the
  // location::nearby::connections::BandwidthUpgradeNegotiationFrames that come
  // over the EndpointChannel on both initiator and responder side of the
  // upgrade.
  void OnBwuNegotiationFrame(
      ClientProxy* client,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame&
          frame,
      const std::string& endpoint_id);

  // Called to revert any state changed in the course of setting up the upgraded
  // medium for an endpoint.
  void RevertBwuMediumForEndpoint(const std::string& service_id,
                                  const std::string& endpoint_id);

  // Get/Set the currently selected upgrade medium for this endpoint, or
  // UNKNOWN_MEDIUM if nothing is selected. This is the medium we are attempting
  // to upgrade to, not necessarily the endpoint's current connection medium.
  Medium GetBwuMediumForEndpoint(const std::string& endpoint_id) const;
  void SetBwuMediumForEndpoint(const std::string& endpoint_id, Medium medium);

  BwuHandler* GetHandlerForMedium(Medium medium) const;

  // Common functionality to take an incoming connection and go through the
  // upgrade process. This is a callback, invoked by concrete handlers, once
  // connection is available.
  void OnIncomingConnection(
      ClientProxy* client,
      std::unique_ptr<BwuHandler::IncomingSocketConnection> mutable_connection);

  void RunUpgradeProtocol(ClientProxy* client, const std::string& endpoint_id,
                          std::unique_ptr<EndpointChannel> new_channel,
                          bool enable_encryption);
  void RunUpgradeFailedProtocol(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info);
  void ProcessBwuPathAvailableEvent(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info);
  ErrorOr<std::unique_ptr<EndpointChannel>>
  ProcessBwuPathAvailableEventInternal(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info);
  void ProcessLastWriteToPriorChannelEvent(ClientProxy* client,
                                           const std::string& endpoint_id);
  void ProcessSafeToClosePriorChannelEvent(ClientProxy* client,
                                           const std::string& endpoint_id);
  bool ReadClientIntroductionFrame(
      EndpointChannel* endpoint_channel,
      location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          ClientIntroduction& introduction);
  bool ReadClientIntroductionAckFrame(EndpointChannel* endpoint_channel);
  bool WriteClientIntroductionAckFrame(EndpointChannel* endpoint_channel);
  void ProcessUpgradeFailureEvent(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_info,
      location::nearby::proto::connections::BandwidthUpgradeResult result,
      bool record_analytic,
      location::nearby::proto::connections::OperationResultCode
          operation_result_code);
  void CancelRetryUpgradeAlarm(const std::string& endpoint_id);
  void CancelAllRetryUpgradeAlarms();
  void TryNextBestUpgradeMediums(ClientProxy* client,
                                 const std::string& endpoint_id,
                                 std::vector<Medium> upgrade_mediums);
  absl::Duration CalculateNextRetryDelay(const std::string& endpoint_id);
  void RetryUpgradesAfterDelay(ClientProxy* client,
                               const std::string& endpoint_id);
  void AttemptToRecordBandwidthUpgradeErrorForUnknownEndpoint(
      location::nearby::proto::connections::BandwidthUpgradeResult result,
      location::nearby::proto::connections::BandwidthUpgradeErrorStage
          error_stage,
      location::nearby::proto::connections::OperationResultCode
          operation_result_code);

  bool NeedToSwitchRole(
      ClientProxy* client, const std::string& endpoint_id, Medium medium,
      const location::nearby::connections::MediumRole& medium_role,
      const location::nearby::connections::OsInfo& remote_os_info) const;
  bool CanSwitchRoleForMedium(ClientProxy* client,
                              const std::string& endpoint_id,
                              Medium medium) const;

  void ProcessUpgradePathRequest(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info);

  bool CanHost(
      const location::nearby::connections::MediumRole& local_medium_role,
      const location::nearby::connections::MediumRole& remote_medium_role,
      Medium medium) const;

  virtual location::nearby::connections::OsInfo GetLocalOsInfo(
      ClientProxy* client) const;

  bool is_single_threaded_for_testing_ = false;

  Config config_;

  // The current bandwidth upgrade medium.
  // Only used if feature flag support_multiple_bwu_mediums is DISABLED.
  Medium medium_ = Medium::UNKNOWN_MEDIUM;
  // Map from endpoint ID to the bandwidth upgrade medium it is trying to
  // upgrade to or is currently using until reverted. Only used if feature flag
  // support_multiple_bwu_mediums is ENABLED.
  absl::flat_hash_map<std::string, Medium> endpoint_id_to_bwu_medium_;

  Mediums* mediums_;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers_;
  Ble& ble_medium_{mediums_->GetBle()};

  EndpointManager* endpoint_manager_;
  EndpointChannelManager* channel_manager_;
  ScheduledExecutor alarm_executor_;
  SingleThreadExecutor serial_executor_;
  // Stores each upgraded endpoint's previous EndpointChannel (that was
  // displaced in favor of a new EndpointChannel) temporarily, until it can
  // safely be shut down for good in processLastWriteToPriorChannelEvent().
  struct PreviousEndpointChannel {
    int64_t client_id = 0;
    std::shared_ptr<EndpointChannel> channel;
  };
  absl::flat_hash_map<std::string, PreviousEndpointChannel>
      previous_endpoint_channels_;
  absl::flat_hash_set<std::string> successfully_upgraded_endpoints_;

  // Tracks the BWU role-switch state for each endpoint: kSwitching when the
  // local device has sent UPGRADE_PATH_REQUEST and is waiting for the peer's
  // UPGRADE_PATH_AVAILABLE, and kSwitched once BWU host and client roles have
  // been switched.
  absl::flat_hash_map<std::string, RoleSwitchState>
      endpoint_role_switch_states_;

  // Maps endpointId -> in-progress upgrade state for endpoints where
  // initiateBwuForEndpoint() or ProcessBwuPathAvailableEvent() has started an
  // upgrade that has not yet completed.
  struct InProgressUpgrade {
    ClientProxy* client = nullptr;
    int64_t client_id = 0;
    std::string service_id;
  };
  absl::flat_hash_map<std::string, InProgressUpgrade> in_progress_upgrades_;
  // Tracks endpoints currently in RunUpgradeProtocol() (from replacing the
  // channel with the paused upgraded channel until SAFE_TO_CLOSE_PRIOR_CHANNEL
  // or failure/disconnect) so duplicate OnIncomingConnection() calls cannot
  // re-enter RunUpgradeProtocol() and write on the paused channel.
  absl::flat_hash_set<std::string> endpoints_in_upgrade_protocol_;
  // Maps endpointId -> timestamp of when the SAFE_TO_CLOSE message was written.
  absl::flat_hash_map<std::string, absl::Time> safe_to_close_write_timestamps_;
  struct RetryUpgradeAlarm {
    int64_t client_id = 0;
    std::unique_ptr<ThreadTimer> timer;
  };
  absl::flat_hash_map<std::string, RetryUpgradeAlarm> retry_upgrade_alarms_;
  // Maps endpointId -> duration of delay before bwu retry.
  // When bwu failed, retry_upgrade_alarms_ will clear the entry before the
  // retry happen, then we can not find the last delay used in the alarm. Thus
  // using a different map to keep track of the delays per endpoint.
  absl::flat_hash_map<std::string, absl::Duration> retry_delays_;

  // Whether the dynamic role switch feature is enabled.
  bool is_dynamic_role_switch_enabled_ = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch);
};

}  // namespace connections
}  // namespace nearby

#endif  // CORE_INTERNAL_BWU_MANAGER_H_
