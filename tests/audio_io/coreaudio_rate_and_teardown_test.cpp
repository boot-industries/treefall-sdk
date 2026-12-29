// SPDX-License-Identifier: MIT
//
// Drives the production CoreAudio driver end to end - route resolution, rate
// writes, unit setup, render callback, loss and teardown - against injected
// devices and synthetic units, so no audio hardware is touched.
#include <gtest/gtest.h>

#include "../support/rt_guard.hpp"
#include "../support/transport_audio_adapter.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"
#include "coreaudio/coreaudio_driver.h"
#include "coreaudio/coreaudio_teardown.h"
#include "coreaudio_property_api_test_support.h"

#include <orpheus/transport_controller.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

namespace orpheus {

struct CoreAudioDriverTestAccess {
  static void inject(CoreAudioDriver& driver, detail::CoreAudioDriverControlTestHooks hooks,
                     detail::AudioOutputUnitStartFunction start_unit) {
    driver.control_test_hooks_ = hooks;
    driver.audio_unit_start_ = start_unit;
  }
};

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using tests::support::UniqueTempDir;

// Generous against scheduler noise, far below the 3 s the native stop is held.
constexpr auto kPrompt = 500ms;

// A HAL output unit as the driver sees it. Native stops can be held to stand in
// for a device that left; every other call succeeds at once.
struct FakeUnit {
  AudioStreamBasicDescription output_format{};
  AURenderCallbackStruct render{};
  std::atomic<int> starts{0};
  std::atomic<int> stops{0};
  std::atomic<int> disposals{0};

  static inline std::mutex mutex;
  static inline std::condition_variable changed;
  static inline std::vector<std::unique_ptr<FakeUnit>> units;
  static inline bool hold_stops = false;
  static inline int stops_entered = 0;
  static inline OSStatus initialize_status = noErr;

  static void reset() {
    std::lock_guard<std::mutex> lock(mutex);
    units.clear();
    hold_stops = false;
    stops_entered = 0;
    initialize_status = noErr;
  }
  static FakeUnit& from(AudioUnit unit) {
    return *reinterpret_cast<FakeUnit*>(unit);
  }
  static FakeUnit& at(size_t index) {
    std::lock_guard<std::mutex> lock(mutex);
    return *units.at(index);
  }
  static void holdStops() {
    std::lock_guard<std::mutex> lock(mutex);
    hold_stops = true;
  }
  static void releaseStops() {
    std::lock_guard<std::mutex> lock(mutex);
    hold_stops = false;
    changed.notify_all();
  }
  static bool waitForStop() {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, 5s, [] { return stops_entered > 0; });
  }

  static OSStatus create(AudioUnit* unit) {
    std::lock_guard<std::mutex> lock(mutex);
    units.push_back(std::make_unique<FakeUnit>());
    *unit = reinterpret_cast<AudioUnit>(units.back().get());
    return noErr;
  }
  static OSStatus setProperty(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                              AudioUnitElement, const void* data, UInt32 size) {
    FakeUnit& fake = from(unit);
    if (property == kAudioUnitProperty_StreamFormat && scope == kAudioUnitScope_Input) {
      std::memcpy(&fake.output_format, data, size);
    } else if (property == kAudioUnitProperty_SetRenderCallback) {
      std::memcpy(&fake.render, data, size);
    }
    return noErr;
  }
  static OSStatus getProperty(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope,
                              AudioUnitElement, void* data, UInt32* size) {
    if (property == kAudioUnitProperty_StreamFormat) {
      std::memcpy(data, &from(unit).output_format, *size);
      return noErr;
    }
    if (property == kAudioUnitProperty_Latency) {
      *static_cast<Float64*>(data) = 0.0;
      return noErr;
    }
    return kAudioUnitErr_InvalidProperty;
  }
  static OSStatus initialize(AudioUnit) {
    return initialize_status;
  }
  static OSStatus start(AudioUnit unit) {
    from(unit).starts.fetch_add(1);
    return noErr;
  }
  static OSStatus stop(AudioUnit unit) {
    std::unique_lock<std::mutex> lock(mutex);
    ++stops_entered;
    changed.notify_all();
    changed.wait(lock, [] { return !hold_stops; });
    from(unit).stops.fetch_add(1);
    return noErr;
  }
  static OSStatus uninitialize(AudioUnit) {
    return noErr;
  }
  static OSStatus dispose(AudioUnit unit) {
    from(unit).disposals.fetch_add(1);
    return noErr;
  }
  static detail::CoreAudioDriverControlTestHooks hooks() {
    detail::CoreAudioDriverControlTestHooks hooks;
    hooks.createUnit = &create;
    hooks.setUnitProperty = &setProperty;
    hooks.getUnitProperty = &getProperty;
    hooks.initializeUnit = &initialize;
    hooks.stopUnit = &stop;
    hooks.uninitializeUnit = &uninitialize;
    hooks.disposeUnit = &dispose;
    return hooks;
  }
};

struct DeviceFacts {
  AudioDeviceID id = 0;
  std::string uid;
  uint32_t channels = 2;
  std::vector<detail::CoreAudioEndpointRange> ranges;
  bool running = false;
  bool settable = true;
};

std::vector<detail::CoreAudioEndpointRange> ranges(std::initializer_list<uint32_t> rates) {
  std::vector<detail::CoreAudioEndpointRange> result;
  for (const uint32_t rate : rates) {
    result.push_back({static_cast<double>(rate), static_cast<double>(rate)});
  }
  return result;
}

