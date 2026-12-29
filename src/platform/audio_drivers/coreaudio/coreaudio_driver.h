// SPDX-License-Identifier: MIT
#pragma once

#include "../../../core/common/realtime_borrowed_target.h"
#include "coreaudio_property_api.h"
#include "coreaudio_route_monitor.h"
#include "coreaudio_route_resolver.h"
#include "coreaudio_teardown.h"

#include <orpheus/audio_driver.h>
#include <orpheus/directional_sample_rate_converter.h>

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace orpheus {

class IPerformanceMonitor;

namespace detail {

/// Internal test-only observation point for input-direction operations.
struct CoreAudioDriverDirectionAudit {
  enum class InputDirectionOperation : uint8_t {
    RefreshUid,
    Latency,
    StreamEnumeration,
    Capacity,
    Monitor,
    Aggregate,
    AudioUnitEnable,
    AudioUnitConfigure,
    RateTransaction,
    InputRender,
  };

  virtual ~CoreAudioDriverDirectionAudit() = default;
  virtual void beforeInputOperation(InputDirectionOperation operation) noexcept = 0;
};
using AudioOutputUnitStartFunction = OSStatus (*)(AudioUnit);

/// Private native-unit, lifecycle and prime seam. Installed driver interfaces are unchanged.
/// Hooks are control-side only; synthetic units never reach native calls.
struct CoreAudioDriverControlTestHooks {
  enum class Operation : uint8_t { Start, Stop };
  static OSStatus createHalOutputUnit(AudioUnit* unit);
  void* context{nullptr};
  OSStatus (*createUnit)(AudioUnit*){&createHalOutputUnit};
  OSStatus (*setUnitProperty)(AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement,
                              const void*, UInt32){&AudioUnitSetProperty};
  OSStatus (*initializeUnit)(AudioUnit){&AudioUnitInitialize};
  OSStatus (*stopUnit)(AudioUnit){&AudioOutputUnitStop};
  OSStatus (*uninitializeUnit)(AudioUnit){&AudioUnitUninitialize};
  OSStatus (*disposeUnit)(AudioUnit){&AudioComponentInstanceDispose};
  OSStatus (*getUnitProperty)(AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement,
                              void*, UInt32*){&AudioUnitGetProperty};
  std::chrono::steady_clock::time_point (*primeNow)(void*){nullptr};
  void (*primePollWait)(void*, std::chrono::milliseconds){nullptr};
  void (*beforeControlLock)(void*, Operation){nullptr};
};

} // namespace detail

/// CoreAudio HAL output driver with stable UID routing and control-thread
/// route-state monitoring.
///
/// initialize(), start() and stop() serialize behind mutex_. Converted input
/// startup polls readiness to an explicit two-second deadline while holding it.
/// One millisecond is polling cadence, not a readiness condition. The deadline
/// bounds the prime poll, not AudioUnit/OS calls or scheduling, and is not a hard
/// end-to-end control-latency guarantee.
///
/// Status reads never take mutex_ and never call CoreAudio: they return the state
/// last published, which the route worker refreshes while the route runs.
///
/// Once started, a route has one owner for its native stop: the route worker.
/// stop() and route loss both silence the host callback first; stop() returns
/// then, and the worker finishes the native part. initialize(), start() and the
/// destructor join the worker before they touch the units again.
class CoreAudioDriver : public IAudioDriver {
public:
  CoreAudioDriver();
  explicit CoreAudioDriver(std::shared_ptr<const detail::ICoreAudioRouteQuery> query);
  CoreAudioDriver(std::shared_ptr<const detail::ICoreAudioRouteQuery> query,
                  std::shared_ptr<ICoreAudioPropertyApi> property_api,
                  detail::CoreAudioDriverDirectionAudit* direction_audit = nullptr,
                  detail::AudioOutputUnitStartFunction audio_unit_start = nullptr);
  CoreAudioDriver(std::shared_ptr<const detail::ICoreAudioRouteQuery> query,
                  ICoreAudioPropertyApi& property_api,
                  detail::CoreAudioDriverDirectionAudit* direction_audit = nullptr);

  ~CoreAudioDriver() override;

  /// Stops the route and marks its devices as being torn down until this object
  /// is destroyed. Returns false when there is no native unit left to release.
  bool prepareRetirement();

  SessionGraphError initialize(const AudioDriverConfig& config) override;
  SessionGraphError start(IAudioCallback* callback) override;
  SessionGraphError stop() override;
  bool isRunning() const override;
  const AudioDriverConfig& getConfig() const override;
  std::string getDriverName() const override;
  uint32_t getLatencySamples() const override;
  AudioIoTelemetry getTelemetry() const noexcept override;
  AudioDriverCapabilities getCapabilities() const override;
  ActiveAudioRoute getActiveRoute() const override;
  SessionGraphError initializeAudioOutput(const AudioOutputRouteRequest& request) override;
  AudioIoRouteState getAudioIoRouteState() const override;
  AudioRouteCompatibility probeRoute(const AudioDriverConfig& config) const override;

  void setPerformanceMonitor(IPerformanceMonitor* monitor) override;

  void setInputRenderFailuresForTesting(uint64_t count) noexcept;
  void incrementInputRenderFailuresForTesting() noexcept;

  /// Test-only entry point for the static AudioUnit render callback. The
  /// production AudioUnit installs renderCallback directly; this wrapper lets
  /// injected-shape tests exercise the same code path without hardware.
  static OSStatus renderCallbackForTesting(void* in_ref_con,
                                           AudioUnitRenderActionFlags* io_action_flags,
                                           const AudioTimeStamp* in_time_stamp,
                                           UInt32 in_bus_number, UInt32 in_number_frames,
                                           AudioBufferList* io_data);

private:
  friend struct CoreAudioDriverTestAccess;
  void observeControlLock(detail::CoreAudioDriverControlTestHooks::Operation) const;
  std::chrono::steady_clock::time_point primeNow() const;
  /// Host clock in nanoseconds that times the device callback for the monitor.
  static uint64_t hostClockNanos() noexcept;
  void waitForPrimePoll() const;
  static OSStatus renderCallback(void* inRefCon, AudioUnitRenderActionFlags* ioActionFlags,
                                 const AudioTimeStamp* inTimeStamp, UInt32 inBusNumber,
                                 UInt32 inNumberFrames, AudioBufferList* ioData);
  static OSStatus inputRenderCallback(void* inRefCon, AudioUnitRenderActionFlags* ioActionFlags,
                                      const AudioTimeStamp* inTimeStamp, UInt32 inBusNumber,
                                      UInt32 inNumberFrames, AudioBufferList* ioData);
  void recordInputRenderFailure() noexcept;
  void recordRouteBackendError(OSStatus status) noexcept;
  void recordInputFifoOverrun() noexcept;
  void recordInputFifoUnderrun() noexcept;
  void recordInputConversionFailure() noexcept;
  void recordOutputConversionFailure() noexcept;
  void recordOutputDiscontinuity() noexcept;
  void failRealtimeConversion(AudioRouteRuntimeOutcome outcome) noexcept;
  void notifyInputOperation(
      detail::CoreAudioDriverDirectionAudit::InputDirectionOperation) const noexcept;

  uint32_t getChannelCount(AudioDeviceID device_id, AudioObjectPropertyScope scope) const;
  std::optional<std::string> getDeviceUID(AudioDeviceID device_id) const;
  CFStringRef copyDeviceUID(AudioDeviceID device_id) const;
  UInt32 getClockDomain(AudioDeviceID device_id) const;
  UInt32 getUInt32Property(AudioDeviceID device_id, AudioObjectPropertySelector selector,
                           AudioObjectPropertyScope scope) const;
  std::optional<UInt32> getOptionalUInt32Property(AudioDeviceID device_id,
                                                  AudioObjectPropertySelector selector,
                                                  AudioObjectPropertyScope scope) const;
  std::optional<UInt32> getOptionalStreamLatency(AudioDeviceID device_id,
                                                 AudioObjectPropertyScope scope) const;
  std::vector<AudioStreamID> enumerateStreams(AudioDeviceID device_id,
                                              AudioObjectPropertyScope scope) const;
  std::optional<AudioStreamBasicDescription>
  getStreamFormat(AudioStreamID stream_id, AudioObjectPropertySelector selector) const;

  AudioDeviceID createAggregateDevice(AudioDeviceID input_device_id,
                                      AudioDeviceID output_device_id);
  bool validateAudioUnitFormat(AudioUnit unit, AudioUnitScope scope, UInt32 element,
                               Float64 expected_rate, UInt16 expected_channels) const noexcept;
  SessionGraphError setupInputAudioUnit();
  SessionGraphError setupAudioUnit(AudioDeviceID device_id);
  bool prepareConverters();
  bool createRouteMonitor(const ActiveAudioRoute& route);
  bool startRouteMonitor();
  void joinRouteWorker();
  void routeMonitorLoop();
  void publishTerminalRouteOutcome(AudioRouteRuntimeOutcome outcome) noexcept;
  void publishRoutePollResult(CoreAudioRoutePollResult result) noexcept;
  /// Reads the active route from CoreAudio, publishes it and returns it.
  ActiveAudioRoute refreshActiveRoute();
  void publishRoute(const ActiveAudioRoute& route, const AudioLatencyBreakdown& latency);

  AudioRouteLatency summarizeLatency(const AudioLatencyBreakdown& detailed) const;
  AudioLatencyBreakdown queryDetailedLatencyBreakdown() const;
  std::optional<uint32_t> queryMaximumBufferFrames(AudioDeviceID device_id,
                                                   AudioObjectPropertyScope scope) const;
  void negotiateOutputBufferFrames();
  bool allocateRenderBuffers(uint32_t maximum_frames) noexcept;

  AudioRouteRuntimeOutcome disableAutomaticHogMode() noexcept;
  bool restoreAutomaticHogMode() noexcept;
  void cleanupAudioUnit();
  /// Closes callback admission and drains the callback in flight. No CoreAudio calls.
  void quiesceRendering();
  /// Stops each started unit once and removes the route listeners. Runs on the
  /// route worker, or on the control thread when there is no worker.
  void finishNativeStop();

  detail::CoreAudioRouteResolver route_resolver_;
  CoreAudioPropertyApi production_property_api_;
  ICoreAudioPropertyApi* property_api_{nullptr};
  std::shared_ptr<ICoreAudioPropertyApi> injected_property_api_;
  detail::AudioOutputUnitStartFunction audio_unit_start_{&AudioOutputUnitStart};
  detail::CoreAudioDriverControlTestHooks control_test_hooks_;
  detail::CoreAudioDriverDirectionAudit* direction_audit_{nullptr};
  AudioDriverConfig config_;

  AudioUnit audio_unit_{nullptr};
  AudioUnit input_audio_unit_{nullptr};
  AudioDeviceID device_id_{0};
  AudioDeviceID aggregate_device_id_{0};
  AudioDeviceID input_device_id_{0};
  AudioDeviceID output_device_id_{0};
  uint32_t input_channel_offset_{0};
  uint32_t available_input_channels_{0};
  uint32_t available_output_channels_{0};

  std::atomic<bool> is_running_{false};
  std::atomic<uint64_t> input_render_failures_{0};
  std::atomic<uint64_t> input_fifo_overruns_{0};
  std::atomic<uint64_t> input_fifo_underruns_{0};
  std::atomic<uint64_t> input_conversion_failures_{0};
  std::atomic<uint64_t> output_conversion_failures_{0};
  /// Cumulative for the driver instance; initialize() does not reset them.
  /// `output_overloads_` is incremented from the HAL notification thread and
  /// must outlive `route_monitor_`.
  std::atomic<uint64_t> output_overloads_{0};
  std::atomic<uint64_t> output_discontinuities_{0};
  uint32_t render_capacity_frames_{0};
  uint32_t input_render_capacity_frames_{0};
  std::atomic<AudioRouteRuntimeOutcome> route_outcome_{AudioRouteRuntimeOutcome::Healthy};
  std::atomic<int32_t> route_backend_error_{0};
  std::atomic<uint32_t> render_sample_rate_{0};
  std::atomic<uint32_t> render_max_callback_frames_{0};
  std::atomic<uint32_t> input_render_max_callback_frames_{0};
  std::atomic<uint32_t> render_chunk_frames_{0};
  std::atomic<uint16_t> render_input_channels_{0};
  std::atomic<uint16_t> render_output_channels_{0};

  std::vector<uint16_t> input_channel_map_;
  std::vector<uint16_t> output_channel_map_;
  uint32_t input_physical_rate_{0};
  uint32_t output_physical_rate_{0};
  uint16_t input_client_channels_{0};
  uint16_t output_client_channels_{0};
  bool input_conversion_active_{false};
  bool output_conversion_active_{false};
  uint16_t input_virtual_format_channels_{0};
  uint16_t output_virtual_format_channels_{0};
  bool input_is_bluetooth_{false};
  bool output_is_bluetooth_{false};
  bool endpoints_related_{false};
  bool output_mono_fallback_{false};
  uint32_t input_prime_frames_{0};
  int64_t input_pi_integral_{0};
  audio_utils::DirectionalSampleRateConverter input_converter_;
  audio_utils::DirectionalSampleRateConverter output_converter_;
  int32_t input_correction_ppm_{0};
  std::unique_ptr<CoreAudioRouteMonitor> route_monitor_;
  std::atomic<bool> route_monitor_active_{false};
  std::thread route_monitor_thread_;

  detail::RealtimeBorrowedTarget<CoreAudioDriver> input_callback_target_;
  detail::RealtimeBorrowedTarget<CoreAudioDriver> output_callback_target_;
  detail::RealtimeBorrowedTarget<IAudioCallback> callback_target_;
  detail::RealtimeBorrowedTarget<IPerformanceMonitor> performance_monitor_target_;
  /// Clock for the monitor's callback interval; tests substitute a scripted one.
  uint64_t (*callback_clock_ns_)() noexcept {&CoreAudioDriver::hostClockNanos};
  uint64_t expected_stream_sample_{0};
  uint64_t session_frame_position_{0};
  bool stream_timeline_initialized_{false};
  bool conversion_timeline_initialized_{false};

  std::vector<float*> input_buffers_;
  std::vector<float*> output_buffers_;
  std::vector<float*> input_render_chunk_buffers_;
  std::vector<const float*> input_chunk_buffers_;
  std::vector<float*> output_chunk_buffers_;
  std::vector<float> input_storage_;
  std::vector<float> output_storage_;
  std::vector<uint8_t> input_abl_storage_;
  std::vector<const float*> input_capture_const_buffers_;
  std::vector<float*> input_capture_buffers_;
  std::vector<float*> output_native_buffers_;
  std::vector<float> input_capture_storage_;
  std::vector<float> output_native_storage_;
  bool automatic_hog_mode_changed_{false};
  UInt32 previous_hog_mode_allowed_{0};
  // Set before a native start, cleared by its one native stop.
  bool output_unit_started_{false};
  bool input_unit_started_{false};
  std::mutex quiesce_mutex_;
  std::optional<detail::CoreAudioDeviceTeardown> native_teardown_;
  std::atomic<bool> native_teardown_pending_{false};
  std::optional<detail::CoreAudioDeviceTeardown> retirement_;

  struct PublishedRoute {
    ActiveAudioRoute route;
    AudioLatencyBreakdown latency;
    std::string selected_input_device_id;
    std::string selected_output_device_id;
    uint32_t requested_buffer_size = AudioDriverConfig{}.buffer_size;
  };
  // Held only to copy; never across a CoreAudio call.
  mutable std::mutex published_mutex_;
  PublishedRoute published_;

  mutable std::mutex mutex_;
};

} // namespace orpheus
