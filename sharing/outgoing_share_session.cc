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

#include "sharing/outgoing_share_session.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include "location/nearby/cpp/sharing/clients/cpp/common/nearby_sharing_common.h"
#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "internal/base/file_path.h"
#include "internal/base/files.h"
#include "internal/platform/clock.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"
#include "sharing/analytics/analytics_recorder.h"
#include "sharing/attachment_container.h"
#include "sharing/certificates/nearby_share_decrypted_public_certificate.h"
#include "sharing/constants.h"
#include "sharing/file_attachment.h"
#include "sharing/internal/public/logging.h"
#include "sharing/nearby_connection.h"
#include "sharing/nearby_connections_manager.h"
#include "sharing/nearby_connections_types.h"
#include "sharing/nearby_sharing_util.h"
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

using ::location::nearby::proto::sharing::ConnectionLayerStatus;
using ::location::nearby::proto::sharing::EstablishConnectionStatus;
using ::nearby::sharing::proto::DataUsage;
using ::nearby::sharing::service::proto::BindingRequest;
using ::nearby::sharing::service::proto::BindingResponse;
using ::nearby::sharing::service::proto::ConnectionResponseFrame;
using ::nearby::sharing::service::proto::Frame;
using ::nearby::sharing::service::proto::IntroductionFrame;
using ::nearby::sharing::service::proto::V1Frame;

constexpr absl::Duration kBindingResponseFrameTimeout = absl::Minutes(3);

ConnectionLayerStatus ConvertToConnectionLayerStatus(Status status) {
  switch (status) {
    case Status::kUnknown:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_UNKNOWN;
    case Status::kSuccess:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_SUCCESS;
    case Status::kError:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_ERROR;
    case Status::kOutOfOrderApiCall:
      return ConnectionLayerStatus::
          CONNECTION_LAYER_STATUS_OUT_OF_ORDER_API_CALL;
    case Status::kAlreadyHaveActiveStrategy:
      return ConnectionLayerStatus::
          CONNECTION_LAYER_STATUS_ALREADY_HAVE_ACTIVE_STRATEGY;
    case Status::kAlreadyAdvertising:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_ALREADY_ADVERTISING;
    case Status::kAlreadyDiscovering:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_ALREADY_DISCOVERING;
    case Status::kAlreadyListening:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_ALREADY_LISTENING;
    case Status::kEndpointIOError:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_END_POINT_IO_ERROR;
    case Status::kEndpointUnknown:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_END_POINT_UNKNOWN;
    case Status::kConnectionRejected:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_CONNECTION_REJECTED;
    case Status::kAlreadyConnectedToEndpoint:
      return ConnectionLayerStatus::
          CONNECTION_LAYER_STATUS_ALREADY_CONNECTED_TO_END_POINT;
    case Status::kNotConnectedToEndpoint:
      return ConnectionLayerStatus::
          CONNECTION_LAYER_STATUS_NOT_CONNECTED_TO_END_POINT;
    case Status::kBluetoothError:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_BLUETOOTH_ERROR;
    case Status::kBleError:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_BLE_ERROR;
    case Status::kWifiLanError:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_WIFI_LAN_ERROR;
    case Status::kPayloadUnknown:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_PAYLOAD_UNKNOWN;
    case Status::kReset:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_RESET;
    case Status::kTimeout:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_TIMEOUT;
    default:
      return ConnectionLayerStatus::CONNECTION_LAYER_STATUS_UNKNOWN;
  }
}

std::optional<std::vector<uint8_t>> GetBluetoothMacAddressForShareTarget(
    OutgoingShareSession& session) {
  const std::optional<NearbyShareDecryptedPublicCertificate>& certificate =
      session.certificate();
  if (!certificate) {
    LOG(ERROR) << __func__ << ": No decrypted public certificate found for "
               << "share target id: " << session.share_target().id;
    return std::nullopt;
  }

  return GetBluetoothMacAddressFromCertificate(*certificate);
}

}  // namespace

OutgoingShareSession::OutgoingShareSession(
    Clock* clock, SingleThreadExecutor& service_thread,
    NearbyConnectionsManager* connections_manager,
    analytics::AnalyticsRecorder& analytics_recorder, std::string endpoint_id,
    const ShareTarget& share_target,
    absl::AnyInvocable<void(OutgoingShareSession&, const TransferMetadata&)>
        transfer_update_callback)
    : ShareSession(clock, service_thread, connections_manager,
                   analytics_recorder, std::move(endpoint_id), share_target),
      transfer_update_callback_(std::move(transfer_update_callback)) {}