// Output devices whose rate lives in the property fake, so a rate the driver
// writes is the rate the next resolution reads.
class FakeDevices final : public detail::ICoreAudioRouteQuery {
public:
  explicit FakeDevices(std::shared_ptr<test_support::FakeCoreAudioPropertyApi> properties)
      : properties_(std::move(properties)) {}

  void add(DeviceFacts facts, uint32_t rate) {
    const AudioStreamID stream = facts.id + 1000;
    properties_->setAlive(facts.id, 1);
    properties_->setRate(facts.id, rate);
    properties_->setRateSettable(facts.id, facts.settable);
    properties_->setBuffer(facts.id, 512);
    properties_->setBufferRange(facts.id, 16, 4096);
    properties_->setBufferRange(facts.id, 16, 4096, kAudioObjectPropertyScopeOutput);
    properties_->setDeviceUID(facts.id, facts.uid);
    properties_->setLatency(facts.id, kAudioObjectPropertyScopeOutput, 0);
    properties_->setSafetyOffset(facts.id, kAudioObjectPropertyScopeOutput, 0);
    properties_->setStreams(facts.id, kAudioObjectPropertyScopeOutput, {stream});
    properties_->setStreamLatency(stream, 0);
    AudioStreamBasicDescription format{};
    format.mSampleRate = rate;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mChannelsPerFrame = facts.channels;
    properties_->setFormat(stream, kAudioStreamPropertyVirtualFormat, format);
    properties_->setFormat(stream, kAudioStreamPropertyPhysicalFormat, format);
    devices_.push_back(std::move(facts));
  }
  void setRunning(AudioDeviceID id, bool running) {
    std::lock_guard<std::mutex> lock(running_mutex_);
    for (auto& device : devices_) {
      if (device.id == id) {
        device.running = running;
      }
    }
  }
  double rate(AudioDeviceID id) const {
    const AudioObjectPropertyAddress address =
        propertyAddress(kAudioDevicePropertyNominalSampleRate);
    Float64 value = 0.0;
    UInt32 size = sizeof(value);
    EXPECT_EQ(properties_->getPropertyData(id, &address, &size, &value), noErr);
    return value;
  }

  detail::CoreAudioRouteQueryResult<detail::ResolvedCoreAudioEndpoint>
  resolveDefault(bool) const override {
    return ok(detail::ResolvedCoreAudioEndpoint{devices_.front().id, devices_.front().uid});
  }
  detail::CoreAudioRouteQueryResult<detail::ResolvedCoreAudioEndpoint>
  resolveDeviceUID(std::string_view uid) const override {
    for (const auto& device : devices_) {
      if (device.uid == uid) {
        return ok(detail::ResolvedCoreAudioEndpoint{device.id, device.uid});
      }
    }
    return {detail::CoreAudioRouteQueryStatus::Missing, {}};
  }
  detail::CoreAudioRouteQueryResult<uint32_t>
  channelCount(AudioDeviceID id, AudioObjectPropertyScope) const override {
    return ok(facts(id).channels);
  }
  detail::CoreAudioRouteQueryResult<std::vector<detail::CoreAudioEndpointRange>>
  advertisedSampleRateRanges(AudioDeviceID id) const override {
    return ok(facts(id).ranges);
  }
  detail::CoreAudioRouteQueryResult<double> currentSampleRate(AudioDeviceID id) const override {
    return ok(rate(id));
  }
  detail::CoreAudioRouteQueryResult<bool> isRunningSomewhere(AudioDeviceID id) const override {
    std::lock_guard<std::mutex> lock(running_mutex_);
    return ok(facts(id).running);
  }
  detail::CoreAudioRouteQueryResult<uint32_t> transportType(AudioDeviceID) const override {
    return ok(uint32_t{kAudioDeviceTransportTypeThunderbolt});
  }
  detail::CoreAudioRouteQueryResult<std::vector<AudioDeviceID>>
  relatedDeviceIDs(AudioDeviceID id) const override {
    return ok(std::vector<AudioDeviceID>{id});
  }
  detail::CoreAudioRouteQueryResult<detail::CoreAudioStreamFormat>
  physicalStreamFormat(AudioDeviceID id, AudioObjectPropertyScope) const override {
    return ok(detail::CoreAudioStreamFormat{static_cast<uint32_t>(rate(id)),
                                            static_cast<uint16_t>(facts(id).channels)});
  }
  detail::CoreAudioRouteQueryResult<detail::CoreAudioStreamFormat>
  virtualStreamFormat(AudioDeviceID id, AudioObjectPropertyScope scope) const override {
    return physicalStreamFormat(id, scope);
  }
  detail::CoreAudioRouteQueryResult<bool>
  nominalSampleRateSettable(AudioDeviceID id) const override {
    return ok(facts(id).settable);
  }

private:
  template <typename T> static detail::CoreAudioRouteQueryResult<T> ok(T value) {
    return {detail::CoreAudioRouteQueryStatus::Success, std::move(value)};
  }
  const DeviceFacts& facts(AudioDeviceID id) const {
    return *std::find_if(devices_.begin(), devices_.end(),
                         [&](const DeviceFacts& device) { return device.id == id; });
  }

  std::shared_ptr<test_support::FakeCoreAudioPropertyApi> properties_;
  std::vector<DeviceFacts> devices_;
  mutable std::mutex running_mutex_;
};

constexpr AudioDeviceID kDevice = 7201;

class CoreAudioInjectedDeviceTest : public ::testing::Test {
protected:
  void SetUp() override {
    FakeUnit::reset();
  }
  void TearDown() override {
    FakeUnit::releaseStops();
    detail::CoreAudioTeardownRegistry::instance().waitForRetirements();
  }

