// Copyright 2026 Google LLC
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

#include "internal/platform/implementation/windows/ble_weave_connection.h"

#include <windows.h>

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/cancellation_flag_listener.h"
#include "internal/platform/implementation/windows/utils.h"
#include "internal/platform/logging.h"
#include "internal/weave/connection.h"
#include "winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h"
#include "winrt/Windows.Devices.Bluetooth.h"
#include "winrt/Windows.Foundation.Collections.h"
#include "winrt/Windows.Foundation.h"
#include "winrt/Windows.Storage.Streams.h"
#include "winrt/base.h"

namespace nearby {
namespace windows {
namespace {

using ::winrt::Windows::Devices::Bluetooth::BluetoothCacheMode;
using ::winrt::Windows::Devices::Bluetooth::BluetoothConnectionStatus;
using ::winrt::Windows::Devices::Bluetooth::BluetoothLEDevice;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattCharacteristic;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattCharacteristicProperties;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattCharacteristicsResult;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattClientCharacteristicConfigurationDescriptorValue;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattCommunicationStatus;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattDeviceService;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattDeviceServicesResult;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattSession;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattValueChangedEventArgs;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattWriteOption;
using ::winrt::Windows::Foundation::AsyncStatus;
using ::winrt::Windows::Foundation::IAsyncOperation;
using ::winrt::Windows::Foundation::IInspectable;
using ::winrt::Windows::Foundation::TimeSpan;
using ::winrt::Windows::Storage::Streams::Buffer;
using ::winrt::Windows::Storage::Streams::DataReader;
using ::winrt::Windows::Storage::Streams::IBuffer;

constexpr int kGattOperationTimeoutSeconds = 5;

template <typename T>
void SafeCloseWinRtHandle(T& handle) {
  if (handle == nullptr) {
    return;
  }
  try {
    handle.Close();
  } catch (const winrt::hresult_error& error) {
    VLOG(1) << "WinRT exception closing GATT handle: " << error.code() << ": "
            << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    VLOG(1) << "Exception closing GATT handle: " << exception.what();
  } catch (...) {
  }
  handle = nullptr;
}

template <typename T>
class ScopedWinRtHandle {
 public:
  ScopedWinRtHandle() = default;
  explicit ScopedWinRtHandle(T handle) : handle_(std::move(handle)) {}
  ~ScopedWinRtHandle() { SafeCloseWinRtHandle(handle_); }

  ScopedWinRtHandle(const ScopedWinRtHandle&) = delete;
  ScopedWinRtHandle& operator=(const ScopedWinRtHandle&) = delete;

  void Reset(T handle = nullptr) {
    SafeCloseWinRtHandle(handle_);
    handle_ = std::move(handle);
  }

  const T& Get() const { return handle_; }

  T Release() {
    T released = std::move(handle_);
    handle_ = nullptr;
    return released;
  }

 private:
  T handle_ = nullptr;
};

// Tracks in-flight callbacks on other threads so Close() can wait for them
// to finish before tearing down `weave::BaseSocket` without deadlocking when
// Close() is invoked re-entrantly from a callback thread.
class InFlightCallbackTracker {
 public:
  class Scope {
   public:
    Scope(absl::Mutex* mutex, InFlightCallbackTracker* tracker)
        : mutex_(mutex), tracker_(tracker) {}
    ~Scope() {
      if (mutex_ == nullptr || tracker_ == nullptr) {
        return;
      }
      absl::MutexLock lock(*mutex_);
      tracker_->ExitLocked();
    }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

   private:
    absl::Mutex* mutex_;
    InFlightCallbackTracker* tracker_;
  };

  void EnterLocked() {
    ++in_flight_callbacks_;
    active_callback_threads_.push_back(::GetCurrentThreadId());
  }

  void ExitLocked() {
    --in_flight_callbacks_;
    DWORD self = ::GetCurrentThreadId();
    auto it = absl::c_find(active_callback_threads_, self);
    if (it != active_callback_threads_.end()) {
      active_callback_threads_.erase(it);
    }
    if (in_flight_callbacks_ == 0) {
      callbacks_drained_cond_.SignalAll();
    }
  }