OutgoingShareSession::OutgoingShareSession(OutgoingShareSession&&) = default;

OutgoingShareSession::~OutgoingShareSession() = default;

void OutgoingShareSession::InvokeTransferUpdateCallback(
    const TransferMetadata& metadata) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // ShareSession::UpdateTransferMetadata runs on service_thread_.
  if (metadata.is_final_status()) {
    is_connecting_ = false;
  }
  transfer_update_callback_(*this, metadata);
}

bool OutgoingShareSession::InitiateSendAttachments(
    std::unique_ptr<AttachmentContainer> attachment_container,
    TransferAnalyticsCounts analytics_counts) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  SetAttachmentContainer(std::move(*attachment_container));
  analytics_counts_ = analytics_counts;
  is_transfer_session_ = true;
  is_connecting_ = true;

  // Set session ID.
  set_session_id(analytics_recorder().GenerateNextId());

  // Log analytics event of sending start.
  analytics_recorder().NewSendStart(
      session_id(), analytics_counts_.transfer_position,
      analytics_counts_.concurrent_connections, share_target(), os_type());
  text_payloads_.clear();
  wifi_credentials_payloads_.clear();
  file_payloads_.clear();
  CreateTextPayloads();
  CreateWifiCredentialsPayloads();
  bool success = CreateFilePayloads();
  // Log analytics event of describing attachments.
  analytics_recorder().NewDescribeAttachments(this->attachment_container());
  if (success) {
    if (text_payloads_.empty() && wifi_credentials_payloads_.empty() &&
        file_payloads_.empty()) {
      // Fails in no payloads created.
      success = false;
    }
  }
  if (!success) {
    LOG(WARNING) << __func__
                 << ": Failed to send file to remote ShareTarget. Failed to "
                    "create payloads.";
    UpdateTransferMetadata(
        TransferMetadataBuilder()
            .set_usage(session_usage())
            .set_status(TransferMetadata::Status::kMediaUnavailable)
            .build());
  }
  return success;
}

void OutgoingShareSession::OnConnectionDisconnected() {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // ShareSession::OnDisconnect runs on service_thread_.
  disconnection_timeout_ = nullptr;
  if (pending_complete_metadata_.has_value()) {
    UpdateTransferMetadata(*pending_complete_metadata_);
    pending_complete_metadata_.reset();
  }
}

void OutgoingShareSession::CreateTextPayloads() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  const std::vector<TextAttachment>& attachments =
      attachment_container().GetTextAttachments();
  if (attachments.empty()) {
    return;
  }
  text_payloads_.reserve(attachments.size());
  for (const TextAttachment& attachment : attachments) {
    absl::string_view body = attachment.text_body();
    std::vector<uint8_t> bytes(body.begin(), body.end());
    text_payloads_.emplace_back(bytes);
    SetAttachmentPayloadId(attachment.id(), text_payloads_.back().id);
  }
}

void OutgoingShareSession::CreateWifiCredentialsPayloads() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  const std::vector<WifiCredentialsAttachment>& attachments =
      attachment_container().GetWifiCredentialsAttachments();
  if (attachments.empty()) {
    return;
  }
  wifi_credentials_payloads_.reserve(attachments.size());
  for (const WifiCredentialsAttachment& attachment : attachments) {
    nearby::sharing::service::proto::WifiCredentials wifi_credentials;
    wifi_credentials.set_password(attachment.password());
    wifi_credentials.set_hidden_ssid(attachment.is_hidden());

    std::vector<uint8_t> bytes(wifi_credentials.ByteSizeLong());
    wifi_credentials.SerializeToArray(bytes.data(),
                                      wifi_credentials.ByteSizeLong());
    wifi_credentials_payloads_.emplace_back(bytes);
    SetAttachmentPayloadId(attachment.id(),
                           wifi_credentials_payloads_.back().id);
  }
}