  std::unique_ptr<CoreAudioDriver> makeDriver() {
    auto driver = std::make_unique<CoreAudioDriver>(devices, properties);
    CoreAudioDriverTestAccess::inject(*driver, FakeUnit::hooks(), &FakeUnit::start);
    return driver;
  }
  void addDevice(uint32_t rate, uint32_t channels = 2, bool running = false, bool settable = true) {
    devices->add({kDevice, "device", channels, ranges({44100, 48000, 88200, 96000, 176400, 192000}),
                  running, settable},
                 rate);
  }
  void loseDevice() {
    properties->setAlive(kDevice, 0);
    properties->notify(kDevice, kAudioDevicePropertyDeviceIsAlive);
  }
  double deviceRate() const {
    return devices->rate(kDevice);
  }

  std::shared_ptr<test_support::FakeCoreAudioPropertyApi> properties =
      std::make_shared<test_support::FakeCoreAudioPropertyApi>();
  std::shared_ptr<FakeDevices> devices = std::make_shared<FakeDevices>(properties);
};

AudioDriverConfig sessionConfig(uint32_t rate, uint16_t channels = 2, uint16_t buffer = 256) {
  AudioDriverConfig config;
  config.sample_rate = rate;
  config.buffer_size = buffer;
  config.num_inputs = 0;
  config.num_outputs = channels;
  config.output_device_id = "device";
  config.sample_rate_policy = AudioSampleRatePolicy::RequestExactRateOrConvert;
  return config;
}

// Host that plays a different sine on every channel.
class ToneHost final : public IAudioCallback {
public:
  ToneHost(uint32_t rate, std::vector<double> frequencies, double level)
      : rate_(rate), frequencies_(std::move(frequencies)), level_(level) {}

  void processAudio(const AudioProcessBlock& block) noexcept override {
    calls.fetch_add(1, std::memory_order_relaxed);
    for (uint16_t channel = 0; channel < block.num_output_channels; ++channel) {
      const double step = 2.0 * std::numbers::pi * frequencies_[channel] / rate_;
      for (uint32_t frame = 0; frame < block.num_frames; ++frame) {
        block.output_buffers[channel][frame] =
            static_cast<float>(level_ * std::sin(step * static_cast<double>(position_ + frame)));
      }
    }
    position_ += block.num_frames;
  }

  std::atomic<uint32_t> calls{0};

private:
  const double rate_;
  const std::vector<double> frequencies_;
  const double level_;
  uint64_t position_ = 0;
};

// The device side: pulls blocks through the callback the driver installed.
class DevicePull {
public:
  DevicePull(FakeUnit& unit, uint16_t channels, uint32_t block)
      : unit_(unit), channels_(channels), block_(block),
        list_(sizeof(AudioBufferList) + (channels - 1) * sizeof(AudioBuffer)),
        lanes_(channels, std::vector<float>(block)) {}

  // Every lane starts from a sentinel, so a value the callback did not write shows.
  void pull() {
    auto* list = reinterpret_cast<AudioBufferList*>(list_.data());
    list->mNumberBuffers = channels_;
    for (uint16_t lane = 0; lane < channels_; ++lane) {
      std::fill(lanes_[lane].begin(), lanes_[lane].end(), kSentinel);
      list->mBuffers[lane] = {1, static_cast<UInt32>(block_ * sizeof(float)), lanes_[lane].data()};
    }
    AudioUnitRenderActionFlags flags = 0;
    AudioTimeStamp time{};
    EXPECT_EQ(unit_.render.inputProc(unit_.render.inputProcRefCon, &flags, &time, 0, block_, list),
              noErr);
  }
  std::vector<std::vector<float>> record(uint32_t frames) {
    std::vector<std::vector<float>> recording(channels_);
    for (uint32_t done = 0; done < frames; done += block_) {
      pull();
      for (uint16_t lane = 0; lane < channels_; ++lane) {
        recording[lane].insert(recording[lane].end(), lanes_[lane].begin(), lanes_[lane].end());
      }
    }
    return recording;
  }
  bool silent() const {
    return std::all_of(lanes_.begin(), lanes_.end(), [](const std::vector<float>& lane) {
      return std::all_of(lane.begin(), lane.end(), [](float sample) { return sample == 0.0f; });
    });
  }

  static constexpr float kSentinel = -7.0f;

private:
  FakeUnit& unit_;
  const uint16_t channels_;
  const uint32_t block_;
  alignas(AudioBufferList) std::vector<std::byte> list_;
  std::vector<std::vector<float>> lanes_;
};

struct ToneFit {
  double level = 0.0;
  double delay_seconds = 0.0; ///< modulo one period
  double residual = 0.0;      ///< RMS of everything that is not the tone
};

