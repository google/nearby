// Copyright 2022-2023 Google LLC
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

#include "sharing/nearby_sharing_service_impl.h"

#include <stdint.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <ios>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "location/nearby/sharing/lib/account/account_manager.h"
#include "location/nearby/sharing/lib/rpc/sharing_rpc_client.h"
#include "location/nearby/sharing/lib/sync/sync_binding_prefs.pb.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/functional/bind_front.h"
#include "absl/random/random.h"
#include "absl/status/statusor.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "gloop/util/time/protoutil.h"
#include "internal/base/file_path.h"
#include "internal/base/file_path_sanitize.h"
#include "internal/flags/nearby_flags.h"
#include "internal/network/url.h"
#include "internal/platform/clock.h"
#include "internal/platform/implementation/device_info.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"
#include "proto/sharing_enums.pb.h"
#include "sharing/advertisement.h"
#include "sharing/advertisement_capabilities.h"
#include "sharing/analytics/analytics_information.h"
#include "sharing/analytics/analytics_recorder.h"
#include "sharing/attachment_container.h"
#include "sharing/certificates/common.h"
#include "sharing/certificates/nearby_share_certificate_manager.h"
#include "sharing/certificates/nearby_share_certificate_manager_impl.h"
#include "sharing/certificates/nearby_share_decrypted_public_certificate.h"
#include "sharing/certificates/nearby_share_encrypted_metadata_key.h"
#include "sharing/common/nearby_share_enums.h"
#include "sharing/common/nearby_share_prefs.h"
#include "sharing/constants.h"
#include "sharing/fast_initiation/nearby_fast_initiation.h"
#include "sharing/fast_initiation/nearby_fast_initiation_impl.h"
#include "sharing/file_attachment.h"
#include "sharing/flags/generated/nearby_sharing_feature_flags.h"
#include "sharing/incoming_frames_reader.h"
#include "sharing/incoming_share_session.h"
#include "sharing/internal/api/bluetooth_adapter.h"
#include "sharing/internal/api/sharing_platform.h"
#include "sharing/internal/base/encode.h"
#include "sharing/internal/public/connectivity_manager.h"
#include "sharing/internal/public/context.h"
#include "sharing/internal/public/logging.h"
#include "sharing/internal/public/pref_names.h"
#include "sharing/local_device_data/nearby_share_local_device_data_manager.h"
#include "sharing/local_device_data/nearby_share_local_device_data_manager_impl.h"
#include "sharing/nearby_connection.h"
#include "sharing/nearby_connections_manager.h"
#include "sharing/nearby_connections_types.h"
#include "sharing/nearby_file_handler.h"
#include "sharing/nearby_sharing_decoder.h"
#include "sharing/nearby_sharing_service.h"
#include "sharing/nearby_sharing_service_extension.h"
#include "sharing/nearby_sharing_settings.h"
#include "sharing/nearby_sharing_util.h"
#include "sharing/outgoing_share_session.h"
#include "sharing/paired_key_verification_runner.h"
#include "sharing/proto/encrypted_metadata.pb.h"
#include "sharing/proto/enums.pb.h"
#include "sharing/proto/wire_format.pb.h"
#include "sharing/scheduling/nearby_share_scheduler_utils.h"
#include "sharing/share_session.h"
#include "sharing/share_session_usage.h"
#include "sharing/share_target.h"
#include "sharing/share_target_discovered_callback.h"
#include "sharing/transfer_metadata.h"
#include "sharing/transfer_metadata_builder.h"
#include "sharing/transfer_update_callback.h"
#include "sharing/wrapped_share_target_discovered_callback.h"

namespace nearby::sharing {
namespace {

using BlockedVendorId = ::nearby::sharing::Advertisement::BlockedVendorId;
using ::absl::Milliseconds;
using ::location::nearby::proto::sharing::OSType;
using ::location::nearby::proto::sharing::ResponseToIntroduction;
using ::location::nearby::proto::sharing::SessionStatus;
using ::nearby::sharing::api::IdentityRpcClient;
using ::nearby::sharing::api::SharingPlatform;
using ::nearby::sharing::proto::DataUsage;
using ::nearby::sharing::proto::DeviceVisibility;
using ::nearby::sharing::service::proto::BindingRequest;
using ::nearby::sharing::service::proto::BindingResponse;
using ::nearby::sharing::service::proto::ConnectionResponseFrame;
using ::nearby::sharing::service::proto::IntroductionFrame;

constexpr absl::Duration kBackgroundAdvertisementRotationDelayMin =
    absl::Minutes(12);
// 870 seconds represents 14:30 minutes
constexpr absl::Duration kBackgroundAdvertisementRotationDelayMax =
    absl::Seconds(870);
constexpr absl::Duration kInvalidateSurfaceStateDelayAfterTransferDone =
    absl::Milliseconds(3000);
constexpr absl::Duration kProcessShutdownPendingTimerDelay =  // NOLINT
    absl::Seconds(15);
constexpr absl::Duration kProcessNetworkChangeTimerDelay = absl::Seconds(1);

// Delay invalidating the surface state after a resume event.
// Network activities can cause system to resume for short periods before
// suspending again. This delay allows us to ignore those and only resume
// fully when the system is stable.
constexpr absl::Duration kResumeDelay = absl::Milliseconds(500);

// The duration to use join binding time when downloading public certificates.
// The default BE database query staleness is 30s. We extend this t0 40s to
// ensure that we have some overlap.
constexpr absl::Duration kJoinBindingTimeLifeTime = absl::Seconds(40);

// The maximum number of certificate downloads that can be performed during a
// discovery session.
// Assuming a 2min discovery session and 10s download interval.
// This allows us to try to re-download certificates for the entire session.
constexpr size_t kMaxCertificateDownloadsDuringDiscovery = 12u;
// The time between certificate downloads during a discovery session. The
// download is only attempted if there are discovered, contact-based
// advertisements that cannot decrypt any currently stored public certificates.
constexpr absl::Duration kCertificateDownloadDuringDiscoveryPeriod =
    absl::Seconds(10);

constexpr absl::string_view kConnectionListenerName = "nearby-share-service";
constexpr absl::string_view kScreenStateListenerName = "nearby-share-service";
constexpr absl::string_view kProfileRelativePath = "Google/Nearby/Sharing";

// Using the alphanumeric characters below, this provides 36^10 unique device
// IDs. Note that the uniqueness requirement is not global; the IDs are only
// used to differentiate between devices associated with a single GAIA account.
// This ID length agrees with the GmsCore implementation.
constexpr size_t kDeviceIdLength = 10;

// Possible characters used in a randomly generated device ID. This agrees with
// the GmsCore implementation.
constexpr std::array<char, 36> kAlphaNumericChars = {
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L',
    'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X',
    'Y', 'Z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9'};

bool ShouldBlockSurfaceRegistration(BlockedVendorId registering_vendor_id,
                                    BlockedVendorId blocked_vendor_id) {
  return blocked_vendor_id != BlockedVendorId::kNone &&
         registering_vendor_id != BlockedVendorId::kNone &&
         registering_vendor_id != blocked_vendor_id;
}

NearbySharingService::Observer::AdapterState MapAdapterState(bool is_present,
                                                             bool is_powered) {
  NearbySharingService::Observer::AdapterState state =
      NearbySharingService::Observer::AdapterState::NOT_PRESENT;
  if (is_present) {
    if (is_powered) {
      state = NearbySharingService::Observer::AdapterState::ENABLED;
    } else {
      state = NearbySharingService::Observer::AdapterState::DISABLED;
    }
  }
  return state;
}

OSType ToProtoOsType(::nearby::api::DeviceInfo::OsType os_type) {
  switch (os_type) {
    case ::nearby::api::DeviceInfo::OsType::kAndroid:
      return OSType::ANDROID;
    case ::nearby::api::DeviceInfo::OsType::kChromeOs:
      return OSType::CHROME_OS;
    case ::nearby::api::DeviceInfo::OsType::kWindows:
      return OSType::WINDOWS;
    case ::nearby::api::DeviceInfo::OsType::kIos:
      return OSType::IOS;
    case ::nearby::api::DeviceInfo::OsType::kMacOS:
      return OSType::MACOS;
    case ::nearby::api::DeviceInfo::OsType::kUnknown:
      return OSType::UNKNOWN_OS_TYPE;
  }
}

std::string GenerateDeviceId() {
  std::string id;
  absl::BitGen bitgen;
  for (size_t i = 0; i < kDeviceIdLength; ++i)
    id += kAlphaNumericChars[absl::Uniform(
        bitgen, 0, static_cast<int>(kAlphaNumericChars.size()))];
  return id;
}

std::string ReceiveSurfaceStateToString(
    NearbySharingService::ReceiveSurfaceState state) {
  switch (state) {
    case NearbySharingService::ReceiveSurfaceState::kForeground:
      return "FOREGROUND";
    case NearbySharingService::ReceiveSurfaceState::kBackground:
      return "BACKGROUND";
    case NearbySharingService::ReceiveSurfaceState::kUnknown:
      return "UNKNOWN";
  }
}

std::string SendSurfaceStateToString(
    NearbySharingService::SendSurfaceState state) {
  switch (state) {
    case NearbySharingService::SendSurfaceState::kForeground:
      return "FOREGROUND";
    case NearbySharingService::SendSurfaceState::kBackground:
      return "BACKGROUND";
    case NearbySharingService::SendSurfaceState::kUnknown:
      return "UNKNOWN";
  }
}

sync::SyncBinding::SourceDeviceType ShareTargetTypeToSourceDeviceType(
    ShareTargetType share_target_type) {
  switch (share_target_type) {
    case ShareTargetType::kPhone:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_PHONE;
    case ShareTargetType::kTablet:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_TABLET;
    case ShareTargetType::kLaptop:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_LAPTOP;
    case ShareTargetType::kCar:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_CAR;
    case ShareTargetType::kFoldable:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_FOLDABLE;
    case ShareTargetType::kXR:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_XR;
    case ShareTargetType::kUnknown:
      return sync::SyncBinding::SOURCE_DEVICE_TYPE_UNKNOWN;
  }
}
}  // namespace

NearbySharingServiceImpl::NearbySharingServiceImpl(
    absl_nonnull std::unique_ptr<SingleThreadExecutor> service_thread,
    Context* context, SharingPlatform& sharing_platform,
    nearby::sharing::api::IdentityRpcClient* absl_nonnull
        nearby_identity_client,
    std::unique_ptr<NearbyConnectionsManager> nearby_connections_manager,
    analytics::AnalyticsRecorder* analytics_recorder, bool supports_file_sync)
    : service_thread_(std::move(service_thread)),
      context_(context),
      device_info_(sharing_platform.GetDeviceInfo()),
      preference_manager_(sharing_platform.GetPreferenceManager()),
      account_manager_(sharing_platform.GetAccountManager()),
      analytics_recorder_(*analytics_recorder),
      supports_file_sync_(supports_file_sync),
      nearby_connections_manager_(std::move(nearby_connections_manager)),
      nearby_identity_client_(nearby_identity_client),
      sync_manager_(nearby_identity_client_, &preference_manager_),
      local_device_data_manager_(
          NearbyShareLocalDeviceDataManagerImpl::Factory::Create(
              preference_manager_, account_manager_, device_info_)),
      nearby_fast_initiation_(
          NearbyFastInitiationImpl::Factory::Create(context_)),
      settings_(std::make_unique<NearbyShareSettings>(
          service_thread_.get(), context_->GetClock(), device_info_,
          preference_manager_, local_device_data_manager_.get(),
          &analytics_recorder_)),
      service_extension_(std::make_unique<NearbySharingServiceExtension>()),
      app_info_(sharing_platform.CreateAppInfo()),
      outgoing_targets_manager_(
          context->GetClock(), service_thread_.get(),
          nearby_connections_manager_.get(), &analytics_recorder_,
          absl::bind_front(
              &NearbySharingServiceImpl::NotifyShareTargetDiscovered, this),
          absl::bind_front(&NearbySharingServiceImpl::NotifyShareTargetUpdated,
                           this),
          absl::bind_front(&NearbySharingServiceImpl::NotifyShareTargetLost,
                           this),
          absl::bind_front(&NearbySharingServiceImpl::OnOutgoingTransferUpdate,
                           this)) {
  CHECK(nearby_connections_manager_);
  CHECK(analytics_recorder);

  // Initialization phase: configure child objects with no callbacks enabled.
  FilePath profile_path =
      device_info_.GetLocalAppDataPath(FilePath(kProfileRelativePath));

  certificate_manager_ = NearbyShareCertificateManagerImpl::Factory::Create(
      context_, sharing_platform, local_device_data_manager_.get(),
      profile_path, nearby_identity_client, &sync_manager_,
      std::make_unique<SingleThreadExecutor>());

  screen_unlock_time_ = context_->GetClock()->Now();

  // Setup saving path.
  std::string custom_save_path = settings_->GetCustomSavePath();
  LOG(INFO) << __func__ << ": Set custom save path: " << custom_save_path;
  nearby_connections_manager_->SetCustomSavePath(custom_save_path);

  // Start phase: register observers/listeners and run initial surface
  // invalidation on `service_thread_` so startup and shutdown are serialized.
  RunOnNearbySharingServiceThread("start", [this]() { Start(); });
}

void NearbySharingServiceImpl::Start() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  certificate_manager_->AddObserver(this);
  context_->GetConnectivityManager()->RegisterLanListener(
      kConnectionListenerName, [this](bool is_lan_connected) {
        OnLanConnectedChanged(is_lan_connected);
      });
  device_info_.RegisterScreenLockedListener(
      kScreenStateListenerName,
      [this](nearby::api::DeviceInfo::ScreenStatus screen_status) {
        OnLockStateChanged(screen_status ==
                           nearby::api::DeviceInfo::ScreenStatus::kLocked);
      });
  is_screen_locked_ = device_info_.IsScreenLocked();
  suspend_resume_listener_id_ = device_info_.RegisterSuspendResumeListener(
      absl::bind_front(&NearbySharingServiceImpl::OnSuspendResumeEvent, this));
  account_manager_.AddObserver(this);
  settings_->AddSettingsObserver(this);
  nearby_fast_initiation_->AddObserver(this);
  context_->GetBluetoothAdapter().AddObserver(this);

  if (account_manager_.GetCurrentAccount().has_value()) {
    certificate_manager_->StartScheduledTasks();
  }

  InvalidateSurfaceState();
}

NearbySharingServiceImpl::~NearbySharingServiceImpl() {
  // Enqueue `DoShutdown()` on `service_thread_` before calling `Shutdown()`,
  // which blocks until `DoShutdown()` and all previously queued or in-flight
  // tasks complete before `settings_`, `outgoing_targets_manager_`, and
  // `nearby_connections_manager_` are destroyed.
  service_thread_->Execute([this]() { DoShutdown(); });
  service_thread_->Shutdown();
  is_shutting_down_->store(true, std::memory_order_seq_cst);
}

void NearbySharingServiceImpl::Shutdown(
    std::function<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_shutdown",
      [this, status_codes_callback = std::move(status_codes_callback)]() {
        DoShutdown();
        std::move(status_codes_callback)(StatusCodes::kOk);
      });
}

void NearbySharingServiceImpl::DoShutdown() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (IsShuttingDown()) {
    return;
  }
  is_shutting_down_->store(true, std::memory_order_seq_cst);
  service_observers_.Clear();

  StopAdvertising();
  StopFastInitiationAdvertising();
  StopScanning();
  nearby_connections_manager_->Shutdown();

  Cleanup();

  certificate_manager_->RemoveObserver(this);
  account_manager_.RemoveObserver(this);
  context_->GetConnectivityManager()->UnregisterLanListener(
      kConnectionListenerName);
  context_->GetBluetoothAdapter().RemoveObserver(this);
  nearby_fast_initiation_->RemoveObserver(this);

  on_network_changed_delay_timer_.reset();

  foreground_receive_callbacks_map_.clear();
  background_receive_callbacks_map_.clear();

  device_info_.UnregisterScreenLockedListener(kScreenStateListenerName);
  device_info_.UnregisterSuspendResumeListener(suspend_resume_listener_id_);
  resume_delay_timer_.reset();

  settings_->RemoveSettingsObserver(this);

  certificate_manager_->StopScheduledTasks();
}

bool NearbySharingServiceImpl::IsShuttingDown() {
  return is_shutting_down_->load(std::memory_order_seq_cst);
}

void NearbySharingServiceImpl::Cleanup() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  SetInHighVisibility(false);

  endpoint_discovery_events_ = {};

  outgoing_targets_manager_.Cleanup();
  for (auto& it : incoming_share_session_map_) {
    it.second.OnDisconnect();
  }
  // Clear out the incoming_share_session_map_ before destroying the sessions.
  // Session destruction can trigger callbacks that access the map.  That is not
  // allowed while the map is being modified.
  absl::flat_hash_map<int64_t, IncomingShareSession> tmp_incoming_session_map;
  tmp_incoming_session_map.swap(incoming_share_session_map_);
  tmp_incoming_session_map.clear();

  discovered_advertisements_to_retry_map_.clear();
  discovered_advertisements_retried_set_.clear();

  foreground_send_surface_map_.clear();
  background_send_surface_map_.clear();
  share_foreground_send_surface_start_timestamp_ = absl::InfinitePast();

  last_incoming_metadata_.reset();
  last_outgoing_metadata_.reset();

  is_scanning_ = false;
  is_transferring_ = false;
  is_receiving_files_ = false;
  is_sending_files_ = false;
  is_connecting_ = false;
  advertising_power_level_ = PowerLevel::kUnknown;

  certificate_download_during_discovery_timer_.reset();
  rotate_background_advertisement_timer_.reset();
}

