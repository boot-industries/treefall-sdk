// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_endpoint_monitor.h"

#include <algorithm>
#include <atomic>
#include <utility>

namespace orpheus {
namespace {

class SteadyEndpointMonitorClock final : public WasapiEndpointMonitorClock {
public:
  TimePoint now() override {
    return std::chrono::steady_clock::now();
  }

  void waitUntil(std::condition_variable& changed, std::unique_lock<std::mutex>& lock,
                 TimePoint deadline, const std::function<bool()>& ready) override {
    changed.wait_until(lock, deadline, ready);
  }
};

// Set on each monitor worker thread. A lifecycle call from a worker's own
// callback must not wait for retiring workers or for callbacks in flight: it
// may be one of them.
thread_local const void* tls_worker_state = nullptr;

} // namespace

struct WasapiEndpointMonitor::State {
  State(WasapiEndpointMonitorTiming timing_in, std::shared_ptr<WasapiEndpointMonitorClock> clock_in)
      : timing(timing_in), clock(std::move(clock_in)) {}

  const WasapiEndpointMonitorTiming timing;
  const std::shared_ptr<WasapiEndpointMonitorClock> clock;
  std::atomic<bool> active{false};
  std::atomic<bool> pending{false};
  // A worker runs only while this matches the generation it was started with.
  // Every start and stop advances it, so a retired worker exits even if the
  // callback it was running restarted monitoring.
  std::atomic<std::uint64_t> generation{0};
  std::condition_variable changed;
  std::mutex changed_mutex;
  // Guards the callback and the count of callbacks in flight. A replacement
  // waits on `callback_idle` until that count reaches zero.
  std::mutex callback_mutex;
  std::condition_variable callback_idle;
  std::function<void()> callback;
  size_t callbacks_running{0};
  // Serializes start and stop. A stop joins its worker after releasing this
  // mutex, because the callback on that worker may itself start or stop
  // monitoring. `retiring` counts such joins; other threads wait on `retired`
  // for them, so stop() still returns only after the worker it retired exits.
  std::mutex lifecycle_mutex;
  std::condition_variable retired;
  size_t retiring{0};
};

WasapiEndpointMonitor::WasapiEndpointMonitor(NotifierFactory notifier_factory,
                                             WasapiEndpointMonitorTiming timing,
                                             std::shared_ptr<WasapiEndpointMonitorClock> clock)
    : notifier_factory_(std::move(notifier_factory)),
      state_(std::make_shared<State>(
          timing, clock ? std::move(clock) : std::make_shared<SteadyEndpointMonitorClock>())) {}

WasapiEndpointMonitor::~WasapiEndpointMonitor() {
  stop();
}

void WasapiEndpointMonitor::setCallback(std::function<void()> callback) {
  const bool should_start = static_cast<bool>(callback);
  {
    std::unique_lock<std::mutex> lock(state_->callback_mutex);
    state_->callback = std::move(callback);
    if (should_start && tls_worker_state != state_.get()) {
      state_->callback_idle.wait(lock, [this] { return state_->callbacks_running == 0; });
    }
  }

  if (!should_start) {
    stop();
    return;
  }

  std::unique_lock<std::mutex> lifecycle_lock(state_->lifecycle_mutex);
  awaitRetiredWorkers(lifecycle_lock);
  if (state_->active.exchange(true, std::memory_order_acq_rel)) {
    return;
  }

  // Drop a change left over from an earlier run before registering again.
  state_->changed_mutex.lock();
  state_->pending.store(false, std::memory_order_release);
  state_->changed_mutex.unlock();

  State* const state = state_.get();
  notifier_ = notifier_factory_(
      [state](const detail::WasapiEndpointNotification&) { onNotification(state); });
  if (!notifier_) {
    state_->active.store(false, std::memory_order_release);
    return;
  }

  const std::uint64_t generation = state_->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
  try {
    worker_ = std::thread(&WasapiEndpointMonitor::monitorLoop, state_, generation);
  } catch (...) {
    notifier_.reset();
    state_->active.store(false, std::memory_order_release);
  }
}

void WasapiEndpointMonitor::stop() noexcept {
  // The local reference keeps the lifecycle mutex alive after the join even if
  // the joined callback destroyed this monitor.
  const std::shared_ptr<State> state = state_;
  // A worker this monitor already let go (its callback cleared or replaced the
  // callback, so it was detached) may still be inside that callback. Every
  // return below except the one on a worker's own thread waits for it, so no
  // callback runs once stop() has returned. Called without the lifecycle mutex:
  // the callback in flight may need it.
  const auto await_callbacks = [&state] {
    if (tls_worker_state == state.get()) {
      return;
    }
    std::unique_lock<std::mutex> callback_lock(state->callback_mutex);
    state->callback_idle.wait(callback_lock, [&state] { return state->callbacks_running == 0; });
  };
  std::unique_lock<std::mutex> lifecycle_lock(state->lifecycle_mutex);
  awaitRetiredWorkers(lifecycle_lock);
  if (!state->active.exchange(false, std::memory_order_acq_rel) && !worker_.joinable()) {
    lifecycle_lock.unlock();
    await_callbacks();
    return;
  }

  // Destroying the notifier waits for a notification in flight, and none starts
  // afterwards, so the worker is the only thread left touching the state.
  notifier_.reset();
  state->generation.fetch_add(1, std::memory_order_acq_rel);
  // Passing through the wait mutex orders this wakeup after any predicate check
  // a worker made, so the notify cannot fall between its check and its wait.
  state->changed_mutex.lock();
  state->changed_mutex.unlock();
  state->changed.notify_all();

  std::thread worker = std::move(worker_);
  if (!worker.joinable()) {
    lifecycle_lock.unlock();
    await_callbacks();
    return;
  }
  if (worker.get_id() == std::this_thread::get_id()) {
    worker.detach();
    return;
  }

  // Join outside the lifecycle mutex: the callback in flight on this worker may
  // start or stop monitoring, which needs that mutex.
  ++state->retiring;
  lifecycle_lock.unlock();
  worker.join();
  lifecycle_lock.lock();
  --state->retiring;
  lifecycle_lock.unlock();
  state->retired.notify_all();
  await_callbacks();
}

void WasapiEndpointMonitor::awaitRetiredWorkers(std::unique_lock<std::mutex>& lifecycle_lock) {
  if (tls_worker_state == state_.get()) {
    return;
  }
  state_->retired.wait(lifecycle_lock, [this] { return state_->retiring == 0; });
}

void WasapiEndpointMonitor::onNotification(State* state) noexcept {
  if (!state->active.load(std::memory_order_acquire)) {
    return;
  }
  state->pending.store(true, std::memory_order_release);
  state->changed_mutex.lock();
  state->changed_mutex.unlock();
  state->changed.notify_one();
}

void WasapiEndpointMonitor::monitorLoop(std::shared_ptr<State> state, std::uint64_t generation) {
  tls_worker_state = state.get();
  const auto current = [&state, generation] {
    return state->generation.load(std::memory_order_acquire) == generation;
  };
  const std::function<bool()> changed_or_retired = [&state, &current] {
    return state->pending.load(std::memory_order_acquire) || !current();
  };
  WasapiEndpointMonitorClock& clock = *state->clock;

  while (true) {
    std::unique_lock<std::mutex> lock(state->changed_mutex);
    state->changed.wait(lock, changed_or_retired);
    if (!current()) {
      return;
    }

    // Let the burst settle: every further notification restarts the quiet
    // period, but the whole wait never exceeds the maximum delay.
    const WasapiEndpointMonitorClock::TimePoint limit = clock.now() + state->timing.max_delay;
    while (true) {
      state->pending.store(false, std::memory_order_release);
      const WasapiEndpointMonitorClock::TimePoint deadline =
          std::min(clock.now() + state->timing.quiet_period, limit);
      clock.waitUntil(state->changed, lock, deadline, changed_or_retired);
      if (!current()) {
        return;
      }
      if (!state->pending.load(std::memory_order_acquire) || clock.now() >= limit) {
        break;
      }
    }
    state->pending.store(false, std::memory_order_release);

    std::function<void()> callback;
    {
      std::lock_guard<std::mutex> callback_lock(state->callback_mutex);
      callback = state->callback;
      if (callback) {
        ++state->callbacks_running;
      }
    }
    lock.unlock();
    if (callback) {
      callback();
      // Release the callback's captures before announcing that it is done, so a
      // replacing call that returns never races their destruction.
      callback = nullptr;
      state->callback_mutex.lock();
      --state->callbacks_running;
      state->callback_mutex.unlock();
      state->callback_idle.notify_all();
    }
  }
}

std::unique_ptr<WasapiEndpointMonitor> createWasapiEndpointMonitor() {
  return std::make_unique<WasapiEndpointMonitor>(&detail::WasapiEndpointNotifier::create);
}

} // namespace orpheus

#endif
