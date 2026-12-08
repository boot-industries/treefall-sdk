// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "asio_driver.h"

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>

#include <gtest/gtest.h>

#include "../support/rt_guard.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace orpheus {
namespace {

constexpr char kClsidA[] = "{11111111-2222-3333-4444-555555555555}";
constexpr char kClsidB[] = "{AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}";
constexpr char kClsidC[] = "{12345678-1234-1234-1234-123456789ABC}";

std::string idOf(const char* clsid) {
  return std::string("asio:") + clsid;
}

size_t bytesOf(long sample_type) {
  switch (sample_type) {
  case ASIOSTInt16LSB:
    return 2;
  case ASIOSTInt24LSB:
    return 3;
  case ASIOSTFloat64LSB:
    return 8;
  default:
    return 4;
  }
}

/// What a fake driver reports and how it misbehaves. Tests edit it before the
/// driver is opened (or between control calls).
struct FakeDriverSpec {
  std::vector<long> channel_types = std::vector<long>(8, ASIOSTFloat32LSB);
  std::set<uint32_t> rates = {44100, 48000, 96000};
  double current_rate = 48000.0;
  bool adopt_different_rate = false;
  double adopted_rate = 44100.0;
  long buffer_min = 64;
  long buffer_max = 2048;
  long buffer_preferred = 512;
  long buffer_granularity = -1;
  long input_latency = 64;
  long output_latency = 700;
  ASIOError latency_error = ASE_OK;
  bool output_ready_supported = true;
  bool init_succeeds = true;
  std::string init_message;
  HRESULT create_result = S_OK;
  ASIOError set_rate_error = ASE_OK;
  ASIOError create_buffers_error = ASE_OK;
  ASIOError start_error = ASE_OK;
  ASIOError stop_error = ASE_OK;
  bool use_window_timer = false;
  /// When set, every output channel carries this name (raw ANSI bytes).
  std::string channel_name;
};

/// Everything a fake driver records; shared so it outlives the COM object.
struct FakeState {
  std::mutex mutex;
  FakeDriverSpec spec;
  std::vector<std::thread::id> control_threads;
  std::atomic<int> init_calls{0};
  std::atomic<int> start_calls{0};
  std::atomic<int> stop_calls{0};
  std::atomic<int> dispose_calls{0};
  std::atomic<int> create_buffers_calls{0};
  std::atomic<int> set_rate_calls{0};
  std::atomic<int> output_ready_calls{0};
  std::atomic<int> destroyed{0};
  std::atomic<bool> timer_fired{false};
  std::atomic<int> apartment_type{-100};
  ASIOCallbacks* callbacks = nullptr;
  std::vector<ASIOBufferInfo> requested;
  long buffer_size = 0;
  std::vector<long> requested_types;
  /// buffers[channel slot][double-buffer index]; kept alive after dispose so
  /// tests can inspect what the driver wrote.
  std::vector<std::array<std::vector<std::byte>, 2>> buffers;
  double rate = 0.0;

  /// Test gates: while a gate is closed, the fake driver call that reaches it
  /// parks until the gate opens.
  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool init_gate_closed = false;
  bool output_ready_gate_closed = false;
  std::atomic<int> init_parked{0};
  std::atomic<int> output_ready_parked{0};
  /// Set when start() found a non-zero byte in a driver buffer.
  std::atomic<bool> start_saw_audio{false};

  void setGate(bool& gate, bool closed) {
    {
      std::lock_guard<std::mutex> lock(gate_mutex);
      gate = closed;
    }
    gate_cv.notify_all();
  }

  void parkWhileClosed(const bool& gate, std::atomic<int>& parked) {
    std::unique_lock<std::mutex> lock(gate_mutex);
    if (!gate) {
      return;
    }
    ++parked;
    gate_cv.wait(lock, [&gate] { return !gate; });
  }

  void openGates() {
    setGate(init_gate_closed, false);
    setGate(output_ready_gate_closed, false);
  }

  void recordControlThread() {
    std::lock_guard<std::mutex> lock(mutex);
    control_threads.push_back(std::this_thread::get_id());
  }
};

LRESULT CALLBACK fakeWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_TIMER) {
    auto* state = reinterpret_cast<FakeState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (state != nullptr) {
      state->timer_fired.store(true);
    }
    KillTimer(window, 1);
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

class FakeASIO final : public IASIO {
public:
  explicit FakeASIO(std::shared_ptr<FakeState> state) : state_(std::move(state)) {}

  ~FakeASIO() {
    if (window_ != nullptr) {
      DestroyWindow(window_);
    }
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override {
    *object = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override {
    return ++references_;
  }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = --references_;
    if (remaining == 0) {
      state_->recordControlThread();
      std::shared_ptr<FakeState> state = state_;
      delete this;
      ++state->destroyed;
    }
    return remaining;
  }

  ASIOBool init(void*) override {
    state_->recordControlThread();
    ++state_->init_calls;
    state_->parkWhileClosed(state_->init_gate_closed, state_->init_parked);
    APTTYPE type = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
    if (SUCCEEDED(CoGetApartmentType(&type, &qualifier))) {
      state_->apartment_type.store(static_cast<int>(type));
    }
    if (!state_->spec.init_succeeds) {
      return ASIOFalse;
    }
    if (state_->spec.use_window_timer) {
      WNDCLASSW window_class = {};
      window_class.lpfnWndProc = &fakeWindowProc;
      window_class.hInstance = GetModuleHandleW(nullptr);
      window_class.lpszClassName = L"OrpheusAsioFakeDriverWindow";
      RegisterClassW(&window_class);
      window_ = CreateWindowExW(0, window_class.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                nullptr, window_class.hInstance, nullptr);
      SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state_.get()));
      SetTimer(window_, 1, 10, nullptr);
    }
    return ASIOTrue;
  }
  void getDriverName(char* name) override {
    std::snprintf(name, 32, "Fake");
  }
  long getDriverVersion() override {
    return 1;
  }
  void getErrorMessage(char* text) override {
    std::snprintf(text, 124, "%s", state_->spec.init_message.c_str());
  }
  ASIOError start() override {
    state_->recordControlThread();
    ++state_->start_calls;
    for (const auto& pair : state_->buffers) {
      for (const auto& half : pair) {
        if (std::any_of(half.begin(), half.end(),
                        [](std::byte value) { return value != std::byte{0}; })) {
          state_->start_saw_audio.store(true);
        }
      }
    }
    return state_->spec.start_error;
  }
  ASIOError stop() override {
    state_->recordControlThread();
    ++state_->stop_calls;
    return state_->spec.stop_error;
  }
  ASIOError getChannels(long* inputs, long* outputs) override {
    *inputs = 0;
    *outputs = static_cast<long>(state_->spec.channel_types.size());
    return ASE_OK;
  }
  ASIOError getLatencies(long* input, long* output) override {
    if (state_->spec.latency_error != ASE_OK) {
      return state_->spec.latency_error;
    }
    *input = state_->spec.input_latency;
    *output = state_->spec.output_latency;
    return ASE_OK;
  }
  ASIOError getBufferSize(long* minimum, long* maximum, long* preferred,
                          long* granularity) override {
    *minimum = state_->spec.buffer_min;
    *maximum = state_->spec.buffer_max;
    *preferred = state_->spec.buffer_preferred;
    *granularity = state_->spec.buffer_granularity;
    return ASE_OK;
  }
  ASIOError canSampleRate(ASIOSampleRate rate) override {
    return state_->spec.rates.count(static_cast<uint32_t>(std::llround(rate))) != 0 ? ASE_OK
                                                                                    : ASE_NoClock;
  }
  ASIOError getSampleRate(ASIOSampleRate* rate) override {
    *rate =
        state_->spec.adopt_different_rate ? state_->spec.adopted_rate : state_->spec.current_rate;
    return ASE_OK;
  }
  ASIOError setSampleRate(ASIOSampleRate rate) override {
    ++state_->set_rate_calls;
    if (state_->spec.set_rate_error != ASE_OK) {
      return state_->spec.set_rate_error;
    }
    state_->spec.current_rate = rate;
    state_->rate = rate;
    return ASE_OK;
  }
  ASIOError getClockSources(ASIOClockSource*, long*) override {
    return ASE_NotPresent;
  }
  ASIOError setClockSource(long) override {
    return ASE_NotPresent;
  }
  ASIOError getSamplePosition(ASIOSamples*, ASIOTimeStamp*) override {
    return ASE_SPNotAdvancing;
  }
  ASIOError getChannelInfo(ASIOChannelInfo* info) override {
    const auto channel = static_cast<size_t>(info->channel);
    if (info->isInput != ASIOFalse || info->channel < 0 ||
        channel >= state_->spec.channel_types.size()) {
      return ASE_InvalidParameter;
    }
    info->isActive = ASIOFalse;
    info->channelGroup = 0;
    info->type = state_->spec.channel_types[channel];
    if (!state_->spec.channel_name.empty()) {
      std::snprintf(info->name, sizeof(info->name), "%s", state_->spec.channel_name.c_str());
    } else {
      std::snprintf(info->name, sizeof(info->name), "Out %zu", channel + 1);
    }
    return ASE_OK;
  }
  ASIOError createBuffers(ASIOBufferInfo* infos, long count, long size,
                          ASIOCallbacks* callbacks) override {
    state_->recordControlThread();
    ++state_->create_buffers_calls;
    if (state_->spec.create_buffers_error != ASE_OK) {
      return state_->spec.create_buffers_error;
    }
    state_->callbacks = callbacks;
    state_->buffer_size = size;
    state_->requested.assign(infos, infos + count);
    state_->requested_types.clear();
    state_->buffers.assign(static_cast<size_t>(count), {});
    for (long slot = 0; slot < count; ++slot) {
      const long type = state_->spec.channel_types[static_cast<size_t>(infos[slot].channelNum)];
      state_->requested_types.push_back(type);
      auto& pair = state_->buffers[static_cast<size_t>(slot)];
      for (size_t index = 0; index < 2; ++index) {
        pair[index].assign(static_cast<size_t>(size) * bytesOf(type), std::byte{0x5a});
        infos[slot].buffers[index] = pair[index].data();
      }
    }
    return ASE_OK;
  }
  ASIOError disposeBuffers() override {
    state_->recordControlThread();
    ++state_->dispose_calls;
    return ASE_OK;
  }
  ASIOError controlPanel() override {
    return ASE_NotPresent;
  }
  ASIOError future(long, void*) override {
    return ASE_NotPresent;
  }
  ASIOError outputReady() override {
    ++state_->output_ready_calls;
    state_->parkWhileClosed(state_->output_ready_gate_closed, state_->output_ready_parked);
    return state_->spec.output_ready_supported ? ASE_OK : ASE_NotPresent;
  }

private:
  std::shared_ptr<FakeState> state_;
  std::atomic<ULONG> references_{1};
  HWND window_{nullptr};
};

class FakeBackend final : public detail::IASIOHostBackend {
public:
  std::shared_ptr<FakeState> add(const std::string& name, const char* clsid) {
    auto state = std::make_shared<FakeState>();
    std::lock_guard<std::mutex> lock(mutex_);
    detail::ASIODriverEntry entry;
    entry.name = name;
    entry.clsid = clsid;
    entries_.push_back(entry);
    states_[clsid] = state;
    return state;
  }

