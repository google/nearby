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
#include "absl/hash/hash.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "internal/platform/cancellation_flag.h"
#include "internal/platform/cancellation_flag_listener.h"
#include "internal/platform/implementation/ble.h"
#include "internal/platform/implementation/windows/ble_socket.h"
#include "internal/platform/implementation/windows/bluetooth_adapter.h"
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
using ::winrt::Windows::Devices::Bluetooth::BluetoothError;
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
    GattClientNotificationResult;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattCommunicationStatus;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattDeviceService;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattDeviceServicesResult;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattLocalCharacteristic;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattLocalCharacteristicParameters;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattLocalCharacteristicResult;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattProtectionLevel;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattServiceProvider;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattServiceProviderAdvertisementStatus;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattServiceProviderAdvertisingParameters;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattServiceProviderResult;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattSession;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattSubscribedClient;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattValueChangedEventArgs;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattWriteOption;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattWriteRequest;
using ::winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::
    GattWriteRequestedEventArgs;
using ::winrt::Windows::Foundation::AsyncStatus;
using ::winrt::Windows::Foundation::Deferral;
using ::winrt::Windows::Foundation::IAsyncOperation;
using ::winrt::Windows::Foundation::IInspectable;
using ::winrt::Windows::Foundation::TimeSpan;
using ::winrt::Windows::Storage::Streams::Buffer;
using ::winrt::Windows::Storage::Streams::DataReader;
using ::winrt::Windows::Storage::Streams::IBuffer;

constexpr int kGattOperationTimeoutSeconds = 5;
constexpr absl::Duration kServiceProviderStartTimeout = absl::Milliseconds(500);
constexpr absl::Duration kServiceProviderPollInterval = absl::Milliseconds(50);
constexpr size_t kMaxConcurrentWeaveSessions = 16;

// Completes a WinRT Deferral on scope exit without letting exceptions escape.
class ScopedDeferral {
 public:
  explicit ScopedDeferral(Deferral deferral)
      : deferral_(std::move(deferral)) {}
  ~ScopedDeferral() {
    if (deferral_ == nullptr) {
      return;
    }
    try {
      deferral_.Complete();
    } catch (const winrt::hresult_error& error) {
      LOG(ERROR) << "WinRT exception completing deferral: " << error.code()
                 << ": " << winrt::to_string(error.message());
    } catch (const std::exception& exception) {
      LOG(ERROR) << "Exception completing deferral: " << exception.what();
    } catch (...) {
      LOG(ERROR) << "Unknown exception completing deferral.";
    }
  }

  ScopedDeferral(const ScopedDeferral&) = delete;
  ScopedDeferral& operator=(const ScopedDeferral&) = delete;

 private:
  Deferral deferral_;
};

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

api::ble::BlePeripheral::UniqueId ResolveRemotePeripheralId(
    const winrt::hstring& winrt_device_id, absl::string_view device_id_str) {
  try {
    auto device_opt = WaitForAsyncOperation(
        BluetoothLEDevice::FromIdAsync(winrt_device_id),
        /*cancellation_flag=*/nullptr, /*timeout_seconds=*/2);
    if (device_opt.has_value() && *device_opt != nullptr) {
      uint64_t address = device_opt->BluetoothAddress();
      device_opt->Close();
      if (address != 0) {
        return address;
      }
    }
  } catch (const winrt::hresult_error& error) {
    VLOG(1) << "WinRT error resolving remote peripheral address: "
            << error.code() << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    VLOG(1) << "Exception resolving remote peripheral address: "
            << exception.what();
  } catch (...) {
    VLOG(1) << "Unknown exception resolving remote peripheral address.";
  }

  uint64_t hashed = static_cast<uint64_t>(absl::HashOf(device_id_str));
  return hashed == 0 ? 1 : hashed;
}

void WaitForServiceProviderStarted(const GattServiceProvider& provider) {
  absl::Duration waited = absl::ZeroDuration();
  while (provider.AdvertisementStatus() !=
             GattServiceProviderAdvertisementStatus::Started &&
         provider.AdvertisementStatus() !=
             GattServiceProviderAdvertisementStatus::
                 StartedWithoutAllAdvertisementData) {
    if (waited >= kServiceProviderStartTimeout) {
      LOG(WARNING) << "Timed out waiting for Weave GattServiceProvider to "
                      "enter Started state.";
      return;
    }
    absl::SleepFor(kServiceProviderPollInterval);
    waited += kServiceProviderPollInterval;
  }
}

void SafeStopProviderAdvertising(const GattServiceProvider& provider) {
  if (provider == nullptr) {
    return;
  }
  try {
    provider.StopAdvertising();
  } catch (const winrt::hresult_error& error) {
    LOG(WARNING) << "WinRT exception stopping Weave provider: " << error.code()
                 << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    LOG(WARNING) << "Exception stopping Weave provider: " << exception.what();
  } catch (...) {
    LOG(WARNING) << "Unknown exception stopping Weave provider.";
  }
}

}  // namespace