void NearbySharingServiceImpl::SendInitialAdapterState(
    NearbySharingService::Observer* observer) {
  RunOnNearbySharingServiceThread(
      "send_initial_adapter_state", [this, observer]() {
        // |observer| may have been removed before the task is run.  This is not
        // sufficient to catch all cases, but without taking some form of
        // ownership of the observer, this is the best we can do.
        if (!service_observers_.HasObserver(observer)) {
          return;
        }
        observer->OnBluetoothStatusChanged(
            MapAdapterState(context_->GetBluetoothAdapter().IsPresent(),
                            context_->GetBluetoothAdapter().IsPowered()));
        observer->OnLanStatusChanged(
            context_->GetConnectivityManager()->IsLanConnected()
                ? NearbySharingService::Observer::AdapterState::ENABLED
                : NearbySharingService::Observer::AdapterState::DISABLED);
      });
}

void NearbySharingServiceImpl::AddObserver(
    NearbySharingService::Observer* observer) {
  service_observers_.AddObserver(observer);
  SendInitialAdapterState(observer);
}

void NearbySharingServiceImpl::RemoveObserver(
    NearbySharingService::Observer* observer) {
  service_observers_.RemoveObserver(observer);
}

void NearbySharingServiceImpl::RegisterSendSurface(
    TransferUpdateCallback* transfer_callback,
    ShareTargetDiscoveredCallback* discovery_callback, SendSurfaceState state,
    BlockedVendorId blocked_vendor_id, bool disable_wifi_hotspot,
    absl::AnyInvocable<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_register_send_surface",
      [this, transfer_callback, discovery_callback, state, blocked_vendor_id,
       disable_wifi_hotspot,
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        if (state != SendSurfaceState::kForeground &&
            state != SendSurfaceState::kBackground) {
          LOG(ERROR) << "Invalid SendSurfaceState: " << static_cast<int>(state);
          status_codes_callback(StatusCodes::kInvalidArgument);
          return;
        }
        DCHECK(transfer_callback);
        DCHECK(discovery_callback);
        LOG(INFO) << "RegisterSendSurface is called with state: "
                  << (state == SendSurfaceState::kForeground ? "Foreground"
                                                             : "Background")
                  << ", blocked_vendor_id: "
                  << static_cast<uint8_t>(blocked_vendor_id)
                  << ", disable_wifi_hotspot: " << disable_wifi_hotspot
                  << ", transfer_callback: " << transfer_callback;

        if (foreground_send_surface_map_.contains(transfer_callback) ||
            background_send_surface_map_.contains(transfer_callback)) {
          VLOG(1) << "RegisterSendSurface failed. Already registered for a "
                     "different state.";
          status_codes_callback(StatusCodes::kInvalidArgument);
          return;
        }
        BlockedVendorId sending_id = GetSendingVendorId();
        if (ShouldBlockSurfaceRegistration(blocked_vendor_id, sending_id)) {
          LOG(INFO) << "RegisterSendSurface failed. Already registered to "
                       "block a different vendor ID "
                    << static_cast<uint32_t>(sending_id);
          status_codes_callback(StatusCodes::kInvalidArgument);
          return;
        }
        WrappedShareTargetDiscoveredCallback wrapped_callback(
            discovery_callback, blocked_vendor_id, disable_wifi_hotspot);

        if (state == SendSurfaceState::kForeground) {
          foreground_send_surface_map_.insert(
              {transfer_callback, wrapped_callback});
        } else {
          background_send_surface_map_.insert(
              {transfer_callback, wrapped_callback});
        }

        if (is_receiving_files_) {
          InternalUnregisterSendSurface(transfer_callback);
          VLOG(1)
              << "Ignore registering (and unregistering if registered) send "
                 "surface because we're currently receiving files.";
          status_codes_callback(StatusCodes::kTransferAlreadyInProgress);
          return;
        }

        // Let newly registered send surface catch up with discovered share
        // targets from current scanning session.
        outgoing_targets_manager_.ForEachShareTarget(
            [&wrapped_callback](const ShareTarget& share_target) {
              wrapped_callback.OnShareTargetDiscovered(share_target);
            });

        // If the share sheet to be registered is a foreground surface, let it
        // catch up with most recent transfer metadata immediately.
        if (state == SendSurfaceState::kForeground &&
            last_outgoing_metadata_.has_value()) {
          // When a new share sheet is registered, we want to immediately show
          // the in-progress bar.
          auto& [share_target, attachment_container, transfer_metadata] =
              *last_outgoing_metadata_;
          // TODO(b/341740930): Make sure we absolutely do not deliver updates
          // to blocked targets, and block any interaction with them if the
          // request comes from a surface with the blocked vendor ID.
          wrapped_callback.OnShareTargetDiscovered(share_target);
          transfer_callback->OnTransferUpdate(
              share_target, *attachment_container, transfer_metadata);
        }

        // Sync down data from Nearby server when the sending flow starts,
        // making our best effort to have fresh contact and certificate data.
        // There is no need to wait for these calls to finish. The periodic
        // server requests will typically be sufficient, but we don't want the
        // user to be blocked for hours waiting for a periodic sync.
        if (state == SendSurfaceState::kForeground &&
            !last_outgoing_metadata_) {
          VLOG(1) << "Downloading public certificates from Nearby server at "
                     "start of sending flow.";
          certificate_manager_->DownloadPublicCertificates();
        }

        // Set Share Start time for Foreground Send Surfaces
        if (state == SendSurfaceState::kForeground) {
          share_foreground_send_surface_start_timestamp_ =
              context_->GetClock()->Now();
          if (foreground_send_surface_map_.size() == 1) {
            transfer_position_ = 0;
          }
        }

        VLOG(1) << "A SendSurface has been registered for state: "
                << SendSurfaceStateToString(state);

        VLOG(1) << "RegisterSendSurface: foreground_send_surface_map_:"
                << foreground_send_surface_map_.size()
                << ", background_send_surface_map_:"
                << background_send_surface_map_.size();

        InvalidateSendSurfaceState();
        status_codes_callback(StatusCodes::kOk);
      });
}

void NearbySharingServiceImpl::UnregisterSendSurface(
    TransferUpdateCallback* transfer_callback,
    absl::AnyInvocable<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_unregister_send_surface",
      [this, transfer_callback,
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        StatusCodes status_codes =
            InternalUnregisterSendSurface(transfer_callback);

        VLOG(1) << "UnregisterSendSurface: foreground_send_surface_map_:"
                << foreground_send_surface_map_.size()
                << ", background_send_surface_map_:"
                << background_send_surface_map_.size();

        status_codes_callback(status_codes);
      });
}

void NearbySharingServiceImpl::RegisterReceiveSurface(
    TransferUpdateCallback* transfer_callback, ReceiveSurfaceState state,
    BlockedVendorId vendor_id,
    absl::AnyInvocable<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_register_receive_surface",
      [this, transfer_callback, state, vendor_id,
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        if (state != ReceiveSurfaceState::kForeground &&
            state != ReceiveSurfaceState::kBackground) {
          LOG(ERROR) << "Invalid ReceiveSurfaceState: "
                     << static_cast<int>(state);
          status_codes_callback(StatusCodes::kInvalidArgument);
          return;
        }
        DCHECK(transfer_callback);

        LOG(INFO) << "RegisterReceiveSurface is called with state: "
                  << (state == ReceiveSurfaceState::kForeground ? "Foreground"
                                                                : "Background")
                  << ", transfer_callback: " << transfer_callback
                  << ", vendor_id: " << static_cast<uint32_t>(vendor_id);

        BlockedVendorId before_registration_vendor_id = GetReceivingVendorId();

        // We specifically allow re-registering without error, so it is clear to
        // caller that the transfer_callback is currently registered.
        if (GetReceiveCallbacksMapFromState(state).contains(
                transfer_callback)) {
          VLOG(1) << "transfer callback already registered, ignoring";
          status_codes_callback(StatusCodes::kOk);
          return;
        }
        if (foreground_receive_callbacks_map_.contains(transfer_callback) ||
            background_receive_callbacks_map_.contains(transfer_callback)) {
          LOG(ERROR) << ":  transfer callback already registered but for a "
                        "different state.";
          status_codes_callback(StatusCodes::kInvalidArgument);
          return;
        }
        if (ShouldBlockSurfaceRegistration(vendor_id,
                                           before_registration_vendor_id)) {
          // Block alternate vendor ID registration.
          LOG(ERROR) << "disallowing registration of a receive surface that "
                        "has vendor_id "
                     << static_cast<uint32_t>(vendor_id)
                     << " because the current vendor_id is "
                     << static_cast<uint32_t>(GetReceivingVendorId());
          status_codes_callback(StatusCodes::kInvalidArgument);
          return;
        }

        // If the receive surface to be registered is a foreground surface, let
        // it catch up with most recent transfer metadata immediately.
        if (state == ReceiveSurfaceState::kForeground &&
            last_incoming_metadata_) {
          auto& [share_target, attachment_container, transfer_metadata] =
              *last_incoming_metadata_;
          transfer_callback->OnTransferUpdate(
              share_target, *attachment_container, transfer_metadata);
        }

        GetReceiveCallbacksMapFromState(state).insert(
            {transfer_callback, vendor_id});

        VLOG(1) << "A ReceiveSurface(" << ReceiveSurfaceStateToString(state)
                << ") has been registered";

        if (state == ReceiveSurfaceState::kForeground) {
          if (!IsBluetoothPresent()) {
            LOG(ERROR) << ": Bluetooth is not present.";
          } else if (!IsBluetoothPowered()) {
            LOG(WARNING) << ": Bluetooth is not powered.";
          } else {
            VLOG(1) << "This device's MAC address is: "
                    << context_->GetBluetoothAdapter().GetAddress().ToString();
          }
        }

        VLOG(1) << "RegisterReceiveSurface: foreground_receive_callbacks_:"
                << foreground_receive_callbacks_map_.size()
                << ", background_receive_callbacks_:"
                << background_receive_callbacks_map_.size();

        if (IsVisibleInBackground(settings_->GetVisibility())) {
          VLOG(1) << "[Call Identity API] ForceUploadPrivateCertificates.";
          certificate_manager_->ForceUploadPrivateCertificates();
        }
        InvalidateAdvertisingState();
        status_codes_callback(StatusCodes::kOk);
      });
}

void NearbySharingServiceImpl::UnregisterReceiveSurface(
    TransferUpdateCallback* transfer_callback,
    absl::AnyInvocable<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_unregister_receive_surface",
      [this, transfer_callback,
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        StatusCodes status_codes =
            InternalUnregisterReceiveSurface(transfer_callback);
        VLOG(1) << "UnregisterReceiveSurface: foreground_receive_callbacks_:"
                << foreground_receive_callbacks_map_.size()
                << ", background_receive_callbacks_:"
                << background_receive_callbacks_map_.size();
        status_codes_callback(status_codes);
        return;
      });
}

void NearbySharingServiceImpl::ClearForegroundReceiveSurfaces(
    absl::AnyInvocable<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_clear_foreground_receive_surfaces",
      [this,
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        std::vector<TransferUpdateCallback*> fg_receivers;
        for (const auto& callback : foreground_receive_callbacks_map_) {
          fg_receivers.push_back(callback.first);
        }

        StatusCodes status = StatusCodes::kOk;
        for (TransferUpdateCallback* callback : fg_receivers) {
          if (InternalUnregisterReceiveSurface(callback) != StatusCodes::kOk)
            status = StatusCodes::kError;
        }
        status_codes_callback(status);
      });
}

bool NearbySharingServiceImpl::IsTransferring() const {
  return is_transferring_;
}

bool NearbySharingServiceImpl::IsScanning() const { return is_scanning_; }

std::string NearbySharingServiceImpl::GetQrCodeUrl() const {
  return service_extension_->GetQrCodeUrl();
}

void NearbySharingServiceImpl::SendAttachments(
    int64_t share_target_id,
    std::unique_ptr<AttachmentContainer> attachment_container,
    std::function<void(StatusCodes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_send_attachments",
      [this, share_target_id,
       attachment_container = std::move(attachment_container),
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        if (!is_scanning_) {
          LOG(WARNING) << "Failed to send attachments. Not scanning.";
          std::move(status_codes_callback)(StatusCodes::kOutOfOrderApiCall);
          return;
        }

        // |is_scanning_| means at least one send transfer callback.
        DCHECK(!foreground_send_surface_map_.empty() ||
               !background_send_surface_map_.empty());
        // |is_scanning_| and |is_transferring_| are mutually exclusive.
        DCHECK(!is_transferring_);

        if (!attachment_container || !attachment_container->HasAttachments()) {
          LOG(WARNING) << "No attachments to send.";
          std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
          return;
        }
        for (const FileAttachment& attachment :
             attachment_container->GetFileAttachments()) {
          if (!attachment.file_path() || attachment.file_path()->IsEmpty()) {
            LOG(WARNING) << "Got file attachment without path";
            std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
            return;
          }
        }
        OutgoingShareSession* session =
            outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
        if (!session) {
          LOG(WARNING) << "Failed to send attachments. Unknown ShareTarget.";
          std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
          return;
        }
        ++transfer_position_;
        TransferAnalyticsCounts analytics_counts;
        analytics_counts.transfer_position = transfer_position_;
        analytics_counts.concurrent_connections =
            outgoing_targets_manager_.GetActiveTransferSessionCount() +
            (session->IsActive() && session->is_transfer_session() ? 0 : 1);
        StatusCodes status_code = StatusCodes::kOk;
        if (session->InitiateSendAttachments(std::move(attachment_container),
                                             analytics_counts)) {
          status_code = ConnectOutgoingSessionOnServiceThread(*session);
        }
        std::move(status_codes_callback)(status_code);
      });
}

NearbySharingService::StatusCodes
NearbySharingServiceImpl::ConnectOutgoingSessionOnServiceThread(
    OutgoingShareSession& session) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  // Outgoing connections always announces with contacts visibility.
  std::optional<std::vector<uint8_t>> endpoint_info =
      CreateEndpointInfo(DeviceVisibility::DEVICE_VISIBILITY_ALL_CONTACTS,
                         local_device_data_manager_->GetDeviceName());
  if (!endpoint_info) {
    LOG(WARNING) << "Could not create local endpoint info.";
    return StatusCodes::kError;
  }
  app_info_->SetActiveFlag();

  OnTransferStarted(/*is_incoming=*/false);
  is_connecting_ = true;
  InvalidateSendSurfaceState();

  int64_t share_target_id = session.share_target().id;
  session.Connect(
      std::move(*endpoint_info), settings_->GetDataUsage(),
      GetDisableWifiHotspotState(),
      absl::bind_front(&NearbySharingServiceImpl::OnOutgoingConnection, this,
                       share_target_id));
  return StatusCodes::kOk;
}

bool NearbySharingServiceImpl::OutgoingSessionAccept(
    OutgoingShareSession& session) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  return session.AcceptTransfer(
      [this,
       is_shutting_down = std::weak_ptr<std::atomic<bool>>(is_shutting_down_),
       share_target_id = session.share_target().id](
          bool is_timeout, std::optional<ConnectionResponseFrame> frame) {
        std::shared_ptr<std::atomic<bool>> shutting_down =
            is_shutting_down.lock();
        if (shutting_down == nullptr ||
            shutting_down->load(std::memory_order_seq_cst)) {
          return;
        }
        OnReceiveConnectionResponse(share_target_id, is_timeout,
                                    std::move(frame));
      });
}

void NearbySharingServiceImpl::Accept(
    int64_t share_target_id,
    std::function<void(StatusCodes status_codes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_accept",
      [this, share_target_id,
       status_codes_callback = std::move(status_codes_callback)]() {
        IncomingShareSession* incoming_session =
            GetIncomingShareSession(share_target_id);
        if (incoming_session != nullptr) {
          // Incoming session.
          bool accept_success =
              incoming_session->AcceptTransfer(absl::bind_front(
                  &NearbySharingServiceImpl::OnIncomingPayloadTransferUpdates,
                  this, share_target_id));
          std::move(status_codes_callback)(
              accept_success ? StatusCodes::kOk
                             : StatusCodes::kOutOfOrderApiCall);
          return;
        }
        OutgoingShareSession* outgoing_session =
            outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
        if (outgoing_session != nullptr) {
          // Outgoing session.
          bool accept_success = OutgoingSessionAccept(*outgoing_session);
          std::move(status_codes_callback)(
              accept_success ? StatusCodes::kOk
                             : StatusCodes::kOutOfOrderApiCall);
          return;
        }
        LOG(WARNING) << "Accept invoked for unknown share target";
        std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
      });
}

