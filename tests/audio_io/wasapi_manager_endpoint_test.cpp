// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_endpoint_monitor.h"
#include "wasapi_monitor_test_support.h"
#include "wasapi_text.h"

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>

#include <gtest/gtest.h>

#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace orpheus {
namespace detail {
std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory,
    std::function<std::unique_ptr<WasapiEndpointMonitor>()> endpoint_monitor_factory);
} // namespace detail

namespace {

using namespace std::chrono_literals;
using test::CallbackLog;
using test::FakeNotifierHub;
using test::ManualMonitorClock;

constexpr WasapiEndpointMonitorTiming kTiming{100ms, 1000ms};

/// A manager whose endpoint monitor listens to a fake notification source.
struct ManagerRig {
  FakeNotifierHub hub;
  std::shared_ptr<ManualMonitorClock> clock = std::make_shared<ManualMonitorClock>();
  std::atomic<int> monitors_created{0};
  std::unique_ptr<IAudioDriverManager> manager = detail::createAudioDriverManagerForTesting(
      [](const std::string&) -> std::unique_ptr<IAudioDriver> { return nullptr; },
      [this] {
        monitors_created.fetch_add(1);
        return std::make_unique<WasapiEndpointMonitor>(hub.factory(), kTiming, clock);
      });
};

TEST(WasapiManagerEndpointTest, EndpointChangesReachTheCallback) {
  ManagerRig rig;
  CallbackLog log;
  rig.manager->setEndpointChangeCallback(log.callback());
  ASSERT_TRUE(rig.hub.registered());

  rig.hub.emit(detail::WasapiEndpointEvent::Removed);
  rig.hub.emit(detail::WasapiEndpointEvent::StateChanged);
  ASSERT_TRUE(rig.clock->awaitWaits(1));
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));
  EXPECT_NE(log.lastThread(), std::this_thread::get_id());

  rig.manager->setEndpointChangeCallback({});
  EXPECT_FALSE(rig.hub.registered());
}

TEST(WasapiManagerEndpointTest, TheMonitorIsCreatedOnFirstUseAndKept) {
  ManagerRig rig;
  EXPECT_EQ(rig.monitors_created.load(), 0);
  rig.manager->setEndpointChangeCallback([] {});
  rig.manager->setEndpointChangeCallback([] {});
  rig.manager->setEndpointChangeCallback({});
  rig.manager->setEndpointChangeCallback([] {});
  EXPECT_EQ(rig.monitors_created.load(), 1);
  EXPECT_EQ(rig.hub.created(), 2u);
}

TEST(WasapiManagerEndpointTest, DestroyingTheManagerStopsMonitoring) {
  ManagerRig rig;
  CallbackLog log;
  rig.manager->setEndpointChangeCallback(log.callback());
  ASSERT_TRUE(rig.hub.registered());

  rig.manager.reset();
  EXPECT_FALSE(rig.hub.registered());
  EXPECT_EQ(rig.hub.destroyed(), 1u);
  EXPECT_EQ(log.count(), 0u);
}

// The scenarios below block on the monitor worker, so they run detached and own
// their state: a deadlock fails the test after a bounded wait.
struct ReentrantScenario {
  ManagerRig rig;
  std::promise<void> callback_entered;
  std::promise<void> clear_in_progress;
  std::promise<void> finished;
  std::atomic<bool> callback_ran{false};
  std::atomic<bool> destroyed_seen{false};
  std::atomic<bool> getters_returned{false};
  bool registered_after_clear{true};
};

TEST(WasapiManagerEndpointTest, CallbackMayUseTheManagerWhileAnotherThreadClearsIt) {
  // Clearing the callback joins the monitor worker. A callback in flight calls
  // manager getters that take the manager's state mutex, so the clear must not
  // hold that mutex across the join.
  auto scenario = std::make_shared<ReentrantScenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    ReentrantScenario& s = *scenario;
    std::shared_future<void> clearing = s.clear_in_progress.get_future().share();
    s.rig.manager->setEndpointChangeCallback([&s, clearing] {
      if (s.callback_ran.exchange(true)) {
        return;
      }
      s.callback_entered.set_value();
      clearing.wait();
      const bool idle = !s.rig.manager->getCurrentDevice().has_value() &&
                        s.rig.manager->getActiveDriver() == nullptr &&
                        s.rig.manager->getDeviceInfo("dummy").has_value();
      s.getters_returned.store(idle);
    });
    s.rig.hub.setOnNotifierDestroyed([&s] {
      if (!s.destroyed_seen.exchange(true)) {
        s.clear_in_progress.set_value();
      }
    });
    s.rig.hub.emit();
    s.rig.clock->awaitWaits(1);
    s.rig.clock->advance(100ms);
    s.callback_entered.get_future().wait();

    s.rig.manager->setEndpointChangeCallback({});
    s.registered_after_clear = s.rig.hub.registered();
    s.rig.manager.reset();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "clearing the endpoint callback deadlocked against a getter in that callback";
  EXPECT_TRUE(scenario->getters_returned.load());
  EXPECT_FALSE(scenario->registered_after_clear);
}