int ClampWeavePacketSize(int payload_size) {
  return std::clamp(payload_size, kWeaveMinPacketSize, kWeaveMaxPacketSize);
}

std::optional<WeaveGattCharacteristics> CreateWeaveCharacteristicsOnProvider(
    const GattServiceProvider& provider) {
  if (provider == nullptr) {
    return std::nullopt;
  }
  try {
    GattLocalCharacteristicParameters tx_params;
    tx_params.CharacteristicProperties(
        GattCharacteristicProperties::Write |
        GattCharacteristicProperties::WriteWithoutResponse);
    tx_params.WriteProtectionLevel(GattProtectionLevel::Plain);
    GattLocalCharacteristicResult tx_result =
        provider.Service()
            .CreateCharacteristicAsync(
                nearby_uuid_to_winrt_guid(
                    kWeaveClientToServerCharacteristicUuid),
                tx_params)
            .get();
    if (tx_result.Error() != BluetoothError::Success) {
      LOG(ERROR) << __func__
                 << ": Failed to create Weave TX characteristic. Error="
                 << static_cast<int>(tx_result.Error());
      return std::nullopt;
    }

    GattLocalCharacteristicParameters rx_params;
    rx_params.CharacteristicProperties(GattCharacteristicProperties::Indicate);
    rx_params.ReadProtectionLevel(GattProtectionLevel::Plain);
    rx_params.WriteProtectionLevel(GattProtectionLevel::Plain);
    GattLocalCharacteristicResult rx_result =
        provider.Service()
            .CreateCharacteristicAsync(
                nearby_uuid_to_winrt_guid(
                    kWeaveServerToClientCharacteristicUuid),
                rx_params)
            .get();
    if (rx_result.Error() != BluetoothError::Success) {
      LOG(ERROR) << __func__
                 << ": Failed to create Weave RX characteristic. Error="
                 << static_cast<int>(rx_result.Error());
      return std::nullopt;
    }

    return WeaveGattCharacteristics{
        .tx = tx_result.Characteristic(),
        .rx = rx_result.Characteristic(),
    };
  } catch (const winrt::hresult_error& error) {
    LOG(ERROR) << __func__
               << ": WinRT exception creating Weave characteristics: "
               << error.code() << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    LOG(ERROR) << __func__ << ": Exception creating Weave characteristics: "
               << exception.what();
  } catch (...) {
    LOG(ERROR) << __func__
               << ": Unknown exception creating Weave characteristics.";
  }
  return std::nullopt;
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

// ============================================================================
// BleWeaveServer & WinRtWeaveServerConnection
// ============================================================================

class BleWeaveServer::ServerConnectionState
    : public std::enable_shared_from_this<ServerConnectionState> {
 public:
  ServerConnectionState(std::weak_ptr<BleWeaveServer> server,
                        std::string device_id,
                        GattLocalCharacteristic rx_char,
                        GattSubscribedClient client, int max_pkt_size)
      : server_(std::move(server)),
        device_id_(std::move(device_id)),
        max_packet_size_(max_pkt_size),
        rx_characteristic_(std::move(rx_char)),
        subscribed_client_(std::move(client)) {}

  void Initialize(weave::ConnectionCallback callback)
      ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::MutexLock lock(mutex_);
    if (closed_) {
      return;
    }
    callback_ =
        std::make_shared<weave::ConnectionCallback>(std::move(callback));
  }

  int GetMaxPacketSize() const { return max_packet_size_; }

  void Transmit(std::string packet) ABSL_LOCKS_EXCLUDED(mutex_) {
    GattLocalCharacteristic rx_char = nullptr;
    GattSubscribedClient client = nullptr;
    absl::Status precheck_error = absl::OkStatus();
    std::shared_ptr<weave::ConnectionCallback> failed_cb;
    {
      absl::MutexLock lock(mutex_);
      if (closed_ || rx_characteristic_ == nullptr ||
          subscribed_client_ == nullptr) {
        precheck_error = absl::AbortedError("GATT server connection closed");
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
        rx_char = rx_characteristic_;
        client = subscribed_client_;
      }
    }

    if (rx_char == nullptr || client == nullptr) {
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
      IAsyncOperation<GattClientNotificationResult> notify_op =
          rx_char.NotifyValueAsync(buffer, client);
      bool already_closed = false;
      {
        absl::MutexLock lock(mutex_);
        if (closed_) {
          already_closed = true;
        } else {
          active_notify_op_ = notify_op;
        }
      }
      if (already_closed) {
        notify_op.Cancel();
        return;
      }

      std::weak_ptr<ServerConnectionState> weak_self = weak_from_this();
      notify_op.Completed(
          [weak_self](IAsyncOperation<GattClientNotificationResult> const& op,
                      AsyncStatus async_status) {
            if (std::shared_ptr<ServerConnectionState> locked =
                    weak_self.lock()) {
              locked->OnNotifyCompleted(op, async_status);
            }
          });
      return;
    } catch (const winrt::hresult_error& error) {
      LOG(ERROR) << __func__ << ": WinRT exception sending Weave indication: "
                 << error.code() << ": " << winrt::to_string(error.message());
    } catch (const std::exception& exception) {
      LOG(ERROR) << __func__
                 << ": Exception sending Weave indication: "
                 << exception.what();
    } catch (...) {
      LOG(ERROR) << __func__
                 << ": Unknown exception sending Weave indication.";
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
        cb->on_transmit_cb(
            absl::InternalError("Failed to start GATT indication"));
      }
    }
  }

  void OnRemotePacketReceived(std::string packet)
      ABSL_LOCKS_EXCLUDED(rx_dispatch_mutex_, mutex_) {
    // Serialize RX deliveries so weave::ServerSocket receives packets in order
    // without concurrent access to its state or packetizer.
    absl::MutexLock rx_lock(rx_dispatch_mutex_);
    std::shared_ptr<weave::ConnectionCallback> cb;
    {
      absl::MutexLock lock(mutex_);
      if (closed_ || callback_ == nullptr) {
        return;
      }
      cb = callback_;
      callback_tracker_.EnterLocked();
    }
    InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
    if (cb->on_remote_transmit_cb) {
      cb->on_remote_transmit_cb(std::move(packet));
    }
  }

  void OnRemoteDisconnected()
      ABSL_LOCKS_EXCLUDED(rx_dispatch_mutex_, mutex_) {
    absl::MutexLock rx_lock(rx_dispatch_mutex_);
    std::shared_ptr<weave::ConnectionCallback> cb;
    {
      absl::MutexLock lock(mutex_);
      if (closed_ || callback_ == nullptr) {
        return;
      }
      cb = callback_;
      callback_tracker_.EnterLocked();
    }
    InFlightCallbackTracker::Scope scope(&mutex_, &callback_tracker_);
    if (cb->on_disconnected_cb) {
      cb->on_disconnected_cb();
    }
  }

  void Close(bool notify_server) ABSL_LOCKS_EXCLUDED(mutex_) {
    IAsyncOperation<GattClientNotificationResult> notify_op = nullptr;
    std::shared_ptr<weave::ConnectionCallback> old_callback;
    bool became_closed = false;
    {
      absl::MutexLock lock(mutex_);
      if (!closed_) {
        closed_ = true;
        became_closed = true;
        old_callback = std::move(callback_);
        notify_op = std::move(active_notify_op_);
        active_notify_op_ = nullptr;
        rx_characteristic_ = nullptr;
        subscribed_client_ = nullptr;
      }
    }

    if (notify_op != nullptr) {
      try {
        notify_op.Cancel();
      } catch (const winrt::hresult_error& error) {
        VLOG(1) << "WinRT exception canceling GATT notification: "
                << error.code() << ": " << winrt::to_string(error.message());
      } catch (const std::exception& exception) {
        VLOG(1) << "Exception canceling GATT notification: "
                << exception.what();
      } catch (...) {
      }
    }

    if (became_closed && notify_server) {
      if (std::shared_ptr<BleWeaveServer> locked_server = server_.lock()) {
        locked_server->OnSessionClosed(device_id_, this);
      }
    }

    {
      absl::MutexLock lock(mutex_);
      callback_tracker_.WaitUntilDrainedLocked(&mutex_);
    }
  }

 private:
  void OnNotifyCompleted(
      IAsyncOperation<GattClientNotificationResult> const& op,
      AsyncStatus async_status) ABSL_LOCKS_EXCLUDED(mutex_) {
    absl::Status transmit_status =
        absl::InternalError("GATT indication failed");
    try {
      if (async_status == AsyncStatus::Completed &&
          op.GetResults().Status() == GattCommunicationStatus::Success) {
        transmit_status = absl::OkStatus();
      } else if (async_status == AsyncStatus::Canceled) {
        transmit_status = absl::CancelledError("GATT indication canceled");
      }
    } catch (const winrt::hresult_error& error) {
      transmit_status = absl::InternalError(absl::StrCat(
          "WinRT GATT indication error: ", winrt::to_string(error.message())));
    } catch (const std::exception& exception) {
      transmit_status = absl::InternalError(exception.what());
    } catch (...) {
      transmit_status =
          absl::InternalError("Unknown WinRT GATT indication error");
    }

    std::shared_ptr<weave::ConnectionCallback> cb;
    {
      absl::MutexLock lock(mutex_);
      if (active_notify_op_ == op) {
        active_notify_op_ = nullptr;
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

  std::weak_ptr<BleWeaveServer> server_;
  const std::string device_id_;
  const int max_packet_size_;

  // Lock order: `rx_dispatch_mutex_` -> `mutex_`. `Close()` acquires only
  // `mutex_` so re-entrant `Close()` from an RX callback cannot deadlock.
  absl::Mutex rx_dispatch_mutex_;
  absl::Mutex mutex_;
  bool closed_ ABSL_GUARDED_BY(mutex_) = false;
  InFlightCallbackTracker callback_tracker_ ABSL_GUARDED_BY(mutex_);

  std::shared_ptr<weave::ConnectionCallback> callback_ ABSL_GUARDED_BY(mutex_);
  GattLocalCharacteristic rx_characteristic_ ABSL_GUARDED_BY(mutex_) = nullptr;
  GattSubscribedClient subscribed_client_ ABSL_GUARDED_BY(mutex_) = nullptr;
  IAsyncOperation<GattClientNotificationResult> active_notify_op_
      ABSL_GUARDED_BY(mutex_) = nullptr;
};

class BleWeaveServer::WinRtWeaveServerConnection : public weave::Connection {
 public:
  explicit WinRtWeaveServerConnection(
      std::shared_ptr<ServerConnectionState> state)
      : state_(std::move(state)) {}

  ~WinRtWeaveServerConnection() override { Close(); }

  void Initialize(weave::ConnectionCallback callback) override {
    state_->Initialize(std::move(callback));
  }

  int GetMaxPacketSize() const override { return state_->GetMaxPacketSize(); }

  void Transmit(std::string packet) override {
    state_->Transmit(std::move(packet));
  }

  void Close() override { state_->Close(/*notify_server=*/true); }

 private:
  std::shared_ptr<ServerConnectionState> state_;
};

std::shared_ptr<BleWeaveServer> BleWeaveServer::Create(
    BluetoothAdapter* absl_nullable adapter, std::string service_id,
    SocketAcceptedCallback on_socket_accepted) {
  return std::shared_ptr<BleWeaveServer>(new BleWeaveServer(
      adapter, std::move(service_id), std::move(on_socket_accepted)));
}

BleWeaveServer::BleWeaveServer(BluetoothAdapter* absl_nullable adapter,
                               std::string service_id,
                               SocketAcceptedCallback on_socket_accepted)
    : adapter_(adapter),
      service_id_(std::move(service_id)),
      on_socket_accepted_(std::make_shared<SocketAcceptedCallback>(
          std::move(on_socket_accepted))) {}

BleWeaveServer::~BleWeaveServer() { Stop(); }

bool BleWeaveServer::IsActive() const {
  absl::MutexLock lock(mutex_);
  return active_;
}

bool BleWeaveServer::StartStandalone() {
  {
    absl::MutexLock lock(mutex_);
    if (!active_) {
      return false;
    }
    if (using_external_characteristics_ || standalone_provider_ != nullptr) {
      return true;
    }
  }

  if (adapter_ == nullptr || !adapter_->IsEnabled() ||
      !adapter_->IsLowEnergySupported() ||
      !adapter_->IsPeripheralRoleSupported()) {
    LOG(WARNING) << __func__
                 << ": BLE peripheral role is unavailable for Weave server.";
    return false;
  }

  // Create provider and TX/RX characteristics outside `mutex_` so blocking
  // WinRT calls never stall concurrent lifecycle or GATT callbacks.
  GattServiceProvider provider = nullptr;
  GattLocalCharacteristic tx_char = nullptr;
  GattLocalCharacteristic rx_char = nullptr;
  try {
    GattServiceProviderResult provider_result =
        GattServiceProvider::CreateAsync(
            nearby_uuid_to_winrt_guid(kWeaveServiceUuid))
            .get();
    if (provider_result.Error() != BluetoothError::Success) {
      LOG(ERROR) << __func__
                 << ": Failed to create Weave GattServiceProvider. Error="
                 << static_cast<int>(provider_result.Error());
      return false;
    }
    provider = provider_result.ServiceProvider();
  } catch (const winrt::hresult_error& error) {
    LOG(ERROR) << __func__ << ": WinRT exception creating Weave server: "
               << error.code() << ": " << winrt::to_string(error.message());
    return false;
  } catch (const std::exception& exception) {
    LOG(ERROR) << __func__
               << ": Exception creating Weave server: " << exception.what();
    return false;
  } catch (...) {
    LOG(ERROR) << __func__ << ": Unknown exception creating Weave server.";
    return false;
  }

  std::optional<WeaveGattCharacteristics> weave_chars =
      CreateWeaveCharacteristicsOnProvider(provider);
  if (!weave_chars.has_value()) {
    return false;
  }
  tx_char = std::move(weave_chars->tx);
  rx_char = std::move(weave_chars->rx);

  // Re-acquire `mutex_` to verify state and attach characteristic handlers
  // before advertising starts so no initial write is missed.
  DetachedRevokers detached;
  bool already_hosted = false;
  bool attach_failed = false;
  {
    absl::MutexLock lock(mutex_);
    if (!active_) {
      return false;
    }
    if (using_external_characteristics_ || standalone_provider_ != nullptr) {
      already_hosted = true;
    } else {
      try {
        AttachCharacteristicsLocked(tx_char, rx_char);
        standalone_provider_ = provider;
      } catch (const winrt::hresult_error& error) {
        LOG(ERROR) << __func__
                   << ": WinRT exception attaching Weave handlers: "
                   << error.code() << ": " << winrt::to_string(error.message());
        detached = DetachCharacteristicsLocked();
        attach_failed = true;
      } catch (const std::exception& exception) {
        LOG(ERROR) << __func__
                   << ": Exception attaching Weave handlers: "
                   << exception.what();
        detached = DetachCharacteristicsLocked();
        attach_failed = true;
      } catch (...) {
        LOG(ERROR) << __func__
                   << ": Unknown exception attaching Weave handlers.";
        detached = DetachCharacteristicsLocked();
        attach_failed = true;
      }
    }
  }
  if (already_hosted) {
    return true;
  }
  if (attach_failed) {
    return false;
  }

  // Start advertising and wait outside `mutex_`.
  bool advertise_ok = false;
  try {
    GattServiceProviderAdvertisingParameters adv_params;
    adv_params.IsConnectable(true);
    adv_params.IsDiscoverable(false);
    provider.StartAdvertising(adv_params);
    WaitForServiceProviderStarted(provider);
    advertise_ok = true;
  } catch (const winrt::hresult_error& error) {
    LOG(ERROR) << __func__ << ": WinRT exception advertising Weave server: "
               << error.code() << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    LOG(ERROR) << __func__
               << ": Exception advertising Weave server: " << exception.what();
  } catch (...) {
    LOG(ERROR) << __func__ << ": Unknown exception advertising Weave server.";
  }

  if (!advertise_ok) {
    DetachedRevokers rollback_detached;
    {
      absl::MutexLock lock(mutex_);
      if (standalone_provider_ == provider) {
        standalone_provider_ = nullptr;
        rollback_detached = DetachCharacteristicsLocked();
      }
    }
    return false;
  }

  bool still_owned = false;
  {
    absl::MutexLock lock(mutex_);
    still_owned = active_ && !using_external_characteristics_ &&
                  standalone_provider_ == provider;
  }
  if (!still_owned) {
    SafeStopProviderAdvertising(provider);
    return IsActive();
  }

  LOG(INFO) << __func__ << ": Started standalone BLE Weave GATT service.";
  return true;
}

void BleWeaveServer::SuspendStandalone() {
  GattServiceProvider provider = nullptr;
  DetachedRevokers detached;
  {
    absl::MutexLock lock(mutex_);
    if (standalone_provider_ == nullptr) {
      return;
    }
    detached = DetachCharacteristicsLocked();
    provider = std::move(standalone_provider_);
    standalone_provider_ = nullptr;
  }

  detached.tx_write_revoker.reset();
  detached.rx_subscribed_revoker.reset();
  SafeStopProviderAdvertising(provider);
}

void BleWeaveServer::ResumeStandaloneIfActive() {
  if (!IsActive()) {
    return;
  }
  StartStandalone();
}

bool BleWeaveServer::AttachExternalCharacteristics(
    GattLocalCharacteristic tx_characteristic,
    GattLocalCharacteristic rx_characteristic) {
  // Keep both previous and partial-attach rollback revokers outside `mutex_`
  // so no WinRT event revocation ever runs while `mutex_` is held.
  DetachedRevokers detached;
  DetachedRevokers rollback;
  bool attached = false;
  {
    absl::MutexLock lock(mutex_);
    if (!active_) {
      return false;
    }
    detached = DetachCharacteristicsLocked();
    try {
      AttachCharacteristicsLocked(std::move(tx_characteristic),
                                  std::move(rx_characteristic));
      using_external_characteristics_ = true;
      attached = true;
    } catch (const winrt::hresult_error& error) {
      LOG(ERROR) << __func__
                 << ": WinRT exception attaching external Weave "
                    "characteristics: "
                 << error.code() << ": " << winrt::to_string(error.message());
      rollback = DetachCharacteristicsLocked();
      using_external_characteristics_ = false;
    } catch (const std::exception& exception) {
      LOG(ERROR) << __func__
                 << ": Exception attaching external Weave characteristics: "
                 << exception.what();
      rollback = DetachCharacteristicsLocked();
      using_external_characteristics_ = false;
    } catch (...) {
      LOG(ERROR) << __func__
                 << ": Unknown exception attaching external Weave "
                    "characteristics.";
      rollback = DetachCharacteristicsLocked();
      using_external_characteristics_ = false;
    }
  }
  return attached;
}

void BleWeaveServer::DetachExternalCharacteristics() {
  DetachedRevokers detached;
  {
    absl::MutexLock lock(mutex_);
    if (!using_external_characteristics_) {
      return;
    }
    detached = DetachCharacteristicsLocked();
    using_external_characteristics_ = false;
  }
}

void BleWeaveServer::Stop() {
  GattServiceProvider provider = nullptr;
  DetachedRevokers detached;
  std::vector<std::unique_ptr<BleSocket>> pending_sockets;
  std::vector<std::shared_ptr<ServerConnectionState>> active_states;
  std::shared_ptr<SocketAcceptedCallback> old_callback;
  {
    absl::MutexLock lock(mutex_);
    if (!active_) {
      return;
    }
    active_ = false;
    handoff_shutdown_ = true;
    using_external_characteristics_ = false;
    old_callback = std::move(on_socket_accepted_);
    detached = DetachCharacteristicsLocked();
    provider = std::move(standalone_provider_);
    standalone_provider_ = nullptr;
    subscribed_clients_.clear();
    creating_sessions_.clear();
    for (auto& [device_id, entry] : sessions_) {
      if (entry.pending_socket != nullptr) {
        pending_sockets.push_back(std::move(entry.pending_socket));
      }
      if (auto locked = entry.connection_state.lock()) {
        active_states.push_back(std::move(locked));
      }
    }
    sessions_.clear();
    for (auto& orphaned : orphaned_sockets_) {
      if (orphaned != nullptr) {
        pending_sockets.push_back(std::move(orphaned));
      }
    }
    orphaned_sockets_.clear();
  }

  detached.tx_write_revoker.reset();
  detached.rx_subscribed_revoker.reset();
  SafeStopProviderAdvertising(provider);

  for (auto& socket : pending_sockets) {
    if (socket != nullptr) {
      socket->Close();
    }
  }
  pending_sockets.clear();
  for (auto& state : active_states) {
    state->OnRemoteDisconnected();
    state->Close(/*notify_server=*/false);
  }
  handoff_executor_.Shutdown();
}

void BleWeaveServer::AttachCharacteristicsLocked(
    GattLocalCharacteristic tx_characteristic,
    GattLocalCharacteristic rx_characteristic) {
  tx_characteristic_ = std::move(tx_characteristic);
  rx_characteristic_ = std::move(rx_characteristic);

  std::weak_ptr<BleWeaveServer> weak_self = weak_from_this();
  if (tx_characteristic_ != nullptr) {
    tx_write_revoker_ = std::make_unique<
        SafeAutoRevoker<GattLocalCharacteristic::WriteRequested_revoker>>(
        tx_characteristic_.WriteRequested(
            winrt::auto_revoke,
            [weak_self](GattLocalCharacteristic const& sender,
                        GattWriteRequestedEventArgs const& args) {
              if (std::shared_ptr<BleWeaveServer> self = weak_self.lock()) {
                self->HandleWriteRequested(sender, args);
              }
            }));
  }
  if (rx_characteristic_ != nullptr) {
    rx_subscribed_revoker_ = std::make_unique<SafeAutoRevoker<
        GattLocalCharacteristic::SubscribedClientsChanged_revoker>>(
        rx_characteristic_.SubscribedClientsChanged(
            winrt::auto_revoke,
            [weak_self](GattLocalCharacteristic const& sender,
                        IInspectable const&) {
              if (std::shared_ptr<BleWeaveServer> self = weak_self.lock()) {
                self->HandleSubscribedClientsChanged(sender);
              }
            }));
  }
}

BleWeaveServer::DetachedRevokers BleWeaveServer::DetachCharacteristicsLocked() {
  DetachedRevokers detached{
      .tx_write_revoker = std::move(tx_write_revoker_),
      .rx_subscribed_revoker = std::move(rx_subscribed_revoker_),
  };
  tx_characteristic_ = nullptr;
  rx_characteristic_ = nullptr;
  return detached;
}

void BleWeaveServer::HandleWriteRequested(
    GattLocalCharacteristic const&, GattWriteRequestedEventArgs args) {
  try {
    ScopedDeferral deferral_guard(args.GetDeferral());

    GattWriteRequest request = args.GetRequestAsync().get();
    if (request == nullptr) {
      return;
    }

    std::string packet = ReadBufferToString(request.Value());
    if (request.Option() == GattWriteOption::WriteWithResponse) {
      request.Respond();
    }

    GattSession session = args.Session();
    winrt::hstring winrt_device_id = session.DeviceId().Id();
    std::string device_id = winrt::to_string(winrt_device_id);
    uint16_t max_pdu_size = session.MaxPduSize();

    std::shared_ptr<ServerConnectionState> existing_state;
    GattLocalCharacteristic rx_char = nullptr;
    GattSubscribedClient subscribed_client = nullptr;
    uint64_t subscribed_gen = 0;
    bool session_limit_reached = false;
    bool creation_in_progress = false;
    {
      absl::MutexLock lock(mutex_);
      if (!active_) {
        return;
      }
      auto it = sessions_.find(device_id);
      if (it != sessions_.end()) {
        existing_state = it->second.connection_state.lock();
        if (existing_state == nullptr) {
          sessions_.erase(it);
        }
      }
      if (existing_state == nullptr) {
        if (creating_sessions_.contains(device_id)) {
          creation_in_progress = true;
        } else if (sessions_.size() + creating_sessions_.size() >=
                   kMaxConcurrentWeaveSessions) {
          session_limit_reached = true;
        } else {
          creating_sessions_.insert(device_id);
          rx_char = rx_characteristic_;
          subscribed_gen = subscribed_clients_generation_;
          auto sub_it = subscribed_clients_.find(device_id);
          if (sub_it != subscribed_clients_.end()) {
            subscribed_client = sub_it->second;
          }
        }
      }
    }

    if (existing_state != nullptr) {
      existing_state->OnRemotePacketReceived(std::move(packet));
      return;
    }

    if (creation_in_progress) {
      VLOG(1) << __func__
              << ": Dropping write while BLE Weave session is initializing.";
      return;
    }

    if (session_limit_reached) {
      LOG(WARNING) << __func__
                   << ": Maximum concurrent BLE Weave sessions reached; "
                      "ignoring new session.";
      return;
    }

    // Ensure the `creating_sessions_` reservation is released on any early
    // return or exception.
    class CreatingSessionGuard {
     public:
      CreatingSessionGuard(absl::Mutex* mutex,
                           absl::flat_hash_set<std::string>* set,
                           std::string device_id)
          : mutex_(mutex), set_(set), device_id_(std::move(device_id)) {}
      ~CreatingSessionGuard() {
        if (!released_) {
          absl::MutexLock lock(*mutex_);
          set_->erase(device_id_);
        }
      }
      void ReleaseLocked() {
        set_->erase(device_id_);
        released_ = true;
      }

     private:
      absl::Mutex* mutex_;
      absl::flat_hash_set<std::string>* set_;
      std::string device_id_;
      bool released_ = false;
    } creating_guard(&mutex_, &creating_sessions_, device_id);

    if (rx_char == nullptr) {
      LOG(WARNING) << __func__
                   << ": Weave RX characteristic unavailable for incoming "
                      "session.";
      return;
    }

    // Fallback lookup in case WriteRequested arrived before
    // SubscribedClientsChanged updated `subscribed_clients_`.
    bool used_fallback_subscription = false;
    if (subscribed_client == nullptr) {
      for (const GattSubscribedClient& client : rx_char.SubscribedClients()) {
        if (winrt::to_string(client.Session().DeviceId().Id()) == device_id) {
          subscribed_client = client;
          used_fallback_subscription = true;
          break;
        }
      }
    }
    if (subscribed_client == nullptr) {
      LOG(WARNING) << __func__
                   << ": Ignoring Weave write from unsubscribed BLE client.";
      return;
    }

    int max_packet_size = kWeaveMinPacketSize;
    uint16_t max_notification_size = subscribed_client.MaxNotificationSize();
    if (max_notification_size > 0) {
      max_packet_size =
          ClampWeavePacketSize(static_cast<int>(max_notification_size));
    } else if (max_pdu_size > kWeaveAttHeaderSize) {
      max_packet_size = ClampWeavePacketSize(static_cast<int>(max_pdu_size) -
                                             kWeaveAttHeaderSize);
    }

    api::ble::BlePeripheral::UniqueId remote_peripheral_id =
        ResolveRemotePeripheralId(winrt_device_id, device_id);

    auto new_state = std::make_shared<ServerConnectionState>(
        weak_from_this(), device_id, rx_char, subscribed_client,
        max_packet_size);
    auto weave_conn = std::make_unique<WinRtWeaveServerConnection>(new_state);
    std::weak_ptr<BleWeaveServer> weak_self = weak_from_this();
    std::unique_ptr<BleSocket> ble_socket = BleSocket::CreateServer(
        std::move(weave_conn), remote_peripheral_id, service_id_,
        [weak_self, device_id]() {
          if (std::shared_ptr<BleWeaveServer> self = weak_self.lock()) {
            self->OnSessionConnected(device_id);
          }
        });

    std::shared_ptr<ServerConnectionState> target_state;
    std::unique_ptr<BleSocket> discarded_socket;
    {
      absl::MutexLock lock(mutex_);
      creating_guard.ReleaseLocked();
      bool still_subscribed =
          subscribed_clients_.contains(device_id) ||
          (used_fallback_subscription &&
           subscribed_clients_generation_ == subscribed_gen);
      if (!active_ || !still_subscribed) {
        discarded_socket = std::move(ble_socket);
      } else {
        auto it = sessions_.find(device_id);
        if (it != sessions_.end()) {
          target_state = it->second.connection_state.lock();
        }
        if (target_state != nullptr) {
          discarded_socket = std::move(ble_socket);
        } else if (sessions_.size() >= kMaxConcurrentWeaveSessions) {
          discarded_socket = std::move(ble_socket);
        } else {
          sessions_[device_id] = SessionEntry{
              .connection_state = new_state,
              .pending_socket = std::move(ble_socket),
          };
          target_state = new_state;
        }
      }
    }

    if (discarded_socket != nullptr) {
      discarded_socket->Close();
    }
    if (target_state != nullptr) {
      target_state->OnRemotePacketReceived(std::move(packet));
    }
  } catch (const winrt::hresult_error& error) {
    LOG(ERROR) << __func__ << ": WinRT exception handling Weave write: "
               << error.code() << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    LOG(ERROR) << __func__
               << ": Exception handling Weave write: " << exception.what();
  } catch (...) {
    LOG(ERROR) << __func__ << ": Unknown exception handling Weave write.";
  }
}

void BleWeaveServer::HandleSubscribedClientsChanged(
    GattLocalCharacteristic const& sender) {
  std::vector<std::shared_ptr<ServerConnectionState>> disconnected_states;
  std::vector<std::unique_ptr<BleSocket>> dropped_pending_sockets;
  try {
    auto current_clients = sender.SubscribedClients();
    absl::flat_hash_map<std::string, GattSubscribedClient> updated_map;
    for (const auto& client : current_clients) {
      std::string device_id =
          winrt::to_string(client.Session().DeviceId().Id());
      updated_map.insert_or_assign(std::move(device_id), client);
    }

    {
      absl::MutexLock lock(mutex_);
      if (!active_) {
        return;
      }
      for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (updated_map.contains(it->first)) {
          ++it;
          continue;
        }
        if (it->second.pending_socket != nullptr) {
          dropped_pending_sockets.push_back(
              std::move(it->second.pending_socket));
        }
        if (auto locked = it->second.connection_state.lock()) {
          disconnected_states.push_back(std::move(locked));
        }
        sessions_.erase(it++);
      }
      subscribed_clients_ = std::move(updated_map);
      ++subscribed_clients_generation_;
    }
  } catch (const winrt::hresult_error& error) {
    LOG(ERROR) << __func__
               << ": WinRT exception in SubscribedClientsChanged: "
               << error.code() << ": " << winrt::to_string(error.message());
  } catch (const std::exception& exception) {
    LOG(ERROR) << __func__
               << ": Exception in SubscribedClientsChanged: "
               << exception.what();
  } catch (...) {
    LOG(ERROR) << __func__
               << ": Unknown exception in SubscribedClientsChanged.";
  }

  for (auto& socket : dropped_pending_sockets) {
    if (socket != nullptr) {
      socket->Close();
    }
  }
  for (auto& state : disconnected_states) {
    state->OnRemoteDisconnected();
    state->Close(/*notify_server=*/false);
  }
}

void BleWeaveServer::OnSessionConnected(absl::string_view device_id) {
  auto socket_slot = std::make_shared<std::unique_ptr<BleSocket>>();
  {
    absl::MutexLock lock(mutex_);
    if (!active_ || handoff_shutdown_) {
      return;
    }
    auto it = sessions_.find(device_id);
    if (it == sessions_.end() || it->second.pending_socket == nullptr) {
      return;
    }
    *socket_slot = std::move(it->second.pending_socket);
    std::shared_ptr<SocketAcceptedCallback> cb = on_socket_accepted_;
    // Dispatch handoff (and any rejection teardown) onto `handoff_executor_`
    // so callbacks never run under `mutex_` and `BleSocket` is never destroyed
    // synchronously on `weave::BaseSocket`'s executor thread.
    if (handoff_executor_.Execute([cb = std::move(cb), socket_slot]() {
          std::unique_ptr<BleSocket> socket = std::move(*socket_slot);
          if (cb != nullptr && *cb != nullptr) {
            (*cb)(std::move(socket));
          } else if (socket != nullptr) {
            socket->Close();
          }
        })) {
      return;
    }
    // If `handoff_executor_` failed to schedule, restore `pending_socket` so
    // `BleWeaveServer::Stop()` closes and destroys it off `BaseSocket`'s
    // executor thread without re-entering `mutex_`.
    it->second.pending_socket = std::move(*socket_slot);
  }
}

void BleWeaveServer::OnSessionClosed(absl::string_view device_id,
                                     ServerConnectionState* state_ptr) {
  auto socket_slot = std::make_shared<std::unique_ptr<BleSocket>>();
  {
    absl::MutexLock lock(mutex_);
    auto it = sessions_.find(device_id);
    if (it != sessions_.end()) {
      auto locked = it->second.connection_state.lock();
      if (locked == nullptr || locked.get() == state_ptr) {
        *socket_slot = std::move(it->second.pending_socket);
        sessions_.erase(it);
      }
    }
    if (*socket_slot != nullptr) {
      if (!handoff_shutdown_ && handoff_executor_.Execute([socket_slot]() {
            std::unique_ptr<BleSocket> socket = std::move(*socket_slot);
            if (socket != nullptr) {
              socket->Close();
            }
          })) {
        return;
      }
      // Retain the unscheduled socket for teardown in `BleWeaveServer::Stop()`
      // so `BleSocket` is never destroyed under `mutex_` or on `BaseSocket`'s
      // executor thread.
      orphaned_sockets_.push_back(std::move(*socket_slot));
    }
  }
}

}  // namespace windows
}  // namespace nearby