  std::vector<detail::ASIODriverEntry> installedDrivers() override {
    if (list_throws.load()) {
      throw std::runtime_error("registry unreadable");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_;
  }

  HRESULT createDriver(const detail::ASIODriverEntry& entry, IASIO*& driver) override {
    std::shared_ptr<FakeState> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++create_calls_[entry.clsid];
      state = states_[entry.clsid];
    }
    driver = nullptr;
    if (FAILED(state->spec.create_result)) {
      return state->spec.create_result;
    }
    driver = new FakeASIO(state);
    return S_OK;
  }

  void* systemHandle() noexcept override {
    return nullptr;
  }

  std::atomic<bool> list_throws{false};

  int createCalls(const char* clsid) {
    std::lock_guard<std::mutex> lock(mutex_);
    return create_calls_[clsid];
  }

private:
  std::mutex mutex_;
  std::vector<detail::ASIODriverEntry> entries_;
  std::map<std::string, std::shared_ptr<FakeState>> states_;
  std::map<std::string, int> create_calls_;
};

struct BlockRecord {
  uint32_t frames = 0;
  uint16_t channels = 0;
  uint64_t position = 0;
  uint64_t host_ns = 0;
  bool discontinuity = false;
};

/// Host callback that records every block and optionally fills the outputs.
class RecordingCallback final : public IAudioCallback {
public:
  RecordingCallback() {
    blocks.reserve(512);
  }

  void processAudio(const AudioProcessBlock& block) noexcept override {
    if (blocks.size() < blocks.capacity()) {
      blocks.push_back({block.num_frames, block.num_output_channels, block.device_sample_position,
                        block.host_time_nanoseconds, block.discontinuity});
    }
    if (fill) {
      fill(block);
    }
    ++calls;
  }

  std::vector<BlockRecord> blocks;
  std::function<void(const AudioProcessBlock&)> fill;
  int calls = 0;
};

void drive(FakeState& state, long index = 0, ASIOTime* time_info = nullptr) {
  ASSERT_NE(state.callbacks, nullptr);
  if (time_info != nullptr) {
    state.callbacks->bufferSwitchTimeInfo(time_info, index, ASIOTrue);
  } else {
    state.callbacks->bufferSwitch(index, ASIOTrue);
  }
}

ASIOTime validTime(uint64_t position) {
  ASIOTime time_info = {};
  time_info.timeInfo.flags = kSystemTimeValid | kSamplePositionValid;
  time_info.timeInfo.samplePosition.hi = static_cast<unsigned long>(position >> 32);
  time_info.timeInfo.samplePosition.lo = static_cast<unsigned long>(position & 0xffffffffu);
  return time_info;
}

class ASIODriverTest : public ::testing::Test {
protected:
  void SetUp() override {
    backend_ = std::make_shared<FakeBackend>();
    state_ = backend_->add("Fake ASIO", kClsidA);
    detail::setASIOBackendForTesting(backend_);
  }
  void TearDown() override {
    detail::setASIOBackendForTesting(nullptr);
  }

  std::unique_ptr<ASIOAudioDriver> makeDriver() {
    return std::make_unique<ASIOAudioDriver>(backend_);
  }

  AudioOutputRouteRequest request(std::vector<uint16_t> map = {0, 1}, uint32_t rate = 48000,
                                  uint32_t buffer = 256, const char* clsid = kClsidA) {
    AudioOutputRouteRequest value;
    value.output_device_id = idOf(clsid);
    value.output_channel_map = std::move(map);
    value.requested_sample_rate = rate;
    value.requested_buffer_size = buffer;
    return value;
  }

  std::shared_ptr<FakeBackend> backend_;
  std::shared_ptr<FakeState> state_;
};

// --- Buffer size resolution --------------------------------------------------

TEST(ASIOBufferSizeTest, PowerOfTwoRangesPickTheNearestSizeAndTieToTheLarger) {
  const detail::ASIOBufferRange range{64, 2048, 512, -1};
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 256), 256u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 100), 128u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 96), 128u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 1), 64u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 5000), 2048u);
}

TEST(ASIOBufferSizeTest, SteppedRangesStayOnTheGranularity) {
  const detail::ASIOBufferRange range{32, 512, 128, 32};
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 100), 96u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 112), 128u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 10), 32u);
  EXPECT_EQ(detail::resolveASIOBufferSize(range, 4096), 512u);
}

TEST(ASIOBufferSizeTest, FixedAndInvalidRanges) {
  EXPECT_EQ(detail::resolveASIOBufferSize({256, 256, 256, 0}, 64), 256u);
  EXPECT_EQ(detail::resolveASIOBufferSize({128, 1024, 256, 0}, 300), 256u);
  EXPECT_EQ(detail::resolveASIOBufferSize({128, 1024, 256, 0}, 700), 1024u);
  EXPECT_EQ(detail::resolveASIOBufferSize({0, 512, 256, -1}, 256), 0u);
  EXPECT_EQ(detail::resolveASIOBufferSize({512, 64, 128, -1}, 256), 0u);
  // The SDK's 16-bit buffer size caps what can be chosen.
  EXPECT_EQ(detail::resolveASIOBufferSize({64, 131072, 512, -1}, 100000), 32768u);
}

TEST(ASIOBufferSizeTest, ListedSizesAreTheRangeLimitsAndThePowersBetween) {
  EXPECT_EQ(detail::listASIOBufferSizes({64, 1000, 512, -1}),
            (std::vector<uint32_t>{64, 128, 256, 512, 1000}));
  EXPECT_EQ(detail::listASIOBufferSizes({128, 1024, 256, 0}),
            (std::vector<uint32_t>{128, 256, 1024}));
  EXPECT_EQ(detail::listASIOBufferSizes({32, 512, 96, 32}),
            (std::vector<uint32_t>{32, 64, 96, 128, 256, 512}));
}

// --- Sample formats ------------------------------------------------------------

struct FormatCase {
  long type;
  int64_t full_scale;
};

int64_t decodeInteger(const std::byte* source, long type) {
  switch (type) {
  case ASIOSTInt16LSB: {
    int16_t value;
    std::memcpy(&value, source, 2);
    return value;
  }
  case ASIOSTInt24LSB: {
    int32_t value = static_cast<int32_t>(static_cast<uint32_t>(source[0]) |
                                         (static_cast<uint32_t>(source[1]) << 8) |
                                         (static_cast<uint32_t>(source[2]) << 16));
    if ((value & 0x800000) != 0) {
      value -= 0x1000000;
    }
    return value;
  }
  default: {
    int32_t value;
    std::memcpy(&value, source, 4);
    return value;
  }
  }
}

TEST_F(ASIODriverTest, ConvertsEveryIntegerFormatWithClampingAndRounding) {
  const FormatCase cases[] = {
      {ASIOSTInt16LSB, 32767},     {ASIOSTInt24LSB, 8388607},  {ASIOSTInt32LSB, 2147483647},
      {ASIOSTInt32LSB16, 32767},   {ASIOSTInt32LSB18, 131071}, {ASIOSTInt32LSB20, 524287},
      {ASIOSTInt32LSB24, 8388607},
  };
  for (const FormatCase& format : cases) {
    SCOPED_TRACE(format.type);
    state_->spec.buffer_min = 16;
    state_->spec.buffer_preferred = 16;
    state_->spec.channel_types = {format.type, format.type};
    auto driver = makeDriver();
    ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 16)), SessionGraphError::OK);

    const double scale = static_cast<double>(format.full_scale);
    const float inputs[] = {0.0f,
                            static_cast<float>(10.4 / scale),
                            static_cast<float>(10.6 / scale),
                            static_cast<float>(-10.4 / scale),
                            static_cast<float>(-10.6 / scale),
                            1.0f,
                            -1.0f,
                            1.5f,
                            -2.5f,
                            std::numeric_limits<float>::quiet_NaN()};
    const int64_t expected[] = {0,
                                10,
                                11,
                                -10,
                                -11,
                                format.full_scale,
                                -format.full_scale,
                                format.full_scale,
                                -format.full_scale,
                                0};
    RecordingCallback callback;
    callback.fill = [&inputs](const AudioProcessBlock& block) {
      for (size_t frame = 0; frame < std::size(inputs); ++frame) {
        block.output_buffers[0][frame] = inputs[frame];
        block.output_buffers[1][frame] = 0.25f;
      }
    };
    ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
    ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));

    const size_t width = bytesOf(format.type);
    ASSERT_EQ(state_->buffers.size(), 2u);
    for (size_t frame = 0; frame < std::size(inputs); ++frame) {
      SCOPED_TRACE(frame);
      EXPECT_EQ(decodeInteger(state_->buffers[0][0].data() + frame * width, format.type),
                expected[frame]);
    }
    // The second channel received its own constant, and the double buffer the
    // block did not target is silent, not left with whatever the driver
    // allocated.
    EXPECT_EQ(decodeInteger(state_->buffers[1][0].data(), format.type),
              static_cast<int64_t>(std::llround(0.25 * scale)));
    EXPECT_EQ(state_->buffers[0][1][0], std::byte{0});
    EXPECT_EQ(decodeInteger(state_->buffers[0][1].data() + 3 * width, format.type), 0);
    // Frames the host left silent convert to zero.
    EXPECT_EQ(decodeInteger(state_->buffers[0][0].data() + 12 * width, format.type), 0);
    ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  }
}

TEST_F(ASIODriverTest, FloatFormatsPassThroughUnclamped) {
  state_->spec.buffer_min = 16;
  state_->spec.buffer_preferred = 16;
  state_->spec.channel_types = {ASIOSTFloat32LSB, ASIOSTFloat64LSB};
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 16)), SessionGraphError::OK);
  RecordingCallback callback;
  callback.fill = [](const AudioProcessBlock& block) {
    block.output_buffers[0][0] = 0.5f;
    block.output_buffers[0][1] = -2.5f;
    block.output_buffers[1][0] = 0.125f;
    block.output_buffers[1][1] = 3.0f;
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));

  float single[2];
  std::memcpy(single, state_->buffers[0][1].data(), sizeof(single));
  EXPECT_EQ(single[0], 0.5f);
  EXPECT_EQ(single[1], -2.5f);
  double wide[2];
  std::memcpy(wide, state_->buffers[1][1].data(), sizeof(wide));
  EXPECT_EQ(wide[0], 0.125);
  EXPECT_EQ(wide[1], 3.0);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, RefusesAnUnsupportedSampleTypeAtInitialize) {
  state_->spec.channel_types = {ASIOSTFloat32LSB, ASIOSTInt32MSB, ASIOSTDSDInt8MSB1};
  auto driver = makeDriver();

  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1})), SessionGraphError::NotSupported);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::OutputConversionFailed);
  EXPECT_EQ(driver->getTelemetry().route_backend_error, static_cast<int32_t>(ASIOSTInt32MSB));
  EXPECT_EQ(state_->create_buffers_calls.load(), 0);
  EXPECT_EQ(state_->destroyed.load(), 1) << "the refused driver must be released";
  EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::Failed);

  EXPECT_EQ(driver->initializeAudioOutput(request({2})), SessionGraphError::NotSupported);
  // Only the channels a route uses must be convertible.
  EXPECT_EQ(driver->initializeAudioOutput(request({0})), SessionGraphError::OK);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
}

