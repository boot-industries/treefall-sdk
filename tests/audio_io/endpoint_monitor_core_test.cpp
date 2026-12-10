// SPDX-License-Identifier: MIT
#include "endpoint_monitor_core.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace orpheus {
namespace {

using namespace std::chrono_literals;
using detail::EndpointMonitorClock;
using detail::EndpointMonitorCore;
using detail::EndpointMonitorTiming;

constexpr EndpointMonitorTiming kTiming{100ms, 1000ms};

/// Stands in for a platform's notification source. emit() plays the part of the
/// notification thread: it raises the attached signal on the calling thread and,
/// like a real listener registration, detach waits for a raise in flight and no
/// raise starts after it.
class FakeSource {
public:
  EndpointMonitorCore::Attach attach() {
    return [this](EndpointMonitorCore::Signal& signal) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (refuse_) {
        return false;
      }
      ++attached_;
      signal_ = &signal;
      return true;
    };
  }

  EndpointMonitorCore::Detach detach() {
    return [this] {
      std::function<void()> on_detached;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        signal_ = nullptr;
        ++detached_;
        on_detached = on_detached_;
      }
      if (on_detached) {
        on_detached();
      }
    };
  }

  void emit() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (signal_ != nullptr) {
      signal_->raise();
    }
  }

  void setRefusing(bool refuse) {
    std::lock_guard<std::mutex> lock(mutex_);
    refuse_ = refuse;
  }

  bool attached() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return signal_ != nullptr;
  }

  size_t attachCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return attached_;
  }

  size_t detachCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return detached_;
  }

private:
  mutable std::mutex mutex_;
  EndpointMonitorCore::Signal* signal_{nullptr};
  std::function<void()> on_detached_;
  bool refuse_{false};
  size_t attached_{0};
  size_t detached_{0};
};

/// A clock that moves only when advance() is called. The worker's timed wait
/// blocks on the worker's own condition variable, so advance() notifies with the
/// worker's mutex held: the worker is then either waiting and woken, or has not
/// yet checked the time and will see the new value. Notifying under the mutex
/// also keeps the condition variable alive for the call: the worker cannot
/// return from its wait, and so cannot release the state that owns it, until
/// the mutex is released.
class ManualClock final : public EndpointMonitorClock {
public:
  TimePoint now() override {
    return TimePoint(std::chrono::nanoseconds(nanoseconds_.load()));
  }

  void waitUntil(std::condition_variable& changed, std::unique_lock<std::mutex>& lock,
                 TimePoint deadline, const std::function<bool()>& ready) override {
    {
      std::lock_guard<std::mutex> guard(mutex_);
      changed_ = &changed;
      worker_mutex_ = lock.mutex();
      ++waits_;
    }
    entered_.notify_all();
    changed.wait(lock, [this, &deadline, &ready] { return ready() || now() >= deadline; });
  }

  void advance(std::chrono::milliseconds amount) {
    nanoseconds_.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(amount).count());
    std::condition_variable* changed = nullptr;
    std::mutex* worker_mutex = nullptr;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      changed = changed_;
      worker_mutex = worker_mutex_;
    }
    if (changed != nullptr) {
      std::lock_guard<std::mutex> worker_lock(*worker_mutex);
      changed->notify_all();
    }
  }

  /// Blocks until the worker has begun at least `count` timed waits. The bound
  /// only turns a missing wait into a failure; it is not a synchronization delay.
  bool awaitWaits(size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return entered_.wait_for(lock, 10s, [&] { return waits_ >= count; });
  }

  size_t waits() {
    std::lock_guard<std::mutex> lock(mutex_);
    return waits_;
  }

private:
  std::atomic<long long> nanoseconds_{0};
  std::mutex mutex_;
  std::condition_variable entered_;
  std::condition_variable* changed_{nullptr};
  std::mutex* worker_mutex_{nullptr};
  size_t waits_{0};
};

/// Counts callback runs.
class CallbackLog {
public:
  std::function<void()> callback() {
    return [this] {
      std::lock_guard<std::mutex> lock(mutex_);
      ++count_;
      changed_.notify_all();
    };
  }

  size_t count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }

  bool awaitCount(size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, 10s, [&] { return count_ >= count; });
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  size_t count_{0};
};

/// A core on a fake source and a hand-driven clock. Each emitted notification
/// makes the idle or waiting worker begin one more timed wait, so a test
/// sequences itself on those waits instead of on real time.
struct Rig {
  explicit Rig(EndpointMonitorTiming timing = kTiming)
      : core(source.attach(), source.detach(), timing, clock) {}

  void emitAndAwaitArm() {
    source.emit();
    EXPECT_TRUE(clock->awaitWaits(++armed));
  }

  FakeSource source;
  std::shared_ptr<ManualClock> clock = std::make_shared<ManualClock>();
  EndpointMonitorCore core;
  size_t armed = 0;
};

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

