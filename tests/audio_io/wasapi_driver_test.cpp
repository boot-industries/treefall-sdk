// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_driver.h"
#include "wasapi_format_negotiation.h"

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>
#include <orpheus/performance_monitor.h>

#include <gtest/gtest.h>
#include <ksmedia.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <xmmintrin.h>
#define ORPHEUS_TEST_HAS_MXCSR 1
#else
#define ORPHEUS_TEST_HAS_MXCSR 0
#endif

namespace orpheus {
namespace {

constexpr int32_t kDeviceInvalidatedCode = static_cast<int32_t>(AUDCLNT_E_DEVICE_INVALIDATED);
constexpr int32_t kGenericFailureCode = static_cast<int32_t>(E_FAIL);

/// The threads a runtime was called on. The test owns it, so it outlives a
/// runtime the driver destroys.
struct RuntimeThreadLog {
  std::mutex mutex;
  std::thread::id initialize;
  std::thread::id last_cleanup;
  std::thread::id destroyed;
  std::thread::id render;
  /// Every call that acquires, uses or releases the stream's services outside
  /// the render loop: initialize, prefill, start, stop, reset, cleanup and
  /// destruction.
  std::vector<std::thread::id> service_calls;
};

class FakeRenderRuntime final : public detail::IWASAPIRenderRuntime {
public:
  ~FakeRenderRuntime() override {
    logServiceCall(&RuntimeThreadLog::destroyed);
  }

  SessionGraphError initialize(const AudioDriverConfig& requested,
                               detail::WASAPIResolvedFormat& resolved) override {
    logServiceCall(&RuntimeThreadLog::initialize);
    ++initialize_calls;
    initialized = true; // Model partially acquired resources even on initialization failure.
    if (initialize_result != SessionGraphError::OK) {
      return initialize_result;
    }
    resolved.sample_rate = requested.sample_rate;
    resolved.buffer_size = static_cast<uint16_t>(
        std::min<uint32_t>(buffer_frames, std::numeric_limits<uint16_t>::max()));
    resolved.stream_channels = device_channels;
    resolved.float32 = output_float32;
    last_requested = requested;
    const uint32_t mix_rate = mix_sample_rate != 0 ? mix_sample_rate : requested.sample_rate;
    detail::WASAPIFormatOffer offer;
    offer.support = mix_rate == requested.sample_rate ? detail::WASAPIFormatSupport::Exact
                                                      : detail::WASAPIFormatSupport::Closest;
    offer.mix_rate = mix_rate;
    offer.requested_rate = requested.sample_rate;
    offer.requested_channels = device_channels;
    offer.closest_rate = mix_rate;
    offer.closest_channels = device_channels;
    const detail::WASAPIFormatChoice choice = detail::chooseWASAPIFormat(offer);
    resolved.device_sample_rate = mix_rate;
    resolved.stream_flags = choice.stream_flags;
    resolved.endpoint_id = endpoint_id;
    resolved.stream_latency_frames = stream_latency_frames;
    resolved.engine_period_frames = engine_period_frames;
    resolved.low_latency = low_latency;
    auto& shape = resolved.format_shape;
    shape.sample_rate = requested.sample_rate;
    shape.channels = device_channels;
    shape.bits_per_sample = output_float32 ? 32 : 16;
    shape.block_align = static_cast<uint16_t>(shape.channels * (shape.bits_per_sample / 8));
    shape.average_bytes_per_second = shape.sample_rate * shape.block_align;
    shape.extensible = extensible;
    shape.valid_bits_per_sample = extensible ? shape.bits_per_sample : 0;
    shape.channel_mask = channel_mask;
    shape.encoding =
        output_float32 ? detail::WASAPISampleType::Float32 : detail::WASAPISampleType::Pcm16;
    if (mutate_resolved) {
      mutate_resolved(resolved);
    }
    device_bytes = static_cast<size_t>(device_channels) * buffer_frames *
                   (output_float32 ? sizeof(float) : sizeof(int16_t));
    // A dirty buffer models an endpoint buffer that still holds old samples,
    // so a lane the driver must silence is visibly not silent beforehand.
    device_buffer.assign(device_bytes + 16, dirty_device_buffer ? std::byte{0x7f} : std::byte{0});
    std::fill(device_buffer.begin() + device_bytes, device_buffer.end(), std::byte{0x5a});
    {
      std::lock_guard<std::mutex> lock(wait_mutex);
      worker_finished = false;
      wait_blocked = false;
    }
    return SessionGraphError::OK;
  }

  detail::WASAPIRenderStatus prefillSilence(uint32_t target_frames,
                                            uint32_t& frames) noexcept override {
    logServiceCall();
    ++prefill_calls;
    calls.emplace_back("prefill");
    prefill_target.store(target_frames);
    // Mirror the runtime: the stopped stream is empty, so the target is what
    // gets queued, limited by the buffer.
    frames = prefill_status == detail::WASAPIRenderStatus::Ready
                 ? std::min(target_frames, buffer_frames)
                 : 0;
    return prefill_status;
  }

  detail::WASAPIRenderStatus start() noexcept override {
    logServiceCall();
    ++start_calls;
    calls.emplace_back("start");
    started = start_status == detail::WASAPIRenderStatus::Ready;
    if (started) {
      std::lock_guard<std::mutex> lock(wait_mutex);
      stop_signaled.store(false, std::memory_order_release);
      wait_blocked = false;
      worker_finished = false;
    }
    return start_status;
  }

  void signalStop() noexcept override {
    {
      std::lock_guard<std::mutex> lock(wait_mutex);
      stop_signaled.store(true, std::memory_order_release);
    }
    wait_cv.notify_all();
  }

  detail::WASAPIRenderStatus wait() noexcept override {
    ++wait_calls;
    if (enter_calls.load(std::memory_order_acquire) == 0) {
      waited_before_enter.store(true, std::memory_order_release);
    }
    std::unique_lock<std::mutex> lock(wait_mutex);
    if (stop_signaled.load(std::memory_order_acquire)) {
      return stop_wake_status;
    }
    const size_t index = wait_index.fetch_add(1, std::memory_order_relaxed);
    if (index < wait_statuses.size()) {
      return wait_statuses[index];
    }
    wait_blocked = true;
    wait_cv.notify_all();
    wait_cv.wait(lock, [this, index] {
      return stop_signaled.load(std::memory_order_acquire) || index < wait_statuses.size();
    });
    return stop_signaled.load(std::memory_order_acquire) ? stop_wake_status : wait_statuses[index];
  }

  detail::WASAPIRenderStatus getPadding(uint32_t& padding) noexcept override {
    const uint32_t call = padding_calls.fetch_add(1);
    padding = call < padding_sequence.size() ? padding_sequence[call] : configured_padding;
    if (inject_malformed_padding || padding_status != detail::WASAPIRenderStatus::Ready) {
      return padding_status;
    }
    // Mirror the runtime mapping: a full or overfull buffer has no frames to
    // render, so the driver skips the acquire instead of failing.
    return padding >= buffer_frames ? detail::WASAPIRenderStatus::NoFrames
                                    : detail::WASAPIRenderStatus::Ready;
  }

  detail::WASAPIRenderStatus acquire(uint32_t frames, BYTE*& output) noexcept override {
    ++acquire_calls;
    acquired_frames.store(frames);
    output = null_buffer ? nullptr : reinterpret_cast<BYTE*>(device_buffer.data());
    if (acquire_status == detail::WASAPIRenderStatus::Ready && output != nullptr) {
      buffer_owned.store(true);
    }
    return acquire_status;
  }

  detail::WASAPIRenderStatus release(uint32_t frames) noexcept override {
    ++release_calls;
    released_frames.store(frames);
    if (release_status == detail::WASAPIRenderStatus::Ready) {
      buffer_owned.store(false);
    }
    return release_status;
  }

  detail::WASAPIRenderStatus stop() noexcept override {
    logServiceCall();
    ++stop_calls;
    calls.emplace_back("stop");
    started = false;
    return stop_status;
  }

  detail::WASAPIRenderStatus reset() noexcept override {
    logServiceCall();
    ++reset_calls;
    calls.emplace_back("reset");
    return reset_status;
  }

  void cleanup() noexcept override {
    logServiceCall(&RuntimeThreadLog::last_cleanup);
    ++cleanup_calls;
    initialized = false;
    started = false;
    buffer_owned.store(false);
    stop_signaled.store(false, std::memory_order_release);
    wait_index.store(0, std::memory_order_relaxed);
    wait_calls.store(0, std::memory_order_relaxed);
    device_buffer.clear();
  }

  uint32_t bufferFrames() const noexcept override {
    return buffer_frames;
  }
  bool float32() const noexcept override {
    return output_float32;
  }
  uint64_t monotonicNanoseconds() noexcept override {
    const size_t read = monotonic_reads.fetch_add(1, std::memory_order_relaxed);
    const uint64_t step = read < monotonic_steps.size()
                              ? monotonic_steps[read]
                              : monotonic_step_ns.load(std::memory_order_acquire);
    return monotonic_ns.fetch_add(step, std::memory_order_acq_rel) + step;
  }
  bool clockPosition(uint64_t& played_frames, uint64_t& host_time_ns) noexcept override {
    const size_t read = clock_reads.fetch_add(1, std::memory_order_relaxed);
    if (read < clock_sequence.size()) {
      played_frames = clock_sequence[read].first;
      host_time_ns = clock_sequence[read].second;
    } else {
      played_frames = clock_played_frames;
      host_time_ns = clock_time_ns;
    }
    return clock_valid;
  }
  bool defaultEndpointMoved() const noexcept override {
    return default_moved.load(std::memory_order_acquire);
  }
  int32_t lastError() const noexcept override {
    return last_error.load(std::memory_order_acquire);
  }
  bool enterRenderThread() noexcept override {
    if (thread_log != nullptr) {
      std::lock_guard<std::mutex> lock(thread_log->mutex);
      thread_log->render = std::this_thread::get_id();
    }
    enter_thread = std::this_thread::get_id();
    enter_calls.fetch_add(1, std::memory_order_acq_rel);
    return enter_render_thread_result;
  }
  void leaveRenderThread() noexcept override {
    leave_thread = std::this_thread::get_id();
    leave_calls.fetch_add(1, std::memory_order_acq_rel);
  }

  float floatSample(size_t index) const {
    float sample = 0.0f;
    std::memcpy(&sample, device_buffer.data() + index * sizeof(sample), sizeof(sample));
    return sample;
  }

  bool bufferCanaryIntact() const {
    return device_buffer.size() == device_bytes + 16 &&
           std::all_of(device_buffer.begin() + device_bytes, device_buffer.end(),
                       [](std::byte value) { return value == std::byte{0x5a}; });
  }

  void resetWaits(std::vector<detail::WASAPIRenderStatus> statuses) {
    wait_statuses = std::move(statuses);
    wait_index.store(0, std::memory_order_relaxed);
    stop_signaled.store(false, std::memory_order_release);
  }

  /// Hands a parked worker more wakes; waitForBlockedWait() returns once it has
  /// used them up.
  void addWakes(size_t count, detail::WASAPIRenderStatus status) {
    std::lock_guard<std::mutex> lock(wait_mutex);
    wait_statuses.insert(wait_statuses.end(), count, status);
    wait_blocked = false;
    wait_cv.notify_all();
  }

  detail::WASAPIWorkerLauncher workerLauncher() {
    return [this](std::function<void()> worker) {
      return std::thread([this, worker = std::move(worker)] {
        worker();
        {
          std::lock_guard<std::mutex> lock(wait_mutex);
          worker_finished = true;
        }
        wait_cv.notify_all();
      });
    };
  }

  bool waitForWorkerFinished() {
    std::unique_lock<std::mutex> lock(wait_mutex);
    return wait_cv.wait_for(lock, std::chrono::seconds(5), [this] { return worker_finished; });
  }

  bool waitForBlockedWait() {
    std::unique_lock<std::mutex> lock(wait_mutex);
    return wait_cv.wait_for(lock, std::chrono::seconds(5), [this] { return wait_blocked; });
  }

