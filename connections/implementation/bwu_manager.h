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
#include <optional>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/synchronization/mutex.h"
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
  //
  // Must not be called from `serial_executor_` (to avoid self-deadlock) or
  // concurrently with / after `ShutdownExecutors()` or `Shutdown()`.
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

  // Controls whether RunUpgradeFailedProtocol() reverts the endpoint's stored
  // BWU medium after reporting UPGRADE_FAILURE.
  enum class BwuMediumCleanup {
    kRevert,
    kPreserve,
  };

  struct InProgressUpgrade {
    ClientProxy* client = nullptr;
    // True from replacing the channel with the paused upgraded channel in
    // RunUpgradeProtocol() until SAFE_TO_CLOSE_PRIOR_CHANNEL or
    // failure/disconnect, so duplicate OnIncomingConnection() calls cannot
    // re-enter RunUpgradeProtocol() and write on the paused channel.
    bool in_upgrade_protocol = false;
    // Stores the endpoint's previous EndpointChannel (that was displaced in
    // favor of a new EndpointChannel) temporarily, until it can safely be shut
    // down in ProcessSafeToClosePriorChannelEvent().
    std::shared_ptr<EndpointChannel> previous_channel;
    // Set if LAST_WRITE_TO_PRIOR_CHANNEL arrives before RunUpgradeProtocol()
    // has stored `previous_channel`.
    bool received_last_write_early = false;
  };

  struct RetryState {
    std::unique_ptr<ThreadTimer> timer;
    // Duration of delay before the last scheduled BWU retry. Preserved across
    // CancelRetryUpgradeTimer() so subsequent retries back off properly.
    absl::Duration last_delay = absl::ZeroDuration();
  };

  struct EndpointState {
    // ID of the ClientProxy that owns this endpoint's BWU state.
    int64_t client_id = 0;
    // Service ID associated with this endpoint's BWU medium (wrapped with the
    // initiator upgrade prefix on the initiator side), preserved across
    // `in_progress_upgrade` reset until the medium is reverted or the endpoint
    // state is erased.
    std::string service_id;
    // The bandwidth upgrade medium this endpoint is trying to upgrade to or is
    // currently using until reverted. Only used if feature flag
    // support_multiple_bwu_mediums is ENABLED.
    Medium bwu_medium = Medium::UNKNOWN_MEDIUM;
    // Tracks the BWU role-switch state: kSwitching when the local device has
    // sent UPGRADE_PATH_REQUEST and is waiting for the peer's
    // UPGRADE_PATH_AVAILABLE, and kSwitched once BWU host and client roles have
    // been switched.
    std::optional<RoleSwitchState> role_switch_state;
    // Set while a bandwidth upgrade is in progress for this endpoint.
    std::optional<InProgressUpgrade> in_progress_upgrade;
    RetryState retry;
    // True once InitiateBwuForEndpoint() has been called for this endpoint so
    // BANDWIDTH_UPGRADE_RETRY does not start upgrades before a manual trigger.
    bool tried_upgrade = false;
    // True if a WIFI_LAN retry arrived while another upgrade or role switch was
    // active, so WIFI_LAN is attempted once that operation settles.
    bool pending_wifi_lan_retry = false;
  };

  static constexpr absl::Duration kReadClientIntroductionFrameTimeout =
      absl::Seconds(5);

  // Constructor/caller-thread helpers (do not require `serial_executor_`).
  void InitBwuHandlers();
  bool RunOnBwuManagerThread(const std::string& name, Runnable runnable);
  void InitiateBwuForEndpoint(ClientProxy* client,
                              const std::string& endpoint_id, Medium new_medium,
                              bool allow_role_switch);
  // Common functionality to take an incoming connection and go through the
  // upgrade process. This is a callback, invoked by concrete handlers, once
  // connection is available.
  void OnIncomingConnection(
      ClientProxy* client,
      std::unique_ptr<BwuHandler::IncomingSocketConnection> mutable_connection);
  static void DestroyInProgressUpgrade(
      std::optional<InProgressUpgrade>& in_progress_upgrade,
      DisconnectionReason reason);

  // Methods below execute exclusively on `serial_executor_`.
  EndpointState& GetOrCreateEndpointState(const std::string& endpoint_id,
                                          int64_t client_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void CancelUpgradesForClientInternal(int64_t client_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void RequestRoleSwitchForEndpoint(ClientProxy* client,
                                    const std::string& endpoint_id,
                                    EndpointChannel* channel,
                                    Medium channel_medium,
                                    Medium proposed_medium)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void InitializeLocalUpgradeForEndpoint(ClientProxy* client,
                                         const std::string& endpoint_id,
                                         EndpointChannel* channel,
                                         BwuHandler* handler,
                                         Medium channel_medium,
                                         Medium proposed_medium,
                                         bool is_role_switched)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool IsRoleSwitched(const std::string& endpoint_id) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool IsRoleSwitching(const std::string& endpoint_id) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool HasInProgressUpgrade(const std::string& endpoint_id) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void ResetInProgressUpgrade(const std::string& endpoint_id,
                              DisconnectionReason close_reason)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  std::vector<Medium> StripOutUnavailableMediums(
      ClientProxy* client, const std::string& endpoint_id,
      const std::vector<Medium>& mediums) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  Medium ChooseBestUpgradeMedium(ClientProxy* client,
                                 const std::string& endpoint_id,
                                 const std::vector<Medium>& mediums) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  // BaseBwuHandler

  // Processes the
  // location::nearby::connections::BandwidthUpgradeNegotiationFrames that come
  // over the EndpointChannel on both initiator and responder side of the
  // upgrade.
  void OnBwuNegotiationFrame(
      ClientProxy* client,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame&
          frame,
      const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  // Called to revert any state changed in the course of setting up the upgraded
  // medium for an endpoint.
  void RevertBwuMedium(const std::string& service_id,
                       const std::string& endpoint_id, Medium medium)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  // Get/Set the currently selected upgrade medium for this endpoint, or
  // UNKNOWN_MEDIUM if nothing is selected. This is the medium we are attempting
  // to upgrade to, not necessarily the endpoint's current connection medium.
  Medium GetBwuMediumForEndpoint(const std::string& endpoint_id) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void SetBwuMediumForEndpoint(int64_t client_id,
                               const std::string& endpoint_id, Medium medium)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  BwuHandler* GetHandlerForMedium(Medium medium) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  // Processes an incoming BANDWIDTH_UPGRADE_RETRY frame indicating WIFI_LAN
  // became available on `endpoint_id`.
  void OnBandwidthUpgradeRetryFrame(ClientProxy* client,
                                    const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  // Returns true if replacing `existing_bwu_medium` for an endpoint is safe
  // (either no BWU medium is set, multiple BWU mediums are enabled, or only one
  // endpoint is connected).
  bool CanReplaceExistingBwuMedium(Medium existing_bwu_medium) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  // Reverts any existing BWU medium and initiates a WIFI_LAN upgrade for
  // `endpoint_id` when WIFI_LAN is available and safe to switch to.
  void StartWifiLanRetryUpgrade(ClientProxy* client,
                                const std::string& endpoint_id,
                                EndpointChannel* channel, Medium current_medium)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  void RunUpgradeProtocol(ClientProxy* client, const std::string& endpoint_id,
                          std::unique_ptr<EndpointChannel> new_channel,
                          bool enable_encryption)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  // Reports UPGRADE_FAILURE for `upgrade_path_info` to `endpoint_id`. Pass
  // `kPreserve` when rejecting an incompatible path so an already active BWU
  // medium is not torn down.
  void RunUpgradeFailedProtocol(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info,
      BwuMediumCleanup cleanup = BwuMediumCleanup::kRevert)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void ProcessBwuPathAvailableEvent(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  ErrorOr<std::unique_ptr<EndpointChannel>>
  ProcessBwuPathAvailableEventInternal(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void ProcessLastWriteToPriorChannelEvent(ClientProxy* client,
                                           const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void ProcessSafeToClosePriorChannelEvent(ClientProxy* client,
                                           const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool ReadClientIntroductionFrame(
      EndpointChannel* endpoint_channel,
      location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          ClientIntroduction& introduction)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool ReadClientIntroductionAckFrame(EndpointChannel* endpoint_channel)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool WriteClientIntroductionAckFrame(EndpointChannel* endpoint_channel)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void ProcessUpgradeFailureEvent(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_info,
      location::nearby::proto::connections::BandwidthUpgradeResult result,
      bool record_analytic,
      location::nearby::proto::connections::OperationResultCode
          operation_result_code)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void CancelRetryUpgradeTimer(const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void TryNextBestUpgradeMediums(ClientProxy* client,
                                 const std::string& endpoint_id,
                                 std::vector<Medium> upgrade_mediums)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  absl::Duration CalculateNextRetryDelay(const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  void RetryUpgradesAfterDelay(ClientProxy* client,
                               const std::string& endpoint_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  bool NeedToSwitchRole(
      ClientProxy* client, const std::string& endpoint_id, Medium medium,
      const location::nearby::connections::MediumRole& medium_role,
      const location::nearby::connections::OsInfo& remote_os_info) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);
  bool CanSwitchRoleForMedium(ClientProxy* client,
                              const std::string& endpoint_id,
                              Medium medium) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  void ProcessUpgradePathRequest(
      ClientProxy* client, const std::string& endpoint_id,
      const location::nearby::connections::BandwidthUpgradeNegotiationFrame::
          UpgradePathInfo& upgrade_path_info)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  bool CanHost(
      const location::nearby::connections::MediumRole& local_medium_role,
      const location::nearby::connections::MediumRole& remote_medium_role,
      Medium medium) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  virtual location::nearby::connections::OsInfo GetLocalOsInfo(
      ClientProxy* client) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(serial_executor_);

  Config config_;

  // The current bandwidth upgrade medium.
  // Only used if feature flag support_multiple_bwu_mediums is DISABLED.
  Medium medium_ ABSL_GUARDED_BY(serial_executor_) = Medium::UNKNOWN_MEDIUM;

  Mediums* mediums_;
  absl::flat_hash_map<Medium, std::unique_ptr<BwuHandler>> handlers_;
  Ble& ble_medium_{mediums_->GetBle()};

  EndpointManager* endpoint_manager_;
  EndpointChannelManager* channel_manager_;
  SingleThreadExecutor serial_executor_;
  // Mapping from endpoint ID -> EndpointState. Accessed exclusively on
  // `serial_executor_` (and during `Shutdown()` after executors are stopped).
  absl::flat_hash_map<std::string, EndpointState> endpoint_states_
      ABSL_GUARDED_BY(serial_executor_);
  // Client IDs currently being torn down by CancelUpgradesForClient() (set on
  // Pass 1, erased on Pass 2 on `serial_executor_`), preventing trailing
  // `bwu-init`, `bwu-on-incoming-frame`, `bwu-on-retry-frame`, or
  // `bwu-on-endpoint-disconnect` tasks from re-enqueueing multi-hop retry
  // chains or dereferencing a torn-down client.
  absl::flat_hash_set<int64_t> cancelled_client_ids_
      ABSL_GUARDED_BY(serial_executor_);
  // Deduplicates queued `bwu-on-retry-frame` tasks per endpoint across reader
  // threads before they execute on `serial_executor_`.
  absl::Mutex retry_enqueue_mutex_;
  absl::flat_hash_set<std::string> queued_wifi_lan_retries_
      ABSL_GUARDED_BY(retry_enqueue_mutex_);

  // Whether the dynamic role switch feature is enabled.
  bool is_dynamic_role_switch_enabled_ = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::
          kEnableDynamicRoleSwitch);
};

}  // namespace connections
}  // namespace nearby

#endif  // CORE_INTERNAL_BWU_MANAGER_H_
