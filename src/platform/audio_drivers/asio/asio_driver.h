// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <objbase.h>

// The vendor headers are optional build inputs and are not warning-clean.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push, 0)
#endif
#include <iasiodrv.h>
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <orpheus/audio_driver.h>

#include "../../../core/common/realtime_borrowed_target.h"
#include "asio_apartment.h"
#include "asio_catalog.h"

namespace orpheus {

namespace detail {

/// The part of the host environment the ASIO backend touches: the list of
/// installed drivers and the creation of one. Tests substitute a fake.
class IASIOHostBackend {
public:
  virtual ~IASIOHostBackend() = default;

  /// Lists the installed drivers. Cheap; called on every enumeration.
  virtual std::vector<ASIODriverEntry> installedDrivers() = 0;

  /// Creates the driver object of `entry`. Runs on an apartment thread. On
  /// success returns a non-negative `HRESULT` and an owned reference in
  /// `driver`; the caller releases it on the same thread.
  virtual HRESULT createDriver(const ASIODriverEntry& entry, IASIO*& driver) = 0;

  /// The window handle handed to `IASIO::init`.
  virtual void* systemHandle() noexcept = 0;
};

/// Registry scan plus `CoCreateInstance`.
std::shared_ptr<IASIOHostBackend> createSystemASIOBackend();

/// The backend the process catalogue and `createASIOAudioDriver` use.
std::shared_ptr<IASIOHostBackend> asioProcessBackend();

/// Replaces the process backend (null restores the system backend) and the
/// probe timeout default. For tests; no driver may be open.
void setASIOBackendForTesting(std::shared_ptr<IASIOHostBackend> backend);

/// Sets how long a probe of one driver may take before the query reports the
/// driver unavailable. For tests.
void setASIOProbeTimeoutForTesting(std::chrono::milliseconds timeout);

/// Reads the facts of a driver that is already created and initialised: output
/// channels and their sample types, supported rates and buffer limits. Returns
/// the failing `ASIOError` (0 on success).
int32_t probeLoadedASIODriver(IASIO& driver, ASIODriverFacts& facts);

/// Output sample formats the backend converts float audio to.
enum class ASIOOutputFormat : uint8_t {
  Int16,
  Int24,
  Int32,
  Float32,
  Float64,
  /// 32-bit words holding 16/18/20/24-bit samples, right aligned and sign
  /// extended (the `ASIOSTInt32LSB16/18/20/24` layouts).
  Int32Lsb16,
  Int32Lsb18,
  Int32Lsb20,
  Int32Lsb24,
};

/// Maps an `ASIOSampleType` to a supported output format; empty for every
/// other type (big-endian, DSD and the like).
std::optional<ASIOOutputFormat> asioOutputFormatFor(int32_t sample_type) noexcept;

/// Sample rates the catalogue probes with `canSampleRate`.
inline constexpr uint32_t kASIOProbeSampleRates[] = {44100, 48000, 88200, 96000, 176400, 192000};

} // namespace detail

/// ASIO output driver (Windows, optional; built only with ORPHEUS_ENABLE_ASIO).
///
/// Time reference of every block handed to `IAudioCallback::processAudio`:
///  - `device_sample_position`: the sample position the driver reports for the
///    buffer switch (`ASIOTime::timeInfo.samplePosition`) when it marks it
///    valid (`kSamplePositionValid`), otherwise the frames this driver has
///    delivered since `start()`; plus the chunk's first-frame offset inside the
///    driver buffer. ASIO resets the position at `ASIOStart`, so the first
///    block is at position 0, which the contract reports as unavailable (0).
///  - `host_time_nanoseconds`: `QueryPerformanceCounter` converted to
///    nanoseconds at the moment the driver callback entered, plus the chunk's
///    first-frame offset at the sample rate. It is the time the buffer
///    switch was observed, not the time the audio reaches the converter. The
///    driver's own `systemTime` is deliberately not used: it is a different
///    clock.
///  - `discontinuity`: set on the first block after `start()` and on the first
///    block after the driver reports `kAsioResyncRequest`.
///
/// Latency: `AudioIoRouteState::latency` carries one measured term,
/// `output_device_frames`, the driver's `getLatencies` output figure. The ASIO
/// specification defines it as the time between a buffer switch and the moment
/// the next play buffer starts to sound; it includes the driver buffer period
/// and the driver's own FIFOs and hardware safety offsets, none of which ASIO
/// reports separately. Every other output term is 0 (ASIO has no separate
/// stream, converter or audio-unit stage), so the driver buffer is not counted
/// twice. `getLatencySamples()` is the sum of the output terms.
///
/// Sample rate and buffer size: the rate is exact (`canSampleRate`, then
/// `setSampleRate`, then a read-back); a driver that refuses it fails the open
/// with `NotSupported` and the `SampleRateUnsupported` outcome, and nothing is
/// converted. The driver buffer is the size nearest the request inside the
/// driver's limits; when it is larger than the request, each driver buffer is
/// delivered as several blocks, none larger than the request. Float samples are
/// converted to the driver's integer layouts with clamping and rounding; the
/// float layouts pass through. Both halves of every output buffer are zero when
/// `start()` calls `ASIOStart`, so a restart never replays the previous period.
///
/// Driver messages: a reset request (`FormatChanged`), a buffer size change
/// (`BufferSizeChanged`) or a changed sample rate (`SampleRateChanged`) is a
/// terminal route outcome, as on the other backends. The driver thread only
/// publishes it (it never reinitialises or stops from inside the driver's
/// callback); from then on the backend never calls the host callback again,
/// writes nothing but silence into the driver buffers, reports `isRunning()`
/// false and `ReconfigurationRequired`, and refuses `start()`. The host calls
/// `stop()` (optional) and `initialize()` again. The buffer size change is
/// answered with 0 because this backend cannot adopt a new size in place, so
/// the driver falls back to a reset request. A resync request counts one output
/// discontinuity; a latency change is re-read on the next latency query.
///
/// One driver per process: the driver's C callbacks carry no context pointer,
/// so a single `ASIOAudioDriver` can be open at a time. A second object that
/// initialises while the first is open applies this rule: a holder that is not
/// running surrenders the slot (it releases its driver and reports the terminal
/// `OutputRouteUnavailable` outcome until initialised again); a holder that is
/// running is never torn down by another object, and the newcomer fails with
/// `NotReady`. `AudioDriverManager::setActiveDevice` stops the active ASIO
/// driver before it opens the next ASIO candidate, so switching ASIO device, or
/// changing rate or buffer size on the same driver, costs an audible gap. When
/// the candidate then fails, the manager initialises the previous route again
/// (open but stopped: the host starts it); when that fails too the previous
/// driver reports the failure truthfully.
///
/// Threading: every `IASIO` control call runs on one driver-owned STA thread
/// with a message pump; the public control methods marshal to it and block, and
/// are serialised by one mutex per object. Every driver-thread entry point
/// (`bufferSwitch`, `bufferSwitchTimeInfo`, `asioMessage`,
/// `sampleRateDidChange`) is counted in flight with a lock-free counter, and
/// teardown waits for that count to drain before it releases the driver,
/// clears the buffers the callbacks read and destroys the object. A callback
/// that arrives after teardown does nothing. A driver whose callback never
/// returns therefore blocks teardown.
class ASIOAudioDriver final : public IAudioDriver, private detail::IASIOOpenDriver {
public:
  ASIOAudioDriver();
  explicit ASIOAudioDriver(std::shared_ptr<detail::IASIOHostBackend> backend);
  ~ASIOAudioDriver() override;
  ASIOAudioDriver(const ASIOAudioDriver&) = delete;
  ASIOAudioDriver& operator=(const ASIOAudioDriver&) = delete;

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

private:
  struct OpenOutcome;
  struct OutputChannel {
    void* buffers[2] = {nullptr, nullptr};
    detail::ASIOOutputFormat format{};
    uint8_t bytes_per_sample = 0;
  };