void NearbySharingServiceImpl::Reject(
    int64_t share_target_id,
    std::function<void(StatusCodes status_codes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_reject",
      [this, share_target_id,
       status_codes_callback = std::move(status_codes_callback)]() {
        ShareSession* session = GetShareSession(share_target_id);
        if (session == nullptr) {
          LOG(WARNING) << "Reject invoked for unknown share target";
          std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
          return;
        }
        if (!session->IsConnected()) {
          LOG(WARNING) << "Reject invoked for unconnected share target";
          std::move(status_codes_callback)(StatusCodes::kOutOfOrderApiCall);
          return;
        }
        // Log analytics event of responding to introduction.
        analytics_recorder_.NewRespondToIntroduction(
            ResponseToIntroduction::REJECT_INTRODUCTION, session->session_id());

        RunOnNearbySharingServiceThreadDelayed(
            "incoming_rejection_delay", kIncomingRejectionDelay,
            [this, endpoint_id = session->endpoint_id()]() {
              CloseConnection(endpoint_id);
            });
        // kRejected status already sent below, no need to send on disconnect.
        session->set_disconnect_status(TransferMetadata::Status::kUnknown);

        session->WriteResponseFrame(ConnectionResponseFrame::REJECT);
        VLOG(1) << "Successfully wrote a rejection response frame";

        session->UpdateTransferMetadata(
            TransferMetadataBuilder()
                .set_usage(session->session_usage())
                .set_status(TransferMetadata::Status::kRejected)
                .build());

        std::move(status_codes_callback)(StatusCodes::kOk);
      });
}

void NearbySharingServiceImpl::Cancel(
    int64_t share_target_id,
    std::function<void(StatusCodes status_codes)> status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_cancel",
      [this, share_target_id,
       status_codes_callback = std::move(status_codes_callback)]() {
        LOG(INFO) << "User canceled transfer";
        DoCancel(share_target_id, std::move(status_codes_callback),
                 /*is_initiator_of_cancellation=*/true);
      });
}

// Note: |share_target| is intentionally passed by value. A share target
// reference could likely be invalidated by the owner during the multistep
// cancellation process.
void NearbySharingServiceImpl::DoCancel(
    int64_t share_target_id,
    std::function<void(StatusCodes status_codes)> status_codes_callback,
    bool is_initiator_of_cancellation) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  ShareSession* session = GetShareSession(share_target_id);
  if (session == nullptr) {
    LOG(WARNING) << __func__ << ": Cancel invoked for unknown share target";
    std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
    return;
  }

  // Cancel all ongoing payload transfers before invoking the transfer update
  // callback. Invoking the transfer update callback first could result in
  // payload cleanup before we have a chance to cancel the payload via Nearby
  // Connections, and the payload tracker might not receive the expected
  // cancellation signals. Also, note that there might not be any ongoing
  // payload transfer, for example, if a connection has not been established
  // yet.
  if (!session->CancelPayloads()) {
    // If session has already been cancelled, report success.
    status_codes_callback(StatusCodes::kOk);
    return;
  }
  if (IncomingShareSession* incoming_session =
          GetIncomingShareSession(share_target_id);
      incoming_session != nullptr) {
    incoming_session->CancelIntroductionTimeout();
  }

  // Inform the user that the transfer has been cancelled before disconnecting
  // because subsequent disconnections might be interpreted as failure.
  // UpdateTransferMetadata will ignore subsequent statuses in favor of this
  // cancelled status. Note that the transfer update callback might have already
  // been invoked as a result of the payload cancellations above, but again,
  // superfluous status updates are handled gracefully by the
  // UpdateTransferMetadata.
  session->UpdateTransferMetadata(
      TransferMetadataBuilder()
          .set_usage(session->session_usage())
          .set_status(TransferMetadata::Status::kCancelled)
          .build());

  // If a connection exists, close the connection. Note: The initiator of a
  // cancellation waits for a short delay before closing the connection,
  // allowing for final processing by the other device. Otherwise, disconnect
  // from endpoint id directly. Note: A share attempt can be cancelled by the
  // user before a connection is fully established, in which case,
  // session->connection() will be null.
  if (session->IsConnected()) {
    LOG(INFO) << "Disconnect fully established endpoint id:"
              << session->endpoint_id();
    if (is_initiator_of_cancellation) {
      // kCancelled status already sent above, no need to send on disconnect.
      session->set_disconnect_status(TransferMetadata::Status::kUnknown);

      RunOnNearbySharingServiceThreadDelayed(
          "initiator_cancel_delay", kInitiatorCancelDelay,
          [this, endpoint_id = session->endpoint_id()]() {
            LOG(INFO) << "Close connection after cancellation delay.";
            CloseConnection(endpoint_id);
          });

      session->WriteCancelFrame();
    } else {
      session->Disconnect();
    }
  } else {
    LOG(INFO) << "Disconnect endpoint id:" << session->endpoint_id();
    nearby_connections_manager_->Disconnect(session->endpoint_id());
    UnregisterShareTarget(share_target_id);
  }

  std::move(status_codes_callback)(StatusCodes::kOk);
}

void NearbySharingServiceImpl::InitiatePairing(
    int64_t share_target_id, BindingRequest::Type binding_type,
    absl::AnyInvocable<void(StatusCodes status_codes) &&>
        status_codes_callback) {
  RunOnNearbySharingServiceThread(
      "api_initiate_pairing",
      [this, share_target_id, binding_type,
       status_codes_callback = std::move(status_codes_callback)]() mutable {
        LOG(INFO) << "InitiatePairing is called";
        OutgoingShareSession* session =
            outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
        if (!session) {
          LOG(WARNING) << "InitiatePairing invoked for unknown share target";
          std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
          return;
        }
        if (binding_type != BindingRequest::FILESYNC) {
          LOG(WARNING) << __func__ << "Only FileSync bindings are supported.";
          std::move(status_codes_callback)(StatusCodes::kInvalidArgument);
          return;
        }
        // Start connection without attachments will initiate pairing.
        std::move(status_codes_callback)(
            ConnectOutgoingSessionOnServiceThread(*session));
      });
}

void NearbySharingServiceImpl::SetVisibility(
    proto::DeviceVisibility visibility, absl::Duration expiration,
    absl::AnyInvocable<void(StatusCodes status_code) &&> callback) {
  RunOnNearbySharingServiceThread(
      "api_set_visibility",
      [this, visibility, expiration, callback = std::move(callback)]() mutable {
        LOG(INFO) << "SetVisibility is called";
        if (account_manager_.GetCurrentAccount() == std::nullopt) {
          switch (visibility) {
            case proto::DeviceVisibility::DEVICE_VISIBILITY_EVERYONE:
            case proto::DeviceVisibility::DEVICE_VISIBILITY_HIDDEN:
              break;
            default:
              LOG(WARNING) << "SetVisibility failed for visibility: "
                           << visibility << ". No account.";
              std::move(callback)(StatusCodes::kInvalidArgument);
              return;
          }
        }
        settings_->SetVisibility(visibility, expiration);
        std::move(callback)(StatusCodes::kOk);
      });
}

NearbyShareSettings* NearbySharingServiceImpl::GetSettings() {
  return settings_.get();
}

NearbyShareCertificateManager*
NearbySharingServiceImpl::GetCertificateManager() {
  return certificate_manager_.get();
}

AccountManager* NearbySharingServiceImpl::GetAccountManager() {
  return &account_manager_;
}

void NearbySharingServiceImpl::OnIncomingConnection(
    absl::string_view endpoint_id, absl::Span<const uint8_t> endpoint_info,
    NearbyConnection* connection) {
  DCHECK(connection);
  // TODO(b/594337141): Dispatch onto service_thread_ via
  // RunOnNearbySharingServiceThread so ThreadChecker can be enabled on
  // CreateIncomingShareSession, OnIncomingAdvertisementDecoded, and
  // IncomingShareSession::OnConnected.

  app_info_->SetActiveFlag();

  // Sync down data from Nearby server when the receiving flow starts, making
  // our best effort to have fresh certificate data. There is no need to wait
  // for the call to finish. The periodic server requests will typically be
  // sufficient, but we don't want the user to be blocked for hours waiting for
  // a periodic sync.
  VLOG(1) << __func__ << ": Downloading certificates from "
          << "Nearby server at start of receiving flow.";
  certificate_manager_->DownloadPublicCertificates();

  ShareTarget placeholder_share_target;
  placeholder_share_target.is_incoming = true;
  int64_t placeholder_share_target_id = placeholder_share_target.id;
  IncomingShareSession& session = CreateIncomingShareSession(
      placeholder_share_target, endpoint_id, /*certificate=*/std::nullopt);
  session.set_session_id(analytics_recorder_.GenerateNextId());
  session.OnConnected(connection);
  connection->SetDisconnectionListener([this, placeholder_share_target_id]() {
    // TODO(b/594337141): Dispatch onto service_thread_ so ThreadChecker can be
    // enabled on OnConnectionDisconnected.
    OnConnectionDisconnected(placeholder_share_target_id);
  });

  std::unique_ptr<Advertisement> advertisement =
      DecodeAdvertisement(endpoint_info);
  OnIncomingAdvertisementDecoded(endpoint_id, session,
                                 std::move(advertisement));
}

NearbySharingService::StatusCodes
NearbySharingServiceImpl::InternalUnregisterSendSurface(
    TransferUpdateCallback* transfer_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  DCHECK(transfer_callback);
  LOG(INFO) << __func__ << ": UnregisterSendSurface is called"
            << ", transfer_callback: " << transfer_callback;

  if (!foreground_send_surface_map_.contains(transfer_callback) &&
      !background_send_surface_map_.contains(transfer_callback)) {
    VLOG(1) << __func__
            << ": unregisterSendSurface failed. Unknown TransferUpdateCallback";
    return StatusCodes::kError;
  }

  if (!foreground_send_surface_map_.empty() && last_outgoing_metadata_ &&
      std::get<2>(*last_outgoing_metadata_).is_final_status()) {
    // We already saw the final status in the foreground
    // Nullify it so the next time the user opens sharing, it starts the UI from
    // the beginning
    last_outgoing_metadata_.reset();
  }

  SendSurfaceState state = SendSurfaceState::kUnknown;
  if (foreground_send_surface_map_.contains(transfer_callback)) {
    foreground_send_surface_map_.erase(transfer_callback);
    state = SendSurfaceState::kForeground;
  } else {
    background_send_surface_map_.erase(transfer_callback);
    state = SendSurfaceState::kBackground;
  }

  // Displays the most recent payload status processed by foreground surfaces on
  // background surfaces.
  if (foreground_send_surface_map_.empty() && last_outgoing_metadata_) {
    auto& [share_target, attachment_container, transfer_metadata] =
        *last_outgoing_metadata_;
    for (auto& background_transfer_callback : background_send_surface_map_) {
      background_transfer_callback.first->OnTransferUpdate(
          share_target, *attachment_container, transfer_metadata);
    }
  }
  if (foreground_send_surface_map_.empty()) {
    share_foreground_send_surface_start_timestamp_ = absl::InfinitePast();
    transfer_position_ = 0;
    if (background_send_surface_map_.empty()) {
      LOG(INFO) << __func__ << ": Last send surface has been unregistered";
      // Clear outgoing_share_targets, outgoing_share_sessions and
      // discovery_cache.
      outgoing_targets_manager_.Cleanup();
    } else {
      LOG(INFO) << __func__
                << ": All foreground send surface has been unregistered";
      outgoing_targets_manager_.AllTargetsLost(
          Milliseconds(NearbyFlags::GetInstance().GetInt64Flag(
              config_package_nearby::nearby_sharing_feature::
                  kUnregisterTargetDiscoveryCacheLostExpiryMs)));
    }
  }

  VLOG(1) << __func__ << ": A SendSurface has been unregistered: "
          << SendSurfaceStateToString(state);
  InvalidateSurfaceState();
  return StatusCodes::kOk;
}

NearbySharingService::StatusCodes
NearbySharingServiceImpl::InternalUnregisterReceiveSurface(
    TransferUpdateCallback* transfer_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  DCHECK(transfer_callback);

  LOG(INFO) << __func__ << ": UnregisterReceiveSurface is called"
            << ", transfer_callback: " << transfer_callback;

  bool is_foreground =
      foreground_receive_callbacks_map_.contains(transfer_callback);
  bool is_background =
      background_receive_callbacks_map_.contains(transfer_callback);
  if (!is_foreground && !is_background) {
    VLOG(1) << __func__
            << ": Unknown transfer callback was un-registered, ignoring.";
    // We intentionally allow this be successful so the caller can be sure
    // they are not registered anymore.
    return StatusCodes::kOk;
  }

  if (!foreground_receive_callbacks_map_.empty() && last_incoming_metadata_ &&
      std::get<2>(*last_incoming_metadata_).is_final_status()) {
    // We already saw the final status in the foreground.
    // Nullify it so the next time the user opens sharing, it starts the UI from
    // the beginning
    last_incoming_metadata_.reset();
  }

  if (is_foreground) {
    foreground_receive_callbacks_map_.erase(transfer_callback);
  } else {
    background_receive_callbacks_map_.erase(transfer_callback);
  }

  // Displays the most recent payload status processed by foreground surfaces on
  // background surface.
  if (foreground_receive_callbacks_map_.empty() && last_incoming_metadata_) {
    auto& [share_target, attachment_container, transfer_metadata] =
        *last_incoming_metadata_;
    for (auto& background_callback : background_receive_callbacks_map_) {
      background_callback.first->OnTransferUpdate(
          share_target, *attachment_container, transfer_metadata);
    }
  }

  VLOG(1) << __func__ << ": A ReceiveSurface("
          << (is_foreground ? "foreground" : "background")
          << ") has been unregistered";
  InvalidateSurfaceState();
  return StatusCodes::kOk;
}

std::string NearbySharingServiceImpl::Dump() const {
  std::stringstream sstream;

  // Dump Nearby Sharing Service state
  sstream << std::boolalpha;
  sstream << "Nearby Sharing Service State" << std::endl;
  sstream << "  IsScanning: " << IsScanning() << std::endl;
  sstream << "  IsConnecting: " << is_connecting_ << std::endl;
  sstream << "  IsTransferring: " << is_transferring_ << std::endl;
  sstream << "  IsSendingFile: " << is_sending_files_ << std::endl;
  sstream << "  IsReceivingFile: " << is_receiving_files_ << std::endl;

  sstream << "  IsScreenLocked: " << device_info_.IsScreenLocked() << std::endl;
  sstream << "  IsBluetoothPresent: " << IsBluetoothPresent() << std::endl;
  sstream << "  IsBluetoothPowered: " << IsBluetoothPowered() << std::endl;
  sstream << "  IsExtendedAdvertisingSupported: "
          << IsExtendedAdvertisingSupported() << std::endl;
  sstream << "  Registered send surfaces: " << std::endl;
  for (const auto& [transfer_callback, discovery_callback] :
       foreground_send_surface_map_) {
    sstream << absl::StrFormat(
                   "    Foreground, vendor ID: %d",
                   static_cast<uint8_t>(discovery_callback.BlockedVendorId()))
            << std::endl;
  }
  for (const auto& [transfer_callback, discovery_callback] :
       background_send_surface_map_) {
    sstream << absl::StrFormat(
                   "    Background, vendor ID: %d",
                   static_cast<uint8_t>(discovery_callback.BlockedVendorId()))
            << std::endl;
  }
  sstream << "  Registered receive surfaces: " << std::endl;
  for (const auto& [callback, vendor_id] : foreground_receive_callbacks_map_) {
    sstream << absl::StrFormat("    Foreground, vendor ID: %d",
                               static_cast<uint8_t>(vendor_id))
            << std::endl;
  }
  for (const auto& [callback, vendor_id] : background_receive_callbacks_map_) {
    sstream << absl::StrFormat("    Background, vendor ID: %d",
                               static_cast<uint8_t>(vendor_id))
            << std::endl;
  }
  sstream << std::noboolalpha;
  sstream << std::endl;

  // Dump scheduled tasks
  sstream << "Nearby Tasks/Certificates State" << std::endl;
  sstream << " Download public certificates: "
          << ConvertToReadableSchedule(
                 preference_manager_,
                 PrefNames::kSchedulerDownloadPublicCertificates)
          << std::endl;
  sstream << " Upload local device certificates: "
          << ConvertToReadableSchedule(
                 preference_manager_,
                 PrefNames::kSchedulerUploadLocalDeviceCertificates)
          << std::endl;
  sstream << " Private certificates expiration: "
          << ConvertToReadableSchedule(
                 preference_manager_,
                 PrefNames::kSchedulerPrivateCertificateExpiration)
          << std::endl;
  sstream << " Public certificates expiration: "
          << ConvertToReadableSchedule(
                 preference_manager_,
                 PrefNames::kSchedulerPublicCertificateExpiration)
          << std::endl;

  // Dump certificates information.
  if (NearbyFlags::GetInstance().GetBoolFlag(
          sharing::config_package_nearby::nearby_sharing_feature::
              kEnableCertificatesDump)) {
    sstream << std::endl;
    sstream << certificate_manager_->Dump();
  }

  sstream << std::endl;
  sstream << nearby_connections_manager_->Dump();
  return sstream.str();
}

