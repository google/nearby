// Copyright 2023 Google LLC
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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_SERVER_SOCKET_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_SERVER_SOCKET_H_

#include <cstddef>
#include <deque>
#include <memory>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/ble_socket.h"

namespace nearby {
namespace windows {

class BleServerSocket : public api::ble::BleServerSocket {
 public:
  // Default maximum number of accepted sockets queued awaiting `Accept()`.
  static constexpr size_t kDefaultMaxPendingSockets = 16;

  // Shared accept queue so asynchronous Weave callbacks can safely enqueue
  // sockets via std::weak_ptr without risking use-after-free on teardown.
  class AcceptQueue {
   public:
    explicit AcceptQueue(
        size_t max_pending_sockets = kDefaultMaxPendingSockets);

    AcceptQueue(const AcceptQueue&) = delete;
    AcceptQueue& operator=(const AcceptQueue&) = delete;

    // Enqueues `socket` for `Accept()`, or closes it if the queue is closed or
    // already at `max_pending_sockets_`.
    void Enqueue(std::unique_ptr<BleSocket> socket) ABSL_LOCKS_EXCLUDED(mutex_);

    // Blocks until a socket is available or the queue is closed. Returns
    // nullptr once closed.
    std::unique_ptr<BleSocket> Accept() ABSL_LOCKS_EXCLUDED(mutex_);

    // Marks the queue closed, wakes blocked `Accept()` callers, and closes all
    // pending sockets. Returns true on the first transition to closed.
    bool Close() ABSL_LOCKS_EXCLUDED(mutex_);

   private:
    const size_t max_pending_sockets_;
    absl::Mutex mutex_;
    absl::CondVar cond_;
    bool closed_ ABSL_GUARDED_BY(mutex_) = false;
    std::deque<std::unique_ptr<BleSocket>> pending_sockets_
        ABSL_GUARDED_BY(mutex_);
  };

  explicit BleServerSocket(
      api::BluetoothAdapter* adapter,
      size_t max_pending_sockets = kDefaultMaxPendingSockets);
  ~BleServerSocket() override;

  BleServerSocket(const BleServerSocket&) = delete;
  BleServerSocket& operator=(const BleServerSocket&) = delete;

  std::unique_ptr<::nearby::api::ble::BleSocket> Accept() override;
  Exception Close() override;

  // Returns the shared accept queue for delivering accepted sockets.
  std::shared_ptr<AcceptQueue> GetAcceptQueue() const { return accept_queue_; }

  void SetCloseNotifier(absl::AnyInvocable<void()> notifier)
      ABSL_LOCKS_EXCLUDED(close_notifier_mutex_);

 private:
  std::shared_ptr<AcceptQueue> accept_queue_;
  absl::Mutex close_notifier_mutex_;
  absl::AnyInvocable<void()> close_notifier_
      ABSL_GUARDED_BY(close_notifier_mutex_);
};

}  // namespace windows
}  // namespace nearby

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_BLE_SERVER_SOCKET_H_
