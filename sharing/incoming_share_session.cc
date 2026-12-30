// Copyright 2022 Google LLC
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

#include "sharing/incoming_share_session.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include "location/nearby/cpp/sharing/clients/cpp/common/nearby_sharing_common.h"
#include "location/nearby/sharing/lib/sync/sync_manager.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/time/time.h"
#include "internal/base/file_path.h"
#include "internal/platform/clock.h"
#include "internal/platform/implementation/device_info.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"
#include "proto/sharing_enums.pb.h"
#include "sharing/analytics/analytics_recorder.h"
#include "sharing/attachment_container.h"
#include "sharing/constants.h"
#include "sharing/file_attachment.h"
#include "sharing/internal/public/logging.h"
#include "sharing/nearby_connection.h"
#include "sharing/nearby_connections_manager.h"
#include "sharing/nearby_connections_types.h"
#include "sharing/paired_key_verification_runner.h"
#include "sharing/payload_tracker.h"
#include "sharing/proto/wire_format.pb.h"
#include "sharing/share_session.h"
#include "sharing/share_session_usage.h"
#include "sharing/share_target.h"
#include "sharing/text_attachment.h"
#include "sharing/transfer_metadata.h"
#include "sharing/transfer_metadata_builder.h"
#include "sharing/wifi_credentials_attachment.h"

namespace nearby::sharing {
namespace {

using ::location::nearby::proto::sharing::OSType;
using ::location::nearby::proto::sharing::ResponseToIntroduction;
using ::nearby::sharing::service::proto::AppMetadata;
using ::nearby::sharing::service::proto::ConnectionResponseFrame;
using ::nearby::sharing::service::proto::IntroductionFrame;
using ::nearby::sharing::service::proto::V1Frame;
using ::nearby::sharing::service::proto::WifiCredentials;

}  // namespace

IncomingShareSession::IncomingShareSession(
    Clock* clock, SingleThreadExecutor& service_thread,
    NearbyConnectionsManager* connections_manager,
    analytics::AnalyticsRecorder& analytics_recorder, std::string endpoint_id,
    const ShareTarget& share_target,
    std::function<void(const IncomingShareSession&, const TransferMetadata&)>
        transfer_update_callback)
    : ShareSession(clock, service_thread, connections_manager,
                   analytics_recorder, std::move(endpoint_id), share_target),
      transfer_update_callback_(std::move(transfer_update_callback)) {
  set_session_usage(ShareSessionUsage::kSharing);
}

IncomingShareSession::IncomingShareSession(IncomingShareSession&&) = default;

IncomingShareSession::~IncomingShareSession() = default;

void IncomingShareSession::InvokeTransferUpdateCallback(
    const TransferMetadata& metadata) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // ShareSession::UpdateTransferMetadata runs on service_thread_.
  transfer_update_callback_(*this, metadata);
}

void IncomingShareSession::OnConnectionDisconnected() {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // ShareSession::OnDisconnect runs on service_thread_.
  introduction_timeout_.reset();
}

bool IncomingShareSession::ProcessKeyVerificationResult(
    PairedKeyVerificationRunner::PairedKeyVerificationResult result,
    OSType share_target_os_type,
    absl::AnyInvocable<void()> introduction_timeout_callback) {
  if (!ShareSession::ProcessKeyVerificationResult(result,
                                                  share_target_os_type)) {
    return false;
  }
  introduction_timeout_ = std::make_unique<ThreadTimer>(
      service_thread(), "incoming_introduction_timeout", kReadFramesTimeout,
      std::move(introduction_timeout_callback));
  return true;
}

void IncomingShareSession::CancelIntroductionTimeout() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  introduction_timeout_.reset();
}