// Private methods for NearbyShareSettings::Observer.
void NearbySharingServiceImpl::OnSettingChanged(absl::string_view key,
                                                const Data& data) {
  if (key == PrefNames::kDataUsage) {
    DataUsage data_usage = static_cast<DataUsage>(data.value.as_int64);
    OnDataUsageChanged(data_usage);
  } else if (key == PrefNames::kCustomSavePath) {
    absl::string_view custom_save_path = data.value.as_string;
    OnCustomSavePathChanged(custom_save_path);
  } else if (key == PrefNames::kVisibility) {
    DeviceVisibility visibility =
        static_cast<DeviceVisibility>(data.value.as_int64);
    OnVisibilityChanged(visibility);
  }
}

void NearbySharingServiceImpl::OnDataUsageChanged(DataUsage data_usage) {
  RunOnNearbySharingServiceThread(
      "on_data_usage_changed", [this, data_usage]() {
        LOG(INFO) << "Nearby sharing data usage changed to "
                  << DataUsage_Name(data_usage);
        StopAdvertisingAndInvalidateSurfaceState();
      });
}

void NearbySharingServiceImpl::OnCustomSavePathChanged(
    absl::string_view custom_save_path) {
  RunOnNearbySharingServiceThread(
      "on_custom_save_path_changed",
      [this, custom_save_path = std::string(custom_save_path)]() {
        LOG(INFO) << "Nearby sharing custom save path changed to "
                  << custom_save_path;
        nearby_connections_manager_->SetCustomSavePath(custom_save_path);
      });
}

void NearbySharingServiceImpl::OnVisibilityChanged(
    DeviceVisibility visibility) {
  RunOnNearbySharingServiceThread(
      "on_visibility_changed", [this, visibility]() {
        LOG(INFO) << "Nearby sharing visibility changed to "
                  << DeviceVisibility_Name(visibility);
        StopAdvertisingAndInvalidateSurfaceState();
      });
}

// NearbyShareCertificateManager::Observer:
void NearbySharingServiceImpl::OnPublicCertificatesDownloaded() {
  RunOnNearbySharingServiceThread(
      "on_public_certificates_downloaded", [this]() {
        if (!is_scanning_.load(std::memory_order_seq_cst) ||
            discovered_advertisements_to_retry_map_.empty()) {
          return;
        }

        LOG(INFO) << __func__
                  << ": Public certificates downloaded while scanning. "
                     "Retrying decryption with "
                  << discovered_advertisements_to_retry_map_.size()
                  << " previously discovered advertisements.";
        const auto map_copy = discovered_advertisements_to_retry_map_;
        discovered_advertisements_to_retry_map_.clear();
        for (const auto& id_info_pair : map_copy) {
          discovered_advertisements_retried_set_.insert(id_info_pair.first);
          OnEndpointDiscovered(id_info_pair.first, id_info_pair.second);
        }
      });
}

void NearbySharingServiceImpl::OnPrivateCertificatesChanged() {
  RunOnNearbySharingServiceThread("on-private-certificates-changed", [this]() {
    StopAdvertisingAndInvalidateSurfaceState();
  });
}

void NearbySharingServiceImpl::OnLoginSucceeded(absl::string_view account_id) {
  RunOnNearbySharingServiceThread("on_login_succeeded", [this]() {
    LOG(INFO) << "Account login.";

    // Reset endpoint id after login.  Needs to happen before ResetAllSettings
    // which starts advertising.
    force_new_endpoint_id_ = true;
    ResetAllSettings(/*logout=*/false);
  });
}

void NearbySharingServiceImpl::OnLogoutSucceeded(absl::string_view account_id,
                                                 bool credential_error) {
  RunOnNearbySharingServiceThread(
      "on_logout_succeeded", [this, credential_error]() {
        LOG(INFO) << "Account logout.";

        // Reset endpoint id after logout.  Needs to happen before
        // ResetAllSettings which starts advertising.
        force_new_endpoint_id_ = true;
        // Reset all settings.
        ResetAllSettings(/*logout=*/true);
        if (credential_error) {
          service_observers_.NotifyCredentialError();
        }
      });
}

// NearbyConnectionsManager::DiscoveryListener:
void NearbySharingServiceImpl::OnEndpointDiscovered(
    absl::string_view endpoint_id, absl::Span<const uint8_t> endpoint_info) {
  absl::Time start_time = context_->GetClock()->Now();
  AddEndpointDiscoveryEvent(
      [this, start_time, endpoint_id = std::string(endpoint_id),
       endpoint_info =
           std::vector<uint8_t>(endpoint_info.begin(), endpoint_info.end())]() {
        HandleEndpointDiscovered(start_time, endpoint_id, endpoint_info);
      });
}

void NearbySharingServiceImpl::OnEndpointLost(absl::string_view endpoint_id) {
  AddEndpointDiscoveryEvent([this, endpoint_id = std::string(endpoint_id)]() {
    HandleEndpointLost(endpoint_id);
  });
}

void NearbySharingServiceImpl::OnLockStateChanged(bool locked) {
  RunOnNearbySharingServiceThread("on_lock_state_changed", [this, locked]() {
    VLOG(1) << "Screen lock state changed. (" << locked << ")";
    is_screen_locked_ = locked;
    InvalidateSurfaceState();
  });
}

void NearbySharingServiceImpl::OnSuspendResumeEvent(
    nearby::api::DeviceInfo::SuspendResumeEvent event) {
  bool suspended =
      event == nearby::api::DeviceInfo::SuspendResumeEvent::kSuspend;
  RunOnNearbySharingServiceThread(
      "on_suspend_resume_event", [this, suspended]() {
        suspended_ = suspended;
        if (suspended) {
          LOG(INFO) << "InvalidateSurfaceState due to system suspend";
          resume_delay_timer_.reset();
          InvalidateSurfaceState();
          return;
        }
        resume_delay_timer_ = std::make_unique<ThreadTimer>(
            *service_thread_, "suspend_resume_timer", kResumeDelay, [this]() {
              if (suspended_) {
                return;
              }
              LOG(INFO) << "InvalidateSurfaceState due to system resume";
              InvalidateSurfaceState();
              LOG(INFO) << "Reschedule schedulers due to system resume";
              certificate_manager_->StopScheduledTasks();
              if (account_manager_.GetCurrentAccount().has_value()) {
                certificate_manager_->StartScheduledTasks();
              }
            });
      });
}

void NearbySharingServiceImpl::AdapterPresentChanged(
    sharing::api::BluetoothAdapter* adapter, bool present) {
  RunOnNearbySharingServiceThread("bt_adapter_present_changed", [this, adapter,
                                                                 present]() {
    VLOG(1) << "Bluetooth adapter present state changed. (" << present << ")";
    NearbySharingService::Observer::AdapterState state =
        MapAdapterState(present, adapter->IsPowered());
    service_observers_.NotifyBluetoothStatusChanged(state);
  });
}

void NearbySharingServiceImpl::AdapterPoweredChanged(
    sharing::api::BluetoothAdapter* adapter, bool powered) {
  // When adapter is powered on, it takes some time for the RFCOMM service to
  // be ready.  If we don't wait the RfCommServiceProvider::CreateAsync() call
  // fails with a "device is not ready for use" error.
  // Waiting 500ms seems to be enough to allow it to reliably work.
  // Should investigate if there is a better events to listen to.
  RunOnNearbySharingServiceThreadDelayed(
      "bt_adapter_power_changed", absl::Milliseconds(500),
      [this, adapter, powered]() {
        VLOG(1) << "Bluetooth adapter power state changed. (" << powered << ")";
        NearbySharingService::Observer::AdapterState state =
            MapAdapterState(adapter->IsPresent(), powered);
        service_observers_.NotifyBluetoothStatusChanged(state);
        StopAdvertisingAndInvalidateSurfaceState();
      });
}

void NearbySharingServiceImpl::HardwareErrorReported(
    NearbyFastInitiation* fast_init) {
  RunOnNearbySharingServiceThread("hardware_error_reported", [this]() {
    VLOG(1) << "Hardware error reported, need to restart PC.";
    service_observers_.NotifyIrrecoverableHardwareErrorReported();
    InvalidateSurfaceState();
  });
}

BlockedVendorId NearbySharingServiceImpl::GetReceivingVendorId() const {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  // Prefer a vendor ID provided by a foreground surface.
  auto fg_vendor_it =
      std::find_if(foreground_receive_callbacks_map_.begin(),
                   foreground_receive_callbacks_map_.end(),
                   [](const auto& receive_callback) {
                     return receive_callback.second != BlockedVendorId::kNone;
                   });
  if (fg_vendor_it != foreground_receive_callbacks_map_.end()) {
    return fg_vendor_it->second;
  }
  // Look through background surfaces.
  auto bg_vendor_it =
      std::find_if(background_receive_callbacks_map_.begin(),
                   background_receive_callbacks_map_.end(),
                   [](const auto& receive_callback) {
                     return receive_callback.second != BlockedVendorId::kNone;
                   });
  if (bg_vendor_it != background_receive_callbacks_map_.end()) {
    return bg_vendor_it->second;
  }
  return BlockedVendorId::kNone;
}

BlockedVendorId NearbySharingServiceImpl::GetSendingVendorId() const {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  // Prefer a vendor ID provided by a foreground surface.
  auto fg_vendor_it = std::find_if(
      foreground_send_surface_map_.begin(), foreground_send_surface_map_.end(),
      [](const auto& send_surface) {
        return send_surface.second.BlockedVendorId() != BlockedVendorId::kNone;
      });
  if (fg_vendor_it != foreground_send_surface_map_.end()) {
    return fg_vendor_it->second.BlockedVendorId();
  }
  // Look through background surfaces.
  auto bg_vendor_it = std::find_if(
      background_send_surface_map_.begin(), background_send_surface_map_.end(),
      [](const auto& send_surface) {
        return send_surface.second.BlockedVendorId() != BlockedVendorId::kNone;
      });
  if (bg_vendor_it != background_send_surface_map_.end()) {
    return bg_vendor_it->second.BlockedVendorId();
  }
  return BlockedVendorId::kNone;
}

bool NearbySharingServiceImpl::GetDisableWifiHotspotState() const {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  for (const auto& it : foreground_send_surface_map_) {
    if (it.second.disable_wifi_hotspot()) {
      return true;
    }
  }
  return false;
}

absl::flat_hash_map<TransferUpdateCallback*, BlockedVendorId>&
NearbySharingServiceImpl::GetReceiveCallbacksMapFromState(
    ReceiveSurfaceState state) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  switch (state) {
    case ReceiveSurfaceState::kForeground:
      return foreground_receive_callbacks_map_;
    case ReceiveSurfaceState::kBackground:
      return background_receive_callbacks_map_;
    case ReceiveSurfaceState::kUnknown:
      return foreground_receive_callbacks_map_;
  }
}

bool NearbySharingServiceImpl::IsVisibleInBackground(
    DeviceVisibility visibility) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  return visibility != DeviceVisibility::DEVICE_VISIBILITY_HIDDEN &&
         visibility != DeviceVisibility::DEVICE_VISIBILITY_UNSPECIFIED;
}

std::optional<std::vector<uint8_t>>
NearbySharingServiceImpl::CreateEndpointInfo(
    DeviceVisibility visibility,
    const std::optional<std::string>& device_name) const {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  std::vector<uint8_t> salt;
  std::vector<uint8_t> encrypted_key;

  if (account_manager_.GetCurrentAccount().has_value()) {
    std::optional<NearbyShareEncryptedMetadataKey> encrypted_metadata_key =
        certificate_manager_->EncryptPrivateCertificateMetadataKey(visibility);
    if (encrypted_metadata_key.has_value()) {
      salt = encrypted_metadata_key->salt();
      encrypted_key = encrypted_metadata_key->encrypted_key();
    } else {
      LOG(WARNING) << __func__
                   << ": Failed to encrypt private certificate metadata key "
                   << "for advertisement.";
    }
  }

  // Generate random metadata key for non-login user or failed to generate
  // metadata keys for login user.

  if (salt.empty() || encrypted_key.empty()) {
    salt = GenerateRandomBytes(sharing::Advertisement::kSaltSize);
    encrypted_key = GenerateRandomBytes(
        sharing::Advertisement::kMetadataEncryptionKeyHashByteSize);
  }

  ShareTargetType device_type =
      static_cast<ShareTargetType>(device_info_.GetDeviceType());

  std::unique_ptr<Advertisement> advertisement = Advertisement::NewInstance(
      std::move(salt), std::move(encrypted_key), device_type, device_name,
      visibility == DeviceVisibility::DEVICE_VISIBILITY_EVERYONE
          ? static_cast<uint8_t>(GetReceivingVendorId())
          : static_cast<uint8_t>(BlockedVendorId::kNone),
      /*capabilities=*/{});
  if (advertisement) {
    return advertisement->ToEndpointInfo();
  } else {
    return std::nullopt;
  }
}

void NearbySharingServiceImpl::StartFastInitiationAdvertising() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  VLOG(1) << __func__ << ": Starting fast initiation advertising.";

  if (nearby_fast_initiation_->IsAdvertising()) {
    return;
  }

  nearby_fast_initiation_->StartAdvertising(
      NearbyFastInitiation::FastInitType::kSilent,
      [this]() { OnStartFastInitiationAdvertising(); },
      [this]() { OnStartFastInitiationAdvertisingError(); });
  VLOG(1) << __func__ << ": Fast initiation advertising in kSilent mode.";

  // Log analytics event of sending fast initiation.
  analytics_recorder_.NewSendFastInitialization();
}

void NearbySharingServiceImpl::OnStartFastInitiationAdvertising() {
  VLOG(1) << __func__ << ": Started fast initiation advertising.";
}

void NearbySharingServiceImpl::OnStartFastInitiationAdvertisingError() {
  LOG(ERROR) << __func__ << ": Failed to start fast initiation advertising.";
}

void NearbySharingServiceImpl::StopFastInitiationAdvertising() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  VLOG(1) << __func__ << ": Stopping fast initiation advertising.";

  if (!nearby_fast_initiation_->IsAdvertising()) {
    return;
  }

  nearby_fast_initiation_->StopAdvertising(
      [this]() { OnStopFastInitiationAdvertising(); });
}

void NearbySharingServiceImpl::OnStopFastInitiationAdvertising() {
  VLOG(1) << __func__ << ": Stopped fast initiation advertising";
}

// Processes endpoint discovered/lost events. We queue up the events to ensure
// each discovered or lost event is fully handled before the next is run. For
// example, we don't want to start processing an endpoint-lost event before
// the corresponding endpoint-discovered event is finished. This is especially
// important because of the asynchronous steps required to process an
// endpoint-discovered event.
void NearbySharingServiceImpl::AddEndpointDiscoveryEvent(
    std::function<void()> event) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  endpoint_discovery_events_.push(std::move(event));
  if (endpoint_discovery_events_.size() == 1u) {
    auto discovery_event = std::move(endpoint_discovery_events_.front());
    discovery_event();
  }
}

void NearbySharingServiceImpl::HandleEndpointDiscovered(
    absl::Time start_time, absl::string_view endpoint_id,
    absl::Span<const uint8_t> endpoint_info) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  VLOG(1) << __func__ << ": endpoint_id=" << endpoint_id
          << ", endpoint_info=" << nearby::utils::HexEncode(endpoint_info)
          << " time: " << start_time;
  if (!is_scanning_) {
    VLOG(1)
        << __func__
        << ": Ignoring discovered endpoint because we're no longer scanning";
    FinishEndpointDiscoveryEvent();
    return;
  }

  std::unique_ptr<Advertisement> advertisement =
      DecodeAdvertisement(endpoint_info);
  if (!advertisement) {
    LOG(WARNING) << __func__ << ": Failed to parse discovered advertisement.";
    FinishEndpointDiscoveryEvent();
    return;
  }

  // Now we will report endpoints met before in NearbyConnectionsManager.
  // Check outgoingShareSessionMap first and pass the same shareTarget if we
  // found one.

  // Once we get the advertisement, the first thing to do is decrypt the
  // certificate.
  NearbyShareEncryptedMetadataKey encrypted_metadata_key(
      advertisement->salt(), advertisement->encrypted_metadata_key());

  std::string endpoint_id_copy = std::string(endpoint_id);
  std::vector<uint8_t> endpoint_info_copy{endpoint_info.begin(),
                                          endpoint_info.end()};
  GetCertificateManager()->GetDecryptedPublicCertificate(
      std::move(encrypted_metadata_key),
      [this, start_time, endpoint_id_copy, endpoint_info_copy,
       advertisement_copy =
           *advertisement](std::optional<NearbyShareDecryptedPublicCertificate>
                               decrypted_public_certificate) {
        RunOnNearbySharingServiceThread(
            "outgoing_decrypted_certificate",
            [this, start_time, endpoint_id_copy, endpoint_info_copy,
             advertisement_copy, decrypted_public_certificate]() {
              absl::Time now = context_->GetClock()->Now();
              LOG(INFO) << "Decrypted public certificate, success: "
                        << decrypted_public_certificate.has_value()
                        << ", latency: " << now - start_time;
              OnOutgoingDecryptedCertificate(
                  endpoint_id_copy, endpoint_info_copy, advertisement_copy,
                  decrypted_public_certificate);
            });
      });
}

