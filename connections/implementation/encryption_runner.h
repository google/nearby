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

#ifndef CORE_INTERNAL_ENCRYPTION_RUNNER_H_
#define CORE_INTERNAL_ENCRYPTION_RUNNER_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "securegcm/ukey2_handshake.h"
#include "absl/functional/any_invocable.h"
#include "connections/implementation/endpoint_channel.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/single_thread_executor.h"

namespace nearby {
namespace connections {

// Encrypts a connection over UKEY2.
//
// NOTE: Stalled EndpointChannels will be disconnected after kTimeout.
// This is to prevent unverified endpoints from maintaining an
// indefinite connection to us.
class EncryptionRunner {
 public:
  EncryptionRunner() = default;
  EncryptionRunner(const EncryptionRunner&) = delete;
  EncryptionRunner& operator=(const EncryptionRunner&) = delete;
  virtual ~EncryptionRunner();

  struct ResultListener {
    void CallSuccessCallback(const std::string& endpoint_id,
                             std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                             const std::string& auth_token,
                             const ByteArray& raw_auth_token);
    void CallFailureCallback(const std::string& endpoint_id);
    void Reset();

    // Encryption has succeeded. Invoked on the runner's executor thread.
    absl::AnyInvocable<void(const std::string& endpoint_id,
                            std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                            const std::string& auth_token,
                            const ByteArray& raw_auth_token) &&>
        on_success_cb;

    // Encryption has failed. Invoked on the runner's executor thread.
    absl::AnyInvocable<void(const std::string& endpoint_id)> on_failure_cb;
  };

  // Starts an asynchronous UKEY2 handshake on the runner's executor and invokes
  // either `result_listener.on_success_cb` or `result_listener.on_failure_cb`
  // at most once on the runner thread. Neither callback is invoked if
  // `endpoint_channel` is null or already closed, or if `Shutdown()` has
  // already been called.
  virtual void Start(int64_t client_id, const std::string& endpoint_id,
                     std::shared_ptr<EndpointChannel> endpoint_channel,
                     ResultListener result_listener) = 0;

  void Shutdown();

 protected:
  SingleThreadExecutor& alarm_executor() { return alarm_executor_; }
  SingleThreadExecutor& executor() { return executor_; }

 private:
  std::atomic<bool> is_stopped_{false};
  // `executor_` must be shut down (and destroyed) before `alarm_executor_`
  // because its runnables schedule `ThreadTimer`s on `alarm_executor_`.
  SingleThreadExecutor alarm_executor_;
  SingleThreadExecutor executor_;
};

// Runs the UKEY2 responder (server) handshake for an incoming connection.
class ServerEncryptionRunner final : public EncryptionRunner {
 public:
  void Start(int64_t client_id, const std::string& endpoint_id,
             std::shared_ptr<EndpointChannel> endpoint_channel,
             ResultListener result_listener) override;
};

// Runs the UKEY2 initiator (client) handshake for an outgoing connection.
class ClientEncryptionRunner final : public EncryptionRunner {
 public:
  void Start(int64_t client_id, const std::string& endpoint_id,
             std::shared_ptr<EndpointChannel> endpoint_channel,
             ResultListener result_listener) override;
};

}  // namespace connections
}  // namespace nearby

#endif  // CORE_INTERNAL_ENCRYPTION_RUNNER_H_
