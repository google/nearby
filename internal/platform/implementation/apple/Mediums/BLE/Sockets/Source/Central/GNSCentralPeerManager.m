// Copyright 2020 Google LLC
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

#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Central/GNSCentralPeerManager.h"

#import "internal/platform/implementation/apple/Log/GNCLogger.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Central/GNSCentralManager+Private.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Central/GNSCentralManager.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Central/GNSCentralPeerManager+Private.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Shared/GNSSocket+Private.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Shared/GNSSocket.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Shared/GNSUtils+Private.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Shared/GNSUtils.h"
#import "internal/platform/implementation/apple/Mediums/BLE/Sockets/Source/Shared/GNSWeavePacket.h"

static const NSTimeInterval kServiceRediscoveryTimeout = 3;
static const NSTimeInterval kMaxConnectionConfirmWaitTimeInSeconds = 2;
static const NSTimeInterval kPeripheralFailedToConnectTimeout = 10.0;
static const NSTimeInterval kChracteristicWriteTimeoutInSeconds = 0.5;

// The Weave BLE protocol has only one valid version.
static const UInt16 kWeaveVersionSupported = 1;

typedef NS_ENUM(NSInteger, GNSCentralPeerManagerState) {
  GNSCentralPeerManagerStateNotConnected = 0,
  GNSCentralPeerManagerStateBleConnecting = 1,
  GNSCentralPeerManagerStateBleConnected = 2,
  GNSCentralPeerManagerStateDiscoveringService = 3,
  GNSCentralPeerManagerStateDiscoveringCharacteristic = 4,
  GNSCentralPeerManagerStateSettingNotifications = 5,
  GNSCentralPeerManagerStateSocketCommunication = 6,
  // "BLEDisconnecting" is optional. If CoreBluetooth notifies that the central is disconnected,
  // the state will switch from any state to "NotConnected" without going through
  // "BLEDisconnecting".
  GNSCentralPeerManagerStateBleDisconnecting = 7,
};

typedef void (^GNSCentralPeerManagerDiscoverCharacteristicsCallback)(NSError *error);

static NSUInteger gGNSCentralPeerManagerMaximumUpdateValue = 100;

static NSString *StateDescription(GNSCentralPeerManagerState state) {
  switch (state) {
    case GNSCentralPeerManagerStateNotConnected:
      return @"Not connected";
    case GNSCentralPeerManagerStateBleConnecting:
      return @"BLE Connecting";
    case GNSCentralPeerManagerStateBleConnected:
      return @"BLE Connected";
    case GNSCentralPeerManagerStateDiscoveringService:
      return @"Discovering service";
    case GNSCentralPeerManagerStateDiscoveringCharacteristic:
      return @"Discovering characteristics";
    case GNSCentralPeerManagerStateSettingNotifications:
      return @"Setting characteristic notification";
    case GNSCentralPeerManagerStateSocketCommunication:
      return @"Socket communication";
    case GNSCentralPeerManagerStateBleDisconnecting:
      return @"BLE Disconnecting";
  }
  return @"Unknown";
}

static NSString *PeripheralStateString(CBPeripheralState state) {
  switch (state) {
    case CBPeripheralStateDisconnected:
      return @"CBPeripheralStateDisconnected";
    case CBPeripheralStateConnecting:
      return @"CBPeripheralStateConnecting";
    case CBPeripheralStateConnected:
      return @"CBPeripheralStateConnected";
    case CBPeripheralStateDisconnecting:
      return @"CBPeripheralStateDisconnecting";
  }
  return [NSString stringWithFormat:@"CBPeripheralState Unknown (%ld)", (long)state];
}

@interface GNSCentralPeerManager () <GNSWeavePacketHandler>
@property(nonatomic) GNSCentralPeerManagerState state;
@property(nonatomic) GNSCentralManager *centralManager;
@property(nonatomic) dispatch_queue_t queue;
@property(nonatomic) NSArray<CBService *> *socketCandidates;
@property(nonatomic) NSUInteger indexOfServiceToCheck;
@property(nonatomic) NSError *rediscoveryError;
@property(nonatomic) CBService *socketService;
@property(nonatomic) CBCharacteristic *outgoingChar;
@property(nonatomic) CBCharacteristic *incomingChar;
@property(nonatomic) CBCharacteristic *pairingChar;
@property(nonatomic, weak) GNSSocket *socket;
@property(nonatomic) GNSCentralSocketCompletion discoveringServiceSocketCompletion;
@property(nonatomic) BOOL shouldAddPairingCharacteristic;
@property(nonatomic) GNSPairingCompletion pairingCompletion;
@property(nonatomic) NSMutableArray<GNSReadRRSIValueCompletion> *readRSSIValueCompletions;
@property(nonatomic) NSError *disconnectedError;
@property(nonatomic) NSData *connectionRequestData;
@property(nonatomic) NSDate *startConnectionTime;