void NearbySharingServiceImpl::HandleEndpointLost(
    absl::string_view endpoint_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  VLOG(1) << __func__ << ": endpoint_id=" << endpoint_id
          << " time: " << context_->GetClock()->Now();

  if (!is_scanning_) {
    VLOG(1) << __func__
            << ": Ignoring lost endpoint because we're no longer scanning";
    FinishEndpointDiscoveryEvent();
    return;
  }

  discovered_advertisements_to_retry_map_.erase(endpoint_id);
  discovered_advertisements_retried_set_.erase(endpoint_id);
  outgoing_targets_manager_.OnShareTargetLost(
      std::string(endpoint_id),
      Milliseconds(NearbyFlags::GetInstance().GetInt64Flag(
          config_package_nearby::nearby_sharing_feature::
              kDiscoveryCacheLostExpiryMs)));
  FinishEndpointDiscoveryEvent();
}

void NearbySharingServiceImpl::FinishEndpointDiscoveryEvent() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  DCHECK(!endpoint_discovery_events_.empty());
  DCHECK(endpoint_discovery_events_.front() == nullptr);
  endpoint_discovery_events_.pop();

  // Handle the next queued up endpoint discovered/lost event.
  if (!endpoint_discovery_events_.empty()) {
    DCHECK(endpoint_discovery_events_.front() != nullptr);
    auto discovery_event = std::move(endpoint_discovery_events_.front());
    discovery_event();
  }
}

void NearbySharingServiceImpl::LogShareTargetDiscovered(
    const ShareTarget& share_target) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  analytics_recorder_.NewDiscoverShareTarget(
      share_target, scanning_session_id_,
      absl::ToInt64Milliseconds(context_->GetClock()->Now() -
                                scanning_start_timestamp_),
      share_foreground_send_surface_start_timestamp_ == absl::InfinitePast()
          ? -1
          : absl::ToInt64Milliseconds(
                context_->GetClock()->Now() -
                share_foreground_send_surface_start_timestamp_));
}

void NearbySharingServiceImpl::NotifyShareTargetDiscovered(
    const ShareTarget& share_target) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  for (auto& entry : foreground_send_surface_map_) {
    entry.second.OnShareTargetDiscovered(share_target);
  }
  for (auto& entry : background_send_surface_map_) {
    entry.second.OnShareTargetDiscovered(share_target);
  }
}

void NearbySharingServiceImpl::NotifyShareTargetUpdated(
    const ShareTarget& share_target) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnConnectionDisconnected and UnregisterShareTarget run on service_thread_.
  for (auto& entry : foreground_send_surface_map_) {
    entry.second.OnShareTargetUpdated(share_target);
  }
  for (auto& entry : background_send_surface_map_) {
    entry.second.OnShareTargetUpdated(share_target);
  }
}

void NearbySharingServiceImpl::NotifyShareTargetLost(
    const ShareTarget& share_target) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  for (auto& entry : foreground_send_surface_map_) {
    entry.second.OnShareTargetLost(share_target);
  }
  for (auto& entry : background_send_surface_map_) {
    entry.second.OnShareTargetLost(share_target);
  }
}

void NearbySharingServiceImpl::OnOutgoingDecryptedCertificate(
    absl::string_view endpoint_id, absl::Span<const uint8_t> endpoint_info,
    const Advertisement& advertisement,
    std::optional<NearbyShareDecryptedPublicCertificate> certificate) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  // The certificate provides the device name, in order to create a ShareTarget
  // to represent this remote device.
  std::optional<ShareTarget> share_target =
      CreateShareTarget(endpoint_id, advertisement, certificate,
                        /*is_incoming=*/false);
  if (!share_target.has_value()) {
    if (discovered_advertisements_retried_set_.contains(endpoint_id)) {
      LOG(INFO)
          << __func__
          << ": Don't try to download public certificates again for endpoint="
          << endpoint_id;
      FinishEndpointDiscoveryEvent();
      return;
    }

    LOG(INFO) << __func__
              << ": Failed to convert discovered advertisement to share "
              << "target. Ignoring endpoint: " << endpoint_id
              << " until next certificate download.";
    std::vector<uint8_t> endpoint_info_data(endpoint_info.begin(),
                                            endpoint_info.end());

    discovered_advertisements_to_retry_map_[endpoint_id] = endpoint_info_data;
    FinishEndpointDiscoveryEvent();
    return;
  }
  LogShareTargetDiscovered(*share_target);
  outgoing_targets_manager_.OnShareTargetDiscovered(*share_target, endpoint_id,
                                                    std::move(certificate));
  FinishEndpointDiscoveryEvent();
}

void NearbySharingServiceImpl::ScheduleCertificateDownloadDuringDiscovery(
    size_t attempt_count) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnStartDiscoveryResult runs on service_thread_.
  if (attempt_count >= kMaxCertificateDownloadsDuringDiscovery) {
    return;
  }

  certificate_download_during_discovery_timer_ = std::make_unique<ThreadTimer>(
      *service_thread_, "certificate_download_during_discovery_timer",
      kCertificateDownloadDuringDiscoveryPeriod, [this, attempt_count]() {
        OnCertificateDownloadDuringDiscoveryTimerFired(attempt_count);
      });
}

void NearbySharingServiceImpl::OnCertificateDownloadDuringDiscoveryTimerFired(
    size_t attempt_count) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (!is_scanning_) {
    return;
  }

  if (!discovered_advertisements_to_retry_map_.empty()) {
    VLOG(1) << __func__ << ": Detected "
            << discovered_advertisements_to_retry_map_.size()
            << " discovered advertisements that could not decrypt any "
            << "public certificates. Re-downloading certificates.";
    certificate_manager_->DownloadPublicCertificates();
    ++attempt_count;
  }

  ScheduleCertificateDownloadDuringDiscovery(attempt_count);
}

bool NearbySharingServiceImpl::IsBluetoothPresent() const {
  return context_->GetBluetoothAdapter().IsPresent();
}

bool NearbySharingServiceImpl::IsBluetoothPowered() const {
  return context_->GetBluetoothAdapter().IsPowered();
}

bool NearbySharingServiceImpl::IsExtendedAdvertisingSupported() const {
  return context_->GetBluetoothAdapter().IsExtendedAdvertisingSupported();
}

bool NearbySharingServiceImpl::IsLanConnected() const {
  return context_->GetConnectivityManager()->IsLanConnected();
}

bool NearbySharingServiceImpl::HasAvailableConnectionMediums() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  // Check if Wi-Fi or Ethernet LAN is off.  Advertisements won't work, so
  // disable them, unless bluetooth is known to be enabled. Not all platforms
  // have bluetooth, so Wi-Fi LAN is a platform-agnostic check.
  bool is_wifi_lan_enabled = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_sharing_feature::kEnableMediumWifiLan);

  return IsBluetoothPowered() ||
         (is_wifi_lan_enabled &&
          context_->GetConnectivityManager()->IsLanConnected());
}

void NearbySharingServiceImpl::InvalidateSurfaceState() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  InvalidateSendSurfaceState();
  InvalidateAdvertisingState();
}

void NearbySharingServiceImpl::InvalidateSendSurfaceState() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  InvalidateScanningState();
  InvalidateFastInitiationAdvertising();
}

void NearbySharingServiceImpl::InvalidateScanningState() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (suspended_) {
    StopScanning();
    VLOG(1) << __func__
            << ": Stopping discovery because the system is suspended.";
    return;
  }

  // Stop scanning when screen is off.
  if (is_screen_locked_) {
    StopScanning();
    VLOG(1) << __func__ << ": Stopping discovery because the screen is locked.";
    return;
  }

  if (!HasAvailableConnectionMediums()) {
    StopScanning();
    VLOG(1) << __func__
            << ": Stopping scanning because both bluetooth and wifi LAN are "
               "disabled.";
    return;
  }

  if (is_transferring_ || is_connecting_) {
    StopScanning();
    VLOG(1) << __func__
            << ": Stopping discovery because we're currently in the midst of a "
               "transfer.";
    return;
  }

  if (foreground_send_surface_map_.empty()) {
    StopScanning();
    VLOG(1) << __func__
            << ": Stopping discovery because no scanning surface has been "
               "registered.";
    return;
  }

  // Screen is on, Bluetooth is enabled, and Nearby Sharing is enabled! Start
  // discovery.
  StartScanning();
}

void NearbySharingServiceImpl::InvalidateFastInitiationAdvertising() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (suspended_) {
    StopFastInitiationAdvertising();
    VLOG(1) << __func__
            << ": Stopping fast initiation advertising because the "
               "system is suspended.";
    return;
  }

  // Screen is off. Do no work.
  if (is_screen_locked_) {
    StopFastInitiationAdvertising();
    VLOG(1) << __func__
            << ": Stopping fast initiation advertising because the "
               "screen is locked.";
    return;
  }

  if (!IsBluetoothPowered()) {
    StopFastInitiationAdvertising();
    VLOG(1) << __func__
            << ": Stopping fast initiation advertising because "
               "bluetooth is disabled due to powered off.";
    return;
  }

  if (is_transferring_ || is_connecting_) {
    StopFastInitiationAdvertising();
    VLOG(1) << __func__
            << ": Stopping fast initiation advertising because we're "
               "currently in the midst of a "
               "transfer.";
    return;
  }

  if (foreground_send_surface_map_.empty()) {
    StopFastInitiationAdvertising();
    VLOG(1)
        << __func__
        << ": Stopping fast initiation advertising because no foreground send "
           "surface is registered.";
    return;
  }

  StartFastInitiationAdvertising();
}

void NearbySharingServiceImpl::InvalidateAdvertisingState() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (suspended_) {
    StopAdvertising();
    VLOG(1) << __func__
            << ": Stopping advertising because the system is suspended.";
    return;
  }

  bool supports_advertising_on_lock_screen =
      NearbyFlags::GetInstance().GetBoolFlag(
          config_package_nearby::nearby_sharing_feature::kEnableBackup) &&
      sync_manager_.HasSyncBindings();
  DeviceVisibility visibility = settings_->GetVisibility();
  // Do not advertise on lock screen unless Self Share is enabled, or Backup is
  // enabled and there are existing SyncBindings.
  if (is_screen_locked_ && !supports_advertising_on_lock_screen) {
    StopAdvertising();
    VLOG(1) << __func__
            << ": Stopping advertising because the screen is locked.";
    return;
  }

  if (!HasAvailableConnectionMediums()) {
    StopAdvertising();
    VLOG(1) << __func__
            << ": Stopping advertising because both bluetooth and wifi LAN are "
               "disabled.";
    return;
  }

  if (is_transferring_) {
    StopAdvertising();
    VLOG(1) << __func__
            << ": Stopping advertising because we're currently in the midst of "
               "a transfer.";
    return;
  }

  if (foreground_receive_callbacks_map_.empty() &&
      background_receive_callbacks_map_.empty()) {
    StopAdvertising();
    VLOG(1)
        << __func__
        << ": Stopping advertising because no receive surface is registered.";
    return;
  }

  // We should only advertise if the user has set the visibility to something
  // other than HIDDEN or UNSPECIFIED.
  if (!IsVisibleInBackground(visibility)) {
    StopAdvertising();
    VLOG(1) << __func__
            << ": Stopping advertising because device is visible to NO_ONE.";
    return;
  }

  if (is_screen_locked_ && supports_advertising_on_lock_screen) {
    if (visibility != DeviceVisibility::DEVICE_VISIBILITY_SELF_SHARE) {
      VLOG(1) << __func__
              << ": Restarting advertising to SELF_SHARE on lock screen.";
      visibility = DeviceVisibility::DEVICE_VISIBILITY_SELF_SHARE;
    }
  }

  bool need_to_restart_advertising = false;

  // This is used to set up the PairedKeyVerificationRunner correctly on
  // incoming connections.
  advertising_on_screen_locked_ = is_screen_locked_;

  if (last_advertised_device_visibility_ !=
          DeviceVisibility::DEVICE_VISIBILITY_UNSPECIFIED &&
      visibility != last_advertised_device_visibility_) {
    StopAdvertising();
    need_to_restart_advertising = true;
    VLOG(1) << __func__
            << ": Restarting advertising because visibility has changed.";
  }

  PowerLevel power_level;
  if (!foreground_receive_callbacks_map_.empty()) {
    power_level = PowerLevel::kHighPower;
  } else {
    power_level = PowerLevel::kLowPower;
  }
  DataUsage data_usage = settings_->GetDataUsage();
  if (!need_to_restart_advertising &&
      advertising_power_level_ != PowerLevel::kUnknown) {
    if (power_level == advertising_power_level_) {
      VLOG(1) << __func__ << ": Ignoring, already advertising with power level "
              << PowerLevelToString(advertising_power_level_)
              << " and data usage preference " << static_cast<int>(data_usage);
      return;
    }
    StopAdvertising();
    VLOG(1) << __func__ << ": Restart advertising with power level "
            << PowerLevelToString(power_level) << " and data usage preference "
            << static_cast<int>(data_usage);
  }

  std::optional<std::string> device_name;
  if (visibility == DeviceVisibility::DEVICE_VISIBILITY_EVERYONE) {
    device_name = local_device_data_manager_->GetDeviceName();
  }

  // Starts advertising through Nearby Connections. Caller is expected to ensure
  // |listener| remains valid until StopAdvertising is called.
  std::optional<std::vector<uint8_t>> endpoint_info =
      CreateEndpointInfo(visibility, device_name);
  if (!endpoint_info) {
    VLOG(1) << __func__
            << ": Unable to advertise since could not parse the "
               "endpoint info from the advertisement.";
    return;
  }
  if (device_name.has_value()) {
    service_observers_.NotifyHighVisibilityChangeRequested();
  }

  advertising_session_id_ = analytics_recorder_.GenerateNextId();

  VLOG(1) << "Advertising endpoint_info: "
          << absl::BytesToHexString(absl::string_view(
                 reinterpret_cast<const char*>(endpoint_info->data()),
                 endpoint_info->size()));

  const int64_t session_id = advertising_session_id_;
  nearby_connections_manager_->StartAdvertising(
      *endpoint_info,
      /*listener=*/this, power_level, data_usage,
      visibility == DeviceVisibility::DEVICE_VISIBILITY_EVERYONE,
      force_new_endpoint_id_,
      [this, session_id, visibility, data_usage](Status status) {
        // TODO(b/594337141): Dispatch onto service_thread_ so ThreadChecker
        // can be enabled on OnStartAdvertisingResult and SetInHighVisibility.
        // Log analytics event of advertising start.
        analytics_recorder_.NewAdvertiseDevicePresenceStart(
            session_id, visibility,
            status == Status::kSuccess ? SessionStatus::SUCCEEDED_SESSION_STATUS
                                       : SessionStatus::FAILED_SESSION_STATUS,
            data_usage);

        OnStartAdvertisingResult(
            visibility == DeviceVisibility::DEVICE_VISIBILITY_EVERYONE, status);
      });
  force_new_endpoint_id_ = false;

  advertising_power_level_ = power_level;
  last_advertised_device_visibility_ = visibility;
  VLOG(1) << __func__
          << ": StartAdvertising requested over Nearby Connections: "
          << " power level: " << PowerLevelToString(power_level)
          << " screen locked: " << is_screen_locked_
          << " visibility: " << DeviceVisibility_Name(visibility)
          << " data usage: " << DataUsage_Name(data_usage)
          << " advertise device name?: "
          << (device_name.has_value() ? "yes" : "no");

  ScheduleRotateBackgroundAdvertisementTimer();
}

void NearbySharingServiceImpl::StopAdvertising() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (advertising_power_level_ == PowerLevel::kUnknown) {
    VLOG(1) << __func__ << ": Not currently advertising, ignoring.";
    return;
  }

  const int64_t session_id = advertising_session_id_;
  nearby_connections_manager_->StopAdvertising(
      [this, session_id](Status status) {
        // TODO(b/594337141): Dispatch onto service_thread_ so ThreadChecker can
        // be enabled on OnStopAdvertisingResult and SetInHighVisibility.
        // Log analytics event of advertising end.
        analytics_recorder_.NewAdvertiseDevicePresenceEnd(session_id);
        OnStopAdvertisingResult(status);
      });

  VLOG(1) << __func__ << ": Stop advertising requested";

  // Set power level to unknown immediately instead of waiting for the callback.
  // In the case of restarting advertising (e.g. turning off high visibility
  // with contact-based enabled), StartAdvertising will be called
  // immediately after StopAdvertising and will fail if the power level
  // indicates already advertising.
  advertising_power_level_ = PowerLevel::kUnknown;
}

