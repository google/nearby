// Copyright 2020 Google LLC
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

#ifndef CORE_INTERNAL_ENDPOINT_CHANNEL_H_
#define CORE_INTERNAL_ENDPOINT_CHANNEL_H_

#include <cstdint>
#include <memory>
#include <string>

#include "securegcm/d2d_connection_context_v1.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "connections/implementation/analytics/analytics_recorder.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/exception.h"

namespace nearby::connections {

class EndpointChannel {
 public:
  virtual ~EndpointChannel() = default;

  using EncryptionContext = ::securegcm::D2DConnectionContextV1;

  virtual ExceptionOr<ByteArray>
  Read() = 0;  // throws Exception::IO, Exception::INTERRUPTED

  // Reads a message from the channel, closing the channel and returning
  // `Exception::kTimeout` if the read does not complete within `timeout`.
  virtual ExceptionOr<ByteArray> ReadWithTimeout(absl::Duration timeout) = 0;

  virtual Exception Write(absl::string_view data) = 0;  // throws Exception::IO

  // Writes a message to the channel, closing the channel and returning
  // `Exception::kTimeout` if the write does not complete within `timeout`.
  virtual Exception WriteWithTimeout(absl::string_view data,
                                     absl::Duration timeout) = 0;

  // Closes this EndpointChannel, without tracking the closure in analytics.
  virtual void Close() = 0;

  // Closes this EndpointChannel and records the closure with the given reason.
  virtual void Close(
      location::nearby::proto::connections::DisconnectionReason reason) = 0;

  // Closes this EndpointChannel and records the closure with the given reason
  // and safe disconnection result.
  virtual void Close(
      location::nearby::proto::connections::DisconnectionReason reason,
      nearby::analytics::SafeDisconnectionResult result) = 0;

  // True if the EndpointChannel is currently closed.
  virtual bool IsClosed() const = 0;

  // Returns a one-word type descriptor for the concrete EndpointChannel
  // implementation that can be used in log messages; eg: BLUETOOTH, BLE, WIFI.
  virtual std::string GetType() const = 0;

  // Returns the service that uses this EndpointChannel.
  virtual std::string GetServiceId() const = 0;

  // Returns the name of the EndpointChannel.
  virtual std::string GetName() const = 0;

  // Returns the analytics enum representing the medium of this EndpointChannel.
  virtual location::nearby::proto::connections::Medium GetMedium() const = 0;

  // Returns the used BLE or WiFi technology of this EndpointChannel.
  virtual location::nearby::proto::connections::ConnectionTechnology
  GetTechnology() const = 0;

  // Returns the used wifi band of this EndpointChannel.
  virtual location::nearby::proto::connections::ConnectionBand GetBand()
      const = 0;

  // Returns the used wifi frequency of this EndpointChannel.
  virtual int GetFrequency() const = 0;

  // Returns the try counts of this EndpointChannel.
  virtual int GetTryCount() const = 0;

  // Returns the maximum supported transmit packet size(MTU) for the underlying
  // transport.
  virtual int GetMaxTransmitPacketSize() const = 0;

  // Enables encryption on the EndpointChannel.
  virtual void EnableEncryption(std::shared_ptr<EncryptionContext> context) = 0;

  // Disables encryption on the EndpointChannel.
  virtual void DisableEncryption() = 0;

  // Returns true if EndpointChannel is encrypted.
  virtual bool IsEncrypted() = 0;

  // Decrypts `data` if encryption is enabled.
  // Returns `kExecution` exception if encryption is enabled but decryption
  // failed. Returns `kFailed` exception if encryption is not enabled.
  virtual ExceptionOr<ByteArray> TryDecrypt(const ByteArray& data) = 0;

  // True if the EndpointChannel is currently pausing all writes.
  virtual bool IsPaused() const = 0;

  // Pauses all writes on this EndpointChannel until resume() is called.
  virtual void Pause() = 0;

  // Resumes any writes on this EndpointChannel that were suspended when pause()
  // was called.
  virtual void Resume() = 0;

  // Returns the timestamp of the last read from this endpoint, or -1 if no
  // reads have occurred.
  virtual absl::Time GetLastReadTimestamp() const = 0;

  // Returns the timestamp of the last write to this endpoint, or -1 if no
  // writes have occurred.
  virtual absl::Time GetLastWriteTimestamp() const = 0;

  // Returns the next sequence number to be used for a KeepAlive frame.
  virtual uint32_t GetNextKeepAliveSeqNo() const = 0;

  // Sets the AnalyticsRecorder instance for analytics.
  virtual void SetAnalyticsRecorder(
      analytics::AnalyticsRecorder* analytics_recorder,
      const std::string& endpoint_id) = 0;

  // Enables the multiplex socket on the EndpointChannel.
  virtual bool EnableMultiplexSocket() { return false; }

  virtual void SetLocalEndpointId(const std::string& local_endpoint_id) = 0;
  virtual std::string GetLocalEndpointId() const = 0;
};

inline bool operator==(const EndpointChannel& lhs, const EndpointChannel& rhs) {
  return (lhs.GetType() == rhs.GetType()) && (lhs.GetName() == rhs.GetName()) &&
         (lhs.GetMedium() == rhs.GetMedium());
}

inline bool operator!=(const EndpointChannel& lhs, const EndpointChannel& rhs) {
  return !(lhs == rhs);
}

}  // namespace nearby::connections

#endif  // CORE_INTERNAL_ENDPOINT_CHANNEL_H_