// This timer is scheduled right after the connection request packet is sent, and fires if no
// connection confirm packet is received before |kMaxConnectionConfirmWaitTimeInSeconds|.
@property(nonatomic) NSTimer *connectionConfirmTimer;

// The completion of a write-with-response to peripheral; nil if none is in progress.
@property(nonatomic) GNSErrorHandler dataWriteCompletion;
@end

@implementation GNSCentralPeerManager

@synthesize cbPeripheral = _cbPeripheral;

- (instancetype)initWithPeripheral:(CBPeripheral *)peripheral
                    centralManager:(GNSCentralManager *)centralManager
                             queue:(dispatch_queue_t)queue {
  self = [super init];
  if (self) {
    _cbPeripheral = peripheral;
    _cbPeripheral.delegate = self;
    _centralManager = centralManager;
    _queue = queue;
    _socketMaximumUpdateValueLength = gGNSCentralPeerManagerMaximumUpdateValue;
    _state = GNSCentralPeerManagerStateNotConnected;
    GNCLoggerInfo(@"Peripheral %@", _cbPeripheral);
  }
  return self;
}

- (instancetype)initWithPeripheral:(CBPeripheral *)peripheral
                    centralManager:(GNSCentralManager *)centralManager {
  return [self initWithPeripheral:peripheral
                   centralManager:centralManager
                            queue:dispatch_get_main_queue()];
}

- (void)dealloc {
  GNCLoggerDebug(@"Dealloc CentralPeerManager with _cbPeripheral %@", _cbPeripheral);
  [_connectionConfirmTimer invalidate];
  _cbPeripheral.delegate = nil;
  if (_cbPeripheral.state != CBPeripheralStateDisconnected) {
    [_centralManager cancelPeripheralConnectionForPeer:self];
  }
}

- (void)socketWithHandshakeData:(NSData *)handshakeData
          pairingCharacteristic:(BOOL)hasPairingCharacteristic
                     completion:(GNSCentralSocketCompletion)completion {
  NSAssert(handshakeData.length <= kGNSMaxCentralHandshakeDataSize, @"Handshake data is too large");
  _connectionRequestData = handshakeData;
  [self socketWithPairingCharacteristic:hasPairingCharacteristic completion:completion];
}

- (void)socketWithPairingCharacteristic:(BOOL)shouldAddPairingCharacteristics
                             completion:(GNSCentralSocketCompletion)completion {
  GNCLoggerInfo(@"Request socket %@", self);
  if (_state != GNSCentralPeerManagerStateNotConnected) {
    GNCLoggerInfo(@"There is a pending socket request");
    if (completion) {
      dispatch_async(_queue, ^{
        completion(nil, GNSErrorWithCode(GNSErrorOperationInProgress));
      });
    }
    return;
  }
  _shouldAddPairingCharacteristic = shouldAddPairingCharacteristics;
  _discoveringServiceSocketCompletion = completion;
  [self bleConnect];
}

- (void)cancelPendingSocket {
  if (_discoveringServiceSocketCompletion == nil) {
    GNCLoggerInfo(@"No pending socket, current socket: %@", _socket);
    return;
  }
  GNCLoggerInfo(@"Cancelling pending socket");
  NSError *cancelPendingSocketRequested = GNSErrorWithCode(GNSErrorCancelPendingSocketRequested);
  [self disconnectingWithError:cancelPendingSocketRequested];
}

- (void)startBluetoothPairingWithCompletion:(GNSPairingCompletion)completion {
  NSAssert(_socket, @"Peer socket should have been created.");
  NSAssert(!_pairingCompletion, @"Pairing already pending.");
  NSAssert(_pairingChar, @"No a pairing characteristic available.");
  _pairingCompletion = completion;
  [_cbPeripheral readValueForCharacteristic:_pairingChar];
}

- (NSUUID *)identifier {
  return _cbPeripheral.identifier;
}

- (void)readRSSIWithCompletion:(GNSReadRRSIValueCompletion)completion {
  NSAssert(completion, @"Completion cannot be nil");
  if (![self isBLEConnected]) {
    NSAssert(!_readRSSIValueCompletions, @"Should not have pending RSSI completions.");
    dispatch_async(_queue, ^{
      completion(nil, GNSErrorWithCode(GNSErrorNoConnection));
    });
    return;
  }
  if (!_readRSSIValueCompletions) {
    [_cbPeripheral readRSSI];
    _readRSSIValueCompletions = [NSMutableArray array];
  }
  [_readRSSIValueCompletions addObject:completion];
}

