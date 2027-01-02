// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <audioclient.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <orpheus/audio_driver.h>
#include <orpheus/realtime_diagnostics.h>

#include "../../../core/common/device_service_log.h"
#include "../../../core/common/realtime_borrowed_target.h"
#include "wasapi_format_validation.h"
#include "wasapi_owner_thread.h"

namespace orpheus {

class IPerformanceMonitor;

namespace detail {

enum class WASAPIRenderStatus : uint8_t {
  Ready,
  NoFrames,
  Timeout,
  DeviceInvalidated,
  BackendFailure,
};

/// Wake-ups in a row that may arrive without the device's event before the
/// route is declared failed. One late event (a system suspend, a stalled
/// engine) is survivable; a stream that never signals again is not.
inline constexpr uint32_t kWASAPIMaxConsecutiveWaitTimeouts = 3;

struct WASAPIResolvedFormat {
  uint32_t sample_rate{0};
  /// Endpoint buffer capacity in frames, clamped to the field's range.
  uint16_t buffer_size{0};
  /// Channel count of the stream format: the endpoint's shared-mode width.
  uint16_t stream_channels{0};
  bool float32{false};
  WASAPIFormatShape format_shape{};
  /// Shared-mode mix rate of the endpoint; zero when unknown.
  uint32_t device_sample_rate{0};
  /// Rate-conversion stream flags the runtime initialized the stream with.
  uint32_t stream_flags{0};
  /// `wasapi:`-prefixed identifier of the endpoint the runtime opened; empty
  /// when the runtime cannot tell.
  std::string endpoint_id;
  /// IAudioClient::GetStreamLatency in stream frames; empty when the engine
  /// did not report it.
  std::optional<uint32_t> stream_latency_frames;
  /// Engine period of the stream in frames; zero when unknown.
  uint32_t engine_period_frames{0};
  /// True when the stream was opened through IAudioClient3 with an engine
  /// period shorter than the default.
  bool low_latency{false};
};

/// Testable boundary around COM/audio-client state and the worker wait path.
///
/// Threads: the driver destroys the runtime and calls initialize(),
/// prefillSilence(), start(), signalStop(), stop(), reset() and cleanup() on
/// its owner thread, one driver-owned thread that lives from the first
/// initialize() to the driver's destruction. Every service the runtime
/// acquires is therefore acquired and finally released on that one thread.
/// Before the first initialize() the runtime holds no service, and start(),
/// stop() and destruction of the driver run on the caller's thread.
/// wait(), getPadding(), acquire(), release(), clockPosition(),
/// monotonicNanoseconds(), enterRenderThread() and leaveRenderThread() run on
/// the render thread; the const queries may run on any thread.
class IWASAPIRenderRuntime {
public:
  virtual ~IWASAPIRenderRuntime() = default;