// Least-squares fit of one sine after the converter's start-up transient. The
// residual collects pitch error, distortion and crosstalk.
ToneFit fitTone(const std::vector<float>& samples, double frequency, double rate) {
  constexpr size_t kSkip = 2048;
  const double step = 2.0 * std::numbers::pi * frequency / rate;
  double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0;
  for (size_t n = kSkip; n < samples.size(); ++n) {
    const double s = std::sin(step * static_cast<double>(n));
    const double c = std::cos(step * static_cast<double>(n));
    ss += s * s, cc += c * c, sc += s * c;
    xs += samples[n] * s, xc += samples[n] * c;
  }
  const double determinant = ss * cc - sc * sc;
  const double a = (xs * cc - xc * sc) / determinant;
  const double b = (xc * ss - xs * sc) / determinant;
  double error = 0;
  for (size_t n = kSkip; n < samples.size(); ++n) {
    const double tone =
        a * std::sin(step * static_cast<double>(n)) + b * std::cos(step * static_cast<double>(n));
    error += (samples[n] - tone) * (samples[n] - tone);
  }
  ToneFit fit;
  fit.level = std::hypot(a, b);
  double phase = -std::atan2(b, a);
  if (phase < 0) {
    phase += 2.0 * std::numbers::pi;
  }
  fit.delay_seconds = phase / (2.0 * std::numbers::pi * frequency);
  fit.residual = std::sqrt(error / static_cast<double>(samples.size() - kSkip));
  return fit;
}

// ----------------------------------------------------------------------------
// Rates above 48 kHz
// ----------------------------------------------------------------------------

TEST_F(CoreAudioInjectedDeviceTest, IdleHighRateDeviceIsSetToTheSessionRate) {
  addDevice(96000);
  auto driver = makeDriver();
  const auto probe = driver->probeRoute(sessionConfig(48000));
  EXPECT_EQ(probe.status, AudioRouteCompatibilityStatus::Compatible);
  EXPECT_EQ(probe.current_output_sample_rate, 96000u);
  EXPECT_FALSE(probe.output_conversion_required);

  ASSERT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  EXPECT_EQ(deviceRate(), 48000.0);
  EXPECT_FALSE(driver->getAudioIoRouteState().output_conversion_active);
}

TEST_F(CoreAudioInjectedDeviceTest, FixedHighRateDeviceIsConvertedAtPitchAndLevel) {
  for (const uint32_t session : {44100u, 48000u}) {
    for (const uint32_t device : {88200u, 96000u, 176400u, 192000u}) {
      SCOPED_TRACE(testing::Message() << session << " -> " << device);
      FakeUnit::reset();
      properties = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
      devices = std::make_shared<FakeDevices>(properties);
      addDevice(device, 2, false, /*settable=*/false);
      auto driver = makeDriver();
      ASSERT_EQ(driver->initialize(sessionConfig(session)), SessionGraphError::OK);
      const auto state = driver->getAudioIoRouteState();
      EXPECT_EQ(state.actual_sample_rate, session);
      EXPECT_EQ(state.output_physical_sample_rate, device);
      EXPECT_TRUE(state.output_conversion_active);
      EXPECT_EQ(deviceRate(), device);

      ToneHost host(session, {1000.0, 15000.0}, 0.5);
      ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
      DevicePull pull(FakeUnit::at(0), 2, 256);
      const auto recording = pull.record(device / 8);
      for (const auto& [lane, frequency] : {std::pair{0, 1000.0}, std::pair{1, 15000.0}}) {
        const ToneFit fit = fitTone(recording[lane], frequency, device);
        EXPECT_NEAR(20.0 * std::log10(fit.level / 0.5), 0.0, 0.01) << frequency;
        EXPECT_LT(fit.residual, 1.0e-4) << frequency;
      }
      EXPECT_EQ(driver->getTelemetry().output_conversion_failures, 0u);
      ASSERT_EQ(driver->stop(), SessionGraphError::OK);
    }
  }
}

TEST_F(CoreAudioInjectedDeviceTest, MatchingHighRateNeedsNoConverter) {
  addDevice(96000, 2, /*running=*/true, /*settable=*/false);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(96000)), SessionGraphError::OK);
  const auto state = driver->getAudioIoRouteState();
  EXPECT_FALSE(state.output_conversion_active);
  EXPECT_EQ(state.output_physical_sample_rate, 96000u);
  EXPECT_EQ(deviceRate(), 96000.0);

  ToneHost host(96000, {1000.0, 1000.0}, 0.5);
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  const auto recording = DevicePull(FakeUnit::at(0), 2, 256).record(8192);
  EXPECT_LT(fitTone(recording[0], 1000.0, 96000).residual, 1.0e-6);
}

// Whatever probeRoute() accepts must open, and whatever it refuses must not.
TEST_F(CoreAudioInjectedDeviceTest, ProbeAgreesWithInitializeAtEveryRate) {
  int accepted = 0;
  int refused = 0;
  for (const auto policy :
       {AudioSampleRatePolicy::PreserveDeviceRate, AudioSampleRatePolicy::RequestExactRate,
        AudioSampleRatePolicy::RequestExactRateOrConvert}) {
    for (const uint32_t session : {44100u, 48000u, 96000u}) {
      for (const uint32_t device : {44100u, 48000u, 96000u, 192000u}) {
        for (const bool running : {false, true}) {
          for (const bool settable : {false, true}) {
            for (const uint32_t requested : {0u, 44100u, 96000u, 192000u}) {
              if (requested != 0 && policy != AudioSampleRatePolicy::RequestExactRateOrConvert) {
                continue;
              }
              FakeUnit::reset();
              properties = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
              properties->setHogModeAllowed(0);
              devices = std::make_shared<FakeDevices>(properties);
              addDevice(device, 24, running, settable);
              auto driver = makeDriver();
              auto config = sessionConfig(session, 24);
              config.sample_rate_policy = policy;
              if (requested != 0) {
                config.output_device_sample_rate = requested;
              }
              const bool compatible =
                  driver->probeRoute(config).status == AudioRouteCompatibilityStatus::Compatible;
              const bool opened = driver->initialize(config) == SessionGraphError::OK;
              ASSERT_EQ(compatible, opened)
                  << "policy " << static_cast<int>(policy) << " session " << session << " device "
                  << device << " running " << running << " settable " << settable << " requested "
                  << requested;
              (opened ? accepted : refused) += 1;
              if (!opened) {
                EXPECT_EQ(deviceRate(), device);
              }
            }
          }
        }
      }
    }
  }
  EXPECT_GT(accepted, 0);
  EXPECT_GT(refused, 0);
}