  void WaitUntilDrainedLocked(absl::Mutex* mutex) {
    DWORD self = ::GetCurrentThreadId();
    while (in_flight_callbacks_ > 0 &&
           !absl::c_linear_search(active_callback_threads_, self)) {
      callbacks_drained_cond_.Wait(mutex);
    }
  }

 private:
  int in_flight_callbacks_ = 0;
  std::vector<DWORD> active_callback_threads_;
  absl::CondVar callbacks_drained_cond_;
};

std::string ReadBufferToString(const IBuffer& buffer) {
  if (buffer == nullptr) {
    return "";
  }
  uint32_t length = buffer.Length();
  if (length == 0) {
    return "";
  }
  std::string data(length, '\0');
  DataReader reader = DataReader::FromBuffer(buffer);
  for (uint32_t i = 0; i < length; ++i) {
    data[i] = static_cast<char>(reader.ReadByte());
  }
  return data;
}

Buffer CreateBufferFromString(absl::string_view data) {
  if (data.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::length_error("GATT buffer exceeds uint32_t max size");
  }
  const uint32_t size = static_cast<uint32_t>(data.size());
  Buffer buffer(size);
  if (buffer.Capacity() < size) {
    throw std::length_error("Allocated GATT buffer smaller than requested");
  }
  if (!data.empty()) {
    std::memcpy(buffer.data(), data.data(), size);
  }
  buffer.Length(size);
  return buffer;
}

// Waits for a WinRT IAsyncOperation with timeout and optional CancellationFlag.
template <typename T>
std::optional<T> WaitForAsyncOperation(IAsyncOperation<T> op,
                                       CancellationFlag* cancellation_flag,
                                       int timeout_seconds) {
  if (op == nullptr) {
    return std::nullopt;
  }

  std::optional<CancellationFlagListener> cancel_listener;
  if (cancellation_flag != nullptr) {
    cancel_listener.emplace(cancellation_flag, [op]() {
      try {
        op.Cancel();
      } catch (...) {
      }
    });
    if (cancellation_flag->Cancelled()) {
      op.Cancel();
      return std::nullopt;
    }
  }

  AsyncStatus status =
      op.wait_for(TimeSpan(std::chrono::seconds(timeout_seconds)));
  if (status == AsyncStatus::Completed) {
    return op.GetResults();
  }
  if (status == AsyncStatus::Started) {
    op.Cancel();
  }
  return std::nullopt;
}

}  // namespace

int ClampWeavePacketSize(int payload_size) {
  return std::clamp(payload_size, kWeaveMinPacketSize, kWeaveMaxPacketSize);
}

// ============================================================================
// WinRtWeaveClientConnection
// ============================================================================

class WinRtWeaveClientConnection::State
    : public std::enable_shared_from_this<State> {
 public:
  void Configure(int max_packet_size, GattWriteOption write_option,
                 BluetoothLEDevice ble_device, GattDeviceService gatt_service,
                 GattSession gatt_session, GattCharacteristic tx_characteristic,
                 GattCharacteristic rx_characteristic)
      ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::MutexLock lock(mutex_);
    max_packet_size_ = max_packet_size;
    write_option_ = write_option;
    ble_device_ = std::move(ble_device);
    gatt_service_ = std::move(gatt_service);
    gatt_session_ = std::move(gatt_session);
    tx_characteristic_ = std::move(tx_characteristic);
    rx_characteristic_ = std::move(rx_characteristic);
  }

  void AttachHandlers(GattCharacteristic const& rx_char,
                      BluetoothLEDevice const& ble_device)
      ABSL_LOCKS_EXCLUDED(mutex_) {
    std::weak_ptr<State> weak_self = weak_from_this();
    auto value_revoker = std::make_unique<
        SafeAutoRevoker<GattCharacteristic::ValueChanged_revoker>>(
        rx_char.ValueChanged(
            winrt::auto_revoke,
            [weak_self](GattCharacteristic const&,
                        GattValueChangedEventArgs const& args) {
              if (std::shared_ptr<State> locked = weak_self.lock()) {
                locked->OnValueChanged(args);
              }
            }));

    auto status_revoker = std::make_unique<
        SafeAutoRevoker<BluetoothLEDevice::ConnectionStatusChanged_revoker>>(
        ble_device.ConnectionStatusChanged(
            winrt::auto_revoke,
            [weak_self](BluetoothLEDevice const& sender, IInspectable const&) {
              if (std::shared_ptr<State> locked = weak_self.lock()) {
                locked->OnConnectionStatusChanged(sender);
              }
            }));

    {
      absl::MutexLock lock(mutex_);
      if (!closed_) {
        value_changed_revoker_ = std::move(value_revoker);
        connection_status_revoker_ = std::move(status_revoker);
      }
    }
    // If `closed_` was already set, `value_revoker` and `status_revoker`
    // revoke cleanly on scope exit outside `mutex_`.
  }