std::optional<TransferMetadata::Status>
IncomingShareSession::ProcessIntroduction(
    const IntroductionFrame& introduction_frame, FilePath destination_directory,
    const SyncManager& sync_manager,
    const nearby::api::DeviceInfo& device_info) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  introduction_timeout_.reset();
  if (session_phase_ != SessionPhase::kUninitialized) {
    LOG(WARNING) << __func__
                 << ": Rejecting duplicate introduction frame, session is "
                    "already in phase "
                 << static_cast<int>(session_phase_);
    return TransferMetadata::Status::kRejected;
  }
  session_phase_ = SessionPhase::kTransfer;
  // If transfer is for file sync, override the save path to the custom save
  // path.
  if (introduction_frame.use_case() == IntroductionFrame::FILE_SYNC) {
    set_session_usage(ShareSessionUsage::kFileSync);
    if (!certificate().has_value() || certificate()->binding_id().empty()) {
      LOG(ERROR) << __func__ << ": Binding id is empty for file sync session.";
      return TransferMetadata::Status::kRejected;
    }
    std::optional<sync::SyncBinding> binding =
        sync_manager.GetSyncBinding(certificate()->binding_id());
    if (!binding.has_value()) {
      LOG(ERROR) << __func__ << ": Sync binding not found for binding id: "
                 << certificate()->binding_id();
      return TransferMetadata::Status::kRejected;
    }
    if (!binding->destination_directory().empty()) {
      destination_directory = FilePath(binding->destination_directory());
    }
  }
  int64_t file_size_sum = 0;
  int app_file_count = 0;
  for (const AppMetadata& apk : introduction_frame.app_metadata()) {
    app_file_count += apk.file_name_size();
  }
  AttachmentContainer::Builder builder;
  builder.SetDestinationDirectory(destination_directory);
  // Note: introduction_frame.required_package is not used on non-Android
  // platforms.
  builder.ReserveAttachmentsCount(
      introduction_frame.text_metadata_size(),
      introduction_frame.file_metadata_size() + app_file_count,
      introduction_frame.wifi_credentials_metadata_size());
  int file_index = 0;
  payload_to_file_index_map_.reserve(introduction_frame.file_metadata_size() +
                                     app_file_count);
  for (const auto& file : introduction_frame.file_metadata()) {
    if (file.size() < 0) {
      LOG(WARNING) << "Ignore introduction, due to invalid attachment size";
      return TransferMetadata::Status::kUnsupportedAttachmentType;
    }

    VLOG(1) << "Found file attachment: id=" << file.id()
            << ", type= " << file.type() << ", size=" << file.size()
            << ", payload_id=" << file.payload_id()
            << ", parent_folder=" << file.parent_folder()
            << ", mime_type=" << file.mime_type();
    builder.AddFileAttachment(
        FileAttachment(file.id(), file.size(), file.name(), file.mime_type(),
                       file.type(), file.parent_folder()));
    SetAttachmentPayloadId(file.id(), file.payload_id());
    payload_to_file_index_map_[file.payload_id()] = file_index++;

    if (std::numeric_limits<int64_t>::max() - file.size() < file_size_sum) {
      LOG(WARNING) << "Ignoring introduction, total file size overflowed 64 "
                      "bit integer.";
      return TransferMetadata::Status::kNotEnoughSpace;
    }
    file_size_sum += file.size();
  }

  for (const AppMetadata& apk : introduction_frame.app_metadata()) {
    if (apk.size() <= 0) {
      LOG(WARNING) << __func__
                   << ": Ignore introduction, due to invalid attachment size";
      return TransferMetadata::Status::kUnsupportedAttachmentType;
    }

    VLOG(1) << __func__ << ": Found app attachment: id=" << apk.id()
            << ", app_name=" << apk.app_name()
            << ", package_name=" << apk.package_name()
            << ", size=" << apk.size();
    if (std::numeric_limits<int64_t>::max() - apk.size() < file_size_sum) {
      LOG(WARNING) << __func__
                   << ": Ignoring introduction, total file size overflowed "
                      "64 bit integer.";
      return TransferMetadata::Status::kNotEnoughSpace;
    }
    if (apk.file_name_size() != apk.file_size_size() ||
        apk.file_name_size() != apk.payload_id_size()) {
      LOG(WARNING)
          << __func__
          << ": Ignore introduction, AppMetadata array length mismatch";
      return TransferMetadata::Status::kUnsupportedAttachmentType;
    }
    // Map each apk file to a file attachment.
    for (int index = 0; index < apk.file_name_size(); ++index) {
      if (apk.file_size(index) <= 0) {
        LOG(WARNING) << __func__
                     << ": Ignore introduction, due to invalid apk file size";
        return TransferMetadata::Status::kUnsupportedAttachmentType;
      }
      // Locally generate an attachment id for each apk file, and map it to the
      // payload id.
      FileAttachment apk_file(
          /*id=*/0, apk.file_size(index), apk.file_name(index),
          /*mime_type=*/"", service::proto::FileMetadata::ANDROID_APP);
      int64_t apk_file_id = apk_file.id();
      VLOG(1) << __func__ << ": Found app file name: " << apk.file_name(index)
              << ", attachment id=" << apk_file_id
              << ", file size=" << apk.file_size(index)
              << ", payload_id=" << apk.payload_id(index);
      builder.AddFileAttachment(std::move(apk_file));
      SetAttachmentPayloadId(apk_file_id, apk.payload_id(index));
      payload_to_file_index_map_[apk.payload_id(index)] = file_index++;
    }
    file_size_sum += apk.size();
  }

  for (const auto& text : introduction_frame.text_metadata()) {
    if (text.size() <= 0) {
      LOG(WARNING) << "Ignore introduction, due to invalid attachment size";
      return TransferMetadata::Status::kUnsupportedAttachmentType;
    }

    VLOG(1) << "Found text attachment: id=" << text.id()
            << ", type= " << text.type() << ", size=" << text.size()
            << ", payload_id=" << text.payload_id();
    builder.AddTextAttachment(
        TextAttachment(text.id(), text.type(), text.text_title(), text.size()));
    SetAttachmentPayloadId(text.id(), text.payload_id());
  }

  if (kSupportReceivingWifiCredentials) {
    for (const auto& wifi_credentials :
         introduction_frame.wifi_credentials_metadata()) {
      VLOG(1) << "Found WiFi credentials attachment: id="
              << wifi_credentials.id() << ", ssid= " << wifi_credentials.ssid()
              << ", payload_id=" << wifi_credentials.payload_id();
      builder.AddWifiCredentialsAttachment(WifiCredentialsAttachment(
          wifi_credentials.id(), wifi_credentials.ssid(),
          wifi_credentials.security_type()));
      SetAttachmentPayloadId(wifi_credentials.id(),
                             wifi_credentials.payload_id());
    }
  }

  if (builder.Empty()) {
    LOG(WARNING) << __func__
                 << ": No attachment is found for this share target. It can "
                    "be result of unrecognizable attachment type";
    return TransferMetadata::Status::kUnsupportedAttachmentType;
  }
  mutable_attachment_container() = std::move(*builder.Build());
  // Override save path for this connection.
  // This must be called before the transfer is accepted and payloads are being
  // received.
  connections_manager().OverrideSavePath(endpoint_id(), destination_directory);

  // Log analytics event of receiving introduction.
  analytics_recorder().NewReceiveIntroduction(
      session_id(), share_target(), os_type(),
      IntroductionUseCaseToLoggingUseCase(introduction_frame.use_case()),
      nearby::sharing::cpp::common::GetPowerStatus());

  std::optional<size_t> available_storage =
      device_info.GetAvailableDiskSpaceInBytes(destination_directory);
  if (available_storage.has_value() &&
      *available_storage <= attachment_container().GetStorageSize()) {
    LOG(WARNING) << __func__
                 << ": Not enough space on the receiver. We have informed "
                 << share_target().id;
    return TransferMetadata::Status::kNotEnoughSpace;
  }
  return std::nullopt;
}