  void logServiceCall(std::thread::id RuntimeThreadLog::*slot = nullptr) noexcept {
    if (thread_log == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(thread_log->mutex);
    const std::thread::id caller = std::this_thread::get_id();
    if (slot != nullptr) {
      thread_log->*slot = caller;
    }
    thread_log->service_calls.push_back(caller);
  }

  RuntimeThreadLog* thread_log{nullptr};

  uint32_t buffer_frames{4};
  /// Channel count of the endpoint's stream format.
  uint16_t device_channels{2};
  uint32_t configured_padding{0};
  /// Padding per getPadding() call, in order; configured_padding once used up.
  std::vector<uint32_t> padding_sequence;
  /// Test-only seam: report a padding value the runtime never produces, so the
  /// driver's defensive handling of a malformed padding stays covered.
  bool inject_malformed_padding{false};
  bool output_float32{true};
  bool extensible{false};
  uint32_t channel_mask{0};
  bool null_buffer{false};
  bool dirty_device_buffer{false};
  /// Engine period and stream kind the fake endpoint resolves to.
  uint32_t engine_period_frames{0};
  bool low_latency{false};
  std::atomic<uint32_t> prefill_target{0};
  std::optional<uint32_t> stream_latency_frames;
  bool clock_valid{false};
  uint64_t clock_played_frames{0};
  uint64_t clock_time_ns{0};
  /// Played frames and host time per clockPosition() call, in order; the fixed
  /// reading above once used up.
  std::vector<std::pair<uint64_t, uint64_t>> clock_sequence;
  std::atomic<size_t> clock_reads{0};
  bool enter_render_thread_result{true};
  std::function<void(detail::WASAPIResolvedFormat&)> mutate_resolved;
  SessionGraphError initialize_result{SessionGraphError::OK};
  detail::WASAPIRenderStatus prefill_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus start_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus padding_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus acquire_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus release_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus stop_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus reset_status{detail::WASAPIRenderStatus::Ready};
  detail::WASAPIRenderStatus stop_wake_status{detail::WASAPIRenderStatus::Ready};
  std::vector<detail::WASAPIRenderStatus> wait_statuses;
  std::vector<std::byte> device_buffer;
  size_t device_bytes{0};
  /// Control-thread calls in order: prefill, start, stop, reset.
  std::vector<std::string> calls;
  std::atomic<size_t> wait_index{0};
  std::atomic<size_t> wait_calls{0};
  std::atomic<uint32_t> initialize_calls{0};
  std::atomic<uint32_t> prefill_calls{0};
  std::atomic<uint32_t> start_calls{0};
  std::atomic<uint32_t> padding_calls{0};
  std::atomic<uint32_t> acquire_calls{0};
  std::atomic<uint32_t> release_calls{0};
  std::atomic<uint32_t> acquired_frames{0};
  std::atomic<uint32_t> released_frames{0};
  std::atomic<uint32_t> stop_calls{0};
  std::atomic<uint32_t> reset_calls{0};
  std::atomic<uint32_t> cleanup_calls{0};
  std::atomic<uint32_t> enter_calls{0};
  std::atomic<uint32_t> leave_calls{0};
  std::atomic<bool> waited_before_enter{false};
  std::atomic<bool> default_moved{false};
  std::atomic<int32_t> last_error{0};
  /// Monotonic time handed to the driver: each reading is one step later. The
  /// default step makes every wake late, so an empty queue is a starved one.
  std::atomic<uint64_t> monotonic_ns{0};
  std::atomic<uint64_t> monotonic_step_ns{1'000'000'000ULL};
  /// Step of each reading, in order; monotonic_step_ns once used up.
  std::vector<uint64_t> monotonic_steps;
  std::atomic<size_t> monotonic_reads{0};
  std::thread::id enter_thread;
  std::thread::id leave_thread;
  std::atomic<bool> stop_signaled{false};
  std::atomic<bool> buffer_owned{false};
  bool initialized{false};
  bool started{false};
  std::mutex wait_mutex;
  std::condition_variable wait_cv;
  bool worker_finished{false};
  bool wait_blocked{false};
  /// Mix rate the fake endpoint reports; zero follows the requested rate.
  uint32_t mix_sample_rate{0};
  std::string endpoint_id{"wasapi:fake-default"};
  AudioDriverConfig last_requested;
};

struct BlockRecord {
  uint32_t frames{0};
  uint64_t position{0};
  uint64_t host_time{0};
  bool discontinuity{false};
};

class CaptureCallback final : public IAudioCallback {
public:
  void processAudio(const AudioProcessBlock& block) noexcept override {
    const uint32_t index = callback_count.load(std::memory_order_relaxed);
    if (index < blocks.size()) {
      blocks[index] = {block.num_frames, block.device_sample_position, block.host_time_nanoseconds,
                       block.discontinuity};
    }
    frames.store(block.num_frames, std::memory_order_release);
    output_channels.store(block.num_output_channels, std::memory_order_release);
    device_position.store(block.device_sample_position, std::memory_order_release);
    host_time.store(block.host_time_nanoseconds, std::memory_order_release);
    discontinuity.store(block.discontinuity, std::memory_order_release);
    const uint64_t first_frame = total_frames.load(std::memory_order_relaxed);
    if (emit_samples) {
      for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
        for (uint16_t channel = 0; channel < block.num_output_channels; ++channel) {
          block.output_buffers[channel][frame] =
              source[(frame * block.num_output_channels + channel) % source.size()];
        }
      }
    }
    if (emit_ramp) {
      // One value per frame and channel, continuous across blocks.
      for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
        for (uint16_t channel = 0; channel < block.num_output_channels; ++channel) {
          block.output_buffers[channel][frame] =
              static_cast<float>(first_frame + frame) + 0.25f * static_cast<float>(channel);
        }
      }
    }
    total_frames.store(first_frame + block.num_frames, std::memory_order_release);
    callback_count.store(index + 1, std::memory_order_release);
  }

  static constexpr std::array<float, 8> source{-1.5f, 1.5f, -0.5f,    0.5f,
                                               -1.0f, 1.0f, -0.0001f, 0.0001f};
  bool emit_samples{false};
  bool emit_ramp{false};
  /// The first blocks in order; read them once the worker is parked or joined.
  std::array<BlockRecord, 32> blocks{};
  std::atomic<uint32_t> callback_count{0};
  std::atomic<uint64_t> total_frames{0};
  std::atomic<uint32_t> frames{0};
  std::atomic<uint32_t> output_channels{0};
  std::atomic<uint64_t> device_position{1};
  std::atomic<uint64_t> host_time{1};
  std::atomic<bool> discontinuity{false};
};

AudioDriverConfig validConfig() {
  AudioDriverConfig config;
  config.sample_rate = 48000;
  config.buffer_size = 4;
  config.num_inputs = 0;
  config.num_outputs = 2;
  return config;
}

void waitUntilStopped(const IAudioDriver& driver, FakeRenderRuntime& runtime) {
  ASSERT_TRUE(runtime.waitForWorkerFinished());
  ASSERT_FALSE(driver.isRunning());
}

WAVEFORMATEXTENSIBLE nativeFormat(bool extensible, bool float32, uint16_t channels = 2,
                                  uint32_t mask = 0) {
  WAVEFORMATEXTENSIBLE descriptor{};
  auto& base = descriptor.Format;
  base.wFormatTag =
      extensible ? WAVE_FORMAT_EXTENSIBLE : (float32 ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM);
  base.nChannels = channels;
  base.nSamplesPerSec = 48000;
  base.wBitsPerSample = float32 ? 32 : 16;
  base.nBlockAlign = static_cast<WORD>(channels * (base.wBitsPerSample / 8));
  base.nAvgBytesPerSec = base.nSamplesPerSec * base.nBlockAlign;
  base.cbSize =
      extensible ? static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) : 0;
  descriptor.Samples.wValidBitsPerSample = base.wBitsPerSample;
  descriptor.dwChannelMask = mask;
  descriptor.SubFormat = float32 ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
  return descriptor;
}

size_t descriptorExtent(const WAVEFORMATEXTENSIBLE& descriptor) {
  return sizeof(WAVEFORMATEX) + descriptor.Format.cbSize;
}

TEST(WASAPIDriverTest, FactoryReportsTruthfulSharedModeCapabilities) {
  auto driver = createWASAPIAudioDriver();
  ASSERT_NE(driver, nullptr);
  EXPECT_EQ(driver->getDriverName(), "WASAPI");
  const auto capabilities = driver->getCapabilities();
  EXPECT_EQ(capabilities.backend, AudioBackend::WASAPI);
  EXPECT_EQ(capabilities.platform, AudioPlatform::Windows);
  EXPECT_TRUE(capabilities.supports_shared_mode);
  EXPECT_FALSE(capabilities.supports_exclusive_mode);
  EXPECT_FALSE(capabilities.supports_input);
}

TEST(WASAPIDriverTest, RejectsUnsupportedInputBeforeRuntimeMutation) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  WASAPIAudioDriver driver(std::move(fake));
  auto config = validConfig();
  config.num_inputs = 1;
  EXPECT_EQ(driver.initialize(config), SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->initialize_calls.load(), 0u);

  config = validConfig();
  config.input_device_id = "wasapi:input";
  EXPECT_EQ(driver.initialize(config), SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->initialize_calls.load(), 0u);
}

TEST(WASAPIDriverTest, RejectsUnsupportedExplicitOutputEndpointsWithoutFallback) {
  auto driver = createWASAPIAudioDriver();
  ASSERT_NE(driver, nullptr);

  auto config = validConfig();
  config.output_device_id = "unsupported:explicit-endpoint";
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);

  config.output_device_id = "wasapi:";
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
}

TEST(WASAPIDriverTest, RejectsARouteWiderThanTheEndpointBeforeDriverCommit) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->device_channels = 1;
  WASAPIAudioDriver driver(std::move(fake));

  EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->initialize_calls.load(), 1u);
  EXPECT_FALSE(runtime->initialized);
  EXPECT_FALSE(driver.isRunning());
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
}

TEST(WASAPIDriverTest, BlocksCarryTheStreamPositionAndTheDeviceClockHostTime) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  // The endpoint has played one frame at host time one second. Four frames of
  // silence are queued before the first block, so the first block starts at
  // stream frame 4 and the second, two frames long, at frame 8.
  runtime->clock_valid = true;
  runtime->clock_played_frames = 1;
  runtime->clock_time_ns = 1'000'000'000ULL;
  runtime->padding_sequence = {0, 2};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  ASSERT_EQ(callback.callback_count.load(), 2u);
  EXPECT_EQ(callback.output_channels.load(), 2u);
  EXPECT_EQ(callback.blocks[0].frames, 4u);
  EXPECT_EQ(callback.blocks[0].position, 4u);
  // Three frames ahead of the clock reading at 48 kHz is 62.5 microseconds.
  EXPECT_EQ(callback.blocks[0].host_time, 1'000'062'500ULL);
  EXPECT_TRUE(callback.blocks[0].discontinuity);
  EXPECT_EQ(callback.blocks[1].frames, 2u);
  EXPECT_EQ(callback.blocks[1].position, 8u);
  EXPECT_EQ(callback.blocks[1].host_time, 1'000'145'833ULL);
  EXPECT_FALSE(callback.blocks[1].discontinuity);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, WithoutAClockReadingBlocksKeepTheirPositionAndCarryNoHostTime) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::NoFrames});
  WASAPIAudioDriver driver(std::move(fake));
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  ASSERT_EQ(callback.callback_count.load(), 1u);
  EXPECT_EQ(callback.frames.load(), 4u);
  EXPECT_EQ(callback.device_position.load(), 4u);
  EXPECT_EQ(callback.host_time.load(), 0u);
  EXPECT_TRUE(callback.discontinuity.load());
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, AWakeWithoutTheDeviceEventRefillsTheStreamAndKeepsRunning) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  // Two timeouts, an event, two more timeouts: never three in a row.
  runtime->resetWaits({detail::WASAPIRenderStatus::Timeout, detail::WASAPIRenderStatus::Timeout,
                       detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Timeout,
                       detail::WASAPIRenderStatus::Timeout});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(callback.callback_count.load(), 5u);
  EXPECT_TRUE(driver.isRunning());
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Running);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, ThreeWakesInARowWithoutTheDeviceEventAreATerminalFailure) {
  ASSERT_EQ(detail::kWASAPIMaxConsecutiveWaitTimeouts, 3u);
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Timeout, detail::WASAPIRenderStatus::Timeout,
                       detail::WASAPIRenderStatus::Timeout});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  runtime->last_error.store(kGenericFailureCode);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  waitUntilStopped(driver, *runtime);
  // The first two late wakes still refilled the stream.
  EXPECT_EQ(callback.callback_count.load(), 2u);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  // No backend call failed, so the code an earlier call left behind is not
  // published as the reason for this failure.
  EXPECT_EQ(driver.getTelemetry().route_backend_error, 0);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Failed);
  EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);

  runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames});
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
}

TEST(WASAPIDriverTest, LauncherExceptionRollsBackToRetryableInitializedState) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames});
  std::atomic<uint32_t> launches{0};
  detail::WASAPIWorkerLauncher launcher = [&launches](std::function<void()> worker) {
    if (launches.fetch_add(1, std::memory_order_relaxed) == 0) {
      throw std::runtime_error("injected worker launch failure");
    }
    return std::thread(std::move(worker));
  };
  WASAPIAudioDriver driver(std::move(fake), std::move(launcher));
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  EXPECT_EQ(driver.start(&callback), SessionGraphError::InternalError);
  EXPECT_FALSE(driver.isRunning());
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);

  EXPECT_EQ(driver.start(&callback), SessionGraphError::OK);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  EXPECT_EQ(runtime->stop_calls.load(), 2u);
  // Every rollback and stop flushes what the stream still holds.
  EXPECT_EQ(runtime->reset_calls.load(), 2u);
}

TEST(WASAPIDriverTest, LauncherRollbackStopFailureRequiresReinitialize) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->stop_status = detail::WASAPIRenderStatus::BackendFailure;
  detail::WASAPIWorkerLauncher launcher = [](std::function<void()>) -> std::thread {
    throw std::runtime_error("injected worker launch failure");
  };
  WASAPIAudioDriver driver(std::move(fake), std::move(launcher));
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  EXPECT_EQ(driver.start(&callback), SessionGraphError::InternalError);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);

  runtime->stop_status = detail::WASAPIRenderStatus::Ready;
  EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
}

TEST(WASAPIDriverTest, PaddingAcquireAndReleaseFailuresAreTerminal) {
  const std::array<detail::WASAPIRenderStatus, 2> statuses = {
      detail::WASAPIRenderStatus::DeviceInvalidated, detail::WASAPIRenderStatus::BackendFailure};
  for (size_t test = 0; test < 3 * statuses.size(); ++test) {
    const size_t failure = test / statuses.size();
    const auto status = statuses[test % statuses.size()];
    const bool invalidated = status == detail::WASAPIRenderStatus::DeviceInvalidated;
    // A lost endpoint is an unavailable output; anything else is a backend
    // failure. Either way the platform error code is kept.
    const auto expected_outcome = invalidated ? AudioRouteRuntimeOutcome::OutputRouteUnavailable
                                              : AudioRouteRuntimeOutcome::BackendFailure;
    const int32_t error_code = invalidated ? kDeviceInvalidatedCode : kGenericFailureCode;
    SCOPED_TRACE(failure);
    SCOPED_TRACE(static_cast<int>(status));
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    runtime->last_error.store(error_code);
    if (failure == 0) {
      runtime->padding_status = status;
    } else if (failure == 1) {
      runtime->acquire_status = status;
    } else {
      runtime->release_status = status;
    }
    WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    waitUntilStopped(driver, *runtime);
    EXPECT_EQ(driver.getTelemetry().route_outcome, expected_outcome);
    EXPECT_EQ(driver.getTelemetry().route_backend_error, error_code);
    EXPECT_EQ(driver.getAudioIoRouteState().state,
              invalidated ? AudioRouteState::OutputUnavailable : AudioRouteState::Failed);
    EXPECT_EQ(callback.callback_count.load(), failure == 2 ? 1u : 0u);
    EXPECT_EQ(runtime->acquire_calls.load(), failure == 0 ? 0u : 1u);
    EXPECT_EQ(runtime->release_calls.load(), failure == 2 ? 1u : 0u);
    EXPECT_EQ(runtime->buffer_owned.load(), failure == 2);
    EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    const auto callbacks_after_stop = callback.callback_count.load();
    runtime->padding_status = detail::WASAPIRenderStatus::Ready;
    runtime->acquire_status = detail::WASAPIRenderStatus::Ready;
    runtime->release_status = detail::WASAPIRenderStatus::Ready;
    runtime->resetWaits({});
    const auto cleanups = runtime->cleanup_calls.load();
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(runtime->cleanup_calls.load(), cleanups + 1);
    EXPECT_FALSE(runtime->buffer_owned.load());
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
    EXPECT_EQ(driver.getTelemetry().route_backend_error, 0);
    EXPECT_EQ(callback.callback_count.load(), callbacks_after_stop);
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), callbacks_after_stop);
  }
}

