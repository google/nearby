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

#include "internal/platform/implementation/windows/wifi_lan_mdns_async.h"

// clang-format off
#include <windows.h>
#include <windns.h>
// clang-format on

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/windows/string_utils.h"
#include "internal/platform/implementation/windows/utils.h"
#include "internal/platform/logging.h"

namespace nearby::windows {

// Owns an immutable DNS_SERVICE_REGISTER_REQUEST, its backing buffers, and the
// DNS_SERVICE_CANCEL handle for a single mDNS registration lifecycle
// (kRegistering -> kRegistered -> kDeregistering -> kDeregistered, or
// kRegistering -> kDeregistered on cancel/failure). While any DNSAPI callback
// is in flight, `callback_self_ref_` holds a strong reference to this object so
// it safely outlives WifiLanMdnsAsync timeouts or destruction.
class WifiLanMdnsAsync::RegistrationState
    : public std::enable_shared_from_this<RegistrationState> {
 private:
  struct PrivateTag {};

 public:
  static std::shared_ptr<RegistrationState> Create(
      absl::string_view service_name, absl::string_view service_type, int port,
      std::wstring host_name,
      const absl::flat_hash_map<std::string, std::string>& text_records,
      const DnsApi& dns_api) {
    auto state = std::make_shared<RegistrationState>(PrivateTag{}, dns_api);
    state->InitServiceInstance(service_name, service_type, port,
                               std::move(host_name), text_records);
    state->InitRegisterRequest();
    return state;
  }

  RegistrationState(PrivateTag, const DnsApi& dns_api)
      : register_service_(dns_api.register_service),
        cancel_register_(dns_api.cancel_register),
        deregister_service_(dns_api.deregister_service),
        free_instance_(dns_api.free_instance) {}

  bool StartRegister(absl::string_view service_type) {
    {
      absl::MutexLock lock(state_mutex_);
      state_ = State::kRegistering;
      callback_self_ref_ = shared_from_this();
    }

    DWORD status =
        register_service_(&dns_service_register_request_, &dns_service_cancel_);
    if (status != DNS_REQUEST_PENDING) {
      ClearPendingCallback();
      LOG(ERROR) << "Failed to start mDNS advertising for service type ="
                 << service_type << ", status=" << status;
      return false;
    }

    return true;
  }

  // Cancels any pending registration (and releases dnsapi.dll's internal
  // McastRegisterContext) and, if registration had already completed with
  // ERROR_SUCCESS, initiates asynchronous DnsServiceDeRegister() without
  // blocking for its completion callback.
  // Returns true if the service was canceled/failed to register (no deregister
  // needed) or DnsServiceDeRegister() returned DNS_REQUEST_PENDING; returns
  // false if the registration callback is still pending after cancel or if
  // DnsServiceDeRegister() failed synchronously.
  bool Stop() {
    // Always call DnsServiceRegisterCancel() once: if registration is still
    // pending, this aborts probing and blocks until the completion callback
    // returns; if registration already completed, this returns immediately and
    // releases dnsapi.dll's internal McastRegisterContext.
    DWORD cancel_status = cancel_register_(&dns_service_cancel_);
    VLOG(1) << "DnsServiceRegisterCancel returned: " << cancel_status;

    {
      absl::MutexLock lock(state_mutex_);
      if (state_ != State::kRegistered) {
        if (state_ == State::kRegistering) {
          // On Windows dnsapi.dll, DnsServiceRegisterCancel() blocks until
          // DnsServiceRegisterComplete() has returned, so state_ should already
          // have transitioned out of kRegistering. This branch is defensive
          // against a failing/unexpected cancel_register_() return; skipping
          // deregister here avoids deregistering an unconfirmed registration
          // while callback_self_ref_ keeps RegistrationState alive for any late
          // callback.
          LOG(ERROR) << "mDNS registration callback still pending after cancel "
                        "(cancel_status="
                     << cancel_status << "); skipping deregister.";
          return false;
        }
        // Registration was canceled or failed asynchronously; no deregister is
        // needed.
        LOG(INFO) << "mDNS registration did not complete (status="
                  << register_status_.value_or(ERROR_CANCELLED)
                  << "); skipping deregister.";
        return true;
      }
      state_ = State::kDeregistering;
      callback_self_ref_ = shared_from_this();
    }

    DWORD status = deregister_service_(&dns_service_register_request_, nullptr);
    if (status != DNS_REQUEST_PENDING) {
      ClearPendingCallback();
      LOG(ERROR) << "Failed to stop mDNS advertising, status=" << status;
      return false;
    }

    return true;
  }

  void WaitForDeregister(absl::Duration timeout) {
    if (deregister_notification_.HasBeenNotified()) {
      return;
    }
    LOG(INFO) << "Waiting for previous mDNS deregistration to complete.";
    if (!deregister_notification_.WaitForNotificationWithTimeout(timeout)) {
      LOG(WARNING) << "Timed out waiting for previous mDNS deregistration.";
    } else {
      LOG(INFO) << "Previous mDNS deregistration completed.";
    }
  }

  bool HasPendingDeregister() const {
    absl::MutexLock lock(state_mutex_);
    return state_ == State::kDeregistering && callback_self_ref_ != nullptr;
  }

  void OnDnsCallback(DWORD status, PDNS_SERVICE_INSTANCE instance) {
    std::shared_ptr<RegistrationState> self;
    bool notify_deregister = false;
    {
      absl::MutexLock lock(state_mutex_);
      self = std::move(callback_self_ref_);
      switch (state_) {
        case State::kRegistering:
          register_status_ = status;
          if (status == ERROR_SUCCESS) {
            state_ = State::kRegistered;
          } else {
            state_ = State::kDeregistered;
            if (status != ERROR_CANCELLED) {
              LOG(ERROR) << "Async mDNS registration failed, status=" << status;
            }
          }
          break;
        case State::kDeregistering:
          state_ = State::kDeregistered;
          if (status != ERROR_SUCCESS) {
            LOG(ERROR) << "Async mDNS deregistration failed, status=" << status;
          }
          notify_deregister = true;
          break;
        case State::kRegistered:
        case State::kDeregistered:
          LOG(WARNING) << "Unexpected DnsServiceRegisterComplete callback in "
                          "state "
                       << static_cast<int>(state_);
          break;
      }
    }

    if (instance != nullptr) {
      free_instance_(instance);
    }

    if (notify_deregister) {
      deregister_notification_.Notify();
    }
  }

 private:
  enum class State {
    kRegistering,
    kRegistered,
    kDeregistering,
    kDeregistered,
  };

  void InitServiceInstance(
      absl::string_view service_name, absl::string_view service_type, int port,
      std::wstring host_name,
      const absl::flat_hash_map<std::string, std::string>& text_records) {
    std::string instance_name =
        absl::StrCat(service_name, ".", service_type, "local");
    dns_service_instance_name_ =
        string_utils::StringToWideString(instance_name);
    host_name_ = std::move(host_name);

    dns_service_instance_.pszInstanceName = dns_service_instance_name_.data();
    // Hostname must match the host's DNS name, otherwise A/AAAA records cannot
    // be resolved.
    dns_service_instance_.pszHostName = host_name_.data();
    dns_service_instance_.wPort = port;

    if (text_records.empty()) {
      return;
    }

    dns_service_instance_.dwPropertyCount = text_records.size();
    text_keys_.reserve(text_records.size());
    text_values_.reserve(text_records.size());
    keys_.reserve(text_records.size());
    values_.reserve(text_records.size());

    for (const auto& [key, value] : text_records) {
      text_keys_.push_back(string_utils::StringToWideString(key));
      text_values_.push_back(string_utils::StringToWideString(value));
    }

    for (size_t i = 0; i < text_keys_.size(); ++i) {
      keys_.push_back(text_keys_[i].data());
      values_.push_back(text_values_[i].data());
    }

    dns_service_instance_.keys = keys_.data();
    dns_service_instance_.values = values_.data();
  }

  void InitRegisterRequest() {
    // This struct is never mutated after DnsServiceRegister() so
    // DnsServiceDeRegister() receives the exact same request.
    dns_service_register_request_.Version = DNS_QUERY_REQUEST_VERSION1;
    dns_service_register_request_.InterfaceIndex =
        0;  // all interfaces will be considered
    dns_service_register_request_.unicastEnabled = false;
    dns_service_register_request_.hCredentials = nullptr;
    dns_service_register_request_.pServiceInstance = &dns_service_instance_;
    dns_service_register_request_.pQueryContext = this;
    dns_service_register_request_.pRegisterCompletionCallback =
        WifiLanMdnsAsync::DnsServiceRegisterComplete;
  }

  void ClearPendingCallback() {
    // Drop the self-reference outside state_mutex_ so `this` is never destroyed
    // while holding its own mutex.
    std::shared_ptr<RegistrationState> dropped_ref;
    {
      absl::MutexLock lock(state_mutex_);
      dropped_ref = std::move(callback_self_ref_);
      state_ = State::kDeregistered;
    }
  }

  // Immutable once initialized by Create().
  std::wstring dns_service_instance_name_;
  std::wstring host_name_;
  std::vector<std::wstring> text_keys_;
  std::vector<std::wstring> text_values_;
  std::vector<PWSTR> keys_;
  std::vector<PWSTR> values_;
  DNS_SERVICE_INSTANCE dns_service_instance_ = {};
  DNS_SERVICE_REGISTER_REQUEST dns_service_register_request_ = {};
  DNS_SERVICE_CANCEL dns_service_cancel_ = {};

  const std::function<DWORD(PDNS_SERVICE_REGISTER_REQUEST, PDNS_SERVICE_CANCEL)>
      register_service_;
  const std::function<DWORD(PDNS_SERVICE_CANCEL)> cancel_register_;
  const std::function<DWORD(PDNS_SERVICE_REGISTER_REQUEST, PDNS_SERVICE_CANCEL)>
      deregister_service_;
  const std::function<void(PDNS_SERVICE_INSTANCE)> free_instance_;

  mutable absl::Mutex state_mutex_;
  State state_ ABSL_GUARDED_BY(state_mutex_) = State::kRegistering;
  std::optional<DWORD> register_status_ ABSL_GUARDED_BY(state_mutex_);
  // Keeps RegistrationState alive while a DNSAPI callback is pending.
  std::shared_ptr<RegistrationState> callback_self_ref_
      ABSL_GUARDED_BY(state_mutex_);

  absl::Notification deregister_notification_;
};

namespace {
WifiLanMdnsAsync::DnsApi ResolveDnsApiDefaults(
    WifiLanMdnsAsync::DnsApi dns_api) {
  if (!dns_api.register_service) {
    dns_api.register_service = ::DnsServiceRegister;
  }
  if (!dns_api.cancel_register) {
    dns_api.cancel_register = ::DnsServiceRegisterCancel;
  }
  if (!dns_api.deregister_service) {
    dns_api.deregister_service = ::DnsServiceDeRegister;
  }
  if (!dns_api.free_instance) {
    dns_api.free_instance = ::DnsServiceFreeInstance;
  }
  if (!dns_api.get_host_name) {
    dns_api.get_host_name = GetDnsHostName;
  }
  return dns_api;
}
}  // namespace

WifiLanMdnsAsync::WifiLanMdnsAsync() : WifiLanMdnsAsync(DnsApi{}) {}

WifiLanMdnsAsync::WifiLanMdnsAsync(DnsApi dns_api)
    : dns_api_(ResolveDnsApiDefaults(std::move(dns_api))) {}

WifiLanMdnsAsync::~WifiLanMdnsAsync() {
  absl::MutexLock lock(mutex_);
  if (active_registration_ != nullptr) {
    StopMdnsServiceLocked();
  }
}

bool WifiLanMdnsAsync::StartMdnsService(
    absl::string_view service_name, absl::string_view service_type, int port,
    const absl::flat_hash_map<std::string, std::string>& text_records) {
  absl::MutexLock lock(mutex_);
  LOG(INFO) << "StartMdnsService (async): " << service_name << " "
            << service_type << " " << port;
  if (port <= 0 || port > 65535) {
    LOG(ERROR) << "Invalid port for mDNS service: " << port;
    return false;
  }
  if (active_registration_ != nullptr) {
    LOG(WARNING) << "The mDNS service is already started.";
    return false;
  }

  std::optional<std::wstring> computer_name = dns_api_.get_host_name();
  if (!computer_name.has_value()) {
    LOG(ERROR) << "Failed to get computer name.";
    return false;
  }
  computer_name->append(L".local");

  if (std::shared_ptr<RegistrationState> pending =
          pending_deregistration_.lock();
      pending != nullptr) {
    pending->WaitForDeregister(dns_api_.deregister_timeout);
    pending_deregistration_.reset();
  }

  std::shared_ptr<RegistrationState> registration = RegistrationState::Create(
      service_name, service_type, port, *std::move(computer_name), text_records,
      dns_api_);

  if (!registration->StartRegister(service_type)) {
    return false;
  }

  active_registration_ = std::move(registration);

  LOG(INFO) << "Initiated async mDNS advertising for service type "
            << service_type;

  return true;
}

bool WifiLanMdnsAsync::StopMdnsService() {
  absl::MutexLock lock(mutex_);
  LOG(INFO) << "StopMdnsService (async) is called";
  if (active_registration_ == nullptr) {
    LOG(WARNING) << "The mDNS service is not started.";
    return true;
  }
  return StopMdnsServiceLocked();
}

bool WifiLanMdnsAsync::StopMdnsServiceLocked() {
  std::shared_ptr<RegistrationState> registration =
      std::move(active_registration_);

  if (!registration->Stop()) {
    return false;
  }

  if (registration->HasPendingDeregister()) {
    pending_deregistration_ = registration;
    LOG(INFO) << "Initiated async stop of mDNS advertising.";
  } else {
    LOG(INFO) << "Stopped mDNS advertising.";
  }

  return true;
}

void WINAPI WifiLanMdnsAsync::DnsServiceRegisterComplete(
    DWORD status, PVOID query_context, PDNS_SERVICE_INSTANCE instance) {
  VLOG(1) << "DnsServiceRegisterComplete: " << status;
  auto* state = static_cast<RegistrationState*>(query_context);
  if (state == nullptr) {
    if (instance != nullptr) {
      DnsServiceFreeInstance(instance);
    }
    return;
  }
  state->OnDnsCallback(status, instance);
}

}  // namespace nearby::windows