  detail::ASIODriverFacts liveFacts() const override;
  detail::ASIOSurrender surrenderSlot() noexcept override;

  SessionGraphError openDriver(const AudioDriverConfig& requested,
                               const std::vector<uint16_t>& channel_map);
  void openOnApartment(const detail::ASIODriverEntry& entry, const AudioDriverConfig& requested,
                       const std::vector<uint16_t>& channel_map, OpenOutcome& outcome);
  void stopOnApartment() noexcept;
  void closeOnApartment() noexcept;
  /// Releases everything. Caller holds `control_mutex_` (or has just won the
  /// surrender); `release_slot` is false when the claimant takes the slot over.
  void teardownLocked(bool release_slot) noexcept;
  void teardown() noexcept;
  void refreshLatencies() const;
  void refreshLatenciesOnApartment() const;
  void setDetail(std::string text);
  std::string detailText() const;
  void zeroBuffers() noexcept;
  void publishOutcome(AudioRouteRuntimeOutcome outcome, int32_t backend_error) noexcept;
  void publishTerminalOutcome(AudioRouteRuntimeOutcome outcome) noexcept;
  void markTerminalFailure(int32_t backend_error) noexcept;
  void clearCallback() noexcept;

  // Driver callbacks (any driver thread). The C entry points forward to the
  // single open instance.
  static ASIOCallbacks* callbackTable() noexcept;
  static void onBufferSwitch(long index, ASIOBool direct_process);
  static void onSampleRateDidChange(ASIOSampleRate rate);
  static long onAsioMessage(long selector, long value, void* message, double* opt);
  static ASIOTime* onBufferSwitchTimeInfo(ASIOTime* time_info, long index, ASIOBool direct_process);
  void renderBuffer(long index, const ASIOTime* time_info) noexcept;
  void writeSilence(long index) noexcept;
  void limitSilence(long frames) noexcept;
  void sampleRateChanged(double rate) noexcept;
  long handleMessage(long selector, long value) noexcept;
  uint64_t hostTimeNanoseconds() const noexcept;

