// SPDX-License-Identifier: MIT
#pragma once

#include "platform_endpoint_monitor.h"

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>

#include <functional>
#include <memory>
#include <string>

namespace orpheus::detail {

/// The platform's native endpoint query: native endpoints only (no Dummy, no
/// vendor backends) and its status.
using NativeEndpointQuery = std::function<AudioEndpointEnumeration()>;

/// Builds a manager whose drivers come from `factory`, whose endpoint monitor
/// comes from `endpoint_monitor_factory` and whose native endpoint query is
/// `native_endpoint_query`; an empty monitor factory or query selects the
/// platform's own. Test-only seam, not installed.
std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory,
    EndpointMonitorFactory endpoint_monitor_factory = {},
    NativeEndpointQuery native_endpoint_query = {});

} // namespace orpheus::detail