  void Initialize(weave::ConnectionCallback callback)
      ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::MutexLock lock(mutex_);
    if (closed_) {
      return;
    }
    // Do not invoke BaseSocket callbacks synchronously here: Initialize() runs
    // inside weave::BaseSocket's constructor before weave::ClientSocket is
    // constructed. RX delivery is enabled once Transmit() starts the handshake.
    callback_ =
        std::make_shared<weave::ConnectionCallback>(std::move(callback));
  }

  int GetMaxPacketSize() const ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::MutexLock lock(mutex_);
    return max_packet_size_;
  }

  void Transmit(std::string packet) ABSL_LOCKS_EXCLUDED(mutex_) {
    GattCharacteristic tx_char = nullptr;
    GattWriteOption write_option = GattWriteOption::WriteWithResponse;
    absl::Status precheck_error = absl::OkStatus();
    std::shared_ptr<weave::ConnectionCallback> failed_cb;
    {
      absl::MutexLock lock(mutex_);
      if (closed_ || early_disconnect_ || tx_characteristic_ == nullptr) {
        precheck_error = absl::AbortedError("GATT client closed");
        failed_cb = callback_;
        if (failed_cb != nullptr) {
          callback_tracker_.EnterLocked();
        }
      } else if (packet.size() > static_cast<size_t>(max_packet_size_)) {
        precheck_error = absl::InvalidArgumentError(
            "Weave packet exceeds negotiated GATT max packet size");
        failed_cb = callback_;
        if (failed_cb != nullptr) {
          callback_tracker_.EnterLocked();
        }
      } else {
        rx_enabled_ = true;
        tx_char = tx_characteristic_;
        write_option = write_option_;
      }
    }
    if (tx_char == nullptr) {
      if (failed_cb != nullptr) {
        InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
        if (failed_cb->on_transmit_cb) {
          failed_cb->on_transmit_cb(precheck_error);
        }
      }
      return;
    }

    try {
      Buffer buffer = CreateBufferFromString(packet);
      IAsyncOperation<GattCommunicationStatus> write_op =
          tx_char.WriteValueAsync(buffer, write_option);
      bool already_closed = false;
      {
        absl::MutexLock lock(mutex_);
        if (closed_) {
          already_closed = true;
        } else {
          active_write_op_ = write_op;
        }
      }
      if (already_closed) {
        write_op.Cancel();
        return;
      }

      std::weak_ptr<State> weak_self = weak_from_this();
      write_op.Completed(
          [weak_self](IAsyncOperation<GattCommunicationStatus> const& op,
                      AsyncStatus async_status) {
            if (std::shared_ptr<State> locked = weak_self.lock()) {
              locked->OnWriteCompleted(op, async_status);
            }
          });
      return;
    } catch (const winrt::hresult_error& error) {
      LOG(ERROR) << __func__ << ": WinRT exception writing Weave packet: "
                 << error.code() << ": " << winrt::to_string(error.message());
    } catch (const std::exception& exception) {
      LOG(ERROR) << __func__
                 << ": Exception writing Weave packet: " << exception.what();
    } catch (...) {
      LOG(ERROR) << __func__ << ": Unknown exception writing Weave packet.";
    }

    std::shared_ptr<weave::ConnectionCallback> cb;
    {
      absl::MutexLock lock(mutex_);
      if (!closed_ && callback_ != nullptr) {
        cb = callback_;
        callback_tracker_.EnterLocked();
      }
    }
    if (cb != nullptr) {
      InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
      if (cb->on_transmit_cb) {
        cb->on_transmit_cb(absl::InternalError("Failed to start GATT write"));
      }
    }
  }

  void Close() ABSL_LOCKS_EXCLUDED(mutex_) {
    IAsyncOperation<GattCommunicationStatus> write_op = nullptr;
    std::unique_ptr<SafeAutoRevoker<GattCharacteristic::ValueChanged_revoker>>
        value_revoker;
    std::unique_ptr<
        SafeAutoRevoker<BluetoothLEDevice::ConnectionStatusChanged_revoker>>
        status_revoker;
    GattSession session = nullptr;
    GattDeviceService service = nullptr;
    BluetoothLEDevice device = nullptr;
    std::shared_ptr<weave::ConnectionCallback> old_callback;

    {
      absl::MutexLock lock(mutex_);
      if (!closed_) {
        closed_ = true;
        old_callback = std::move(callback_);
        write_op = std::move(active_write_op_);
        active_write_op_ = nullptr;
        value_revoker = std::move(value_changed_revoker_);
        status_revoker = std::move(connection_status_revoker_);
        tx_characteristic_ = nullptr;
        rx_characteristic_ = nullptr;
        session = std::move(gatt_session_);
        gatt_session_ = nullptr;
        service = std::move(gatt_service_);
        gatt_service_ = nullptr;
        device = std::move(ble_device_);
        ble_device_ = nullptr;
      }
    }

    // Revoke WinRT subscriptions and close handles outside lock.
    value_revoker.reset();
    status_revoker.reset();

    if (write_op != nullptr) {
      try {
        write_op.Cancel();
      } catch (const winrt::hresult_error& error) {
        VLOG(1) << "WinRT exception canceling GATT write: " << error.code()
                << ": " << winrt::to_string(error.message());
      } catch (const std::exception& exception) {
        VLOG(1) << "Exception canceling GATT write: " << exception.what();
      } catch (...) {
      }
    }

    SafeCloseWinRtHandle(session);
    SafeCloseWinRtHandle(service);
    SafeCloseWinRtHandle(device);

    // Wait for any in-flight callbacks on other threads to finish before
    // returning so `weave::BaseSocket` can be destroyed safely.
    {
      absl::MutexLock lock(mutex_);
      callback_tracker_.WaitUntilDrainedLocked(&mutex_);
    }
  }

 private:
  void OnValueChanged(GattValueChangedEventArgs const& args)
      ABSL_LOCKS_EXCLUDED(rx_dispatch_mutex_, mutex_) {
    try {
      std::string packet = ReadBufferToString(args.CharacteristicValue());
      // Serialize RX deliveries so weave::ClientSocket receives packets in
      // order without concurrent access to its state or packetizer.
      absl::MutexLock rx_lock(rx_dispatch_mutex_);
      std::shared_ptr<weave::ConnectionCallback> cb;
      {
        absl::MutexLock cb_lock(mutex_);
        if (closed_ || !rx_enabled_ || callback_ == nullptr) {
          return;
        }
        cb = callback_;
        callback_tracker_.EnterLocked();
      }
      InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
      if (cb->on_remote_transmit_cb) {
        cb->on_remote_transmit_cb(std::move(packet));
      }
    } catch (const winrt::hresult_error& error) {
      LOG(ERROR) << "WinRT exception in Weave ValueChanged: " << error.code()
                 << ": " << winrt::to_string(error.message());
    } catch (const std::exception& exception) {
      LOG(ERROR) << "Exception in Weave ValueChanged: " << exception.what();
    } catch (...) {
      LOG(ERROR) << "Unknown exception in Weave ValueChanged.";
    }
  }

  void OnConnectionStatusChanged(BluetoothLEDevice const& sender)
      ABSL_LOCKS_EXCLUDED(rx_dispatch_mutex_, mutex_) {
    try {
      if (sender.ConnectionStatus() !=
          BluetoothConnectionStatus::Disconnected) {
        return;
      }
      absl::MutexLock rx_lock(rx_dispatch_mutex_);
      std::shared_ptr<weave::ConnectionCallback> cb;
      {
        absl::MutexLock cb_lock(mutex_);
        if (closed_) {
          return;
        }
        if (!rx_enabled_ || callback_ == nullptr) {
          early_disconnect_ = true;
          return;
        }
        cb = callback_;
        callback_tracker_.EnterLocked();
      }
      InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
      if (cb->on_disconnected_cb) {
        cb->on_disconnected_cb();
      }
    } catch (const winrt::hresult_error& error) {
      LOG(ERROR) << "WinRT exception in Weave ConnectionStatusChanged: "
                 << error.code() << ": " << winrt::to_string(error.message());
    } catch (const std::exception& exception) {
      LOG(ERROR) << "Exception in Weave ConnectionStatusChanged: "
                 << exception.what();
    } catch (...) {
      LOG(ERROR) << "Unknown exception in Weave ConnectionStatusChanged.";
    }
  }

  void OnWriteCompleted(IAsyncOperation<GattCommunicationStatus> const& op,
                        AsyncStatus async_status) ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::Status transmit_status = absl::InternalError("GATT write failed");
    try {
      if (async_status == AsyncStatus::Completed &&
          op.GetResults() == GattCommunicationStatus::Success) {
        transmit_status = absl::OkStatus();
      } else if (async_status == AsyncStatus::Canceled) {
        transmit_status = absl::CancelledError("GATT write canceled");
      }
    } catch (const winrt::hresult_error& error) {
      transmit_status = absl::InternalError(absl::StrCat(
          "WinRT GATT write error: ", winrt::to_string(error.message())));
    } catch (const std::exception& exception) {
      transmit_status = absl::InternalError(exception.what());
    } catch (...) {
      transmit_status = absl::InternalError("Unknown WinRT GATT write error");
    }

    std::shared_ptr<weave::ConnectionCallback> cb;
    {
      absl::MutexLock lock(mutex_);
      if (active_write_op_ == op) {
        active_write_op_ = nullptr;
      }
      if (closed_ || callback_ == nullptr) {
        return;
      }
      cb = callback_;
      callback_tracker_.EnterLocked();
    }
    InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
    if (cb->on_transmit_cb) {
      cb->on_transmit_cb(transmit_status);
    }
  }

  // Lock order: `rx_dispatch_mutex_` -> `mutex_`. `Close()` acquires only
  // `mutex_` so re-entrant `Close()` from an RX callback cannot deadlock.
  absl::Mutex rx_dispatch_mutex_;
  mutable absl::Mutex mutex_;
  bool closed_ ABSL_GUARDED_BY(mutex_) = false;
  bool rx_enabled_ ABSL_GUARDED_BY(mutex_) = false;
  InFlightCallbackTracker callback_tracker_ ABSL_GUARDED_BY(mutex_);

  std::shared_ptr<weave::ConnectionCallback> callback_ ABSL_GUARDED_BY(mutex_);
  bool early_disconnect_ ABSL_GUARDED_BY(mutex_) = false;

  int max_packet_size_ ABSL_GUARDED_BY(mutex_) = kWeaveMinPacketSize;
  GattWriteOption write_option_ ABSL_GUARDED_BY(mutex_) =
      GattWriteOption::WriteWithResponse;

  BluetoothLEDevice ble_device_ ABSL_GUARDED_BY(mutex_) = nullptr;
  GattDeviceService gatt_service_ ABSL_GUARDED_BY(mutex_) = nullptr;
  GattSession gatt_session_ ABSL_GUARDED_BY(mutex_) = nullptr;
  GattCharacteristic tx_characteristic_ ABSL_GUARDED_BY(mutex_) = nullptr;
  GattCharacteristic rx_characteristic_ ABSL_GUARDED_BY(mutex_) = nullptr;
  IAsyncOperation<GattCommunicationStatus> active_write_op_
      ABSL_GUARDED_BY(mutex_) = nullptr;

  std::unique_ptr<SafeAutoRevoker<GattCharacteristic::ValueChanged_revoker>>
      value_changed_revoker_ ABSL_GUARDED_BY(mutex_);
  std::unique_ptr<
      SafeAutoRevoker<BluetoothLEDevice::ConnectionStatusChanged_revoker>>
      connection_status_revoker_ ABSL_GUARDED_BY(mutex_);
};

