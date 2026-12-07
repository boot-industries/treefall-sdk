// SPDX-License-Identifier: MIT
#pragma once

#include "coreaudio_property_api.h"

#include <CoreAudio/CoreAudio.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace orpheus {

/// Control-thread result from servicing a CoreAudio route notification.
enum class CoreAudioRoutePollResult : uint8_t {
  NoChange,
  SampleRateChanged,
  BufferSizeChanged,
  FormatChanged,
  InputUnavailable,
  OutputUnavailable,
  BackendFailure,
};

struct CoreAudioRouteDevice {
  AudioDeviceID device_id = 0;
  bool monitors_input = false;
  bool monitors_output = false;
  bool is_private_aggregate = false;
  uint32_t expected_sample_rate = 0;
  /// Also watch this device for kAudioDeviceProcessorOverload and count each
  /// notification into the monitor's overload counter.
  bool counts_overloads = false;
};

/// One stream whose virtual and physical formats are part of the active route.
struct CoreAudioRouteStream {
  AudioStreamID stream_id = 0;
  AudioStreamBasicDescription expected_virtual_format{};
  AudioStreamBasicDescription expected_physical_format{};
};

/// Watches the physical route outside the render callback.
///
/// Property listeners perform only atomic notification. The control worker
/// calls poll(), which performs passive HAL reads and never writes a property,
/// rebuilds a route, or reinitializes an AudioUnit.
class CoreAudioRouteMonitor final {
public:
  /// `overload_counter`, when non-null, receives one relaxed increment per
  /// processor-overload notification of every device with `counts_overloads`.
  /// The counter is caller-owned and must outlive the monitor; overload
  /// notifications neither wake the route worker nor mark the route changed.
  CoreAudioRouteMonitor(ICoreAudioPropertyApi& property_api, uint32_t expected_sample_rate,
                        uint32_t expected_buffer_frames, std::vector<CoreAudioRouteDevice> devices,
                        std::vector<CoreAudioRouteStream> streams,
                        std::atomic<uint64_t>* overload_counter = nullptr);
  ~CoreAudioRouteMonitor();

  CoreAudioRouteMonitor(const CoreAudioRouteMonitor&) = delete;
  CoreAudioRouteMonitor& operator=(const CoreAudioRouteMonitor&) = delete;

  bool start() noexcept;
  void stop() noexcept;
  void requestCheck() noexcept;

  /// Terminal transition for the control/worker context: publishes the
  /// terminal state and wakes a waiting route worker.
  void closeAdmission() noexcept;

  /// Terminal transition for the CoreAudio device (realtime) callback.
  /// Lock-free atomics only — no notification, no lock, no allocation, no
  /// syscall. Safe to call from the render callback.
  void closeAdmissionFromCallback() noexcept;

  void waitForChange() noexcept;
  CoreAudioRoutePollResult poll() noexcept;
  bool permitsRendering() const noexcept;
  bool isTerminal() const noexcept;

  /// Number of times a waiting route worker has been notified. Exposed so the
  /// notification behaviour of the monitor is observable: the device-callback
  /// terminal transition must never increment it.
  uint64_t notificationCount() const noexcept {
    return notification_count_.load(std::memory_order_acquire);
  }

private:
  struct ListenerRegistration {
    AudioObjectID object_id = 0;
    AudioObjectPropertyAddress address{};
    AudioObjectPropertyListenerProc proc = nullptr;
  };

  static OSStatus propertyChanged(AudioObjectID, UInt32, const AudioObjectPropertyAddress*,
                                  void* context) noexcept;
  static OSStatus processorOverloaded(AudioObjectID, UInt32, const AudioObjectPropertyAddress*,
                                      void* context) noexcept;
  static AudioObjectPropertyAddress deviceAddress(AudioObjectPropertySelector selector) noexcept;
  static AudioObjectPropertyAddress streamAddress(AudioObjectPropertySelector selector) noexcept;
  static bool streamLayoutsEqual(const AudioStreamBasicDescription& lhs,
                                 const AudioStreamBasicDescription& rhs) noexcept;
  static bool readUInt32(ICoreAudioPropertyApi& property_api, AudioObjectID object_id,
                         const AudioObjectPropertyAddress& address, UInt32& value) noexcept;
  static bool readFloat64(ICoreAudioPropertyApi& property_api, AudioObjectID object_id,
                          const AudioObjectPropertyAddress& address, Float64& value) noexcept;
  static bool readFormat(ICoreAudioPropertyApi& property_api, AudioObjectID object_id,
                         const AudioObjectPropertyAddress& address,
                         AudioStreamBasicDescription& value) noexcept;

  enum class State : uint8_t { Stopped, Active, Terminal };
  void signalStateChange() noexcept;

  /// Upper bound on how long the route worker sleeps before it re-checks the
  /// terminal state. A device-callback terminal transition cannot notify the
  /// worker, so the worker observes it within this bound.
  static constexpr std::chrono::milliseconds kRouteMonitorWaitTimeout{100};

  ICoreAudioPropertyApi& property_api_;
  const Float64 expected_sample_rate_;
  const UInt32 expected_buffer_frames_;
  std::vector<CoreAudioRouteDevice> devices_;
  std::vector<CoreAudioRouteStream> streams_;
  std::vector<ListenerRegistration> registrations_;
  std::atomic<State> state_{State::Stopped};
  std::atomic<bool> pending_{false};
  std::atomic<uint64_t> notification_count_{0};
  std::atomic<uint64_t>* overload_counter_{nullptr};
  size_t registered_count_{0};
  std::mutex changeMutex_;
  std::condition_variable changeCv_;
};

} // namespace orpheus