TEST(WasapiManagerEndpointTest, CallbackMayEnumerateEndpointsAndDestroyTheManager) {
  auto scenario = std::make_shared<ReentrantScenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    ReentrantScenario& s = *scenario;
    s.rig.manager->setEndpointChangeCallback([&s] {
      // A host re-enumerates from the callback, then drops the manager.
      s.getters_returned.store(!s.rig.manager->enumerateEndpointCapabilities().empty());
      s.rig.manager.reset();
      s.callback_entered.set_value();
    });
    s.rig.hub.emit();
    s.rig.clock->awaitWaits(1);
    s.rig.clock->advance(100ms);
    s.callback_entered.get_future().wait();
    s.registered_after_clear = s.rig.hub.registered();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "destroying the manager from the endpoint callback deadlocked";
  EXPECT_TRUE(scenario->getters_returned.load());
  EXPECT_FALSE(scenario->registered_after_clear);
}

TEST(WasapiManagerEndpointTest, RegistersAndClearsAgainstTheSystemEnumerator) {
  // The real notifier registers with the MMDevice enumerator (or is refused on
  // a machine without one); either way registering and clearing return.
  struct Scenario {
    std::promise<void> finished;
  };
  auto scenario = std::make_shared<Scenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    auto manager = createAudioDriverManager();
    manager->setEndpointChangeCallback([] {});
    manager->setEndpointChangeCallback([] {});
    manager->setEndpointChangeCallback({});
    manager->setEndpointChangeCallback([] {});
    manager.reset();
    scenario->finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(30s), std::future_status::ready)
      << "the system endpoint monitor did not register and clear";
}

// --- Single-endpoint lookup against the real enumerator ----------------------

std::vector<std::string> endpointIds(EDataFlow flow, DWORD state_mask) {
  std::vector<std::string> ids;
  CO_MTA_USAGE_COOKIE cookie = nullptr;
  if (FAILED(CoIncrementMTAUsage(&cookie))) {
    return ids;
  }
  IMMDeviceEnumerator* enumerator = nullptr;
  IMMDeviceCollection* collection = nullptr;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                 __uuidof(IMMDeviceEnumerator),
                                 reinterpret_cast<void**>(&enumerator))) &&
      SUCCEEDED(enumerator->EnumAudioEndpoints(flow, state_mask, &collection))) {
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT index = 0; index < count; ++index) {
      IMMDevice* device = nullptr;
      if (FAILED(collection->Item(index, &device))) {
        continue;
      }
      LPWSTR id = nullptr;
      if (SUCCEEDED(device->GetId(&id))) {
        ids.push_back("wasapi:" + detail::wasapiWideToUtf8(id));
        CoTaskMemFree(id);
      }
      device->Release();
    }
  }
  if (collection != nullptr) {
    collection->Release();
  }
  if (enumerator != nullptr) {
    enumerator->Release();
  }
  CoDecrementMTAUsage(cookie);
  return ids;
}

TEST(WasapiManagerEndpointTest, LookupOfAnIdThatDoesNotResolveReturnsNothing) {
  auto manager = createAudioDriverManager();
  const std::vector<std::string> ids = {"wasapi:",
                                        "wasapi:{0.0.0.00000000}.{00000000-0000-0000-0000-"
                                        "000000000000}",
                                        "wasapi:not an endpoint id", "wasapi:\xFF\xFE"};
  for (const std::string& id : ids) {
    SCOPED_TRACE(id);
    EXPECT_FALSE(manager->getEndpointCapabilities(id).has_value());
    EXPECT_FALSE(manager->getDeviceInfo(id).has_value());
  }
}

TEST(WasapiManagerEndpointTest, LookupOfACaptureEndpointReturnsNothing) {
  const auto ids = endpointIds(eCapture, DEVICE_STATE_ACTIVE);
  if (ids.empty()) {
    GTEST_SKIP() << "no active capture endpoint on this machine";
  }
  auto manager = createAudioDriverManager();
  for (const std::string& id : ids) {
    SCOPED_TRACE(id);
    EXPECT_FALSE(manager->getEndpointCapabilities(id).has_value());
    EXPECT_FALSE(manager->getDeviceInfo(id).has_value());
  }
}