- (NSString *)description {
  return [NSString stringWithFormat:@"<%@: %p, state: \"%@\", peripheral identifier: %@, "
                                    @"peripheral state: %@, peripheral: %@>",
                                    [self class], self, StateDescription(_state),
                                    _cbPeripheral.identifier.UUIDString,
                                    PeripheralStateString(_cbPeripheral.state), _cbPeripheral];
}

#pragma mark - Private

- (void)bleConnect {
  GNCLoggerInfo(@"BLE connection started.");
  _startConnectionTime = [NSDate date];

  _state = GNSCentralPeerManagerStateBleConnecting;
  if (_centralManager.cbManagerState == CBManagerStatePoweredOn) {
    NSDictionary<NSString *, id> *options = @{
      CBConnectPeripheralOptionNotifyOnDisconnectionKey : @YES,
#if TARGET_OS_IPHONE
      CBConnectPeripheralOptionNotifyOnConnectionKey : @YES,
      CBConnectPeripheralOptionNotifyOnNotificationKey : @YES,
#endif
    };
    [_centralManager connectPeripheralForPeer:self options:options];

    // Workaround for an apparent Core Bluetooth problem: Either -didConnectPeripheral or
    // -didFailToConnectPeripheral should be called at this point, but sometimes neither is called.
    // In this case, report a timeout error.
    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)(kPeripheralFailedToConnectTimeout * NSEC_PER_SEC)),
                   _queue, ^{
                     __typeof__(self) strongSelf = weakSelf;
                     if (!strongSelf) return;
                     if (strongSelf.state == GNSCentralPeerManagerStateBleConnecting) {
                       GNCLoggerInfo(@"Timed out trying to connect to peripheral: %@",
                                     strongSelf.cbPeripheral);
                       [strongSelf.centralManager cancelPeripheralConnectionForPeer:self];
                       [strongSelf
                           bleDisconnectedWithError:GNSErrorWithCode(GNSErrorConnectionTimedOut)];
                     }
                   });
  }
}

- (void)bleConnected {
  if (_cbPeripheral.state != CBPeripheralStateConnected) {
    GNCLoggerInfo(@"Unexpected peripheral state: %ld", (long)_cbPeripheral.state);
  }
  GNCLoggerInfo(@"BLE connected. Elapsed time: %f",
                [[NSDate date] timeIntervalSinceDate:_startConnectionTime]);
  if (_state != GNSCentralPeerManagerStateBleConnecting) {
    GNCLoggerInfo(@"Should not be connected with %@ when in %@ state", _cbPeripheral,
                  StateDescription(_state));
    return;
  }
  GNCLoggerInfo(@"BLE connected, peripheral: %@", _cbPeripheral);
  [self discoverService];
}

- (void)bleDisconnectedWithError:(NSError *)error {
  GNCLoggerInfo(@"BLE disconnected, peripheral: %@", _cbPeripheral);
  if (_state == GNSCentralPeerManagerStateNotConnected) {
    return;
  } else {
    if (!_disconnectedError) {
      _disconnectedError = error;
    }
    [_connectionConfirmTimer invalidate];
    _connectionConfirmTimer = nil;
    [self bleDisconnected];
  }
}

- (void)cbManagerStateDidUpdate {
  if (_centralManager.cbManagerState == CBManagerStatePoweredOn &&
      _state == GNSCentralPeerManagerStateBleConnecting) {
    [self bleConnect];
  }
}

- (void)disconnectingWithError:(NSError *)error {
  _rediscoveryError = nil;
  _socketCandidates = nil;
  if (error) {
    GNCLoggerInfo(@"Disconnected with error: %@, peripheral: %@", error, _cbPeripheral);
  } else {
    GNCLoggerInfo(@"Disconnected from peripheral: %@", _cbPeripheral);
  }
  [_connectionConfirmTimer invalidate];
  _connectionConfirmTimer = nil;
  _connectionRequestData = nil;
  _disconnectedError = error;

  // If there is a pending characteristic write, call the completion.
  [self callDataWriteCompletionWithError:GNSErrorWithCode(GNSErrorLostConnection)];

  [self cleanRSSICompletionAfterDisconnectionWithError:error];
  _state = GNSCentralPeerManagerStateBleDisconnecting;
  if (_cbPeripheral.state != CBPeripheralStateDisconnected) {
    [_centralManager cancelPeripheralConnectionForPeer:self];
  } else {
    [self bleDisconnected];
  }
}

