// Copyright 2025 Google LLC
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

#import "internal/platform/implementation/apple/ble_medium.h"

#import <CoreBluetooth/CoreBluetooth.h>
#import <XCTest/XCTest.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#import "internal/platform/implementation/apple/Flags/GNCFeatureFlags.h"
#import "internal/platform/implementation/apple/Mediums/BLE/GNCBLEMedium.h"
#import "internal/platform/implementation/apple/Mediums/BLE/GNCPeripheral.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Central/GNSCentralManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Central/GNSCentralPeerManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Peripheral/GNSPeripheralManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Peripheral/GNSPeripheralServiceManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Shared/GNSSocket.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCBLEMedium+Testing.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakeBLEGATTServer.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakeBLEMedium.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakeCentralManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakePeripheral.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakePeripheralManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakeSocket.h"
#include "internal/platform/implementation/apple/ble_utils.h"
#include "internal/platform/implementation/ble.h"
#import "third_party/objective_c/ocmock/v3/Source/OCMock/OCMock.h"

namespace nearby {
namespace apple {

class BleMediumPeer {
 public:
  static void SetPeripheralManagerFactory(BleMedium *ble_medium,
                                          BleMedium::PeripheralManagerFactory factory) {
    ble_medium->peripheral_manager_factory_ = std::move(factory);
  }
  static void SetCentralManagerFactory(BleMedium *ble_medium,
                                       BleMedium::CentralManagerFactory factory) {
    ble_medium->central_manager_factory_ = std::move(factory);
  }
  static GNSPeripheralServiceManager *GetSocketPeripheralServiceManager(BleMedium *ble_medium) {
    return ble_medium->socketPeripheralServiceManager_;
  }
};

}  // namespace apple
}  // namespace nearby

// TODO(b/293336684): Add tests for Weave sockets, AdvertisementFoundHandler, and more edge cases.

static NSString *const kTestServiceUUIDString = @"0000FE2C-0000-1000-8000-00805F9B34FB";
static const char *const kTestServiceID = "TestServiceID";

@interface GNCBLEMediumCPPTest : XCTestCase
@end

@implementation GNCBLEMediumCPPTest {
  GNCFakeBLEMedium *_fakeGNCBLEMedium;
  std::unique_ptr<nearby::apple::BleMedium> _medium;
}

- (void)setUp {
  [super setUp];
  GNCFakeCentralManager *fakeCentralManager = [[GNCFakeCentralManager alloc] init];
  GNCFakePeripheralManager *fakePeripheralManager = [[GNCFakePeripheralManager alloc] init];
  _fakeGNCBLEMedium = [[GNCFakeBLEMedium alloc] initWithCentralManager:fakeCentralManager
                                                     peripheralManager:fakePeripheralManager
                                                                 queue:dispatch_get_main_queue()];
  _medium = std::make_unique<nearby::apple::BleMedium>((GNCBLEMedium *)_fakeGNCBLEMedium);
}

- (void)tearDown {
  [super tearDown];
}

- (void)testOpenServerSocket_UsesFactoryForInitialization {
  __block BOOL factoryWasCalled = NO;
  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });

  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    factoryWasCalled = YES;
    return mockPeripheralManager;
  });

  // This call should trigger the factory inside BleMedium.
  auto server_socket = _medium->OpenServerSocket(kTestServiceID);

  XCTAssertTrue(factoryWasCalled, @"BleMedium should have requested the manager from the factory.");
  XCTAssertNotEqual(server_socket.get(), nullptr);
}

#pragma mark - Advertising Tests

- (void)testStartAdvertising_Success {
  nearby::api::ble::BleAdvertisementData advertising_data;
  nearby::api::ble::AdvertiseParameters advertise_set_parameters;

  bool result = _medium->StartAdvertising(advertising_data, advertise_set_parameters);

  XCTAssertTrue(result);
}

- (void)testStartAdvertising_Failure {
  nearby::api::ble::BleAdvertisementData advertising_data;
  nearby::api::ble::AdvertiseParameters advertise_set_parameters;
  _fakeGNCBLEMedium.startAdvertisingError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  bool result = _medium->StartAdvertising(advertising_data, advertise_set_parameters);

  XCTAssertFalse(result);
}