// --- Route negotiation ---------------------------------------------------------

TEST_F(ASIODriverTest, RefusesInputsAndMalformedRequests) {
  auto driver = makeDriver();
  AudioDriverConfig config;
  config.output_device_id = idOf(kClsidA);
  config.sample_rate = 48000;
  config.buffer_size = 256;
  config.num_outputs = 2;

  config.num_inputs = 1;
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.num_inputs = 0;
  config.input_device_id = idOf(kClsidA);
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.input_device_id.clear();
  config.channel_map.input_channels = {0};
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.channel_map.input_channels.clear();
  config.output_device_id.clear();
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.output_device_id = "wasapi:{x}";
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.output_device_id = "asio:";
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.output_device_id = idOf(kClsidA);
  config.num_outputs = 0;
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  config.num_outputs = 2;
  config.channel_map.output_channels = {0, 1, 2};
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);

  EXPECT_EQ(driver->initializeAudioOutput(request({})), SessionGraphError::InvalidParameter);
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 0})), SessionGraphError::InvalidParameter);
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1}, 0)), SessionGraphError::InvalidParameter);
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 0)),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 70000)),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(state_->init_calls.load(), 0) << "no driver is loaded for a malformed request";
}

TEST_F(ASIODriverTest, ReportsAnUnavailableDriverDistinctlyFromABadRequest) {
  auto driver = makeDriver();
  AudioOutputRouteRequest unknown = request({0, 1});
  unknown.output_device_id = idOf(kClsidC);
  EXPECT_EQ(driver->initializeAudioOutput(unknown), SessionGraphError::NotReady);
  EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::OutputUnavailable);

  state_->spec.create_result = E_FAIL;
  EXPECT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::NotReady);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::OutputRouteUnavailable);
  EXPECT_EQ(driver->getTelemetry().route_backend_error, static_cast<int32_t>(E_FAIL));

  state_->spec.create_result = S_OK;
  state_->spec.init_succeeds = false;
  state_->spec.init_message = "No hardware attached";
  EXPECT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::NotReady);
  EXPECT_NE(driver->getAudioIoRouteState().detail.find("No hardware attached"), std::string::npos);
  EXPECT_EQ(state_->destroyed.load(), 1);
}

TEST_F(ASIODriverTest, ChannelMapLandsOnTheNamedPhysicalBuffers) {
  state_->spec.channel_types = std::vector<long>(8, ASIOSTFloat32LSB);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({5, 2, 7}, 48000, 128)), SessionGraphError::OK);

  ASSERT_EQ(state_->requested.size(), 3u);
  EXPECT_EQ(state_->requested[0].channelNum, 5);
  EXPECT_EQ(state_->requested[1].channelNum, 2);
  EXPECT_EQ(state_->requested[2].channelNum, 7);
  for (const ASIOBufferInfo& info : state_->requested) {
    EXPECT_EQ(info.isInput, ASIOFalse);
  }
  const AudioIoRouteState route = driver->getAudioIoRouteState();
  EXPECT_EQ(route.active_output_channel_map, (std::vector<uint16_t>{5, 2, 7}));
  EXPECT_EQ(route.resolved_output_channels, 3u);

  RecordingCallback callback;
  callback.fill = [](const AudioProcessBlock& block) {
    ASSERT_EQ(block.num_output_channels, 3u);
    for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
      block.output_buffers[0][frame] = 0.1f;
      block.output_buffers[1][frame] = 0.2f;
      block.output_buffers[2][frame] = 0.3f;
    }
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  float sample;
  std::memcpy(&sample, state_->buffers[0][0].data(), sizeof(sample));
  EXPECT_EQ(sample, 0.1f); // host channel 0 -> physical output 5
  std::memcpy(&sample, state_->buffers[1][0].data(), sizeof(sample));
  EXPECT_EQ(sample, 0.2f); // host channel 1 -> physical output 2
  std::memcpy(&sample, state_->buffers[2][0].data(), sizeof(sample));
  EXPECT_EQ(sample, 0.3f); // host channel 2 -> physical output 7
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, RejectsChannelsTheDriverDoesNotHave) {
  auto driver = makeDriver();
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 8})), SessionGraphError::InvalidParameter);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::ChannelMapInvalid);
  EXPECT_EQ(state_->create_buffers_calls.load(), 0);
}

TEST_F(ASIODriverTest, LegacyInitializeUsesTheFirstChannelsOrTheConfiguredMap) {
  auto driver = makeDriver();
  AudioDriverConfig config;
  config.output_device_id = idOf(kClsidA);
  config.sample_rate = 48000;
  config.buffer_size = 256;
  config.num_inputs = 0;
  config.num_outputs = 3;
  ASSERT_EQ(driver->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(state_->requested.size(), 3u);
  EXPECT_EQ(state_->requested[0].channelNum, 0);
  EXPECT_EQ(state_->requested[2].channelNum, 2);
  EXPECT_EQ(driver->getConfig().num_outputs, 3u);
  EXPECT_EQ(driver->getConfig().num_inputs, 0u);

  config.num_outputs = 2;
  config.channel_map.output_channels = {6, 3};
  ASSERT_EQ(driver->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(state_->requested.size(), 2u);
  EXPECT_EQ(state_->requested[0].channelNum, 6);
  EXPECT_EQ(state_->requested[1].channelNum, 3);
  EXPECT_EQ(driver->getConfig().channel_map.output_channels, (std::vector<uint16_t>{6, 3}));
}

TEST_F(ASIODriverTest, RefusesAnUnsupportedSampleRateWithItsOwnOutcome) {
  state_->spec.rates = {48000};
  auto driver = makeDriver();
  const SessionGraphError error = driver->initializeAudioOutput(request({0, 1}, 44100));
  EXPECT_EQ(error, SessionGraphError::NotSupported);
  EXPECT_NE(error, SessionGraphError::InvalidParameter);
  const AudioIoTelemetry telemetry = driver->getTelemetry();
  EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::SampleRateUnsupported);
  EXPECT_EQ(telemetry.route_backend_error, static_cast<int32_t>(ASE_NoClock));
  EXPECT_EQ(state_->set_rate_calls.load(), 0);
  EXPECT_EQ(state_->create_buffers_calls.load(), 0);
  EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::Failed);

  // The caller recovers by asking again; the route is healthy afterwards.
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000)), SessionGraphError::OK);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(driver->getTelemetry().route_backend_error, 0);
}

TEST_F(ASIODriverTest, RefusesARateTheDriverAcceptsButDoesNotAdopt) {
  state_->spec.rates = {44100, 48000};
  state_->spec.adopt_different_rate = true;
  state_->spec.adopted_rate = 48000.0;
  auto driver = makeDriver();
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1}, 44100)), SessionGraphError::NotSupported);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::SampleRateUnsupported);

  state_->spec.adopt_different_rate = false;
  state_->spec.set_rate_error = ASE_HWMalfunction;
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1}, 44100)), SessionGraphError::NotSupported);
  EXPECT_EQ(driver->getTelemetry().route_backend_error, static_cast<int32_t>(ASE_HWMalfunction));
}

TEST_F(ASIODriverTest, ResolvesTheBufferSizeAndReportsRequestedAndActual) {
  state_->spec.buffer_min = 256;
  state_->spec.buffer_max = 2048;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 100)), SessionGraphError::OK);

  EXPECT_EQ(state_->buffer_size, 256);
  EXPECT_EQ(driver->getConfig().buffer_size, 256u);
  EXPECT_EQ(driver->getConfig().sample_rate, 48000u);
  const AudioIoRouteState route = driver->getAudioIoRouteState();
  EXPECT_EQ(route.requested_buffer_size, 100u);
  EXPECT_EQ(route.actual_buffer_size, 256u);
  EXPECT_EQ(route.requested_sample_rate, 48000u);
  EXPECT_EQ(route.actual_sample_rate, 48000u);
  EXPECT_EQ(route.selected_output_device_id, idOf(kClsidA));
  EXPECT_EQ(route.active_output_device_id, idOf(kClsidA));
  EXPECT_EQ(route.state, AudioRouteState::Inactive);
}

// --- Chunking -------------------------------------------------------------------

TEST_F(ASIODriverTest, SplitsALargerDriverBufferIntoBlocksNoLargerThanRequested) {
  state_->spec.buffer_min = 256;
  state_->spec.buffer_max = 2048;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0}, 48000, 100)), SessionGraphError::OK);

  uint32_t counter = 0;
  RecordingCallback callback;
  callback.fill = [&counter](const AudioProcessBlock& block) {
    for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
      block.output_buffers[0][frame] = static_cast<float>(counter++);
    }
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));

  ASSERT_EQ(callback.blocks.size(), 3u);
  uint32_t total = 0;
  for (const BlockRecord& block : callback.blocks) {
    EXPECT_LE(block.frames, 100u);
    total += block.frames;
  }
  EXPECT_EQ(total, 256u);
  EXPECT_EQ(callback.blocks[0].frames, 100u);
  EXPECT_EQ(callback.blocks[1].frames, 100u);
  EXPECT_EQ(callback.blocks[2].frames, 56u);
  EXPECT_TRUE(callback.blocks[0].discontinuity);
  EXPECT_FALSE(callback.blocks[1].discontinuity);
  EXPECT_FALSE(callback.blocks[2].discontinuity);

  // Each chunk landed at its own offset of the driver buffer.
  const auto* samples = reinterpret_cast<const float*>(state_->buffers[0][0].data());
  for (uint32_t frame = 0; frame < 256; ++frame) {
    ASSERT_EQ(samples[frame], static_cast<float>(frame)) << frame;
  }
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, ADriverBufferSmallerThanTheRequestIsDeliveredWhole) {
  state_->spec.buffer_max = 256;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 1024)), SessionGraphError::OK);
  EXPECT_EQ(driver->getConfig().buffer_size, 256u);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  ASSERT_EQ(callback.blocks.size(), 1u);
  EXPECT_EQ(callback.blocks[0].frames, 256u);
  EXPECT_EQ(callback.blocks[0].channels, 2u);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

// --- Driver messages ---------------------------------------------------------------

TEST_F(ASIODriverTest, AnswersTheHostMessagesTheSpecificationDefines) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  ASIOCallbacks* callbacks = state_->callbacks;
  ASSERT_NE(callbacks, nullptr);
  const auto ask = [callbacks](long selector, long value = 0) {
    return callbacks->asioMessage(selector, value, nullptr, nullptr);
  };
  EXPECT_EQ(ask(kAsioEngineVersion), 2);
  EXPECT_EQ(ask(kAsioSupportsTimeInfo), 1);
  EXPECT_EQ(ask(kAsioSupportsTimeCode), 0);
  for (const long supported : {kAsioSelectorSupported, kAsioEngineVersion, kAsioResetRequest,
                               kAsioResyncRequest, kAsioLatenciesChanged, kAsioSupportsTimeInfo}) {
    EXPECT_EQ(ask(kAsioSelectorSupported, supported), 1) << supported;
  }
  // A buffer size change cannot be adopted in place: the driver is told so and
  // falls back to a reset request.
  for (const long unsupported : {kAsioBufferSizeChange, kAsioSupportsTimeCode, kAsioMMCCommand,
                                 kAsioSupportsInputMonitor, kAsioOverload}) {
    EXPECT_EQ(ask(kAsioSelectorSupported, unsupported), 0) << unsupported;
  }
  EXPECT_EQ(ask(kAsioOverload), 0);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
}

