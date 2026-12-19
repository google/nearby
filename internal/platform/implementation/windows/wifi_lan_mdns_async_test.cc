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

#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "gmock/gmock.h"
#include "protobuf-matchers/protocol-buffer-matchers.h"
#include "gtest/gtest.h"
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "internal/flags/nearby_flags.h"
#include "internal/platform/flags/nearby_platform_feature_flags.h"
#include "internal/platform/implementation/windows/thread_pool.h"
#include "internal/platform/implementation/windows/wifi_lan.h"

namespace nearby::windows {
namespace {

using ::testing::Pair;
using ::testing::UnorderedElementsAre;

constexpr absl::Duration kShortTimeout = absl::Milliseconds(50);
constexpr absl::Duration kGenerousTimeout = absl::Seconds(5);

WifiLanMdnsAsync::DnsApi MakeTestDnsApi(
    absl::Duration deregister_timeout = kShortTimeout) {
  WifiLanMdnsAsync::DnsApi api;
  api.deregister_timeout = deregister_timeout;
  api.get_host_name = []() { return std::optional<std::wstring>(L"test-host"); };
  api.free_instance = [](PDNS_SERVICE_INSTANCE) {};
  api.register_service = [](PDNS_SERVICE_REGISTER_REQUEST request,
                            PDNS_SERVICE_CANCEL cancel) -> DWORD {
    if (cancel != nullptr) {
      cancel->reserved = request;
    }
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };
  api.cancel_register = [](PDNS_SERVICE_CANCEL cancel) -> DWORD {
    if (cancel != nullptr) {
      cancel->reserved = nullptr;
    }
    return ERROR_SUCCESS;
  };
  api.deregister_service = [](PDNS_SERVICE_REGISTER_REQUEST request,
                              PDNS_SERVICE_CANCEL) -> DWORD {
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };
  return api;
}

TEST(WifiLanMdnsAsyncTest, StartAndStopAfterRegistrationCompletes) {
  int free_instance_calls = 0;
  int cancel_calls = 0;
  DNS_SERVICE_INSTANCE dummy_instance = {};
  PDNS_SERVICE_REGISTER_REQUEST registered_request = nullptr;
  DNS_SERVICE_REGISTER_REQUEST registered_request_snapshot = {};
  PDNS_SERVICE_CANCEL registered_cancel = nullptr;
  PDNS_SERVICE_REGISTER_REQUEST deregistered_request = nullptr;
  DNS_SERVICE_REGISTER_REQUEST deregistered_request_snapshot = {};
  std::wstring captured_instance_name;
  std::wstring captured_host_name;
  WORD captured_port = 0;
  absl::flat_hash_map<std::wstring, std::wstring> captured_txt;
  absl::Notification register_callback_done;
  std::unique_ptr<ThreadPool> thread_pool = ThreadPool::Create(2);
  ASSERT_NE(thread_pool, nullptr);

  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kGenerousTimeout);
  api.free_instance = [&](PDNS_SERVICE_INSTANCE instance) {
    EXPECT_EQ(instance, &dummy_instance);
    ++free_instance_calls;
  };
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                             PDNS_SERVICE_CANCEL cancel) -> DWORD {
    EXPECT_NE(cancel, nullptr);
    registered_request = request;
    registered_request_snapshot = *request;
    registered_cancel = cancel;
    captured_instance_name = request->pServiceInstance->pszInstanceName;
    captured_host_name = request->pServiceInstance->pszHostName;
    captured_port = request->pServiceInstance->wPort;
    for (DWORD i = 0; i < request->pServiceInstance->dwPropertyCount; ++i) {
      captured_txt[request->pServiceInstance->keys[i]] =
          request->pServiceInstance->values[i];
    }
    auto cb = request->pRegisterCompletionCallback;
    PVOID ctx = request->pQueryContext;
    EXPECT_TRUE(thread_pool->Run([cb, ctx, &dummy_instance,
                                  &register_callback_done]() {
      cb(ERROR_SUCCESS, ctx, &dummy_instance);
      register_callback_done.Notify();
    }));
    return DNS_REQUEST_PENDING;
  };
  api.cancel_register = [&](PDNS_SERVICE_CANCEL cancel) -> DWORD {
    EXPECT_EQ(cancel, registered_cancel);
    ++cancel_calls;
    return ERROR_SUCCESS;
  };
  api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                               PDNS_SERVICE_CANCEL cancel) -> DWORD {
    EXPECT_EQ(cancel, nullptr);
    deregistered_request = request;
    deregistered_request_snapshot = *request;
    auto cb = request->pRegisterCompletionCallback;
    PVOID ctx = request->pQueryContext;
    EXPECT_TRUE(
        thread_pool->Run([cb, ctx]() { cb(ERROR_SUCCESS, ctx, nullptr); }));
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234,
                                    {{"k1", "v1"}, {"k2", "v2"}}));
  EXPECT_TRUE(
      register_callback_done.WaitForNotificationWithTimeout(kGenerousTimeout));
  EXPECT_EQ(captured_instance_name, L"svc._nearby._tcp.local");
  EXPECT_EQ(captured_host_name, L"test-host.local");
  EXPECT_EQ(captured_port, 1234);
  EXPECT_THAT(captured_txt,
              UnorderedElementsAre(Pair(L"k1", L"v1"), Pair(L"k2", L"v2")));
  EXPECT_EQ(free_instance_calls, 1);

  EXPECT_TRUE(mdns.StopMdnsService());
  EXPECT_EQ(cancel_calls, 1);
  EXPECT_EQ(deregistered_request, registered_request);
  EXPECT_EQ(std::memcmp(&registered_request_snapshot,
                        &deregistered_request_snapshot,
                        sizeof(DNS_SERVICE_REGISTER_REQUEST)),
            0);

  thread_pool->ShutDown();
}