- (void)testStopAdvertising_Success {
  bool result = _medium->StopAdvertising();

  XCTAssertTrue(result);
}

- (void)testStopAdvertising_Failure {
  _fakeGNCBLEMedium.stopAdvertisingError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  bool result = _medium->StopAdvertising();

  XCTAssertFalse(result);
}

- (void)testStartAdvertisingAsync_Success {
  nearby::api::ble::BleAdvertisementData advertising_data;
  nearby::api::ble::AdvertiseParameters advertise_set_parameters;
  XCTestExpectation *expectation = [self expectationWithDescription:@"Advertising started"];
  nearby::api::ble::BleMedium::AdvertisingCallback callback = {
      .start_advertising_result = std::function<void(absl::Status)>(^(absl::Status status) {
        XCTAssertTrue(status.ok());
        [expectation fulfill];
      }),
  };

  auto session =
      _medium->StartAdvertising(advertising_data, advertise_set_parameters, std::move(callback));

  XCTAssertNotEqual(session.get(), nullptr);
  [self waitForExpectations:@[ expectation ] timeout:1.0];
}

- (void)testStartAdvertisingAsync_Failure {
  nearby::api::ble::BleAdvertisementData advertising_data;
  nearby::api::ble::AdvertiseParameters advertise_set_parameters;
  _fakeGNCBLEMedium.startAdvertisingError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];
  XCTestExpectation *expectation = [self expectationWithDescription:@"Advertising failed to start"];
  nearby::api::ble::BleMedium::AdvertisingCallback callback = {
      .start_advertising_result = std::function<void(absl::Status)>(^(absl::Status status) {
        XCTAssertFalse(status.ok());
        [expectation fulfill];
      }),
  };

  auto session =
      _medium->StartAdvertising(advertising_data, advertise_set_parameters, std::move(callback));

  XCTAssertNotEqual(session.get(), nullptr);
  [self waitForExpectations:@[ expectation ] timeout:1.0];
}

#pragma mark - Scanning Tests

- (void)testStartScanning_Success {
  nearby::Uuid service_uuid(0, 0);
  nearby::api::ble::TxPowerLevel tx_power_level = nearby::api::ble::TxPowerLevel::kUltraLow;

  auto session = _medium->StartScanning(service_uuid, tx_power_level,
                                        nearby::api::ble::BleMedium::ScanningCallback{});

  XCTAssertNotEqual(session.get(), nullptr);
}

- (void)testStartScanning_Failure {
  nearby::Uuid service_uuid(0, 0);
  nearby::api::ble::TxPowerLevel tx_power_level = nearby::api::ble::TxPowerLevel::kUltraLow;
  _fakeGNCBLEMedium.startScanningError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  auto session = _medium->StartScanning(service_uuid, tx_power_level,
                                        nearby::api::ble::BleMedium::ScanningCallback{});

  XCTAssertEqual(session.get(), nullptr);
}

- (void)testStartMultipleServicesScanning_Success {
  std::vector<nearby::Uuid> service_uuids = {nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB)};
  nearby::api::ble::TxPowerLevel tx_power_level = nearby::api::ble::TxPowerLevel::kUltraLow;

  bool result = _medium->StartMultipleServicesScanning(service_uuids, tx_power_level, {});

  XCTAssertTrue(result);
}

- (void)testStartMultipleServicesScanning_Failure {
  std::vector<nearby::Uuid> service_uuids = {nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB)};
  nearby::api::ble::TxPowerLevel tx_power_level = nearby::api::ble::TxPowerLevel::kUltraLow;
  _fakeGNCBLEMedium.startScanningError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  bool result = _medium->StartMultipleServicesScanning(service_uuids, tx_power_level, {});

  XCTAssertFalse(result);
}

- (void)testStopScanning_Success {
  bool result = _medium->StopScanning();

  XCTAssertTrue(result);
}

- (void)testStopScanning_Failure {
  _fakeGNCBLEMedium.stopScanningError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  bool result = _medium->StopScanning();

  XCTAssertFalse(result);
}