bool IncomingShareSession::ReadyForTransfer(
    std::function<void()> accept_timeout_callback,
    std::function<void(bool is_timeout, std::optional<V1Frame> frame)>
        frame_read_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!IsConnected()) {
    LOG(WARNING) << "ReadyForTransfer called when not connected";
    return false;
  }
  ready_for_accept_ = true;
  set_disconnect_status(TransferMetadata::Status::kFailed);

  mutual_acceptance_timeout_ = std::make_unique<ThreadTimer>(
      service_thread(), "incoming_mutual_acceptance_timeout",
      kReadResponseFrameTimeout, std::move(accept_timeout_callback));
  frames_reader()->ReadFrame(std::move(frame_read_callback),
                             absl::ZeroDuration());

  if (!self_share()) {
    TransferMetadataBuilder transfer_metadata_builder;
    transfer_metadata_builder.set_usage(session_usage());
    transfer_metadata_builder.set_status(
        TransferMetadata::Status::kAwaitingLocalConfirmation);
    transfer_metadata_builder.set_token(token());

    UpdateTransferMetadata(transfer_metadata_builder.build());
    return false;
  }
  return true;
}

bool IncomingShareSession::AcceptTransfer(
    absl::AnyInvocable<void()> payload_transfer_updates_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!ready_for_accept_ || !IsConnected()) {
    LOG(WARNING) << "AcceptTransfer call not expected";
    return false;
  }
  ready_for_accept_ = false;
  InitializePayloadTracker(std::move(payload_transfer_updates_callback));
  const absl::flat_hash_map<int64_t, int64_t>& payload_map =
      attachment_payload_map();
  // Register status listener for all payloads.
  for (auto it = payload_map.begin(); it != payload_map.end(); ++it) {
    VLOG(1) << "Started listening for progress on payload: " << it->second
            << " for attachment: " << it->first;

    connections_manager().RegisterPayloadStatusListener(it->second,
                                                        payload_tracker());

    VLOG(1) << __func__ << ": Accepted incoming files from share target - "
            << share_target().id;
  }
  WriteResponseFrame(ConnectionResponseFrame::ACCEPT);
  VLOG(1) << __func__ << ": Successfully wrote response frame";
  // Log analytics event of responding to introduction.
  analytics_recorder().NewRespondToIntroduction(
      ResponseToIntroduction::ACCEPT_INTRODUCTION, session_id());

  UpdateTransferMetadata(
      TransferMetadataBuilder()
          .set_usage(session_usage())
          .set_status(TransferMetadata::Status::kAwaitingRemoteAcceptance)
          .set_token(token())
          .build());

  if (TryUpgradeBandwidth()) {
    // Upgrade bandwidth regardless of advertising visibility because either
    // the system or the user has verified the sender's identity; the
    // stable identifiers potentially exposed by performing a bandwidth
    // upgrade are no longer a concern.
    LOG(INFO) << "Upgrade bandwidth when sending accept.";
  }
  // Log analytics event of starting to receive payloads.
  analytics_recorder().NewReceiveAttachmentsStart(session_id(),
                                                  attachment_container());
  return true;
}

