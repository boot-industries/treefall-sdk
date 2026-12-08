// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_endpoint_monitor.h"
#include "wasapi_monitor_test_support.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <thread>

namespace orpheus {
namespace {

using namespace std::chrono_literals;
using detail::WasapiEndpointEvent;
using test::CallbackLog;
using test::FakeNotifierHub;
using test::ManualMonitorClock;

constexpr WasapiEndpointMonitorTiming kTiming{100ms, 1000ms};

/// A monitor on a fake notification source and a hand-driven clock. Each
/// emitted notification makes the idle or waiting worker begin one more timed
/// wait, so a test sequences itself on those waits instead of on real time.
struct Rig {
  FakeNotifierHub hub;
  std::shared_ptr<ManualMonitorClock> clock = std::make_shared<ManualMonitorClock>();
  WasapiEndpointMonitor monitor{hub.factory(), kTiming, clock};
  size_t armed = 0;

  void emitAndAwaitArm(WasapiEndpointEvent event = WasapiEndpointEvent::StateChanged) {
    hub.emit(event);
    EXPECT_TRUE(clock->awaitWaits(++armed));
  }
};

TEST(WasapiEndpointMonitorTest, ABurstOfNotificationsGivesOneCallback) {
  Rig rig;
  CallbackLog log;
  rig.monitor.setCallback(log.callback());
  ASSERT_TRUE(rig.hub.registered());

  // Unplugging a device raises several notifications back to back.
  for (const auto event : {WasapiEndpointEvent::Removed, WasapiEndpointEvent::StateChanged,
                           WasapiEndpointEvent::DefaultRenderChanged,
                           WasapiEndpointEvent::FormatChanged, WasapiEndpointEvent::Added}) {
    rig.emitAndAwaitArm(event);
  }
  EXPECT_EQ(log.count(), 0u);

  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));

  // The burst left nothing pending: one more notification gives exactly one
  // more callback.
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(2));
  rig.monitor.setCallback({});
  EXPECT_EQ(log.count(), 2u);
}

TEST(WasapiEndpointMonitorTest, EachNotificationRestartsTheQuietPeriod) {
  Rig rig;
  CallbackLog log;
  rig.monitor.setCallback(log.callback());

  rig.emitAndAwaitArm();
  rig.clock->advance(90ms);
  rig.emitAndAwaitArm();
  rig.clock->advance(90ms);
  // 180 ms after the first notification, but only 90 ms after the last.
  rig.emitAndAwaitArm();
  rig.clock->advance(99ms);
  EXPECT_EQ(log.count(), 0u);

  rig.clock->advance(1ms);
  ASSERT_TRUE(log.awaitCount(1));
  rig.monitor.setCallback({});
  EXPECT_EQ(log.count(), 1u);
}

TEST(WasapiEndpointMonitorTest, TheLimitClipsAQuietPeriodThatWouldEndLater) {
  Rig rig;
  CallbackLog log;
  rig.monitor.setCallback(log.callback());

  rig.emitAndAwaitArm();
  for (int step = 0; step < 9; ++step) {
    rig.clock->advance(95ms);
    rig.emitAndAwaitArm();
  }
  // 855 ms in. The last notification's quiet period would end at 955 ms; the
  // next one, at 950 ms, would end at 1050 ms but is clipped to the 1000 ms limit.
  rig.clock->advance(95ms);
  rig.emitAndAwaitArm();
  rig.clock->advance(49ms);
  EXPECT_EQ(log.count(), 0u);
  rig.clock->advance(1ms);
  ASSERT_TRUE(log.awaitCount(1));
}

TEST(WasapiEndpointMonitorTest, CallbackRunsOnItsOwnThread) {
  Rig rig;
  CallbackLog log;
  rig.monitor.setCallback(log.callback());

  std::thread::id notification_thread;
  std::thread notifier([&] {
    notification_thread = std::this_thread::get_id();
    rig.hub.emit();
  });
  notifier.join();
  ASSERT_TRUE(rig.clock->awaitWaits(1));
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));

  EXPECT_NE(log.lastThread(), notification_thread);
  EXPECT_NE(log.lastThread(), std::this_thread::get_id());
}

TEST(WasapiEndpointMonitorTest, ReplacingTheCallbackKeepsMonitoringAndSwitchesDelivery) {
  Rig rig;
  CallbackLog first;
  CallbackLog second;
  rig.monitor.setCallback(first.callback());
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(first.awaitCount(1));

  rig.monitor.setCallback(second.callback());
  EXPECT_EQ(rig.hub.created(), 1u);
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(second.awaitCount(1));
  EXPECT_EQ(first.count(), 1u);
}

