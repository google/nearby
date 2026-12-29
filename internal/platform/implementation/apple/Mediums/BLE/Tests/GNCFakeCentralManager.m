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

#import "internal/platform/implementation/apple/Mediums/BLE/Tests/GNCFakeCentralManager.h"

#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>
#import <XCTest/XCTest.h>

#import "internal/platform/implementation/apple/Mediums/BLE/GNCCentralManager.h"

@implementation GNCFakeCentralManager {
  CBManagerState _state;
  NSArray<CBUUID *> *_serviceUUIDs;
  NSMutableArray<id<GNCPeripheral>> *_canceledPeripherals;
}

@synthesize centralDelegate;

- (instancetype)init {
  self = [super init];
  if (self) {
    _state = CBManagerStateUnknown;
    _canceledPeripherals = [NSMutableArray array];
  }
  return self;
}

- (CBManagerState)state {
  return _state;
}

- (void)scanForPeripheralsWithServices:(nullable NSArray<CBUUID *> *)serviceUUIDs
                               options:(nullable NSDictionary<NSString *, id> *)options {
  _serviceUUIDs = serviceUUIDs;
}

- (void)connectPeripheral:(id<GNCPeripheral>)peripheral
                  options:(nullable NSDictionary<NSString *, id> *)options {
  if (_shouldPendConnectPeripheral) {
    return;
  }
  if (_didFailToConnectPeripheralError) {
    [centralDelegate gnc_centralManager:self
             didFailToConnectPeripheral:peripheral
                                  error:_didFailToConnectPeripheralError];
    return;
  }
  [centralDelegate gnc_centralManager:self didConnectPeripheral:peripheral];
}

- (void)cancelPeripheralConnection:(id<GNCPeripheral>)peripheral {
  [_canceledPeripherals addObject:peripheral];
  [centralDelegate gnc_centralManager:self didDisconnectPeripheral:peripheral error:nil];
}

- (void)stopScan {
}

#pragma mark - Testing Helpers

- (NSArray<CBUUID *> *)serviceUUIDs {
  return _serviceUUIDs;
}

- (NSArray<id<GNCPeripheral>> *)canceledPeripherals {
  return [_canceledPeripherals copy];
}

- (void)simulateCentralManagerDidConnectPeripheral:(id<GNCPeripheral>)peripheral {
  [centralDelegate gnc_centralManager:self didConnectPeripheral:peripheral];
}

- (void)simulateCentralManagerDidUpdateState:(CBManagerState)fakeState {
  _state = fakeState;
  [centralDelegate gnc_centralManagerDidUpdateState:self];
}

- (void)simulateCentralManagerDidDiscoverPeripheral:(id<GNCPeripheral>)peripheral
                                  advertisementData:
                                      (NSDictionary<NSString *, id> *)advertisementData {
  [centralDelegate gnc_centralManager:self
                didDiscoverPeripheral:peripheral
                    advertisementData:advertisementData
                                 RSSI:[NSNumber numberWithInt:0]];
}

- (void)simulateCentralManagerDidDisconnectPeripheral:(id<GNCPeripheral>)peripheral {
  [centralDelegate gnc_centralManager:self didDisconnectPeripheral:peripheral error:nil];
}

@end