void IncomingShareSession::UpdateFilePayloadPath(int64_t payload_id) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  const auto it = payload_to_file_index_map_.find(payload_id);
  if (it == payload_to_file_index_map_.end()) {
    return;
  }
  FileAttachment& file =
      mutable_attachment_container().GetMutableFileAttachment(it->second);
  // Skip file if it already has file_path set.
  if (file.file_path().has_value()) {
    return;
  }

  std::optional<FilePath> file_path =
      connections_manager().GetIncomingPayloadFilePath(payload_id);
  if (!file_path.has_value()) {
    VLOG(1) << "No payload found for file attachment: " << file.id();
    return;
  }

  VLOG(1) << __func__ << ": Updated file_path=" << file_path->ToString();
  file.set_file_path(*file_path);
}

bool IncomingShareSession::UpdatePayloadContents() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  AttachmentContainer& container = mutable_attachment_container();
  for (const FileAttachment& file : container.GetFileAttachments()) {
    if (!file.file_path().has_value()) {
      LOG(WARNING) << "File path is not set for file attachment: " << file.id();
      return false;
    }
  }
  for (int i = 0; i < container.GetTextAttachments().size(); ++i) {
    TextAttachment& text = container.GetMutableTextAttachment(i);
    const auto it = attachment_payload_map().find(text.id());
    if (it == attachment_payload_map().end()) {
      // This should never happen unless IntroductionFrame has not been
      // processed.
      LOG(WARNING) << "Payload id missing for text attachment: " << text.id();
      return false;
    }
    std::optional<std::vector<uint8_t>> bytes =
        connections_manager().GetIncomingPayloadBytes(it->second);
    if (!bytes.has_value()) {
      LOG(WARNING) << "No payload found for text attachment: " << text.id();
      return false;
    }
    if (bytes->empty()) {
      LOG(WARNING) << "Incoming bytes is empty for text attachment: "
                   << text.id() << " with payload_id: " << it->second;
      return false;
    }

    std::string text_body(bytes->begin(), bytes->end());
    text.set_text_body(text_body);
  }

  for (int i = 0; i < container.GetWifiCredentialsAttachments().size(); ++i) {
    WifiCredentialsAttachment& wifi_credentials_attachment =
        container.GetMutableWifiCredentialsAttachment(i);
    const auto it =
        attachment_payload_map().find(wifi_credentials_attachment.id());
    if (it == attachment_payload_map().end()) {
      // This should never happen unless IntroductionFrame has not been
      // processed.
      LOG(WARNING) << "Payload id missing for WiFi credentials: "
                   << wifi_credentials_attachment.id();
      return false;
    }

    std::optional<std::vector<uint8_t>> bytes =
        connections_manager().GetIncomingPayloadBytes(it->second);
    if (!bytes.has_value()) {
      LOG(WARNING) << "No payload found for WiFi credentials: "
                   << wifi_credentials_attachment.id();
      return false;
    }
    if (bytes->empty()) {
      LOG(WARNING) << "Incoming bytes is empty for WiFi credentials: "
                   << wifi_credentials_attachment.id()
                   << " with payload_id: " << it->second;
      return false;
    }
    WifiCredentials wifi_credentials;
    if (!wifi_credentials.ParseFromArray(bytes->data(), bytes->size())) {
      LOG(WARNING) << "Incoming bytes is invalid for WiFi credentials: "
                   << wifi_credentials_attachment.id()
                   << " with payload_id: " << it->second;
      return false;
    }

    wifi_credentials_attachment.set_password(wifi_credentials.password());
    wifi_credentials_attachment.set_is_hidden(wifi_credentials.hidden_ssid());
  }
  return true;
}