- (void)testPauseResumeScanning_Success {
  XCTAssertTrue(_medium->PauseMediumScanning());
  XCTAssertTrue(_medium->ResumeMediumScanning());
}

- (void)testPauseResumeScanning_Failure {
  _fakeGNCBLEMedium.stopScanningError = [NSError errorWithDomain:@"test" code:1 userInfo:nil];
  XCTAssertFalse(_medium->PauseMediumScanning());

  _fakeGNCBLEMedium.resumeScanningError = [NSError errorWithDomain:@"test" code:2 userInfo:nil];
  XCTAssertFalse(_medium->ResumeMediumScanning());
}

// TODO(b/293336684): Add tests for async StartScanning.

#pragma mark - GATT Server Tests

- (void)testStartGattServer_Success {
  GNCFakePeripheralManager *fakePeripheralManager = [[GNCFakePeripheralManager alloc] init];
  _fakeGNCBLEMedium.fakeGATTServer =
      [[GNCFakeBLEGATTServer alloc] initWithPeripheralManager:fakePeripheralManager queue:nil];
  auto gatt_server = _medium->StartGattServer({});

  XCTAssertNotEqual(gatt_server.get(), nullptr);
}

- (void)testStartGattServer_Failure {
  _fakeGNCBLEMedium.startGATTServerError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  auto gatt_server = _medium->StartGattServer({});

  XCTAssertEqual(gatt_server.get(), nullptr);
}

#pragma mark - GATT Client Tests

- (void)testConnectToGattServer_PeripheralNotFound {
  auto gatt_client =
      _medium->ConnectToGattServer(99999, nearby::api::ble::TxPowerLevel::kUltraLow, {});

  XCTAssertEqual(gatt_client.get(), nullptr);
}

- (void)testConnectToGattServer_Success {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];

  auto gatt_client = _medium->ConnectToGattServer(fakePeripheral.identifier.hash,
                                                  nearby::api::ble::TxPowerLevel::kUltraLow, {});

  XCTAssertNotEqual(gatt_client.get(), nullptr);
}

- (void)testConnectToGattServer_Failure {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];
  _fakeGNCBLEMedium.connectToGATTServerError = [NSError errorWithDomain:@"test"
                                                                   code:0
                                                               userInfo:nil];

  auto gatt_client = _medium->ConnectToGattServer(fakePeripheral.identifier.hash,
                                                  nearby::api::ble::TxPowerLevel::kUltraLow, {});

  XCTAssertEqual(gatt_client.get(), nullptr);
}

#pragma mark - L2CAP Server Tests

- (void)testOpenL2capServerSocket_Success {
  _fakeGNCBLEMedium.fakePSM = 123;

  auto l2cap_server = _medium->OpenL2capServerSocket(kTestServiceID);

  XCTAssertNotEqual(l2cap_server.get(), nullptr);
  // XCTAssertEqual(l2cap_server->GetPSM(), 123); // Needs friend class or accessor
}

- (void)testOpenL2capServerSocket_Failure {
  _fakeGNCBLEMedium.openL2CAPServerSocketError = [NSError errorWithDomain:@"test"
                                                                     code:0
                                                                 userInfo:nil];

  auto l2cap_server = _medium->OpenL2capServerSocket(kTestServiceID);

  XCTAssertEqual(l2cap_server.get(), nullptr);
}

#pragma mark - L2CAP Client Tests

- (void)testConnectOverL2cap_NotFound {
  auto l2cap_socket = _medium->ConnectOverL2cap(
      123, kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow, 99999, nullptr);

  XCTAssertEqual(l2cap_socket.get(), nullptr);
}

- (void)testConnectOverL2cap_OpenChannelError {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];
  _fakeGNCBLEMedium.openL2CAPChannelError = [NSError errorWithDomain:@"test" code:0 userInfo:nil];

  auto l2cap_socket =
      _medium->ConnectOverL2cap(123, kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow,
                                fakePeripheral.identifier.hash, nullptr);

  XCTAssertEqual(l2cap_socket.get(), nullptr);
}

