// SPDX-License-Identifier: MIT
#pragma once

#include "../endpoint_monitor_core.h"
#include "coreaudio_property_api.h"

#include <CoreAudio/CoreAudio.h>

#include <cstddef>
#include <functional>
#include <memory>

namespace orpheus {

/// Coalesces CoreAudio endpoint-catalog changes onto one control worker.
///
/// The callback runs off the CoreAudio listener thread. It may unregister
/// itself, replace itself, or destroy this monitor; its worker state remains
/// alive until the in-flight callback returns. Starting and stopping are
/// serialized. Clearing the callback, or destroying the monitor, stops and
/// joins the worker and waits for a callback in flight, so no callback runs
/// once that call returns, except when it is made from the callback itself.
/// Replacing the callback keeps monitoring and waits for a callback in flight.
class CoreAudioEndpointMonitor final {
public:
  explicit CoreAudioEndpointMonitor(ICoreAudioPropertyApi& property_api);

  CoreAudioEndpointMonitor(const CoreAudioEndpointMonitor&) = delete;
  CoreAudioEndpointMonitor& operator=(const CoreAudioEndpointMonitor&) = delete;

  /// Replaces the notification callback. An empty callback stops monitoring.
  void setCallback(std::function<void()> callback);
  /// Stops monitoring. Safe from the notification callback and safe to repeat.
  void stop() noexcept;

private:
  static OSStatus propertyChanged(AudioObjectID, UInt32, const AudioObjectPropertyAddress*,
                                  void* context) noexcept;
  bool addListeners(detail::EndpointMonitorCore::Signal& signal);
  void removeListeners();

  ICoreAudioPropertyApi& property_api_;
  size_t listener_count_{0};
  void* listener_context_{nullptr};
  detail::EndpointMonitorCore core_;
};

/// Builds an endpoint monitor backed by CoreAudio's native property API.
std::unique_ptr<CoreAudioEndpointMonitor> createCoreAudioEndpointMonitor();

} // namespace orpheus
