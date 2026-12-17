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

#include "internal/platform/implementation/windows/network_info.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "internal/platform/implementation/windows/thread_pool.h"
#include "internal/platform/logging.h"

namespace nearby::windows {

using ::testing::SizeIs;

class NetworkInfoTest : public ::testing::Test {
 protected:
  static void AddIpUnicastAddresses(
      IP_ADAPTER_UNICAST_ADDRESS* unicast_addresses,
      NetworkInfo::InterfaceInfo& net_interface) {
    NetworkInfo::AddIpUnicastAddresses(unicast_addresses, net_interface);
  }
};

namespace {

TEST_F(NetworkInfoTest, Refresh) {
  NetworkInfo network_info;
  EXPECT_TRUE(network_info.Refresh());
  EXPECT_FALSE(network_info.GetInterfaces().empty());
}

TEST_F(NetworkInfoTest, RenewIpv4Address) {
  NetworkInfo network_info;
  EXPECT_TRUE(network_info.Refresh());
  for (const auto& net_interface : network_info.GetInterfaces()) {
    if (net_interface.ipv4_addresses.empty()) {
      LOG(INFO) << "Ipv6 only interface";
    }
    EXPECT_TRUE(network_info.RenewIpv4Address(net_interface.luid));
  }
}

TEST_F(NetworkInfoTest, AddIpUnicastAddressesNoAddresss) {
  IP_ADAPTER_UNICAST_ADDRESS unicast_addresses;
  unicast_addresses.Address.lpSockaddr = nullptr;
  unicast_addresses.Next = nullptr;
  NetworkInfo::InterfaceInfo net_interface;
  AddIpUnicastAddresses(&unicast_addresses, net_interface);
  EXPECT_TRUE(net_interface.ipv4_addresses.empty());
  EXPECT_TRUE(net_interface.ipv6_addresses.empty());
}

TEST_F(NetworkInfoTest, AddIpUnicastAddresses) {
  IP_ADAPTER_UNICAST_ADDRESS unicast_addresses1;
  IP_ADAPTER_UNICAST_ADDRESS unicast_addresses2;
  unicast_addresses1.Next = &unicast_addresses2;
  unicast_addresses2.Next = nullptr;
  sockaddr_in ipv4_address = {
      .sin_family = AF_INET,
      .sin_addr = {{{0x01, 0x02, 0x03, 0x04}}},
  };
  unicast_addresses1.Address = {
      .lpSockaddr = reinterpret_cast<sockaddr*>(&ipv4_address),
      .iSockaddrLength = sizeof(ipv4_address),
  };;
  sockaddr_in6 ipv6_address = {
      .sin6_family = AF_INET6,
      .sin6_addr = {{{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
                      0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10}}},
  };
  unicast_addresses2.Address = {
      .lpSockaddr = reinterpret_cast<sockaddr*>(&ipv6_address),
      .iSockaddrLength = sizeof(ipv6_address),
  };
  NetworkInfo::InterfaceInfo net_interface;
  AddIpUnicastAddresses(&unicast_addresses1, net_interface);
  EXPECT_THAT(net_interface.ipv4_addresses, SizeIs(1));
  EXPECT_THAT(net_interface.ipv6_addresses, SizeIs(1));
  EXPECT_EQ(net_interface.ipv4_addresses[0].ToString(), "1.2.3.4");
  EXPECT_EQ(net_interface.ipv6_addresses[0].ToString(),
            "102:304:506:708:90a:b0c:d0e:f10");
}

TEST_F(NetworkInfoTest, RefreshRetriesOnBufferOverflow) {
  constexpr ULONG kRequiredSize = 32 * 1024;
  int calls = 0;
  sockaddr_in ipv4_address = {
      .sin_family = AF_INET,
      .sin_addr = {{{1, 2, 3, 4}}},
  };
  IP_ADAPTER_UNICAST_ADDRESS unicast_address = {};
  unicast_address.Address = {
      .lpSockaddr = reinterpret_cast<sockaddr*>(&ipv4_address),
      .iSockaddrLength = sizeof(ipv4_address),
  };
  wchar_t description[] = L"Test Ethernet";

  NetworkInfo network_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses =
          [&](ULONG /*family*/, ULONG /*flags*/, PVOID /*reserved*/,
              IP_ADAPTER_ADDRESSES* adapter_addresses,
              PULONG size_pointer) -> ULONG {
        ++calls;
        if (calls == 1) {
          *size_pointer = kRequiredSize;
          return ERROR_BUFFER_OVERFLOW;
        }
        EXPECT_EQ(*size_pointer, kRequiredSize);
        std::memset(adapter_addresses, 0, sizeof(IP_ADAPTER_ADDRESSES));
        adapter_addresses->OperStatus = IfOperStatusUp;
        adapter_addresses->IfType = IF_TYPE_ETHERNET_CSMACD;
        adapter_addresses->IfIndex = 7;
        adapter_addresses->Description = description;
        adapter_addresses->FirstUnicastAddress = &unicast_address;
        return NO_ERROR;
      },
  });

  EXPECT_TRUE(network_info.Refresh());
  EXPECT_EQ(calls, 2);
  std::vector<NetworkInfo::InterfaceInfo> interfaces =
      network_info.GetInterfaces();
  ASSERT_THAT(interfaces, SizeIs(1));
  EXPECT_EQ(interfaces[0].index, 7);
  EXPECT_EQ(interfaces[0].type, InterfaceType::kEthernet);
  ASSERT_THAT(interfaces[0].ipv4_addresses, SizeIs(1));
  EXPECT_EQ(interfaces[0].ipv4_addresses[0].ToString(), "1.2.3.4");
}