- (void)testConnectOverL2cap_Timeout {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];
  _fakeGNCBLEMedium.openL2CAPChannelShouldComplete = NO;

  auto l2cap_socket =
      _medium->ConnectOverL2cap(123, kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow,
                                fakePeripheral.identifier.hash, nullptr);

  XCTAssertEqual(l2cap_socket.get(), nullptr);
}

- (void)testConnectOverL2cap_NilStreamWithoutError {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];

  _fakeGNCBLEMedium.fakeL2CAPStream = nil;
  _fakeGNCBLEMedium.openL2CAPChannelError = nil;

  for (NSNumber *refactorEnabled in @[ @NO, @YES ]) {
    id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
    OCMStub([mockFeatureFlags refactorBleL2capEnabled]).andReturn(refactorEnabled.boolValue);

    auto l2cap_socket =
        _medium->ConnectOverL2cap(123, kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow,
                                  fakePeripheral.identifier.hash, nullptr);

    XCTAssertEqual(l2cap_socket.get(), nullptr);
    [mockFeatureFlags stopMocking];
  }
}

#pragma mark - Connect Tests

- (void)testConnect_PeripheralNotFound {
  auto socket =
      _medium->Connect(kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow, 99999, nullptr);

  XCTAssertEqual(socket.get(), nullptr);
}

- (void)testConnect_CentralPeerNotFound {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];

  id mockCentralManager = OCMClassMock([GNSCentralManager class]);
  OCMStub([mockCentralManager retrieveCentralPeerWithIdentifier:fakePeripheral.identifier])
      .andReturn(nil);
  nearby::apple::BleMediumPeer::SetCentralManagerFactory(_medium.get(), ^(CBUUID *uuid) {
    return mockCentralManager;
  });

  auto socket = _medium->Connect(kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow,
                                 fakePeripheral.identifier.hash, nullptr);

  XCTAssertEqual(socket.get(), nullptr);
}

- (void)testConnect_SocketError {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];

  id mockCentralPeerManager = OCMClassMock([GNSCentralPeerManager class]);
  OCMStub([mockCentralPeerManager socketWithPairingCharacteristic:NO completion:[OCMArg any]])
      .andDo(^(GNSCentralPeerManager *localSelf, BOOL pairing,
               void (^completion)(GNSSocket *socket, NSError *error)) {
        completion(nil, [NSError errorWithDomain:@"test" code:0 userInfo:nil]);
      });

  id mockCentralManager = OCMClassMock([GNSCentralManager class]);
  OCMStub([mockCentralManager retrieveCentralPeerWithIdentifier:fakePeripheral.identifier])
      .andReturn(mockCentralPeerManager);
  nearby::apple::BleMediumPeer::SetCentralManagerFactory(_medium.get(), ^(CBUUID *uuid) {
    return mockCentralManager;
  });

  auto socket = _medium->Connect(kTestServiceID, nearby::api::ble::TxPowerLevel::kUltraLow,
                                 fakePeripheral.identifier.hash, nullptr);

  XCTAssertEqual(socket.get(), nullptr);
}

#pragma mark - Server Socket Tests

- (void)testOpenServerSocket_Success_LegacyPath {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(NO);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });
  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);

  XCTAssertNotEqual(server_socket.get(), nullptr);

  GNSPeripheralServiceManager *serviceManager =
      nearby::apple::BleMediumPeer::GetSocketPeripheralServiceManager(_medium.get());
  XCTAssertNotNil(serviceManager);
}

- (void)testOpenServerSocket_Success_OptimizedPath {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(YES);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });
  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);

  XCTAssertNotEqual(server_socket.get(), nullptr);

  GNSPeripheralServiceManager *serviceManager =
      nearby::apple::BleMediumPeer::GetSocketPeripheralServiceManager(_medium.get());
  XCTAssertNotNil(serviceManager);
}

