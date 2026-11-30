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

#ifndef THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_P2P_AWDL_SUPPORT_TEST_HELPER_H_
#define THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_P2P_AWDL_SUPPORT_TEST_HELPER_H_

#include <array>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "connections/connection_options.h"
#include "connections/implementation/base_pcp_handler.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/flags/nearby_connections_feature_flags.h"
#include "connections/implementation/injected_bluetooth_device_store.h"
#include "connections/implementation/mediums/awdl/awdl_interface.h"
#include "connections/implementation/mediums/awdl/awdl_stub.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/medium_selector.h"
#include "connections/strategy.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/byte_array.h"
#include "proto/connections_enums.pb.h"

namespace nearby::connections {

// Exposes protected BasePcpHandler hooks for AWDL priority and preference
// tests.
template <typename PcpHandlerT>
class ExposedP2pPcpHandler : public PcpHandlerT {
 public:
  using DiscoveredEndpoint = typename PcpHandlerT::DiscoveredEndpoint;
  using PcpHandlerT::GetConnectionMediumsByPriority;
  using PcpHandlerT::PcpHandlerT;

  void RecordDiscoveredEndpointForTesting(
      ClientProxy* client, std::shared_ptr<DiscoveredEndpoint> endpoint) {
    absl::Notification done;
    this->RunOnPcpHandlerThread(
        "record-discovered-endpoint",
        [this, client, endpoint = std::move(endpoint), &done]()
            RUN_ON_PCP_HANDLER_THREAD() mutable {
              this->OnEndpointFound(client, std::move(endpoint));
              done.Notify();
            });
    done.WaitForNotification();
  }

  std::vector<DiscoveredEndpoint*> GetDiscoveredEndpointsForTesting(
      const std::string& endpoint_id) {
    return this->GetDiscoveredEndpoints(endpoint_id);
  }

 private:
  using PcpHandlerT::GetPcpHandlerThread;
};

struct P2pAwdlSupportTestCase {
  // Points to a compile-time string literal with static storage duration.
  absl::string_view test_name;
  bool enable_awdl_flag;
  bool use_unavailable_awdl;
  bool expect_awdl;
};

inline constexpr std::array<P2pAwdlSupportTestCase, 3>
    kP2pAwdlSupportTestCases = {{
        P2pAwdlSupportTestCase{.test_name = "FlagEnabledAndMediumAvailable",
                               .enable_awdl_flag = true,
                               .use_unavailable_awdl = false,
                               .expect_awdl = true},
        P2pAwdlSupportTestCase{.test_name = "MediumUnavailable",
                               .enable_awdl_flag = true,
                               .use_unavailable_awdl = true,
                               .expect_awdl = false},
        P2pAwdlSupportTestCase{.test_name = "FlagDisabled",
                               .enable_awdl_flag = false,
                               .use_unavailable_awdl = false,
                               .expect_awdl = false},
    }};

inline std::string P2pAwdlSupportTestName(
    const testing::TestParamInfo<P2pAwdlSupportTestCase>& info) {
  return std::string(info.param.test_name);
}

struct P2pAwdlSupportResult {
  bool awdl_available = false;
  bool wifi_lan_available = false;
  std::vector<location::nearby::proto::connections::Medium> priority_mediums;
  std::vector<location::nearby::proto::connections::Medium> supported_mediums;
  std::vector<location::nearby::proto::connections::Medium> discovered_mediums;
};

// Runs the AWDL medium-priority, FillConnectionInfo, and endpoint-preference
// queries for `PcpHandlerT` and returns the observed mediums after teardown.
template <typename PcpHandlerT>
P2pAwdlSupportResult ObserveP2pAwdlSupport(
    Strategy strategy, ClientProxy& client, const std::string& service_id,
    const P2pAwdlSupportTestCase& test_case) {
  const bool previous_enable_awdl = NearbyFlags::GetInstance().GetBoolFlag(
      config_package_nearby::nearby_connections_feature::kEnableAwdl);
  NearbyFlags::GetInstance().OverrideBoolFlagValue(
      config_package_nearby::nearby_connections_feature::kEnableAwdl,
      test_case.enable_awdl_flag);
  Mediums mediums;
  if (test_case.use_unavailable_awdl) {
    mediums.SetAwdlForTesting(std::make_unique<AwdlStub>());
  }
  P2pAwdlSupportResult result;
  result.awdl_available = mediums.GetAwdl().IsAvailable();
  result.wifi_lan_available = mediums.GetWifiLan().IsAvailable();

  EndpointChannelManager ecm;
  EndpointManager em(&ecm);
  BwuManager bwu(mediums, em, ecm, {},
                 {.allow_upgrade_to = {.wifi_lan = true, .awdl = true}});
  InjectedBluetoothDeviceStore ibds;
  std::unique_ptr<ExposedP2pPcpHandler<PcpHandlerT>> handler;
  if constexpr (std::is_constructible_v<PcpHandlerT, Mediums*, EndpointManager*,
                                        EndpointChannelManager*, BwuManager*,
                                        InjectedBluetoothDeviceStore&>) {
    handler = std::make_unique<ExposedP2pPcpHandler<PcpHandlerT>>(
        &mediums, &em, &ecm, &bwu, ibds);
  } else {
    handler = std::make_unique<ExposedP2pPcpHandler<PcpHandlerT>>(
        mediums, em, ecm, bwu, ibds);
  }
  absl::Cleanup cleanup = [&handler, &bwu, previous_enable_awdl] {
    handler->DisconnectFromEndpointManager();
    bwu.Shutdown();
    NearbyFlags::GetInstance().OverrideBoolFlagValue(
        config_package_nearby::nearby_connections_feature::kEnableAwdl,
        previous_enable_awdl);
  };

  result.priority_mediums = handler->GetConnectionMediumsByPriority();

  ConnectionOptions connection_options{
      {strategy,
       BooleanMediumSelector{
           .bluetooth = true,
           .ble = true,
           .wifi_lan = true,
           .awdl = true,
       }},
  };
  ConnectionInfo connection_info = handler->FillConnectionInfo(
      &client, {.endpoint_info = ByteArray{"ep"}}, connection_options);
  result.supported_mediums = std::move(connection_info.supported_mediums);

  if (test_case.expect_awdl) {
    using DiscoveredEndpoint =
        typename ExposedP2pPcpHandler<PcpHandlerT>::DiscoveredEndpoint;
    handler->RecordDiscoveredEndpointForTesting(
        &client, std::make_shared<DiscoveredEndpoint>(
                     "ep1", ByteArray{"info"}, service_id,
                     location::nearby::proto::connections::Medium::WIFI_LAN,
                     WebRtcState::kUnconnectable));
    handler->RecordDiscoveredEndpointForTesting(
        &client, std::make_shared<DiscoveredEndpoint>(
                     "ep1", ByteArray{"info"}, service_id,
                     location::nearby::proto::connections::Medium::AWDL,
                     WebRtcState::kUnconnectable));
    std::vector<DiscoveredEndpoint*> discovered =
        handler->GetDiscoveredEndpointsForTesting("ep1");
    result.discovered_mediums.reserve(discovered.size());
    for (const DiscoveredEndpoint* endpoint : discovered) {
      result.discovered_mediums.push_back(endpoint->medium);
    }
  }
  return result;
}

}  // namespace nearby::connections

#endif  // THIRD_PARTY_NEARBY_CONNECTIONS_IMPLEMENTATION_P2P_AWDL_SUPPORT_TEST_HELPER_H_