TEST(WifiLanMdnsAsyncTest, StopBeforeCallbackCancelsAndSkipsDeregister) {
  PDNS_SERVICE_REGISTER_COMPLETE pending_cb = nullptr;
  PVOID pending_ctx = nullptr;
  int cancel_calls = 0;
  int deregister_calls = 0;

  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kGenerousTimeout);
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                             PDNS_SERVICE_CANCEL cancel) -> DWORD {
    EXPECT_NE(cancel, nullptr);
    pending_cb = request->pRegisterCompletionCallback;
    pending_ctx = request->pQueryContext;
    return DNS_REQUEST_PENDING;
  };
  api.cancel_register = [&](PDNS_SERVICE_CANCEL) -> DWORD {
    ++cancel_calls;
    // Simulate dnsapi.dll invoking the callback with ERROR_CANCELLED before
    // DnsServiceRegisterCancel returns.
    pending_cb(ERROR_CANCELLED, pending_ctx, nullptr);
    return ERROR_SUCCESS;
  };
  api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                               PDNS_SERVICE_CANCEL) -> DWORD {
    ++deregister_calls;
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  // StartMdnsService returns immediately without waiting for callback.
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  ASSERT_NE(pending_cb, nullptr);

  EXPECT_TRUE(mdns.StopMdnsService());
  EXPECT_EQ(cancel_calls, 1);
  EXPECT_EQ(deregister_calls, 0);
}

TEST(WifiLanMdnsAsyncTest,
     StopDuringCancelRaceWhereRegisterCompletesCallsDeregister) {
  PDNS_SERVICE_REGISTER_COMPLETE pending_cb = nullptr;
  PVOID pending_ctx = nullptr;
  int cancel_calls = 0;
  int deregister_calls = 0;

  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kGenerousTimeout);
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                             PDNS_SERVICE_CANCEL) -> DWORD {
    pending_cb = request->pRegisterCompletionCallback;
    pending_ctx = request->pQueryContext;
    return DNS_REQUEST_PENDING;
  };
  api.cancel_register = [&](PDNS_SERVICE_CANCEL) -> DWORD {
    ++cancel_calls;
    // Simulate registration completing with ERROR_SUCCESS right before cancel
    // took effect; callback runs before DnsServiceRegisterCancel returns.
    pending_cb(ERROR_SUCCESS, pending_ctx, nullptr);
    return ERROR_SUCCESS;
  };
  api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                               PDNS_SERVICE_CANCEL) -> DWORD {
    ++deregister_calls;
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_TRUE(mdns.StopMdnsService());
  EXPECT_EQ(cancel_calls, 1);
  EXPECT_EQ(deregister_calls, 1);
}

