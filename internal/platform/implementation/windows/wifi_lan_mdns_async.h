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

#ifndef THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WIFI_LAN_MDNS_ASYNC_H_
#define THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WIFI_LAN_MDNS_ASYNC_H_

// clang-format off
#include <windows.h>
#include <windns.h>
// clang-format on

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "internal/platform/implementation/windows/wifi_lan_mdns_interface.h"

namespace nearby::windows {

// Alternative WifiLanMdns implementation that starts mDNS registration
// asynchronously without blocking for the registration completion callback. On
// StopMdnsService(), it calls DnsServiceRegisterCancel() to abort any pending
// registration (and release dnsapi.dll's McastRegisterContext), and calls
// DnsServiceDeRegister() only if registration completed with ERROR_SUCCESS.
class WifiLanMdnsAsync : public WifiLanMdnsInterface {
 public:
  // Injectable Windows DNSAPI hooks and timeout for testing. Any unset
  // callbacks default to the real Windows DNSAPI implementations.
  struct DnsApi {
    std::function<DWORD(PDNS_SERVICE_REGISTER_REQUEST, PDNS_SERVICE_CANCEL)>
        register_service;
    std::function<DWORD(PDNS_SERVICE_CANCEL)> cancel_register;
    std::function<DWORD(PDNS_SERVICE_REGISTER_REQUEST, PDNS_SERVICE_CANCEL)>
        deregister_service;
    std::function<void(PDNS_SERVICE_INSTANCE)> free_instance;
    std::function<std::optional<std::wstring>()> get_host_name;
    absl::Duration deregister_timeout = absl::Seconds(3);
  };

  WifiLanMdnsAsync();
  // Constructs WifiLanMdnsAsync with custom DNSAPI hooks for testing.
  explicit WifiLanMdnsAsync(DnsApi dns_api);
  WifiLanMdnsAsync(const WifiLanMdnsAsync&) = delete;
  WifiLanMdnsAsync& operator=(const WifiLanMdnsAsync&) = delete;
  ~WifiLanMdnsAsync() override;

  bool StartMdnsService(
      absl::string_view service_name, absl::string_view service_type, int port,
      const absl::flat_hash_map<std::string, std::string>& text_records)
      override ABSL_LOCKS_EXCLUDED(mutex_);

  bool StopMdnsService() override ABSL_LOCKS_EXCLUDED(mutex_);

 private:
  class RegistrationState;

  static void WINAPI DnsServiceRegisterComplete(
      DWORD status, PVOID query_context, PDNS_SERVICE_INSTANCE instance);
  bool StopMdnsServiceLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  const DnsApi dns_api_;
  absl::Mutex mutex_;
  std::shared_ptr<RegistrationState> active_registration_
      ABSL_GUARDED_BY(mutex_);
  std::weak_ptr<RegistrationState> pending_deregistration_
      ABSL_GUARDED_BY(mutex_);
};

}  // namespace nearby::windows

#endif  // THIRD_PARTY_NEARBY_INTERNAL_PLATFORM_IMPLEMENTATION_WINDOWS_WIFI_LAN_MDNS_ASYNC_H_