// ----------------------------------------------------------------------------
// More than two outputs
// ----------------------------------------------------------------------------

TEST_F(CoreAudioInjectedDeviceTest, WideOutputKeepsEveryChannelApartAndAligned) {
  struct Case {
    uint16_t channels;
    uint32_t device;
  };
  for (const auto& [channels, device] : {Case{24, 44100}, Case{64, 96000}}) {
    SCOPED_TRACE(testing::Message() << channels << " channels at " << device);
    FakeUnit::reset();
    properties = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
    devices = std::make_shared<FakeDevices>(properties);
    addDevice(device, channels, /*running=*/true);
    auto driver = makeDriver();
    ASSERT_EQ(driver->initialize(sessionConfig(48000, channels, 128)), SessionGraphError::OK);
    ASSERT_TRUE(driver->getAudioIoRouteState().output_conversion_active);

    std::vector<double> tones(channels);
    for (uint16_t channel = 0; channel < channels; ++channel) {
      tones[channel] = 400.0 + 130.0 * channel;
    }
    ToneHost host(48000, tones, 0.5);
    ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
    DevicePull pull(FakeUnit::at(0), channels, 128);
    const auto recording = pull.record(12000);

    // Every tone starts at phase zero on the same host frame, so on the device
    // each must cross zero on the same device frame.
    for (uint16_t channel = 0; channel < channels; ++channel) {
      const ToneFit fit = fitTone(recording[channel], tones[channel], device);
      EXPECT_NEAR(20.0 * std::log10(fit.level / 0.5), 0.0, 0.01) << "channel " << channel;
      EXPECT_LT(fit.residual, 5.0e-6) << "channel " << channel;
      const double period = 1.0 / tones[channel];
      const double offset = std::remainder(fit.delay_seconds, period);
      EXPECT_LT(std::abs(offset) * device, 1.0e-3) << "channel " << channel;
    }
    ASSERT_EQ(driver->stop(), SessionGraphError::OK);
  }
}

TEST_F(CoreAudioInjectedDeviceTest, WideConvertedCallbackDoesNotAllocate) {
  addDevice(96000, 64, /*running=*/true);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(48000, 64, 64)), SessionGraphError::OK);
  ToneHost host(48000, std::vector<double>(64, 440.0), 0.25);
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  DevicePull pull(FakeUnit::at(0), 64, 64);
  pull.pull();
  tests::support::RtGuardState::reset();
  {
    const tests::support::RtSection callback;
    for (int block = 0; block < 32; ++block) {
      pull.pull();
    }
  }
  EXPECT_EQ(tests::support::RtGuardState::totalViolations(), 0u);
  EXPECT_EQ(driver->getTelemetry().output_conversion_failures, 0u);
}

TEST_F(CoreAudioInjectedDeviceTest, ConversionBeyondTheRoutingLimitIsRefusedByTheProbe) {
  addDevice(96000, 65, /*running=*/true);
  auto driver = makeDriver();
  EXPECT_EQ(driver->probeRoute(sessionConfig(48000, 65)).status,
            AudioRouteCompatibilityStatus::SampleRateUnsupported);
  EXPECT_EQ(driver->initialize(sessionConfig(48000, 65)), SessionGraphError::InvalidParameter);
}

// ----------------------------------------------------------------------------
// A device rate of its own
// ----------------------------------------------------------------------------

AudioDriverConfig deviceRateConfig(uint32_t session, uint32_t device, uint16_t channels = 2) {
  auto config = sessionConfig(session, channels);
  config.output_device_sample_rate = device;
  return config;
}

TEST_F(CoreAudioInjectedDeviceTest, DeviceRunsAtTheRequestedRateAndTheSessionKeepsItsOwn) {
  addDevice(48000, 24);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(48000, 24)), SessionGraphError::OK);
  const uint32_t plain_latency = driver->getLatencySamples();

  AudioOutputRouteRequest request;
  request.output_device_id = "device";
  for (uint16_t channel = 0; channel < 24; ++channel) {
    request.output_channel_map.push_back(channel);
  }
  request.requested_sample_rate = 48000;
  request.requested_buffer_size = 256;
  request.output_device_sample_rate = 96000;
  ASSERT_EQ(driver->initializeAudioOutput(request), SessionGraphError::OK);
  EXPECT_EQ(deviceRate(), 96000.0);

  const auto state = driver->getAudioIoRouteState();
  EXPECT_EQ(state.requested_sample_rate, 48000u);
  EXPECT_EQ(state.actual_sample_rate, 48000u);
  EXPECT_EQ(state.output_physical_sample_rate, 96000u);
  EXPECT_TRUE(state.output_conversion_active);
  ASSERT_TRUE(state.latency.output_converter_frames.has_value());
  EXPECT_GT(*state.latency.output_converter_frames, 0u);
  // 256 device frames last half as long at 96 kHz; the converter comes on top.
  EXPECT_EQ(driver->getLatencySamples(),
            plain_latency / 2 + *state.latency.output_converter_frames);
}

