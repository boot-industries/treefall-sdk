// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/errors.h>
#include <orpheus/export.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace orpheus {

class IPerformanceMonitor;

/// Physical-to-logical channel selections for a configured route.
struct AudioRouteChannelMap {
  std::vector<uint16_t> input_channels;
  std::vector<uint16_t> output_channels;
};
enum class AudioSampleRatePolicy : uint8_t {
  PreserveDeviceRate = 0,
  RequestExactRate = 1,
  RequestExactRateOrConvert = 2,
};

enum class AudioOutputChannelPolicy : uint8_t {
  RequireRequestedChannels = 0,
  AllowMonoFallback = 1,
};

enum class AudioRouteCompatibilityStatus : uint8_t {
  Compatible = 0,
  RequiresSampleRateChange = 1,
  InputUnavailable = 2,
  OutputUnavailable = 3,
  SampleRateUnsupported = 4,
  InvalidChannelMap = 5,
  PermissionDenied = 6,
  BackendFailure = 7,
  ProfileConflict = 8,
  /// AudioDriverConfig::output_device_sample_rate cannot be met: the device does not offer the
  /// rate, is in use at another one, does not let it be set, or the session rate cannot be
  /// converted to it.
  OutputDeviceRateUnavailable = 9,
};

struct AudioRouteCompatibility {
  AudioRouteCompatibilityStatus status = AudioRouteCompatibilityStatus::BackendFailure;
  std::string resolved_input_device_id;
  std::string resolved_output_device_id;
  uint32_t requested_sample_rate = 0;
  uint32_t current_input_sample_rate = 0;
  uint32_t current_output_sample_rate = 0;
  bool input_rate_change_required = false;
  bool output_rate_change_required = false;
  bool input_is_running_somewhere = false;
  bool output_is_running_somewhere = false;
  uint32_t planned_input_client_rate = 0;
  uint32_t planned_output_client_rate = 0;
  uint16_t requested_output_channels = 0;
  uint16_t resolved_output_channels = 0;
  uint16_t input_virtual_format_channels = 0;
  uint16_t output_virtual_format_channels = 0;
  bool input_conversion_required = false;
  bool output_conversion_required = false;
  bool input_is_bluetooth = false;
  bool output_is_bluetooth = false;
  bool endpoints_related = false;
  bool requires_post_bind_reprobe = false;
  bool output_mono_fallback_planned = false;
  std::string detail;
};

/// Audio driver configuration.
///
/// Backend endpoint identifiers are stable backend IDs. CoreAudio consumes
/// `kAudioDevicePropertyDeviceUID` values; an empty direction selects that
/// direction's current system default.
struct AudioDriverConfig {
  uint32_t sample_rate = 48000; ///< Sample rate in Hz
  uint16_t buffer_size = 512;   ///< Buffer size in frames
  uint16_t num_inputs = 2;      ///< Number of input channels
  std::string input_device_id;  ///< Stable input endpoint ID (empty = default)
  uint16_t num_outputs = 2;     ///< Number of output channels
  std::string output_device_id; ///< Stable output endpoint ID (empty = default)
  std::string device_name;      ///< Optional host-visible display name

  /// Physical-to-logical channel selection for each direction.
  /// An empty vector selects consecutive physical channels starting at zero.
  AudioRouteChannelMap channel_map{};
  AudioSampleRatePolicy sample_rate_policy = AudioSampleRatePolicy::PreserveDeviceRate;
  AudioOutputChannelPolicy output_channel_policy =
      AudioOutputChannelPolicy::RequireRequestedChannels;
  /// Rate the output device must run at, independent of `sample_rate`, which stays the rate the
  /// callback renders at. The driver sets the device to it and converts when the two differ; it
  /// refuses (`OutputDeviceRateUnavailable`) rather than open at any other rate. Unset leaves the
  /// device rate to `sample_rate_policy`.
  ///
  /// CoreAudio only, and only with `RequestExactRateOrConvert` (`InvalidParameter` otherwise).
  /// The Dummy and WASAPI drivers return `NotSupported` when it is set; the ASIO driver does not
  /// read it.
  std::optional<uint32_t> output_device_sample_rate;
};