void NearbySharingServiceImpl::StartScanning() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  DCHECK(!is_screen_locked_);
  DCHECK(HasAvailableConnectionMediums());
  DCHECK(!foreground_send_surface_map_.empty());

  if (is_scanning_) {
    VLOG(1) << __func__ << ": We're currently scanning, ignoring.";
    return;
  }

  scanning_start_timestamp_ = context_->GetClock()->Now();
  if (!foreground_send_surface_map_.empty() &&
      share_foreground_send_surface_start_timestamp_ == absl::InfinitePast()) {
    share_foreground_send_surface_start_timestamp_ = scanning_start_timestamp_;
  }
  is_scanning_ = true;
  InvalidateAdvertisingState();

  outgoing_targets_manager_.AllTargetsLost(
      Milliseconds(NearbyFlags::GetInstance().GetInt64Flag(
          config_package_nearby::nearby_sharing_feature::
              kUnregisterTargetDiscoveryCacheLostExpiryMs)));
  discovered_advertisements_to_retry_map_.clear();
  discovered_advertisements_retried_set_.clear();

  scanning_session_id_ = analytics_recorder_.GenerateNextId();

  nearby_connections_manager_->StartDiscovery(
      /*listener=*/this, settings_->GetDataUsage(), alternate_service_uuid_,
      [this](Status status) {
        // TODO(b/594337141): Dispatch onto service_thread_ so ThreadChecker
        // can be enabled on OnStartDiscoveryResult and
        // ScheduleCertificateDownloadDuringDiscovery.
        // Log analytics event of starting discovery.
        analytics::AnalyticsInformation analytics_information;
        analytics_information.send_surface_state =
            foreground_send_surface_map_.empty()
                ? analytics::SendSurfaceState::kBackground
                : analytics::SendSurfaceState::kForeground;
        analytics_recorder_.NewScanForShareTargetsStart(
            scanning_session_id_,
            status == Status::kSuccess ? SessionStatus::SUCCEEDED_SESSION_STATUS
                                       : SessionStatus::FAILED_SESSION_STATUS,
            analytics_information);
        OnStartDiscoveryResult(status);
      });

  InvalidateSendSurfaceState();
  VLOG(1) << __func__ << ": Scanning has started";
}

NearbySharingService::StatusCodes NearbySharingServiceImpl::StopScanning() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (!is_scanning_) {
    VLOG(1) << __func__ << ": Not currently scanning, ignoring.";
    return StatusCodes::kStatusAlreadyStopped;
  }

  // Log analytics event of scanning end.
  analytics_recorder_.NewScanForShareTargetsEnd(scanning_session_id_);

  nearby_connections_manager_->StopDiscovery();
  is_scanning_ = false;
  share_foreground_send_surface_start_timestamp_ = absl::InfinitePast();

  certificate_download_during_discovery_timer_.reset();
  discovered_advertisements_to_retry_map_.clear();
  discovered_advertisements_retried_set_.clear();

  // Note: We don't know if we stopped scanning in preparation to send a file,
  // or we stopped because the user left the page. We'll invalidate after a
  // short delay.

  RunOnNearbySharingServiceThreadDelayed(
      "invalidate_delay", kInvalidateDelay,
      [this]() { InvalidateSurfaceState(); });

  VLOG(1) << __func__ << ": Scanning has stopped.";
  return StatusCodes::kOk;
}

void NearbySharingServiceImpl::StopAdvertisingAndInvalidateSurfaceState() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (advertising_power_level_ != PowerLevel::kUnknown) StopAdvertising();
  InvalidateSurfaceState();
}

void NearbySharingServiceImpl::ScheduleRotateBackgroundAdvertisementTimer() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  absl::BitGen bitgen;
  uint64_t delayMilliseconds = absl::Uniform(
      bitgen,
      absl::ToInt64Milliseconds(kBackgroundAdvertisementRotationDelayMin),
      absl::ToInt64Milliseconds(kBackgroundAdvertisementRotationDelayMax));
  rotate_background_advertisement_timer_ = std::make_unique<ThreadTimer>(
      *service_thread_, "rotate_background_advertisement_timer",
      absl::Milliseconds(delayMilliseconds),
      [this]() { OnRotateBackgroundAdvertisementTimerFired(); });
}

void NearbySharingServiceImpl::OnRotateBackgroundAdvertisementTimerFired() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  LOG(INFO) << __func__ << ": Rotate background advertisement timer fired.";

  if (!foreground_receive_callbacks_map_.empty()) {
    ScheduleRotateBackgroundAdvertisementTimer();
  } else {
    StopAdvertising();
    InvalidateSurfaceState();
  }
}

void NearbySharingServiceImpl::OnTransferComplete() {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnIncomingTransferUpdate and OnOutgoingTransferUpdate run on
  // service_thread_.
  bool was_sending_files = is_sending_files_;
  is_receiving_files_ = false;
  is_transferring_ = false;
  is_sending_files_ = false;

  VLOG(1) << __func__ << ": NearbySharing state change transfer finished";
  // Files transfer is done! Receivers can immediately cancel, but senders
  // should add a short delay to ensure the final in-flight packet(s) make
  // it to the remote device.
  RunOnNearbySharingServiceThreadDelayed(
      "transfer_done_delay",
      was_sending_files ? kInvalidateSurfaceStateDelayAfterTransferDone
                        : absl::Milliseconds(1),
      [this]() { InvalidateSurfaceState(); });
}

void NearbySharingServiceImpl::OnTransferStarted(bool is_incoming) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  is_transferring_ = true;
  if (is_incoming) {
    is_receiving_files_ = true;
  } else {
    is_sending_files_ = true;
  }
  InvalidateSurfaceState();
}

void NearbySharingServiceImpl::OnOutgoingConnection(
    int64_t share_target_id, absl::string_view endpoint_id,
    NearbyConnection* connection, Status status) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  OutgoingShareSession* session =
      outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
  if (session == nullptr) {
    LOG(WARNING) << "Nearby connection connected, but share target "
                 << share_target_id << " already disconnected.";
    nearby_connections_manager_->Disconnect(endpoint_id);
    return;
  }
  if (connection != nullptr) {
    connection->SetDisconnectionListener([this, share_target_id]() {
      // TODO(b/594337141): Dispatch onto service_thread_ so ThreadChecker can
      // be enabled on OnConnectionDisconnected.
      OnConnectionDisconnected(share_target_id);
    });
  }
  if (session->OnConnectResult(connection, status)) {
    session->RunPairedKeyVerification(
        ToProtoOsType(device_info_.GetOsType()),
        {
            // Sender always uses ALL_CONTACTS cert to sign and verify
            // signature.
            .visibility = DeviceVisibility::DEVICE_VISIBILITY_ALL_CONTACTS,
            .last_visibility = DeviceVisibility::DEVICE_VISIBILITY_ALL_CONTACTS,
            .last_visibility_time = absl::UnixEpoch(),
        },
        GetCertificateManager(),
        absl::bind_front(
            &NearbySharingServiceImpl::OnOutgoingConnectionKeyVerificationDone,
            this, share_target_id));
  }
}

void NearbySharingServiceImpl::Fail(IncomingShareSession& session,
                                    TransferMetadata::Status status) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  RunOnNearbySharingServiceThreadDelayed(
      "incoming_rejection_delay", kIncomingRejectionDelay,
      absl::bind_front(&NearbySharingServiceImpl::CloseConnection, this,
                       session.endpoint_id()));

  session.SendFailureResponse(status);
}

void NearbySharingServiceImpl::OnIncomingAdvertisementDecoded(
    absl::string_view endpoint_id, IncomingShareSession& session,
    std::unique_ptr<Advertisement> advertisement) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnIncomingConnection runs on service_thread_.
  int64_t placeholder_share_target_id = session.share_target().id;

  if (!advertisement) {
    LOG(WARNING) << __func__
                 << ": Failed to parse incoming connection from endpoint - "
                 << endpoint_id << ", disconnecting.";
    session.Abort(TransferMetadata::Status::kFailed);
    return;
  }

  NearbyShareEncryptedMetadataKey encrypted_metadata_key(
      advertisement->salt(), advertisement->encrypted_metadata_key());

  // Because we cannot apply std::move on Advertisement in lambda, copy to pass
  // data to lambda.
  GetCertificateManager()->GetDecryptedPublicCertificate(
      std::move(encrypted_metadata_key),
      [this, endpoint_id = std::string(endpoint_id),
       advertisement_copy = *advertisement, placeholder_share_target_id](
          std::optional<NearbyShareDecryptedPublicCertificate>
              decrypted_public_certificate) {
        RunOnNearbySharingServiceThread(
            "incoming_decrypted_certificate",
            // capture endpoint_id string_view as a std::string to ensure the
            // data does not go out of scope.
            [this, endpoint_id, advertisement_copy, placeholder_share_target_id,
             decrypted_public_certificate =
                 std::move(decrypted_public_certificate)]() {
              OnIncomingDecryptedCertificate(endpoint_id, advertisement_copy,
                                             placeholder_share_target_id,
                                             decrypted_public_certificate);
            });
      });
}

void NearbySharingServiceImpl::OnIncomingTransferUpdate(
    const IncomingShareSession& session, const TransferMetadata& metadata) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnIncomingAdvertisementDecoded and OnConnectionDisconnected run on
  // service_thread_.
  // kInProgress status is logged extensively elsewhere so avoid the spam.
  if (metadata.status() != TransferMetadata::Status::kInProgress) {
    VLOG(1) << __func__ << ": Nearby Share service: "
            << "Incoming transfer update for share target with ID "
            << session.share_target().id << ": "
            << TransferMetadata::StatusToString(metadata.status());
  }
  if (metadata.status() != TransferMetadata::Status::kCancelled &&
      metadata.status() != TransferMetadata::Status::kRejected) {
    last_incoming_metadata_ = std::make_tuple(
        session.share_target(),
        AttachmentContainer::Builder(
            session.attachment_container().GetTextAttachments(),
            session.attachment_container().GetFileAttachments(),
            session.attachment_container().GetWifiCredentialsAttachments())
            .SetDestinationDirectory(
                session.attachment_container().GetDestinationDirectory())
            .Build(),
        TransferMetadataBuilder::Clone(metadata)
            .set_is_original(false)
            .build());
  } else {
    last_incoming_metadata_ = std::nullopt;
  }

  if (metadata.is_final_status()) {
    // Log analytics event of receiving attachment end.
    int64_t received_bytes =
        session.attachment_container().GetTotalAttachmentsSize() *
        metadata.progress() / 100;

    analytics_recorder_.NewReceiveAttachmentsEnd(
        session.session_id(), received_bytes,
        ShareSession::ConvertToTransmissionStatus(metadata.status()));

    OnTransferComplete();
    if (metadata.status() != TransferMetadata::Status::kComplete) {
      // For any type of failure, lets make sure any pending files get cleaned
      // up.
      RemoveIncomingPayloads(session);
    } else {
      if (!nearby_connections_manager_->GetAndClearUnknownFilePathsToDelete()
               .empty()) {
        LOG(WARNING) << __func__ << ": Unknown file paths are not empty.";
      }
    }
    // If backup session, update last backup time in preference.
    if (session.session_usage() == ShareSessionUsage::kFileSync) {
      if (session.certificate()) {
        sync_manager_.SetSyncConfigBackupTime(
            session.certificate()->binding_id(),
            metadata.status() == TransferMetadata::Status::kComplete,
            context_->GetClock()->Now());
      }
    }
  } else if (metadata.status() ==
             TransferMetadata::Status::kAwaitingLocalConfirmation) {
    OnTransferStarted(/*is_incoming=*/true);
  }

  auto callbacks = foreground_receive_callbacks_map_;
  if (callbacks.empty()) {
    callbacks = background_receive_callbacks_map_;
  }

  for (auto& callback : callbacks) {
    callback.first->OnTransferUpdate(session.share_target(),
                                     session.attachment_container(), metadata);
  }
}

void NearbySharingServiceImpl::OnOutgoingTransferUpdate(
    OutgoingShareSession& session, const TransferMetadata& metadata) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnConnectionDisconnected runs on service_thread_.
  // kInProgress status is logged extensively elsewhere so avoid the spam.
  if (metadata.status() != TransferMetadata::Status::kInProgress) {
    VLOG(1) << __func__ << ": Nearby Share service: "
            << "Outgoing transfer update for share target with ID "
            << session.share_target().id << ": "
            << TransferMetadata::StatusToString(metadata.status());
  }

  if (metadata.is_final_status()) {
    session.SendAttachmentsCompleted(metadata);
    is_connecting_ = false;
    OnTransferComplete();
  } else if (metadata.status() ==
             TransferMetadata::Status::kAwaitingLocalConfirmation) {
    is_connecting_ = false;
    OnTransferStarted(/*is_incoming=*/false);
  }

  bool has_foreground_send_surface = !foreground_send_surface_map_.empty();
  // only call transfer update when having share session.
  if (has_foreground_send_surface) {
    for (auto& entry : foreground_send_surface_map_) {
      entry.first->OnTransferUpdate(session.share_target(),
                                    session.attachment_container(), metadata);
    }
  } else {
    for (auto& entry : background_send_surface_map_) {
      entry.first->OnTransferUpdate(session.share_target(),
                                    session.attachment_container(), metadata);
    }
  }

  // check whether need to send next payload.
  if (metadata.in_progress_attachment_transferred_bytes().has_value() &&
      metadata.in_progress_attachment_total_bytes().has_value() &&
      *metadata.in_progress_attachment_transferred_bytes() ==
          *metadata.in_progress_attachment_total_bytes()) {
    session.SendNextPayload();
  }

  if (has_foreground_send_surface && metadata.is_final_status()) {
    last_outgoing_metadata_ = std::nullopt;
  } else {
    last_outgoing_metadata_ = std::make_tuple(
        session.share_target(),
        AttachmentContainer::Builder(
            session.attachment_container().GetTextAttachments(),
            session.attachment_container().GetFileAttachments(),
            session.attachment_container().GetWifiCredentialsAttachments())
            .Build(),
        TransferMetadataBuilder::Clone(metadata)
            .set_is_original(false)
            .build());
  }
}

void NearbySharingServiceImpl::CloseConnection(absl::string_view endpoint_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  nearby_connections_manager_->Disconnect(endpoint_id);
}

void NearbySharingServiceImpl::OnIncomingDecryptedCertificate(
    absl::string_view endpoint_id, const Advertisement& advertisement,
    int64_t placeholder_share_target_id,
    std::optional<NearbyShareDecryptedPublicCertificate> certificate) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  auto it = incoming_share_session_map_.find(placeholder_share_target_id);
  if (it == incoming_share_session_map_.end()) {
    VLOG(1) << __func__ << ": Invalid connection for endpoint id - "
            << endpoint_id;
    return;
  }
  if (!it->second.IsConnected()) {
    VLOG(1) << __func__ << ": Connection has been closed for endpoint id - "
            << endpoint_id;
    incoming_share_session_map_.erase(it);
    return;
  }
  NearbyConnection* connection = it->second.connection();
  int64_t session_id = it->second.session_id();

  std::optional<ShareTarget> share_target =
      CreateShareTarget(endpoint_id, advertisement, certificate,
                        /*is_incoming=*/true);
  if (!share_target) {
    LOG(WARNING) << __func__
                 << ": Failed to convert advertisement to share target for "
                    "incoming connection, disconnecting";
    it->second.Abort(TransferMetadata::Status::kFailed);
    return;
  }
  // Remove placeholder share target since we are creating the actual share
  // target below.
  incoming_share_session_map_.erase(it);

  int64_t share_target_id = share_target->id;
  VLOG(1) << __func__ << ": Received incoming connection from "
          << share_target_id;

  IncomingShareSession& session = CreateIncomingShareSession(
      *share_target, endpoint_id, std::move(certificate));
  // Copy session id from placeholder session to actual session.
  session.set_session_id(session_id);
  session.OnConnected(connection);
  // Need to rebind the disconnect listener to the new share target id.
  connection->SetDisconnectionListener([this, share_target_id]() {
    // TODO(b/594337141): Dispatch onto service_thread_ so ThreadChecker can be
    // enabled on OnConnectionDisconnected.
    OnConnectionDisconnected(share_target_id);
  });

  session.RunPairedKeyVerification(
      ToProtoOsType(device_info_.GetOsType()),
      {
          .visibility = settings_->GetVisibility(),
          .last_visibility = settings_->GetLastVisibility(),
          .last_visibility_time = settings_->GetLastVisibilityTimestamp(),
          .screen_locked_advertising = advertising_on_screen_locked_,
      },
      GetCertificateManager(),
      absl::bind_front(
          &NearbySharingServiceImpl::OnIncomingConnectionKeyVerificationDone,
          this, share_target_id));
}

std::function<void(bool is_timeout,
                   std::optional<nearby::sharing::service::proto::V1Frame>)>