bool OutgoingShareSession::CreateFilePayloads() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (attachment_container().GetFileAttachments().empty()) {
    return true;
  }
  AttachmentContainer& container = mutable_attachment_container();
  file_payloads_.reserve(container.GetFileAttachments().size());

  for (int i = 0; i < container.GetFileAttachments().size(); ++i) {
    FileAttachment& attachment = container.GetMutableFileAttachment(i);
    // All file attachments must have a file path.
    // That is verified in SendAttachments().
    FilePath file_path = *attachment.file_path();
    std::optional<uintmax_t> file_size = Files::GetFileSize(file_path);
    if (!file_size.has_value()) {
      LOG(WARNING) << "Failed to get file size for file: "
                   << file_path.ToString();
      return false;
    }
    attachment.set_size(*file_size);
    Payload payload(file_path, attachment.parent_folder());
    file_payloads_.push_back(std::move(payload));
    SetAttachmentPayloadId(attachment.id(), file_payloads_.back().id);
  }
  return true;
}

bool OutgoingShareSession::FillIntroductionFrame(
    IntroductionFrame* introduction) const {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  const AttachmentContainer& container = attachment_container();
  if (!container.HasAttachments()) {
    return false;
  }
  if (file_payloads_.size() != container.GetFileAttachments().size() ||
      text_payloads_.size() != container.GetTextAttachments().size() ||
      wifi_credentials_payloads_.size() !=
          container.GetWifiCredentialsAttachments().size()) {
    return false;
  }
  // Write introduction of file payloads.
  const std::vector<FileAttachment>& file_attachments =
      container.GetFileAttachments();
  for (int i = 0; i < file_attachments.size(); ++i) {
    const FileAttachment& file = file_attachments[i];
    auto* file_metadata = introduction->add_file_metadata();
    file_metadata->set_id(file.id());
    file_metadata->set_name(file.file_name());
    file_metadata->set_payload_id(file_payloads_[i].id);
    file_metadata->set_type(file.type());
    file_metadata->set_mime_type(file.mime_type());
    file_metadata->set_size(file.size());
    file_metadata->set_parent_folder(file.parent_folder());
  }

  // Write introduction of text payloads.
  const std::vector<TextAttachment>& text_attachments =
      container.GetTextAttachments();
  for (int i = 0; i < text_attachments.size(); ++i) {
    const TextAttachment& text = text_attachments[i];
    auto* text_metadata = introduction->add_text_metadata();
    text_metadata->set_id(text.id());
    text_metadata->set_text_title(text.text_title());
    text_metadata->set_type(text.type());
    text_metadata->set_size(text.size());
    text_metadata->set_payload_id(text_payloads_[i].id);
  }

  // Write introduction of Wi-Fi credentials payloads.
  const std::vector<WifiCredentialsAttachment>& wifi_credentials_attachments =
      container.GetWifiCredentialsAttachments();
  for (int i = 0; i < wifi_credentials_attachments.size(); ++i) {
    const WifiCredentialsAttachment& wifi_credentials =
        wifi_credentials_attachments[i];
    auto* wifi_credentials_metadata =
        introduction->add_wifi_credentials_metadata();
    wifi_credentials_metadata->set_id(wifi_credentials.id());
    wifi_credentials_metadata->set_ssid(wifi_credentials.ssid());
    wifi_credentials_metadata->set_security_type(
        wifi_credentials.security_type());
    wifi_credentials_metadata->set_payload_id(wifi_credentials_payloads_[i].id);
  }
  return true;
}

bool OutgoingShareSession::AcceptTransfer(
    std::function<void(bool is_timeout,
                       std::optional<ConnectionResponseFrame>)>
        response_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!IsConnected()) {
    LOG(WARNING) << "Accept invoked for unconnected share target";
    return false;
  }
  if (!ready_for_accept_) {
    LOG(WARNING) << "out of order API call.";
    return false;
  }
  ready_for_accept_ = false;
  // Wait for remote accept in response frame.
  UpdateTransferMetadata(
      TransferMetadataBuilder()
          .set_usage(session_usage())
          .set_token(token())
          .set_status(TransferMetadata::Status::kAwaitingRemoteAcceptance)
          .build());
  VLOG(1) << "Waiting for response frame from " << share_target().id;
  frames_reader()->ReadFrame(
      {nearby::sharing::service::proto::V1Frame::RESPONSE},
      [callback = std::move(response_callback)](bool is_timeout,
                                                std::optional<V1Frame> frame) {
        if (!frame.has_value()) {
          callback(is_timeout, std::nullopt);
          return;
        }
        callback(is_timeout, frame->connection_response());
      },
      kReadResponseFrameTimeout);
  return true;
}

