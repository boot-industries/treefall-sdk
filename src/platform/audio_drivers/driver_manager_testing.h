// SPDX-License-Identifier: MIT
#pragma once

#include "platform_endpoint_monitor.h"

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>

#include <functional>
#include <memory>
#include <string>

namespace orpheus::detail {

/// Builds a manager whose drivers come from `factory` and whose endpoint
/// monitor comes from `endpoint_monitor_factory`; an empty monitor factory
/// selects the platform's own monitor. Test-only seam, not installed.
std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory,
    EndpointMonitorFactory endpoint_monitor_factory = {});

} // namespace orpheus::detail