void fillBuffers(FakeState& state, std::byte value) {
  for (auto& pair : state.buffers) {
    for (auto& half : pair) {
      std::fill(half.begin(), half.end(), value);
    }
  }
}

bool allBuffersSilent(const FakeState& state) {
  return std::all_of(state.buffers.begin(), state.buffers.end(), [](const auto& pair) {
    return std::all_of(pair.begin(), pair.end(), [](const std::vector<std::byte>& half) {
      return std::all_of(half.begin(), half.end(),
                         [](std::byte value) { return value == std::byte{0}; });
    });
  });
}

void waitUntil(const std::function<bool()>& condition,
               std::chrono::milliseconds limit = std::chrono::milliseconds(5000)) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!condition() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

/// Opens every gate of a fake driver when it leaves scope, so a failed
/// assertion never leaves a thread parked inside the fake.
struct GateGuard {
  explicit GateGuard(FakeState& fake) : state(fake) {}
  ~GateGuard() {
    state.openGates();
  }
  FakeState& state;
};

struct TerminalMessage {
  const char* name;
  std::function<long(ASIOCallbacks&)> send;
  long reply;
  AudioRouteRuntimeOutcome outcome;
};

TEST_F(ASIODriverTest, ATerminalDriverMessageStopsTheHostCallbackAndWritesOnlySilence) {
  const TerminalMessage messages[] = {
      {"reset",
       [](ASIOCallbacks& callbacks) {
         return callbacks.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
       },
       1, AudioRouteRuntimeOutcome::FormatChanged},
      {"buffer size",
       [](ASIOCallbacks& callbacks) {
         return callbacks.asioMessage(kAsioBufferSizeChange, 256, nullptr, nullptr);
       },
       0, AudioRouteRuntimeOutcome::BufferSizeChanged},
      {"sample rate",
       [](ASIOCallbacks& callbacks) {
         callbacks.sampleRateDidChange(44100.0);
         return 0L;
       },
       0, AudioRouteRuntimeOutcome::SampleRateChanged},
  };
  for (const TerminalMessage& message : messages) {
    SCOPED_TRACE(message.name);
    auto driver = makeDriver();
    ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK);
    RecordingCallback callback;
    callback.fill = [](const AudioProcessBlock& block) {
      for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
        block.output_buffers[0][frame] = 0.5f;
      }
    };
    ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
    ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
    ASSERT_EQ(callback.calls, 1);
    const int stops = state_->stop_calls.load();

    EXPECT_EQ(message.send(*state_->callbacks), message.reply);
    EXPECT_FALSE(driver->isRunning());
    EXPECT_EQ(driver->getTelemetry().route_outcome, message.outcome);
    EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::ReconfigurationRequired);

    // The driver keeps switching buffers until the host reacts: the backend
    // never reaches the host again and only writes silence.
    fillBuffers(*state_, std::byte{0x77});
    const int ready = state_->output_ready_calls.load();
    ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
    ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
    EXPECT_EQ(callback.calls, 1);
    EXPECT_TRUE(allBuffersSilent(*state_));
    EXPECT_EQ(state_->output_ready_calls.load(), ready + 2);
    EXPECT_EQ(driver->start(&callback), SessionGraphError::NotReady);

    // stop() releases the driver; an explicit initialize recovers, with or
    // without it.
    ASSERT_EQ(driver->stop(), SessionGraphError::OK);
    EXPECT_EQ(state_->stop_calls.load(), stops + 1);
    ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK);
    EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
    ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
    ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
    EXPECT_EQ(callback.calls, 2);

    message.send(*state_->callbacks);
    EXPECT_FALSE(driver->isRunning());
    ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK)
        << "initialize works after a terminal outcome, with no stop in between";
    EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  }
}

TEST_F(ASIODriverTest, TheFirstTerminalCauseIsKept) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(state_->callbacks->asioMessage(kAsioResetRequest, 0, nullptr, nullptr), 1);
  ASSERT_EQ(state_->callbacks->asioMessage(kAsioBufferSizeChange, 128, nullptr, nullptr), 0);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::FormatChanged);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, AResetRaisedInsideTheHostCallbackNeitherBlocksNorReachesTheHostAgain) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  RecordingCallback callback;
  callback.fill = [this](const AudioProcessBlock&) {
    state_->callbacks->asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  EXPECT_EQ(callback.calls, 1);
  EXPECT_FALSE(driver->isRunning());
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::FormatChanged);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, ABufferSizeAnnouncementLimitsWhatIsWrittenAfterwards) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0}, 48000, 256)), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(state_->callbacks->asioMessage(kAsioBufferSizeChange, 64, nullptr, nullptr), 0);

  // The driver may already have shrunk its buffers to 64 frames: nothing is
  // written beyond them (float32: 4 bytes per frame).
  fillBuffers(*state_, std::byte{0x77});
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  const std::vector<std::byte>& buffer = state_->buffers[0][0];
  EXPECT_TRUE(std::all_of(buffer.begin(), buffer.begin() + 64 * 4,
                          [](std::byte value) { return value == std::byte{0}; }));
  EXPECT_EQ(buffer[64 * 4], std::byte{0x77});
  EXPECT_EQ(callback.calls, 0);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);

  // An unusable announced size means nothing is written at all.
  ASSERT_EQ(driver->initializeAudioOutput(request({0}, 48000, 256)), SessionGraphError::OK);
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(state_->callbacks->asioMessage(kAsioBufferSizeChange, 0, nullptr, nullptr), 0);
  fillBuffers(*state_, std::byte{0x77});
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  EXPECT_EQ(state_->buffers[0][0][0], std::byte{0x77});
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, ASampleRateChangeRequiresReconfigurationButTheSameRateDoesNot) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000)), SessionGraphError::OK);
  state_->callbacks->sampleRateDidChange(48000.0);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  state_->callbacks->sampleRateDidChange(96000.0);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::SampleRateChanged);
  EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::ReconfigurationRequired);
}

TEST_F(ASIODriverTest, AResyncCountsOneDiscontinuityAndMarksTheNextBlockOnly) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);

  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  EXPECT_EQ(driver->getTelemetry().output_discontinuities, 0u) << "the first block never counts";
  ASSERT_EQ(callback.blocks.size(), 2u);
  EXPECT_TRUE(callback.blocks[0].discontinuity);
  EXPECT_FALSE(callback.blocks[1].discontinuity);

  ASSERT_EQ(state_->callbacks->asioMessage(kAsioResyncRequest, 0, nullptr, nullptr), 1);
  EXPECT_EQ(driver->getTelemetry().output_discontinuities, 1u);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  ASSERT_EQ(callback.blocks.size(), 4u);
  EXPECT_TRUE(callback.blocks[2].discontinuity);
  EXPECT_FALSE(callback.blocks[3].discontinuity);
  EXPECT_EQ(driver->getTelemetry().output_discontinuities, 1u);

  // The cumulative count survives reinitialize.
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK);
  EXPECT_EQ(driver->getTelemetry().output_discontinuities, 1u);
}

// --- Time reference ----------------------------------------------------------------

uint64_t counterNanoseconds() {
  LARGE_INTEGER frequency;
  LARGE_INTEGER counter;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&counter);
  return static_cast<uint64_t>(static_cast<long double>(counter.QuadPart) * 1.0e9L /
                               static_cast<long double>(frequency.QuadPart));
}

TEST_F(ASIODriverTest, WithoutADriverPositionBlocksCarryARunningFrameCount) {
  state_->spec.buffer_min = 256;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 64)), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);

  const uint64_t before = counterNanoseconds();
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0)); // legacy bufferSwitch: no time info at all
  const uint64_t after = counterNanoseconds();
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  ASSERT_EQ(callback.blocks.size(), 8u);

  // The first block is at position zero, which the contract reports as unavailable.
  EXPECT_EQ(callback.blocks[0].position, 0u);
  EXPECT_TRUE(callback.blocks[0].discontinuity);
  for (size_t index = 0; index < callback.blocks.size(); ++index) {
    EXPECT_EQ(callback.blocks[index].position, index * 64u) << index;
    EXPECT_EQ(callback.blocks[index].frames, 64u);
  }
  // Host time is the callback-entry QueryPerformanceCounter time plus the chunk offset.
  EXPECT_GE(callback.blocks[0].host_ns + 1000, before);
  EXPECT_LE(callback.blocks[0].host_ns, after + 1000);
  for (size_t chunk = 0; chunk < 4; ++chunk) {
    EXPECT_EQ(callback.blocks[chunk].host_ns,
              callback.blocks[0].host_ns + (chunk * 64u * 1000000000ULL) / 48000u)
        << chunk;
  }
  EXPECT_GE(callback.blocks[4].host_ns, callback.blocks[0].host_ns);

  // start() resets the count and flags the first block again.
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  callback.blocks.clear();
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  ASSERT_FALSE(callback.blocks.empty());
  EXPECT_EQ(callback.blocks[0].position, 0u);
  EXPECT_TRUE(callback.blocks[0].discontinuity);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, AValidDriverPositionIsPropagatedWithTheChunkOffset) {
  state_->spec.buffer_min = 256;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1}, 48000, 64)), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);

  const uint64_t position = 0x1'0000'0040ULL; // needs both halves of the driver's 64-bit pair
  ASIOTime time_info = validTime(position);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0, &time_info));
  ASSERT_EQ(callback.blocks.size(), 4u);
  for (size_t chunk = 0; chunk < 4; ++chunk) {
    EXPECT_EQ(callback.blocks[chunk].position, position + chunk * 64u) << chunk;
  }
  EXPECT_TRUE(callback.blocks[0].discontinuity) << "the first block after start";

  // A switch without the valid flag falls back to the running count.
  ASIOTime unmarked = {};
  unmarked.timeInfo.samplePosition.lo = 7777;
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1, &unmarked));
  ASSERT_EQ(callback.blocks.size(), 8u);
  EXPECT_EQ(callback.blocks[4].position, 256u);
  EXPECT_FALSE(callback.blocks[4].discontinuity);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

// --- Latency -------------------------------------------------------------------------