NearbySharingServiceImpl::CreateIncomingFrameReadCallback(
    int64_t share_target_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  return [this,
          is_shutting_down =
              std::weak_ptr<std::atomic<bool>>(is_shutting_down_),
          share_target_id](
             bool is_timeout,
             std::optional<nearby::sharing::service::proto::V1Frame> frame) {
    std::shared_ptr<std::atomic<bool>> shutting_down = is_shutting_down.lock();
    if (shutting_down == nullptr ||
        shutting_down->load(std::memory_order_seq_cst)) {
      return;
    }
    OnIncomingSessionFrameRead(share_target_id, is_timeout, std::move(frame));
  };
}

std::function<void(bool is_timeout,
                   std::optional<nearby::sharing::service::proto::V1Frame>)>
NearbySharingServiceImpl::CreateOutgoingFrameReadCallback(
    int64_t share_target_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  return [this,
          is_shutting_down =
              std::weak_ptr<std::atomic<bool>>(is_shutting_down_),
          share_target_id](
             bool is_timeout,
             std::optional<nearby::sharing::service::proto::V1Frame> frame) {
    std::shared_ptr<std::atomic<bool>> shutting_down = is_shutting_down.lock();
    if (shutting_down == nullptr ||
        shutting_down->load(std::memory_order_seq_cst)) {
      return;
    }
    OnOutgoingSessionFrameRead(share_target_id, is_timeout, std::move(frame));
  };
}

void NearbySharingServiceImpl::OnIncomingSessionFrameRead(
    int64_t share_target_id, bool is_timeout,
    std::optional<nearby::sharing::service::proto::V1Frame> frame) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  IncomingShareSession* session = GetIncomingShareSession(share_target_id);
  if (session == nullptr || !session->IsConnected() ||
      session->got_final_status()) {
    LOG(WARNING) << __func__
                 << ": Session not connected or already finalized, stop "
                    "reading frames from target: "
                 << share_target_id;
    return;
  }
  if (is_timeout) {
    LOG(WARNING) << __func__ << ": Timed out reading frame from target: "
                 << share_target_id;
    session->Abort(TransferMetadata::Status::kTimedOut);
    return;
  }
  if (!frame.has_value()) {
    // This is the case when the connection has been closed since we wait
    // indefinitely for incoming frames.
    return;
  }

  VLOG(1) << "Received incoming frame type: " << static_cast<int>(frame->type())
          << " from " << share_target_id;
  switch (frame->type()) {
    case service::proto::V1Frame::CANCEL:
      // Cancel the introduction timeout synchronously and return without
      // re-arming ReadFrame so an expiring timer or later frame cannot race
      // ahead of the queued DoCancel call.
      session->CancelIntroductionTimeout();
      RunOnNearbySharingServiceThread("cancel_transfer", [this,
                                                          share_target_id]() {
        LOG(INFO) << __func__ << ": Read the cancel frame, closing connection";
        DoCancel(
            share_target_id, [](StatusCodes status_codes) {},
            /*is_initiator_of_cancellation=*/false);
      });
      return;
    case service::proto::V1Frame::INTRODUCTION:
      OnReceivedIntroduction(*session, frame->introduction());
      // OnReceivedIntroduction will schedule the next ReadFrame.
      return;
    default:
      LOG(ERROR) << __func__ << ": Discarding unknown frame of type: "
                 << static_cast<int>(frame->type());
      break;
  }

  session->frames_reader()->ReadFrame(
      CreateIncomingFrameReadCallback(share_target_id), absl::ZeroDuration());
}

void NearbySharingServiceImpl::OnIncomingConnectionKeyVerificationDone(
    int64_t share_target_id,
    PairedKeyVerificationRunner::PairedKeyVerificationResult result,
    OSType share_target_os_type) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  IncomingShareSession* session = GetIncomingShareSession(share_target_id);
  if (!session || !session->IsConnected()) {
    VLOG(1) << __func__ << ": Invalid connection or endpoint id";
    return;
  }
  if (!session->ProcessKeyVerificationResult(
          result, share_target_os_type, [this, share_target_id]() {
            LOG(WARNING) << "Timed out waiting for introduction from target: "
                         << share_target_id;
            IncomingShareSession* session =
                GetIncomingShareSession(share_target_id);
            if (session != nullptr && session->IsConnected() &&
                !session->got_final_status()) {
              session->Abort(TransferMetadata::Status::kTimedOut);
            }
          })) {
    session->Abort(result == PairedKeyVerificationRunner::
                                 PairedKeyVerificationResult::kCancelled
                       ? TransferMetadata::Status::kCancelled
                       : TransferMetadata::Status::kDeviceAuthenticationFailed);
    return;
  }
  LOG(INFO) << "Waiting for introduction from " << share_target_id;
  session->frames_reader()->ReadFrame(
      CreateIncomingFrameReadCallback(share_target_id), absl::ZeroDuration());
}

void NearbySharingServiceImpl::OnOutgoingConnectionKeyVerificationDone(
    int64_t share_target_id,
    PairedKeyVerificationRunner::PairedKeyVerificationResult result,
    OSType share_target_os_type) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  OutgoingShareSession* session =
      outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
  if (!session || !session->IsConnected()) {
    return;
  }

  if (!session->ProcessKeyVerificationResult(result, share_target_os_type)) {
    session->Abort(result == PairedKeyVerificationRunner::
                                 PairedKeyVerificationResult::kCancelled
                       ? TransferMetadata::Status::kCancelled
                       : TransferMetadata::Status::kDeviceAuthenticationFailed);
    return;
  }
  if (session->is_transfer_session()) {
    BeginOutgoingTransfer(*session);
  } else {
    BeginOutgoingPairing(*session);
  }
}

void NearbySharingServiceImpl::BeginOutgoingTransfer(
    OutgoingShareSession& session) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  VLOG(1) << __func__ << ": Preparing to send introduction to "
          << session.share_target().id;
  if (!session.SendIntroduction([this, share_target_id =
                                           session.share_target().id]() {
        VLOG(1)
            << "Outgoing mutual acceptance timed out, closing connection for "
            << share_target_id;
        OutgoingShareSession* session =
            outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
        if (session == nullptr) {
          return;
        }
        session->Abort(TransferMetadata::Status::kTimedOut);
      })) {
    LOG(WARNING) << __func__
                 << ": No payloads tied to transfer, disconnecting.";
    session.Abort(TransferMetadata::Status::kMediaUnavailable);
    return;
  }
  // Auto Accept if key verification is successful or skip sender confirmation.
  bool protection_enabled =
      preference_manager_.GetBoolean(PrefNames::kAdvancedProtectionEnabled,
                                     /*default_value=*/false);
  session.SetAdvancedProtectionStatus(protection_enabled);
  if (session.token().empty() || !protection_enabled) {
    // Auto accept if no token or if advanced protection is disabled.
    OutgoingSessionAccept(session);
  } else {
    session.UpdateTransferMetadata(
        TransferMetadataBuilder()
            .set_usage(session.session_usage())
            .set_status(TransferMetadata::Status::kAwaitingLocalConfirmation)
            .set_token(session.token())
            .build());
  }
}

void NearbySharingServiceImpl::BeginOutgoingPairing(
    OutgoingShareSession& session) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  VLOG(1) << __func__ << ": Preparing to initiate pairing with "
          << session.share_target().id;
  session.set_session_usage(ShareSessionUsage::kPairing);
  // Verify that remote really authenticated with self share certificate.
  if (!session.self_share()) {
    LOG(WARNING) << __func__ << ": Not self share, skipping pairing.";
    session.Abort(TransferMetadata::Status::kDeviceAuthenticationFailed);
    return;
  }
  // Use the AwaitingLocalConfirmation status to indicate that the session is
  // waiting InitiateBinding RPC response.
  session.UpdateTransferMetadata(
      TransferMetadataBuilder()
          .set_usage(session.session_usage())
          .set_status(TransferMetadata::Status::kAwaitingLocalConfirmation)
          .build());
  // Call InitiateBinding rpc.
  sync_manager_.AsyncInitiateSyncBinding(
      [this, share_target_id = session.share_target().id](
          absl::StatusOr<std::string> binding_status) {
        LOG(INFO) << __func__ << ": Sync binding rpc completed.";
        OnInitiateSyncBindingResponse(share_target_id,
                                      std::move(binding_status));
      });
}

std::vector<std::string> NearbySharingServiceImpl::GetCertIdsForSyncBinding() {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  std::vector<std::string> cert_ids;
  cert_ids.reserve(2);
  if (auto id = certificate_manager_->GetPrivateCertificateId(
          proto::DeviceVisibility::DEVICE_VISIBILITY_SELF_SHARE)) {
    cert_ids.push_back(*id);
  }
  if (auto id = certificate_manager_->GetPrivateCertificateId(
          proto::DeviceVisibility::DEVICE_VISIBILITY_ALL_CONTACTS)) {
    cert_ids.push_back(*id);
  }
  return cert_ids;
}

void NearbySharingServiceImpl::OnInitiateSyncBindingResponse(
    int64_t share_target_id, absl::StatusOr<std::string> binding_status) {
  RunOnNearbySharingServiceThread(
      "start_peer_binding",
      [this, share_target_id, binding_status = std::move(binding_status)]() {
        OutgoingShareSession* session =
            outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
        if (!session || !session->IsConnected()) {
          LOG(WARNING) << __func__
                       << ": Session not connected, stop binding to: "
                       << share_target_id;
          return;
        }
        if (binding_status.ok()) {
          std::string binding_id = binding_status.value();
          LOG(INFO) << __func__
                    << ": Sync binding rpc succeeded: id=" << binding_id;
          session->StartPeerBinding(
              binding_id, BindingRequest::FILESYNC, GetCertIdsForSyncBinding(),
              [this,
               is_shutting_down =
                   std::weak_ptr<std::atomic<bool>>(is_shutting_down_),
               share_target_id, binding_id](const BindingResponse& response) {
                std::shared_ptr<std::atomic<bool>> shutting_down =
                    is_shutting_down.lock();
                if (shutting_down == nullptr ||
                    shutting_down->load(std::memory_order_seq_cst)) {
                  return;
                }
                OnPeerSyncBindingComplete(share_target_id, binding_id,
                                          response);
              });
        } else {
          LOG(INFO) << __func__ << ": Sync binding rpc failed.";
          session->Abort(TransferMetadata::Status::kFailed);
        }
      });
}

void NearbySharingServiceImpl::OnPeerSyncBindingComplete(
    int64_t share_target_id, absl::string_view binding_id,
    const BindingResponse& binding_response) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  OutgoingShareSession* session =
      outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
  if (!session || !session->IsConnected()) {
    LOG(WARNING) << __func__ << ": Session not connected, stop binding to: "
                 << share_target_id;
    return;
  }
  if (binding_response.status() != BindingResponse::SUCCESS) {
    LOG(INFO) << __func__ << ": Sync binding response failed.";
    session->Abort(binding_response.status() == BindingResponse::DECLINED
                       ? TransferMetadata::Status::kRejected
                       : TransferMetadata::Status::kFailed);
    return;
  }
  LOG(INFO) << __func__ << ": Sync binding response succeeded, disconnecting.";
  // Binding receiver side will wait for connection disconnect after sending the
  // BindingResponse message.
  session->Disconnect();

  sync::SyncBinding binding;
  binding.set_binding_id(binding_id);
  binding.set_source_name(session->share_target().device_name);
  // Set default destination directory to Downloads/`device_name`.
  FilePath destination_path{settings_->GetCustomSavePath()};
  // Even though the device name is used as a folder name, we sanitize it as a
  // file name as it is not supposed to contain sub paths.
  destination_path.append(
      FilePath(SanitizeFileName(session->share_target().device_name)));
  binding.set_destination_directory(destination_path.ToString());
  binding.set_source_device_type(
      ShareTargetTypeToSourceDeviceType(session->share_target().type));
  sync_manager_.AddSyncBinding(binding);
  session->UpdateTransferMetadata(
      TransferMetadataBuilder()
          .set_usage(session->session_usage())
          .set_binding_id(binding_id)
          .set_status(TransferMetadata::Status::kComplete)
          .build());
  // Update binding id in peer certificates so we can identify the sync peer
  // immediately without waiting for cert sync from Backend.
  for (const auto& cert_id : binding_response.cert_ids()) {
    certificate_manager_->AddBindingToPublicCertificate(cert_id, binding_id);
  }

  if (binding_response.has_join_binding_time()) {
    auto join_binding_time =
        util_time::DecodeGoogleApiProto(binding_response.join_binding_time());
    if (join_binding_time.ok()) {
      certificate_manager_->SetJoinBindingTime(join_binding_time.value(),
                                               kJoinBindingTimeLifeTime);
    }
  }
  // TODO: Remove this check after BE supports cert download without join time.
  // Without join time, the new download can overwrite the bindings we added
  // from the binding response.
  if (binding_response.has_join_binding_time()) {
    // Download public certificates again to update the newly added sync
    // binding.
    certificate_manager_->DownloadPublicCertificates();
  }
}

void NearbySharingServiceImpl::OnReceivedIntroduction(
    IncomingShareSession& session, const IntroductionFrame& frame) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  LOG(INFO) << __func__ << ": Successfully read the introduction frame.";

  FilePath save_path{settings_->GetCustomSavePath()};
  std::optional<TransferMetadata::Status> status = session.ProcessIntroduction(
      frame, save_path, sync_manager_, device_info_);
  if (status.has_value()) {
    Fail(session, *status);
    return;
  }
  OnStorageCheckCompleted(session);
}

void NearbySharingServiceImpl::OnReceiveConnectionResponse(
    int64_t share_target_id, bool is_timeout,
    std::optional<ConnectionResponseFrame> frame) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  OutgoingShareSession* session =
      outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
  if (!session || !session->IsConnected()) {
    LOG(WARNING) << __func__
                 << ": Ignore received connection response, due to no "
                    "connection established.";
    return;
  }

  std::optional<TransferMetadata::Status> status =
      session->HandleConnectionResponse(is_timeout, std::move(frame));
  if (status.has_value()) {
    session->Abort(*status);
    return;
  }
  session->SendPayloads(
      CreateOutgoingFrameReadCallback(share_target_id),
      absl::bind_front(
          &NearbySharingServiceImpl::OnOutgoingPayloadTransferUpdates, this,
          share_target_id));
}

void NearbySharingServiceImpl::OnStorageCheckCompleted(
    IncomingShareSession& session) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (!session.ReadyForTransfer(
          [this, share_target_id = session.share_target().id]() {
            VLOG(1) << "Incoming mutual acceptance timed out, closing "
                       "connection for "
                    << share_target_id;
            IncomingShareSession* session =
                GetIncomingShareSession(share_target_id);
            if (session != nullptr) {
              Fail(*session, TransferMetadata::Status::kTimedOut);
            }
          },
          CreateIncomingFrameReadCallback(session.share_target().id))) {
    return;
  }
  // Don't need to wait for user to accept for Self share.
  LOG(INFO) << __func__ << ": Auto-accepting self share.";
  session.AcceptTransfer(absl::bind_front(
      &NearbySharingServiceImpl::OnIncomingPayloadTransferUpdates, this,
      session.share_target().id));
  OnTransferStarted(/*is_incoming=*/true);
}

void NearbySharingServiceImpl::OnOutgoingSessionFrameRead(
    int64_t share_target_id, bool is_timeout,
    std::optional<nearby::sharing::service::proto::V1Frame> frame) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  if (!frame.has_value()) {
    // This is the case when the connection has been closed since we wait
    // indefinitely for incoming frames.
    return;
  }

  switch (frame->type()) {
    case nearby::sharing::service::proto::V1Frame::CANCEL:
      RunOnNearbySharingServiceThread("cancel_transfer", [this,
                                                          share_target_id]() {
        LOG(INFO) << __func__ << ": Read the cancel frame, closing connection";
        DoCancel(
            share_target_id, [](StatusCodes status_codes) {},
            /*is_initiator_of_cancellation=*/false);
      });
      break;
    default:
      LOG(ERROR) << __func__ << ": Discarding unknown frame of type: "
                 << static_cast<int>(frame->type());
      break;
  }

  OutgoingShareSession* session =
      outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
  if (!session || !session->IsConnected()) {
    LOG(WARNING) << __func__
                 << ": Session not connected, stop reading frames from target: "
                 << share_target_id;
    return;
  }

  session->frames_reader()->ReadFrame(
      CreateOutgoingFrameReadCallback(share_target_id), absl::ZeroDuration());
}

void NearbySharingServiceImpl::OnConnectionDisconnected(
    int64_t share_target_id) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // SetDisconnectionListener callbacks dispatch onto service_thread_.
  if (IsShuttingDown()) {
    return;
  }
  ShareSession* session = GetShareSession(share_target_id);
  if (session != nullptr) {
    session->OnDisconnect();
  }
  UnregisterShareTarget(share_target_id);
}

