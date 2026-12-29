// SPDX-License-Identifier: MIT
#include "coreaudio_teardown.h"

#include "coreaudio_driver.h"

#include <algorithm>
#include <utility>

namespace orpheus::detail {

CoreAudioTeardownRegistry& CoreAudioTeardownRegistry::instance() {
  // Never destroyed: a host may own a driver in a static that outlives any
  // object built here. Exit still joins the retirement threads.
  static auto* const registry = new CoreAudioTeardownRegistry();
  static const struct ExitJoin {
    ~ExitJoin() {
      registry->waitForRetirements();
      std::lock_guard<std::mutex> lock(registry->retirements_mutex_);
      registry->closed_ = true;
    }
  } exit_join;
  return *registry;
}

bool CoreAudioTeardownRegistry::waitForDevices(AudioDeviceID output, AudioDeviceID input) {
  const auto idle = [&] {
    return std::none_of(pending_devices_.begin(), pending_devices_.end(),
                        [&](AudioDeviceID id) { return id == output || id == input; });
  };
  std::unique_lock<std::mutex> lock(devices_mutex_);
  if (idle()) {
    return false;
  }
  devices_changed_.wait(lock, idle);
  return true;
}

void CoreAudioTeardownRegistry::retire(std::unique_ptr<CoreAudioDriver> driver) {
  std::lock_guard<std::mutex> lock(retirements_mutex_);
  for (auto entry = retirements_.begin(); entry != retirements_.end();) {
    if (entry->done.load(std::memory_order_acquire)) {
      entry->thread.join();
      entry = retirements_.erase(entry);
    } else {
      ++entry;
    }
  }
  if (closed_) {
    driver.reset();
    return;
  }
  Retirement& retirement = retirements_.emplace_back();
  try {
    retirement.thread = std::thread([&retirement, owned = std::move(driver)]() mutable {
      owned.reset();
      retirement.done.store(true, std::memory_order_release);
    });
  } catch (...) {
    // No thread to be had: unwinding destroyed the driver on this one.
    retirements_.pop_back();
  }
}

void CoreAudioTeardownRegistry::waitForRetirements() {
  std::list<Retirement> finishing;
  {
    std::lock_guard<std::mutex> lock(retirements_mutex_);
    finishing.swap(retirements_);
  }
  for (auto& retirement : finishing) {
    retirement.thread.join();
  }
}

CoreAudioDeviceTeardown::CoreAudioDeviceTeardown(AudioDeviceID output, AudioDeviceID input)
    : output_(output), input_(input) {
  auto& registry = CoreAudioTeardownRegistry::instance();
  std::lock_guard<std::mutex> lock(registry.devices_mutex_);
  for (const AudioDeviceID id : {output_, input_}) {
    if (id != 0) {
      registry.pending_devices_.push_back(id);
    }
  }
}

CoreAudioDeviceTeardown::~CoreAudioDeviceTeardown() {
  auto& registry = CoreAudioTeardownRegistry::instance();
  {
    std::lock_guard<std::mutex> lock(registry.devices_mutex_);
    auto& pending = registry.pending_devices_;
    for (const AudioDeviceID id : {output_, input_}) {
      const auto found = std::find(pending.begin(), pending.end(), id);
      if (found != pending.end()) {
        pending.erase(found);
      }
    }
  }
  registry.devices_changed_.notify_all();
}

RetiringCoreAudioDriver::RetiringCoreAudioDriver(std::unique_ptr<CoreAudioDriver> driver)
    : driver_(std::move(driver)) {}

RetiringCoreAudioDriver::~RetiringCoreAudioDriver() {
  if (driver_->prepareRetirement()) {
    CoreAudioTeardownRegistry::instance().retire(std::move(driver_));
  }
}

SessionGraphError RetiringCoreAudioDriver::initialize(const AudioDriverConfig& config) {
  return driver_->initialize(config);
}

SessionGraphError RetiringCoreAudioDriver::start(IAudioCallback* callback) {
  return driver_->start(callback);
}

SessionGraphError RetiringCoreAudioDriver::stop() {
  return driver_->stop();
}

bool RetiringCoreAudioDriver::isRunning() const {
  return driver_->isRunning();
}

const AudioDriverConfig& RetiringCoreAudioDriver::getConfig() const {
  return driver_->getConfig();
}

std::string RetiringCoreAudioDriver::getDriverName() const {
  return driver_->getDriverName();
}

uint32_t RetiringCoreAudioDriver::getLatencySamples() const {
  return driver_->getLatencySamples();
}

AudioIoTelemetry RetiringCoreAudioDriver::getTelemetry() const noexcept {
  return driver_->getTelemetry();
}

AudioDriverCapabilities RetiringCoreAudioDriver::getCapabilities() const {
  return driver_->getCapabilities();
}

void RetiringCoreAudioDriver::setPerformanceMonitor(IPerformanceMonitor* monitor) {
  driver_->setPerformanceMonitor(monitor);
}

ActiveAudioRoute RetiringCoreAudioDriver::getActiveRoute() const {
  return driver_->getActiveRoute();
}

SessionGraphError
RetiringCoreAudioDriver::initializeAudioOutput(const AudioOutputRouteRequest& request) {
  return driver_->initializeAudioOutput(request);
}

AudioIoRouteState RetiringCoreAudioDriver::getAudioIoRouteState() const {
  return driver_->getAudioIoRouteState();
}

AudioRouteCompatibility RetiringCoreAudioDriver::probeRoute(const AudioDriverConfig& config) const {
  return driver_->probeRoute(config);
}

} // namespace orpheus::detail