TEST_F(NetworkInfoTest, RefreshFailsAfterMaxAttempts) {
  int calls = 0;
  NetworkInfo network_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses =
          [&](ULONG /*family*/, ULONG /*flags*/, PVOID /*reserved*/,
              IP_ADAPTER_ADDRESSES* /*adapter_addresses*/,
              PULONG size_pointer) -> ULONG {
        ++calls;
        *size_pointer = (calls + 1) * 16 * 1024;
        return ERROR_BUFFER_OVERFLOW;
      },
  });

  EXPECT_FALSE(network_info.Refresh());
  EXPECT_EQ(calls, 3);
}

TEST_F(NetworkInfoTest, RefreshFailsWhenBufferSizeIsZero) {
  int calls = 0;
  int alloc_calls = 0;
  NetworkInfo network_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses =
          [&](ULONG /*family*/, ULONG /*flags*/, PVOID /*reserved*/,
              IP_ADAPTER_ADDRESSES* /*adapter_addresses*/,
              PULONG size_pointer) -> ULONG {
        ++calls;
        *size_pointer = 0;
        return ERROR_BUFFER_OVERFLOW;
      },
      .allocate_buffer =
          [&](size_t size) {
            ++alloc_calls;
            return std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[size]);
          },
  });

  EXPECT_FALSE(network_info.Refresh());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(alloc_calls, 1);
}

TEST_F(NetworkInfoTest, RefreshFailsWhenBufferSizeExceedsMax) {
  int calls = 0;
  int alloc_calls = 0;
  NetworkInfo network_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses =
          [&](ULONG /*family*/, ULONG /*flags*/, PVOID /*reserved*/,
              IP_ADAPTER_ADDRESSES* /*adapter_addresses*/,
              PULONG size_pointer) -> ULONG {
        ++calls;
        *size_pointer = 512 * 1024;
        return ERROR_BUFFER_OVERFLOW;
      },
      .allocate_buffer =
          [&](size_t size) {
            ++alloc_calls;
            return std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[size]);
          },
  });

  EXPECT_FALSE(network_info.Refresh());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(alloc_calls, 1);
}

TEST_F(NetworkInfoTest, RefreshFailsOnAllocationFailure) {
  int calls = 0;
  NetworkInfo network_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses =
          [&](ULONG /*family*/, ULONG /*flags*/, PVOID /*reserved*/,
              IP_ADAPTER_ADDRESSES* /*adapter_addresses*/,
              PULONG /*size_pointer*/) -> ULONG {
        ++calls;
        return NO_ERROR;
      },
      .allocate_buffer =
          [](size_t /*size*/) -> std::unique_ptr<uint8_t[]> { return nullptr; },
  });

  EXPECT_FALSE(network_info.Refresh());
  EXPECT_EQ(calls, 0);
}

TEST_F(NetworkInfoTest, RefreshConcurrentCalls) {
  sockaddr_in ipv4_address = {
      .sin_family = AF_INET,
      .sin_addr = {{{10, 0, 0, 1}}},
  };
  IP_ADAPTER_UNICAST_ADDRESS unicast_address = {};
  unicast_address.Address = {
      .lpSockaddr = reinterpret_cast<sockaddr*>(&ipv4_address),
      .iSockaddrLength = sizeof(ipv4_address),
  };
  wchar_t description[] = L"Test Wi-Fi";

  NetworkInfo network_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses =
          [&](ULONG /*family*/, ULONG /*flags*/, PVOID /*reserved*/,
              IP_ADAPTER_ADDRESSES* adapter_addresses,
              PULONG /*size_pointer*/) -> ULONG {
        std::memset(adapter_addresses, 0, sizeof(IP_ADAPTER_ADDRESSES));
        adapter_addresses->OperStatus = IfOperStatusUp;
        adapter_addresses->IfType = IF_TYPE_IEEE80211;
        adapter_addresses->IfIndex = 3;
        adapter_addresses->Description = description;
        adapter_addresses->FirstUnicastAddress = &unicast_address;
        return NO_ERROR;
      },
  });

  constexpr int kThreadCount = 4;
  constexpr int kIterationsPerThread = 5;
  std::atomic<int> successes = 0;
  std::unique_ptr<ThreadPool> thread_pool = ThreadPool::Create(kThreadCount);
  ASSERT_NE(thread_pool, nullptr);
  for (int i = 0; i < kThreadCount; ++i) {
    ASSERT_TRUE(thread_pool->Run([&]() {
      for (int j = 0; j < kIterationsPerThread; ++j) {
        if (network_info.Refresh()) {
          ++successes;
        }
      }
    }));
  }
  thread_pool->ShutDown();
  EXPECT_EQ(successes.load(), kThreadCount * kIterationsPerThread);
}

TEST_F(NetworkInfoTest, RefreshFailsWhenNetworkApiCallbacksNull) {
  NetworkInfo null_allocator_info(NetworkInfo::NetworkApi{
      .allocate_buffer = nullptr,
  });
  EXPECT_FALSE(null_allocator_info.Refresh());

  NetworkInfo null_get_adapters_info(NetworkInfo::NetworkApi{
      .get_adapters_addresses = nullptr,
  });
  EXPECT_FALSE(null_get_adapters_info.Refresh());
}

}  // namespace
}  // namespace nearby::windows