- (void)bleDisconnected {
  _rediscoveryError = nil;
  _socketCandidates = nil;
  GNCLoggerInfo(@"BLE Disconnected %@", _cbPeripheral);
  if (_cbPeripheral.state != CBPeripheralStateDisconnected) {
    GNCLoggerInfo(@"Unexpected peripheral state: %ld", (long)_cbPeripheral.state);
  }
  NSAssert(_cbPeripheral.delegate == self, @"Self = %@ should be the delegate of %@", self,
           _cbPeripheral);

  // Clean-up this peer manager.
  [_centralManager centralPeerManagerDidDisconnect:self];
  GNSSocket *currentSocket = _socket;
  _socketService = nil;
  _socket = nil;
  _state = GNSCentralPeerManagerStateNotConnected;

  // Inform all interested parties that the peripheral is disconnected.
  [self cleanRSSICompletionAfterDisconnectionWithError:_disconnectedError];
  if (_discoveringServiceSocketCompletion) {
    NSAssert(!_socket, @"Should not have a socket yet.");
    if (!_disconnectedError) {
      _disconnectedError = GNSErrorWithCode(GNSErrorNoConnection);
    }
    GNSCentralSocketCompletion completion = _discoveringServiceSocketCompletion;
    _discoveringServiceSocketCompletion = nil;
    dispatch_async(_queue, ^{
      completion(nil, _disconnectedError);
    });
  } else if (currentSocket) {
    [currentSocket didDisconnectWithError:_disconnectedError];
  }
}

- (void)discoverService {
  _state = GNSCentralPeerManagerStateDiscoveringService;
  CBUUID *serviceUUID = _centralManager.socketServiceUUID;
  GNCLoggerInfo(@"Discover service %@ on peripheral: %@", serviceUUID, _cbPeripheral);
  NSArray<CBUUID *> *servicesToDiscover = @[ serviceUUID ];
  [_cbPeripheral discoverServices:servicesToDiscover];
}

- (void)discoverCharacteristics {
  if (_indexOfServiceToCheck >= _socketCandidates.count) {
    [self disconnectingWithError:_rediscoveryError ?: GNSErrorWithCode(GNSErrorMissingService)];
    return;
  }
  CBService *candidate = _socketCandidates[_indexOfServiceToCheck];
  if (_rediscoveryError) {
    [_cbPeripheral discoverCharacteristics:nil forService:candidate];
    return;
  }
  GNCLoggerInfo(@"Discover characteristics, peer manager %@", self);
  NSMutableArray<CBUUID *> *characteristics = [NSMutableArray
      arrayWithObjects:[CBUUID UUIDWithString:kGNSWeaveToPeripheralCharUUIDString],
                       [CBUUID UUIDWithString:kGNSWeaveFromPeripheralCharUUIDString], nil];
  if (_shouldAddPairingCharacteristic) {
    [characteristics addObject:[CBUUID UUIDWithString:kGNSPairingCharUUIDString]];
  }
  [_cbPeripheral discoverCharacteristics:characteristics
                              forService:candidate];
}

- (BOOL)findCharacteristicsFromService:(CBService *)service {
  CBCharacteristic *outgoingChar = nil;
  CBCharacteristic *incomingChar = nil;
  CBCharacteristic *pairingChar = nil;
  for (CBCharacteristic *characteristic in service.characteristics) {
    if ([characteristic.UUID isEqual:[CBUUID UUIDWithString:kGNSWeaveToPeripheralCharUUIDString]]) {
      outgoingChar = characteristic;
    } else if ([characteristic.UUID
                   isEqual:[CBUUID UUIDWithString:kGNSWeaveFromPeripheralCharUUIDString]]) {
      incomingChar = characteristic;
    } else if ([characteristic.UUID isEqual:[CBUUID UUIDWithString:kGNSPairingCharUUIDString]]) {
      pairingChar = characteristic;
    }
  }
  if (!outgoingChar || !incomingChar || (_shouldAddPairingCharacteristic && !pairingChar)) {
    return NO;
  }
  _incomingChar = incomingChar;
  _outgoingChar = outgoingChar;
  _pairingChar = pairingChar;
  return YES;
}

- (void)setCharacteristicNotification {
  NSAssert(_incomingChar, @"Should have found incoming characteristic");
  _state = GNSCentralPeerManagerStateSettingNotifications;
  [_cbPeripheral setNotifyValue:YES forCharacteristic:_incomingChar];
}

