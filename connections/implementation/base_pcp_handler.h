// Copyright 2021 Google LLC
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

#ifndef CORE_INTERNAL_BASE_PCP_HANDLER_H_
#define CORE_INTERNAL_BASE_PCP_HANDLER_H_

#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "securegcm/ukey2_handshake.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "connections/advertising_options.h"
#include "connections/connection_options.h"
#include "connections/discovery_options.h"
#include "connections/implementation/analytics/operation_result_with_medium.h"
#include "connections/implementation/bwu_manager.h"
#include "connections/implementation/client_proxy.h"
#include "connections/implementation/encryption_runner.h"
#include "connections/implementation/endpoint_channel.h"
#include "connections/implementation/endpoint_channel_manager.h"
#include "connections/implementation/endpoint_manager.h"
#include "connections/implementation/mediums/mediums.h"
#include "connections/implementation/pcp.h"
#include "connections/implementation/pcp_handler.h"
#include "connections/implementation/webrtc_state.h"
#include "connections/listeners.h"
#include "connections/medium_selector.h"
#include "connections/out_of_band_connection_metadata.h"
#include "connections/params.h"
#include "connections/status.h"
#include "connections/strategy.h"
#include "connections/v3/connection_listening_options.h"
#include "connections/v3/listeners.h"
#include "internal/interop/authentication_status.h"
#include "internal/interop/device.h"
#include "internal/interop/device_provider.h"
#include "internal/platform/atomic_boolean.h"
#include "internal/platform/ble.h"
#include "internal/platform/bluetooth_adapter.h"
#include "internal/platform/byte_array.h"
#include "internal/platform/connection_info.h"
#include "internal/platform/exception.h"
#include "internal/platform/future.h"
#include "internal/platform/mac_address.h"
#include "internal/platform/nsd_service_info.h"
#include "internal/platform/runnable.h"
#include "internal/platform/scheduled_executor.h"
#include "internal/platform/single_thread_executor.h"
#include "internal/platform/thread_checker.h"
#include "internal/platform/thread_timer.h"
#include "internal/platform/wifi_aware_service_info.h"