/// Decomposed route latency reported by the backend.
///
/// `complete` is true only when all mandatory terms for the active route were
/// measured. A missing term is never estimated from buffer size or wall time.
struct AudioRouteLatency {
  uint32_t capture_frames = 0;
  uint32_t playback_frames = 0;
  uint32_t processing_frames = 0;
  bool complete = false;
};

/// Runtime outcome that can invalidate active audio I/O.
enum class AudioRouteRuntimeOutcome : uint8_t {
  Healthy = 0,
  SampleRateUnsupported = 1,
  SampleRateChangeFailed = 2,
  SampleRateChanged = 3,
  BufferSizeChanged = 4,
  FormatChanged = 5,
  ChannelMapInvalid = 6,
  InputRouteUnavailable = 7,
  OutputRouteUnavailable = 8,
  PermissionDenied = 9,
  BackendFailure = 10,
  ProfileConflict = 11,
  InputConversionFailed = 12,
  OutputConversionFailed = 13,
  /// The requested output device rate was refused before anything was opened. The device keeps
  /// the rate it had.
  OutputDeviceRateUnavailable = 14,
};

/// Control-thread snapshot of the physical route negotiated by a backend.
///
/// This is route identity and capability state, not a UI catalog row. IDs are
/// persistent backend IDs; CoreAudio reports physical endpoint UIDs even when
/// it uses a private aggregate as the AudioUnit device.
struct ActiveAudioRoute {
  std::string input_device_id;
  std::string output_device_id;
  std::vector<uint16_t> input_channels;
  std::vector<uint16_t> output_channels;
  uint16_t available_input_channels = 0;
  uint16_t available_output_channels = 0;
  uint32_t requested_sample_rate = 0;
  uint32_t actual_sample_rate = 0;
  uint32_t actual_buffer_frames = 0;
  AudioRouteLatency latency;
  bool input_alive = false;
  bool output_alive = false;
  uint32_t input_physical_sample_rate = 0;
  uint32_t output_physical_sample_rate = 0;
  uint32_t input_client_sample_rate = 0;
  uint32_t output_client_sample_rate = 0;
  uint16_t requested_output_channels = 0;
  uint16_t resolved_output_channels = 0;
  uint16_t input_virtual_format_channels = 0;
  uint16_t output_virtual_format_channels = 0;
  uint16_t input_client_format_channels = 0;
  uint16_t output_client_format_channels = 0;
  bool input_conversion_active = false;
  bool output_conversion_active = false;
  bool input_is_bluetooth = false;
  bool output_is_bluetooth = false;
  bool endpoints_related = false;
  bool output_mono_fallback = false;
};

/// Playback route lifecycle as observed by a backend.
///
/// `InputUnavailable` and `OutputUnavailable` identify a failed physical
/// endpoint when the backend can distinguish a direction. Terminal states
/// require an explicit initialize() before the route may render again.
enum class AudioRouteState : uint8_t {
  Inactive,
  Starting,
  Running,
  DegradedDuplex,
  ReconfigurationRequired,
  InputUnavailable,
  OutputUnavailable,
  PermissionDenied,
  Failed,
};

/// Direction-specific latency terms. Missing terms remain unknown; callers
/// must not substitute requested buffer sizes or estimates for them.
struct AudioLatencyBreakdown {
  std::optional<uint32_t> input_device_frames;
  std::optional<uint32_t> input_safety_offset_frames;
  std::optional<uint32_t> input_stream_frames;
  std::optional<uint32_t> input_converter_frames;
  std::optional<uint32_t> output_device_frames;
  std::optional<uint32_t> output_safety_offset_frames;
  std::optional<uint32_t> output_stream_frames;
  std::optional<uint32_t> output_converter_frames;
  std::optional<uint32_t> callback_buffer_frames;
  std::optional<uint32_t> aggregate_or_audio_unit_frames;
  std::optional<uint32_t> input_audio_unit_frames;
  std::optional<uint32_t> output_audio_unit_frames;
  bool complete = false;
};