- (CBPeripheral *)cbPeripheral {
  return _cbPeripheral;
}

// If error is nil, kGNSNoConnection |error| is passed to the rssi completion.
- (void)cleanRSSICompletionAfterDisconnectionWithError:(NSError *)error {
  if (_readRSSIValueCompletions) {
    [self callRSSICompletionWithRSSIValue:nil error:GNSErrorWithCode(GNSErrorNoConnection)];
  }
}

- (void)callRSSICompletionWithRSSIValue:(NSNumber *)rssiValue error:(NSError *)error {
  NSArray<GNSReadRRSIValueCompletion> *completions = _readRSSIValueCompletions;
  _readRSSIValueCompletions = nil;
  for (GNSReadRRSIValueCompletion completion in completions) {
    dispatch_async(_queue, ^{
      completion(rssiValue, error);
    });
  }
}

- (BOOL)isBLEConnected {
  switch (_state) {
    case GNSCentralPeerManagerStateNotConnected:
    case GNSCentralPeerManagerStateBleConnecting:
      return NO;
    case GNSCentralPeerManagerStateBleConnected:
    case GNSCentralPeerManagerStateDiscoveringService:
    case GNSCentralPeerManagerStateDiscoveringCharacteristic:
    case GNSCentralPeerManagerStateSettingNotifications:
    case GNSCentralPeerManagerStateSocketCommunication:
    case GNSCentralPeerManagerStateBleDisconnecting:
      return YES;
  }
}

- (void)timeOutConnectionForTimer:(NSTimer *)timer {
  NSAssert(_state == GNSCentralPeerManagerStateSocketCommunication,
           @"Timer (%@) fired on the wrong state. [self = %@]", _connectionConfirmTimer, self);
  GNCLoggerInfo(@"Timing out %@ socket connection [self = %@].", _socket, self);
  _connectionConfirmTimer = nil;
  NSError *error = GNSErrorWithCode(GNSErrorConnectionTimedOut);
  [self disconnectingWithError:error];
}

- (void)callDataWriteCompletionWithError:(NSError *)error {
  if (_dataWriteCompletion) {
    GNSErrorHandler dataWriteCompletion = _dataWriteCompletion;  // tail call for reentrancy
    _dataWriteCompletion = nil;
    dispatch_async(_queue, ^{
      dataWriteCompletion(error);
    });
  }
}

// A filtered lookup can return only the advertisement service when two services
// share a UUID. Enumerate once on this link before reporting missing channels.
- (void)rediscoverSocketService {
  _state = GNSCentralPeerManagerStateDiscoveringService;
  _socketCandidates = nil;
  NSError *failure = GNSErrorWithCode(GNSErrorMissingCharacteristics);
  _rediscoveryError = failure;
  __weak __typeof__(self) weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kServiceRediscoveryTimeout * NSEC_PER_SEC)),
                 _queue, ^{
    __typeof__(self) manager = weakSelf;
    if (manager.rediscoveryError == failure) {
      [manager disconnectingWithError:failure];
    }
  });
  [_cbPeripheral discoverServices:nil];
}

#pragma mark - CBPeripheralDelegate

- (void)peripheral:(CBPeripheral *)peripheral didModifyServices:(NSArray<CBService *> *)invalidated {
  if (peripheral != _cbPeripheral || !_rediscoveryError) return;
  for (CBService *service in invalidated) {
    if ([service.UUID isEqual:_centralManager.socketServiceUUID]) {
      [self disconnectingWithError:_rediscoveryError];
      return;
    }
  }
}


- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
  GNCLoggerInfo(@"BLE services discovered. Elapsed time: %f",
                [[NSDate date] timeIntervalSinceDate:_startConnectionTime]);
  if (_state != GNSCentralPeerManagerStateDiscoveringService) {
    GNCLoggerInfo(@"Ignoring services discovered from %@ when in %@ state", _cbPeripheral,
                  StateDescription(_state));
    return;
  }
  if (peripheral != _cbPeripheral) return;
  GNCLoggerInfo(@"Service discovered for %@, error: %@", self, error);
  if (error) {
    [self disconnectingWithError:_rediscoveryError ?: error];
    return;
  }

  // Multiple services may have the same UUID, so find the socket service by checking for the
  // expected characteristics.
  NSMutableArray<CBService *> *candidates = [NSMutableArray array];
  for (CBService *service in peripheral.services) {
    if ([service.UUID isEqual:_centralManager.socketServiceUUID]) {
      [candidates addObject:service];
    }
  }
  _socketCandidates = [candidates copy];
  _indexOfServiceToCheck = 0;
  _state = GNSCentralPeerManagerStateDiscoveringCharacteristic;
  [self discoverCharacteristics];
}