  virtual SessionGraphError initialize(const AudioDriverConfig& requested,
                                       WASAPIResolvedFormat& resolved) = 0;
  /// Queues silence in the stopped stream's endpoint buffer until
  /// `target_frames` are queued (or the buffer is full), so the first wake
  /// finds that much slack. `frames` receives the count written.
  virtual WASAPIRenderStatus prefillSilence(uint32_t target_frames, uint32_t& frames) noexcept = 0;
  virtual WASAPIRenderStatus start() noexcept = 0;
  virtual void signalStop() noexcept = 0;
  virtual WASAPIRenderStatus wait() noexcept = 0;
  virtual WASAPIRenderStatus getPadding(uint32_t& padding) noexcept = 0;
  virtual WASAPIRenderStatus acquire(uint32_t frames, BYTE*& device_buffer) noexcept = 0;
  virtual WASAPIRenderStatus release(uint32_t frames) noexcept = 0;
  virtual WASAPIRenderStatus stop() noexcept = 0;
  /// Discards the audio a stopped stream still holds, so the next start does
  /// not replay it.
  virtual WASAPIRenderStatus reset() noexcept = 0;
  virtual void cleanup() noexcept = 0;
  virtual uint32_t bufferFrames() const noexcept = 0;
  virtual bool float32() const noexcept = 0;
  /// Render thread. The device clock: how many stream frames the endpoint has
  /// played, and the host time (QueryPerformanceCounter domain, nanoseconds)
  /// at which it had played them. False when the clock is unavailable.
  virtual bool clockPosition(uint64_t& played_frames, uint64_t& host_time_ns) noexcept = 0;
  /// Render thread. A monotonic time in nanoseconds (the performance counter),
  /// for measuring how long the queue went without a refill. Zero when the
  /// counter is unavailable.
  virtual uint64_t monotonicNanoseconds() noexcept = 0;
  /// Control thread, lock-free. True while the route follows the default
  /// render endpoint and the system default is now a different endpoint.
  virtual bool defaultEndpointMoved() const noexcept = 0;
  /// Platform error code (HRESULT) of the most recent failed call; zero when
  /// no call has failed since initialize().
  virtual int32_t lastError() const noexcept = 0;
  /// Called on the render thread before its first wait. The Windows runtime
  /// joins the multithreaded apartment, turns on flush-to-zero and
  /// denormals-are-zero, raises the thread to time-critical priority and
  /// registers it with MMCSS as "Pro Audio". Returns false when neither the
  /// priority nor the registration took (the thread then renders at its
  /// default priority).
  virtual bool enterRenderThread() noexcept = 0;
  /// Called on the render thread after its last block, on every exit path.
  virtual void leaveRenderThread() noexcept = 0;
};

using WASAPIWorkerLauncher = std::function<std::thread(std::function<void()>)>;

/// Whether the driver library was built with callback timing
/// (ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING): only then does the render thread
/// feed an attached performance monitor.
bool wasapiCallbackTimingCompiled() noexcept;

std::unique_ptr<IWASAPIRenderRuntime> createWASAPIRenderRuntime();

/// Validates a byte-bounded native descriptor; failure clears shape.
bool validateWASAPINativeFormat(const void* descriptor, size_t descriptor_bytes,
                                WASAPIFormatShape& shape) noexcept;

/// Builds the self-authored request descriptor from a device mix format: the
/// mix descriptor at the requested sample rate. The channel count and speaker
/// layout stay the endpoint's own. Returns false when the mix descriptor
/// cannot describe the request.
bool buildWASAPIRequestDescriptor(const void* mix_descriptor, size_t mix_bytes,
                                  uint32_t sample_rate,
                                  std::vector<std::byte>& request_bytes) noexcept;

} // namespace detail

/// Shared-mode, event-driven WASAPI output.
///
/// The stream is opened at the endpoint's own channel count. The host's
/// channels are written into the endpoint lanes its output channel map names
/// (any distinct lanes, in any order); the other lanes carry silence. Nothing
/// is remixed.
///
/// Callback blocks never exceed the requested buffer size: a wake that has
/// more room than that renders it in several blocks.
///
/// Sample rate: the stream runs at the requested rate or does not open. An
/// endpoint whose mix rate differs converts the stream in the engine; an
/// endpoint that would only take a third rate is refused with
/// SessionGraphError::NotSupported.
///
/// Threads: initialize(), start(), stop() and destruction are synchronous and
/// may come from different threads, one call at a time. Each runs on a thread
/// the driver owns, which lives from the first initialize() to destruction, so
/// every COM service of the stream is acquired and released on that one
/// thread whichever thread calls. No call waits on the caller's thread. This
/// holds from the first initialize(): before it no service exists, and
/// start(), stop() and destruction run on the caller's thread.
///
/// Performance monitor (with ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING): one
/// device wake is one recorded callback, carrying every frame rendered in it
/// and the time spent rendering them, whatever number of blocks it took.
///
/// Time reference: `device_sample_position` is the stream position of the
/// block's first frame, counted in frames written since start() (the silence
/// queued before the first block included). `host_time_nanoseconds` is the
/// QueryPerformanceCounter-domain time at which the endpoint's device clock
/// reaches that frame, extrapolated from IAudioClock; zero when the clock
/// gave no reading on that wake. After a starved buffer the position is
/// re-based on the device clock when that has run past the frames written: it
/// jumps by the length of the gap on the block that carries `discontinuity`,
/// and host times follow the device again from that block on.
class WASAPIAudioDriver final : public IAudioDriver {
public:
  WASAPIAudioDriver();
  explicit WASAPIAudioDriver(std::unique_ptr<detail::IWASAPIRenderRuntime> runtime,
                             detail::WASAPIWorkerLauncher worker_launcher = {});
  ~WASAPIAudioDriver() override;

