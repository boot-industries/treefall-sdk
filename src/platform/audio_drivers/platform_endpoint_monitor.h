// SPDX-License-Identifier: MIT
#pragma once

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
#include "coreaudio/coreaudio_endpoint_monitor.h"
#elif defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
#include "wasapi/wasapi_endpoint_monitor.h"
#endif

#include <functional>
#include <memory>

namespace orpheus::detail {

/// The endpoint monitor of the platform this build targets. A platform without
/// a device backend has a monitor that never reports a change.
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
using PlatformEndpointMonitor = CoreAudioEndpointMonitor;
#elif defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
using PlatformEndpointMonitor = WasapiEndpointMonitor;
#else
struct PlatformEndpointMonitor {
  void setCallback(std::function<void()>) {}
};
#endif

using EndpointMonitorFactory = std::function<std::unique_ptr<PlatformEndpointMonitor>()>;

inline std::unique_ptr<PlatformEndpointMonitor> createPlatformEndpointMonitor() {
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  return createCoreAudioEndpointMonitor();
#elif defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  return createWasapiEndpointMonitor();
#else
  return std::make_unique<PlatformEndpointMonitor>();
#endif
}

} // namespace orpheus::detail