- (void)peripheral:(CBPeripheral *)peripheral
    didDiscoverCharacteristicsForService:(CBService *)service
                                   error:(NSError *)error {
  GNCLoggerInfo(@"BLE characteristics discovered. Elapsed time: %f",
                [[NSDate date] timeIntervalSinceDate:_startConnectionTime]);
  if (_state != GNSCentralPeerManagerStateDiscoveringCharacteristic) {
    GNCLoggerInfo(@"Ignoring characteristics discovered from %@ when in %@ state", _cbPeripheral,
                  StateDescription(_state));
    return;
  }
  GNCLoggerInfo(@"Characteristics discovered for service: %@, error: %@", service, error);
  if (peripheral != _cbPeripheral || _indexOfServiceToCheck >= _socketCandidates.count ||
      service != _socketCandidates[_indexOfServiceToCheck]) {
    return;
  }
  if (error && !_rediscoveryError) {
    [self disconnectingWithError:error];
    return;
  }
  if (error || ![self findCharacteristicsFromService:service]) {
    if (++_indexOfServiceToCheck < _socketCandidates.count) {
      [self discoverCharacteristics];
    } else if (!_rediscoveryError) {
      [self rediscoverSocketService];
    } else {
      [self disconnectingWithError:_rediscoveryError];
    }
    return;
  }
  _rediscoveryError = nil;
  _socketCandidates = nil;
  [self setCharacteristicNotification];
}

- (void)handleWeaveError:(GNSError)errorCode socket:(GNSSocket *)socket {
  if (!socket) {
    return;
  }
  NSAssert(socket == _socket, @"Wrong socket, socket = %@, _socket = %@.", socket, _socket);
  NSError *error = GNSErrorWithCode(errorCode);
  // Only send the error if we didn't already received an error packet.
  if (errorCode != GNSErrorWeaveErrorPacketReceived) {
    GNSWeaveErrorPacket *errorPacket =
        [[GNSWeaveErrorPacket alloc] initWithPacketCounter:socket.sendPacketCounter];
    [self sendPacket:errorPacket];
  }
  [self disconnectingWithError:error];
}

- (void)peripheral:(CBPeripheral *)peripheral
    didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
                              error:(NSError *)error {
  if (_state != GNSCentralPeerManagerStateSocketCommunication) {
    GNCLoggerInfo(@"Ignoring data received from %@ when in %@ state", _cbPeripheral,
                  StateDescription(_state));
    return;
  }
  NSAssert(peripheral == _cbPeripheral, @"Unknown peripheral.");
  if ([characteristic.UUID isEqual:_pairingChar.UUID]) {
    GNSPairingCompletion completion = _pairingCompletion;
    _pairingCompletion = nil;
    if (completion)
      dispatch_async(_queue, ^{
        completion(error == nil, error);
      });
    return;
  }
  NSAssert(characteristic == _incomingChar, @"Should read only from the incoming characteristic.");
  NSAssert(_socket, @"Should have a socket in the %@ state", StateDescription(_state));
  NSData *charValue = characteristic.value;
  // Truncate the packet to expected size: |kGNSMinSupportedPacketSize| for the first packet and
  // |socket.packetSize| for the rest.
  NSUInteger truncatedSize = MIN(_socket.packetSize, charValue.length);
  if (truncatedSize != charValue.length) {
    GNCLoggerInfo(@"Packet with %ld bytes trucanted to %ld", (long)charValue.length,
                  (long)truncatedSize);
  }
  NSData *packetData = [charValue subdataWithRange:NSMakeRange(0, truncatedSize)];
  NSError *parsingError = nil;
  GNSWeavePacket *packet = [GNSWeavePacket parseData:packetData error:&parsingError];
  if (!packet) {
    GNCLoggerError(@"Error parsing Weave packet (error = %@).", parsingError);
    [self handleWeaveError:GNSErrorParsingWeavePacket socket:_socket];
    return;
  }
  if (packet.packetCounter != _socket.receivePacketCounter) {
    GNCLoggerError(@"Wrong packet counter, [received %d, expected %d].", packet.packetCounter,
                   _socket.receivePacketCounter);
    [self handleWeaveError:GNSErrorWrongWeavePacketCounter socket:_socket];
    return;
  }
  [packet visitWithHandler:self context:nil];
  [_socket incrementReceivePacketCounter];
}