- (void)testOpenServerSocket_OptimizedPath_AcceptSocketAfterClose {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(YES);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });
  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);
  XCTAssertNotEqual(server_socket.get(), nullptr);
  __block BOOL (^capturedHandler)(GNSSocket *) = nil;
  id mockServiceManagerClass = OCMClassMock([GNSPeripheralServiceManager class]);
  OCMStub([mockServiceManagerClass alloc]).andReturn(mockServiceManagerClass);
  OCMStub([mockServiceManagerClass initWithBleServiceUUID:[OCMArg any]
                                 addPairingCharacteristic:NO
                                shouldAcceptSocketHandler:[OCMArg any]])
      .andDo(^(NSInvocation *invocation) {
        BOOL (^handler)(GNSSocket *);
        [invocation getArgument:&handler atIndex:4];
        capturedHandler = handler;
      })
      .andReturn(mockServiceManagerClass);

  auto server_socket_for_handler_capture = _medium->OpenServerSocket(kTestServiceID);
  XCTAssertNotEqual(server_socket_for_handler_capture.get(), nullptr);
  XCTAssertNotNil(capturedHandler);

  // Invoke the shouldAcceptSocketHandler with a fake socket.
  GNCFakeSocket *fakeSocket = [[GNCFakeSocket alloc] init];
  BOOL result = capturedHandler((GNSSocket *)fakeSocket);
  XCTAssertTrue(result);

  // Close the server_socket. This triggers the close notifier, setting server_socket_ptr_ to null.
  server_socket_for_handler_capture->Close();

  // Now simulate the connection completing. It should safely ignore the connection because
  // server_socket_ptr_ is null, preventing use-after-free or deadlocks.
  [fakeSocket simulateSocketDidConnect];

  // Since we use dispatch_async internally for connection callback, give it a small amount of time
  // to process so we know it didn't crash.
  XCTestExpectation *expectation2 = [self expectationWithDescription:@"Wait for async execution"];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.1 * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{
                   [expectation2 fulfill];
                 });
  [self waitForExpectations:@[ expectation2 ] timeout:1.0];
}

- (void)testOpenServerSocket_Failure {
  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion([NSError errorWithDomain:@"test" code:0 userInfo:nil]);
      });
  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);

  XCTAssertEqual(server_socket.get(), nullptr);
}

- (void)testOpenServerSocket_Timeout {
  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)){
          // Do not call completion to simulate timeout.
      });
  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);

  XCTAssertEqual(server_socket.get(), nullptr);
  OCMVerify([mockPeripheralManager stop]);
}

- (void)testOpenServerSocket_Cleanup_InitialState {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(YES);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);

  __block BOOL added = NO;
  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        added = YES;
        completion(nil);
      });

  __block BOOL removed = NO;
  OCMStub([mockPeripheralManager removePeripheralServiceManagerForServiceUUID:[OCMArg any]
                                                  bleServiceRemovedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, CBUUID *serviceUUID,
               void (^completion)(NSError *error)) {
        removed = YES;
        completion(nil);
      });

  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  // Open the server socket.
  auto server_socket = _medium->OpenServerSocket(kTestServiceID);
  XCTAssertNotEqual(server_socket.get(), nullptr);
  XCTAssertTrue(added);
  XCTAssertFalse(removed);

  server_socket->Close();
}

- (void)testOpenServerSocket_Cleanup_AcceptConnection {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(YES);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);

  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });

  __block BOOL removed = NO;
  OCMStub([mockPeripheralManager removePeripheralServiceManagerForServiceUUID:[OCMArg any]
                                                  bleServiceRemovedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, CBUUID *serviceUUID,
               void (^completion)(NSError *error)) {
        removed = YES;
        completion(nil);
      });

  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  __block BOOL (^capturedHandler)(GNSSocket *) = nil;
  id mockServiceManagerClass = OCMClassMock([GNSPeripheralServiceManager class]);
  OCMStub([mockServiceManagerClass alloc]).andReturn(mockServiceManagerClass);
  OCMStub([mockServiceManagerClass initWithBleServiceUUID:[OCMArg any]
                                 addPairingCharacteristic:NO
                                shouldAcceptSocketHandler:[OCMArg any]])
      .andDo(^(NSInvocation *invocation) {
        BOOL (^handler)(GNSSocket *);
        [invocation getArgument:&handler atIndex:4];
        capturedHandler = handler;
      })
      .andReturn(mockServiceManagerClass);

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);
  XCTAssertNotEqual(server_socket.get(), nullptr);
  XCTAssertNotNil(capturedHandler);

  // Simulate connection accepted -> client socket is created.
  GNCFakeSocket *fakeSocket = [[GNCFakeSocket alloc] init];
  BOOL result = capturedHandler((GNSSocket *)fakeSocket);
  XCTAssertTrue(result);

  XCTAssertFalse(removed);  // Accepting socket shouldn't remove service manager.

  server_socket->Close();
}

