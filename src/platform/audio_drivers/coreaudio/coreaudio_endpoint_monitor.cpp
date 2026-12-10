// SPDX-License-Identifier: MIT
#include "coreaudio_endpoint_monitor.h"

#include <array>
#include <utility>

namespace orpheus {
namespace {

const std::array<AudioObjectPropertyAddress, 3>& endpointPropertyAddresses() {
  static const std::array<AudioObjectPropertyAddress, 3> addresses = {
      AudioObjectPropertyAddress{kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
                                 kAudioObjectPropertyElementMain},
      AudioObjectPropertyAddress{kAudioHardwarePropertyDefaultInputDevice,
                                 kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      AudioObjectPropertyAddress{kAudioHardwarePropertyDefaultOutputDevice,
                                 kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  return addresses;
}

} // namespace

CoreAudioEndpointMonitor::CoreAudioEndpointMonitor(ICoreAudioPropertyApi& property_api)
    : property_api_(property_api),
      core_([this](detail::EndpointMonitorCore::Signal& signal) { return addListeners(signal); },
            [this] { removeListeners(); }) {}

bool CoreAudioEndpointMonitor::addListeners(detail::EndpointMonitorCore::Signal& signal) {
  listener_context_ = &signal;
  for (const AudioObjectPropertyAddress& address : endpointPropertyAddresses()) {
    if (property_api_.addPropertyListener(kAudioObjectSystemObject, &address, &propertyChanged,
                                          listener_context_) != noErr) {
      removeListeners();
      return false;
    }
    ++listener_count_;
  }
  return true;
}

void CoreAudioEndpointMonitor::removeListeners() {
  for (size_t index = 0; index < listener_count_; ++index) {
    property_api_.removePropertyListener(kAudioObjectSystemObject,
                                         &endpointPropertyAddresses()[index], &propertyChanged,
                                         listener_context_);
  }
  listener_count_ = 0;
}

void CoreAudioEndpointMonitor::setCallback(std::function<void()> callback) {
  core_.setCallback(std::move(callback));
}

void CoreAudioEndpointMonitor::stop() noexcept {
  core_.stop();
}

OSStatus CoreAudioEndpointMonitor::propertyChanged(AudioObjectID, UInt32,
                                                   const AudioObjectPropertyAddress*,
                                                   void* context) noexcept {
  if (context != nullptr) {
    static_cast<detail::EndpointMonitorCore::Signal*>(context)->raise();
  }
  return noErr;
}

std::unique_ptr<CoreAudioEndpointMonitor> createCoreAudioEndpointMonitor() {
  static CoreAudioPropertyApi property_api;
  return std::make_unique<CoreAudioEndpointMonitor>(property_api);
}

} // namespace orpheus