- (void)peripheral:(CBPeripheral *)peripheral
    didWriteValueForCharacteristic:(CBCharacteristic *)characteristic
                             error:(NSError *)error {
  // Note: Avoid using |characteristic.value| here as it seems it is always nil.
  if (error) {
    GNCLoggerInfo(@"Characteristic write failed with error: %@", error);
    [self callDataWriteCompletionWithError:error];
    [self disconnectingWithError:error];
  } else {
    GNCLoggerInfo(@"Characteristic write succeeded");
    [self callDataWriteCompletionWithError:error];
  }
}

// This method sends |packet| fitting a single characteristic write to |socket|. All packets sent by
// this class (not the socket) must use this method.
- (void)sendPacket:(GNSWeavePacket *)packet {
  GNCLoggerInfo(@"Writing value to characteristic (internal)");
  NSAssert(packet.packetCounter == _socket.sendPacketCounter, @"Wrong packet counter.");
  [_cbPeripheral writeValue:[packet serialize]
          forCharacteristic:_outgoingChar
                       type:CBCharacteristicWriteWithResponse];
  [_socket incrementSendPacketCounter];
}

- (void)peripheral:(CBPeripheral *)peripheral
    didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)characteristic
                                          error:(NSError *)error {
  GNCLoggerInfo(@"BLE characteristic notifications started. Elapsed time: %f",
                [[NSDate date] timeIntervalSinceDate:_startConnectionTime]);
  if (_state != GNSCentralPeerManagerStateSettingNotifications) {
    GNCLoggerInfo(@"Ignoring notification status change for %@ when in %@ state", _cbPeripheral,
                  StateDescription(_state));
    return;
  }
  GNCLoggerInfo(@"Characteristic notification update: %@, error: %@", characteristic, error);
  if (error) {
    [self disconnectingWithError:error];
    return;
  }
  NSAssert([characteristic.UUID isEqual:_incomingChar.UUID], @"Wrong characteristic");
  NSAssert(_state == GNSCentralPeerManagerStateSettingNotifications, @"Wrong state");
  _state = GNSCentralPeerManagerStateSocketCommunication;
  GNCLoggerInfo(@"Socket ready %@", self);
  GNSSocket *socket = [[GNSSocket alloc] initWithOwner:self
                                        peripheralPeer:_cbPeripheral
                                                 queue:_queue];
  GNSCentralSocketCompletion completion = _discoveringServiceSocketCompletion;
  _discoveringServiceSocketCompletion = nil;
  _socket = socket;
  if (completion) {
    dispatch_async(_queue, ^{
      completion(socket, nil);
    });
  }
  if (!_socket) {
    [self disconnectingWithError:nil];
    return;
  }
  GNCLoggerInfo(@"Sending connection request packet.");
  // On iOS/OS X the central (client) doesn't have access to the negotiated BLE connection MTU. So,
  // according to the Weave BLE protocol specs, it should send 0. The peripheral will then choose
  // the appropriated value for the packet size and send it back on the connection confirm packet.
  GNSWeaveConnectionRequestPacket *connectionRequest =
      [[GNSWeaveConnectionRequestPacket alloc] initWithMinVersion:kWeaveVersionSupported
                                                       maxVersion:kWeaveVersionSupported
                                                    maxPacketSize:0
                                                             data:_connectionRequestData];
  [self sendPacket:connectionRequest];
  _connectionConfirmTimer =
      [NSTimer scheduledTimerWithTimeInterval:kMaxConnectionConfirmWaitTimeInSeconds
                                       target:self
                                     selector:@selector(timeOutConnectionForTimer:)
                                     userInfo:nil
                                      repeats:NO];
}

- (void)peripheral:(CBPeripheral *)peripheral didReadRSSI:(NSNumber *)RSSI error:(NSError *)error {
  if (error) {
    GNCLoggerError(@"Error to read RSSI %@", error);
  }
  [self callRSSICompletionWithRSSIValue:RSSI error:error];
}

#pragma mark - GNSSocketOwner

- (NSUInteger)socketMaximumUpdateValueLength:(GNSSocket *)socket {
  return _socketMaximumUpdateValueLength;
}