/// Strict output-only route request. Empty output_device_id follows the
/// backend's current default output; non-empty IDs are never defaulted.
///
/// The driver creates no input route. Output channels identify distinct
/// physical output indices and must be valid for the selected endpoint.
/// CoreAudio output-only requests always use `RequestExactRateOrConvert`.
/// `requested_sample_rate` is a session target for `CoreAudioDriver`: it
/// attempts a safe nominal-rate change and otherwise uses output sample-rate
/// conversion. Callers cannot select `PreserveDeviceRate` through this
/// CoreAudio adapter. Dummy and other backend implementations retain their
/// own output-only semantics.
struct AudioOutputRouteRequest {
  std::string output_device_id;
  std::vector<uint16_t> output_channel_map;
  uint32_t requested_sample_rate = 48000;
  uint32_t requested_buffer_size = 512;
  /// See AudioDriverConfig::output_device_sample_rate.
  std::optional<uint32_t> output_device_sample_rate;
};

/// Control-thread snapshot of selected and active I/O route state.
struct AudioIoRouteState {
  AudioRouteState state = AudioRouteState::Inactive;
  std::string selected_input_device_id;
  std::string selected_output_device_id;
  std::string active_input_device_id;
  std::string active_output_device_id;
  std::vector<uint16_t> active_input_channel_map;
  std::vector<uint16_t> active_output_channel_map;
  uint32_t requested_sample_rate = 0;
  uint32_t actual_sample_rate = 0;
  uint32_t requested_buffer_size = 0;
  uint32_t actual_buffer_size = 0;
  AudioLatencyBreakdown latency;
  std::string detail;
  uint32_t input_physical_sample_rate = 0;
  uint32_t output_physical_sample_rate = 0;
  uint32_t input_client_sample_rate = 0;
  uint32_t output_client_sample_rate = 0;
  uint16_t requested_output_channels = 0;
  uint16_t resolved_output_channels = 0;
  uint16_t input_virtual_format_channels = 0;
  uint16_t output_virtual_format_channels = 0;
  uint16_t input_client_format_channels = 0;
  uint16_t output_client_format_channels = 0;
  bool input_conversion_active = false;
  bool output_conversion_active = false;
  bool input_is_bluetooth = false;
  bool output_is_bluetooth = false;
  bool endpoints_related = false;
  bool output_mono_fallback = false;
  /// True while the route follows the system default output and the system
  /// default is now a different endpoint than the one the route opened. That
  /// alone does not lose the route: a backend that can keep rendering on the
  /// endpoint it opened does so until the host reinitializes. WASAPI reports
  /// it; other backends leave it false.
  bool output_default_changed = false;
  /// True while the backend is still stopping its native stream after stop() or after the route
  /// was lost. No host callback runs, but initialize() or start() on the same device waits for it,
  /// so a host that must not block defers those calls until this is false. CoreAudio reports it;
  /// other backends stop before they return and leave it false.
  bool native_teardown_pending = false;
};
/// Factory-visible backend I/O diagnostics. Runtime outcomes are safe to poll
/// from a control thread and never invoke the host's realtime callback.
struct AudioIoTelemetry {
  uint64_t input_render_failures = 0; ///< Cumulative failed capture renders
  AudioRouteRuntimeOutcome route_outcome = AudioRouteRuntimeOutcome::Healthy;
  uint64_t input_fifo_overruns = 0;
  uint64_t input_fifo_underruns = 0;
  uint64_t input_conversion_failures = 0;
  uint64_t output_conversion_failures = 0;
  /// Platform-native error code for the terminal route outcome. Zero means no
  /// backend error code is available. Signed storage preserves macOS OSStatus.
  int32_t route_backend_error = 0;
  /// Cumulative device processor-overload notifications for this driver
  /// instance (CoreAudio: kAudioDeviceProcessorOverload). Not reset by
  /// initialize(); hosts keep a baseline per driver instance and use deltas.
  /// Zero when the backend cannot report overloads.
  uint64_t output_overloads = 0;
  /// Cumulative render-timeline discontinuities this driver instance observed
  /// in the device's own timeline (CoreAudio: a valid device sample position
  /// that differs from the position following the previous block; WASAPI: a
  /// render wake-up that found the device buffer empty after the first block,
  /// meaning the device played every queued frame; a full buffer never counts;
  /// ASIO: a `kAsioResyncRequest` message from the driver).
  /// The first block after start() never counts. Not reset by initialize().
  uint64_t output_discontinuities = 0;
};