TEST(WifiLanMdnsAsyncTest, StopAfterAsyncRegisterErrorSkipsDeregister) {
  int cancel_calls = 0;
  int deregister_calls = 0;

  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kGenerousTimeout);
  api.register_service = [](PDNS_SERVICE_REGISTER_REQUEST request,
                            PDNS_SERVICE_CANCEL) -> DWORD {
    request->pRegisterCompletionCallback(ERROR_ACCESS_DENIED,
                                         request->pQueryContext, nullptr);
    return DNS_REQUEST_PENDING;
  };
  api.cancel_register = [&](PDNS_SERVICE_CANCEL) -> DWORD {
    ++cancel_calls;
    return ERROR_SUCCESS;
  };
  api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                               PDNS_SERVICE_CANCEL) -> DWORD {
    ++deregister_calls;
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_TRUE(mdns.StopMdnsService());
  EXPECT_EQ(cancel_calls, 1);
  EXPECT_EQ(deregister_calls, 0);
}

TEST(WifiLanMdnsAsyncTest, StartMdnsServiceFailsWhenRegisterReturnsError) {
  int register_calls = 0;
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                             PDNS_SERVICE_CANCEL) -> DWORD {
    ++register_calls;
    if (register_calls == 1) {
      return ERROR_INVALID_PARAMETER;
    }
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_FALSE(
      mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {{"k1", "v1"}}));
  EXPECT_TRUE(
      mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {{"k1", "v1"}}));
  EXPECT_TRUE(mdns.StopMdnsService());
}

TEST(WifiLanMdnsAsyncTest, StartMdnsServiceFailsWhenGetHostNameFails) {
  int register_calls = 0;
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.get_host_name = []() -> std::optional<std::wstring> {
    return std::nullopt;
  };
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                             PDNS_SERVICE_CANCEL) -> DWORD {
    ++register_calls;
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_FALSE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_EQ(register_calls, 0);
}

TEST(WifiLanMdnsAsyncTest, StartMdnsServiceFailsWhenAlreadyStarted) {
  int register_calls = 0;
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                             PDNS_SERVICE_CANCEL) -> DWORD {
    ++register_calls;
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_FALSE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_EQ(register_calls, 1);
  EXPECT_TRUE(mdns.StopMdnsService());
}

TEST(WifiLanMdnsAsyncTest, StopMdnsServiceSucceedsWhenNotStarted) {
  int deregister_calls = 0;
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                               PDNS_SERVICE_CANCEL) -> DWORD {
    ++deregister_calls;
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StopMdnsService());
  EXPECT_EQ(deregister_calls, 0);
}

TEST(WifiLanMdnsAsyncTest, StopMdnsServiceFailsWhenDeregisterReturnsError) {
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.deregister_service = [](PDNS_SERVICE_REGISTER_REQUEST,
                              PDNS_SERVICE_CANCEL) -> DWORD {
    return ERROR_INVALID_PARAMETER;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_FALSE(mdns.StopMdnsService());
}

TEST(WifiLanMdnsAsyncTest,
     StopMdnsServiceSucceedsAsyncWhenDeregisterCallbackReturnsError) {
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.deregister_service = [](PDNS_SERVICE_REGISTER_REQUEST request,
                              PDNS_SERVICE_CANCEL) -> DWORD {
    request->pRegisterCompletionCallback(ERROR_ACCESS_DENIED,
                                         request->pQueryContext, nullptr);
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_TRUE(mdns.StopMdnsService());
  // Subsequent start should proceed without blocking on the failed deregister.
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  EXPECT_TRUE(mdns.StopMdnsService());
}

TEST(WifiLanMdnsAsyncTest,
     StopMdnsServiceReturnsImmediatelyAndLateCallbackAfterDestructionIsSafe) {
  PDNS_SERVICE_REGISTER_COMPLETE delayed_cb = nullptr;
  PVOID delayed_ctx = nullptr;
  std::unique_ptr<ThreadPool> thread_pool = ThreadPool::Create(1);
  ASSERT_NE(thread_pool, nullptr);

  {
    WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
    api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                                 PDNS_SERVICE_CANCEL) -> DWORD {
      delayed_cb = request->pRegisterCompletionCallback;
      delayed_ctx = request->pQueryContext;
      return DNS_REQUEST_PENDING;
    };

    WifiLanMdnsAsync mdns(std::move(api));
    EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
    EXPECT_TRUE(mdns.StopMdnsService());
  }  // WifiLanMdnsAsync destroyed while deregister callback is still pending.

  ASSERT_NE(delayed_cb, nullptr);
  EXPECT_TRUE(thread_pool->Run(
      [&]() { delayed_cb(ERROR_SUCCESS, delayed_ctx, nullptr); }));
  thread_pool->ShutDown();
}

TEST(WifiLanMdnsAsyncTest,
     StartMdnsServiceWaitsForPendingDeregistrationFromPreviousStop) {
  PDNS_SERVICE_REGISTER_COMPLETE delayed_cb = nullptr;
  PVOID delayed_ctx = nullptr;
  std::atomic<bool> deregister_completed{false};
  bool deregister_completed_before_second_register = false;
  int register_calls = 0;
  int deregister_calls = 0;
  std::unique_ptr<ThreadPool> thread_pool = ThreadPool::Create(1);
  ASSERT_NE(thread_pool, nullptr);

  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kGenerousTimeout);
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                             PDNS_SERVICE_CANCEL) -> DWORD {
    ++register_calls;
    if (register_calls == 2) {
      deregister_completed_before_second_register = deregister_completed.load();
    }
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };
  api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                               PDNS_SERVICE_CANCEL) -> DWORD {
    ++deregister_calls;
    if (deregister_calls == 1) {
      delayed_cb = request->pRegisterCompletionCallback;
      delayed_ctx = request->pQueryContext;
      return DNS_REQUEST_PENDING;
    }
    request->pRegisterCompletionCallback(ERROR_SUCCESS, request->pQueryContext,
                                         nullptr);
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  // StopMdnsService returns immediately while deregister callback is pending.
  EXPECT_TRUE(mdns.StopMdnsService());
  ASSERT_NE(delayed_cb, nullptr);

  // Complete the pending deregistration while StartMdnsService() is waiting.
  ASSERT_TRUE(thread_pool
                  ->Run(
                      [&]() {
                        deregister_completed.store(true);
                        delayed_cb(ERROR_SUCCESS, delayed_ctx, nullptr);
                      },
                      absl::Milliseconds(30))
                  .has_value());

  EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  thread_pool->ShutDown();

  EXPECT_TRUE(deregister_completed_before_second_register);
  EXPECT_TRUE(mdns.StopMdnsService());
}