bool IncomingShareSession::FinalizePayloads() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!UpdatePayloadContents()) {
    mutable_attachment_container().ClearAttachments();
    return false;
  }
  return true;
}

std::vector<FilePath> IncomingShareSession::GetPayloadFilePaths() const {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // NearbySharingServiceImpl::RemoveIncomingPayloads runs on service_thread_.
  std::vector<FilePath> file_paths;
  const AttachmentContainer& container = attachment_container();
  const absl::flat_hash_map<int64_t, int64_t>& attachment_paylod_map =
      attachment_payload_map();
  for (const auto& file : container.GetFileAttachments()) {
    auto it = attachment_paylod_map.find(file.id());
    if (it == attachment_paylod_map.end()) {
      continue;
    }
    if (file.file_path().has_value()) {
      FilePath file_path = *file.file_path();
      VLOG(1) << __func__ << ": file_path=" << file_path.ToString();
      file_paths.push_back(file_path);
      continue;
    }
    std::optional<FilePath> file_path =
        connections_manager().GetIncomingPayloadFilePath(it->second);
    if (!file_path.has_value()) {
      LOG(WARNING) << "No payload found for file attachment: " << file.id();
      continue;
    }
    VLOG(1) << __func__ << ": file_path=" << file_path->ToString();
    file_paths.push_back(*file_path);
  }
  return file_paths;
}

