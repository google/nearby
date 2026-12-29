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

#include "internal/platform/implementation/windows/ble_server_socket.h"

#include <cstddef>
#include <deque>
#include <memory>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/exception.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/bluetooth_adapter.h"
#include "internal/platform/implementation/windows/ble_socket.h"
#include "internal/platform/logging.h"

namespace nearby::windows {

BleServerSocket::AcceptQueue::AcceptQueue(size_t max_pending_sockets)
    : max_pending_sockets_(max_pending_sockets) {}

void BleServerSocket::AcceptQueue::Enqueue(std::unique_ptr<BleSocket> socket) {
  if (socket == nullptr) {
    return;
  }
  bool dropped = false;
  {
    absl::MutexLock lock(mutex_);
    if (closed_ || pending_sockets_.size() >= max_pending_sockets_) {
      dropped = true;
    } else {
      pending_sockets_.push_back(std::move(socket));
      cond_.Signal();
    }
  }
  if (dropped) {
    socket->Close();
  }
}

std::unique_ptr<BleSocket> BleServerSocket::AcceptQueue::Accept() {
  absl::MutexLock lock(mutex_);
  VLOG(1) << __func__ << ": Accept is called.";

  while (!closed_ && pending_sockets_.empty()) {
    cond_.Wait(&mutex_);
  }
  if (closed_) {
    return nullptr;
  }

  std::unique_ptr<BleSocket> ble_socket = std::move(pending_sockets_.front());
  pending_sockets_.pop_front();

  LOG(INFO) << __func__ << ": Accepted a remote BLE Weave connection.";
  return ble_socket;
}

bool BleServerSocket::AcceptQueue::Close() {
  std::deque<std::unique_ptr<BleSocket>> remaining_sockets;
  bool became_closed = false;
  {
    absl::MutexLock lock(mutex_);
    VLOG(1) << __func__ << ": Close is called.";
    if (!closed_) {
      closed_ = true;
      remaining_sockets.swap(pending_sockets_);
      cond_.SignalAll();
      became_closed = true;
    }
  }

  for (auto& socket : remaining_sockets) {
    if (socket != nullptr) {
      socket->Close();
    }
  }
  return became_closed;
}

BleServerSocket::BleServerSocket(api::BluetoothAdapter* adapter,
                                 size_t max_pending_sockets)
    : accept_queue_(std::make_shared<AcceptQueue>(max_pending_sockets)) {
  DCHECK_NE(adapter, nullptr);
}

BleServerSocket::~BleServerSocket() { Close(); }

std::unique_ptr<api::ble::BleSocket> BleServerSocket::Accept() {
  return accept_queue_->Accept();
}

Exception BleServerSocket::Close() {
  if (accept_queue_->Close()) {
    absl::AnyInvocable<void()> notifier;
    {
      absl::MutexLock lock(close_notifier_mutex_);
      notifier = std::move(close_notifier_);
    }
    if (notifier != nullptr) {
      notifier();
    }
  }
  return {Exception::kSuccess};
}

void BleServerSocket::SetCloseNotifier(absl::AnyInvocable<void()> notifier) {
  absl::MutexLock lock(close_notifier_mutex_);
  close_notifier_ = std::move(notifier);
}

}  // namespace nearby::windows