/// A callback that blocks inside the worker until released.
struct InFlightCallback {
  struct Outcome {
    bool returned_while_blocked;
    bool callback_finished_when_returned;
  };

  std::function<void()> callback() {
    return [this] {
      entered.set_value();
      released.wait();
      finished.store(true);
    };
  }

  bool awaitEntered() {
    return entered.get_future().wait_for(10s) == std::future_status::ready;
  }

  /// Runs `call` on another thread while the callback is still blocked, then
  /// releases the callback. The short wait only bounds how long a call that
  /// wrongly returns early gets to do so; a correct call waits for the release.
  Outcome runWhileBlocked(const std::function<void()>& call) {
    std::promise<void> started;
    std::promise<void> returned;
    auto returned_future = returned.get_future();
    std::atomic<bool> finished_when_returned{false};
    std::thread caller([&] {
      started.set_value();
      call();
      finished_when_returned.store(finished.load());
      returned.set_value();
    });
    started.get_future().wait();
    const bool early = returned_future.wait_for(50ms) == std::future_status::ready;
    release.set_value();
    caller.join();
    return {early, finished_when_returned.load()};
  }

  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<bool> finished{false};
};

TEST(WasapiEndpointMonitorTest, ReplacingTheCallbackWaitsForOneInFlight) {
  Rig rig;
  InFlightCallback in_flight;
  rig.monitor.setCallback(in_flight.callback());
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  CallbackLog second;
  const auto outcome =
      in_flight.runWhileBlocked([&] { rig.monitor.setCallback(second.callback()); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);

  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(second.awaitCount(1));
}

TEST(WasapiEndpointMonitorTest, ClearingJoinsTheWorkerAndUnregisters) {
  Rig rig;
  InFlightCallback in_flight;
  rig.monitor.setCallback(in_flight.callback());
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  const auto outcome = in_flight.runWhileBlocked([&] { rig.monitor.setCallback({}); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);
  EXPECT_FALSE(rig.hub.registered());
  EXPECT_EQ(rig.hub.destroyed(), 1u);
}

TEST(WasapiEndpointMonitorTest, ClearingDropsNotificationsStillSettling) {
  Rig rig;
  CallbackLog log;
  rig.monitor.setCallback(log.callback());
  rig.emitAndAwaitArm();

  rig.monitor.setCallback({});
  rig.clock->advance(10s);
  EXPECT_EQ(log.count(), 0u);

  // A notification after the clear reaches no one.
  rig.hub.emit();
  EXPECT_FALSE(rig.hub.registered());
  EXPECT_EQ(log.count(), 0u);
}

TEST(WasapiEndpointMonitorTest, DestroyingJoinsTheWorkerBeforeReturning) {
  FakeNotifierHub hub;
  auto clock = std::make_shared<ManualMonitorClock>();
  auto monitor = std::make_unique<WasapiEndpointMonitor>(hub.factory(), kTiming, clock);
  InFlightCallback in_flight;
  monitor->setCallback(in_flight.callback());
  hub.emit();
  ASSERT_TRUE(clock->awaitWaits(1));
  clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  const auto outcome = in_flight.runWhileBlocked([&] { monitor.reset(); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);
  EXPECT_FALSE(hub.registered());
  EXPECT_EQ(hub.destroyed(), 1u);
}

// A callback that clears the callback from inside itself leaves its worker
// detached and still running. A later clear or destruction from another thread
// has no worker to join, and must still wait for that callback.
TEST(WasapiEndpointMonitorTest, AClearWaitsForACallbackThatAlreadyClearedItself) {
  Rig rig;
  InFlightCallback in_flight;
  const std::function<void()> blocked = in_flight.callback();
  rig.monitor.setCallback([&rig, blocked] {
    rig.monitor.setCallback({});
    blocked();
  });
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  const auto outcome = in_flight.runWhileBlocked([&] { rig.monitor.setCallback({}); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);
}

TEST(WasapiEndpointMonitorTest, DestroyingWaitsForACallbackThatAlreadyClearedItself) {
  FakeNotifierHub hub;
  auto clock = std::make_shared<ManualMonitorClock>();
  auto monitor = std::make_unique<WasapiEndpointMonitor>(hub.factory(), kTiming, clock);
  InFlightCallback in_flight;
  const std::function<void()> blocked = in_flight.callback();
  WasapiEndpointMonitor* const raw_monitor = monitor.get();
  monitor->setCallback([raw_monitor, blocked] {
    raw_monitor->setCallback({});
    blocked();
  });
  hub.emit();
  ASSERT_TRUE(clock->awaitWaits(1));
  clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  const auto outcome = in_flight.runWhileBlocked([&] { monitor.reset(); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);
}

TEST(WasapiEndpointMonitorTest, AMonitorWithoutACallbackNeverRegisters) {
  Rig rig;
  rig.monitor.setCallback({});
  EXPECT_FALSE(rig.hub.registered());
  EXPECT_EQ(rig.hub.created(), 0u);
}

TEST(WasapiEndpointMonitorTest, ARefusedRegistrationIsRetriedByTheNextCall) {
  Rig rig;
  CallbackLog log;
  rig.hub.setRefusing(true);
  rig.monitor.setCallback(log.callback());
  EXPECT_FALSE(rig.hub.registered());
  EXPECT_EQ(rig.hub.created(), 0u);

  rig.hub.setRefusing(false);
  rig.monitor.setCallback(log.callback());
  ASSERT_TRUE(rig.hub.registered());
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));
}

TEST(WasapiEndpointMonitorTest, RestartingDoesNotReplayAnEarlierNotification) {
  Rig rig;
  CallbackLog log;
  rig.monitor.setCallback(log.callback());
  rig.emitAndAwaitArm();

  rig.monitor.setCallback({});
  rig.monitor.setCallback(log.callback());
  ASSERT_TRUE(rig.hub.registered());
  EXPECT_EQ(rig.hub.created(), 2u);

  // The first run's notification was still settling when it stopped. Only the
  // new notification counts.
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));
  rig.monitor.setCallback({});
  EXPECT_EQ(log.count(), 1u);
}

TEST(WasapiEndpointMonitorTest, RealClockDeliversAfterTheQuietPeriod) {
  FakeNotifierHub hub;
  WasapiEndpointMonitor monitor(hub.factory(), WasapiEndpointMonitorTiming{1ms, 5ms});
  CallbackLog log;
  monitor.setCallback(log.callback());
  hub.emit();
  ASSERT_TRUE(log.awaitCount(1));
  monitor.setCallback({});
}

TEST(WasapiEndpointMonitorTest, RealClockDeliversDuringAnUnendingBurst) {
  // The quiet period is far longer than the test may run, so only the maximum
  // delay can end the burst.
  FakeNotifierHub hub;
  WasapiEndpointMonitor monitor(hub.factory(), WasapiEndpointMonitorTiming{60s, 20ms});
  CallbackLog log;
  monitor.setCallback(log.callback());
  std::atomic<bool> stop{false};
  std::thread notifier([&] {
    while (!stop.load()) {
      hub.emit();
    }
  });
  const bool delivered = log.awaitCount(1);
  stop.store(true);
  notifier.join();
  EXPECT_TRUE(delivered);
  monitor.setCallback({});
}

// The scenarios below call the monitor from its own callback. They run
// detached and own their state, so a deadlock fails the test after a bounded
// wait instead of blocking the suite.
struct Scenario {
  FakeNotifierHub hub;
  std::shared_ptr<ManualMonitorClock> clock = std::make_shared<ManualMonitorClock>();
  std::unique_ptr<WasapiEndpointMonitor> monitor =
      std::make_unique<WasapiEndpointMonitor>(hub.factory(), kTiming, clock);
  std::promise<void> callback_finished;
  std::promise<void> finished;
  std::atomic<int> replacement_calls{0};
  bool registered_after{false};
  size_t destroyed_after{0};

  void deliverOneNotification() {
    hub.emit();
    clock->awaitWaits(1);
    clock->advance(100ms);
  }
};

TEST(WasapiEndpointMonitorTest, CallbackMayClearItself) {
  auto scenario = std::make_shared<Scenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    Scenario& s = *scenario;
    s.monitor->setCallback([&s] {
      s.monitor->setCallback({});
      s.callback_finished.set_value();
    });
    s.deliverOneNotification();
    s.callback_finished.get_future().wait();
    s.registered_after = s.hub.registered();
    s.monitor.reset();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "clearing the callback from the callback deadlocked";
  EXPECT_FALSE(scenario->registered_after);
}

TEST(WasapiEndpointMonitorTest, CallbackMayReplaceItself) {
  auto scenario = std::make_shared<Scenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    Scenario& s = *scenario;
    s.monitor->setCallback([&s] {
      s.monitor->setCallback([&s] { s.replacement_calls.fetch_add(1); });
      s.callback_finished.set_value();
    });
    s.deliverOneNotification();
    s.callback_finished.get_future().wait();
    // The replaced callback is the one a later notification reaches.
    s.hub.emit();
    s.clock->awaitWaits(2);
    s.clock->advance(100ms);
    s.monitor.reset();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "replacing the callback from the callback deadlocked";
}

TEST(WasapiEndpointMonitorTest, CallbackMayDestroyTheMonitor) {
  auto scenario = std::make_shared<Scenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    Scenario& s = *scenario;
    s.monitor->setCallback([&s] {
      s.monitor.reset();
      s.callback_finished.set_value();
    });
    s.deliverOneNotification();
    s.callback_finished.get_future().wait();
    s.registered_after = s.hub.registered();
    s.destroyed_after = s.hub.destroyed();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "destroying the monitor from its callback deadlocked";
  EXPECT_FALSE(scenario->registered_after);
  EXPECT_EQ(scenario->destroyed_after, 1u);
}

enum class ReentrantCall { Clear, Replace };

class WasapiEndpointMonitorReentrantStopTest : public ::testing::TestWithParam<ReentrantCall> {};

TEST_P(WasapiEndpointMonitorReentrantStopTest, CallbackLifecycleCallDuringExternalStopReturns) {
  // An external stop() retires the worker while its callback is in flight, and
  // the callback then clears or replaces itself. If stop() held its lifecycle
  // lock across the join, that call would wait for stop() while stop() waits
  // for the callback.
  struct StopScenario : Scenario {
    std::promise<void> entered;
    std::promise<void> stop_destroyed_notifier;
    std::atomic<bool> destroyed_seen{false};
    bool registered_after_stop{false};
    bool registered_after_cleanup{true};
  };
  const ReentrantCall call = GetParam();
  auto scenario = std::make_shared<StopScenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario, call] {
    StopScenario& s = *scenario;
    std::shared_future<void> stop_in_progress = s.stop_destroyed_notifier.get_future().share();
    s.monitor->setCallback([&s, call, stop_in_progress] {
      s.entered.set_value();
      stop_in_progress.wait();
      if (call == ReentrantCall::Clear) {
        s.monitor->setCallback({});
      } else {
        s.monitor->setCallback([&s] { s.replacement_calls.fetch_add(1); });
      }
    });
    s.hub.setOnNotifierDestroyed([&s] {
      if (!s.destroyed_seen.exchange(true)) {
        s.stop_destroyed_notifier.set_value();
      }
    });
    s.deliverOneNotification();
    s.entered.get_future().wait();

    s.monitor->stop();
    s.registered_after_stop = s.hub.registered();
    s.monitor->setCallback({});
    s.registered_after_cleanup = s.hub.registered();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "stop() deadlocked against a lifecycle call from the callback it was joining";
  EXPECT_EQ(scenario->registered_after_stop, call == ReentrantCall::Replace)
      << "the callback's own lifecycle call must take effect, not be lost";
  EXPECT_FALSE(scenario->registered_after_cleanup);
}

INSTANTIATE_TEST_SUITE_P(LifecycleCalls, WasapiEndpointMonitorReentrantStopTest,
                         ::testing::Values(ReentrantCall::Clear, ReentrantCall::Replace),
                         [](const ::testing::TestParamInfo<ReentrantCall>& info) {
                           return info.param == ReentrantCall::Clear ? "Clear" : "Replace";
                         });

TEST(WasapiEndpointMonitorTest, StopNeverLosesTheWakeup) {
  // Each iteration races a notification against stop(). A wakeup published
  // between the worker's predicate check and its wait is lost, the worker never
  // wakes, and stop() joins it forever.
  struct Racers {
    FakeNotifierHub hub;
    std::promise<void> finished;
  };
  auto racers = std::make_shared<Racers>();
  auto done = racers->finished.get_future();
  std::thread([racers] {
    WasapiEndpointMonitor monitor(racers->hub.factory(), WasapiEndpointMonitorTiming{1ms, 2ms});
    for (int iteration = 0; iteration < 500; ++iteration) {
      monitor.setCallback([] {});
      std::thread notifier([&racers] { racers->hub.emit(); });
      monitor.setCallback({});
      notifier.join();
    }
    racers->finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(30s), std::future_status::ready)
      << "stop() did not return: a worker missed its stop wakeup";
  EXPECT_FALSE(racers->hub.registered());
}

} // namespace
} // namespace orpheus

#endif