TEST_F(ASIODriverTest, LatencyBreakdownCarriesTheDriverOutputFigure) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);

  const AudioLatencyBreakdown latency = driver->getAudioIoRouteState().latency;
  EXPECT_TRUE(latency.complete);
  ASSERT_TRUE(latency.output_device_frames.has_value());
  EXPECT_EQ(*latency.output_device_frames, 700u);
  // Terms ASIO does not have are zero, not missing.
  for (const auto& term :
       {latency.output_safety_offset_frames, latency.output_stream_frames,
        latency.output_converter_frames, latency.callback_buffer_frames,
        latency.aggregate_or_audio_unit_frames, latency.output_audio_unit_frames}) {
    ASSERT_TRUE(term.has_value());
    EXPECT_EQ(*term, 0u);
  }
  EXPECT_EQ(driver->getLatencySamples(), 700u);
  EXPECT_TRUE(driver->getCapabilities().reports_hardware_latency);

  // A latency notification refreshes the figure on the next query.
  state_->spec.output_latency = 900;
  ASSERT_EQ(state_->callbacks->asioMessage(kAsioLatenciesChanged, 0, nullptr, nullptr), 1);
  EXPECT_EQ(driver->getLatencySamples(), 900u);
  EXPECT_EQ(*driver->getAudioIoRouteState().latency.output_device_frames, 900u);
}

TEST_F(ASIODriverTest, LatencyIsIncompleteWhenTheDriverCannotReportIt) {
  state_->spec.latency_error = ASE_NotPresent;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  const AudioLatencyBreakdown latency = driver->getAudioIoRouteState().latency;
  EXPECT_FALSE(latency.complete);
  EXPECT_FALSE(latency.output_device_frames.has_value());
  EXPECT_EQ(driver->getLatencySamples(), 0u);
  EXPECT_FALSE(driver->getCapabilities().reports_hardware_latency);
}

TEST_F(ASIODriverTest, CapabilitiesDescribeTheOpenDriver) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1})), SessionGraphError::OK);
  const AudioDriverCapabilities capabilities = driver->getCapabilities();
  EXPECT_EQ(capabilities.backend, AudioBackend::ASIO);
  EXPECT_EQ(capabilities.platform, AudioPlatform::Windows);
  EXPECT_FALSE(capabilities.supports_input);
  EXPECT_TRUE(capabilities.supports_multichannel_output);
  EXPECT_EQ(capabilities.max_output_channels, 8u);
  EXPECT_EQ(capabilities.output_channel_ids.size(), 8u);
  EXPECT_EQ(capabilities.output_channel_ids[3], idOf(kClsidA) + ":output:3");
  EXPECT_EQ(capabilities.native_sample_rates, (std::vector<uint32_t>{44100, 48000, 96000}));
  EXPECT_EQ(driver->getDriverName(), "ASIO");
}

// --- Lifecycle ------------------------------------------------------------------------

TEST_F(ASIODriverTest, StopThenStartAndExplicitReinitializeWork) {
  auto driver = makeDriver();
  RecordingCallback callback;
  EXPECT_EQ(driver->start(&callback), SessionGraphError::NotReady) << "not initialized";
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  EXPECT_EQ(driver->start(nullptr), SessionGraphError::InvalidParameter);

  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  EXPECT_TRUE(driver->isRunning());
  EXPECT_EQ(driver->start(&callback), SessionGraphError::NotReady) << "already running";
  EXPECT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::NotReady)
      << "cannot reinitialize while running";
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  EXPECT_FALSE(driver->isRunning());
  EXPECT_EQ(driver->stop(), SessionGraphError::OK) << "stop is idempotent";

  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  EXPECT_EQ(state_->start_calls.load(), 2);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  EXPECT_EQ(state_->stop_calls.load(), 2);

  // Reinitializing releases the first driver object and opens a second.
  ASSERT_EQ(driver->initializeAudioOutput(request({1, 0}, 96000)), SessionGraphError::OK);
  EXPECT_EQ(state_->destroyed.load(), 1);
  EXPECT_EQ(state_->dispose_calls.load(), 1);
  EXPECT_EQ(driver->getConfig().sample_rate, 96000u);
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, AFailedStartIsTerminalUntilReinitialized) {
  state_->spec.start_error = ASE_HWMalfunction;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  RecordingCallback callback;
  EXPECT_EQ(driver->start(&callback), SessionGraphError::InternalError);
  EXPECT_FALSE(driver->isRunning());
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  EXPECT_EQ(driver->getTelemetry().route_backend_error, static_cast<int32_t>(ASE_HWMalfunction));
  EXPECT_EQ(driver->getAudioIoRouteState().state, AudioRouteState::Failed);
  EXPECT_EQ(state_->stop_calls.load(), 1) << "a failed start is rolled back";
  EXPECT_EQ(driver->start(&callback), SessionGraphError::NotReady);

  state_->spec.start_error = ASE_OK;
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, AFailedStopIsReportedAndTerminal) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  state_->spec.stop_error = ASE_HWMalfunction;
  EXPECT_EQ(driver->stop(), SessionGraphError::InternalError);
  EXPECT_FALSE(driver->isRunning());
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  state_->spec.stop_error = ASE_OK;
  EXPECT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, ARunningDriverIsNeverTornDownByAnotherObject) {
  auto first = makeDriver();
  ASSERT_EQ(first->initializeAudioOutput(request()), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(first->start(&callback), SessionGraphError::OK);

  auto second = makeDriver();
  EXPECT_EQ(second->initializeAudioOutput(request()), SessionGraphError::NotReady);
  EXPECT_EQ(state_->init_calls.load(), 1) << "the refused open never loads a second driver";
  const AudioIoRouteState refused = second->getAudioIoRouteState();
  EXPECT_EQ(refused.state, AudioRouteState::OutputUnavailable);
  EXPECT_NE(refused.detail.find("running"), std::string::npos);

  // The refused instance does not disturb the running one.
  EXPECT_TRUE(first->isRunning());
  EXPECT_EQ(first->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  EXPECT_GT(callback.calls, 0);
  EXPECT_EQ(state_->destroyed.load(), 0);

  // Once the holder is stopped the newcomer takes over.
  ASSERT_EQ(first->stop(), SessionGraphError::OK);
  EXPECT_EQ(second->initializeAudioOutput(request()), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, AStoppedHolderSurrendersTheSlotAndReportsATerminalOutcome) {
  auto first = makeDriver();
  ASSERT_EQ(first->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(first->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(first->stop(), SessionGraphError::OK);

  // A rate change through a second object, while the first is still open.
  auto second = makeDriver();
  ASSERT_EQ(second->initializeAudioOutput(request({0, 1}, 96000, 512)), SessionGraphError::OK);
  EXPECT_EQ(second->getConfig().sample_rate, 96000u);
  EXPECT_EQ(second->getConfig().buffer_size, 512u);
  EXPECT_EQ(state_->destroyed.load(), 1) << "the surrendering holder released its driver";
  EXPECT_EQ(state_->dispose_calls.load(), 1);

  EXPECT_EQ(first->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::OutputRouteUnavailable);
  const AudioIoRouteState lost = first->getAudioIoRouteState();
  EXPECT_EQ(lost.state, AudioRouteState::OutputUnavailable);
  EXPECT_FALSE(lost.detail.empty());
  EXPECT_TRUE(lost.active_output_device_id.empty());
  EXPECT_FALSE(first->isRunning());
  EXPECT_EQ(first->start(&callback), SessionGraphError::NotReady);

  ASSERT_EQ(second->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  EXPECT_GT(callback.calls, 0);
  ASSERT_EQ(second->stop(), SessionGraphError::OK);

  // The surrendered object needs initialize() again, and then takes the slot
  // back from the (stopped) second one.
  ASSERT_EQ(first->initializeAudioOutput(request({0, 1}, 48000, 256)), SessionGraphError::OK);
  EXPECT_EQ(first->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  EXPECT_EQ(second->getAudioIoRouteState().state, AudioRouteState::OutputUnavailable);
  ASSERT_EQ(first->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(first->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, ASecondObjectSwitchesToAnotherDriverOnceTheFirstIsStopped) {
  const auto other = backend_->add("Second ASIO", kClsidB);
  auto first = makeDriver();
  ASSERT_EQ(first->initializeAudioOutput(request({0, 1}, 48000, 256, kClsidA)),
            SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(first->start(&callback), SessionGraphError::OK);

  auto second = makeDriver();
  ASSERT_EQ(second->initializeAudioOutput(request({0, 1}, 48000, 256, kClsidB)),
            SessionGraphError::NotReady);
  ASSERT_EQ(first->stop(), SessionGraphError::OK);
  ASSERT_EQ(second->initializeAudioOutput(request({0, 1}, 48000, 256, kClsidB)),
            SessionGraphError::OK);
  EXPECT_EQ(state_->destroyed.load(), 1);
  EXPECT_EQ(other->init_calls.load(), 1);
  EXPECT_EQ(first->getAudioIoRouteState().state, AudioRouteState::OutputUnavailable);
  ASSERT_EQ(second->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*other, 0));
  EXPECT_GT(callback.calls, 0);
  ASSERT_EQ(second->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, TheSlotIsNotSurrenderedWhileTheHolderIsInsideAControlCall) {
  const auto other = backend_->add("Second ASIO", kClsidB);
  auto first = makeDriver();
  ASSERT_EQ(first->initializeAudioOutput(request({0, 1}, 48000, 256, kClsidA)),
            SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(first->start(&callback), SessionGraphError::OK);

  // A host callback is in flight, so the holder's stop() waits for its lease.
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  callback.fill = [&](const AudioProcessBlock&) {
    entered.store(true);
    while (!release.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  std::thread driver_thread([this] { drive(*state_, 0); });
  waitUntil([&] { return entered.load(); });
  ASSERT_TRUE(entered.load());
  std::thread stopper([&] { EXPECT_EQ(first->stop(), SessionGraphError::OK); });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  auto second = makeDriver();
  EXPECT_EQ(second->initializeAudioOutput(request({0, 1}, 48000, 256, kClsidB)),
            SessionGraphError::NotReady)
      << "the holder is still running or inside stop()";
  EXPECT_EQ(other->init_calls.load(), 0);

  release.store(true);
  driver_thread.join();
  stopper.join();
  EXPECT_EQ(second->initializeAudioOutput(request({0, 1}, 48000, 256, kClsidB)),
            SessionGraphError::OK);
}

TEST_F(ASIODriverTest, DestroyingARunningDriverStopsDisposesAndReleasesIt) {
  {
    auto driver = makeDriver();
    ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
    RecordingCallback callback;
    ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  }
  EXPECT_EQ(state_->stop_calls.load(), 1);
  EXPECT_EQ(state_->dispose_calls.load(), 1);
  EXPECT_EQ(state_->destroyed.load(), 1);
  // The slot is free again.
  auto next = makeDriver();
  EXPECT_EQ(next->initializeAudioOutput(request()), SessionGraphError::OK);
}

// --- Realtime path ----------------------------------------------------------------------

TEST_F(ASIODriverTest, WritesSilenceWhenNoCallbackIsInstalledOrTheDriverStopped) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1})), SessionGraphError::OK);
  const int baseline = state_->output_ready_calls.load();

  for (long index = 0; index < 2; ++index) {
    ASSERT_NO_FATAL_FAILURE(drive(*state_, index));
    for (const auto& pair : state_->buffers) {
      for (const std::byte value : pair[static_cast<size_t>(index)]) {
        ASSERT_EQ(value, std::byte{0}) << "buffer " << index;
      }
    }
  }
  EXPECT_EQ(state_->output_ready_calls.load(), baseline + 2);

  RecordingCallback callback;
  callback.fill = [](const AudioProcessBlock& block) {
    for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
      block.output_buffers[0][frame] = 0.5f;
    }
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  float sample;
  std::memcpy(&sample, state_->buffers[0][0].data(), sizeof(sample));
  EXPECT_EQ(sample, 0.5f);

  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  const int calls_before = callback.calls;
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  EXPECT_EQ(callback.calls, calls_before) << "a stopped driver never reaches the host callback";
  std::memcpy(&sample, state_->buffers[0][0].data(), sizeof(sample));
  EXPECT_EQ(sample, 0.0f);
}

TEST_F(ASIODriverTest, CallsOutputReadyOnlyWhenTheDriverSupportsIt) {
  state_->spec.output_ready_supported = false;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  const int baseline = state_->output_ready_calls.load();
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  EXPECT_EQ(state_->output_ready_calls.load(), baseline);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

TEST_F(ASIODriverTest, TheDriverCallbackNeverAllocates) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1, 2}, 48000, 64)), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);

  tests::support::RtGuardState::reset();
  {
    const tests::support::RtSection section;
    ASIOTime time_info = validTime(1000);
    for (long index = 0; index < 2; ++index) {
      state_->callbacks->bufferSwitchTimeInfo(&time_info, index, ASIOTrue);
      state_->callbacks->bufferSwitch(index, ASIOTrue);
      state_->callbacks->asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr);
      state_->callbacks->asioMessage(kAsioResyncRequest, 0, nullptr, nullptr);
    }
  }
  EXPECT_EQ(tests::support::RtGuardState::allocViolations(), 0u);
  EXPECT_EQ(tests::support::RtGuardState::deallocViolations(), 0u);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

#if defined(_M_X64) || defined(__x86_64__)
TEST_F(ASIODriverTest, SetsFlushToZeroInsideTheCallbackAndRestoresTheDriversState) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  unsigned int inside = 0;
  RecordingCallback callback;
  callback.fill = [&inside](const AudioProcessBlock&) { inside = _mm_getcsr(); };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);

  const unsigned int original = _mm_getcsr();
  constexpr unsigned int kFlushBits = 0x8040u;
  constexpr unsigned int kRoundDown = 0x2000u;
  _mm_setcsr((original & ~kFlushBits & ~0x6000u) | kRoundDown);
  const unsigned int before = _mm_getcsr();
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  const unsigned int after = _mm_getcsr();
  _mm_setcsr(original);

  EXPECT_EQ(inside & kFlushBits, kFlushBits);
  EXPECT_EQ(inside & 0x6000u, kRoundDown) << "other control bits are left as the driver had them";
  EXPECT_EQ(after, before) << "the driver thread's floating-point state is restored";
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}
#endif

// --- Threading ----------------------------------------------------------------------------

TEST_F(ASIODriverTest, EveryDriverControlCallRunsOnOneSingleThreadedApartmentWithAMessagePump) {
  state_->spec.use_window_timer = true;
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);

  // The window timer created by the driver fires while the apartment is idle:
  // only a running message loop dispatches it.
  for (int attempt = 0; attempt < 500 && !state_->timer_fired.load(); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(state_->timer_fired.load()) << "the apartment thread must pump messages";

  driver.reset();
  std::vector<std::thread::id> threads;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    threads = state_->control_threads;
  }
  // init, createBuffers, start, stop, dispose, release.
  ASSERT_GE(threads.size(), 6u);
  for (const std::thread::id& id : threads) {
    EXPECT_EQ(id, threads.front());
    EXPECT_NE(id, std::this_thread::get_id());
  }
  const int type = state_->apartment_type.load();
  if (type != -100) {
    EXPECT_TRUE(type == APTTYPE_STA || type == APTTYPE_MAINSTA) << type;
  }
}

// --- Driver callbacks against teardown ---------------------------------------------------------

TEST_F(ASIODriverTest, TeardownWaitsForADriverCallbackStillInFlight) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  GateGuard gates(*state_);
  state_->setGate(state_->output_ready_gate_closed, true);

  // The driver thread is inside the silence path, parked in outputReady().
  std::thread callback_thread([this] { drive(*state_, 0); });
  waitUntil([this] { return state_->output_ready_parked.load() == 1; });
  ASSERT_EQ(state_->output_ready_parked.load(), 1);

  std::atomic<bool> torn_down{false};
  std::thread teardown_thread([&] {
    driver.reset();
    torn_down.store(true);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(torn_down.load()) << "teardown must wait for the callback";
  EXPECT_EQ(state_->dispose_calls.load(), 0) << "buffers are not disposed under a callback";
  EXPECT_EQ(state_->destroyed.load(), 0) << "the driver is not released under a callback";

  state_->setGate(state_->output_ready_gate_closed, false);
  callback_thread.join();
  teardown_thread.join();
  EXPECT_TRUE(torn_down.load());
  EXPECT_EQ(state_->dispose_calls.load(), 1);
  EXPECT_EQ(state_->destroyed.load(), 1);
}

TEST_F(ASIODriverTest, StopWaitsForAHostCallbackInFlightAndNoBlockReachesTheHostAfterwards) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  RecordingCallback callback;
  callback.fill = [&](const AudioProcessBlock&) {
    entered.store(true);
    while (!release.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);

  std::thread callback_thread([this] { drive(*state_, 0); });
  waitUntil([&] { return entered.load(); });
  ASSERT_TRUE(entered.load());
  std::atomic<bool> stopped{false};
  std::thread stop_thread([&] {
    EXPECT_EQ(driver->stop(), SessionGraphError::OK);
    stopped.store(true);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(stopped.load());
  EXPECT_EQ(state_->stop_calls.load(), 0) << "the driver is stopped after the lease drains";

  release.store(true);
  callback_thread.join();
  stop_thread.join();
  EXPECT_TRUE(stopped.load());
  EXPECT_EQ(state_->stop_calls.load(), 1);
  const int calls = callback.calls;
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  EXPECT_EQ(callback.calls, calls);
}

TEST_F(ASIODriverTest, ADriverCallbackAfterDestructionDoesNothing) {
  ASIOCallbacks* callbacks = nullptr;
  {
    auto driver = makeDriver();
    ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
    RecordingCallback callback;
    ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
    callbacks = state_->callbacks;
  }
  ASSERT_NE(callbacks, nullptr);
  ASSERT_EQ(state_->destroyed.load(), 1);

  // A driver that calls back after it was disposed finds a valid function table
  // and no object: nothing is written, nothing is signalled.
  fillBuffers(*state_, std::byte{0x77});
  const int ready = state_->output_ready_calls.load();
  ASIOTime time_info = validTime(1000);
  callbacks->bufferSwitch(0, ASIOTrue);
  callbacks->bufferSwitchTimeInfo(&time_info, 1, ASIOTrue);
  callbacks->sampleRateDidChange(96000.0);
  EXPECT_EQ(callbacks->asioMessage(kAsioResetRequest, 0, nullptr, nullptr), 0);
  EXPECT_EQ(callbacks->asioMessage(kAsioEngineVersion, 0, nullptr, nullptr), 0);
  EXPECT_FALSE(allBuffersSilent(*state_));
  for (const auto& pair : state_->buffers) {
    for (const auto& half : pair) {
      EXPECT_TRUE(std::all_of(half.begin(), half.end(),
                              [](std::byte value) { return value == std::byte{0x77}; }));
    }
  }
  EXPECT_EQ(state_->output_ready_calls.load(), ready);
}

// --- Silence before the driver starts ----------------------------------------------------------

TEST_F(ASIODriverTest, BothHalvesOfEveryOutputBufferAreSilentAfterCreateAndBeforeEveryStart) {
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request({0, 1})), SessionGraphError::OK);
  // The fake hands out buffers full of 0x5a, like a driver that returns stale memory.
  EXPECT_TRUE(allBuffersSilent(*state_));

  RecordingCallback callback;
  callback.fill = [](const AudioProcessBlock& block) {
    for (uint16_t channel = 0; channel < block.num_output_channels; ++channel) {
      for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
        block.output_buffers[channel][frame] = 0.5f;
      }
    }
  };
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  EXPECT_FALSE(state_->start_saw_audio.load()) << "first start";
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 0));
  ASSERT_NO_FATAL_FAILURE(drive(*state_, 1));
  EXPECT_FALSE(allBuffersSilent(*state_)) << "audio was rendered into both halves";
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);

  // The last run left audio in both halves; the restart must not replay it.
  ASSERT_EQ(driver->start(&callback), SessionGraphError::OK);
  EXPECT_FALSE(state_->start_saw_audio.load()) << "the driver started with silent buffers";
  EXPECT_TRUE(allBuffersSilent(*state_));
  ASSERT_EQ(driver->stop(), SessionGraphError::OK);
}