- (void)testOpenServerSocket_Cleanup_CloseClientSocket {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(YES);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);

  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });

  __block BOOL removed = NO;
  OCMStub([mockPeripheralManager removePeripheralServiceManagerForServiceUUID:[OCMArg any]
                                                  bleServiceRemovedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, CBUUID *serviceUUID,
               void (^completion)(NSError *error)) {
        removed = YES;
        completion(nil);
      });

  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  __block BOOL (^capturedHandler)(GNSSocket *) = nil;
  id mockServiceManagerClass = OCMClassMock([GNSPeripheralServiceManager class]);
  OCMStub([mockServiceManagerClass alloc]).andReturn(mockServiceManagerClass);
  OCMStub([mockServiceManagerClass initWithBleServiceUUID:[OCMArg any]
                                 addPairingCharacteristic:NO
                                shouldAcceptSocketHandler:[OCMArg any]])
      .andDo(^(NSInvocation *invocation) {
        BOOL (^handler)(GNSSocket *);
        [invocation getArgument:&handler atIndex:4];
        capturedHandler = handler;
      })
      .andReturn(mockServiceManagerClass);

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);
  XCTAssertNotEqual(server_socket.get(), nullptr);

  GNCFakeSocket *fakeSocket = [[GNCFakeSocket alloc] init];
  capturedHandler((GNSSocket *)fakeSocket);
  [fakeSocket simulateSocketDidConnect];

  __block std::unique_ptr<nearby::api::ble::BleSocket> client_socket = nullptr;
  XCTestExpectation *acceptExpectation = [self expectationWithDescription:@"Accept connection"];
  nearby::api::ble::BleServerSocket *raw_server_socket = server_socket.get();
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
    client_socket = raw_server_socket->Accept();
    [acceptExpectation fulfill];
  });

  [self waitForExpectations:@[ acceptExpectation ] timeout:1.0];
  XCTAssertTrue(client_socket != nullptr);

  // Close the client socket.
  client_socket->Close();

  // Wait a bit for any async callbacks
  XCTestExpectation *expectation2 = [self expectationWithDescription:@"Wait after client close"];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.1 * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{
                   [expectation2 fulfill];
                 });
  [self waitForExpectations:@[ expectation2 ] timeout:1.0];

  XCTAssertFalse(removed);  // Closing client socket shouldn't remove service manager!

  server_socket->Close();
}