TEST(WASAPIDriverTest, StopSignalDoesNotAcquireAfterWorkerWake) {
  for (const auto status :
       {detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::NoFrames,
        detail::WASAPIRenderStatus::Timeout, detail::WASAPIRenderStatus::BackendFailure}) {
    SCOPED_TRACE(static_cast<int>(status));
    // A wake that timed out while the driver was stopping says nothing about
    // the stream; a wait that failed outright is still a failure.
    const bool terminal = status == detail::WASAPIRenderStatus::BackendFailure;
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames});
    runtime->stop_wake_status = status;
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    ASSERT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_FALSE(driver.isRunning());
    EXPECT_EQ(runtime->stop_calls.load(), 1u);
    EXPECT_EQ(runtime->acquire_calls.load(), 0u);
    EXPECT_EQ(runtime->padding_calls.load(), 0u);
    EXPECT_EQ(runtime->release_calls.load(), 0u);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_EQ(driver.getTelemetry().route_outcome, terminal
                                                       ? AudioRouteRuntimeOutcome::BackendFailure
                                                       : AudioRouteRuntimeOutcome::Healthy);
    runtime->stop_wake_status = detail::WASAPIRenderStatus::Ready;
    if (terminal) {
      EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
      const auto cleanups = runtime->cleanup_calls.load();
      ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
      EXPECT_EQ(runtime->cleanup_calls.load(), cleanups + 1);
    }
    runtime->resetWaits({});
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 0u);
  }
}

TEST(WASAPIDriverTest, NativeDescriptorsAcceptPcm16AndFloat32IncludingExtensible) {
  for (bool extensible : {false, true}) {
    for (bool float32 : {false, true}) {
      SCOPED_TRACE(extensible ? "extensible" : "plain");
      SCOPED_TRACE(float32 ? "float32" : "pcm16");
      const auto descriptor = nativeFormat(extensible, float32, 2, extensible ? 3 : 0);
      detail::WASAPIFormatShape shape;
      ASSERT_TRUE(
          detail::validateWASAPINativeFormat(&descriptor, descriptorExtent(descriptor), shape));
      EXPECT_EQ(shape.sample_rate, 48000u);
      EXPECT_EQ(shape.channels, 2u);
      EXPECT_EQ(shape.bits_per_sample, float32 ? 32u : 16u);
      EXPECT_EQ(shape.block_align, float32 ? 8u : 4u);
      EXPECT_EQ(shape.average_bytes_per_second, float32 ? 384000u : 192000u);
      EXPECT_EQ(shape.extensible, extensible);
      EXPECT_EQ(shape.channel_mask, extensible ? 3u : 0u);
      EXPECT_EQ(shape.valid_bits_per_sample, extensible ? shape.bits_per_sample : 0u);
      EXPECT_EQ(shape.encoding,
                float32 ? detail::WASAPISampleType::Float32 : detail::WASAPISampleType::Pcm16);
    }
  }
}

TEST(WASAPIDriverTest, AnEndpointSpeakerMaskIsTakenAsGiven) {
  // The stream opens on the endpoint's own format, so a mask whose bit count
  // is not the channel count (some drivers report one) does not refuse the
  // endpoint: 0.9.5 rewrote such a mask in its request, and a refusal here
  // would list the endpoint as available and then fail to open it.
  auto descriptor = nativeFormat(true, true, 6, 0x3f);
  descriptor.Format.nChannels = 2;
  descriptor.Format.nBlockAlign = 8;
  descriptor.Format.nAvgBytesPerSec = 48000 * 8;
  detail::WASAPIFormatShape shape;
  ASSERT_TRUE(detail::validateWASAPINativeFormat(&descriptor, descriptorExtent(descriptor), shape));
  EXPECT_EQ(shape.channels, 2u);
  EXPECT_EQ(shape.channel_mask, 0x3fu);

  for (uint32_t mask : {0x3fu, 0x1u, 0u}) {
    SCOPED_TRACE(mask);
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->extensible = true;
    runtime->channel_mask = mask;
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(driver.getConfig().num_outputs, 2u);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 0u);
  }
}

TEST(WASAPIDriverTest, RequestDescriptorKeepsTheEndpointLayoutAndFollowsTheRequestedRate) {
  // The stream is opened at the endpoint's own width: a 5.1 mix format stays
  // six channels with its speaker mask, whatever the host routes into it.
  // Only the rate follows the host.
  const auto mix = nativeFormat(true, true, 6, 0x3f);
  std::vector<std::byte> request_bytes;
  ASSERT_TRUE(
      detail::buildWASAPIRequestDescriptor(&mix, descriptorExtent(mix), 44100, request_bytes));
  detail::WASAPIFormatShape shape;
  ASSERT_TRUE(
      detail::validateWASAPINativeFormat(request_bytes.data(), request_bytes.size(), shape));
  EXPECT_EQ(shape.channels, 6u);
  EXPECT_EQ(shape.channel_mask, 0x3fu);
  EXPECT_TRUE(shape.extensible);
  EXPECT_EQ(shape.encoding, detail::WASAPISampleType::Float32);
  EXPECT_EQ(shape.sample_rate, 44100u);
  EXPECT_EQ(shape.block_align, 24u);
  EXPECT_EQ(shape.average_bytes_per_second, 44100u * 24u);

  // The mix rate itself leaves the descriptor byte-identical.
  std::vector<std::byte> same_rate;
  ASSERT_TRUE(detail::buildWASAPIRequestDescriptor(&mix, descriptorExtent(mix), 48000, same_rate));
  ASSERT_EQ(same_rate.size(), descriptorExtent(mix));
  EXPECT_EQ(std::memcmp(same_rate.data(), &mix, same_rate.size()), 0);

  // What cannot describe a stream is refused.
  std::vector<std::byte> refused;
  EXPECT_FALSE(detail::buildWASAPIRequestDescriptor(&mix, descriptorExtent(mix), 0, refused));
  EXPECT_FALSE(
      detail::buildWASAPIRequestDescriptor(nullptr, descriptorExtent(mix), 48000, refused));
  EXPECT_FALSE(
      detail::buildWASAPIRequestDescriptor(&mix, sizeof(WAVEFORMATEX) - 1, 48000, refused));
  auto no_alignment = mix;
  no_alignment.Format.nBlockAlign = 0;
  EXPECT_FALSE(detail::buildWASAPIRequestDescriptor(&no_alignment, descriptorExtent(no_alignment),
                                                    48000, refused));
}

TEST(WASAPIDriverTest, NativeDescriptorsRejectMalformedShapes) {
  struct Case {
    const char* name;
    std::function<void(WAVEFORMATEXTENSIBLE&)> mutate;
  };
  const std::vector<Case> cases{
      {"unsupported_pcm_width", [](auto& d) { d.Format.wBitsPerSample = 24; }},
      {"float_width_mismatch",
       [](auto& d) {
         d.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
         d.Format.wBitsPerSample = 16;
       }},
      {"valid_bits_mismatch", [](auto& d) { d.Samples.wValidBitsPerSample = 15; }},
      {"zero_valid_bits", [](auto& d) { d.Samples.wValidBitsPerSample = 0; }},
      {"block_alignment", [](auto& d) { ++d.Format.nBlockAlign; }},
      {"average_bytes", [](auto& d) { ++d.Format.nAvgBytesPerSec; }},
      {"average_overflow",
       [](auto& d) {
         d.Format.nSamplesPerSec = std::numeric_limits<uint32_t>::max();
         d.Format.nAvgBytesPerSec = d.Format.nSamplesPerSec * d.Format.nBlockAlign;
       }},
      {"zero_rate", [](auto& d) { d.Format.nSamplesPerSec = 0; }},
      {"zero_channels", [](auto& d) { d.Format.nChannels = 0; }},
      {"unknown_tag", [](auto& d) { d.Format.wFormatTag = WAVE_FORMAT_ALAW; }},
      {"unknown_subformat", [](auto& d) { d.SubFormat = GUID{}; }}};
  for (const auto& test : cases) {
    SCOPED_TRACE(test.name);
    auto descriptor = nativeFormat(true, false, 2, 3);
    test.mutate(descriptor);
    detail::WASAPIFormatShape shape;
    shape.sample_rate = 123;
    EXPECT_FALSE(
        detail::validateWASAPINativeFormat(&descriptor, descriptorExtent(descriptor), shape));
    EXPECT_EQ(shape.sample_rate, 0u);
    EXPECT_EQ(shape.encoding, detail::WASAPISampleType::Unsupported);
  }
  for (bool float32 : {false, true}) {
    auto descriptor = nativeFormat(false, float32);
    descriptor.Format.wBitsPerSample = float32 ? 16 : 32;
    detail::WASAPIFormatShape shape;
    EXPECT_FALSE(
        detail::validateWASAPINativeFormat(&descriptor, descriptorExtent(descriptor), shape));
  }
}

TEST(WASAPIDriverTest, NativeDescriptorExtentIsCheckedBeforeExtensionReads) {
  const auto descriptor = nativeFormat(true, false, 2, 3);
  detail::WASAPIFormatShape shape;
  EXPECT_FALSE(detail::validateWASAPINativeFormat(nullptr, sizeof(descriptor), shape));
  for (size_t extent : {size_t{0}, sizeof(WAVEFORMATEX) - 1, sizeof(WAVEFORMATEX),
                        sizeof(WAVEFORMATEXTENSIBLE) - 1}) {
    SCOPED_TRACE(extent);
    // Allocate exactly the declared extent, so over-reading is sanitizer-visible.
    std::vector<std::byte> bytes(extent);
    if (extent != 0) {
      std::memcpy(bytes.data(), &descriptor, extent);
    }
    EXPECT_FALSE(detail::validateWASAPINativeFormat(bytes.data(), extent, shape));
  }
  auto truncated_extension = descriptor;
  truncated_extension.Format.cbSize =
      static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) - 1);
  EXPECT_FALSE(
      detail::validateWASAPINativeFormat(&truncated_extension, sizeof(truncated_extension), shape));
  auto exaggerated_extension = descriptor;
  exaggerated_extension.Format.cbSize = std::numeric_limits<WORD>::max();
  EXPECT_FALSE(detail::validateWASAPINativeFormat(&exaggerated_extension,
                                                  sizeof(exaggerated_extension), shape));
  auto plain = nativeFormat(false, false);
  plain.Format.cbSize = 1;
  EXPECT_FALSE(detail::validateWASAPINativeFormat(&plain, sizeof(WAVEFORMATEX), shape));
  std::array<std::byte, sizeof(WAVEFORMATEXTENSIBLE) + 1> unaligned{};
  std::memcpy(unaligned.data() + 1, &descriptor, sizeof(descriptor));
  ASSERT_TRUE(detail::validateWASAPINativeFormat(unaligned.data() + 1, sizeof(descriptor), shape));
  EXPECT_EQ(shape.encoding, detail::WASAPISampleType::Pcm16);
}

TEST(WASAPIDriverTest, ResolvedShapeAndProjectionFailuresCleanUpBeforeAdmission) {
  struct Case {
    const char* name;
    std::function<void(detail::WASAPIResolvedFormat&)> mutate;
  };
  const std::vector<Case> cases{
      {"missing_shape", [](auto& r) { r.format_shape = {}; }},
      {"rate_projection", [](auto& r) { ++r.sample_rate; }},
      {"channel_projection", [](auto& r) { r.format_shape.channels = 1; }},
      {"encoding_projection", [](auto& r) { r.float32 = false; }},
      {"runtime_encoding_projection",
       [](auto& r) {
         r.float32 = false;
         r.format_shape.bits_per_sample = 16;
         r.format_shape.block_align = 4;
         r.format_shape.average_bytes_per_second = 192000;
         r.format_shape.encoding = detail::WASAPISampleType::Pcm16;
       }},
      {"buffer_projection", [](auto& r) { r.buffer_size = 3; }},
      {"zero_buffer", [](auto& r) { r.buffer_size = 0; }},
      {"unsupported_width", [](auto& r) { r.format_shape.bits_per_sample = 24; }},
      {"block_alignment", [](auto& r) { --r.format_shape.block_align; }},
      {"average_bytes", [](auto& r) { --r.format_shape.average_bytes_per_second; }},
      {"extensible_valid_bits", [](auto& r) {
         r.format_shape.extensible = true;
         r.format_shape.valid_bits_per_sample = 16;
       }}};
  for (const auto& test : cases) {
    SCOPED_TRACE(test.name);
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->mutate_resolved = test.mutate;
    WASAPIAudioDriver driver(std::move(fake));
    EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::InvalidParameter);
    EXPECT_EQ(runtime->cleanup_calls.load(), 2u);
    EXPECT_FALSE(runtime->initialized);
    EXPECT_FALSE(runtime->buffer_owned.load());
    EXPECT_TRUE(runtime->device_buffer.empty());
    CaptureCallback callback;
    EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
    EXPECT_EQ(runtime->start_calls.load(), 0u);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    runtime->mutate_resolved = {};
    EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  }
}