bool IncomingShareSession::TryUpgradeBandwidth() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!bandwidth_upgrade_requested_ &&
      attachment_container().GetTotalAttachmentsSize() >=
          kAttachmentsSizeThresholdOverHighQualityMedium) {
    connections_manager().UpgradeBandwidth(endpoint_id());
    bandwidth_upgrade_requested_ = true;
    return true;
  }
  return false;
}

void IncomingShareSession::SendFailureResponse(
    TransferMetadata::Status status) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  // Send response to remote device.
  ConnectionResponseFrame::Status response_status;
  switch (status) {
    case TransferMetadata::Status::kNotEnoughSpace:
      response_status = ConnectionResponseFrame::NOT_ENOUGH_SPACE;
      break;

    case TransferMetadata::Status::kUnsupportedAttachmentType:
      response_status = ConnectionResponseFrame::UNSUPPORTED_ATTACHMENT_TYPE;
      break;

    case TransferMetadata::Status::kTimedOut:
      response_status = ConnectionResponseFrame::TIMED_OUT;
      break;

    case TransferMetadata::Status::kRejected:
      response_status = ConnectionResponseFrame::REJECT;
      break;

    default:
      response_status = ConnectionResponseFrame::UNKNOWN;
      break;
  }

  WriteResponseFrame(response_status);
  DCHECK(TransferMetadata::IsFinalStatus(status))
      << "SendFailureResponse should only be called with a final status";
  UpdateTransferMetadata(TransferMetadataBuilder()
                             .set_usage(session_usage())
                             .set_status(status)
                             .build());
}

std::optional<TransferMetadata>
IncomingShareSession::ProcessPayloadTransferUpdates() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  std::queue<std::unique_ptr<PayloadTransferUpdate>> updates =
      payload_updates_queue()->ReadAll();
  VLOG(1) << "Processing " << updates.size() << " PayloadTransferUpdates";
  if (updates.empty()) {
    return std::nullopt;
  }
  // Cancel acceptance timer when payload transfer update is received.
  // This mean sender has begun sending payload.
  mutual_acceptance_timeout_ = nullptr;
  std::optional<TransferMetadataBuilder> metadata_builder;
  // If there is a batch of updates in the queue, only return the latest
  // TransferMetadata.
  for (; !updates.empty(); updates.pop()) {
    if (updates.front()->payload_id != last_payload_id_) {
      last_payload_id_ = updates.front()->payload_id;
      UpdateFilePayloadPath(*last_payload_id_);
    }
    metadata_builder =
        get_payload_tracker()->ProcessPayloadUpdate(std::move(updates.front()));
    if (!metadata_builder.has_value()) {
      continue;
    }
    TransferMetadata metadata =
        metadata_builder->set_usage(session_usage()).build();
    if (metadata.status() == TransferMetadata::Status::kComplete) {
      if (!FinalizePayloads()) {
        return TransferMetadataBuilder()
            .set_usage(session_usage())
            .set_status(TransferMetadata::Status::kIncompletePayloads)
            .build();
      }
      return metadata;
    }
  }
  return metadata_builder.has_value()
             ? std::make_optional(metadata_builder->build())
             : std::nullopt;
}

void IncomingShareSession::OnConnected(NearbyConnection* connection) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // NearbySharingServiceImpl::OnIncomingConnection runs on service_thread_.
  set_disconnect_status(TransferMetadata::Status::kFailed);
  SetConnection(connection);
}

void IncomingShareSession::PushPayloadTransferUpdateForTest(
    std::unique_ptr<PayloadTransferUpdate> update) {
  payload_updates_queue()->Queue(std::move(update));
}

}  // namespace nearby::sharing