TEST(WifiLanMdnsAsyncTest,
     StartMdnsServiceProceedsAfterPendingDeregistrationTimeout) {
  PDNS_SERVICE_REGISTER_COMPLETE delayed_cb = nullptr;
  PVOID delayed_ctx = nullptr;
  int register_calls = 0;
  int deregister_calls = 0;
  std::unique_ptr<ThreadPool> thread_pool = ThreadPool::Create(1);
  ASSERT_NE(thread_pool, nullptr);

  {
    WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kShortTimeout);
    api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                               PDNS_SERVICE_CANCEL) -> DWORD {
      ++register_calls;
      request->pRegisterCompletionCallback(ERROR_SUCCESS,
                                           request->pQueryContext, nullptr);
      return DNS_REQUEST_PENDING;
    };
    api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                                 PDNS_SERVICE_CANCEL) -> DWORD {
      ++deregister_calls;
      if (deregister_calls == 1) {
        delayed_cb = request->pRegisterCompletionCallback;
        delayed_ctx = request->pQueryContext;
        return DNS_REQUEST_PENDING;
      }
      request->pRegisterCompletionCallback(ERROR_SUCCESS,
                                           request->pQueryContext, nullptr);
      return DNS_REQUEST_PENDING;
    };

    WifiLanMdnsAsync mdns(std::move(api));
    EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
    EXPECT_TRUE(mdns.StopMdnsService());
    ASSERT_NE(delayed_cb, nullptr);

    // Deregistration callback does not fire before kShortTimeout; second start
    // should still proceed.
    EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
    EXPECT_EQ(register_calls, 2);
    EXPECT_TRUE(mdns.StopMdnsService());
  }

  // Late deregistration callback from the first registration remains safe even
  // after WifiLanMdnsAsync has been destroyed.
  EXPECT_TRUE(thread_pool->Run(
      [&]() { delayed_cb(ERROR_SUCCESS, delayed_ctx, nullptr); }));
  thread_pool->ShutDown();
}