- (void)testOpenServerSocket_Cleanup_CloseServerSocket {
  id mockFeatureFlags = OCMClassMock([GNCFeatureFlags class]);
  OCMStub([mockFeatureFlags fixBleServerSocketDeadlockEnabled]).andReturn(YES);

  id mockPeripheralManager = OCMClassMock([GNSPeripheralManager class]);

  OCMStub([mockPeripheralManager addPeripheralServiceManager:[OCMArg any]
                                   bleServiceAddedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, GNSPeripheralServiceManager *manager,
               void (^completion)(NSError *error)) {
        completion(nil);
      });

  __block BOOL removed = NO;
  OCMStub([mockPeripheralManager removePeripheralServiceManagerForServiceUUID:[OCMArg any]
                                                  bleServiceRemovedCompletion:[OCMArg any]])
      .andDo(^(GNSPeripheralManager *localSelf, CBUUID *serviceUUID,
               void (^completion)(NSError *error)) {
        removed = YES;
        completion(nil);
      });

  nearby::apple::BleMediumPeer::SetPeripheralManagerFactory(_medium.get(), ^() {
    return mockPeripheralManager;
  });

  __block BOOL (^capturedHandler)(GNSSocket *) = nil;
  id mockServiceManagerClass = OCMClassMock([GNSPeripheralServiceManager class]);
  OCMStub([mockServiceManagerClass alloc]).andReturn(mockServiceManagerClass);
  OCMStub([mockServiceManagerClass initWithBleServiceUUID:[OCMArg any]
                                 addPairingCharacteristic:NO
                                shouldAcceptSocketHandler:[OCMArg any]])
      .andDo(^(NSInvocation *invocation) {
        BOOL (^handler)(GNSSocket *);
        [invocation getArgument:&handler atIndex:4];
        capturedHandler = handler;
      })
      .andReturn(mockServiceManagerClass);

  auto server_socket = _medium->OpenServerSocket(kTestServiceID);
  XCTAssertNotEqual(server_socket.get(), nullptr);

  GNCFakeSocket *fakeSocket = [[GNCFakeSocket alloc] init];
  capturedHandler((GNSSocket *)fakeSocket);
  [fakeSocket simulateSocketDidConnect];

  __block std::unique_ptr<nearby::api::ble::BleSocket> client_socket = nullptr;
  XCTestExpectation *acceptExpectation = [self expectationWithDescription:@"Accept connection"];
  nearby::api::ble::BleServerSocket *raw_server_socket = server_socket.get();
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
    client_socket = raw_server_socket->Accept();
    [acceptExpectation fulfill];
  });

  [self waitForExpectations:@[ acceptExpectation ] timeout:1.0];

  // Close the server socket.
  server_socket->Close();

  // Wait a bit for any async callbacks
  XCTestExpectation *expectation3 = [self expectationWithDescription:@"Wait after server close"];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.1 * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{
                   [expectation3 fulfill];
                 });
  [self waitForExpectations:@[ expectation3 ] timeout:1.0];

  XCTAssertTrue(removed);  // Closing server socket MUST remove service manager!
}

#pragma mark - Other Tests

- (void)testIsExtendedAdvertisementsAvailable {
  XCTAssertFalse(_medium->IsExtendedAdvertisementsAvailable());
}

- (void)testRetrieveBlePeripheralIdFromNativeId {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};
  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback should be called."];
  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [expectation](nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
                        const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation ] timeout:1.0];

  // Test with a known UUID
  std::optional<nearby::api::ble::BlePeripheral::UniqueId> result1 =
      _medium->RetrieveBlePeripheralIdFromNativeId(
          [fakePeripheral.identifier.UUIDString UTF8String]);
  XCTAssertTrue(result1.has_value());
  XCTAssertEqual(result1.value(), fakePeripheral.identifier.hash);

  // Test with an unknown but valid UUID
  NSString *unknownUUIDString = [[NSUUID alloc] init].UUIDString;
  std::optional<nearby::api::ble::BlePeripheral::UniqueId> result2 =
      _medium->RetrieveBlePeripheralIdFromNativeId([unknownUUIDString UTF8String]);
  XCTAssertFalse(result2.has_value());

  std::optional<nearby::api::ble::BlePeripheral::UniqueId> result3 =
      _medium->RetrieveBlePeripheralIdFromNativeId("invalid-uuid-string");
  XCTAssertFalse(result3.has_value());
}

#pragma mark - HandleAdvertisementFound Tests

- (void)testHandleAdvertisementFound_NewPeripheral {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};

  XCTestExpectation *expectation =
      [self expectationWithDescription:@"Advertisement found callback"];

  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          ^(nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
            const nearby::api::ble::BleAdvertisementData &advertisement) {
            XCTAssertEqual(peripheral_id, fakePeripheral.identifier.hash);
            XCTAssertEqual(advertisement.service_data.size(), 1);
            CBUUID *serviceUUID =
                nearby::apple::CBUUID128FromCPP(advertisement.service_data.begin()->first);
            XCTAssertEqualObjects(serviceUUID.UUIDString, kTestServiceUUIDString);
            [expectation fulfill];
          })};

  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));

  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }

  [self waitForExpectations:@[ expectation ] timeout:1.0];
}