- (void)sendData:(NSData *)data socket:(GNSSocket *)socket completion:(GNSErrorHandler)completion {
  GNCLoggerInfo(@"Writing value to characteristic");
  if (_dataWriteCompletion != nil) {
    // This shouldn't happen because writes should be serialized by the socket code. But log it
    // in case there's a bug that causes it to happen.
    GNCLoggerInfo(@"Previous characteristic data write didn't complete");
  }

  // Sometimes -didWriteValueForCharacteristic: isn't called, leaving the write operation hanging.
  // If it times out, call the completion with an error.
  __weak __typeof__(self) weakSelf = self;
  dispatch_block_t dataWriteTimeoutBlock = dispatch_block_create(0, ^{
    __typeof__(self) strongSelf = weakSelf;
    if (!strongSelf || !socket.isConnected) return;
    GNCLoggerInfo(@"Characteristic data write timed out");
    [strongSelf callDataWriteCompletionWithError:GNSErrorWithCode(GNSErrorConnectionTimedOut)];
  });
  _dataWriteCompletion = ^(NSError *error) {
    // -didWriteValueForCharacteristic: was called, so cancel the timeout
    dispatch_block_cancel(dataWriteTimeoutBlock);
    completion(error);
  };
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                               (int64_t)(kChracteristicWriteTimeoutInSeconds * NSEC_PER_SEC)),
                 _queue, dataWriteTimeoutBlock);

  [_cbPeripheral writeValue:data
          forCharacteristic:_outgoingChar
                       type:CBCharacteristicWriteWithResponse];
}

- (NSUUID *)socketServiceIdentifier:(GNSSocket *)socket {
  return _cbPeripheral.identifier;
}

- (void)disconnectSocket:(GNSSocket *)socket {
  if (!socket.isConnected || _state == GNSCentralPeerManagerStateNotConnected ||
      _state == GNSCentralPeerManagerStateBleDisconnecting) {
    return;
  }
  GNCLoggerInfo(@"Disconnect socket %@", socket);
  [self disconnectingWithError:nil];
}

- (void)socketWillBeDeallocated:(GNSSocket *)socket {
  if ((_state == GNSCentralPeerManagerStateBleDisconnecting) ||
      (_state == GNSCentralPeerManagerStateNotConnected)) {
    // Already disconnecting or disconnected. Nothing to do.
    return;
  }
  // The socket owner is dropping the socket without notice. The BLE has to be disconnected.
  _socket = nil;
  [self disconnectingWithError:nil];
}

#pragma mark - GNSWeavePacketHandler

- (void)handleConnectionRequestPacket:(GNSWeaveConnectionRequestPacket *)packet
                              context:(id)context {
  GNCLoggerError(@"Unexpected connection request packet received.");
  [self handleWeaveError:GNSErrorUnexpectedWeaveControlPacket socket:_socket];
}

- (void)handleConnectionConfirmPacket:(GNSWeaveConnectionConfirmPacket *)packet
                              context:(id)context {
  // The protocol specs guarantee that a connection confirm packet should contain a valid
  // version for the client, i.e. inside the version interval sent in the connection request
  // packet. If the server doesn't support any versions in the client interval an error packet
  // should be sent, not a connection confirm.
  NSAssert(packet.version == kWeaveVersionSupported, @"Unsupported Weave protocol version: %d.",
           packet.version);
  [_connectionConfirmTimer invalidate];
  _connectionConfirmTimer = nil;
  // Weave is using `CBCharacteristicWriteWithResponse` for writes, so we must query max value since
  // it can have a smaller value than the `GNSWeaveConnectionConfirmPacket` size.
  NSUInteger maxWriteLength =
      [_socket.peerAsPeripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithResponse];
  _socket.packetSize = MIN(packet.packetSize, maxWriteLength);
  [_socket didConnect];
  if (packet.data) {
    // According to the Weave BLE protocol the data received during the connection handshake should
    // be treated as the first message of the socket.
    //
    // Simulate a data packet being received. The packet counter value is not checked by the socket.
    GNSWeaveDataPacket *dataPacket = [[GNSWeaveDataPacket alloc] initWithPacketCounter:0
                                                                           firstPacket:YES
                                                                            lastPacket:YES
                                                                                  data:packet.data];
    [_socket didReceiveIncomingWeaveDataPacket:dataPacket];
  }
}

- (void)handleErrorPacket:(GNSWeaveErrorPacket *)packet context:(id)context {
  GNCLoggerInfo(@"Error packet received.");
  [self handleWeaveError:GNSErrorWeaveErrorPacketReceived socket:_socket];
}

- (void)handleDataPacket:(GNSWeaveDataPacket *)packet context:(id)context {
  if (packet.isFirstPacket && _socket.waitingForIncomingData) {
    GNCLoggerError(@"There is already a receive operation in progress");
    [self handleWeaveError:GNSErrorWeaveDataTransferInProgress socket:_socket];
    return;
  }
  [_socket didReceiveIncomingWeaveDataPacket:packet];
}

#pragma mark - TestingHelpers

- (NSTimer *)testing_connectionConfirmTimer {
  return _connectionConfirmTimer;
}

@end