/// How the operating system schedules a backend's render thread.
enum class AudioRenderThreadScheduling : uint8_t {
  Unknown = 0,
  Realtime = 1, ///< The backend obtained its elevated audio scheduling
  Normal = 2,   ///< It asked and was refused: the thread runs at default priority
};

/// One wake of a backend's render thread. Times are in the backend's monotonic host clock,
/// the domain of AudioProcessBlock::host_time_nanoseconds. This is device service timing:
/// it is never part of the host processing load a performance monitor reports.
struct AudioDeviceWakeRecord {
  uint64_t sequence = 0;     ///< 1-based since start(); a gap means dropped records
  uint64_t wake_time_ns = 0; ///< 0 when the backend could not read its clock
  uint64_t lateness_ns = 0;  ///< Time past the previous wake plus one device period; 0 on time
  uint64_t wake_to_release_ns =
      0;                      ///< Wake to handing the frames to the device; 0 when none written
  uint32_t queued_frames = 0; ///< Frames still queued in the device buffer at the wake
  uint32_t written_frames = 0;
  bool late = false;          ///< lateness_ns is at least half a device period
  bool discontinuity = false; ///< This wake was counted in output_discontinuities
};

/// Whether the device is consuming the stream.
enum class AudioStreamProgress : uint8_t {
  Unknown = 0,      ///< Nothing to judge by yet
  Advancing = 1,    ///< The device clock moved within the grace time
  NotAdvancing = 2, ///< The render thread is woken, but the device clock has stood still
};

/// Coherent state of a backend's output stream, for polling from a control thread.
///
/// `progress` follows the device clock, or `rendered_frames` while the backend has no clock
/// reading. It turns NotAdvancing when that has not moved for `progress_grace_ns` and back to
/// Advancing with the next movement. It is judged once per wake, so it also stands still when
/// the wakes themselves stop: compare `wake_count` between polls. It is a report only. The
/// driver keeps running and reopens nothing, and the route outcome and state do not change.
struct AudioDeviceStreamState {
  bool supported = false; ///< False: the backend does not report this
  AudioRenderThreadScheduling scheduling = AudioRenderThreadScheduling::Unknown;
  uint64_t wake_count = 0; ///< Since start()
  uint64_t late_wake_count = 0;
  uint64_t rendered_frames = 0; ///< Frames handed to the device since start()
  uint64_t dropped_wake_records = 0;
  uint64_t observed_time_ns = 0; ///< Wake time of the wake that published this state
  uint32_t device_period_frames = 0;
  AudioStreamProgress progress = AudioStreamProgress::Unknown;
  bool device_clock_valid = false;
  uint64_t device_clock_frames = 0;  ///< Device clock position in stream frames
  uint64_t device_clock_time_ns = 0; ///< Host time of that position
  uint64_t not_advancing_count = 0;  ///< Times the stream entered NotAdvancing since start()
  uint64_t progress_grace_ns = 0;    ///< Grace time in force
};

/// Audio backend family.
enum class AudioBackend : uint8_t {
  Unknown,
  Dummy,
  CoreAudio,
  WASAPI,
  ASIO,
  ALSA,
  JACK,
  PipeWire,
  RemoteIO
};

