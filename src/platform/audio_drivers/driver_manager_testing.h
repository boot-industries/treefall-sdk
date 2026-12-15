// SPDX-License-Identifier: MIT
#pragma once

#include "coreaudio/coreaudio_endpoint_catalog.h"
#include "native_endpoint_list.h"
#include "platform_endpoint_monitor.h"
#include "wasapi/wasapi_endpoint_catalog.h"

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>

#include <functional>
#include <memory>
#include <string>

namespace orpheus::detail {

/// Sources of the native device lists the manager reads. Only the running
/// platform's list is used (CoreAudio on macOS, WASAPI on Windows); an empty
/// factory selects the platform's own list.
struct NativeEndpointLists {
  std::function<std::unique_ptr<NativeEndpointList<CoreAudioEndpointFacts>>()> core_audio;
  std::function<std::unique_ptr<NativeEndpointList<WasapiEndpointFacts>>()> wasapi;
};

/// Builds a manager whose drivers come from `factory`, whose endpoint monitor
/// comes from `endpoint_monitor_factory` and whose native device lists come
/// from `native_lists`; an empty monitor factory or list factory selects the
/// platform's own. Test-only seam, not installed.
std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory,
    EndpointMonitorFactory endpoint_monitor_factory = {}, NativeEndpointLists native_lists = {});

} // namespace orpheus::detail