TEST_F(CoreAudioInjectedDeviceTest, UnavailableDeviceRateIsRefusedAndTheRateIsLeftAlone) {
  struct Case {
    const char* name;
    bool running;
    bool settable;
    uint32_t requested;
  };
  for (const Case& refusal : {Case{"in use", true, true, 96000}, Case{"fixed", false, false, 96000},
                              Case{"not offered", false, true, 32000}}) {
    SCOPED_TRACE(refusal.name);
    FakeUnit::reset();
    properties = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
    devices = std::make_shared<FakeDevices>(properties);
    addDevice(48000, 2, refusal.running, refusal.settable);
    auto driver = makeDriver();
    const auto config = deviceRateConfig(48000, refusal.requested);
    EXPECT_EQ(driver->probeRoute(config).status,
              AudioRouteCompatibilityStatus::OutputDeviceRateUnavailable);
    EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
    EXPECT_EQ(driver->getTelemetry().route_outcome,
              AudioRouteRuntimeOutcome::OutputDeviceRateUnavailable);
    EXPECT_TRUE(properties->writeLedger().empty());
    EXPECT_EQ(deviceRate(), 48000.0);
    // The same driver still opens the route without the request.
    EXPECT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  }
}

TEST_F(CoreAudioInjectedDeviceTest, FailureAfterTheRateWasSetPutsItBack) {
  addDevice(48000);
  auto driver = makeDriver();
  FakeUnit::initialize_status = kAudioUnitErr_FailedInitialization;
  EXPECT_NE(driver->initialize(deviceRateConfig(48000, 96000)), SessionGraphError::OK);
  const auto writes = properties->writeLedger();
  EXPECT_TRUE(std::any_of(writes.begin(), writes.end(), [](const auto& write) {
    return write.address.mSelector == kAudioDevicePropertyNominalSampleRate;
  }));
  EXPECT_EQ(deviceRate(), 48000.0);
}

TEST_F(CoreAudioInjectedDeviceTest, DeviceRateNeedsTheConvertingPolicy) {
  addDevice(48000);
  auto driver = makeDriver();
  auto config = deviceRateConfig(48000, 96000);
  config.sample_rate_policy = AudioSampleRatePolicy::PreserveDeviceRate;
  EXPECT_EQ(driver->initialize(config), SessionGraphError::InvalidParameter);
  EXPECT_NE(driver->probeRoute(config).status, AudioRouteCompatibilityStatus::Compatible);
  EXPECT_EQ(driver->initialize(deviceRateConfig(48000, 0)), SessionGraphError::InvalidParameter);
  EXPECT_EQ(deviceRate(), 48000.0);
}