// --- Request bookkeeping and strings -----------------------------------------------------------

TEST_F(ASIODriverTest, AFailedInitializeStillReportsTheRequestedChannelCount) {
  state_->spec.channel_types = std::vector<long>(4, ASIOSTFloat32LSB);
  auto driver = makeDriver();
  EXPECT_EQ(driver->initializeAudioOutput(request({0, 1, 2, 3, 4, 5})),
            SessionGraphError::InvalidParameter);
  const AudioIoRouteState route = driver->getAudioIoRouteState();
  EXPECT_EQ(route.requested_output_channels, 6u);
  EXPECT_EQ(route.requested_sample_rate, 48000u);
  EXPECT_EQ(route.state, AudioRouteState::Failed);
}

TEST_F(ASIODriverTest, ARefusalBeforeAnyDriverLoadsCarriesAnOutcomeAndADetail) {
  backend_->list_throws.store(true);
  auto driver = makeDriver();
  EXPECT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::InternalError);
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  const AudioIoRouteState route = driver->getAudioIoRouteState();
  EXPECT_EQ(route.state, AudioRouteState::Failed);
  EXPECT_FALSE(route.detail.empty());
  EXPECT_EQ(state_->init_calls.load(), 0);
}

bool isValidUtf8(const std::string& text) {
  size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    size_t length = 0;
    if (lead < 0x80) {
      length = 1;
    } else if (lead >= 0xc2 && lead <= 0xdf) {
      length = 2;
    } else if (lead >= 0xe0 && lead <= 0xef) {
      length = 3;
    } else if (lead >= 0xf0 && lead <= 0xf4) {
      length = 4;
    } else {
      return false;
    }
    if (index + length > text.size()) {
      return false;
    }
    for (size_t offset = 1; offset < length; ++offset) {
      if ((static_cast<unsigned char>(text[index + offset]) & 0xc0) != 0x80) {
        return false;
      }
    }
    index += length;
  }
  return true;
}