/// Platform family for an audio backend.
enum class AudioPlatform : uint8_t { Unknown, macOS, Windows, Linux, iOS };

/// Runtime capabilities for an audio driver/backend.
///
/// Hosts should prefer this over backend-name string parsing when deciding
/// whether low-latency, multichannel, exclusive/shared, or hot-swap workflows
/// are available on the active platform.
struct AudioDriverCapabilities {
  AudioBackend backend = AudioBackend::Unknown;
  AudioPlatform platform = AudioPlatform::Unknown;
  uint32_t min_output_channels = 0;
  uint32_t max_output_channels = 0;
  uint32_t min_input_channels = 0;
  uint32_t max_input_channels = 0;
  std::vector<uint32_t> native_sample_rates;
  std::vector<uint32_t> native_buffer_sizes;
  std::vector<std::string> input_channel_ids;
  std::vector<std::string> output_channel_ids;
  bool supports_exclusive_mode = false;
  bool supports_shared_mode = true;
  bool supports_device_hot_swap = false;
  bool supports_input = false;
  bool supports_multichannel_output = false;
  bool reports_hardware_latency = false;
};

/// One realtime audio callback block.
///
/// Channel buffers are planar. Input and output channel counts are independent:
/// hosts must not infer one from the other. device_sample_position identifies
/// the first frame in the block on the backend timeline. A value of zero means
/// the backend cannot provide a position. host_time_nanoseconds is a monotonic
/// host-clock timestamp for that frame; zero likewise means unavailable.
/// A discontinuity marks a device reset, gap, or non-contiguous stream position.
/// A backend whose first block is at device sample position zero reports the
/// device sample position unavailable for that one block, and that same block
/// carries discontinuity=true. Host time availability is independent.
struct AudioProcessBlock {
  const float* const* input_buffers = nullptr;
  float* const* output_buffers = nullptr;
  uint16_t num_input_channels = 0;
  uint16_t num_output_channels = 0;
  uint32_t num_frames = 0;
  uint64_t device_sample_position = 0;
  uint64_t host_time_nanoseconds = 0;
  bool discontinuity = false;
};

/// Audio driver callback interface.
/// Called on the audio thread - must be lock-free.
class IAudioCallback {
public:
  virtual ~IAudioCallback() = default;

  /// Process one planar audio block on the backend realtime thread.
  ///
  /// The block and its pointed-to buffers remain valid only for this call.
  /// Implementations must not allocate, lock, block, perform I/O, or retain any
  /// pointer from the block.
  virtual void processAudio(const AudioProcessBlock& block) noexcept = 0;

  /// Realtime-safe active-voice diagnostic supplied by the host callback.
  virtual uint32_t activeClipCount() const noexcept {
    return 0;
  }
};

/// Audio driver interface.
/// Abstracts platform-specific audio I/O (CoreAudio, WASAPI, ASIO, dummy).
class IAudioDriver {
public:
  virtual ~IAudioDriver() = default;

  virtual SessionGraphError initialize(const AudioDriverConfig& config) = 0;

  /// Start audio processing. Callback must not be nullptr.
  virtual SessionGraphError start(IAudioCallback* callback) = 0;

  /// Stop audio processing.
  virtual SessionGraphError stop() = 0;

  /// Check whether the driver is running.
  virtual bool isRunning() const = 0;

  /// Get current configuration. The reference is to driver-owned state that
  /// initialize() replaces; call it from the control thread that owns
  /// initialize() and stop(), not concurrently with them.
  virtual const AudioDriverConfig& getConfig() const = 0;

  /// Get human-readable driver name.
  virtual std::string getDriverName() const = 0;

  /// Get total measured latency in samples, or zero when unavailable.
  virtual uint32_t getLatencySamples() const = 0;

  /// Get cumulative backend diagnostics. Control-thread only.
  virtual AudioIoTelemetry getTelemetry() const noexcept {
    return {};
  }