void OutgoingShareSession::SendPayloads(
    std::function<
        void(bool is_tiumeout,
             std::optional<nearby::sharing::service::proto::V1Frame> frame)>
        frame_read_callback,
    std::function<void()> payload_transder_update_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!IsConnected()) {
    LOG(WARNING) << "SendPayloads invoked for unconnected share target";
    return;
  }
  frames_reader()->ReadFrame(std::move(frame_read_callback),
                             absl::ZeroDuration());

  // Log analytics event of sending attachment start.
  analytics_recorder().NewSendAttachmentsStart(
      session_id(), attachment_container(), analytics_counts_.transfer_position,
      analytics_counts_.concurrent_connections, advanced_protection_enabled_);
  VLOG(1) << "The connection was accepted. Payloads are now being sent.";
  InitializePayloadTracker(std::move(payload_transder_update_callback));
  SendNextPayload();
}

void OutgoingShareSession::SendNextPayload() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  std::optional<Payload> payload = ExtractNextPayload();
  if (payload.has_value()) {
    LOG(INFO) << "Send  payload " << payload->id;
    connections_manager().Send(
        endpoint_id(), std::make_unique<Payload>(*payload), payload_tracker());
  } else {
    LOG(WARNING) << "There is no paylaods to send.";
  }
}

void OutgoingShareSession::SendAttachmentsCompleted(
    const TransferMetadata& metadata) {
  // TODO(b/594337141): Add NEARBY_DCHECK_ON_EXECUTOR(service_thread()) once
  // OnOutgoingTransferUpdate and OnConnectionDisconnected run on
  // service_thread_.
  if (!metadata.is_final_status()) {
    LOG(DFATAL) << "SendAttachmentsCompleted called with non-final status: "
                << static_cast<int>(metadata.status());
  }
  int64_t sent_bytes = attachment_container().GetTotalAttachmentsSize() *
                       metadata.progress() / 100;
  int64_t duration_millis =
      connection_start_time_ == absl::UnixEpoch()
          ? 0
          : absl::ToInt64Milliseconds(clock().Now() - connection_start_time_);

  analytics_recorder().NewSendAttachmentsEnd(
      session_id(), sent_bytes, share_target(),
      ConvertToTransmissionStatus(metadata.status()),
      analytics_counts_.transfer_position,
      analytics_counts_.concurrent_connections, duration_millis,
      ConvertToConnectionLayerStatus(connection_layer_status_), os_type());
}

bool OutgoingShareSession::SendIntroduction(
    std::function<void()> timeout_callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  set_session_usage(ShareSessionUsage::kSharing);
  Frame frame;
  frame.set_version(Frame::V1);
  V1Frame* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::INTRODUCTION);
  IntroductionFrame* introduction_frame = v1_frame->mutable_introduction();
  introduction_frame->set_use_case(IntroductionFrame::NEARBY_SHARE);
  introduction_frame->set_start_transfer(true);
  if (!FillIntroductionFrame(introduction_frame)) {
    return false;
  }
  WriteFrame(frame);
  // Log analytics event of sending introduction.
  analytics_recorder().NewSendIntroduction(
      session_id(), share_target(), analytics_counts_.transfer_position,
      analytics_counts_.concurrent_connections, os_type(),
      IntroductionUseCaseToLoggingUseCase(introduction_frame->use_case()),
      nearby::sharing::cpp::common::GetPowerStatus());
  VLOG(1) << "Successfully wrote the introduction frame";
  ready_for_accept_ = true;
  mutual_acceptance_timeout_ = std::make_unique<ThreadTimer>(
      service_thread(), "outgoing_mutual_acceptance_timeout",
      kReadResponseFrameTimeout, std::move(timeout_callback));
  return true;
}