TEST(EndpointMonitorCoreTest, ABurstGivesOneCallbackAfterTheQuietPeriod) {
  Rig rig;
  CallbackLog log;
  rig.core.setCallback(log.callback());
  ASSERT_TRUE(rig.source.attached());

  for (int notification = 0; notification < 5; ++notification) {
    rig.emitAndAwaitArm();
  }
  EXPECT_EQ(log.count(), 0u);

  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));

  // The burst left nothing pending: one more notification gives exactly one
  // more callback.
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(2));
  rig.core.setCallback({});
  EXPECT_EQ(log.count(), 2u);
}

TEST(EndpointMonitorCoreTest, ZeroQuietPeriodDeliversWithoutWaiting) {
  Rig rig(EndpointMonitorTiming{});
  CallbackLog log;
  rig.core.setCallback(log.callback());

  rig.source.emit();
  ASSERT_TRUE(log.awaitCount(1));
  rig.source.emit();
  ASSERT_TRUE(log.awaitCount(2));
  EXPECT_EQ(rig.clock->waits(), 0u);
  rig.core.setCallback({});
}

TEST(EndpointMonitorCoreTest, ARefusedAttachIsRetriedByTheNextCall) {
  Rig rig;
  CallbackLog log;
  rig.source.setRefusing(true);
  rig.core.setCallback(log.callback());
  EXPECT_FALSE(rig.source.attached());
  EXPECT_EQ(rig.source.attachCount(), 0u);

  rig.source.setRefusing(false);
  rig.core.setCallback(log.callback());
  ASSERT_TRUE(rig.source.attached());
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(log.awaitCount(1));
}

// A callback that clears the callback from inside itself leaves its worker
// detached and still running. A later clear or destruction from another thread
// has no worker to join, and must still wait for that callback.
TEST(EndpointMonitorCoreTest, AClearWaitsForACallbackThatAlreadyClearedItself) {
  Rig rig;
  InFlightCallback in_flight;
  const std::function<void()> blocked = in_flight.callback();
  rig.core.setCallback([&rig, blocked] {
    rig.core.setCallback({});
    blocked();
  });
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  const auto outcome = in_flight.runWhileBlocked([&] { rig.core.setCallback({}); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);
}

TEST(EndpointMonitorCoreTest, ReplacingTheCallbackWaitsForOneInFlight) {
  Rig rig;
  InFlightCallback in_flight;
  rig.core.setCallback(in_flight.callback());
  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(in_flight.awaitEntered());

  CallbackLog second;
  const auto outcome = in_flight.runWhileBlocked([&] { rig.core.setCallback(second.callback()); });
  EXPECT_FALSE(outcome.returned_while_blocked);
  EXPECT_TRUE(outcome.callback_finished_when_returned);
  EXPECT_EQ(rig.source.attachCount(), 1u);

  rig.emitAndAwaitArm();
  rig.clock->advance(100ms);
  ASSERT_TRUE(second.awaitCount(1));
}

TEST(EndpointMonitorCoreTest, CallbackMayDestroyTheOwner) {
  // The scenario calls the core from its own callback. It runs detached and
  // owns its state, so a deadlock fails the test after a bounded wait instead
  // of blocking the suite.
  struct Scenario {
    FakeSource source;
    std::shared_ptr<ManualClock> clock = std::make_shared<ManualClock>();
    std::unique_ptr<EndpointMonitorCore> core =
        std::make_unique<EndpointMonitorCore>(source.attach(), source.detach(), kTiming, clock);
    std::promise<void> callback_finished;
    std::promise<void> finished;
    bool attached_after{true};
    size_t detached_after{0};
  };
  auto scenario = std::make_shared<Scenario>();
  auto done = scenario->finished.get_future();
  std::thread([scenario] {
    Scenario& s = *scenario;
    s.core->setCallback([&s] {
      s.core.reset();
      s.callback_finished.set_value();
    });
    s.source.emit();
    s.clock->awaitWaits(1);
    s.clock->advance(100ms);
    s.callback_finished.get_future().wait();
    s.attached_after = s.source.attached();
    s.detached_after = s.source.detachCount();
    s.finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(10s), std::future_status::ready)
      << "destroying the core from its callback deadlocked";
  EXPECT_FALSE(scenario->attached_after);
  EXPECT_EQ(scenario->detached_after, 1u);
}

TEST(EndpointMonitorCoreTest, StopNeverLosesTheWakeup) {
  // Each iteration races a notification against stop(). A wakeup published
  // between the worker's predicate check and its wait is lost, the worker never
  // wakes, and stop() joins it forever.
  struct Racers {
    FakeSource source;
    std::promise<void> finished;
  };
  auto racers = std::make_shared<Racers>();
  auto done = racers->finished.get_future();
  std::thread([racers] {
    EndpointMonitorCore core(racers->source.attach(), racers->source.detach(),
                             EndpointMonitorTiming{1ms, 2ms});
    for (int iteration = 0; iteration < 500; ++iteration) {
      core.setCallback([] {});
      std::thread notifier([&racers] { racers->source.emit(); });
      core.setCallback({});
      notifier.join();
    }
    racers->finished.set_value();
  }).detach();

  ASSERT_EQ(done.wait_for(30s), std::future_status::ready)
      << "stop() did not return: a worker missed its stop wakeup";
  EXPECT_FALSE(racers->source.attached());
}

} // namespace
} // namespace orpheus
