// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#include "wasapi_endpoint_monitor.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace orpheus::test {

/// Stands in for the system's notification source. emit() plays the part of
/// the notification thread: it calls the registered sink on the calling thread
/// and, like the real notifier, a notifier's destruction waits for a sink call
/// in flight and no call starts after it.
class FakeNotifierHub {
public:
  detail::WasapiEndpointNotification notification(
      detail::WasapiEndpointEvent event = detail::WasapiEndpointEvent::StateChanged) const {
    detail::WasapiEndpointNotification result;
    result.event = event;
    result.endpoint_id = "wasapi:{0.0.0.00000000}.{fake}";
    result.active = true;
    return result;
  }

  WasapiEndpointMonitor::NotifierFactory factory() {
    return [this](detail::WasapiEndpointNotifier::Sink sink)
               -> std::unique_ptr<detail::WasapiEndpointNotifier> {
      std::lock_guard<std::mutex> lock(mutex_);
      if (refuse_) {
        return nullptr;
      }
      ++created_;
      sink_ = std::move(sink);
      return std::make_unique<Registration>(*this);
    };
  }

  void emit(detail::WasapiEndpointEvent event = detail::WasapiEndpointEvent::StateChanged) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sink_) {
      sink_(notification(event));
    }
  }

  void setRefusing(bool refuse) {
    std::lock_guard<std::mutex> lock(mutex_);
    refuse_ = refuse;
  }

  bool registered() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<bool>(sink_);
  }

  size_t created() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return created_;
  }

  size_t destroyed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return destroyed_;
  }

  /// Runs, outside the hub's lock, each time a notifier registration is
  /// destroyed. A monitor destroys its notifier while it serializes stop().
  void setOnNotifierDestroyed(std::function<void()> on_destroyed) {
    std::lock_guard<std::mutex> lock(mutex_);
    on_destroyed_ = std::move(on_destroyed);
  }

private:
  class Registration final : public detail::WasapiEndpointNotifier {
  public:
    explicit Registration(FakeNotifierHub& hub) : hub_(hub) {}
    ~Registration() override {
      std::function<void()> on_destroyed;
      {
        std::lock_guard<std::mutex> lock(hub_.mutex_);
        hub_.sink_ = nullptr;
        ++hub_.destroyed_;
        on_destroyed = hub_.on_destroyed_;
      }
      if (on_destroyed) {
        on_destroyed();
      }
    }

  private:
    FakeNotifierHub& hub_;
  };

  mutable std::mutex mutex_;
  detail::WasapiEndpointNotifier::Sink sink_;
  std::function<void()> on_destroyed_;
  bool refuse_{false};
  size_t created_{0};
  size_t destroyed_{0};
};

/// A clock that moves only when advance() is called. The monitor's timed wait
/// blocks on the monitor's own condition variable, so advance() takes the
/// monitor's mutex before it notifies: the worker is then either waiting and
/// woken, or has not yet checked the time and will see the new value.
class ManualMonitorClock final : public WasapiEndpointMonitorClock {
public:
  TimePoint now() override {
    return TimePoint(std::chrono::nanoseconds(nanoseconds_.load()));
  }

  void waitUntil(std::condition_variable& changed, std::unique_lock<std::mutex>& lock,
                 TimePoint deadline, const std::function<bool()>& ready) override {
    {
      std::lock_guard<std::mutex> guard(mutex_);
      changed_ = &changed;
      monitor_mutex_ = lock.mutex();
      ++waits_;
    }
    entered_.notify_all();
    changed.wait(lock, [this, &deadline, &ready] { return ready() || now() >= deadline; });
  }

  void advance(std::chrono::milliseconds amount) {
    nanoseconds_.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(amount).count());
    std::condition_variable* changed = nullptr;
    std::mutex* monitor_mutex = nullptr;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      changed = changed_;
      monitor_mutex = monitor_mutex_;
    }
    if (changed != nullptr) {
      monitor_mutex->lock();
      monitor_mutex->unlock();
      changed->notify_all();
    }
  }

  /// Blocks until the monitor has begun at least `count` timed waits. The bound
  /// only turns a missing wait into a failure; it is not a synchronization delay.
  bool awaitWaits(size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return entered_.wait_for(lock, std::chrono::seconds(10), [&] { return waits_ >= count; });
  }

private:
  std::atomic<long long> nanoseconds_{0};
  std::mutex mutex_;
  std::condition_variable entered_;
  std::condition_variable* changed_{nullptr};
  std::mutex* monitor_mutex_{nullptr};
  size_t waits_{0};
};

/// Counts callback runs and remembers the thread of the latest one.
class CallbackLog {
public:
  std::function<void()> callback() {
    return [this] {
      std::lock_guard<std::mutex> lock(mutex_);
      ++count_;
      last_thread_ = std::this_thread::get_id();
      changed_.notify_all();
    };
  }

  size_t count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }

  std::thread::id lastThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_thread_;
  }

  bool awaitCount(size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10), [&] { return count_ >= count; });
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  size_t count_{0};
  std::thread::id last_thread_;
};

} // namespace orpheus::test

#endif