- (void)testHandleAdvertisementFound_KnownPeripheral_NewData {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData1 =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test1" length:5]};
  NSDictionary<CBUUID *, NSData *> *serviceData2 =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test2" length:5]};

  XCTestExpectation *expectation1 = [self expectationWithDescription:@"Callback 1"];
  nearby::api::ble::BleMedium::ScanCallback callback1 = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          ^(nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
            const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation1 fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback1));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData1);
  }
  [self waitForExpectations:@[ expectation1 ] timeout:1.0];

  XCTestExpectation *expectation2 = [self expectationWithDescription:@"Callback 2"];
  nearby::api::ble::BleMedium::ScanCallback callback2 = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          ^(nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
            const nearby::api::ble::BleAdvertisementData &advertisement) {
            XCTAssertEqual(peripheral_id, fakePeripheral.identifier.hash);
            XCTAssertEqual(advertisement.service_data.size(), 1);
            CBUUID *serviceUUID =
                nearby::apple::CBUUID128FromCPP(advertisement.service_data.begin()->first);
            XCTAssertEqualObjects(serviceUUID.UUIDString, kTestServiceUUIDString);
            NSData *data = [NSData dataWithBytes:advertisement.service_data.begin()->second.data()
                                          length:advertisement.service_data.begin()->second.size()];
            XCTAssertEqualObjects(data,
                                  serviceData2[[CBUUID UUIDWithString:kTestServiceUUIDString]]);
            [expectation2 fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback2));

  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData2);
  }

  [self waitForExpectations:@[ expectation2 ] timeout:1.0];
}

- (void)testHandleAdvertisementFound_KnownPeripheral_SameData_WithinThreshold {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};

  XCTestExpectation *expectation1 = [self expectationWithDescription:@"Callback 1"];
  XCTestExpectation *expectation2 = [self expectationWithDescription:@"Callback 2"];
  expectation2.inverted = YES;  // Should NOT be called.

  auto callback1_fulfilled = std::make_shared<std::atomic<bool>>(false);

  nearby::api::ble::BleMedium::ScanCallback callback = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          [callback1_fulfilled, expectation1, expectation2](
              nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
              const nearby::api::ble::BleAdvertisementData &advertisement) {
            if (!callback1_fulfilled->exchange(true)) {
              [expectation1 fulfill];
            } else {
              [expectation2 fulfill];
            }
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation1 ] timeout:1.0];

  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }

  [self waitForExpectations:@[ expectation2 ] timeout:1.0];
}

- (void)testHandleAdvertisementFound_KnownPeripheral_SameData_OutsideThreshold {
  GNCFakePeripheral *fakePeripheral = [[GNCFakePeripheral alloc] init];
  NSDictionary<CBUUID *, NSData *> *serviceData =
      @{[CBUUID UUIDWithString:kTestServiceUUIDString] : [NSData dataWithBytes:"test" length:4]};

  XCTestExpectation *expectation1 = [self expectationWithDescription:@"Callback 1"];
  nearby::api::ble::BleMedium::ScanCallback callback1 = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          ^(nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
            const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation1 fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback1));
  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }
  [self waitForExpectations:@[ expectation1 ] timeout:1.0];

  [NSThread sleepForTimeInterval:2.1];  // Wait for longer than the threshold

  XCTestExpectation *expectation2 = [self expectationWithDescription:@"Callback 2"];
  nearby::api::ble::BleMedium::ScanCallback callback2 = {
      .advertisement_found_cb = std::function<void(nearby::api::ble::BlePeripheral::UniqueId,
                                                   nearby::api::ble::BleAdvertisementData)>(
          ^(nearby::api::ble::BlePeripheral::UniqueId peripheral_id,
            const nearby::api::ble::BleAdvertisementData &advertisement) {
            [expectation2 fulfill];
          })};
  _medium->StartScanning(nearby::Uuid(0x0000FE2C00001000, 0x800000805F9B34FB),
                         nearby::api::ble::TxPowerLevel::kUltraLow, std::move(callback2));

  if (_fakeGNCBLEMedium.advertisementFoundHandler) {
    _fakeGNCBLEMedium.advertisementFoundHandler(fakePeripheral, serviceData);
  }

  [self waitForExpectations:@[ expectation2 ] timeout:1.0];
}

@end