TEST(WifiLanMdnsAsyncTest,
     StopWhenCancelReturnsBeforeCallbackSkipsDeregisterAndKeepsStateAlive) {
  PDNS_SERVICE_REGISTER_COMPLETE pending_cb = nullptr;
  PVOID pending_ctx = nullptr;
  int deregister_calls = 0;
  std::unique_ptr<ThreadPool> thread_pool = ThreadPool::Create(1);
  ASSERT_NE(thread_pool, nullptr);

  {
    WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi(kGenerousTimeout);
    api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                               PDNS_SERVICE_CANCEL) -> DWORD {
      pending_cb = request->pRegisterCompletionCallback;
      pending_ctx = request->pQueryContext;
      return DNS_REQUEST_PENDING;
    };
    api.cancel_register = [](PDNS_SERVICE_CANCEL) -> DWORD {
      // Simulate cancel failing / returning before the callback runs.
      return ERROR_INVALID_PARAMETER;
    };
    api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                                 PDNS_SERVICE_CANCEL) -> DWORD {
      ++deregister_calls;
      return DNS_REQUEST_PENDING;
    };

    WifiLanMdnsAsync mdns(std::move(api));
    EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
    EXPECT_FALSE(mdns.StopMdnsService());
    EXPECT_EQ(deregister_calls, 0);
  }  // WifiLanMdnsAsync destroyed while registration callback is still pending.

  ASSERT_NE(pending_cb, nullptr);
  EXPECT_TRUE(thread_pool->Run(
      [&]() { pending_cb(ERROR_CANCELLED, pending_ctx, nullptr); }));
  thread_pool->ShutDown();
  EXPECT_EQ(deregister_calls, 0);
}

TEST(WifiLanMdnsAsyncTest, StartMdnsServiceFailsWhenPortIsOutOfRange) {
  int register_calls = 0;
  WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
  api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                             PDNS_SERVICE_CANCEL) -> DWORD {
    ++register_calls;
    return DNS_REQUEST_PENDING;
  };

  WifiLanMdnsAsync mdns(std::move(api));
  EXPECT_FALSE(mdns.StartMdnsService("svc", "_nearby._tcp.", 0, {}));
  EXPECT_FALSE(mdns.StartMdnsService("svc", "_nearby._tcp.", -1, {}));
  EXPECT_FALSE(mdns.StartMdnsService("svc", "_nearby._tcp.", 65536, {}));
  EXPECT_EQ(register_calls, 0);
}

TEST(WifiLanMdnsAsyncTest, WifiLanMediumSelectsMdnsImplementationByFlag) {
  const auto& flag = platform::config_package_nearby::nearby_platform_feature::
      kUseAsyncWifiLanMdns;

  NearbyFlags::GetInstance().OverrideBoolFlagValue(flag, false);
  {
    WifiLanMedium medium;
    EXPECT_FALSE(medium.IsUsingAsyncMdnsForTesting());
  }

  NearbyFlags::GetInstance().OverrideBoolFlagValue(flag, true);
  {
    WifiLanMedium medium;
    EXPECT_TRUE(medium.IsUsingAsyncMdnsForTesting());
  }

  NearbyFlags::GetInstance().ResetOverridedValues();
}

TEST(WifiLanMdnsAsyncTest, DestructorCancelsPendingRegistration) {
  PDNS_SERVICE_REGISTER_COMPLETE pending_cb = nullptr;
  PVOID pending_ctx = nullptr;
  int cancel_calls = 0;
  int deregister_calls = 0;

  {
    WifiLanMdnsAsync::DnsApi api = MakeTestDnsApi();
    api.register_service = [&](PDNS_SERVICE_REGISTER_REQUEST request,
                               PDNS_SERVICE_CANCEL) -> DWORD {
      pending_cb = request->pRegisterCompletionCallback;
      pending_ctx = request->pQueryContext;
      return DNS_REQUEST_PENDING;
    };
    api.cancel_register = [&](PDNS_SERVICE_CANCEL) -> DWORD {
      ++cancel_calls;
      pending_cb(ERROR_CANCELLED, pending_ctx, nullptr);
      return ERROR_SUCCESS;
    };
    api.deregister_service = [&](PDNS_SERVICE_REGISTER_REQUEST,
                                 PDNS_SERVICE_CANCEL) -> DWORD {
      ++deregister_calls;
      return DNS_REQUEST_PENDING;
    };

    WifiLanMdnsAsync mdns(std::move(api));
    EXPECT_TRUE(mdns.StartMdnsService("svc", "_nearby._tcp.", 1234, {}));
  }

  EXPECT_EQ(cancel_calls, 1);
  EXPECT_EQ(deregister_calls, 0);
}

}  // namespace
}  // namespace nearby::windows