std::optional<TransferMetadata::Status>
OutgoingShareSession::HandleConnectionResponse(
    bool is_timeout, std::optional<ConnectionResponseFrame> response) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  // Stop accept timer.
  mutual_acceptance_timeout_.reset();

  if (!response.has_value()) {
    LOG(WARNING)
        << "Failed to read a response from the remote device. Disconnecting.";
    return is_timeout ? TransferMetadata::Status::kTimedOut
                      : TransferMetadata::Status::kFailed;
  }

  VLOG(1) << "Successfully read the connection response frame.";

  switch (response->status()) {
    case ConnectionResponseFrame::ACCEPT: {
      UpdateTransferMetadata(
          TransferMetadataBuilder()
              .set_usage(session_usage())
              .set_status(TransferMetadata::Status::kInProgress)
              .build());
      return std::nullopt;
    }
    case ConnectionResponseFrame::REJECT:
      VLOG(1) << "The connection was rejected. The connection has been closed.";
      return TransferMetadata::Status::kRejected;
    case ConnectionResponseFrame::NOT_ENOUGH_SPACE:
      VLOG(1) << "The connection was rejected because the remote device does "
                 "not have enough space for our attachments. The connection "
                 "has been closed.";
      return TransferMetadata::Status::kNotEnoughSpace;
    case ConnectionResponseFrame::UNSUPPORTED_ATTACHMENT_TYPE:
      VLOG(1) << "The connection was rejected because the remote device does "
                 "not support the attachments we were sending. The connection "
                 "has been closed.";
      return TransferMetadata::Status::kUnsupportedAttachmentType;
    case ConnectionResponseFrame::TIMED_OUT:
      VLOG(1) << "The connection was rejected because the remote device timed "
                 "out. The connection has been closed.";
      return TransferMetadata::Status::kTimedOut;
    default:
      VLOG(1) << "The connection failed. The connection has been closed.";
      break;
  }
  return TransferMetadata::Status::kFailed;
}

std::optional<Payload> OutgoingShareSession::ExtractNextPayload() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (!text_payloads_.empty()) {
    Payload payload = text_payloads_.back();
    text_payloads_.pop_back();
    return payload;
  }

  if (!file_payloads_.empty()) {
    Payload payload = file_payloads_.back();
    file_payloads_.pop_back();
    return payload;
  }

  if (!wifi_credentials_payloads_.empty()) {
    Payload payload = wifi_credentials_payloads_.back();
    wifi_credentials_payloads_.pop_back();
    return payload;
  }

  return std::nullopt;
}

void OutgoingShareSession::DelayComplete(
    const TransferMetadata& complete_metadata) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  LOG(INFO)
      << "Delay complete notification until receiver disconnects for target "
      << share_target().id;
  pending_complete_metadata_ = complete_metadata;
  // Change kComplete status to kInProgress and update clients.
  TransferMetadataBuilder builder =
      TransferMetadataBuilder::Clone(complete_metadata);
  builder.set_status(TransferMetadata::Status::kInProgress);
  UpdateTransferMetadata(builder.build());
  disconnection_timeout_ = std::make_unique<ThreadTimer>(
      service_thread(), "disconnection_timeout_alarm",
      kOutgoingDisconnectionDelay, [this]() {
        VLOG(1) << "Disconnection delay timed out for target "
                << share_target().id;
        pending_complete_metadata_.reset();
        Disconnect();
      });
}

bool OutgoingShareSession::UpdateSessionForDedup(
    const ShareTarget& share_target,
    std::optional<NearbyShareDecryptedPublicCertificate> certificate,
    absl::string_view endpoint_id) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  LOG_IF(DFATAL, share_target.id != this->share_target().id)
      << "Share target id cannot be changed during deduplication.";
  set_share_target(share_target);
  if (IsConnected()) {
    LOG(INFO) << __func__ << ": session for share_target.id=" << share_target.id
              << " is connected, not updating.";
    return false;
  }
  set_endpoint_id(endpoint_id);
  if (certificate.has_value()) {
    set_certificate(std::move(certificate.value()));
  } else {
    clear_certificate();
  }
  return true;
}

void OutgoingShareSession::Connect(
    std::vector<uint8_t> endpoint_info,
    DataUsage data_usage, bool disable_wifi_hotspot,
    std::function<void(absl::string_view endpoint_id,
                       NearbyConnection* connection, Status status)>
        callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  // Send process initialized successfully, from now on status updated
  // will be sent out via TransferUpdates.
  UpdateTransferMetadata(TransferMetadataBuilder()
                             .set_usage(session_usage())
                             .set_status(TransferMetadata::Status::kConnecting)
                             .build());
  connection_start_time_ = clock().Now();
  connections_manager().Connect(
      std::move(endpoint_info), endpoint_id(),
      GetBluetoothMacAddressForShareTarget(*this), data_usage,
      GetTransportType(disable_wifi_hotspot), std::move(callback));
}

