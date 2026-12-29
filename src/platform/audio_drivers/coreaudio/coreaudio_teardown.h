// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver.h>

#include <CoreAudio/CoreAudio.h>

#include <atomic>
#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace orpheus {

class CoreAudioDriver;

namespace detail {

/// Process-wide account of native streams that are still being torn down.
///
/// CoreAudio can take seconds to stop a unit whose device was lost, so a driver
/// finishes that work off the caller's thread. A later initialize() on the same
/// device, by any driver, must not read the device as busy with a stream that is
/// on its way out: it waits here first. Other devices are not held up.
class CoreAudioTeardownRegistry {
public:
  static CoreAudioTeardownRegistry& instance();

  /// Blocks while a native teardown is pending on either device. Zero names no
  /// device. Returns whether it had to wait.
  bool waitForDevices(AudioDeviceID output, AudioDeviceID input);

  /// Destroys a quiesced driver on a thread of its own.
  void retire(std::unique_ptr<CoreAudioDriver> driver);

  /// Blocks until every driver passed to retire() is destroyed.
  void waitForRetirements();

private:
  friend class CoreAudioDeviceTeardown;

  struct Retirement {
    std::thread thread;
    std::atomic<bool> done{false};
  };

  std::mutex devices_mutex_;
  std::condition_variable devices_changed_;
  std::vector<AudioDeviceID> pending_devices_;
  // Separate from devices_mutex_: destroying a driver releases its devices.
  std::mutex retirements_mutex_;
  std::list<Retirement> retirements_;
  bool closed_{false};
};

/// Marks both devices as being torn down for the lifetime of the object.
class CoreAudioDeviceTeardown {
public:
  CoreAudioDeviceTeardown(AudioDeviceID output, AudioDeviceID input);
  ~CoreAudioDeviceTeardown();
  CoreAudioDeviceTeardown(const CoreAudioDeviceTeardown&) = delete;
  CoreAudioDeviceTeardown& operator=(const CoreAudioDeviceTeardown&) = delete;

private:
  const AudioDeviceID output_;
  const AudioDeviceID input_;
};

/// The driver createCoreAudioDriver() hands out. Destroying it silences the host
/// callback and returns; the native units are released by the registry.
class RetiringCoreAudioDriver final : public IAudioDriver {
public:
  explicit RetiringCoreAudioDriver(std::unique_ptr<CoreAudioDriver> driver);
  ~RetiringCoreAudioDriver() override;

  SessionGraphError initialize(const AudioDriverConfig& config) override;
  SessionGraphError start(IAudioCallback* callback) override;
  SessionGraphError stop() override;
  bool isRunning() const override;
  const AudioDriverConfig& getConfig() const override;
  std::string getDriverName() const override;
  uint32_t getLatencySamples() const override;
  AudioIoTelemetry getTelemetry() const noexcept override;
  AudioDriverCapabilities getCapabilities() const override;
  void setPerformanceMonitor(IPerformanceMonitor* monitor) override;
  ActiveAudioRoute getActiveRoute() const override;
  SessionGraphError initializeAudioOutput(const AudioOutputRouteRequest& request) override;
  AudioIoRouteState getAudioIoRouteState() const override;
  AudioRouteCompatibility probeRoute(const AudioDriverConfig& config) const override;

  CoreAudioDriver& driver() noexcept {
    return *driver_;
  }

private:
  std::unique_ptr<CoreAudioDriver> driver_;
};

} // namespace detail
} // namespace orpheus