  SessionGraphError initialize(const AudioDriverConfig& requested) override;
  SessionGraphError start(IAudioCallback* callback) override;
  SessionGraphError stop() override;
  bool isRunning() const override;
  const AudioDriverConfig& getConfig() const override;
  std::string getDriverName() const override;
  uint32_t getLatencySamples() const override;
  AudioIoTelemetry getTelemetry() const noexcept override;
  AudioDriverCapabilities getCapabilities() const override;
  SessionGraphError initializeAudioOutput(const AudioOutputRouteRequest& request) override;
  AudioIoRouteState getAudioIoRouteState() const override;
  void setPerformanceMonitor(IPerformanceMonitor* monitor) override;
  AudioDeviceStreamState getDeviceStreamState() const noexcept override;
  size_t readDeviceWakeRecords(AudioDeviceWakeRecord* records, size_t capacity) noexcept override;

private:
  SessionGraphError initializeOnOwner(const AudioDriverConfig& requested) noexcept;
  SessionGraphError startOnOwner(IAudioCallback* callback) noexcept;
  SessionGraphError stopOnOwner() noexcept;
  void audioLoop() noexcept;
  void renderChunk(BYTE* device_frames, uint32_t frames, uint64_t stream_position,
                   uint64_t host_time_ns, bool discontinuity) noexcept;
  detail::WASAPIRenderStatus rollbackStart() noexcept;
  /// `backend_reported` is false when no backend call failed (a silent event,
  /// an impossible padding or buffer): the published backend code is then 0.
  void markTerminalFailure(detail::WASAPIRenderStatus status,
                           bool backend_reported = true) noexcept;
  void recordOutputDiscontinuity() noexcept;
  /// Logs a wake that wrote nothing because the device still held
  /// `queued_frames`.
  void noteIdleWake(uint64_t wake_ns, uint32_t queued_frames) noexcept;
  void clearCallback() noexcept;
  void cleanup() noexcept;
  bool hasResources() const noexcept;

  AudioDriverConfig config_{};
  std::unique_ptr<detail::IWASAPIRenderRuntime> runtime_;
  detail::WASAPIWorkerLauncher worker_launcher_;
  std::thread thread_;
  /// One callback block of planar scratch: chunk_frames_ per channel.
  std::vector<float> planar_storage_;
  std::vector<float*> planar_pointers_;
  /// Endpoint lane each host channel is written to.
  std::vector<uint16_t> output_lanes_;
  /// Largest block handed to the callback: the requested buffer size, or the
  /// endpoint buffer when that is smaller.
  uint32_t chunk_frames_{0};
  /// Frames the render thread keeps queued in the endpoint buffer: the whole
  /// buffer, or two engine periods on a low-latency stream, whose endpoint
  /// buffer is far longer than the latency it was opened for.
  uint32_t fill_frames_{0};
  /// Stream position of the next frame to write: the frames written since
  /// start(), moved on to the device clock after a starved buffer. Set by
  /// start() before the worker launches, then owned by the worker.
  uint64_t frames_written_{0};
  detail::DeviceServiceLog service_log_;
  detail::RealtimeBorrowedTarget<IAudioCallback> callback_target_;
  detail::RealtimeBorrowedTarget<IPerformanceMonitor> performance_monitor_target_;
  std::atomic<bool> running_{false};
  std::atomic<bool> initialized_{false};
  std::atomic<bool> reinitialize_required_{false};
  std::atomic<AudioRouteRuntimeOutcome> route_outcome_{AudioRouteRuntimeOutcome::Healthy};
  std::atomic<int32_t> route_backend_error_{0};
  /// Cumulative for the driver instance; initialize() does not reset it.
  std::atomic<uint64_t> output_discontinuities_{0};
  uint32_t requested_sample_rate_{0};
  uint32_t requested_buffer_size_{0};
  detail::WASAPIResolvedFormat resolved_{};
  /// Declared last: it ends first, after the destructor has released
  /// everything on it.
  detail::WASAPIOwnerThread owner_;
};

} // namespace orpheus

#endif