TEST_F(ASIODriverTest, DriverStringsReachTheHostAsUtf8) {
  // 0xE9 is a lone byte in the ANSI code page (e-acute in Windows-1252) and
  // invalid as UTF-8 on its own.
  state_->spec.init_succeeds = false;
  state_->spec.init_message = "Pas de mat\xE9riel";
  state_->spec.channel_name = "Sortie \xE9";
  auto driver = makeDriver();
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::NotReady);
  const std::string message = driver->getAudioIoRouteState().detail;
  EXPECT_TRUE(isValidUtf8(message)) << message;
  EXPECT_NE(message.find("Pas de mat"), std::string::npos);

  state_->spec.init_succeeds = true;
  ASSERT_EQ(driver->initializeAudioOutput(request()), SessionGraphError::OK);
  const auto endpoint = detail::asioEndpointCapabilitiesFor(idOf(kClsidA));
  ASSERT_TRUE(endpoint.has_value());
  ASSERT_FALSE(endpoint->output_channels.empty());
  const std::string name = endpoint->output_channels[0].display_name;
  EXPECT_TRUE(isValidUtf8(name)) << name;
  EXPECT_EQ(name.compare(0, 7, "Sortie "), 0);
  if (GetACP() == 1252) {
    EXPECT_EQ(name, "Sortie \xC3\xA9");
    EXPECT_EQ(message, "Pas de mat\xC3\xA9riel");
  }
}

// --- Manager ---------------------------------------------------------------------------------

class ASIOManagerTest : public ::testing::Test {
protected:
  void SetUp() override {
    backend_ = std::make_shared<FakeBackend>();
    good_ = backend_->add("Fake Good", kClsidA);
    broken_ = backend_->add("Fake Broken", kClsidB);
    unprobed_ = backend_->add("Fake Third", kClsidC);
    broken_->spec.create_result = E_FAIL;
    good_->spec.channel_types = std::vector<long>(4, ASIOSTInt24LSB);
    good_->spec.buffer_min = 128;
    good_->spec.buffer_max = 1024;
    detail::setASIOBackendForTesting(backend_);
  }
  void TearDown() override {
    detail::setASIOBackendForTesting(nullptr);
  }

  static std::vector<AudioEndpointCapabilities> asioEndpoints(IAudioDriverManager& manager) {
    std::vector<AudioEndpointCapabilities> result;
    for (auto& endpoint : manager.enumerateEndpointCapabilities()) {
      if (endpoint.device_id.rfind("asio:", 0) == 0) {
        result.push_back(std::move(endpoint));
      }
    }
    return result;
  }

  std::shared_ptr<FakeBackend> backend_;
  std::shared_ptr<FakeState> good_;
  std::shared_ptr<FakeState> broken_;
  std::shared_ptr<FakeState> unprobed_;
};

TEST_F(ASIOManagerTest, ListsEveryRegisteredDriverWithoutLoadingAnyDriverCode) {
  auto manager = createAudioDriverManager();
  std::vector<AudioDeviceInfo> asio;
  for (auto& device : manager->enumerateDevices()) {
    if (device.driverType == "ASIO") {
      asio.push_back(std::move(device));
    }
  }
  ASSERT_EQ(asio.size(), 3u);
  EXPECT_EQ(asio[0].deviceId, idOf(kClsidA));
  EXPECT_EQ(asio[0].name, "Fake Good");
  EXPECT_EQ(asio[1].deviceId, idOf(kClsidB));
  EXPECT_EQ(asio[2].deviceId, idOf(kClsidC));
  for (const AudioDeviceInfo& device : asio) {
    EXPECT_FALSE(device.isDefaultDevice);
    EXPECT_EQ(device.maxChannels, 0u) << "nothing is known before a driver is probed";
    EXPECT_TRUE(device.supportedSampleRates.empty());
  }

  const auto endpoints = asioEndpoints(*manager);
  ASSERT_EQ(endpoints.size(), 3u);
  for (const AudioEndpointCapabilities& endpoint : endpoints) {
    EXPECT_EQ(endpoint.availability, AudioEndpointAvailability::Unknown);
    EXPECT_FALSE(endpoint.supports_output);
    EXPECT_TRUE(endpoint.output_channels.empty());
  }
  EXPECT_FALSE(
      manager->getEndpointCapabilities(idOf("{00000000-0000-0000-0000-000000000000}")).has_value());
  EXPECT_FALSE(manager->getDeviceInfo("asio:{00000000-0000-0000-0000-000000000000}").has_value());

  // Listing never creates a driver.
  EXPECT_EQ(backend_->createCalls(kClsidA), 0);
  EXPECT_EQ(backend_->createCalls(kClsidB), 0);
  EXPECT_EQ(backend_->createCalls(kClsidC), 0);
}

TEST_F(ASIOManagerTest, ProbesOneDriverWhenAHostAsksAboutIt) {
  auto manager = createAudioDriverManager();
  const auto endpoint = manager->getEndpointCapabilities(idOf(kClsidA));
  ASSERT_TRUE(endpoint.has_value());
  EXPECT_EQ(endpoint->availability, AudioEndpointAvailability::Available);
  EXPECT_TRUE(endpoint->supports_output);
  EXPECT_FALSE(endpoint->supports_input);
  EXPECT_EQ(endpoint->nominal_sample_rate, 48000u);
  EXPECT_EQ(endpoint->current_buffer_size, 512u);
  ASSERT_EQ(endpoint->output_channels.size(), 4u);
  EXPECT_EQ(endpoint->output_channels[2].device_index, 2u);
  EXPECT_EQ(endpoint->output_channels[2].display_name, "Out 3");
  EXPECT_EQ(endpoint->output_channels[2].stable_id, idOf(kClsidA) + ":output:2");
  EXPECT_FALSE(endpoint->is_running_somewhere);

  const auto info = manager->getDeviceInfo(idOf(kClsidA));
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(info->driverType, "ASIO");
  EXPECT_EQ(info->maxChannels, 4u);
  EXPECT_EQ(info->supportedSampleRates, (std::vector<uint32_t>{44100, 48000, 96000}));
  EXPECT_EQ(info->supportedBufferSizes, (std::vector<uint32_t>{128, 256, 512, 1024}));

  // Only the driver that was asked about was loaded, and it is unloaded again.
  EXPECT_EQ(backend_->createCalls(kClsidA), 2);
  EXPECT_EQ(good_->destroyed.load(), 2);
  EXPECT_EQ(backend_->createCalls(kClsidB), 0);
  EXPECT_EQ(backend_->createCalls(kClsidC), 0);
}

TEST_F(ASIOManagerTest, AProbeIsNotCachedSoALaterQueryReportsWhatTheDriverIsNow) {
  auto manager = createAudioDriverManager();
  auto before = manager->getEndpointCapabilities(idOf(kClsidA));
  ASSERT_TRUE(before.has_value());
  EXPECT_EQ(before->nominal_sample_rate, 48000u);
  EXPECT_EQ(before->output_channels.size(), 4u);

  // The interface was reconfigured (and gained outputs) while the app ran.
  good_->spec.current_rate = 96000.0;
  good_->spec.channel_types = std::vector<long>(6, ASIOSTInt24LSB);
  good_->spec.buffer_preferred = 256;
  const auto after = manager->getEndpointCapabilities(idOf(kClsidA));
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->nominal_sample_rate, 96000u);
  EXPECT_EQ(after->output_channels.size(), 6u);
  EXPECT_EQ(after->current_buffer_size, 256u);
  EXPECT_EQ(backend_->createCalls(kClsidA), 2);
}

TEST_F(ASIOManagerTest, ADriverThatFailsOnceIsAvailableOnTheNextQuery) {
  auto manager = createAudioDriverManager();
  // The driver is not reachable yet (create fails), then its device is powered
  // on, then it fails to initialise, then it works.
  auto first = manager->getEndpointCapabilities(idOf(kClsidB));
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->availability, AudioEndpointAvailability::Unavailable);
  EXPECT_FALSE(first->supports_output);
  EXPECT_TRUE(first->output_channels.empty());
  const auto failed_info = manager->getDeviceInfo(idOf(kClsidB));
  ASSERT_TRUE(failed_info.has_value());
  EXPECT_EQ(failed_info->maxChannels, 0u);
  EXPECT_TRUE(failed_info->supportedSampleRates.empty());

  broken_->spec.create_result = S_OK;
  broken_->spec.init_succeeds = false;
  const auto init_failed = manager->getEndpointCapabilities(idOf(kClsidB));
  ASSERT_TRUE(init_failed.has_value());
  EXPECT_EQ(init_failed->availability, AudioEndpointAvailability::Unavailable);
  EXPECT_EQ(broken_->destroyed.load(), 1) << "a driver whose init fails is released";

  broken_->spec.init_succeeds = true;
  const auto working = manager->getEndpointCapabilities(idOf(kClsidB));
  ASSERT_TRUE(working.has_value());
  EXPECT_EQ(working->availability, AudioEndpointAvailability::Available);
  EXPECT_EQ(working->output_channels.size(), 8u);
  EXPECT_EQ(backend_->createCalls(kClsidB), 4);

  // And the reverse: it is unplugged again.
  broken_->spec.create_result = E_FAIL;
  EXPECT_EQ(manager->getEndpointCapabilities(idOf(kClsidB))->availability,
            AudioEndpointAvailability::Unavailable);
}

TEST_F(ASIOManagerTest, MarksADriverWithNoUsableFormat) {
  unprobed_->spec.channel_types = {ASIOSTInt32MSB, ASIOSTDSDInt8MSB1};
  auto manager = createAudioDriverManager();
  const auto endpoint = manager->getEndpointCapabilities(idOf(kClsidC));
  ASSERT_TRUE(endpoint.has_value());
  EXPECT_EQ(endpoint->availability, AudioEndpointAvailability::FormatUnavailable);
  EXPECT_FALSE(endpoint->supports_output);
  EXPECT_TRUE(endpoint->output_channels.empty());
  const auto info = manager->getDeviceInfo(idOf(kClsidC));
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(info->maxChannels, 0u);
}

TEST_F(ASIOManagerTest, AProbeThatNeverReturnsReportsUnavailableAndIsAbandonedNotRepeated) {
  detail::setASIOProbeTimeoutForTesting(std::chrono::milliseconds(300));
  GateGuard gates(*good_);
  good_->setGate(good_->init_gate_closed, true);
  auto manager = createAudioDriverManager();

  // The driver hangs in init(): the query gives up at the timeout.
  const auto started = std::chrono::steady_clock::now();
  const auto first = manager->getEndpointCapabilities(idOf(kClsidA));
  const auto waited = std::chrono::steady_clock::now() - started;
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->availability, AudioEndpointAvailability::Unavailable);
  EXPECT_GE(waited, std::chrono::milliseconds(250));
  EXPECT_LT(waited, std::chrono::seconds(4));
  EXPECT_EQ(backend_->createCalls(kClsidA), 1);
  EXPECT_EQ(good_->init_parked.load(), 1) << "the abandoned probe thread is parked in the driver";

  // While the probe thread is still stuck, the driver is not loaded a second
  // time and the query does not wait again.
  const auto again_started = std::chrono::steady_clock::now();
  const auto again = manager->getDeviceInfo(idOf(kClsidA));
  EXPECT_LT(std::chrono::steady_clock::now() - again_started, std::chrono::milliseconds(200));
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(again->maxChannels, 0u);
  EXPECT_EQ(backend_->createCalls(kClsidA), 1);

  // Opening it is refused instead of hanging the caller.
  ASIOAudioDriver driver(backend_);
  AudioOutputRouteRequest open;
  open.output_device_id = idOf(kClsidA);
  open.output_channel_map = {0, 1};
  open.requested_sample_rate = 48000;
  open.requested_buffer_size = 256;
  EXPECT_EQ(driver.initializeAudioOutput(open), SessionGraphError::NotReady);
  EXPECT_NE(driver.getAudioIoRouteState().detail.find("earlier probe"), std::string::npos);
  EXPECT_EQ(backend_->createCalls(kClsidA), 1);

  // The other drivers are unaffected.
  const auto other = manager->getEndpointCapabilities(idOf(kClsidC));
  ASSERT_TRUE(other.has_value());
  EXPECT_EQ(other->availability, AudioEndpointAvailability::Available);

  // When the driver finally answers, the abandoned thread releases it and a
  // later query succeeds: the failure was never remembered.
  good_->openGates();
  std::optional<AudioEndpointCapabilities> later;
  waitUntil([&] {
    later = manager->getEndpointCapabilities(idOf(kClsidA));
    return later.has_value() && later->availability == AudioEndpointAvailability::Available;
  });
  ASSERT_TRUE(later.has_value());
  EXPECT_EQ(later->availability, AudioEndpointAvailability::Available);
  EXPECT_EQ(backend_->createCalls(kClsidA), 2);
  EXPECT_EQ(driver.initializeAudioOutput(open), SessionGraphError::OK);
}