TEST(WASAPIDriverTest, CallbackOutputEncodesPcm16AndExtensibleFormats) {
  for (bool extensible : {false, true}) {
    for (bool float32 : {false, true}) {
      SCOPED_TRACE(extensible ? "extensible" : "plain");
      SCOPED_TRACE(float32 ? "float32" : "pcm16");
      auto fake = std::make_unique<FakeRenderRuntime>();
      auto* runtime = fake.get();
      runtime->output_float32 = float32;
      runtime->extensible = extensible;
      runtime->channel_mask = extensible ? 3 : 0;
      runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
      WASAPIAudioDriver driver(std::move(fake));
      ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
      EXPECT_EQ(runtime->cleanup_calls.load(), 1u);
      CaptureCallback callback;
      callback.emit_samples = true;
      EXPECT_EQ(driver.start(nullptr), SessionGraphError::InvalidParameter);
      ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
      ASSERT_TRUE(
          runtime->waitForBlockedWait()); // Release/conversion completed before observation.
      EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
      EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::NotReady);
      EXPECT_EQ(runtime->initialize_calls.load(), 1u);
      ASSERT_EQ(callback.callback_count.load(), 1u);
      EXPECT_EQ(callback.frames.load(), 4u);
      EXPECT_EQ(callback.output_channels.load(), 2u);
      ASSERT_EQ(runtime->release_calls.load(), 1u);
      EXPECT_EQ(runtime->acquired_frames.load(), 4u);
      EXPECT_EQ(runtime->released_frames.load(), 4u);
      EXPECT_FALSE(runtime->buffer_owned.load());
      EXPECT_TRUE(runtime->bufferCanaryIntact());
      for (size_t sample = 0; sample < CaptureCallback::source.size(); ++sample) {
        if (float32) {
          EXPECT_FLOAT_EQ(runtime->floatSample(sample), CaptureCallback::source[sample]);
        } else {
          int16_t encoded = 0;
          std::memcpy(&encoded, runtime->device_buffer.data() + sample * sizeof(encoded),
                      sizeof(encoded));
          const float expected = std::clamp(CaptureCallback::source[sample], -1.0f, 1.0f);
          // Half one PCM16 quantization step, with floating-point comparison slack.
          EXPECT_NEAR(static_cast<float>(encoded) / 32767.0f, expected, 0.5001f / 32767.0f);
        }
      }
      EXPECT_EQ(driver.stop(), SessionGraphError::OK);
      EXPECT_FALSE(driver.isRunning());
      EXPECT_EQ(callback.callback_count.load(), 1u);
      EXPECT_EQ(runtime->stop_calls.load(), 1u);
      EXPECT_FALSE(runtime->buffer_owned.load());
      EXPECT_EQ(runtime->cleanup_calls.load(), 1u); // Stop retains the initialized route.
      EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
    }
  }
}

TEST(WASAPIDriverTest, WaitFailureAndInvalidationRequireExplicitReinitialize) {
  for (const auto status : {detail::WASAPIRenderStatus::BackendFailure,
                            detail::WASAPIRenderStatus::DeviceInvalidated}) {
    SCOPED_TRACE(static_cast<int>(status));
    const auto expected_outcome = status == detail::WASAPIRenderStatus::DeviceInvalidated
                                      ? AudioRouteRuntimeOutcome::OutputRouteUnavailable
                                      : AudioRouteRuntimeOutcome::BackendFailure;
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({status});
    WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    waitUntilStopped(driver, *runtime);
    EXPECT_EQ(runtime->wait_calls.load(), 1u);
    EXPECT_EQ(runtime->padding_calls.load(), 0u);
    EXPECT_EQ(runtime->acquire_calls.load(), 0u);
    EXPECT_EQ(runtime->release_calls.load(), 0u);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_FALSE(runtime->buffer_owned.load());
    EXPECT_EQ(driver.getTelemetry().route_outcome, expected_outcome);
    EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(runtime->stop_calls.load(), 1u);
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(runtime->stop_calls.load(), 1u);
    EXPECT_EQ(driver.getTelemetry().route_outcome, expected_outcome);
    const auto cleanups = runtime->cleanup_calls.load();
    runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames, detail::WASAPIRenderStatus::Ready});
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(runtime->cleanup_calls.load(), cleanups + 1);
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(callback.callback_count.load(), 1u);
    EXPECT_TRUE(callback.discontinuity.load());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 1u);
    EXPECT_EQ(runtime->release_calls.load(), 1u);
  }
}

TEST(WASAPIDriverTest, ZeroBufferFramesRejectsInitializationAndReleasesPartialResources) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 0;
  WASAPIAudioDriver driver(std::move(fake));
  EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->cleanup_calls.load(), 2u);
  EXPECT_FALSE(runtime->initialized);
  EXPECT_TRUE(runtime->device_buffer.empty());
  CaptureCallback callback;
  EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
  EXPECT_EQ(runtime->start_calls.load(), 0u);
  runtime->buffer_frames = 4;
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_EQ(driver.getConfig().buffer_size, 4u);
}

TEST(WASAPIDriverTest, MalformedPaddingAndNullAcquiredBuffersAreTerminal) {
  for (unsigned failure = 0; failure < 2; ++failure) {
    SCOPED_TRACE(failure);
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    if (failure == 0) {
      // The runtime never reports a padding larger than the buffer capacity:
      // it maps that to NoFrames, which the driver skips. The driver still
      // defends against the malformed value, so the fake injects it.
      runtime->inject_malformed_padding = true;
      runtime->configured_padding = runtime->buffer_frames + 1;
    } else {
      runtime->null_buffer = true;
    }
    WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    waitUntilStopped(driver, *runtime);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_EQ(runtime->padding_calls.load(), 1u);
    EXPECT_EQ(runtime->acquire_calls.load(), failure == 1 ? 1u : 0u);
    EXPECT_EQ(runtime->release_calls.load(), 0u);
    EXPECT_FALSE(runtime->buffer_owned.load());
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
    EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(runtime->stop_calls.load(), 1u);
    runtime->null_buffer = false;
    runtime->inject_malformed_padding = false;
    runtime->configured_padding = 0;
    runtime->resetWaits({});
    const auto cleanups = runtime->cleanup_calls.load();
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(runtime->cleanup_calls.load(), cleanups + 1);
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 0u);
  }
}

TEST(WASAPIDriverTest, PaddingNoFramesSkipsAcquireAndPartialPaddingRendersOnlyAvailableFrames) {
  enum class Scenario { Partial, ExplicitNoFrames, FullBuffer };
  for (const auto scenario :
       {Scenario::Partial, Scenario::ExplicitNoFrames, Scenario::FullBuffer}) {
    SCOPED_TRACE(static_cast<int>(scenario));
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    // A full buffer is reported as NoFrames by the runtime, so the driver
    // skips the acquire. The explicit status covers the same state without
    // relying on the padding value alone.
    const bool skips = scenario != Scenario::Partial;
    runtime->configured_padding = scenario == Scenario::Partial ? 1 : runtime->buffer_frames;
    runtime->padding_status = scenario == Scenario::ExplicitNoFrames
                                  ? detail::WASAPIRenderStatus::NoFrames
                                  : detail::WASAPIRenderStatus::Ready;
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    callback.emit_samples = true;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_TRUE(driver.isRunning());
    EXPECT_EQ(runtime->acquire_calls.load(), skips ? 0u : 1u);
    EXPECT_EQ(runtime->release_calls.load(), skips ? 0u : 1u);
    EXPECT_EQ(callback.callback_count.load(), skips ? 0u : 1u);
    if (!skips) {
      EXPECT_EQ(callback.frames.load(), 3u);
      EXPECT_EQ(runtime->acquired_frames.load(), 3u);
      EXPECT_EQ(runtime->released_frames.load(), 3u);
      for (size_t sample = 0; sample < 6; ++sample) {
        EXPECT_FLOAT_EQ(runtime->floatSample(sample), CaptureCallback::source[sample]);
      }
      EXPECT_FLOAT_EQ(runtime->floatSample(6), 0.0f);
      EXPECT_FLOAT_EQ(runtime->floatSample(7), 0.0f);
      EXPECT_TRUE(runtime->bufferCanaryIntact());
    }
    const auto callbacks = callback.callback_count.load();
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), callbacks);
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  }
}

TEST(WASAPIDriverTest, StopBackendFailureRejectsRestartUntilCleanReinitialize) {
  for (const auto status : {detail::WASAPIRenderStatus::BackendFailure,
                            detail::WASAPIRenderStatus::DeviceInvalidated}) {
    SCOPED_TRACE(static_cast<int>(status));
    const auto expected_outcome = status == detail::WASAPIRenderStatus::DeviceInvalidated
                                      ? AudioRouteRuntimeOutcome::OutputRouteUnavailable
                                      : AudioRouteRuntimeOutcome::BackendFailure;
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->stop_status = status;
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::InternalError);
    EXPECT_FALSE(driver.isRunning());
    EXPECT_FALSE(runtime->started);
    EXPECT_EQ(runtime->stop_calls.load(), 1u);
    // A stream that could not be stopped is not flushed.
    EXPECT_EQ(runtime->reset_calls.load(), 0u);
    EXPECT_EQ(runtime->acquire_calls.load(), 0u);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_EQ(driver.getTelemetry().route_outcome, expected_outcome);
    EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
    runtime->stop_status = detail::WASAPIRenderStatus::Ready;
    const auto cleanups = runtime->cleanup_calls.load();
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(runtime->cleanup_calls.load(), cleanups + 1);
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  }
}

TEST(WASAPIDriverTest, InitializationFailureCleansPartialResourcesAndPermitsRetry) {
  for (const auto error : {SessionGraphError::NotReady, SessionGraphError::InternalError,
                           SessionGraphError::InvalidParameter}) {
    SCOPED_TRACE(static_cast<int>(error));
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->initialize_result = error;
    WASAPIAudioDriver driver(std::move(fake));
    EXPECT_EQ(driver.initialize(validConfig()), error);
    EXPECT_EQ(runtime->initialize_calls.load(), 1u);
    EXPECT_EQ(runtime->cleanup_calls.load(), 2u);
    EXPECT_FALSE(runtime->initialized);
    EXPECT_FALSE(runtime->buffer_owned.load());
    CaptureCallback callback;
    EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
    EXPECT_EQ(runtime->start_calls.load(), 0u);
    runtime->initialize_result = SessionGraphError::OK;
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 0u);
  }
}

TEST(WASAPIDriverTest, StartFailureRollbackControlsRetryAdmissionWithoutDispatch) {
  for (bool rollback_fails : {false, true}) {
    SCOPED_TRACE(rollback_fails);
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->start_status = detail::WASAPIRenderStatus::BackendFailure;
    runtime->stop_status = rollback_fails ? detail::WASAPIRenderStatus::BackendFailure
                                          : detail::WASAPIRenderStatus::Ready;
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    EXPECT_EQ(driver.start(&callback), SessionGraphError::InternalError);
    EXPECT_FALSE(driver.isRunning());
    EXPECT_EQ(runtime->stop_calls.load(), 1u);
    EXPECT_EQ(runtime->wait_calls.load(), 0u);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_EQ(driver.getTelemetry().route_outcome, rollback_fails
                                                       ? AudioRouteRuntimeOutcome::BackendFailure
                                                       : AudioRouteRuntimeOutcome::Healthy);
    runtime->start_status = detail::WASAPIRenderStatus::Ready;
    runtime->stop_status = detail::WASAPIRenderStatus::Ready;
    if (rollback_fails) {
      EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
      const auto cleanups = runtime->cleanup_calls.load();
      ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
      EXPECT_EQ(runtime->cleanup_calls.load(), cleanups + 1);
    }
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  }
}

TEST(WASAPIDriverTest, ManagerReportsOnlyQueriedEndpointFormats) {
  auto manager = createAudioDriverManager();
  ASSERT_NE(manager, nullptr);
  const auto devices = manager->enumerateDevices();
  ASSERT_FALSE(devices.empty());
  EXPECT_EQ(devices.front().deviceId, "dummy");
  for (const auto& device : devices) {
    if (device.driverType != "WASAPI") {
      continue;
    }
    SCOPED_TRACE(device.deviceId);
    EXPECT_EQ(device.deviceId.rfind("wasapi:", 0), 0u);
    EXPECT_FALSE(device.name.empty());
    if (device.maxChannels == 0) {
      // An endpoint whose format could not be read stays listed and claims
      // nothing about itself.
      EXPECT_TRUE(device.supportedSampleRates.empty());
      EXPECT_TRUE(device.supportedBufferSizes.empty());
      continue;
    }
    EXPECT_FALSE(device.supportedSampleRates.empty());
    EXPECT_TRUE(
        std::is_sorted(device.supportedSampleRates.begin(), device.supportedSampleRates.end()));
    EXPECT_TRUE(
        std::is_sorted(device.supportedBufferSizes.begin(), device.supportedBufferSizes.end()));
  }
}

AudioOutputRouteRequest outputRequest(std::vector<uint16_t> map = {0, 1}) {
  AudioOutputRouteRequest request;
  request.output_channel_map = std::move(map);
  request.requested_sample_rate = 48000;
  request.requested_buffer_size = 4;
  return request;
}

TEST(WASAPIDriverTest, OutputRouteWithIdentityMapInitializesAndReportsRunning) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());

  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Inactive);
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);
  EXPECT_EQ(runtime->initialize_calls.load(), 1u);
  // An empty device id follows the default render endpoint.
  EXPECT_TRUE(runtime->last_requested.output_device_id.empty());
  EXPECT_EQ(runtime->last_requested.num_outputs, 2u);
  EXPECT_EQ(runtime->last_requested.num_inputs, 0u);
  EXPECT_EQ(runtime->last_requested.sample_rate, 48000u);
  EXPECT_EQ(runtime->last_requested.buffer_size, 4u);

  auto state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.state, AudioRouteState::Inactive);
  EXPECT_TRUE(state.selected_output_device_id.empty());
  EXPECT_EQ(state.active_output_device_id, "wasapi:fake-default");
  EXPECT_EQ(state.active_output_channel_map, (std::vector<uint16_t>{0, 1}));
  EXPECT_EQ(state.requested_sample_rate, 48000u);
  EXPECT_EQ(state.actual_sample_rate, 48000u);
  EXPECT_EQ(state.requested_buffer_size, 4u);
  EXPECT_EQ(state.actual_buffer_size, 4u);
  EXPECT_EQ(state.resolved_output_channels, 2u);
  EXPECT_FALSE(state.output_conversion_active);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Running);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Inactive);
  EXPECT_EQ(driver.getConfig().channel_map.output_channels, (std::vector<uint16_t>{0, 1}));
}

TEST(WASAPIDriverTest, OutputRouteAcceptsAWasapiDeviceIdAndRejectsOthers) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  WASAPIAudioDriver driver(std::move(fake));

  auto request = outputRequest();
  request.output_device_id = "wasapi:{0.0.0.00000000}.{abc}";
  ASSERT_EQ(driver.initializeAudioOutput(request), SessionGraphError::OK);
  EXPECT_EQ(runtime->last_requested.output_device_id, "wasapi:{0.0.0.00000000}.{abc}");
  EXPECT_EQ(driver.getAudioIoRouteState().selected_output_device_id,
            "wasapi:{0.0.0.00000000}.{abc}");

  const uint32_t calls = runtime->initialize_calls.load();
  for (const char* id : {"dummy", "coreaudio:abc", "wasapi:"}) {
    SCOPED_TRACE(id);
    request.output_device_id = id;
    EXPECT_EQ(driver.initializeAudioOutput(request), SessionGraphError::InvalidParameter);
  }
  EXPECT_EQ(runtime->initialize_calls.load(), calls);
}