TEST_F(CoreAudioInjectedDeviceTest, TransportClipsAndVoicesSurviveADeviceRateChange) {
  constexpr uint32_t kSession = 48000;
  constexpr double kTone = 750.0;
  const UniqueTempDir directory("coreaudio-rate-swap");
  const std::string path =
      tests::support::WriteWav(directory / "tone.wav", tests::support::WavSampleFormat::Float32,
                               kSession, 2, kSession * 8, [](uint64_t frame, uint16_t) {
                                 return 0.25 * std::sin(2.0 * std::numbers::pi * kTone *
                                                        static_cast<double>(frame) / kSession);
                               });
  TransportConfig transport_config;
  transport_config.sampleRate = kSession;
  transport_config.masterClippingProtection = false;
  auto transport = createTransportController(nullptr, transport_config);
  ASSERT_NE(transport, nullptr);
  constexpr ClipHandle kPlaying = 1;
  constexpr ClipHandle kIdle = 2;
  ASSERT_EQ(transport->registerClipAudio(kPlaying, path), SessionGraphError::OK);
  ASSERT_EQ(transport->registerClipAudio(kIdle, path), SessionGraphError::OK);
  tests::support::TransportAudioAdapter host(dynamic_cast<TransportController*>(transport.get()));

  addDevice(48000);
  auto before = makeDriver();
  ASSERT_EQ(before->initialize(sessionConfig(kSession)), SessionGraphError::OK);
  ASSERT_EQ(before->start(&host), SessionGraphError::OK);
  ASSERT_EQ(transport->startClip(kPlaying), SessionGraphError::OK);
  (void)DevicePull(FakeUnit::at(0), 2, 256).record(kSession / 4);
  ASSERT_TRUE(transport->isClipPlaying(kPlaying));
  const int64_t position = transport->getClipPosition(kPlaying);
  ASSERT_GT(position, 0);

  // A refused rate leaves the playing route and the device as they were.
  devices->setRunning(kDevice, true);
  auto after = makeDriver();
  EXPECT_EQ(after->initialize(deviceRateConfig(kSession, 96000)),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(deviceRate(), 48000.0);
  EXPECT_TRUE(before->isRunning());

  ASSERT_EQ(before->stop(), SessionGraphError::OK);
  devices->setRunning(kDevice, false);
  ASSERT_EQ(after->initialize(deviceRateConfig(kSession, 96000)), SessionGraphError::OK);
  ASSERT_EQ(after->start(&host), SessionGraphError::OK);
  before.reset();
  EXPECT_EQ(deviceRate(), 96000.0);
  EXPECT_EQ(transport->getClipPosition(kPlaying), position) << "no frame lost or repeated";

  const auto recording = DevicePull(FakeUnit::at(1), 2, 256).record(48000);
  EXPECT_TRUE(transport->isClipPlaying(kPlaying));
  // Half a second at the device rate is half a second of the clip.
  EXPECT_NEAR(static_cast<double>(transport->getClipPosition(kPlaying) - position), 24000.0, 512.0);
  const ToneFit fit = fitTone(recording[0], kTone, 96000);
  EXPECT_NEAR(20.0 * std::log10(fit.level / 0.25), 0.0, 0.01);
  EXPECT_LT(fit.residual, 1.0e-4);
  // Registered before the swap, never registered again.
  EXPECT_EQ(transport->startClip(kIdle), SessionGraphError::OK);
  EXPECT_EQ(after->stop(), SessionGraphError::OK);
}

// ----------------------------------------------------------------------------
// Lost routes and native stops that take seconds
// ----------------------------------------------------------------------------

template <typename Call> std::chrono::milliseconds elapsed(Call&& call) {
  const auto begin = Clock::now();
  call();
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
}

template <typename Predicate> bool eventually(Predicate&& predicate) {
  const auto deadline = Clock::now() + 5s;
  while (!predicate()) {
    if (Clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

TEST_F(CoreAudioInjectedDeviceTest, LostDeviceNeverHoldsUpStatusOrStop) {
  addDevice(48000, 24);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(48000, 24)), SessionGraphError::OK);
  ToneHost host(48000, std::vector<double>(24, 440.0), 0.5);
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  const auto running = driver->getActiveRoute();

  FakeUnit::holdStops();
  loseDevice();
  ASSERT_TRUE(FakeUnit::waitForStop());

  AudioIoRouteState state;
  EXPECT_LT(elapsed([&] { state = driver->getAudioIoRouteState(); }), kPrompt);
  EXPECT_EQ(state.state, AudioRouteState::OutputUnavailable);
  EXPECT_TRUE(state.native_teardown_pending);
  EXPECT_EQ(state.active_output_device_id, "device");
  EXPECT_LT(elapsed([&] {
              EXPECT_EQ(driver->getActiveRoute().output_channels, running.output_channels);
            }),
            kPrompt);
  EXPECT_LT(elapsed([&] { EXPECT_GT(driver->getLatencySamples(), 0u); }), kPrompt);
  EXPECT_LT(elapsed([&] { EXPECT_TRUE(driver->getCapabilities().reports_hardware_latency); }),
            kPrompt);
  EXPECT_FALSE(driver->isRunning());
  EXPECT_LT(elapsed([&] { EXPECT_EQ(driver->stop(), SessionGraphError::OK); }), kPrompt);
  EXPECT_TRUE(driver->getAudioIoRouteState().native_teardown_pending);

  FakeUnit::releaseStops();
  EXPECT_TRUE(eventually([&] { return !driver->getAudioIoRouteState().native_teardown_pending; }));
  driver.reset();
  EXPECT_EQ(FakeUnit::at(0).stops.load(), 1);
  EXPECT_EQ(FakeUnit::at(0).disposals.load(), 1);
}

TEST_F(CoreAudioInjectedDeviceTest, DeviceRateChangeNeverHoldsUpStatus) {
  addDevice(48000);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  ToneHost host(48000, {440.0, 440.0}, 0.5);
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  FakeUnit::holdStops();
  properties->setRate(kDevice, 44100);
  properties->notifyRateChange(kDevice);
  ASSERT_TRUE(FakeUnit::waitForStop());
  AudioIoRouteState state;
  EXPECT_LT(elapsed([&] { state = driver->getAudioIoRouteState(); }), kPrompt);
  EXPECT_EQ(state.state, AudioRouteState::ReconfigurationRequired);
  FakeUnit::releaseStops();
  // Reinitialising waits for the old unit, then opens at the new conditions.
  EXPECT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  EXPECT_EQ(FakeUnit::at(0).stops.load(), 1);
}

TEST_F(CoreAudioInjectedDeviceTest, NoHostCallbackAfterStopWhileTheUnitStillRuns) {
  addDevice(48000);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  ToneHost host(48000, {440.0, 440.0}, 0.5);
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  DevicePull pull(FakeUnit::at(0), 2, 256);
  pull.pull();
  ASSERT_FALSE(pull.silent());

  FakeUnit::holdStops();
  EXPECT_LT(elapsed([&] { EXPECT_EQ(driver->stop(), SessionGraphError::OK); }), kPrompt);
  const uint32_t calls = host.calls.load();
  for (int block = 0; block < 8; ++block) {
    pull.pull();
    EXPECT_TRUE(pull.silent()) << "the unit must get silence, not stale or unwritten samples";
  }
  EXPECT_EQ(host.calls.load(), calls);
  // Those late blocks are the end of a healthy route, not a route failure.
  EXPECT_EQ(driver->getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);

  FakeUnit::releaseStops();
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  EXPECT_EQ(FakeUnit::at(0).stops.load(), 1);
  pull.pull();
  EXPECT_FALSE(pull.silent());
}

TEST_F(CoreAudioInjectedDeviceTest, StopWaitsForTheCallbackInFlight) {
  struct HeldHost final : IAudioCallback {
    void processAudio(const AudioProcessBlock&) noexcept override {
      entered.store(true);
      while (!release.load()) {
        std::this_thread::yield();
      }
      finished.store(true);
    }
    std::atomic<bool> entered{false}, release{false}, finished{false};
  } host;
  addDevice(48000);
  auto driver = makeDriver();
  ASSERT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  ASSERT_EQ(driver->start(&host), SessionGraphError::OK);
  std::thread device([&] { DevicePull(FakeUnit::at(0), 2, 256).pull(); });
  ASSERT_TRUE(eventually([&] { return host.entered.load(); }));
  auto stopped = std::async(std::launch::async, [&] {
    (void)driver->stop();
    return host.finished.load();
  });
  EXPECT_EQ(stopped.wait_for(50ms), std::future_status::timeout);
  host.release.store(true);
  EXPECT_TRUE(stopped.get()) << "stop() returned while the host callback was still running";
  device.join();
}

TEST_F(CoreAudioInjectedDeviceTest, DestroyingALostDriverReturnsAndOnlyItsDeviceIsHeld) {
  addDevice(48000);
  devices->add({7301, "other", 2, ranges({48000}), false, true}, 48000);
  std::unique_ptr<IAudioDriver> lost =
      std::make_unique<detail::RetiringCoreAudioDriver>(makeDriver());
  ASSERT_EQ(lost->initialize(sessionConfig(48000)), SessionGraphError::OK);
  auto host = std::make_unique<ToneHost>(48000, std::vector<double>{440.0, 440.0}, 0.5);
  ASSERT_EQ(lost->start(host.get()), SessionGraphError::OK);
  FakeUnit& unit = FakeUnit::at(0);

  FakeUnit::holdStops();
  loseDevice();
  ASSERT_TRUE(FakeUnit::waitForStop());
  EXPECT_LT(elapsed([&] { lost.reset(); }), kPrompt);
  host.reset();
  // The unit outlives the driver object the host owned, and still asks for audio.
  DevicePull late(unit, 2, 256);
  late.pull();
  EXPECT_TRUE(late.silent());
  EXPECT_EQ(unit.disposals.load(), 0);

  auto elsewhere = makeDriver();
  auto config = sessionConfig(48000);
  config.output_device_id = "other";
  EXPECT_LT(elapsed([&] { EXPECT_EQ(elsewhere->initialize(config), SessionGraphError::OK); }),
            kPrompt);

  properties->setAlive(kDevice, 1);
  auto same = makeDriver();
  auto reopened =
      std::async(std::launch::async, [&] { return same->initialize(sessionConfig(48000)); });
  EXPECT_EQ(reopened.wait_for(50ms), std::future_status::timeout);
  FakeUnit::releaseStops();
  EXPECT_EQ(reopened.get(), SessionGraphError::OK);
  EXPECT_EQ(unit.stops.load(), 1);
  EXPECT_EQ(unit.disposals.load(), 1);
}

// A rate can only be written once the stream that kept the device busy is gone,
// even when that stream belongs to another driver that is still stopping.
TEST_F(CoreAudioInjectedDeviceTest, NextDriverSetsTheRateOnceTheLastOneHasStopped) {
  addDevice(48000);
  auto old_driver = makeDriver();
  ASSERT_EQ(old_driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
  ToneHost host(48000, {440.0, 440.0}, 0.5);
  ASSERT_EQ(old_driver->start(&host), SessionGraphError::OK);
  devices->setRunning(kDevice, true);
  FakeUnit::holdStops();
  ASSERT_EQ(old_driver->stop(), SessionGraphError::OK);
  ASSERT_TRUE(FakeUnit::waitForStop());

  auto next = makeDriver();
  auto opened = std::async(std::launch::async,
                           [&] { return next->initialize(deviceRateConfig(48000, 96000)); });
  EXPECT_EQ(opened.wait_for(50ms), std::future_status::timeout);
  devices->setRunning(kDevice, false);
  FakeUnit::releaseStops();
  EXPECT_EQ(opened.get(), SessionGraphError::OK);
  EXPECT_EQ(deviceRate(), 96000.0);
}

// Everything at once, for the sanitizers: a device thread, status readers, a
// loss that races stop(), and destruction while the native stop is running.
TEST_F(CoreAudioInjectedDeviceTest, LossStopStatusAndDestructionRaceCleanly) {
  for (int round = 0; round < 20; ++round) {
    FakeUnit::reset();
    properties = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
    devices = std::make_shared<FakeDevices>(properties);
    addDevice(96000, 2, /*running=*/true);
    auto driver = std::make_unique<detail::RetiringCoreAudioDriver>(makeDriver());
    ASSERT_EQ(driver->initialize(sessionConfig(48000)), SessionGraphError::OK);
    auto host = std::make_unique<ToneHost>(48000, std::vector<double>{440.0, 880.0}, 0.5);
    ASSERT_EQ(driver->start(host.get()), SessionGraphError::OK);
    FakeUnit& unit = FakeUnit::at(0);

    std::atomic<bool> device_done{false};
    std::atomic<bool> readers_done{false};
    std::thread device([&] {
      DevicePull pull(unit, 2, 64);
      while (!device_done.load()) {
        pull.pull();
      }
    });
    std::thread reader([&] {
      while (!readers_done.load()) {
        (void)driver->getAudioIoRouteState();
        (void)driver->getActiveRoute();
        (void)driver->getLatencySamples();
        (void)driver->getTelemetry();
      }
    });
    FakeUnit::holdStops();
    std::thread loss([&] { loseDevice(); });
    std::this_thread::sleep_for(std::chrono::microseconds(100 * round));
    EXPECT_EQ(driver->stop(), SessionGraphError::OK);
    loss.join();
    readers_done.store(true);
    reader.join();
    driver.reset();
    host.reset();
    // The unit is disposed only after its stop, so the device thread ends first.
    device_done.store(true);
    device.join();
    FakeUnit::releaseStops();
    detail::CoreAudioTeardownRegistry::instance().waitForRetirements();
    EXPECT_EQ(unit.stops.load(), 1);
    EXPECT_EQ(unit.disposals.load(), 1);
  }
}

} // namespace
} // namespace orpheus