TEST_F(ASIOManagerTest, NeverProbesWhileADriverIsOpenAndReportsItsLiveFacts) {
  auto driver = std::make_unique<ASIOAudioDriver>(backend_);
  AudioOutputRouteRequest open;
  open.output_device_id = idOf(kClsidA);
  open.output_channel_map = {0, 1};
  open.requested_sample_rate = 96000;
  open.requested_buffer_size = 256;
  ASSERT_EQ(driver->initializeAudioOutput(open), SessionGraphError::OK);
  EXPECT_EQ(backend_->createCalls(kClsidA), 1);

  auto manager = createAudioDriverManager();
  const auto live = manager->getEndpointCapabilities(idOf(kClsidA));
  ASSERT_TRUE(live.has_value());
  // The open driver reports what it is doing now, without being loaded again.
  EXPECT_EQ(live->availability, AudioEndpointAvailability::Available);
  EXPECT_TRUE(live->is_running_somewhere);
  EXPECT_EQ(live->nominal_sample_rate, 96000u);
  EXPECT_EQ(live->current_buffer_size, 256u);
  EXPECT_EQ(manager->getDeviceInfo(idOf(kClsidA))->maxChannels, 4u);
  const auto listed = asioEndpoints(*manager);
  ASSERT_EQ(listed.size(), 3u);
  EXPECT_TRUE(listed[0].is_running_somewhere);
  EXPECT_EQ(backend_->createCalls(kClsidA), 1);

  // Other drivers are not loaded next to an open one: their facts are unknown.
  for (const char* clsid : {kClsidB, kClsidC}) {
    const auto unknown = manager->getEndpointCapabilities(idOf(clsid));
    ASSERT_TRUE(unknown.has_value());
    EXPECT_EQ(unknown->availability, AudioEndpointAvailability::Unknown);
    EXPECT_EQ(manager->getDeviceInfo(idOf(clsid))->maxChannels, 0u);
    EXPECT_EQ(backend_->createCalls(clsid), 0);
  }

  // Once the driver closes, a query probes the next one.
  driver.reset();
  const auto after = manager->getEndpointCapabilities(idOf(kClsidC));
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->availability, AudioEndpointAvailability::Available);
  EXPECT_EQ(backend_->createCalls(kClsidC), 1);
  EXPECT_FALSE(manager->getEndpointCapabilities(idOf(kClsidA))->is_running_somewhere);
}

TEST_F(ASIOManagerTest, CreatesTheDriverForAnAsioIdAndSwitchesToIt) {
  auto manager = createAudioDriverManager();
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
  IAudioDriver* active = manager->getActiveDriver();
  ASSERT_NE(active, nullptr);
  EXPECT_EQ(active->getDriverName(), "ASIO");
  EXPECT_EQ(active->getConfig().sample_rate, 48000u);
  EXPECT_EQ(active->getConfig().buffer_size, 256u);
  EXPECT_EQ(active->getConfig().num_outputs, 2u);
  EXPECT_EQ(manager->getCurrentDevice().value_or(""), idOf(kClsidA));

  // A size the open driver does not list is refused before any driver is touched.
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 192),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(manager->getActiveDriver(), active);
  EXPECT_EQ(good_->destroyed.load(), 1) << "only the probe's driver was released";
  // B cannot be probed next to the open A, so its own initialize decides (and
  // fails to create the driver).
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidB), 48000, 256), SessionGraphError::NotReady);
  EXPECT_EQ(manager->getCurrentDevice().value_or(""), idOf(kClsidA));
}

TEST_F(ASIOManagerTest, RefusesAnUnlistedFormatOfADriverThatIsProbedAndFailed) {
  auto manager = createAudioDriverManager();
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidB), 48000, 256),
            SessionGraphError::InvalidParameter)
      << "with nothing open the probe fails and nothing is selectable";
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidA), 12345, 256),
            SessionGraphError::InvalidParameter);
  EXPECT_FALSE(manager->getCurrentDevice().has_value());
}

TEST_F(ASIOManagerTest, SwitchesFromOneAsioDriverToAnother) {
  broken_->spec.create_result = S_OK; // B is a working driver now
  auto manager = createAudioDriverManager();
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(manager->getActiveDriver()->start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(manager->getActiveDriver()->isRunning());

  // B has never been probed and cannot be while A is open: B's own initialize
  // checks the format. The running A is stopped by the manager first.
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidB), 96000, 512), SessionGraphError::OK);
  IAudioDriver* active = manager->getActiveDriver();
  ASSERT_NE(active, nullptr);
  EXPECT_EQ(manager->getCurrentDevice().value_or(""), idOf(kClsidB));
  EXPECT_EQ(manager->getCurrentSampleRate(), 96000u);
  EXPECT_EQ(manager->getCurrentBufferSize(), 512u);
  EXPECT_EQ(active->getConfig().sample_rate, 96000u);
  EXPECT_EQ(active->getConfig().output_device_id, idOf(kClsidB));
  EXPECT_EQ(good_->stop_calls.load(), 1);
  EXPECT_EQ(good_->destroyed.load(), 2) << "the probe's driver and the released previous driver";
  EXPECT_EQ(backend_->createCalls(kClsidB), 1);

  ASSERT_EQ(active->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*broken_, 0));
  EXPECT_GT(callback.calls, 0);
  ASSERT_EQ(active->stop(), SessionGraphError::OK);

  // And back again, through a driver whose facts are now unknown.
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
  EXPECT_EQ(manager->getCurrentDevice().value_or(""), idOf(kClsidA));
}

TEST_F(ASIOManagerTest, ChangesTheRateAndBufferSizeOfTheOpenDriver) {
  auto manager = createAudioDriverManager();
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
  RecordingCallback callback;
  ASSERT_EQ(manager->getActiveDriver()->start(&callback), SessionGraphError::OK);
  EXPECT_EQ(backend_->createCalls(kClsidA), 2) << "one probe, one open";

  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 96000, 512), SessionGraphError::OK);
  IAudioDriver* active = manager->getActiveDriver();
  ASSERT_NE(active, nullptr);
  EXPECT_EQ(active->getConfig().sample_rate, 96000u);
  EXPECT_EQ(active->getConfig().buffer_size, 512u);
  EXPECT_EQ(manager->getCurrentSampleRate(), 96000u);
  EXPECT_EQ(manager->getCurrentBufferSize(), 512u);
  EXPECT_EQ(good_->buffer_size, 512);
  EXPECT_EQ(backend_->createCalls(kClsidA), 3) << "the open driver was not probed again";
  EXPECT_EQ(good_->stop_calls.load(), 1);

  ASSERT_EQ(active->start(&callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(drive(*good_, 0));
  EXPECT_GT(callback.calls, 0);
  ASSERT_EQ(active->stop(), SessionGraphError::OK);

  // The open driver's live facts validate the new format.
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidA), 88200, 512),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(manager->getActiveDriver(), active);
}

TEST_F(ASIOManagerTest, AFailedCandidateRestoresThePreviousRoute) {
  broken_->spec.create_result = S_OK;
  auto manager = createAudioDriverManager();
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
  IAudioDriver* previous = manager->getActiveDriver();
  RecordingCallback callback;
  ASSERT_EQ(previous->start(&callback), SessionGraphError::OK);

  broken_->spec.init_succeeds = false; // B's device is not connected
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidB), 48000, 256), SessionGraphError::NotReady);

  // The previous route is still the active one, open again but stopped: the
  // host starts it. It is not left in a dangling state.
  EXPECT_EQ(manager->getActiveDriver(), previous);
  EXPECT_EQ(manager->getCurrentDevice().value_or(""), idOf(kClsidA));
  EXPECT_EQ(manager->getCurrentSampleRate(), 48000u);
  EXPECT_FALSE(previous->isRunning());
  const AudioIoRouteState route = previous->getAudioIoRouteState();
  EXPECT_EQ(route.state, AudioRouteState::Inactive);
  EXPECT_EQ(route.active_output_device_id, idOf(kClsidA));
  EXPECT_EQ(route.actual_sample_rate, 48000u);
  EXPECT_EQ(route.actual_buffer_size, 256u);
  EXPECT_EQ(broken_->destroyed.load(), 1) << "the failed candidate was released";
  ASSERT_EQ(previous->start(&callback), SessionGraphError::OK);
  const int calls = callback.calls;
  ASSERT_NO_FATAL_FAILURE(drive(*good_, 0));
  EXPECT_GT(callback.calls, calls);
  ASSERT_EQ(previous->stop(), SessionGraphError::OK);
}

TEST_F(ASIOManagerTest, ALostPreviousRouteIsReportedNotLeftDangling) {
  broken_->spec.create_result = S_OK;
  auto manager = createAudioDriverManager();
  ASSERT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
  IAudioDriver* previous = manager->getActiveDriver();
  RecordingCallback callback;
  ASSERT_EQ(previous->start(&callback), SessionGraphError::OK);

  // Both the candidate and the previous device are gone.
  broken_->spec.init_succeeds = false;
  good_->spec.create_result = E_FAIL;
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidB), 48000, 256), SessionGraphError::NotReady);

  EXPECT_EQ(manager->getActiveDriver(), previous) << "the manager still owns a valid driver";
  EXPECT_FALSE(previous->isRunning());
  const AudioIoRouteState route = previous->getAudioIoRouteState();
  EXPECT_EQ(route.state, AudioRouteState::OutputUnavailable);
  EXPECT_FALSE(route.detail.empty());
  EXPECT_TRUE(route.active_output_device_id.empty());
  EXPECT_EQ(previous->getTelemetry().route_outcome,
            AudioRouteRuntimeOutcome::OutputRouteUnavailable);
  EXPECT_EQ(previous->start(&callback), SessionGraphError::NotReady);

  // The host recovers by selecting a working device again.
  good_->spec.create_result = S_OK;
  EXPECT_EQ(manager->setActiveDevice(idOf(kClsidA), 48000, 256), SessionGraphError::OK);
}

} // namespace
} // namespace orpheus

#endif
