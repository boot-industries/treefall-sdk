// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_endpoint_monitor.h"

#include <utility>

namespace orpheus {

WasapiEndpointMonitor::WasapiEndpointMonitor(NotifierFactory notifier_factory,
                                             WasapiEndpointMonitorTiming timing,
                                             std::shared_ptr<WasapiEndpointMonitorClock> clock)
    : notifier_factory_(std::move(notifier_factory)),
      core_(
          [this](detail::EndpointMonitorCore::Signal& signal) {
            notifier_ = notifier_factory_(
                [&signal](const detail::WasapiEndpointNotification&) { signal.raise(); });
            return notifier_ != nullptr;
          },
          [this] { notifier_.reset(); },
          detail::EndpointMonitorTiming{timing.quiet_period, timing.max_delay}, std::move(clock)) {}

void WasapiEndpointMonitor::setCallback(std::function<void()> callback) {
  core_.setCallback(std::move(callback));
}

void WasapiEndpointMonitor::stop() noexcept {
  core_.stop();
}

std::unique_ptr<WasapiEndpointMonitor> createWasapiEndpointMonitor() {
  return std::make_unique<WasapiEndpointMonitor>(&detail::WasapiEndpointNotifier::create);
}

} // namespace orpheus

#endif