TEST(WASAPIDriverTest, OutputRouteRejectsAMalformedRequestBeforeTouchingTheDevice) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  WASAPIAudioDriver driver(std::move(fake));

  // No lanes, or two host channels on one endpoint lane.
  const std::vector<std::vector<uint16_t>> rejected = {{}, {0, 0}, {0, 1, 1}, {3, 1, 3}};
  for (const auto& map : rejected) {
    SCOPED_TRACE(map.size());
    EXPECT_EQ(driver.initializeAudioOutput(outputRequest(map)),
              SessionGraphError::InvalidParameter);
  }
  auto request = outputRequest();
  request.requested_sample_rate = 0;
  EXPECT_EQ(driver.initializeAudioOutput(request), SessionGraphError::InvalidParameter);
  request = outputRequest();
  request.requested_buffer_size = 0;
  EXPECT_EQ(driver.initializeAudioOutput(request), SessionGraphError::InvalidParameter);
  request.requested_buffer_size = 70000;
  EXPECT_EQ(driver.initializeAudioOutput(request), SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->initialize_calls.load(), 0u);
}

TEST(WASAPIDriverTest, OutputRouteWritesHostChannelsToTheLanesTheMapNames) {
  for (bool float32 : {true, false}) {
    SCOPED_TRACE(float32 ? "float32" : "pcm16");
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    // A six-lane endpoint whose buffer still holds old samples. The host
    // routes its first channel to lane 4 and its second to lane 1.
    runtime->device_channels = 6;
    runtime->output_float32 = float32;
    runtime->dirty_device_buffer = true;
    runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initializeAudioOutput(outputRequest({4, 1})), SessionGraphError::OK);

    const auto state = driver.getAudioIoRouteState();
    EXPECT_EQ(state.active_output_channel_map, (std::vector<uint16_t>{4, 1}));
    EXPECT_EQ(state.requested_output_channels, 2u);
    EXPECT_EQ(state.resolved_output_channels, 2u);
    EXPECT_EQ(state.output_client_format_channels, 6u);
    EXPECT_EQ(driver.getConfig().num_outputs, 2u);
    EXPECT_EQ(driver.getConfig().channel_map.output_channels, (std::vector<uint16_t>{4, 1}));
    const auto capabilities = driver.getCapabilities();
    EXPECT_EQ(capabilities.max_output_channels, 6u);
    EXPECT_TRUE(capabilities.supports_multichannel_output);
    EXPECT_EQ(capabilities.output_channel_ids,
              (std::vector<std::string>{"wasapi:default:output:4", "wasapi:default:output:1"}));

    CaptureCallback callback;
    callback.emit_samples = true;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    ASSERT_EQ(callback.callback_count.load(), 1u);
    EXPECT_EQ(callback.output_channels.load(), 2u);
    EXPECT_EQ(callback.frames.load(), 4u);
    EXPECT_TRUE(runtime->bufferCanaryIntact());
    for (size_t frame = 0; frame < 4; ++frame) {
      for (size_t lane = 0; lane < 6; ++lane) {
        SCOPED_TRACE(frame * 6 + lane);
        // Lanes the route does not name are silenced, not left as they were.
        float expected = 0.0f;
        if (lane == 4) {
          expected = CaptureCallback::source[(frame * 2) % CaptureCallback::source.size()];
        } else if (lane == 1) {
          expected = CaptureCallback::source[(frame * 2 + 1) % CaptureCallback::source.size()];
        }
        if (float32) {
          EXPECT_FLOAT_EQ(runtime->floatSample(frame * 6 + lane), expected);
        } else {
          int16_t encoded = 0;
          std::memcpy(&encoded,
                      runtime->device_buffer.data() + (frame * 6 + lane) * sizeof(encoded),
                      sizeof(encoded));
          EXPECT_NEAR(static_cast<float>(encoded) / 32767.0f, std::clamp(expected, -1.0f, 1.0f),
                      0.5001f / 32767.0f);
        }
      }
    }
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  }
}

TEST(WASAPIDriverTest, OutputRouteLaneBeyondTheEndpointIsRefusedAndAnyOrderIsAccepted) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->device_channels = 2;
  WASAPIAudioDriver driver(std::move(fake));

  // Lane 2 does not exist on a two-lane endpoint; nothing is folded down.
  EXPECT_EQ(driver.initializeAudioOutput(outputRequest({0, 2})),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->initialize_calls.load(), 1u);
  EXPECT_FALSE(runtime->initialized);
  EXPECT_TRUE(driver.getAudioIoRouteState().active_output_device_id.empty());

  // The lanes it has may be used in any order, and one alone.
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest({1, 0})), SessionGraphError::OK);
  EXPECT_EQ(driver.getAudioIoRouteState().active_output_channel_map, (std::vector<uint16_t>{1, 0}));
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest({1})), SessionGraphError::OK);
  EXPECT_EQ(driver.getConfig().num_outputs, 1u);
}

TEST(WASAPIDriverTest, OutputRouteWiderThanTheEndpointMixIsRefused) {
  // The endpoint resolves to two channels; a three-lane identity map has no
  // physical lane to land on.
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->device_channels = 2;
  WASAPIAudioDriver driver(std::move(fake));

  EXPECT_EQ(driver.initializeAudioOutput(outputRequest({0, 1, 2})),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(runtime->initialize_calls.load(), 1u);
  EXPECT_FALSE(driver.isRunning());
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Inactive);
  EXPECT_TRUE(driver.getAudioIoRouteState().active_output_device_id.empty());

  // A map matching the endpoint width is accepted afterwards.
  EXPECT_EQ(driver.initializeAudioOutput(outputRequest({0, 1})), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, OutputRouteAtADifferentRateThanTheMixSetsBothConversionFlags) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->mix_sample_rate = 44100;
  WASAPIAudioDriver driver(std::move(fake));

  // The route is not rejected for a rate-only difference and reports the
  // requested rate; the runtime asked for the engine's rate conversion.
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);
  EXPECT_EQ(driver.getConfig().sample_rate, 48000u);
  const auto state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.actual_sample_rate, 48000u);
  EXPECT_EQ(state.output_physical_sample_rate, 44100u);
  EXPECT_TRUE(state.output_conversion_active);
  EXPECT_EQ(detail::wasapiRateConversionFlags(48000, 44100),
            detail::kWASAPIStreamFlagAutoConvertPcm | detail::kWASAPIStreamFlagSrcDefaultQuality);
}

TEST(WASAPIDriverTest, TerminalFailureIsReportedAsAFailedRoute) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::BackendFailure});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  waitUntilStopped(driver, *runtime);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Failed);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, ALostEndpointIsAnUnavailableOutputUntilTheDefaultHasMovedOn) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::DeviceInvalidated});
  runtime->last_error.store(kDeviceInvalidatedCode);
  // The stream that died cannot be stopped either; stop() must still succeed.
  runtime->stop_status = detail::WASAPIRenderStatus::DeviceInvalidated;
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  waitUntilStopped(driver, *runtime);
  auto state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.state, AudioRouteState::OutputUnavailable);
  EXPECT_FALSE(state.output_default_changed);
  EXPECT_FALSE(state.detail.empty());
  auto telemetry = driver.getTelemetry();
  EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::OutputRouteUnavailable);
  EXPECT_EQ(telemetry.route_backend_error, kDeviceInvalidatedCode);

  // The route followed the default, and the system now has another default:
  // reinitializing would open it, so that is what the state asks for.
  runtime->default_moved.store(true);
  state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.state, AudioRouteState::ReconfigurationRequired);
  EXPECT_TRUE(state.output_default_changed);

  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::OutputRouteUnavailable);
  EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);

  runtime->default_moved.store(false);
  runtime->stop_status = detail::WASAPIRenderStatus::Ready;
  runtime->resetWaits({});
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);
  telemetry = driver.getTelemetry();
  EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(telemetry.route_backend_error, 0);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Inactive);
}

TEST(WASAPIDriverTest, AMovedDefaultAloneLeavesTheRouteRunningOnTheEndpointItOpened) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);
  EXPECT_FALSE(driver.getAudioIoRouteState().output_default_changed);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  runtime->default_moved.store(true);

  const auto state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.state, AudioRouteState::Running);
  EXPECT_TRUE(state.output_default_changed);
  EXPECT_FALSE(state.detail.empty());
  EXPECT_EQ(state.active_output_device_id, "wasapi:fake-default");
  EXPECT_TRUE(driver.isRunning());
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(callback.callback_count.load(), 1u);

  // The default moved back: nothing is left to report.
  runtime->default_moved.store(false);
  EXPECT_FALSE(driver.getAudioIoRouteState().output_default_changed);
  EXPECT_TRUE(driver.getAudioIoRouteState().detail.empty());
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, AnEmptyDeviceBufferAfterTheFirstBlockIsAnOutputDiscontinuity) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  // The first block starts from an empty buffer, which is startup, not a gap.
  // The third wake finds the buffer empty again: the device ran dry.
  runtime->padding_sequence = {0, 2, 0};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 0u);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(callback.callback_count.load(), 3u);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 1u);
  EXPECT_TRUE(callback.discontinuity.load());
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);

  // The count is cumulative for the driver instance across a re-initialisation.
  runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames});
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 1u);
}

TEST(WASAPIDriverTest, AnEmptyQueueOnAnOnTimeWakeIsNotADiscontinuity) {
  // An engine that drains ahead in pulls as large as the queue (Wine on a
  // low-latency stream) leaves the queue empty on every wake although nothing
  // was missed: 512 frames at 48 kHz last 10.67 ms and the wakes are 5 ms
  // apart. Counting those gave about 94 false dropouts a second.
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 512;
  runtime->engine_period_frames = 256;
  runtime->low_latency = true;
  // One reading per wake and one per refill: 5 ms between a refill and the
  // next wake.
  runtime->monotonic_step_ns.store(5'000'000ULL);
  runtime->padding_sequence = {0, 0, 0, 0, 0};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  AudioDriverConfig config = validConfig();
  config.buffer_size = 256;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_GE(callback.callback_count.load(), 5u);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 0u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);

  // The same empty queue found 20 ms after the refill is a real gap: the
  // queued 10.67 ms ran out.
  runtime->monotonic_step_ns.store(20'000'000ULL);
  runtime->padding_sequence = {0, 0, 0};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready});
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 2u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, AFullDeviceBufferIsNeitherCountedNorMarked) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  // After the first block: a wake with no frames, then a wake whose padding
  // shows a full buffer, then a normal wake with room for two frames.
  runtime->padding_sequence = {0, runtime->buffer_frames, 2};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::NoFrames,
                       detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(callback.callback_count.load(), 2u);
  EXPECT_EQ(callback.frames.load(), 2u);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 0u);
  EXPECT_FALSE(callback.discontinuity.load());
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, RenderThreadRegistersBeforeItsFirstWaitAndRevertsOnEveryExit) {
  {
    SCOPED_TRACE("stop");
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
    EXPECT_EQ(runtime->enter_calls.load(), 1u);
    EXPECT_EQ(runtime->leave_calls.load(), 1u);
    EXPECT_FALSE(runtime->waited_before_enter.load());
    EXPECT_NE(runtime->enter_thread, std::this_thread::get_id());
    EXPECT_EQ(runtime->leave_thread, runtime->enter_thread);
  }
  {
    SCOPED_TRACE("terminal failure");
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->resetWaits({detail::WASAPIRenderStatus::BackendFailure});
    WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    waitUntilStopped(driver, *runtime);
    EXPECT_EQ(runtime->enter_calls.load(), 1u);
    EXPECT_EQ(runtime->leave_calls.load(), 1u);
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  }
}

TEST(WASAPIDriverTest, FullDeviceBufferBeforeAnyBlockIsNotADiscontinuity) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->configured_padding = runtime->buffer_frames;
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(callback.callback_count.load(), 0u);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 0u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, ManagerEndpointCapabilitiesCoverEveryEnumeratedRenderDevice) {
  auto manager = createAudioDriverManager();
  ASSERT_NE(manager, nullptr);
  const auto endpoints = manager->enumerateEndpointCapabilities();
  ASSERT_FALSE(endpoints.empty());
  EXPECT_EQ(endpoints.front().device_id, "dummy");
  for (const auto& device : manager->enumerateDevices()) {
    if (device.driverType != "WASAPI") {
      continue;
    }
    SCOPED_TRACE(device.deviceId);
    const auto found = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint) {
      return endpoint.device_id == device.deviceId;
    });
    ASSERT_NE(found, endpoints.end());
    EXPECT_TRUE(found->supports_output);
    EXPECT_FALSE(found->supports_input);
    EXPECT_EQ(found->is_default_output, device.isDefaultDevice);
    EXPECT_EQ(found->output_channels.size(), device.maxChannels);
    if (device.maxChannels == 0) {
      // An endpoint whose format could not be read is listed as such.
      EXPECT_NE(found->availability, AudioEndpointAvailability::Available);
      EXPECT_EQ(found->nominal_sample_rate, 0u);
    } else {
      EXPECT_EQ(found->availability, AudioEndpointAvailability::Available);
      EXPECT_GT(found->nominal_sample_rate, 0u);
    }
    EXPECT_TRUE(
        std::is_sorted(found->supported_sample_rates.begin(), found->supported_sample_rates.end()));
    const auto direct = manager->getEndpointCapabilities(device.deviceId);
    ASSERT_TRUE(direct.has_value());
    EXPECT_EQ(direct->display_name, found->display_name);
    EXPECT_EQ(direct->output_channels.size(), found->output_channels.size());
  }
}