TEST(WasapiManagerEndpointTest, LookupOfAnInactiveRenderEndpointReturnsNothing) {
  const auto ids = endpointIds(eRender, DEVICE_STATE_DISABLED | DEVICE_STATE_NOTPRESENT |
                                            DEVICE_STATE_UNPLUGGED);
  if (ids.empty()) {
    GTEST_SKIP() << "no inactive render endpoint on this machine";
  }
  auto manager = createAudioDriverManager();
  for (const std::string& id : ids) {
    SCOPED_TRACE(id);
    EXPECT_FALSE(manager->getEndpointCapabilities(id).has_value());
    EXPECT_FALSE(manager->getDeviceInfo(id).has_value());
  }
}

TEST(WasapiManagerEndpointTest, LookupMatchesEnumerationForEveryActiveRenderEndpoint) {
  auto manager = createAudioDriverManager();
  const auto devices = manager->enumerateDevices();
  const auto endpoints = manager->enumerateEndpointCapabilities();
  size_t checked = 0;
  for (const auto& device : devices) {
    if (device.driverType != "WASAPI") {
      continue;
    }
    ++checked;
    SCOPED_TRACE(device.deviceId);

    const auto info = manager->getDeviceInfo(device.deviceId);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->name, device.name);
    EXPECT_EQ(info->maxChannels, device.maxChannels);
    EXPECT_EQ(info->isDefaultDevice, device.isDefaultDevice);
    EXPECT_EQ(info->supportedSampleRates, device.supportedSampleRates);
    EXPECT_EQ(info->supportedBufferSizes, device.supportedBufferSizes);

    const auto found = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint) {
      return endpoint.device_id == device.deviceId;
    });
    ASSERT_NE(found, endpoints.end());
    const auto direct = manager->getEndpointCapabilities(device.deviceId);
    ASSERT_TRUE(direct.has_value());
    EXPECT_EQ(direct->display_name, found->display_name);
    EXPECT_EQ(direct->availability, found->availability);
    EXPECT_EQ(direct->is_default_output, found->is_default_output);
    EXPECT_EQ(direct->output_channels.size(), found->output_channels.size());
    EXPECT_EQ(direct->nominal_sample_rate, found->nominal_sample_rate);
    EXPECT_EQ(direct->supported_sample_rates, found->supported_sample_rates);
    EXPECT_EQ(direct->supported_buffer_sizes, found->supported_buffer_sizes);
  }
  if (checked == 0) {
    GTEST_SKIP() << "no active render endpoint on this machine";
  }
}

TEST(WasapiManagerEndpointTest, EndpointsWithUnreadableFormatsStayListedAsUnavailable) {
  // An endpoint held by another application or served by a failing driver is
  // not dropped; it reports FormatUnavailable with no channels. Every
  // enumerated endpoint is either fully described or such an endpoint.
  auto manager = createAudioDriverManager();
  for (const auto& endpoint : manager->enumerateEndpointCapabilities()) {
    if (endpoint.device_id.rfind("wasapi:", 0) != 0) {
      continue;
    }
    SCOPED_TRACE(endpoint.device_id);
    EXPECT_TRUE(endpoint.supports_output);
    if (endpoint.availability == AudioEndpointAvailability::Available) {
      EXPECT_FALSE(endpoint.output_channels.empty());
      EXPECT_GT(endpoint.nominal_sample_rate, 0u);
    } else {
      EXPECT_EQ(endpoint.availability, AudioEndpointAvailability::FormatUnavailable);
      EXPECT_TRUE(endpoint.output_channels.empty());
      EXPECT_EQ(endpoint.nominal_sample_rate, 0u);
    }
  }
}

TEST(WasapiManagerEndpointTest, EnumerationLeavesACallersApartmentAlone) {
  // A JUCE host calls from a single-threaded-apartment thread. Enumeration must
  // neither fail there nor change the thread's apartment.
  auto manager = createAudioDriverManager();
  const auto expected = manager->enumerateEndpointCapabilities();

  std::vector<AudioEndpointCapabilities> from_apartment;
  HRESULT apartment_reentry = E_FAIL;
  std::thread([&] {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
      return;
    }
    from_apartment = manager->enumerateEndpointCapabilities();
    manager->getEndpointCapabilities("wasapi:{0.0.0.00000000}.{unresolvable}");
    // Initializing the same apartment again reports S_FALSE only while the
    // thread is still in it.
    apartment_reentry = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(apartment_reentry)) {
      CoUninitialize();
    }
    CoUninitialize();
  }).join();

  EXPECT_EQ(apartment_reentry, S_FALSE);
  ASSERT_EQ(from_apartment.size(), expected.size());
  for (size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(from_apartment[index].device_id, expected[index].device_id);
  }
}

} // namespace
} // namespace orpheus

#endif
