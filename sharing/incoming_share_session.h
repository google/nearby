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

#ifndef THIRD_PARTY_NEARBY_SHARING_INCOMING_SHARE_SESSION_H_
#define THIRD_PARTY_NEARBY_SHARING_INCOMING_SHARE_SESSION_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "location/nearby/sharing/lib/sync/sync_manager.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "internal/base/file_path.h"
#include "internal/platform/clock.h"
#include "internal/platform/implementation/device_info.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_timer.h"
#include "proto/sharing_enums.pb.h"
#include "sharing/analytics/analytics_recorder.h"
#include "sharing/nearby_connection.h"
#include "sharing/nearby_connections_manager.h"
#include "sharing/nearby_connections_types.h"
#include "sharing/paired_key_verification_runner.h"
#include "sharing/proto/wire_format.pb.h"
#include "sharing/share_session.h"
#include "sharing/share_target.h"
#include "sharing/transfer_metadata.h"

namespace nearby::sharing {

// Class that represents a single incoming share session.
// This class is thread-compatible.
class IncomingShareSession : public ShareSession {
 public:
  IncomingShareSession(
      Clock* clock, SingleThreadExecutor& service_thread,
      NearbyConnectionsManager* connections_manager,
      analytics::AnalyticsRecorder& analytics_recorder, std::string endpoint_id,
      const ShareTarget& share_target,
      std::function<void(const IncomingShareSession&, const TransferMetadata&)>
          transfer_update_callback);
  IncomingShareSession(IncomingShareSession&&);
  ~IncomingShareSession() override;

  bool IsIncoming() const override { return true; }

  // Processes the paired key verification result and, on success, starts an
  // expiration timer (`kReadFramesTimeout`) waiting for the introduction frame.
  // `introduction_timeout_callback` is invoked on the service thread if no
  // introduction arrives before the timer expires.
  // Returns true if verification was successful.
  bool ProcessKeyVerificationResult(
      PairedKeyVerificationRunner::PairedKeyVerificationResult result,
      location::nearby::proto::sharing::OSType share_target_os_type,
      absl::AnyInvocable<void()> introduction_timeout_callback);

  // Cancels the pending introduction expiration timer, if any.
  void CancelIntroductionTimeout();

  // `destination_directory` is the root destination directory for all files
  // received in this session.
  // Returns nullopt on success.
  // On failure, returns the status that should be used to terminate the
  // connection.
  std::optional<TransferMetadata::Status> ProcessIntroduction(
      const nearby::sharing::service::proto::IntroductionFrame&
          introduction_frame,
      FilePath destination_directory,
      const SyncManager& sync_manager,
      const nearby::api::DeviceInfo& device_info);

  // Returns true if the transfer can begin and AcceptTransfer should be called
  // immediately.
  // Returns false if user needs to accept the transfer.
  bool ReadyForTransfer(
      std::function<void()> accept_timeout_callback,
      std::function<
          void(bool is_timeout,
               std::optional<nearby::sharing::service::proto::V1Frame> frame)>
          frame_read_callback);

  // Accept the transfer and begin listening for payload transfer updates.
  // Returns false if session is not in a state to accept the transfer.
  bool AcceptTransfer(
      absl::AnyInvocable<void()> payload_transfer_updates_callback);

  // Returns the file paths of all file payloads.
  std::vector<FilePath> GetPayloadFilePaths() const;

  // Upgrade bandwidth if it is needed.
  // Returns true if bandwidth upgrade was requested.
  bool TryUpgradeBandwidth();

  // Send TransferMetadataUpdate with the final |status|.
  // Map |status| to corresponding ConnectionResponseFrame::Status and send
  // response to remote device.
  void SendFailureResponse(TransferMetadata::Status status);

  // Process payload transfer updates.
  // If queued PayloadTransferUpdates results in a change in the transfer
  // metadata, the latest TransferMetadata is returned. Otherwise, nullopt is
  // returned.
  std::optional<TransferMetadata> ProcessPayloadTransferUpdates();

  // Pushes a payload transfer update to the queue.  For testing only.
  void PushPayloadTransferUpdateForTest(
      std::unique_ptr<PayloadTransferUpdate> update);

  // Called when an incoming connection is established.
  void OnConnected(NearbyConnection* connection);

 protected:
  void InvokeTransferUpdateCallback(const TransferMetadata& metadata) override;
  void OnConnectionDisconnected() override;

 private:
  enum class SessionPhase {
    kUninitialized,
    kTransfer,
    kSync,
  };

  // Update file attachment path with payload path for `payload_id`.
  void UpdateFilePayloadPath(int64_t payload_id);

  // Copy payload contents from the NearbyConnection to the Attachment.
  bool UpdatePayloadContents();

  // Once transfer has completed, make payload content available in the
  // corresponding Attachment.
  // Returns true if all payloads were successfully finalized.
  bool FinalizePayloads();

  std::function<void(const IncomingShareSession&, const TransferMetadata&)>
      transfer_update_callback_;

  bool bandwidth_upgrade_requested_ = false;
  bool ready_for_accept_ = false;
  // This timer is used to disconnect the sharing connection if no introduction
  // frame is received within the timeout after paired key verification.
  std::unique_ptr<ThreadTimer> introduction_timeout_;
  // This alarm is used to disconnect the sharing connection if both sides do
  // not press accept within the timeout.
  std::unique_ptr<ThreadTimer> mutual_acceptance_timeout_;

  SessionPhase session_phase_ = SessionPhase::kUninitialized;
  // Maps payload_id to the index of the FileAttachment in AttachmentContainer.
  absl::flat_hash_map<int64_t, int> payload_to_file_index_map_;
  std::optional<int64_t> last_payload_id_;
};

}  // namespace nearby::sharing

#endif  // THIRD_PARTY_NEARBY_SHARING_INCOMING_SHARE_SESSION_H_