  /// Get backend capabilities.
  ///
  /// The default is conservative so custom drivers can adopt richer route
  /// reporting incrementally.
  virtual AudioDriverCapabilities getCapabilities() const {
    AudioDriverCapabilities caps;
    caps.min_output_channels = getConfig().num_outputs;
    caps.max_output_channels = getConfig().num_outputs;
    caps.min_input_channels = getConfig().num_inputs;
    caps.max_input_channels = getConfig().num_inputs;
    caps.native_sample_rates.push_back(getConfig().sample_rate);
    caps.native_buffer_sizes.push_back(getConfig().buffer_size);
    caps.supports_input = getConfig().num_inputs > 0;
    caps.supports_multichannel_output = getConfig().num_outputs > 2;
    caps.reports_hardware_latency = getLatencySamples() > 0;
    return caps;
  }

  /// Set optional realtime performance monitor.
  virtual void setPerformanceMonitor(IPerformanceMonitor* monitor) {
    (void)monitor;
  }

  /// Get the negotiated physical route. Control-thread only.
  ///
  /// Appended to preserve existing IAudioDriver virtual-table slots.
  virtual ActiveAudioRoute getActiveRoute() const {
    return {};
  }

  /// Initialize a strict playback-only output route with a physical map.
  /// Appended after the existing route contract to preserve all established
  /// virtual-table slots. Drivers without this capability return NotSupported.
  virtual SessionGraphError initializeAudioOutput(const AudioOutputRouteRequest& request) {
    (void)request;
    return SessionGraphError::NotSupported;
  }

  /// Get selected/active route state on the control thread.
  ///
  /// A terminal state describes the last observed route failure. Hosts must
  /// explicitly reinitialize rather than assuming automatic endpoint fallback.
  virtual AudioIoRouteState getAudioIoRouteState() const {
    return {};
  }

  virtual AudioRouteCompatibility probeRoute(const AudioDriverConfig& config) const {
    (void)config;
    return {};
  }

  /// Get the state of the output stream as of its latest device wake. Control thread; takes no
  /// lock the audio thread could wait for. start() resets it, and it keeps its last values
  /// after stop(). The default reports `supported == false`.
  ///
  /// Adding this virtual requires a C++ rebuild; an old prebuilt subclass must not receive
  /// this call.
  virtual AudioDeviceStreamState getDeviceStreamState() const noexcept {
    return {};
  }

  /// Drain wake records, oldest first. One consumer, not the audio thread.
  ///
  /// Copies at most `capacity` records to `records` and returns the count. Records that find
  /// the backend's queue full are dropped and counted in
  /// AudioDeviceStreamState::dropped_wake_records. start() discards unread records, so do not
  /// call this concurrently with it. The default returns zero.
  ///
  /// Adding this virtual requires a C++ rebuild; an old prebuilt subclass must not receive
  /// this call.
  virtual size_t readDeviceWakeRecords(AudioDeviceWakeRecord* records, size_t capacity) noexcept {
    (void)records;
    (void)capacity;
    return 0;
  }
};
/// Factory function for dummy audio driver (for testing).
ORPHEUS_API std::unique_ptr<IAudioDriver> createDummyAudioDriver();

/// Factory function for CoreAudio driver (macOS only).
#ifdef __APPLE__
ORPHEUS_API std::unique_ptr<IAudioDriver> createCoreAudioDriver();
#endif

#ifdef _WIN32
/// Factory function for shared-mode WASAPI driver.
ORPHEUS_API std::unique_ptr<IAudioDriver> createWASAPIAudioDriver();

/// Factory function for the ASIO output driver.
///
/// Defined only in builds configured with `TREEFALL_ENABLE_ASIO` and a
/// separately supplied Steinberg ASIO SDK (`TREEFALL_ASIO_SDK_PATH`); the
/// installed package never contains it, so calling it from a package consumer
/// does not link. Device ids are `asio:<driver CLSID>`. Output only; the driver
/// is source-only and has no real-device acceptance evidence.
ORPHEUS_API std::unique_ptr<IAudioDriver> createASIOAudioDriver();
#endif

} // namespace orpheus