TEST(WASAPIDriverTest, ABufferLargerThanTheRequestIsRenderedInBlocksNoLargerThanTheRequest) {
  // An endpoint buffer above the host's 2048-frame render limit, not a
  // multiple of the requested 512. The transport drops any block larger than
  // its limit, so the whole buffer in one block would be silence.
  constexpr uint32_t kBufferFrames = 4500;
  constexpr uint32_t kRequested = 512;
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = kBufferFrames;
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  auto config = validConfig();
  config.buffer_size = kRequested;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  EXPECT_EQ(driver.getConfig().buffer_size, kRequested);
  EXPECT_EQ(driver.getAudioIoRouteState().actual_buffer_size, kBufferFrames);
  EXPECT_EQ(driver.getAudioIoRouteState().requested_buffer_size, kRequested);

  CaptureCallback callback;
  callback.emit_ramp = true;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());

  // One acquire and one release for the whole wake; nine blocks inside it.
  EXPECT_EQ(runtime->acquire_calls.load(), 1u);
  EXPECT_EQ(runtime->acquired_frames.load(), kBufferFrames);
  EXPECT_EQ(runtime->release_calls.load(), 1u);
  EXPECT_EQ(runtime->released_frames.load(), kBufferFrames);
  ASSERT_EQ(callback.callback_count.load(), 9u);
  uint64_t rendered = 0;
  for (uint32_t index = 0; index < 9; ++index) {
    SCOPED_TRACE(index);
    const BlockRecord& block = callback.blocks[index];
    EXPECT_LE(block.frames, kRequested);
    EXPECT_EQ(block.frames, index < 8 ? kRequested : kBufferFrames - 8 * kRequested);
    // The stream starts with a buffer of queued silence; blocks follow it
    // without a gap, and only the first of the wake is marked.
    EXPECT_EQ(block.position, kBufferFrames + rendered);
    EXPECT_EQ(block.discontinuity, index == 0);
    rendered += block.frames;
  }
  EXPECT_EQ(rendered, kBufferFrames);
  EXPECT_EQ(callback.total_frames.load(), kBufferFrames);

  // The blocks land back to back in the endpoint buffer.
  EXPECT_TRUE(runtime->bufferCanaryIntact());
  for (uint32_t frame = 0; frame < kBufferFrames; ++frame) {
    ASSERT_EQ(runtime->floatSample(static_cast<size_t>(frame) * 2), static_cast<float>(frame))
        << "frame " << frame;
    ASSERT_EQ(runtime->floatSample(static_cast<size_t>(frame) * 2 + 1),
              static_cast<float>(frame) + 0.25f)
        << "frame " << frame;
  }
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, ARequestLargerThanTheEndpointBufferIsLimitedToTheBuffer) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  auto config = validConfig();
  config.buffer_size = 512;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  EXPECT_EQ(driver.getConfig().buffer_size, 4u);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  ASSERT_EQ(callback.callback_count.load(), 1u);
  EXPECT_EQ(callback.frames.load(), 4u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, StartQueuesSilenceBeforeTheStreamRunsAndStopFlushesIt) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_TRUE(runtime->calls.empty());

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  // Without the flush the next start would replay the tail of this run.
  EXPECT_EQ(runtime->calls, (std::vector<std::string>{"prefill", "start", "stop", "reset"}));

  // A restart begins again from a freshly queued buffer of silence.
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  ASSERT_EQ(callback.callback_count.load(), 2u);
  EXPECT_EQ(callback.blocks[0].position, 4u);
  EXPECT_EQ(callback.blocks[1].position, 4u);
  EXPECT_TRUE(callback.blocks[1].discontinuity);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  EXPECT_EQ(runtime->calls, (std::vector<std::string>{"prefill", "start", "stop", "reset",
                                                      "prefill", "start", "stop", "reset"}));
}

TEST(WASAPIDriverTest, AFailedPrefillDoesNotStartTheStream) {
  for (const auto status : {detail::WASAPIRenderStatus::BackendFailure,
                            detail::WASAPIRenderStatus::DeviceInvalidated}) {
    SCOPED_TRACE(static_cast<int>(status));
    const bool invalidated = status == detail::WASAPIRenderStatus::DeviceInvalidated;
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->prefill_status = status;
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

    CaptureCallback callback;
    EXPECT_EQ(driver.start(&callback), SessionGraphError::InternalError);
    EXPECT_FALSE(driver.isRunning());
    EXPECT_EQ(runtime->start_calls.load(), 0u);
    EXPECT_EQ(runtime->wait_calls.load(), 0u);
    EXPECT_EQ(callback.callback_count.load(), 0u);
    // An endpoint that vanished needs a new route; any other failure may be
    // retried on the route that is still initialized.
    EXPECT_EQ(driver.getTelemetry().route_outcome,
              invalidated ? AudioRouteRuntimeOutcome::OutputRouteUnavailable
                          : AudioRouteRuntimeOutcome::Healthy);
    runtime->prefill_status = detail::WASAPIRenderStatus::Ready;
    if (invalidated) {
      EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
      ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    }
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  }
}

TEST(WASAPIDriverTest, AFlushThatFailsAfterStopRequiresReinitialize) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->reset_status = detail::WASAPIRenderStatus::BackendFailure;
  WASAPIAudioDriver driver(std::move(fake));
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  // A stream that may still hold old audio must not be started again.
  EXPECT_EQ(driver.stop(), SessionGraphError::InternalError);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);

  runtime->reset_status = detail::WASAPIRenderStatus::Ready;
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, RouteStateCarriesACompleteLatencyBreakdownOnlyWhenTheEngineReportsOne) {
  {
    SCOPED_TRACE("reported");
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->buffer_frames = 960;
    runtime->stream_latency_frames = 480;
    WASAPIAudioDriver driver(std::move(fake));
    auto request = outputRequest();
    request.requested_buffer_size = 512;
    ASSERT_EQ(driver.initializeAudioOutput(request), SessionGraphError::OK);

    const auto latency = driver.getAudioIoRouteState().latency;
    EXPECT_TRUE(latency.complete);
    // The endpoint buffer the render thread keeps full, plus the engine's
    // figure for everything below it.
    EXPECT_EQ(latency.callback_buffer_frames, std::optional<uint32_t>{960u});
    EXPECT_EQ(latency.output_stream_frames, std::optional<uint32_t>{480u});
    EXPECT_EQ(latency.output_device_frames, std::optional<uint32_t>{0u});
    EXPECT_EQ(latency.output_safety_offset_frames, std::optional<uint32_t>{0u});
    EXPECT_EQ(latency.output_converter_frames, std::optional<uint32_t>{0u});
    EXPECT_EQ(latency.aggregate_or_audio_unit_frames, std::optional<uint32_t>{0u});
    EXPECT_FALSE(latency.input_device_frames.has_value());
    EXPECT_EQ(driver.getLatencySamples(), 1440u);
    EXPECT_TRUE(driver.getCapabilities().reports_hardware_latency);
  }
  {
    SCOPED_TRACE("not reported");
    auto fake = std::make_unique<FakeRenderRuntime>();
    WASAPIAudioDriver driver(std::move(fake));
    ASSERT_EQ(driver.initializeAudioOutput(outputRequest()), SessionGraphError::OK);

    // An engine that reports no figure leaves the latency unknown: the buffer
    // alone is not offered as the total.
    const auto latency = driver.getAudioIoRouteState().latency;
    EXPECT_FALSE(latency.complete);
    EXPECT_FALSE(latency.callback_buffer_frames.has_value());
    EXPECT_FALSE(latency.output_stream_frames.has_value());
    EXPECT_EQ(driver.getLatencySamples(), 0u);
    EXPECT_FALSE(driver.getCapabilities().reports_hardware_latency);
  }
}

TEST(WASAPIDriverTest, ALowLatencyStreamKeepsTwoEnginePeriodsQueuedNotTheWholeBuffer) {
  // A low-latency stream: a 128-frame engine period on a 1056-frame endpoint
  // buffer. Filling the buffer would be 22 ms of latency at 48 kHz; two
  // periods are 5.3 ms.
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 1056;
  runtime->engine_period_frames = 128;
  runtime->low_latency = true;
  runtime->stream_latency_frames = 96;
  // First wake: one period has played. Second: the queue is still at its
  // level. Third: the device ran dry.
  runtime->padding_sequence = {128, 256, 0};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  auto config = validConfig();
  config.buffer_size = 128;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);

  const auto state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.actual_buffer_size, 256u);
  EXPECT_EQ(state.latency.callback_buffer_frames, std::optional<uint32_t>{256u});
  EXPECT_EQ(driver.getLatencySamples(), 352u);
  EXPECT_EQ(driver.getConfig().buffer_size, 128u);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(runtime->prefill_target.load(), 256u);
  // Wake one tops the queue up by the period that played; wake two writes
  // nothing; wake three refills both periods in two blocks and counts the gap.
  ASSERT_EQ(callback.callback_count.load(), 3u);
  EXPECT_EQ(callback.blocks[0].frames, 128u);
  EXPECT_EQ(callback.blocks[0].position, 256u);
  EXPECT_EQ(callback.blocks[1].frames, 128u);
  EXPECT_EQ(callback.blocks[1].position, 384u);
  EXPECT_TRUE(callback.blocks[1].discontinuity);
  EXPECT_EQ(callback.blocks[2].frames, 128u);
  EXPECT_EQ(callback.blocks[2].position, 512u);
  EXPECT_FALSE(callback.blocks[2].discontinuity);
  EXPECT_EQ(runtime->acquire_calls.load(), 2u);
  EXPECT_EQ(runtime->acquired_frames.load(), 256u);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 1u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, AClassicStreamKeepsItsWholeBufferQueued) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 960;
  runtime->engine_period_frames = 480;
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake));
  auto config = validConfig();
  config.buffer_size = 512;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  EXPECT_EQ(driver.getAudioIoRouteState().actual_buffer_size, 960u);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(runtime->prefill_target.load(), 960u);
  EXPECT_EQ(runtime->acquired_frames.load(), 960u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

/// Runs `step` on a thread of its own and returns that thread's id.
template <typename Step> std::thread::id runOnNewThread(Step&& step) {
  std::thread::id id;
  std::thread thread([&id, &step] {
    id = std::this_thread::get_id();
    step();
  });
  thread.join();
  return id;
}

/// Destroys `driver` on a thread of its own and returns that thread's id. The
/// destruction must finish without the thread doing anything else: a thread
/// that cannot serve requests (a blocked message loop) must be able to do it.
/// A destruction that does not return aborts the process: the thread cannot
/// be abandoned while the driver it destroys still writes to test state.
template <typename Driver> std::thread::id destroyOnNewThread(std::unique_ptr<Driver> driver) {
  auto destroyed = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> finished = destroyed->get_future();
  std::thread thread([destroyed, owned = std::move(driver)]() mutable {
    owned.reset();
    destroyed->set_value(std::this_thread::get_id());
  });
  if (finished.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
    std::fprintf(stderr, "destroying the driver did not return within 10 s\n");
    std::fflush(stderr);
    std::abort();
  }
  thread.join();
  return finished.get();
}

/// The runtime's services were acquired, used and released on one thread
/// that is none of the callers' and not the render thread.
void expectOneOwnerThread(RuntimeThreadLog& log, std::initializer_list<std::thread::id> callers) {
  std::lock_guard<std::mutex> lock(log.mutex);
  const std::thread::id owner = log.initialize;
  ASSERT_NE(owner, std::thread::id{});
  EXPECT_EQ(log.last_cleanup, owner);
  EXPECT_EQ(log.destroyed, owner);
  for (const std::thread::id caller : log.service_calls) {
    EXPECT_EQ(caller, owner);
  }
  for (const std::thread::id caller : callers) {
    EXPECT_NE(caller, std::thread::id{});
    EXPECT_NE(caller, owner);
  }
  if (log.render != std::thread::id{}) {
    EXPECT_NE(log.render, owner);
  }
}

struct OwnedDriver {
  std::unique_ptr<WASAPIAudioDriver> driver;
  FakeRenderRuntime* runtime{nullptr};
};

OwnedDriver makeLoggedDriver(RuntimeThreadLog& log) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  OwnedDriver owned;
  owned.runtime = fake.get();
  owned.runtime->thread_log = &log;
  owned.driver =
      std::make_unique<WASAPIAudioDriver>(std::move(fake), owned.runtime->workerLauncher());
  return owned;
}

