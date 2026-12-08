// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#include "wasapi_endpoint_notifier.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace orpheus {

/// Time source and timed wait behind the monitor's debounce. The default reads
/// the steady clock; tests substitute a clock they advance by hand.
class WasapiEndpointMonitorClock {
public:
  using TimePoint = std::chrono::steady_clock::time_point;

  virtual ~WasapiEndpointMonitorClock() = default;

  virtual TimePoint now() = 0;

  /// Called with `lock` held. Waits on `changed` until `ready()` is true or
  /// `now()` reaches `deadline`, then returns with `lock` held. Wakeups arrive
  /// through `changed`, so an implementation must wait on it.
  virtual void waitUntil(std::condition_variable& changed, std::unique_lock<std::mutex>& lock,
                         TimePoint deadline, const std::function<bool()>& ready) = 0;
};

/// How long a burst of notifications is allowed to settle.
struct WasapiEndpointMonitorTiming {
  /// The callback runs once this long passes with no further notification.
  std::chrono::milliseconds quiet_period{200};
  /// A burst that never goes quiet still reaches the callback this long after
  /// its first notification.
  std::chrono::milliseconds max_delay{1000};
};

/// Coalesces MMDevice endpoint notifications onto one control worker.
///
/// Unplugging a device raises several notifications within milliseconds; the
/// callback runs once after the burst settles. It runs on the monitor's own
/// worker, never on the system notification thread, and it may call back into
/// the monitor's owner. It may replace or clear itself, or destroy the
/// monitor: the worker state stays alive until the in-flight callback returns.
///
/// Notifications also arrive for capture endpoints, because MMDevice does not
/// tell the data flow apart in most of them; the callback only learns that
/// discovery may have changed.
///
/// Starting and stopping are serialized. Clearing the callback, or destroying
/// the monitor, stops and joins the worker, so no callback runs once that call
/// returns, except when it is made from the callback itself. Replacing the
/// callback keeps monitoring and waits for a callback in flight, so the
/// previous callback is neither running nor started again once the replacing
/// call returns.
class WasapiEndpointMonitor final {
public:
  using NotifierFactory = std::function<std::unique_ptr<detail::WasapiEndpointNotifier>(
      detail::WasapiEndpointNotifier::Sink)>;

  /// A null clock selects the steady clock.
  explicit WasapiEndpointMonitor(NotifierFactory notifier_factory,
                                 WasapiEndpointMonitorTiming timing = {},
                                 std::shared_ptr<WasapiEndpointMonitorClock> clock = nullptr);
  ~WasapiEndpointMonitor();
  WasapiEndpointMonitor(const WasapiEndpointMonitor&) = delete;
  WasapiEndpointMonitor& operator=(const WasapiEndpointMonitor&) = delete;

  /// Replaces the notification callback. An empty callback stops monitoring.
  /// When the system refuses the notification registration the callback is
  /// kept, nothing is delivered, and the next call retries the registration.
  void setCallback(std::function<void()> callback);

  /// Stops monitoring and keeps the callback for a later setCallback().
  /// Safe from the notification callback and safe to repeat.
  void stop() noexcept;

private:
  struct State;

  static void onNotification(State* state) noexcept;
  static void monitorLoop(std::shared_ptr<State> state, std::uint64_t generation);
  void awaitRetiredWorkers(std::unique_lock<std::mutex>& lifecycle_lock);

  NotifierFactory notifier_factory_;
  std::shared_ptr<State> state_;
  std::unique_ptr<detail::WasapiEndpointNotifier> notifier_;
  std::thread worker_;
};

/// Builds a monitor backed by the MMDevice notification API.
std::unique_ptr<WasapiEndpointMonitor> createWasapiEndpointMonitor();

} // namespace orpheus

#endif