namespace nearby {
namespace connections {

// Annotations for methods that need to run on PCP handler thread.
// Use only in BasePcpHandler and derived classes.
#define RUN_ON_PCP_HANDLER_THREAD() \
  ABSL_EXCLUSIVE_LOCKS_REQUIRED(GetPcpHandlerThread())

// A base implementation of the PcpHandler interface that takes care of all
// bookkeeping and handshake protocols that are common across all PcpHandler
// implementations -- thus, every concrete PcpHandler implementation must extend
// this class, so that they can focus exclusively on the medium-specific
// operations.
class BasePcpHandler : public PcpHandler,
                       public EndpointManager::FrameProcessor {
 public:
  using FrameProcessor = EndpointManager::FrameProcessor;

  BasePcpHandler(Mediums* mediums, EndpointManager* endpoint_manager,
                 EndpointChannelManager* channel_manager,
                 BwuManager* bwu_manager, Pcp pcp);
  ~BasePcpHandler() override;
  BasePcpHandler(BasePcpHandler&&) = delete;
  BasePcpHandler& operator=(BasePcpHandler&&) = delete;

  std::pair<Status, std::vector<ConnectionInfoVariant>>
  StartListeningForIncomingConnections(
      ClientProxy* client, absl::string_view service_id,
      v3::ConnectionListeningOptions options,
      v3::ConnectionListener connection_listener) override;

  void StopListeningForIncomingConnections(ClientProxy* client) override;

  // Starts advertising. Once successfully started, changes ClientProxy's state.
  // Notifies ConnectionListener (info.listener) in case of any event.
  // See
  // cpp/core/listeners.h
  Status StartAdvertising(ClientProxy* client, const std::string& service_id,
                          const AdvertisingOptions& advertising_options,
                          const ConnectionRequestInfo& info) override;

  // Stops Advertising is active, and changes CLientProxy state,
  // otherwise does nothing.
  void StopAdvertising(ClientProxy* client) override;

  // Starts discovery of endpoints that may be advertising.
  // Updates ClientProxy state once discovery started.
  // DiscoveryListener will get called in case of any event.
  Status StartDiscovery(ClientProxy* client, const std::string& service_id,
                        const DiscoveryOptions& discovery_options,
                        DiscoveryListener listener) override;

  // Stops Discovery if it is active, and changes CLientProxy state,
  // otherwise does nothing.
  void StopDiscovery(ClientProxy* client) override;

  void InjectEndpoint(ClientProxy* client, const std::string& service_id,
                      const OutOfBandConnectionMetadata& metadata) override;

  ConnectionInfo FillConnectionInfo(
      ClientProxy* client, const ConnectionRequestInfo& info,
      const ConnectionOptions& connection_options);

  // Requests a newly discovered remote endpoint it to form a connection.
  // Updates state on ClientProxy.
  Status RequestConnection(
      ClientProxy* client, const std::string& endpoint_id,
      const ConnectionRequestInfo& info,
      const ConnectionOptions& connection_options) override;

  Status RequestConnectionV3(
      ClientProxy* client, const NearbyDevice& remote_device,
      const ConnectionRequestInfo& info,
      const ConnectionOptions& connection_options) override;

  // Called by either party to accept connection on their part.
  // Until both parties call it, connection will not reach a data phase.
  // Updates state in ClientProxy.
  Status AcceptConnection(ClientProxy* client, const std::string& endpoint_id,
                          PayloadListener payload_listener) override;

  // Called by either party to reject connection on their part.
  // If either party does call it, connection will terminate.
  // Updates state in ClientProxy.
  Status RejectConnection(ClientProxy* client,
                          const std::string& endpoint_id) override;

  // @EndpointManagerReaderThread
  void OnIncomingFrame(
      location::nearby::connections::OfflineFrame& frame,
      const std::string& endpoint_id, ClientProxy* client,
      location::nearby::proto::connections::Medium medium) override;

  // Called when an endpoint disconnects while we're waiting for both sides to
  // approve/reject the connection.
  // @EndpointManagerThread
  void OnEndpointDisconnect(ClientProxy* client, const std::string& service_id,
                            const std::string& endpoint_id,
                            std::shared_ptr<absl::Notification> barrier,
                            DisconnectionReason reason) override;

  // Synchronously cancels and closes all pending handshakes, delayed-close
  // alarms (unregistering those endpoints on `EndpointManager`), and
  // endpoint-lost alarms for `client`, and marks `client` as no longer
  // accepting incoming connections so late medium accept callbacks are dropped
  // without dereferencing `client`.
  //
  // Precondition: The caller must have already stopped advertising, discovery,
  // and incoming-connection listening for `client` and must ensure no further
  // `BasePcpHandler` operations are invoked for `client` afterward (e.g., via
  // `ServiceControllerRouter`'s FIFO single-threaded serializer during
  // `Core::~Core()`). Under this precondition, after this call returns, no
  // references to `client` remain in `BasePcpHandler` and no subsequent
  // operation can add `pending_connections_`, `pending_alarms_`, or
  // `endpoint_lost_by_medium_alarms_` entries for `client`, so destroying
  // `ClientProxy` will not cause a UAF in `BasePcpHandler`.
  void CancelPendingConnections(ClientProxy* absl_nonnull client) override;

  Status UpdateAdvertisingOptions(
      ClientProxy* client, absl::string_view service_id,
      const AdvertisingOptions& advertising_options) override;

  Status UpdateDiscoveryOptions(
      ClientProxy* client, absl::string_view service_id,
      const DiscoveryOptions& discovery_options) override;

  Pcp GetPcp() const override { return pcp_; }
  Strategy GetStrategy() const override { return strategy_; }
  void DisconnectFromEndpointManager();

 protected:
  // The result of a call to startAdvertisingImpl() or startDiscoveryImpl().
  struct StartOperationResult {
    Status status;
    // If success, the mediums on which we are now advertising/discovering, for
    // analytics.
    std::vector<location::nearby::proto::connections::Medium> mediums;
    std::vector<nearby::analytics::OperationResultWithMedium>
        operation_result_with_mediums;
  };

  // Represents an endpoint that we've discovered. Typically, the implementation
  // will know how to connect to this endpoint if asked. (eg. It holds on to a
  // BluetoothDevice)
  //
  // NOTE(DiscoveredEndpoint):
  // Specific protocol is expected to derive from it, as follows:
  // struct ProtocolEndpoint : public DiscoveredEndpoint {
  //   ProtocolContext context;
  // };
  // Protocol then allocates instance with std::make_shared<ProtocolEndpoint>(),
  // and passes this instance to OnEndpointFound() method.
  // When calling OnEndpointLost(), protocol does not need to pass the same
  // instance (but it can if implementation desires to do so).
  // BasePcpHandler will hold on to the shared_ptr<DiscoveredEndpoint>.
  struct DiscoveredEndpoint {
    DiscoveredEndpoint(std::string endpoint_id, ByteArray endpoint_info,
                       std::string service_id,
                       location::nearby::proto::connections::Medium medium,
                       WebRtcState web_rtc_state)
        : endpoint_id(std::move(endpoint_id)),
          endpoint_info(std::move(endpoint_info)),
          service_id(std::move(service_id)),
          medium(medium),
          web_rtc_state(web_rtc_state) {}
    virtual ~DiscoveredEndpoint() = default;

    std::string endpoint_id;
    ByteArray endpoint_info;
    std::string service_id;
    location::nearby::proto::connections::Medium medium;
    WebRtcState web_rtc_state;
  };

  struct BluetoothEndpoint : public DiscoveredEndpoint {
    BluetoothEndpoint(DiscoveredEndpoint endpoint, BluetoothDevice device,
                      MacAddress mac_address, std::uintptr_t device_identity)
        : DiscoveredEndpoint(std::move(endpoint)),
          bluetooth_device(std::move(device)),
          mac_address(mac_address),
          device_identity(device_identity) {}

    // Returns a non-dereferenced identity for `device`'s underlying
    // api::BluetoothDevice, or 0 if `device` is invalid. Must be called while
    // `device` is still valid.
    static std::uintptr_t GetDeviceIdentity(BluetoothDevice device) {
      return device.IsValid()
                 ? reinterpret_cast<std::uintptr_t>(&device.GetImpl())
                 : 0;
    }

    BluetoothDevice bluetooth_device;
    MacAddress mac_address;
    // Non-dereferenced identity of the underlying api::BluetoothDevice,
    // snapshotted while valid so endpoint retirement can match entries without
    // touching a potentially destroyed BluetoothDevice.
    std::uintptr_t device_identity;
  };

  struct BleEndpoint : public BasePcpHandler::DiscoveredEndpoint {
    BleEndpoint(DiscoveredEndpoint endpoint, BlePeripheral peripheral)
        : DiscoveredEndpoint(std::move(endpoint)),
          ble_peripheral(std::move(peripheral)) {}

    BlePeripheral ble_peripheral;
  };

  struct AwdlEndpoint : public DiscoveredEndpoint {
    AwdlEndpoint(DiscoveredEndpoint endpoint,
                 const NsdServiceInfo& service_info)
        : DiscoveredEndpoint(std::move(endpoint)), service_info(service_info) {}

    NsdServiceInfo service_info;
  };

  struct WifiLanEndpoint : public DiscoveredEndpoint {
    WifiLanEndpoint(DiscoveredEndpoint endpoint,
                    const NsdServiceInfo& service_info)
        : DiscoveredEndpoint(std::move(endpoint)), service_info(service_info) {}

    NsdServiceInfo service_info;
  };

  struct WifiAwareEndpoint : public DiscoveredEndpoint {
    WifiAwareEndpoint(DiscoveredEndpoint endpoint,
                      const WifiAwareServiceInfo& service_info)
        : DiscoveredEndpoint(std::move(endpoint)), service_info(service_info) {}

    WifiAwareServiceInfo service_info;
  };

  struct WebRtcEndpoint : public DiscoveredEndpoint {
    explicit WebRtcEndpoint(DiscoveredEndpoint endpoint)
        : DiscoveredEndpoint(std::move(endpoint)) {}
  };

  struct ConnectImplResult {
    location::nearby::proto::connections::Medium medium =
        location::nearby::proto::connections::Medium::UNKNOWN_MEDIUM;
    Status status = {Status::kError};
    location::nearby::proto::connections::OperationResultCode
        operation_result_code = location::nearby::proto::connections::
            OperationResultCode::DETAIL_UNKNOWN;
    std::unique_ptr<EndpointChannel> endpoint_channel;
  };

  void Shutdown();
  bool RunOnPcpHandlerThread(const std::string& name, Runnable runnable);

  BluetoothDevice GetRemoteBluetoothDevice(
      MacAddress remote_bluetooth_mac_address);

  void OnEndpointFound(ClientProxy* client,
                       std::shared_ptr<DiscoveredEndpoint> endpoint)
      RUN_ON_PCP_HANDLER_THREAD()
          ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  void OnEndpointLost(ClientProxy* client, const DiscoveredEndpoint& endpoint)
      RUN_ON_PCP_HANDLER_THREAD()
          ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  void OnInstantLost(ClientProxy* client, const std::string& endpoint_id,
                     const ByteArray& endpoint_info)
      RUN_ON_PCP_HANDLER_THREAD();

  Exception OnIncomingConnection(
      ClientProxy* client, const ByteArray& remote_endpoint_info,
      std::unique_ptr<EndpointChannel> endpoint_channel,
      location::nearby::proto::connections::Medium medium,
      NearbyDevice::Type listening_device_type)
      RUN_ON_PCP_HANDLER_THREAD();  // throws Exception::IO

  // Returns true iff `client_id` is currently advertising or listening for
  // incoming connections on this handler. Callers from async medium accept
  // callbacks must check this on the PCP handler thread before dereferencing
  // the captured `ClientProxy*`.
  bool IsAcceptingIncomingConnections(std::int64_t client_id)
      RUN_ON_PCP_HANDLER_THREAD();
  bool IsDiscoveringClient(std::int64_t client_id) RUN_ON_PCP_HANDLER_THREAD();

  virtual bool HasOutgoingConnections(ClientProxy* client) const
      RUN_ON_PCP_HANDLER_THREAD();
  virtual bool HasIncomingConnections(ClientProxy* client) const
      RUN_ON_PCP_HANDLER_THREAD();

  virtual bool CanSendOutgoingConnection(ClientProxy* client) const
      RUN_ON_PCP_HANDLER_THREAD();
  virtual bool CanReceiveIncomingConnection(ClientProxy* client) const
      RUN_ON_PCP_HANDLER_THREAD();

  virtual StartOperationResult StartAdvertisingImpl(
      ClientProxy* client, const std::string& service_id,
      const std::string& local_endpoint_id,
      const ByteArray& local_endpoint_info,
      const AdvertisingOptions& advertising_options)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual Status StopAdvertisingImpl(ClientProxy* client)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual StartOperationResult StartDiscoveryImpl(
      ClientProxy* client, const std::string& service_id,
      const DiscoveryOptions& discovery_options)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual Status StopDiscoveryImpl(ClientProxy* client)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual StartOperationResult StartListeningForIncomingConnectionsImpl(
      ClientProxy* client_proxy, absl::string_view service_id,
      absl::string_view local_endpoint_id,
      v3::ConnectionListeningOptions options) RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual void StopListeningForIncomingConnectionsImpl(ClientProxy* client)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual Status InjectEndpointImpl(ClientProxy* client,
                                    const std::string& service_id,
                                    const OutOfBandConnectionMetadata& metadata)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual ConnectImplResult ConnectImpl(ClientProxy* client,
                                        DiscoveredEndpoint* endpoint)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual StartOperationResult UpdateAdvertisingOptionsImpl(
      ClientProxy* client, absl::string_view service_id,
      absl::string_view local_endpoint_id,
      absl::string_view local_endpoint_info,
      const AdvertisingOptions& advertising_options)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  virtual StartOperationResult UpdateDiscoveryOptionsImpl(
      ClientProxy* client, absl::string_view service_id,
      absl::string_view local_endpoint_id,
      absl::string_view local_endpoint_info,
      const DiscoveryOptions& discovery_options)
      RUN_ON_PCP_HANDLER_THREAD() = 0;

  bool NeedsToTurnOffAdvertisingMedium(
      location::nearby::proto::connections::Medium medium,
      const AdvertisingOptions& old_options,
      const AdvertisingOptions& new_options);

  bool NeedsToTurnOffDiscoveryMedium(
      location::nearby::proto::connections::Medium medium,
      const DiscoveryOptions& old_options, const DiscoveryOptions& new_options);

  virtual std::vector<location::nearby::proto::connections::Medium>
  GetConnectionMediumsByPriority() = 0;
  virtual location::nearby::proto::connections::Medium
  GetDefaultUpgradeMedium() = 0;

  // Returns true if an endpoint with endpoint_id has been discovered.
  bool HasDiscoveredEndpoint(absl::string_view endpoint_id)
      ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  // Returns a vector of discovered endpoints, sorted in order of decreasing
  // preference.
  std::vector<BasePcpHandler::DiscoveredEndpoint*> GetDiscoveredEndpoints(
      const std::string& endpoint_id)
      ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  // Returns a vector of discovered endpoints that share a given Medium.
  std::vector<BasePcpHandler::DiscoveredEndpoint*> GetDiscoveredEndpoints(
      location::nearby::proto::connections::Medium medium)
      ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  // Start alarms for endpoints lost by their mediums. Used when updating
  // discovery options.
  void StartEndpointLostByMediumAlarms(
      ClientProxy* client, location::nearby::proto::connections::Medium medium)
      RUN_ON_PCP_HANDLER_THREAD();

  void StopEndpointLostByMediumAlarm(
      std::int64_t client_id, absl::string_view endpoint_id,
      location::nearby::proto::connections::Medium medium)
      RUN_ON_PCP_HANDLER_THREAD();

  void ScheduleDelayedCloseAlarm(ClientProxy* absl_nonnull client,
                                 absl::string_view endpoint_id)
      RUN_ON_PCP_HANDLER_THREAD();

  // Subclass hook invoked on the PCP handler thread during
  // CancelPendingConnections() after `client_id` is removed from active sets.
  virtual void OnClientCancelled(std::int64_t client_id)
      RUN_ON_PCP_HANDLER_THREAD() {}

  // Returns a vector of ConnectionInfos generated from a StartOperationResult.
  std::vector<ConnectionInfoVariant> GetConnectionInfoFromResult(
      absl::string_view service_id, StartOperationResult result);

  const SingleThreadExecutor* GetPcpHandlerThread() const
      ABSL_LOCK_RETURNED(serial_executor_) {
    return &serial_executor_;
  }

  void StripOutWifiHotspotMedium(ConnectionInfo& connection_info);

  nearby::analytics::OperationResultWithMedium
  GetOperationResultWithMediumByResultCode(
      ClientProxy* client, location::nearby::proto::connections::Medium medium,
      int update_index,
      location::nearby::proto::connections::OperationResultCode
          operation_result_code,
      location::nearby::proto::connections::ConnectionMode connection_mode =
          location::nearby::proto::connections::ConnectionMode::LEGACY);

  // Test only.
  int GetEndpointLostByMediumAlarmsCount() RUN_ON_PCP_HANDLER_THREAD() {
    NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
    return endpoint_lost_by_medium_alarms_.size();
  }

  // Test only.
  int GetPendingAlarmsCountForTesting() RUN_ON_PCP_HANDLER_THREAD() {
    NEARBY_DCHECK_ON_EXECUTOR(serial_executor_);
    return pending_alarms_.size();
  }

  // Test only.
  void ShutdownSerialExecutorForTesting() { serial_executor_.Shutdown(); }

  Mediums* mediums_;
  EndpointManager* endpoint_manager_;
  EndpointChannelManager* channel_manager_;
  AtomicBoolean stop_{false};

 private:
  struct PendingConnectionInfo {
    PendingConnectionInfo() = default;
    PendingConnectionInfo(PendingConnectionInfo&& other) = default;
    PendingConnectionInfo& operator=(PendingConnectionInfo&&) = default;
    ~PendingConnectionInfo();

    // Passes crypto context that we acquired in DH session for temporary
    // ownership here.
    void SetCryptoContext(std::unique_ptr<securegcm::UKey2Handshake> ukey2);

    // Pass Accept notification to client.
    void LocalEndpointAcceptedConnection(const std::string& endpoint_id,
                                         PayloadListener payload_listener);

    // Pass Reject notification to client.
    void LocalEndpointRejectedConnection(const std::string& endpoint_id);

    // Check for a pending connection to |endpoint_id|.
    bool HasPendingConnectionToEndpoint(const std::string& endpoint_id);

    // Client state tracker to report events to. Never changes. Always valid.
    ClientProxy* client = nullptr;
    // Peer endpoint info, or empty, if not discovered yet. May change.
    ByteArray remote_endpoint_info;
    std::int32_t nonce = 0;
    bool is_incoming = false;
    absl::Time start_time{absl::InfinitePast()};
    // Client callbacks. Always valid.
    ConnectionListener listener;
    ConnectionOptions connection_options;

    // Result of authentication via the DeviceProvider, if available. Only used
    // for `RequestConnectionV3()`.
    AuthenticationStatus authentication_status = AuthenticationStatus::kUnknown;

    // Only set for outgoing connections. If set, we must call
    // result->Set() when connection is established, or rejected.
    std::weak_ptr<Future<Status>> result;

    // Only (possibly) vector for incoming connections.
    std::vector<location::nearby::proto::connections::Medium> supported_mediums;

    // Keep track of a channel before it is registered with the
    // EndpointManager. This reference is held during the handshake phase and
    // passed to the EndpointManager upon successful encryption
    // (OnEncryptionSuccessRunnableV3 or OnEncryptionSuccessRunnable).
    std::shared_ptr<EndpointChannel> channel;

    // Crypto context; initially empty; established first thing after channel
    // creation by running UKey2 session. While it is in progress, we keep track
    // of channel ourselves. Once it is done, we pass channel over to
    // EndpointChannelManager. We keep crypto context until connection is
    // accepted. Crypto context is passed over to channel_manager_ before
    // switching to connected state, where Payload may be exchanged.
    std::unique_ptr<securegcm::UKey2Handshake> ukey2;

    // Used in AnalyticsRecorder for devices connection tracking.
    std::string connection_token;

    // The medium that the connection was established on.
    location::nearby::proto::connections::Medium medium;
  };

  // Associates a ThreadTimer with its owning client ID so per-client alarm
  // operations (StopDiscovery / StopEndpointLostByMediumAlarm /
  // CancelPendingConnections) affect only that client's alarms without
  // disrupting other clients sharing this handler.
  struct PendingAlarm {
    std::int64_t client_id = 0;
    std::unique_ptr<ThreadTimer> timer;
  };

  // @EncryptionRunnerThread
  // Called internally when DH session has negotiated a key successfully.
  void OnEncryptionSuccessImpl(const std::string& endpoint_id,
                               std::unique_ptr<securegcm::UKey2Handshake> ukey2,
                               const std::string& auth_token,
                               const ByteArray& raw_auth_token);

  // @EncryptionRunnerThread
  // Called internally when DH session was not able to negotiate a key.
  void OnEncryptionFailureImpl(const std::string& endpoint_id,
                               EndpointChannel* channel);

  EncryptionRunner::ResultListener GetResultListener(
      std::shared_ptr<EndpointChannel> endpoint_channel);
  EncryptionRunner::ResultListener GetResultListenerV3(
      const NearbyDeviceProvider& device_provider,
      const NearbyDevice& remote_device,
      std::shared_ptr<EndpointChannel> endpoint_channel);

  void OnEncryptionSuccessRunnable(
      const std::string& endpoint_id,
      std::unique_ptr<securegcm::UKey2Handshake> ukey2,
      const std::string& auth_token, const ByteArray& raw_auth_token,
      std::shared_ptr<EndpointChannel> endpoint_channel)
      RUN_ON_PCP_HANDLER_THREAD();
  void OnEncryptionSuccessRunnableV3(
      const NearbyDevice& remote_device,
      std::unique_ptr<::securegcm::UKey2Handshake> ukey2,
      absl::string_view auth_token, const ByteArray& raw_auth_token,
      std::shared_ptr<EndpointChannel> endpoint_channel,
      const NearbyDeviceProvider& device_provider) RUN_ON_PCP_HANDLER_THREAD();
  void OnEncryptionFailureRunnable(
      const std::string& endpoint_id,
      std::shared_ptr<EndpointChannel> endpoint_channel)
      RUN_ON_PCP_HANDLER_THREAD();
  void RegisterDeviceAfterEncryptionSuccess(
      std::string_view endpoint_id,
      std::unique_ptr<::securegcm::UKey2Handshake> ukey2,
      std::string_view auth_token, const ByteArray& raw_auth_token,
      BasePcpHandler::PendingConnectionInfo& pending_connection_info)
      RUN_ON_PCP_HANDLER_THREAD();

  static Exception WriteConnectionRequestFrame(
      NearbyDevice::Type device_type, absl::string_view device_proto_bytes,
      const ConnectionInfo& conection_info, EndpointChannel* endpoint_channel);

  // This timeout should be at least as long as the Android GMSCore's timeout
  // for initWifiInfo, which is currently 5 seconds.
  // https://source.corp.google.com/piper///depot/google3/googledata/experiments/mobile/gmscore/nearby/features/connections_config.gcl;bpv=1;bpt=1;l=1187?gsn=connection_request_read_timeout_millis&gs=KYTHE%3A%2F%2Fkythe%3A%2F%2Fgoogle3%3Flang%3Dgcl%3Fpath%3Dgoogledata%2Fexperiments%2Fmobile%2Fgmscore%2Fnearby%2Ffeatures%2Fconnections_config.gcl%23IDENTIFIER%253AConnectionsConfig.connection_request_read_timeout_millis.
  static constexpr absl::Duration kConnectionRequestReadTimeout =
      absl::Seconds(5);
  static constexpr absl::Duration kRejectedConnectionCloseDelay =
      absl::Seconds(2);

  // Returns true if the new endpoint is preferred over the old endpoint.
  bool IsPreferred(const BasePcpHandler::DiscoveredEndpoint& new_endpoint,
                   const BasePcpHandler::DiscoveredEndpoint& old_endpoint);

  // Returns true if the incoming connection should be killed. This only
  // happens when an incoming connection arrives while we have an outgoing
  // connection to the same endpoint and we need to stop one connection.
  bool BreakTie(ClientProxy* client, const std::string& endpoint_id,
                std::int32_t incoming_nonce, EndpointChannel* channel)
      RUN_ON_PCP_HANDLER_THREAD();
  // We're not sure how far our outgoing connection has gotten. We may (or may
  // not) have called ClientProxy::OnConnectionInitiated. Therefore, we'll
  // call both preInit and preResult failures.
  void ProcessTieBreakLoss(ClientProxy* client, const std::string& endpoint_id,
                           PendingConnectionInfo* pending_connection_info)
      RUN_ON_PCP_HANDLER_THREAD();

  // Returns true if the bluetooth endpoint based on remote bluetooth mac
  // address is created and appended into discovered_endpoints_ with key
  // endpoint_id.
  bool AppendRemoteBluetoothMacAddressEndpoint(
      const std::string& endpoint_id, MacAddress remote_bluetooth_mac_address,
      const DiscoveryOptions& local_discovery_options)
      RUN_ON_PCP_HANDLER_THREAD()
          ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  Status VerifyConnectionRequest(const std::string& endpoint_id,
                                 ClientProxy* client)
      RUN_ON_PCP_HANDLER_THREAD();

  // Returns true if the webrtc endpoint is created and appended into
  // discovered_endpoints_ with key endpoint_id.
  bool AppendWebRTCEndpoint(const std::string& endpoint_id,
                            const DiscoveryOptions& local_discovery_options)
      RUN_ON_PCP_HANDLER_THREAD()
          ABSL_LOCKS_EXCLUDED(discovered_endpoint_mutex_);

  void ProcessPreConnectionInitiationFailure(
      ClientProxy* client, Medium medium, const std::string& endpoint_id,
      EndpointChannel* channel, bool is_incoming, bool log_failure,
      absl::Time start_time, Status status,
      location::nearby::proto::connections::OperationResultCode
          operation_result_code,
      Future<Status>* result) RUN_ON_PCP_HANDLER_THREAD();
  void ProcessPreConnectionResultFailure(ClientProxy* client,
                                         const std::string& endpoint_id,
                                         bool should_call_disconnect_endpoint,
                                         const DisconnectionReason& reason)
      RUN_ON_PCP_HANDLER_THREAD();

  // Called when either side accepts/rejects the connection, but only takes
  // effect after both have accepted or one side has rejected.
  //
  // NOTE: We also take in a 'can_close_immediately' variable. This is because
  // any writes in transit are dropped when we close. To avoid having a reject
  // write being dropped (which causes the other side to report
  // onResult(DISCONNECTED) instead of onResult(REJECTED)), we delay our
  // close. If the other side behaves properly, we shouldn't even see the
  // delay (because they will also close the connection).
  void EvaluateConnectionResult(ClientProxy* client,
                                const std::string& endpoint_id,
                                bool can_close_immediately)
      RUN_ON_PCP_HANDLER_THREAD();

  ExceptionOr<location::nearby::connections::OfflineFrame>
  ReadConnectionRequestFrame(EndpointChannel* channel);

  static void LogConnectionAttemptFailure(
      ClientProxy* client, Medium medium, const std::string& endpoint_id,
      bool is_incoming, absl::Time start_time,
      EndpointChannel* endpoint_channel,
      location::nearby::proto::connections::OperationResultCode
          operation_result_code);

  static void LogConnectionAttemptSuccess(
      const std::string& endpoint_id,
      const PendingConnectionInfo& pending_connection_info);

  // Returns true if the client cancels the operation in progress through the
  // endpoint id. This is done by CancellationFlag.
  static bool Cancelled(ClientProxy* client, const std::string& endpoint_id);

  Status WaitForResult(const std::string& method_name, std::int64_t client_id,
                       Future<Status>* future);
  bool MediumSupportedByClientOptions(
      const location::nearby::proto::connections::Medium& medium,
      const ConnectionOptions& connection_options) const;
  std::vector<location::nearby::proto::connections::Medium>
  GetSupportedConnectionMediumsByPriority(
      const ConnectionOptions& local_connection_option);
  std::string GetStringValueOfSupportedMediums(
      const ConnectionOptions& connection_options) const;
  std::string GetStringValueOfSupportedMediums(
      const AdvertisingOptions& advertising_options) const;
  std::string GetStringValueOfSupportedMediums(
      const DiscoveryOptions& discovery_options) const;
  void StripOutUnavailableMediums(AdvertisingOptions& advertising_options);
  void StripOutUnavailableMediums(DiscoveryOptions& discovery_options);

  // The endpoint id in high visibility mode is stable for 30 seconds, while in
  // low visibility mode it always rotates. We assume a client is trying to
  // rotate endpoint id when the advertising options is "low power" (3P) or
  // "disable Bluetooth classic" (1P).
  bool ShouldEnterHighVisibilityMode(
      const AdvertisingOptions& advertising_options);

  // Below cases should enter stable endpoint id mode:
  // 1. When use stable endpoint id returns true.
  // 2. When low power returns false.
  // 3. Other cases return true.
  bool ShouldEnterStableEndpointIdMode(
      const AdvertisingOptions& advertising_options);

  // Returns the intersection of supported mediums based on the mediums reported
  // by the remote client and the local client's advertising options.
  BooleanMediumSelector ComputeIntersectionOfSupportedMediums(
      const PendingConnectionInfo& pending_connection_info);

  void OptionsAllowed(const BooleanMediumSelector& allowed,
                      std::ostringstream& result) const;

  void CancelEndpointLostByMediumAlarms(std::int64_t client_id)
      RUN_ON_PCP_HANDLER_THREAD();

  AtomicBoolean closed_{false};
  ScheduledExecutor alarm_executor_;
  SingleThreadExecutor serial_executor_;
  absl::Mutex discovered_endpoint_mutex_;

  // A map of endpoint id -> PendingConnectionInfo. Entries in this map imply
  // that there is an active connection to the endpoint and we're waiting for
  // both sides to accept before allowing payloads through. Once the fate of
  // the connection is decided (either accepted or rejected), it should be
  // removed from this map.
  absl::flat_hash_map<std::string, PendingConnectionInfo> pending_connections_
      ABSL_GUARDED_BY(GetPcpHandlerThread());
  // A map of endpoint id -> DiscoveredEndpoint.
  absl::btree_multimap<std::string, std::shared_ptr<DiscoveredEndpoint>>
      discovered_endpoints_ ABSL_GUARDED_BY(discovered_endpoint_mutex_);
  // A map of endpoint id -> alarm. These alarms delay closing the
  // EndpointChannel to give the other side enough time to read the rejection
  // message. It's expected that the other side will close the connection
  // after reading the message (in which case, this alarm should be cancelled
  // as it's no longer needed), but this alarm is the fallback in case that
  // doesn't happen.
  absl::flat_hash_map<std::string, PendingAlarm> pending_alarms_
      ABSL_GUARDED_BY(GetPcpHandlerThread());

  // The active ClientProxy's connection lifecycle listener. Non-null while
  // advertising.
  ConnectionListener advertising_listener_
      ABSL_GUARDED_BY(GetPcpHandlerThread());

  // Mapping from endpoint_id -> PendingAlarm (ThreadTimer) for triggering
  // endpoint loss while discovery options are updated.
  absl::flat_hash_map<std::string, PendingAlarm> endpoint_lost_by_medium_alarms_
      ABSL_GUARDED_BY(GetPcpHandlerThread());

  // Client IDs currently advertising, listening for incoming connections, or
  // discovering on this handler. Checked by async medium callbacks before
  // dereferencing a captured `ClientProxy*`.
  absl::flat_hash_set<std::int64_t> active_advertising_client_ids_
      ABSL_GUARDED_BY(GetPcpHandlerThread());
  absl::flat_hash_set<std::int64_t> active_listening_client_ids_
      ABSL_GUARDED_BY(GetPcpHandlerThread());
  absl::flat_hash_set<std::int64_t> active_discovering_client_ids_
      ABSL_GUARDED_BY(GetPcpHandlerThread());

  Pcp pcp_;
  Strategy strategy_{PcpToStrategy(pcp_)};
  EncryptionRunner encryption_runner_;
  BwuManager* bwu_manager_;
};

}  // namespace connections
}  // namespace nearby

#endif  // CORE_INTERNAL_BASE_PCP_HANDLER_H_