  std::shared_ptr<detail::IASIOHostBackend> backend_;
  std::unique_ptr<detail::ASIOApartment> apartment_;

  /// Serialises the control methods of this object against each other and
  /// against a claimant that wants the slot (which only ever try-locks it).
  mutable std::mutex control_mutex_;

  // Control-thread state (guarded by `control_mutex_`). IASIO members are
  // touched on the apartment thread only; the control thread is blocked while
  // a marshalled call runs.
  AudioDriverConfig config_{};
  uint32_t requested_sample_rate_{0};
  uint32_t requested_buffer_size_{0};
  uint16_t requested_output_channels_{0};
  std::string selected_device_id_;
  std::string active_device_id_;
  std::string detail_; // guarded by facts_mutex_: written by a claimant too
  IASIO* asio_{nullptr};
  bool slot_held_{false};
  bool buffers_created_{false};
  bool started_{false};
  bool post_output_ready_{false};
  uint32_t physical_output_channels_{0};
  std::vector<std::string> output_channel_ids_;

  mutable std::mutex facts_mutex_;
  detail::ASIODriverFacts facts_{};

  // Realtime state: sized on the control thread before the driver can call
  // back, and read-only on the driver thread afterwards.
  std::vector<ASIOBufferInfo> buffer_infos_;
  std::vector<OutputChannel> channels_;
  std::vector<float> planar_storage_;
  std::vector<float*> planar_pointers_;
  uint32_t driver_frames_{0};
  uint32_t chunk_frames_{0};
  /// Frames of each buffer the backend may still write once the route has a
  /// terminal outcome: the created size, lowered when the driver announces a
  /// smaller one.
  std::atomic<uint32_t> silence_frames_{0};
  uint32_t sample_rate_{0};
  uint64_t qpc_frequency_{1};
  uint64_t running_frames_{0};
  detail::RealtimeBorrowedTarget<IAudioCallback> callback_target_;

  std::atomic<bool> initialized_{false};
  std::atomic<bool> render_ready_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> pending_discontinuity_{false};
  std::atomic<AudioRouteRuntimeOutcome> route_outcome_{AudioRouteRuntimeOutcome::Healthy};
  std::atomic<int32_t> route_backend_error_{0};
  /// Cumulative for the driver instance; initialize() does not reset it.
  std::atomic<uint64_t> output_discontinuities_{0};
  mutable std::atomic<bool> latencies_dirty_{false};
  mutable std::atomic<bool> latency_complete_{false};
  mutable std::atomic<uint32_t> output_latency_frames_{0};
};

} // namespace orpheus

#endif