TEST(WASAPIDriverTest, ServicesLiveOnTheDriversOwnThreadWhicheverThreadsCallIt) {
  RuntimeThreadLog log;
  OwnedDriver owned;
  CaptureCallback callback;
  const std::thread::id a = runOnNewThread([&] {
    owned = makeLoggedDriver(log);
    owned.runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    EXPECT_EQ(owned.driver->initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(owned.driver->start(&callback), SessionGraphError::OK);
  });
  ASSERT_TRUE(owned.runtime->waitForBlockedWait());
  EXPECT_EQ(callback.callback_count.load(), 1u);
  const std::thread::id c =
      runOnNewThread([&] { EXPECT_EQ(owned.driver->stop(), SessionGraphError::OK); });
  const std::thread::id b = destroyOnNewThread(std::move(owned.driver));
  EXPECT_NE(log.render, std::thread::id{});
  expectOneOwnerThread(log, {a, b, c});
}

TEST(WASAPIDriverTest, AFailedInitializeReleasesOnTheOwnerThread) {
  RuntimeThreadLog log;
  OwnedDriver owned;
  const std::thread::id a = runOnNewThread([&] {
    owned = makeLoggedDriver(log);
    owned.runtime->initialize_result = SessionGraphError::NotReady;
    EXPECT_EQ(owned.driver->initialize(validConfig()), SessionGraphError::NotReady);
  });
  EXPECT_FALSE(owned.runtime->initialized);
  const std::thread::id b = destroyOnNewThread(std::move(owned.driver));
  expectOneOwnerThread(log, {a, b});
}

TEST(WASAPIDriverTest, AReinitializeReusesTheOwnerThread) {
  RuntimeThreadLog log;
  OwnedDriver owned;
  CaptureCallback callback;
  const std::thread::id a = runOnNewThread([&] {
    owned = makeLoggedDriver(log);
    EXPECT_EQ(owned.driver->initialize(validConfig()), SessionGraphError::OK);
  });
  // The second initialize releases the stream the first one opened.
  const std::thread::id c = runOnNewThread([&] {
    owned.runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    EXPECT_EQ(owned.driver->initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(owned.driver->start(&callback), SessionGraphError::OK);
  });
  EXPECT_EQ(owned.runtime->initialize_calls.load(), 2u);
  ASSERT_TRUE(owned.runtime->waitForBlockedWait());
  const std::thread::id d =
      runOnNewThread([&] { EXPECT_EQ(owned.driver->stop(), SessionGraphError::OK); });
  const std::thread::id b = destroyOnNewThread(std::move(owned.driver));
  expectOneOwnerThread(log, {a, b, c, d});
}

TEST(WASAPIDriverTest, AFailedStartRollsBackOnTheOwnerThread) {
  RuntimeThreadLog log;
  OwnedDriver owned;
  CaptureCallback callback;
  const std::thread::id a = runOnNewThread([&] {
    owned = makeLoggedDriver(log);
    EXPECT_EQ(owned.driver->initialize(validConfig()), SessionGraphError::OK);
  });
  owned.runtime->start_status = detail::WASAPIRenderStatus::BackendFailure;
  const std::thread::id c = runOnNewThread(
      [&] { EXPECT_EQ(owned.driver->start(&callback), SessionGraphError::InternalError); });
  EXPECT_EQ(owned.runtime->calls, (std::vector<std::string>{"prefill", "start", "stop", "reset"}));
  EXPECT_EQ(owned.runtime->enter_calls.load(), 0u);
  const std::thread::id b = destroyOnNewThread(std::move(owned.driver));
  expectOneOwnerThread(log, {a, b, c});
}

TEST(WASAPIDriverTest, AStopAfterATerminalRouteFailureReleasesOnTheOwnerThread) {
  RuntimeThreadLog log;
  OwnedDriver owned;
  CaptureCallback callback;
  const std::thread::id a = runOnNewThread([&] {
    owned = makeLoggedDriver(log);
    owned.runtime->resetWaits({detail::WASAPIRenderStatus::DeviceInvalidated});
    EXPECT_EQ(owned.driver->initialize(validConfig()), SessionGraphError::OK);
    EXPECT_EQ(owned.driver->start(&callback), SessionGraphError::OK);
  });
  waitUntilStopped(*owned.driver, *owned.runtime);
  EXPECT_EQ(owned.driver->getTelemetry().route_outcome,
            AudioRouteRuntimeOutcome::OutputRouteUnavailable);
  const std::thread::id c =
      runOnNewThread([&] { EXPECT_EQ(owned.driver->stop(), SessionGraphError::OK); });
  const std::thread::id b = destroyOnNewThread(std::move(owned.driver));
  EXPECT_NE(log.render, std::thread::id{});
  expectOneOwnerThread(log, {a, b, c});
}

TEST(WASAPIDriverTest, AStreamResolvedAtAnotherRateThanTheRequestIsRefusedBeforeAnyRender) {
  // The host's transport runs at the requested 48 kHz: a 32 kHz client stream
  // would play it at two thirds speed, whatever the engine converts it to.
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->mix_sample_rate = 44100;
  runtime->mutate_resolved = [](detail::WASAPIResolvedFormat& resolved) {
    resolved.sample_rate = 32000;
    resolved.format_shape.sample_rate = 32000;
    resolved.format_shape.average_bytes_per_second = 32000u * resolved.format_shape.block_align;
  };
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  EXPECT_EQ(driver.initialize(validConfig()), SessionGraphError::NotSupported);
  EXPECT_EQ(runtime->cleanup_calls.load(), 2u);
  EXPECT_FALSE(runtime->initialized);

  CaptureCallback callback;
  EXPECT_EQ(driver.start(&callback), SessionGraphError::NotReady);
  EXPECT_EQ(runtime->prefill_calls.load(), 0u);
  EXPECT_EQ(runtime->start_calls.load(), 0u);
  EXPECT_EQ(runtime->acquire_calls.load(), 0u);
  EXPECT_EQ(callback.callback_count.load(), 0u);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Inactive);

  // The same endpoint resolved at the requested rate opens, converted to its
  // mix rate, and reports the rate the stream runs at.
  runtime->mutate_resolved = {};
  ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
  EXPECT_EQ(driver.getConfig().sample_rate, 48000u);
  EXPECT_EQ(driver.getAudioIoRouteState().output_client_sample_rate, 48000u);
  EXPECT_EQ(driver.getAudioIoRouteState().output_physical_sample_rate, 44100u);
}

/// Every recordAudioCallback entry, in order.
class RecordingMonitor final : public IPerformanceMonitor {
public:
  struct Entry {
    uint64_t duration_us{0};
    uint64_t buffer_us{0};
    uint32_t active_clips{0};
    uint32_t sample_rate{0};
    uint32_t frames{0};
  };

  PerformanceMetrics getMetrics() const override {
    return {};
  }
  void resetUnderrunCount() override {}
  float getPeakCpuUsage() const override {
    return 0.0f;
  }
  void resetPeakCpuUsage() override {}
  std::vector<std::pair<float, uint32_t>> getCallbackTimingHistogram() const override {
    return {};
  }
  void recordAudioCallback(uint64_t callbackDurationUs, uint64_t bufferDurationUs,
                           uint32_t activeClips, uint32_t sampleRate,
                           uint32_t bufferSize) override {
    const uint32_t index = count.load(std::memory_order_relaxed);
    if (index < entries.size()) {
      entries[index] = {callbackDurationUs, bufferDurationUs, activeClips, sampleRate, bufferSize};
    }
    count.store(index + 1, std::memory_order_release);
  }
  void reportUnderrun() override {
    underruns.fetch_add(1, std::memory_order_acq_rel);
  }

  /// Read once the render thread is parked or joined.
  std::array<Entry, 16> entries{};
  std::atomic<uint32_t> count{0};
  std::atomic<uint32_t> underruns{0};
};

/// Counts its active-clip queries; can stall the fake clock inside one block.
class ClipCountingCallback final : public IAudioCallback {
public:
  void processAudio(const AudioProcessBlock& block) noexcept override {
    const uint32_t index = blocks.fetch_add(1, std::memory_order_acq_rel);
    if (clock != nullptr && index == spike_block) {
      clock->fetch_add(spike_ns, std::memory_order_acq_rel);
    }
    frames.fetch_add(block.num_frames, std::memory_order_acq_rel);
  }
  uint32_t activeClipCount() const noexcept override {
    clip_queries.fetch_add(1, std::memory_order_acq_rel);
    return 7;
  }

  std::atomic<uint64_t>* clock{nullptr};
  uint32_t spike_block{std::numeric_limits<uint32_t>::max()};
  uint64_t spike_ns{0};
  std::atomic<uint32_t> blocks{0};
  std::atomic<uint64_t> frames{0};
  mutable std::atomic<uint32_t> clip_queries{0};
};

/// A 480-frame endpoint buffer, rendered in blocks of at most 128 frames, on a
/// fake clock that advances 250 us per reading.
std::unique_ptr<FakeRenderRuntime> refillRuntime() {
  auto fake = std::make_unique<FakeRenderRuntime>();
  fake->buffer_frames = 480;
  fake->monotonic_step_ns.store(250'000ULL);
  return fake;
}

AudioDriverConfig refillConfig() {
  AudioDriverConfig config = validConfig();
  config.buffer_size = 128;
  return config;
}

TEST(WASAPIDriverTest, OneWakeIsOneMonitorEntryCarryingEveryFrameItRendered) {
  auto fake = refillRuntime();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(refillConfig()), SessionGraphError::OK);
  RecordingMonitor monitor;
  driver.setPerformanceMonitor(&monitor);

  ClipCountingCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  // 128 + 128 + 128 + 96 in one wake.
  EXPECT_EQ(callback.blocks.load(), 4u);
  EXPECT_EQ(callback.frames.load(), 480u);
  if (!detail::wasapiCallbackTimingCompiled()) {
    // Nothing reads the clip count, so the host is never asked for it.
    EXPECT_EQ(monitor.count.load(), 0u);
    EXPECT_EQ(callback.clip_queries.load(), 0u);
  } else {
    ASSERT_EQ(monitor.count.load(), 1u);
    const RecordingMonitor::Entry& entry = monitor.entries[0];
    EXPECT_EQ(entry.frames, 480u);
    EXPECT_EQ(entry.sample_rate, 48000u);
    EXPECT_EQ(entry.buffer_us, 10'000u);
    EXPECT_EQ(entry.duration_us, 250u);
    EXPECT_EQ(entry.active_clips, 7u);
    EXPECT_EQ(callback.clip_queries.load(), 1u);
  }
  EXPECT_EQ(monitor.underruns.load(), 0u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, WithoutAMonitorTheActiveClipCountIsNeverQueried) {
  auto fake = refillRuntime();
  auto* runtime = fake.get();
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(refillConfig()), SessionGraphError::OK);

  ClipCountingCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(callback.blocks.load(), 8u);
  EXPECT_EQ(callback.clip_queries.load(), 0u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, MonitorTotalsEqualTheFramesRenderedAcrossUnequalWakesAndASpike) {
  // Three wakes with 0, 100 and 300 frames still queued: 480, 380 and 180
  // frames in blocks of 128 + 128 + 128 + 96, 128 + 128 + 124 and 128 + 52.
  // The stream runs at 48 kHz on a 44.1 kHz endpoint, and the sixth block (in
  // the second wake) stalls 40 ms.
  auto fake = refillRuntime();
  auto* runtime = fake.get();
  runtime->mix_sample_rate = 44100;
  runtime->padding_sequence = {0, 100, 300};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  ASSERT_EQ(driver.initialize(refillConfig()), SessionGraphError::OK);
  ASSERT_TRUE(driver.getAudioIoRouteState().output_conversion_active);
  RecordingMonitor monitor;
  driver.setPerformanceMonitor(&monitor);

  ClipCountingCallback callback;
  callback.clock = &runtime->monotonic_ns;
  callback.spike_block = 5;
  callback.spike_ns = 40'000'000ULL;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(callback.blocks.load(), 9u);
  EXPECT_EQ(callback.frames.load(), 1040u);
  if (!detail::wasapiCallbackTimingCompiled()) {
    EXPECT_EQ(monitor.count.load(), 0u);
    EXPECT_EQ(callback.clip_queries.load(), 0u);
  } else {
    ASSERT_EQ(monitor.count.load(), 3u);
    constexpr std::array<uint32_t, 3> kFrames{480, 380, 180};
    // Durations of the frames at the client rate, 48 kHz.
    constexpr std::array<uint64_t, 3> kBufferUs{10'000, 7'916, 3'750};
    constexpr std::array<uint64_t, 3> kDurationUs{250, 40'250, 250};
    uint64_t recorded_frames = 0;
    for (size_t wake = 0; wake < kFrames.size(); ++wake) {
      SCOPED_TRACE(wake);
      const RecordingMonitor::Entry& entry = monitor.entries[wake];
      EXPECT_EQ(entry.frames, kFrames[wake]);
      EXPECT_EQ(entry.sample_rate, 48000u);
      EXPECT_EQ(entry.buffer_us, kBufferUs[wake]);
      EXPECT_EQ(entry.duration_us, kDurationUs[wake]);
      recorded_frames += entry.frames;
    }
    EXPECT_EQ(recorded_frames, callback.frames.load());
    EXPECT_EQ(callback.clip_queries.load(), 3u);
  }
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, HostTimeFollowsTheDeviceClockAfterAStarvedBuffer) {
  constexpr uint64_t kMs = 1'000'000ULL;
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 960;
  runtime->engine_period_frames = 480;
  runtime->clock_valid = true;
  // Wakes at 10, 20, 70 and 80 ms, each refilled 1 ms later. 960 frames of
  // silence are queued first and the first two wakes add 480 each, so 1920 are
  // written when the third finds the queue empty. The device clock then stands
  // 960 frames beyond them.
  runtime->monotonic_steps = {10 * kMs, 1 * kMs, 9 * kMs, 1 * kMs,
                              49 * kMs, 1 * kMs, 9 * kMs, 1 * kMs};
  runtime->padding_sequence = {480, 480, 0, 480};
  runtime->clock_sequence = {{480, 10 * kMs}, {960, 20 * kMs}, {2880, 70 * kMs}, {3360, 80 * kMs}};
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  auto config = validConfig();
  config.buffer_size = 960;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  ASSERT_EQ(callback.callback_count.load(), 4u);
  EXPECT_EQ(callback.blocks[1].position, 1440u);
  EXPECT_EQ(callback.blocks[1].host_time, 30 * kMs);
  EXPECT_FALSE(callback.blocks[1].discontinuity);
  // The block after the gap starts where the device is now.
  EXPECT_TRUE(callback.blocks[2].discontinuity);
  EXPECT_EQ(callback.blocks[2].position, 2880u);
  EXPECT_EQ(callback.blocks[2].host_time, 70 * kMs);
  // The next one follows it without a gap: 480 frames ahead of the clock.
  EXPECT_FALSE(callback.blocks[3].discontinuity);
  EXPECT_EQ(callback.blocks[3].position, 3840u);
  EXPECT_EQ(callback.blocks[3].host_time, 90 * kMs);
  EXPECT_EQ(driver.getTelemetry().output_discontinuities, 1u);

  // The re-base moves the position, not the count of frames handed over.
  EXPECT_EQ(driver.getDeviceStreamState().rendered_frames, 2400u);
  std::array<AudioDeviceWakeRecord, 8> records{};
  ASSERT_EQ(driver.readDeviceWakeRecords(records.data(), records.size()), 4u);
  for (size_t index = 0; index < 4; ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(records[index].discontinuity, index == 2);
  }
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, ALateWakeIsReportedLateAndIsNotHostLoad) {
  constexpr uint64_t kMs = 1'000'000ULL;
  constexpr uint64_t kStep = 250'000ULL;
  const bool timing = detail::wasapiCallbackTimingCompiled();
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 960;
  runtime->engine_period_frames = 480;
  runtime->configured_padding = 480;
  // Every wake takes 250 us per later reading: two around the render when it
  // is timed, and the one after the release. The third wake comes 35 ms after
  // the second, the others one 10 ms period apart.
  const uint64_t readings_after_wake = timing ? 3 : 1;
  for (const uint64_t spacing : {10 * kMs, 10 * kMs, 35 * kMs, 10 * kMs}) {
    runtime->monotonic_steps.push_back(spacing - readings_after_wake * kStep);
    runtime->monotonic_steps.insert(runtime->monotonic_steps.end(),
                                    static_cast<size_t>(readings_after_wake), kStep);
  }
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  auto config = validConfig();
  config.buffer_size = 480;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  RecordingMonitor monitor;
  driver.setPerformanceMonitor(&monitor);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());

  std::array<AudioDeviceWakeRecord, 8> records{};
  ASSERT_EQ(driver.readDeviceWakeRecords(records.data(), records.size()), 4u);
  for (size_t index = 0; index < 4; ++index) {
    SCOPED_TRACE(index);
    const AudioDeviceWakeRecord& record = records[index];
    EXPECT_EQ(record.sequence, index + 1);
    EXPECT_EQ(record.late, index == 2);
    EXPECT_EQ(record.lateness_ns, index == 2 ? 25 * kMs : 0u);
    EXPECT_EQ(record.wake_to_release_ns, readings_after_wake * kStep);
    EXPECT_EQ(record.queued_frames, 480u);
    EXPECT_EQ(record.written_frames, 480u);
    EXPECT_FALSE(record.discontinuity);
  }
  const AudioDeviceStreamState state = driver.getDeviceStreamState();
  EXPECT_TRUE(state.supported);
  EXPECT_EQ(state.wake_count, 4u);
  EXPECT_EQ(state.late_wake_count, 1u);
  EXPECT_EQ(state.rendered_frames, 1920u);
  EXPECT_EQ(state.device_period_frames, 480u);

  if (!timing) {
    EXPECT_EQ(monitor.count.load(), 0u);
  } else {
    ASSERT_EQ(monitor.count.load(), 4u);
    EXPECT_EQ(monitor.entries[2].duration_us, 250u);
    EXPECT_EQ(monitor.entries[2].duration_us, monitor.entries[1].duration_us);
  }
  EXPECT_EQ(monitor.underruns.load(), 0u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, AWakeWithNothingToWriteIsStillRecorded) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  // A low-latency stream keeps two 128-frame periods queued in a longer
  // buffer. No frames from the wait, a full buffer, a queue at its level, and
  // then one period to write.
  runtime->buffer_frames = 1056;
  runtime->engine_period_frames = 128;
  runtime->low_latency = true;
  runtime->padding_sequence = {1056, 256, 128};
  runtime->resetWaits({detail::WASAPIRenderStatus::NoFrames, detail::WASAPIRenderStatus::Ready,
                       detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  auto config = validConfig();
  config.buffer_size = 128;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  std::array<AudioDeviceWakeRecord, 8> records{};
  ASSERT_EQ(driver.readDeviceWakeRecords(records.data(), records.size()), 4u);
  constexpr std::array<uint32_t, 4> kQueued{1056, 1056, 256, 128};
  constexpr std::array<uint32_t, 4> kWritten{0, 0, 0, 128};
  for (size_t index = 0; index < 4; ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(records[index].queued_frames, kQueued[index]);
    EXPECT_EQ(records[index].written_frames, kWritten[index]);
    EXPECT_EQ(records[index].wake_to_release_ns != 0, index == 3);
  }
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, RenderThreadSchedulingIsReported) {
  for (const bool realtime : {true, false}) {
    SCOPED_TRACE(realtime);
    auto fake = std::make_unique<FakeRenderRuntime>();
    auto* runtime = fake.get();
    runtime->enter_render_thread_result = realtime;
    runtime->resetWaits({detail::WASAPIRenderStatus::Ready});
    WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
    ASSERT_EQ(driver.initialize(validConfig()), SessionGraphError::OK);
    EXPECT_TRUE(driver.getDeviceStreamState().supported);
    EXPECT_EQ(driver.getDeviceStreamState().scheduling, AudioRenderThreadScheduling::Unknown);

    CaptureCallback callback;
    ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
    ASSERT_TRUE(runtime->waitForBlockedWait());
    EXPECT_EQ(driver.getDeviceStreamState().scheduling, realtime
                                                            ? AudioRenderThreadScheduling::Realtime
                                                            : AudioRenderThreadScheduling::Normal);
    EXPECT_EQ(driver.stop(), SessionGraphError::OK);
  }
}

TEST(WASAPIDriverTest, AFrozenDeviceClockIsReportedAsNotAdvancing) {
  auto fake = std::make_unique<FakeRenderRuntime>();
  auto* runtime = fake.get();
  runtime->buffer_frames = 960;
  runtime->engine_period_frames = 480;
  runtime->configured_padding = 480;
  // Two readings per wake: one wake every 10 ms. The clock moves once and then
  // stays at 960 frames.
  runtime->monotonic_step_ns.store(5'000'000ULL);
  runtime->clock_valid = true;
  runtime->clock_sequence = {{480, 5'000'000ULL}};
  runtime->clock_played_frames = 960;
  runtime->clock_time_ns = 15'000'000ULL;
  runtime->resetWaits({detail::WASAPIRenderStatus::Ready, detail::WASAPIRenderStatus::Ready});
  WASAPIAudioDriver driver(std::move(fake), runtime->workerLauncher());
  auto config = validConfig();
  config.buffer_size = 480;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);

  CaptureCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(driver.getDeviceStreamState().progress, AudioStreamProgress::Advancing);

  // 990 ms of wakes on a still clock are within the grace time.
  runtime->addWakes(99, detail::WASAPIRenderStatus::Ready);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  EXPECT_EQ(driver.getDeviceStreamState().progress, AudioStreamProgress::Advancing);

  runtime->addWakes(20, detail::WASAPIRenderStatus::Ready);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  AudioDeviceStreamState state = driver.getDeviceStreamState();
  EXPECT_EQ(state.progress, AudioStreamProgress::NotAdvancing);
  EXPECT_EQ(state.not_advancing_count, 1u);
  EXPECT_TRUE(state.device_clock_valid);
  EXPECT_EQ(state.device_clock_frames, 960u);
  // A report only: the route is healthy and every wake is still rendered.
  EXPECT_TRUE(driver.isRunning());
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(driver.getAudioIoRouteState().state, AudioRouteState::Running);
  EXPECT_EQ(callback.callback_count.load(), 121u);

  runtime->clock_played_frames = 1440;
  runtime->addWakes(1, detail::WASAPIRenderStatus::Ready);
  ASSERT_TRUE(runtime->waitForBlockedWait());
  state = driver.getDeviceStreamState();
  EXPECT_EQ(state.progress, AudioStreamProgress::Advancing);
  EXPECT_EQ(state.not_advancing_count, 1u);
  EXPECT_EQ(state.device_clock_frames, 1440u);
  EXPECT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(WASAPIDriverTest, RealRuntimeRenderThreadRaisesItsPriorityAndRestoresIt) {
  auto runtime = detail::createWASAPIRenderRuntime();
  int baseline = THREAD_PRIORITY_ERROR_RETURN;
  int after = THREAD_PRIORITY_ERROR_RETURN;
  bool raised = false;
  std::thread worker([&] {
    baseline = GetThreadPriority(GetCurrentThread());
    raised = runtime->enterRenderThread();
    runtime->leaveRenderThread();
    after = GetThreadPriority(GetCurrentThread());
  });
  worker.join();
  // The scheduler service may be missing (it is a stub under Wine); the
  // thread's own priority is then what the hook reports.
  EXPECT_TRUE(raised);
  ASSERT_NE(baseline, THREAD_PRIORITY_ERROR_RETURN);
  EXPECT_EQ(after, baseline);
}

TEST(WASAPIDriverTest, RealRuntimeRenderThreadFlushesDenormalsAndRestoresTheThread) {
#if ORPHEUS_TEST_HAS_MXCSR
  constexpr unsigned int kFlushBits = 0x8040u;
  auto runtime = detail::createWASAPIRenderRuntime();
  unsigned int baseline = 0;
  unsigned int during = 0;
  unsigned int after = 0;
  float denormal_product = 1.0f;
  std::thread worker([&] {
    // Start from a thread that keeps denormals, whatever it inherited.
    _mm_setcsr(_mm_getcsr() & ~kFlushBits);
    baseline = _mm_getcsr();
    runtime->enterRenderThread();
    during = _mm_getcsr();
    volatile float tiny = 1.0e-38f;
    volatile float scale = 1.0e-3f;
    denormal_product = tiny * scale;
    runtime->leaveRenderThread();
    after = _mm_getcsr();
  });
  worker.join();
  EXPECT_EQ(during & kFlushBits, kFlushBits);
  // 1e-41 is below the smallest normal float: it is flushed to zero.
  EXPECT_EQ(denormal_product, 0.0f);
  // The six low bits are sticky exception flags, which the arithmetic above
  // and the system calls around it may set; the control bits are restored.
  constexpr unsigned int kStickyFlags = 0x3fu;
  EXPECT_EQ(after & ~kStickyFlags, baseline & ~kStickyFlags);
#else
  GTEST_SKIP() << "no MXCSR on this architecture";
#endif
}

class BoundedBlockCallback final : public IAudioCallback {
public:
  void processAudio(const AudioProcessBlock& block) noexcept override {
    const uint32_t largest = max_frames.load(std::memory_order_relaxed);
    if (block.num_frames > largest) {
      max_frames.store(block.num_frames, std::memory_order_release);
    }
    if (next_position != 0 && block.device_sample_position != next_position) {
      position_breaks.fetch_add(1, std::memory_order_acq_rel);
    }
    if (block.device_sample_position == 0) {
      zero_positions.fetch_add(1, std::memory_order_acq_rel);
    }
    if (block.host_time_nanoseconds != 0) {
      host_times.fetch_add(1, std::memory_order_acq_rel);
    }
    next_position = block.device_sample_position + block.num_frames;
    blocks.fetch_add(1, std::memory_order_acq_rel);
  }

  uint64_t next_position{0};
  std::atomic<uint32_t> blocks{0};
  std::atomic<uint32_t> max_frames{0};
  std::atomic<uint32_t> position_breaks{0};
  std::atomic<uint32_t> zero_positions{0};
  std::atomic<uint32_t> host_times{0};
};

bool hasStereoDefaultRenderEndpoint() {
  bool has_default_endpoint = false;
  for (const auto& device : createAudioDriverManager()->enumerateDevices()) {
    has_default_endpoint =
        has_default_endpoint ||
        (device.driverType == "WASAPI" && device.isDefaultDevice && device.maxChannels >= 2);
  }
  return has_default_endpoint;
}

/// Whether anything in the process keeps a multithreaded apartment alive, seen
/// from a fresh thread that has not joined one: such a thread is in the
/// implicit apartment exactly while one exists.
bool processHasMultithreadedApartment() {
  bool present = false;
  std::thread probe([&present] {
    APTTYPE type{};
    APTTYPEQUALIFIER qualifier{};
    present = CoGetApartmentType(&type, &qualifier) == S_OK && type == APTTYPE_MTA;
  });
  probe.join();
  return present;
}

TEST(WASAPIDriverTest, RealDefaultEndpointRendersBoundedBlocksAndRestartsCleanly) {
  // Renders silence on the machine's default render endpoint. A machine with
  // no stereo-capable default endpoint (a hosted build runner) has nothing to
  // open.
  constexpr uint32_t kRequestedFrames = 256;
  if (!hasStereoDefaultRenderEndpoint()) {
    GTEST_SKIP() << "no stereo-capable default render endpoint on this machine";
  }

  auto driver = createWASAPIAudioDriver();
  AudioOutputRouteRequest request;
  request.output_channel_map = {0, 1};
  request.requested_sample_rate = 48000;
  request.requested_buffer_size = kRequestedFrames;
  ASSERT_EQ(driver->initializeAudioOutput(request), SessionGraphError::OK);
  const auto opened = driver->getAudioIoRouteState();
  EXPECT_EQ(opened.state, AudioRouteState::Inactive);
  EXPECT_FALSE(opened.active_output_device_id.empty());
  EXPECT_GT(opened.actual_buffer_size, 0u);
  EXPECT_GE(opened.output_client_format_channels, 2u);
  EXPECT_LE(driver->getConfig().buffer_size, kRequestedFrames);
  std::printf("  endpoint buffer %u frames, callback block <= %u, latency %s (%u frames), "
              "conversion %s\n",
              opened.actual_buffer_size, static_cast<unsigned>(driver->getConfig().buffer_size),
              opened.latency.complete ? "complete" : "incomplete", driver->getLatencySamples(),
              opened.output_conversion_active ? "on" : "off");

  for (int run = 0; run < 2; ++run) {
    SCOPED_TRACE(run);
    BoundedBlockCallback callback;
    ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (callback.blocks.load(std::memory_order_acquire) < 16 &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::Running);
    EXPECT_EQ(driver->stop(), SessionGraphError::OK);
    EXPECT_GE(callback.blocks.load(), 16u);
    EXPECT_LE(callback.max_frames.load(), kRequestedFrames);
    // Positions count frames written, the queued silence included: they never
    // start at zero and never jump.
    EXPECT_EQ(callback.position_breaks.load(), 0u);
    EXPECT_EQ(callback.zero_positions.load(), 0u);
    std::printf("  run %d: %u blocks, largest %u frames, %u with a host time\n", run,
                callback.blocks.load(), callback.max_frames.load(), callback.host_times.load());
    EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::Inactive);
    EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  }
}

TEST(WASAPIDriverTest, RealDefaultEndpointReleasesItsServicesWhereItAcquiredThem) {
  // The driver is created and opened on one thread, started and stopped on a
  // second and destroyed on a third, twice in one process. A diagnostic
  // (assert-enabled) build checks inside the runtime that every service is
  // released on the thread that acquired it. The multithreaded apartment the
  // stream held must be gone once the driver is.
  constexpr uint32_t kRequestedFrames = 256;
  if (!hasStereoDefaultRenderEndpoint()) {
    GTEST_SKIP() << "no stereo-capable default render endpoint on this machine";
  }
  const bool apartment_before = processHasMultithreadedApartment();
  if (apartment_before) {
    std::printf("  the process already holds a multithreaded apartment; its release by the "
                "driver is not observable here\n");
  }

  AudioOutputRouteRequest request;
  request.output_channel_map = {0, 1};
  request.requested_sample_rate = 48000;
  request.requested_buffer_size = kRequestedFrames;
  for (int round = 0; round < 2; ++round) {
    SCOPED_TRACE(round);
    std::unique_ptr<IAudioDriver> driver;
    runOnNewThread([&driver, &request] {
      driver = createWASAPIAudioDriver();
      EXPECT_EQ(driver->initializeAudioOutput(request), SessionGraphError::OK);
    });
    ASSERT_NE(driver, nullptr);
    ASSERT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::Inactive);
    EXPECT_TRUE(processHasMultithreadedApartment());

    BoundedBlockCallback callback;
    runOnNewThread([&driver, &callback] {
      ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (callback.blocks.load(std::memory_order_acquire) < 16 &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      EXPECT_EQ(driver->stop(), SessionGraphError::OK);
    });
    EXPECT_GE(callback.blocks.load(), 16u);
    EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);

    EXPECT_NE(destroyOnNewThread(std::move(driver)), std::thread::id{});
    if (!apartment_before) {
      EXPECT_FALSE(processHasMultithreadedApartment());
    }
  }
}

} // namespace
} // namespace orpheus

#endif
