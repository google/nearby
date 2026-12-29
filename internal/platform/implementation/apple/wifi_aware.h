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

#ifndef PLATFORM_IMPL_APPLE_WIFI_AWARE_H_
#define PLATFORM_IMPL_APPLE_WIFI_AWARE_H_

#include <cstdint>
#include <memory>
#include <string>

#include "absl/strings/string_view.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/implementation/apple/network_utils.h"
#include "internal/platform/implementation/wifi_aware.h"
#include "internal/platform/wifi_aware_service_info.h"

@class GNCNWFramework;
@class GNCWiFiAwareConnectionWrapper;
@class GNCWiFiAwareSwiftWrapper;
@class GNCAwareManager;
@class GNCWiFiAwarePairingUIState;
@class NSObject;
@protocol OS_dispatch_semaphore;

namespace nearby {
namespace apple {

/**
 * InputStream that reads from GNCWiFiAwareConnectionWrapper.
 */
class WifiAwareInputStream : public InputStream {
 public:
  explicit WifiAwareInputStream(GNCWiFiAwareConnectionWrapper* socket);
  ~WifiAwareInputStream() override = default;

  ExceptionOr<ByteArray> Read(std::int64_t size) override;
  Exception Close() override;

 private:
  GNCWiFiAwareConnectionWrapper* socket_;
};

/**
 * OutputStream that writes to GNCWiFiAwareConnectionWrapper.
 */
class WifiAwareOutputStream : public OutputStream {
 public:
  explicit WifiAwareOutputStream(GNCWiFiAwareConnectionWrapper* socket);
  ~WifiAwareOutputStream() override = default;

  Exception Write(absl::string_view data) override;
  Exception Flush() override;
  Exception Close() override;

 private:
  GNCWiFiAwareConnectionWrapper* socket_;
};

/**
 * Concrete WifiAwareSocket implementation.
 */
class WifiAwareSocket : public api::WifiAwareSocket {
 public:
  explicit WifiAwareSocket(GNCWiFiAwareConnectionWrapper* socket);
  ~WifiAwareSocket() override;

  InputStream& GetInputStream() override;
  OutputStream& GetOutputStream() override;
  Exception Close() override;

 private:
  GNCWiFiAwareConnectionWrapper* socket_;
  std::unique_ptr<WifiAwareInputStream> input_stream_;
  std::unique_ptr<WifiAwareOutputStream> output_stream_;
};

/**
 * Concrete WifiAwareMedium implementation.
 */
class WifiAwareMedium : public api::WifiAwareMedium {
 public:
  WifiAwareMedium();
  explicit WifiAwareMedium(GNCNWFramework* medium);
  ~WifiAwareMedium() override;

  WifiAwareMedium(const WifiAwareMedium&) = delete;
  WifiAwareMedium& operator=(const WifiAwareMedium&) = delete;

  bool StartAdvertising(const WifiAwareServiceInfo& wifi_aware_service_info) override;
  bool StopAdvertising(const WifiAwareServiceInfo& wifi_aware_service_info) override;

  bool StartDiscovery(const std::string& service_type, DiscoveredServiceCallback callback) override;
  bool StopDiscovery(const std::string& service_type) override;

  // Apple's Wi-Fi Aware publisher path only advertises PIN_CODE_DISPLAY
  // bootstrapping, so Apple only takes the subscriber role during BWU.
  bool IsPublisherSupported() const override { return false; }

  bool IsPublishing() override;
  bool StartPublishing(const std::string& service_name) override;
  bool StopPublishing() override;

  bool IsSubscribing() override;
  bool StartSubscribing(const std::string& service_name) override;
  bool StopSubscribing() override;

  void SetExpectedPeerId(const std::string& peer_id) override;

  std::unique_ptr<api::WifiAwareSocket> ConnectToService(
      const WifiAwareServiceInfo& remote_service_info,
      CancellationFlag* cancellation_flag) override;

  std::unique_ptr<api::WifiAwareSocket> ConnectToService(
      const std::string& service_name, const ByteArray& service_info, const std::string& passphrase,
      int port, CancellationFlag* cancellation_flag) override;

  std::unique_ptr<api::WifiAwareServerSocket> ListenForService(int port) override;

 private:
  // Invalidates any pending show attempt for the role and dismisses its pairing UI, if one is up.
  // Asynchronous (hops to the main queue) and safe to call from any thread. `reason` is logged.
  void DismissPublishingPairingUi(absl::string_view reason);
  void DismissSubscribingPairingUi(absl::string_view reason);

  bool is_publishing_ = false;
  bool is_subscribing_ = false;
  GNCNWFramework* medium_;
  GNCAwareManager* aware_manager_;
  // Presents and dismisses the pairing UI. One instance is shared by all attempts because it
  // tracks the view controller it presented. Only used on the main queue.
  GNCWiFiAwareSwiftWrapper* aware_swift_wrapper_;
  DiscoveredServiceCallback service_callback_;
  NSObject<OS_dispatch_semaphore>* publish_pairing_semaphore_ = nullptr;
  NSObject<OS_dispatch_semaphore>* subscribe_pairing_semaphore_ = nullptr;
  // Pairing UI state that is read and written from main-queue blocks and UI completion handlers.
  // It lives in an ARC-managed object, so those blocks retain it instead of capturing `this`. The
  // blocks can run after this medium has been destroyed (e.g. the dismissal tracker's settling
  // delay), and capturing `this` would then be a use-after-free.
  GNCWiFiAwarePairingUIState* pairing_ui_state_;
  // Stable identifier of the peer whose upgrade request we are currently servicing, as supplied by
  // that peer. Empty when it sent none. Set by SetExpectedPeerId() just before StartSubscribing().
  // TODO: edwinwu - Only a single expected peer is tracked, so this supports the 1:1 upgrade case
  // only. Support the 1:N case (multiple peers upgrading concurrently) by tracking a set of
  // expected peer IDs.
  std::string expected_peer_id_;
  // Wi-Fi Aware service names passed to StartPublishing() / StartSubscribing(). Each must match a
  // key under WiFiAwareServices in the app's Info.plist.
  std::string publish_service_name_;
  std::string subscribe_service_name_;
};

}  // namespace apple
}  // namespace nearby

#endif  // PLATFORM_IMPL_APPLE_WIFI_AWARE_H_