WinRtWeaveClientConnection::WinRtWeaveClientConnection(
    std::shared_ptr<State> state)
    : state_(std::move(state)) {}

WinRtWeaveClientConnection::~WinRtWeaveClientConnection() { Close(); }

absl_nullable std::unique_ptr<WinRtWeaveClientConnection>
WinRtWeaveClientConnection::Open(
    uint64_t bluetooth_address,
    CancellationFlag* absl_nullable cancellation_flag) {
  auto state = std::make_shared<State>();
  ScopedWinRtHandle<BluetoothLEDevice> ble_device;
  ScopedWinRtHandle<GattDeviceService> weave_service;
  ScopedWinRtHandle<GattSession> gatt_session;
  try {
    std::optional<BluetoothLEDevice> device_opt = WaitForAsyncOperation(
        BluetoothLEDevice::FromBluetoothAddressAsync(bluetooth_address),
        cancellation_flag, kGattOperationTimeoutSeconds);
    if (!device_opt.has_value() || *device_opt == nullptr) {
      LOG(WARNING) << __func__
                   << ": Failed to open BluetoothLEDevice for BLE Weave.";
      return nullptr;
    }
    ble_device.Reset(std::move(*device_opt));

    std::optional<GattDeviceServicesResult> services_opt =
        WaitForAsyncOperation(
            ble_device.Get().GetGattServicesForUuidAsync(
                nearby_uuid_to_winrt_guid(kWeaveServiceUuid),
                BluetoothCacheMode::Uncached),
            cancellation_flag, kGattOperationTimeoutSeconds);
    if (!services_opt.has_value() ||
        services_opt->Status() != GattCommunicationStatus::Success) {
      LOG(WARNING) << __func__
                   << ": Failed to discover GATT services for BLE Weave.";
      return nullptr;
    }

    GattCharacteristic tx_char = nullptr;
    GattCharacteristic rx_char = nullptr;
    for (GattDeviceService service : services_opt->Services()) {
      ScopedWinRtHandle<GattDeviceService> scoped_service(std::move(service));
      if (weave_service.Get() != nullptr) {
        continue;
      }
      std::optional<GattCharacteristicsResult> chars_opt =
          WaitForAsyncOperation(scoped_service.Get().GetCharacteristicsAsync(
                                    BluetoothCacheMode::Uncached),
                                cancellation_flag,
                                kGattOperationTimeoutSeconds);
      if (!chars_opt.has_value() ||
          chars_opt->Status() != GattCommunicationStatus::Success) {
        continue;
      }
      GattCharacteristic candidate_tx = nullptr;
      GattCharacteristic candidate_rx = nullptr;
      for (const GattCharacteristic& characteristic :
           chars_opt->Characteristics()) {
        if (is_nearby_uuid_equal_to_winrt_guid(
                kWeaveClientToServerCharacteristicUuid,
                characteristic.Uuid())) {
          candidate_tx = characteristic;
        } else if (is_nearby_uuid_equal_to_winrt_guid(
                       kWeaveServerToClientCharacteristicUuid,
                       characteristic.Uuid())) {
          candidate_rx = characteristic;
        }
      }
      if (candidate_tx != nullptr && candidate_rx != nullptr) {
        weave_service.Reset(scoped_service.Release());
        tx_char = candidate_tx;
        rx_char = candidate_rx;
      }
    }

    if (weave_service.Get() == nullptr || tx_char == nullptr ||
        rx_char == nullptr) {
      LOG(WARNING) << __func__
                   << ": Remote peripheral does not expose Weave TX/RX GATT "
                      "characteristics.";
      return nullptr;
    }

    // Query GattSession AFTER GATT service discovery so ATT MTU exchange has
    // completed and MaxPduSize reflects the negotiated MTU.
    int max_packet_size = kWeaveMinPacketSize;
    try {
      std::optional<GattSession> session_opt = WaitForAsyncOperation(
          GattSession::FromDeviceIdAsync(ble_device.Get().BluetoothDeviceId()),
          cancellation_flag, kGattOperationTimeoutSeconds);
      if (session_opt.has_value() && *session_opt != nullptr) {
        gatt_session.Reset(std::move(*session_opt));
        uint16_t max_pdu = gatt_session.Get().MaxPduSize();
        if (max_pdu > kWeaveAttHeaderSize) {
          max_packet_size = ClampWeavePacketSize(
              static_cast<int>(max_pdu) - kWeaveAttHeaderSize);
        }
      }
    } catch (const winrt::hresult_error& error) {
      LOG(WARNING) << __func__
                   << ": Failed to query GattSession MaxPduSize, using default "
                      "MTU: "
                   << error.code() << ": " << winrt::to_string(error.message());
    } catch (const std::exception& exception) {
      LOG(WARNING) << __func__
                   << ": Exception querying GattSession MaxPduSize: "
                   << exception.what();
    } catch (...) {
      LOG(WARNING) << __func__
                   << ": Unknown exception querying GattSession MaxPduSize.";
    }

    GattCharacteristicProperties tx_props = tx_char.CharacteristicProperties();
    GattWriteOption write_option =
        (tx_props & GattCharacteristicProperties::Write) !=
                GattCharacteristicProperties::None
            ? GattWriteOption::WriteWithResponse
            : GattWriteOption::WriteWithoutResponse;

    BluetoothLEDevice raw_device = ble_device.Release();
    GattDeviceService raw_service = weave_service.Release();
    GattSession raw_session = gatt_session.Release();
    state->Configure(max_packet_size, write_option, raw_device, raw_service,
                     raw_session, tx_char, rx_char);

    // Register ValueChanged BEFORE enabling indications so no initial packet
    // is missed.
    state->AttachHandlers(rx_char, raw_device);

    // Subscribe to RX characteristic indications (fallback to notifications).
    GattCharacteristicProperties rx_props = rx_char.CharacteristicProperties();
    bool subscribed = false;
    if ((rx_props & GattCharacteristicProperties::Indicate) !=
        GattCharacteristicProperties::None) {
      std::optional<GattCommunicationStatus> cccd_opt = WaitForAsyncOperation(
          rx_char.WriteClientCharacteristicConfigurationDescriptorAsync(
              GattClientCharacteristicConfigurationDescriptorValue::Indicate),
          cancellation_flag, kGattOperationTimeoutSeconds);
      subscribed = cccd_opt.has_value() &&
                   *cccd_opt == GattCommunicationStatus::Success;
    }
    if (!subscribed && (rx_props & GattCharacteristicProperties::Notify) !=
                           GattCharacteristicProperties::None) {
      std::optional<GattCommunicationStatus> cccd_opt = WaitForAsyncOperation(
          rx_char.WriteClientCharacteristicConfigurationDescriptorAsync(
              GattClientCharacteristicConfigurationDescriptorValue::Notify),
          cancellation_flag, kGattOperationTimeoutSeconds);
      subscribed = cccd_opt.has_value() &&
                   *cccd_opt == GattCommunicationStatus::Success;
    }
    if (!subscribed) {
      LOG(WARNING) << __func__
                   << ": Failed to subscribe to Weave RX characteristic.";
      state->Close();
      return nullptr;
    }

    LOG(INFO) << __func__
              << ": Opened BLE Weave client GATT connection with "
                 "max_packet_size="
              << max_packet_size;
    return absl::WrapUnique(new WinRtWeaveClientConnection(std::move(state)));
  } catch (const winrt::hresult_error& error) {
    LOG(ERROR) << __func__ << ": WinRT exception opening BLE Weave client: "
               << error.code() << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    LOG(ERROR) << __func__
               << ": Exception opening BLE Weave client: " << exception.what();
  } catch (...) {
    LOG(ERROR) << __func__ << ": Unknown exception opening BLE Weave client.";
  }

  state->Close();
  return nullptr;
}

void WinRtWeaveClientConnection::Initialize(
    weave::ConnectionCallback callback) {
  state_->Initialize(std::move(callback));
}

int WinRtWeaveClientConnection::GetMaxPacketSize() const {
  return state_->GetMaxPacketSize();
}

void WinRtWeaveClientConnection::Transmit(std::string packet) {
  state_->Transmit(std::move(packet));
}

void WinRtWeaveClientConnection::Close() { state_->Close(); }

}  // namespace windows
}  // namespace nearby
