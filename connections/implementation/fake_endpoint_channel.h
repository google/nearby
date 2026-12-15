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

#ifndef NEARBY_CONNECTIONS_IMPLEMENTATION_FAKE_ENDPOINT_CHANNEL_H_
#define NEARBY_CONNECTIONS_IMPLEMENTATION_FAKE_ENDPOINT_CHANNEL_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "connections/implementation/endpoint_channel.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/system_clock.h"

namespace nearby::connections {

// An endpoint channel implementation used for testing. The read and write
// output can be set.
class FakeEndpointChannel : public EndpointChannel {
 public:
  using Medium = ::location::nearby::proto::connections::Medium;

  FakeEndpointChannel(Medium medium, const std::string& service_id)
      : medium_(medium), service_id_(service_id) {}

  ~FakeEndpointChannel() override = default;

  // EndpointChannel:
  ExceptionOr<ByteArray> Read() override {
    read_timestamp_ = SystemClock::ElapsedRealtime();
    return read_output_;
  }
  ExceptionOr<ByteArray> ReadWithTimeout(absl::Duration timeout) override {
    if (on_read_with_timeout_cb_) {
      on_read_with_timeout_cb_(timeout);
    }
    if (read_output_.exception() == Exception::kTimeout) {
      Close();
      return ExceptionOr<ByteArray>(Exception::kTimeout);
    }
    return Read();
  }
  Exception Write(absl::string_view data)
      ABSL_LOCKS_EXCLUDED(write_mutex_) override {
    write_timestamp_ = SystemClock::ElapsedRealtime();
    {
      absl::MutexLock lock(write_mutex_);
      written_frames_.push_back(std::string(data));
    }
    return write_output_;
  }
  Exception WriteWithTimeout(absl::string_view data, absl::Duration timeout)
      ABSL_LOCKS_EXCLUDED(write_mutex_) override {
    if (on_write_with_timeout_cb_) {
      on_write_with_timeout_cb_(timeout);
    }
    if (write_output_.value == Exception::kTimeout) {
      Close();
      return {Exception::kTimeout};
    }
    return Write(data);
  }
  void Close() override {
    is_closed_ = true;
    if (on_close_cb_) {
      on_close_cb_();
    }
  }
  void Close(location::nearby::proto::connections::DisconnectionReason reason)
      override {
    disconnection_reason_ = reason;
    Close();
  }
  void Close(location::nearby::proto::connections::DisconnectionReason reason,
             nearby::analytics::SafeDisconnectionResult result) override {
    Close(reason);
  }
  bool IsClosed() const override { return is_closed_; }
  location::nearby::proto::connections::ConnectionTechnology GetTechnology()
      const override {
    return location::nearby::proto::connections::ConnectionTechnology::
        CONNECTION_TECHNOLOGY_BLE_GATT;
  }
  location::nearby::proto::connections::ConnectionBand GetBand()
      const override {
    return location::nearby::proto::connections::ConnectionBand::
        CONNECTION_BAND_CELLULAR_BAND_2G;
  }
  int GetFrequency() const override { return 0; }
  int GetTryCount() const override { return 0; }
  std::string GetType() const override { return "fake-channel-type"; }
  std::string GetServiceId() const override { return service_id_; }
  std::string GetName() const override { return "fake-channel-" + service_id_; }
  Medium GetMedium() const override { return medium_; }
  int GetMaxTransmitPacketSize() const override { return 512; }
  void EnableEncryption(std::shared_ptr<EncryptionContext> context) override {
    is_encrypted_ = (context != nullptr);
  }
  void DisableEncryption() override { is_encrypted_ = false; }
  bool IsEncrypted() override { return is_encrypted_; }
  ExceptionOr<ByteArray> TryDecrypt(const ByteArray& data) override {
    return Exception::kFailed;
  }
  bool IsPaused() const override { return is_paused_; }
  void Pause() override {
    if (is_closed_) {
      return;
    }
    is_paused_ = true;
  }
  void Resume() override { is_paused_ = false; }
  absl::Time GetLastReadTimestamp() const override { return read_timestamp_; }
  absl::Time GetLastWriteTimestamp() const override { return write_timestamp_; }
  uint32_t GetNextKeepAliveSeqNo() const override {
    return next_keep_alive_seq_no_++;
  }
  void SetAnalyticsRecorder(analytics::AnalyticsRecorder* analytics_recorder,
                            const std::string& endpoint_id) override {}
  void SetLocalEndpointId(const std::string& local_endpoint_id) override {
    local_endpoint_id_ = local_endpoint_id;
  }
  std::string GetLocalEndpointId() const override { return local_endpoint_id_; }

  void set_read_output(ExceptionOr<ByteArray> output) { read_output_ = output; }
  void set_write_output(Exception output) { write_output_ = output; }
  void set_on_close_callback(absl::AnyInvocable<void()> callback) {
    on_close_cb_ = std::move(callback);
  }
  void set_on_read_with_timeout_callback(
      absl::AnyInvocable<void(absl::Duration)> callback) {
    on_read_with_timeout_cb_ = std::move(callback);
  }
  void set_on_write_with_timeout_callback(
      absl::AnyInvocable<void(absl::Duration)> callback) {
    on_write_with_timeout_cb_ = std::move(callback);
  }
  std::vector<std::string> GetWrittenFrames() const
      ABSL_LOCKS_EXCLUDED(write_mutex_) {
    absl::MutexLock lock(write_mutex_);
    return written_frames_;
  }
  bool is_closed() const { return is_closed_; }
  location::nearby::proto::connections::DisconnectionReason
  disconnection_reason() const {
    return disconnection_reason_;
  }

 private:
  ExceptionOr<ByteArray> read_output_;
  Exception write_output_{Exception::kSuccess};
  mutable absl::Mutex write_mutex_;
  std::vector<std::string> written_frames_ ABSL_GUARDED_BY(write_mutex_);
  Medium medium_;
  std::string service_id_;
  absl::Time read_timestamp_ = absl::InfinitePast();
  absl::Time write_timestamp_ = absl::InfinitePast();
  bool is_closed_ = false;
  bool is_paused_ = false;
  bool is_encrypted_ = false;
  location::nearby::proto::connections::DisconnectionReason
      disconnection_reason_;
  std::string local_endpoint_id_;
  mutable uint32_t next_keep_alive_seq_no_ = 0;
  absl::AnyInvocable<void()> on_close_cb_;
  absl::AnyInvocable<void(absl::Duration)> on_read_with_timeout_cb_;
  absl::AnyInvocable<void(absl::Duration)> on_write_with_timeout_cb_;
};

}  // namespace nearby::connections

#endif  // NEARBY_CONNECTIONS_IMPLEMENTATION_FAKE_ENDPOINT_CHANNEL_H_