std::optional<ShareTarget> NearbySharingServiceImpl::CreateShareTarget(
    absl::string_view endpoint_id, const Advertisement& advertisement,
    const std::optional<NearbyShareDecryptedPublicCertificate>& certificate,
    bool is_incoming) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // NearbySharingServiceImplTest.CreateShareTarget invokes this on
  // service_thread_.
  if (!advertisement.device_name() && !certificate.has_value()) {
    VLOG(1) << __func__
            << ": Failed to retrieve public certificate for contact "
               "only advertisement.";
    return std::nullopt;
  }

  std::optional<std::string> device_name =
      GetDeviceName(advertisement, certificate);
  if (!device_name.has_value()) {
    VLOG(1) << __func__
            << ": Failed to retrieve device name for advertisement.";
    return std::nullopt;
  }

  ShareTarget target;
  target.type = advertisement.device_type();
  target.device_name = std::move(*device_name);
  target.is_incoming = is_incoming;
  target.device_id = GetDeviceId(endpoint_id, certificate);
  target.vendor_id = advertisement.vendor_id();
  if (certificate.has_value()) {
    target.for_self_share = certificate->for_self_share();

    if (certificate->unencrypted_metadata().has_full_name())
      target.full_name = certificate->unencrypted_metadata().full_name();

    if (certificate->unencrypted_metadata().has_icon_url()) {
      absl::StatusOr<::nearby::network::Url> url =
          ::nearby::network::Url::Create(
              certificate->unencrypted_metadata().icon_url());
      if (url.ok()) {
        target.image_url = url.value();
      } else {
        target.image_url = std::nullopt;
      }
    }
    // Always prefer the certificate's vendor ID if available.
    if (certificate->unencrypted_metadata().has_vendor_id()) {
      target.vendor_id = certificate->unencrypted_metadata().vendor_id();
    }
    target.is_known = true;
  }
  return target;
}

void NearbySharingServiceImpl::OnIncomingPayloadTransferUpdates(
    int64_t share_target_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  IncomingShareSession* incoming_session =
      GetIncomingShareSession(share_target_id);
  if (incoming_session == nullptr) {
    return;
  }
  std::optional<TransferMetadata> metadata =
      incoming_session->ProcessPayloadTransferUpdates();
  if (!metadata.has_value()) {
    return;
  }

  // Make sure to call this before calling Disconnect, or we risk losing
  // some transfer updates in the receive case due to the Disconnect call
  // cleaning up share targets.
  incoming_session->UpdateTransferMetadata(*metadata);

  if (TransferMetadata::IsFinalStatus(metadata->status())) {
    // Cancellation has its own disconnection strategy, possibly adding a
    // delay before disconnection to provide the other party time to
    // process the cancellation.
    if (metadata->status() != TransferMetadata::Status::kCancelled) {
      incoming_session->Disconnect();
    }
  }
}

void NearbySharingServiceImpl::OnOutgoingPayloadTransferUpdates(
    int64_t share_target_id) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  OutgoingShareSession* session =
      outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
  if (!session) {
    // ShareTarget already disconnected.
    LOG(WARNING) << "Received payload update after share target disconnected: "
                 << share_target_id;
    return;
  }

  std::optional<TransferMetadata> metadata =
      session->ProcessPayloadTransferUpdates();
  if (!metadata.has_value()) {
    return;
  }

  // kInProgress status is logged extensively elsewhere so avoid the spam.
  if (metadata->status() != TransferMetadata::Status::kInProgress) {
    VLOG(1) << __func__ << ": Nearby Share service: "
            << "Payload transfer update for share target with ID "
            << share_target_id << ": "
            << TransferMetadata::StatusToString(metadata->status());
  }

  if (metadata->status() == TransferMetadata::Status::kComplete) {
    session->DelayComplete(*metadata);
    return;
  }
  // Make sure to call this before calling Disconnect, or we risk losing some
  // transfer updates in the receive case due to the Disconnect call cleaning up
  // share targets.
  session->UpdateTransferMetadata(*metadata);

  // Cancellation has its own disconnection strategy, possibly adding a delay
  // before disconnection to provide the other party time to process the
  // cancellation.
  if (TransferMetadata::IsFinalStatus(metadata->status()) &&
      metadata->status() != TransferMetadata::Status::kCancelled) {
    // Failed to send. No point in continuing, so disconnect immediately.
    session->Disconnect();
  }
}

void NearbySharingServiceImpl::RemoveIncomingPayloads(
    const IncomingShareSession& session) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnIncomingTransferUpdate and
  // NearbySharingServiceImplTest.RemoveIncomingPayloads run on service_thread_.
  LOG(INFO) << __func__ << ": Cleaning up payloads due to transfer failure";
  std::vector<FilePath> files_for_deletion = session.GetPayloadFilePaths();
  nearby_connections_manager_->ClearIncomingPayloads();
  auto file_paths_to_delete =
      nearby_connections_manager_->GetAndClearUnknownFilePathsToDelete();
  for (auto it = file_paths_to_delete.begin(); it != file_paths_to_delete.end();
       ++it) {
    VLOG(1) << __func__ << ": Has unknown file path to delete.";
    files_for_deletion.push_back(*it);
  }
  file_handler_.DeleteFilesFromDisk(std::move(files_for_deletion), []() {});
}

IncomingShareSession& NearbySharingServiceImpl::CreateIncomingShareSession(
    const ShareTarget& share_target, absl::string_view endpoint_id,
    std::optional<NearbyShareDecryptedPublicCertificate> certificate) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnIncomingConnection runs on service_thread_.
  DCHECK(share_target.is_incoming);
  auto [it, inserted] = incoming_share_session_map_.try_emplace(
      share_target.id, context_->GetClock(), *service_thread_,
      nearby_connections_manager_.get(), analytics_recorder_,
      std::string(endpoint_id), share_target,
      absl::bind_front(&NearbySharingServiceImpl::OnIncomingTransferUpdate,
                       this));
  if (!inserted) {
    LOG(ERROR) << __func__ << ": Incoming share target id already exists "
               << share_target.id;
  }
  if (certificate.has_value()) {
    it->second.set_certificate(std::move(*certificate));
  }
  return it->second;
}

ShareSession* NearbySharingServiceImpl::GetShareSession(
    int64_t share_target_id) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnConnectionDisconnected runs on service_thread_.
  ShareSession* result = GetIncomingShareSession(share_target_id);
  if (result != nullptr) {
    return result;
  }
  return outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
}

IncomingShareSession* NearbySharingServiceImpl::GetIncomingShareSession(
    int64_t share_target_id) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // GetShareSession runs on service_thread_.
  auto it = incoming_share_session_map_.find(share_target_id);
  if (it == incoming_share_session_map_.end()) {
    return nullptr;
  }

  return &it->second;
}

void NearbySharingServiceImpl::UnregisterShareTarget(int64_t share_target_id) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnConnectionDisconnected runs on service_thread_.
  LOG(INFO) << __func__ << ": Unregister share target " << share_target_id;

  // If share target ID is found in incoming_share_session_map_, then it's an
  // incoming share target.
  // Do not destroy the session until it has been removed from the map.
  // Session destruction can trigger callbacks that traverses the map and it
  // cannot access the map while it is being modified.
  auto session_node = incoming_share_session_map_.extract(share_target_id);
  if (!session_node.empty()) {
    if (last_incoming_metadata_ &&
        std::get<0>(*last_incoming_metadata_).id == share_target_id) {
      last_incoming_metadata_.reset();
    }

    // Clear legacy incoming payloads to release resources.
    nearby_connections_manager_->ClearIncomingPayloads();
  } else {
    if (last_outgoing_metadata_ &&
        std::get<0>(*last_outgoing_metadata_).id == share_target_id) {
      last_outgoing_metadata_.reset();
    }
    // Find the endpoint id that matches the given share target.
    OutgoingShareSession* session =
        outgoing_targets_manager_.GetOutgoingShareSession(share_target_id);
    absl::Duration cache_retention =
        Milliseconds(NearbyFlags::GetInstance().GetInt64Flag(
            config_package_nearby::nearby_sharing_feature::
                kUnregisterTargetDiscoveryCacheLostExpiryMs));
    if (session != nullptr) {
      outgoing_targets_manager_.OnShareTargetLost(session->endpoint_id(),
                                                  cache_retention);
    } else {
      // Be careful not to clear out the share session map if a new session
      // was started during the cancellation delay.
      if (!is_scanning_ && !is_transferring_) {
        LOG(INFO) << "Cannot find session for target " << share_target_id
                  << " clearing all outgoing sessions.";
        outgoing_targets_manager_.AllTargetsLost(cache_retention);
      }
    }

    VLOG(1) << __func__
            << ": Unregister outgoing share target: " << share_target_id;
  }
}

void NearbySharingServiceImpl::OnStartAdvertisingResult(bool used_device_name,
                                                        Status status) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // StartAdvertising result callback dispatches onto service_thread_.
  if (status == Status::kSuccess) {
    VLOG(1) << __func__
            << ": StartAdvertising over Nearby Connections was successful.";
    SetInHighVisibility(used_device_name);
  } else {
    LOG(ERROR) << __func__
               << ": StartAdvertising over Nearby Connections failed: "
               << NearbyConnectionsManager::ConnectionsStatusToString(status);
    SetInHighVisibility(false);
    service_observers_.NotifyStartAdvertisingFailure();
  }
}

void NearbySharingServiceImpl::OnStopAdvertisingResult(Status status) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // StopAdvertising result callback dispatches onto service_thread_.
  if (status == Status::kSuccess) {
    VLOG(1) << __func__
            << ": StopAdvertising over Nearby Connections was successful.";
  } else {
    LOG(ERROR) << __func__
               << ": StopAdvertising over Nearby Connections failed: "
               << NearbyConnectionsManager::ConnectionsStatusToString(status);
  }

  // The |advertising_power_level_| is set in |StopAdvertising| instead of
  // here at the callback because when restarting advertising,
  // |StartAdvertising| is called immediately after |StopAdvertising| without
  // waiting for the callback. Nearby Connections queues the requests and
  // completes them in order, so waiting for Stop to complete is unnecessary,
  // but Start will fail if the |advertising_power_level_| indicates we are
  // already advertising.
  SetInHighVisibility(false);
}

void NearbySharingServiceImpl::OnStartDiscoveryResult(Status status) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // StartDiscovery result callback dispatches onto service_thread_.
  bool success = status == Status::kSuccess;
  if (success) {
    VLOG(1) << __func__
            << ": StartDiscovery over Nearby Connections was successful.";

    // Periodically download certificates if there are discovered,
    // contact-based advertisements that cannot decrypt any currently stored
    // certificates.
    ScheduleCertificateDownloadDuringDiscovery(/*attempt_count=*/0);
  } else {
    LOG(ERROR) << __func__
               << ": StartDiscovery over Nearby Connections failed: "
               << NearbyConnectionsManager::ConnectionsStatusToString(status);
  }
  service_observers_.NotifyStartDiscoveryResult(success);
}

void NearbySharingServiceImpl::SetInHighVisibility(
    bool new_in_high_visibility) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(*service_thread_) once
  // OnStartAdvertisingResult and OnStopAdvertisingResult run on
  // service_thread_.
  if (in_high_visibility_ == new_in_high_visibility) {
    return;
  }

  in_high_visibility_ = new_in_high_visibility;
  service_observers_.NotifyHighVisibilityChanged(in_high_visibility_);
}

void NearbySharingServiceImpl::OnLanConnectedChanged(bool connected) {
  RunOnNearbySharingServiceThread(
      "lan_connection_changed", [this, connected]() {
        VLOG(1) << __func__
                << ": LAN Connection state changed. (Connected: " << connected
                << ")";
        on_network_changed_delay_timer_ = std::make_unique<ThreadTimer>(
            *service_thread_, "on_network_changed_delay_timer",
            kProcessNetworkChangeTimerDelay,
            [this]() { StopAdvertisingAndInvalidateSurfaceState(); });
        NearbySharingService::Observer::AdapterState state =
            connected ? NearbySharingService::Observer::AdapterState::ENABLED
                      : NearbySharingService::Observer::AdapterState::DISABLED;
        service_observers_.NotifyLanStatusChanged(state);
      });
}

void NearbySharingServiceImpl::ResetAllSettings(bool logout) {
  NEARBY_DCHECK_ON_EXECUTOR(*service_thread_);
  LOG(INFO) << __func__ << ": Reset all settings!";

  // Stop all services.
  StopAdvertising();
  StopScanning();
  nearby_connections_manager_->Shutdown();
  certificate_manager_->StopScheduledTasks();

  // Reset preferences for logout.
  if (logout) {
    settings_->RemoveSettingsObserver(this);
    // Visibility has a impact on the UI. So let's set this one first
    // so that the UI can be as responsive as possible.
    DeviceVisibility visibility = settings_->GetVisibility();
    NearbyShareSettings::FallbackVisibilityInfo fallback_visibility =
        settings_->GetFallbackVisibility();
    bool is_temporarily_visible =
        fallback_visibility.visibility !=
        DeviceVisibility::DEVICE_VISIBILITY_UNSPECIFIED;
    // When logged out the visibility can either be "everyone" or "hidden". If
    // the visibility wasn't already "always everyone", change it to "hidden".
    if (visibility != DeviceVisibility::DEVICE_VISIBILITY_EVERYONE ||
        is_temporarily_visible) {
      settings_->SetVisibility(DeviceVisibility::DEVICE_VISIBILITY_HIDDEN);
    }
    prefs::RegisterNearbySharingPrefs(preference_manager_,
                                      /*skip_persistent_ones=*/true);

    settings_->AddSettingsObserver(this);
    certificate_manager_->ClearPublicCertificates([](bool result) {
      LOG(INFO) << "Clear public certificates. result: " << result;
    });
  } else {
    // on login generate a new device id
    std::string device_id = GenerateDeviceId();
    preference_manager_.SetString(PrefNames::kDeviceId, device_id);

    // should clear scheduled task to make it works immediately
    settings_->RemoveSettingsObserver(this);
    prefs::ResetSchedulers(preference_manager_);
    settings_->AddSettingsObserver(this);
    settings_->OnLocalDeviceDataChanged(/*did_device_name_change=*/true,
                                        /*did_full_name_change=*/false,
                                        /*did_icon_url_change=*/false);
    // Set contacts visibility when logging in so the user is ready to share
    // immediately. Notify observers as well.
    settings_->SetVisibility(DeviceVisibility::DEVICE_VISIBILITY_ALL_CONTACTS);

    // Start services again on login.
    certificate_manager_->StartScheduledTasks();
  }

  InvalidateSurfaceState();
}

void NearbySharingServiceImpl::RunOnNearbySharingServiceThread(
    absl::string_view task_name, absl::AnyInvocable<void()> task) {
  if (IsShuttingDown()) {
    LOG(WARNING) << __func__ << ": Skip the task " << task_name
                 << " due to service is shutting down.";
    return;
  }

  LOG(INFO) << __func__ << ": Scheduled to run task " << task_name
            << " on API thread.";

  service_thread_->Execute(
      [this,
       is_shutting_down = std::weak_ptr<std::atomic<bool>>(is_shutting_down_),
       task_name = std::string(task_name), task = std::move(task)]() mutable {
        std::shared_ptr<std::atomic<bool>> is_shutting =
            is_shutting_down.lock();
        if (is_shutting == nullptr ||
            is_shutting->load(std::memory_order_seq_cst)) {
          LOG(WARNING) << "Give up the task " << task_name
                       << " due to service is shutting down.";
          return;
        }

        LOG(INFO) << "Started to run task " << task_name << " on API thread. "
                  << context_->GetClock()->Now();
        task();

        LOG(INFO) << "Completed to run task " << task_name << " on API thread.";
      });
}

void NearbySharingServiceImpl::RunOnNearbySharingServiceThreadDelayed(
    absl::string_view task_name, absl::Duration delay,
    absl::AnyInvocable<void()> task) {
  if (IsShuttingDown()) {
    LOG(WARNING) << __func__ << ": Skip the delayed task " << task_name
                 << " due to service is shutting down.";
    return;
  }

  LOG(INFO) << __func__ << ": Scheduled to run delayed task " << task_name
            << " on API thread.";
  service_thread_->DelayedExecute(
      delay,
      [is_shutting_down = std::weak_ptr<std::atomic<bool>>(is_shutting_down_),
       task_name = std::string(task_name), task = std::move(task)]() mutable {
        std::shared_ptr<std::atomic<bool>> is_shutting =
            is_shutting_down.lock();
        if (is_shutting == nullptr ||
            is_shutting->load(std::memory_order_seq_cst)) {
          LOG(WARNING) << "Give up the delayed task " << task_name
                       << " due to service is shutting down.";
          return;
        }

        LOG(INFO) << "Started to run delayed task " << task_name
                  << " on API thread.";
        task();

        LOG(INFO) << "Completed to run delayed task " << task_name
                  << " on API thread.";
      });
}

void NearbySharingServiceImpl::UpdateBackupSavePath(
    absl::string_view binding_id, absl::string_view save_path,
    absl::AnyInvocable<void(NearbySharingService::StatusCodes)>
        status_codes_callback) {
  absl::StatusOr<FilePath> original_path =
      sync_manager_.UpdateSyncBindingDestinationDirectory(binding_id,
                                                          FilePath(save_path));
  // TODO: b/485307320 - If original destination directory exists, move
  // contents to the new destination directory.
  status_codes_callback(original_path.ok() ? StatusCodes::kOk
                                           : StatusCodes::kError);
}

}  // namespace nearby::sharing