bool OutgoingShareSession::OnConnectResult(NearbyConnection* connection,
                                           Status status) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  connection_layer_status_ = status;
  if (connection == nullptr) {
    analytics_recorder().NewEstablishConnection(
        session_id(), EstablishConnectionStatus::CONNECTION_STATUS_FAILURE,
        share_target(), analytics_counts_.transfer_position,
        analytics_counts_.concurrent_connections,
        absl::ToInt64Milliseconds(clock().Now() - connection_start_time_),
        os_type());
    LOG(WARNING) << "Failed to initiate connection to share target "
                 << share_target().id;
    if (connection_layer_status_ == Status::kTimeout) {
      set_disconnect_status(TransferMetadata::Status::kTimedOut);
      connection_layer_status_ = Status::kUnknown;
    } else {
      set_disconnect_status(TransferMetadata::Status::kFailed);
    }
    Abort(disconnect_status());
    return false;
  }
  set_disconnect_status(TransferMetadata::Status::kFailed);
  SetConnection(connection);
  is_connecting_ = false;

  // Log analytics event of establishing connection.
  analytics_recorder().NewEstablishConnection(
      session_id(), EstablishConnectionStatus::CONNECTION_STATUS_SUCCESS,
      share_target(), analytics_counts_.transfer_position,
      analytics_counts_.concurrent_connections,
      absl::ToInt64Milliseconds((clock().Now() - connection_start_time_)),
      os_type());
  return true;
}

TransportType OutgoingShareSession::GetTransportType(
    bool disable_wifi_hotspot) const {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  if (attachment_container().GetTotalAttachmentsSize() >
      kAttachmentsSizeThresholdOverHighQualityMedium) {
    if (disable_wifi_hotspot) {
      LOG(INFO) << "Transport type is kHighQuality|kNonDisruptive";
      return TransportType::kHighQualityNonDisruptive;
    }
    LOG(INFO) << "Transport type is kHighQuality";
    return TransportType::kHighQuality;
  }

  if (attachment_container().GetFileAttachments().empty()) {
    LOG(INFO) << "Transport type is kNonDisruptive";
    return TransportType::kNonDisruptive;
  }

  LOG(INFO) << "Transport type is kAny";
  return TransportType::kAny;
}

std::optional<TransferMetadata>
OutgoingShareSession::ProcessPayloadTransferUpdates() {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  std::queue<std::unique_ptr<PayloadTransferUpdate>> updates =
      payload_updates_queue()->ReadAll();
  VLOG(1) << "Received " << updates.size() << " PayloadTransferUpdates.";
  if (updates.empty()) {
    return std::nullopt;
  }

  std::optional<TransferMetadataBuilder> metadata_builder;
  for (; !updates.empty(); updates.pop()) {
    metadata_builder =
        get_payload_tracker()->ProcessPayloadUpdate(std::move(updates.front()));
  }
  return metadata_builder.has_value()
             ? std::make_optional(
                   metadata_builder->set_usage(session_usage()).build())
             : std::nullopt;
}

void OutgoingShareSession::StartPeerBinding(
    std::string binding_id, BindingRequest::Type binding_type,
    absl::Span<const std::string> cert_ids,
    absl::AnyInvocable<void(const BindingResponse&)> callback) {
  NEARBY_DCHECK_ON_EXECUTOR(service_thread());
  Frame frame;
  frame.set_version(Frame::V1);
  V1Frame* v1_frame = frame.mutable_v1();
  v1_frame->set_type(V1Frame::BINDINGS);
  BindingRequest* binding_request =
      v1_frame->mutable_bindings()->mutable_binding_request();
  binding_request->set_binding_id(binding_id);
  binding_request->set_type(binding_type);
  binding_request->mutable_cert_ids()->Add(cert_ids.begin(), cert_ids.end());
  WriteFrame(frame);
  LOG(INFO) << "Waiting for bindings response frame from " << share_target().id;
  UpdateTransferMetadata(
      TransferMetadataBuilder()
          .set_usage(session_usage())
          .set_token(token())
          .set_status(TransferMetadata::Status::kAwaitingRemoteAcceptance)
          .build());
  frames_reader()->ReadFrame(
      {nearby::sharing::service::proto::V1Frame::BINDINGS},
      [callback = std::move(callback)](bool is_timeout,
                                       std::optional<V1Frame> frame) mutable {
        BindingResponse failure_response;
        failure_response.set_status(BindingResponse::FAILURE);
        if (!frame.has_value()) {
          std::move(callback)(failure_response);
          return;
        }
        if (!frame->has_bindings() ||
            !frame->bindings().has_binding_response()) {
          std::move(callback)(failure_response);
          return;
        }
        // Peer binding flow completed successfully.
        std::move(callback)(frame->bindings().binding_response());
      },
      kBindingResponseFrameTimeout);
}

}  // namespace nearby::sharing
