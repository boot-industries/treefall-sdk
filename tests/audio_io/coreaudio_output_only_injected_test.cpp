// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include "../support/audio_callbacks.hpp"
#include "coreaudio/coreaudio_driver.h"
#include "coreaudio_property_api_test_support.h"

#include <CoreAudio/CoreAudio.h>

#include <orpheus/performance_monitor.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sys/utsname.h>
#include <thread>
#include <vector>

#if defined(ORPHEUS_ENABLE_COREAUDIO)
namespace orpheus {

// This friend prepares only synthetic startup state. AudioUnit creation,
// initialization and physical playback are deliberately not part of these tests.
struct CoreAudioDriverTestAccess {
  static SessionGraphError prepareConvertedInput(CoreAudioDriver& driver, AudioUnit input,
                                                 AudioUnit output,
                                                 detail::CoreAudioDriverControlTestHooks hooks,
                                                 detail::AudioOutputUnitStartFunction start_unit) {
    driver.control_test_hooks_ = hooks;
    driver.audio_unit_start_ = start_unit;
    driver.config_.sample_rate = 48000;
    driver.config_.buffer_size = 128;
    driver.config_.num_inputs = 1;
    driver.config_.num_outputs = 1;
    driver.input_device_id_ = 7202;
    driver.output_device_id_ = 7201;
    driver.device_id_ = 7201;
    driver.input_audio_unit_ = input;
    driver.audio_unit_ = output;
    driver.input_conversion_active_ = true;
    driver.input_physical_rate_ = 44100;
    driver.output_physical_rate_ = 48000;
    driver.input_client_channels_ = 1;
    driver.output_client_channels_ = 1;
    driver.available_input_channels_ = 1;
    driver.available_output_channels_ = 1;
    driver.input_channel_map_ = {0};
    driver.output_channel_map_ = {0};
    driver.render_capacity_frames_ = 128;
    driver.input_render_capacity_frames_ = 256;
    audio_utils::DirectionalSrcConfig converter;
    converter.input_rate = 44100;
    converter.output_rate = 48000;
    converter.channels = 1;
    converter.max_input_frames = 256;
    converter.max_output_frames = 128;
    converter.fifo_capacity_frames = 2048;
    converter.prime_input_frames = 64;
    const auto result = driver.input_converter_.prepare(converter);
    if (result != SessionGraphError::OK) {
      return result;
    }
    driver.route_monitor_ = std::make_unique<CoreAudioRouteMonitor>(
        *driver.property_api_, 48000, 128,
        std::vector<CoreAudioRouteDevice>{{7202, true, false, false, 44100},
                                          {7201, false, true, false, 48000}},
        std::vector<CoreAudioRouteStream>{});
    driver.refreshActiveRoute();
    return SessionGraphError::OK;
  }

  // Replaces the fixture's monitor with the one initialize() builds for this
  // route, driven by `aggregate` when that is not zero, and starts it.
  static bool startProductionMonitor(CoreAudioDriver& driver, AudioDeviceID aggregate) {
    driver.aggregate_device_id_ = aggregate;
    driver.device_id_ = aggregate != 0 ? aggregate : driver.output_device_id_;
    const bool created = driver.createRouteMonitor(driver.refreshActiveRoute());
    // Synthetic: destruction must not hand this ID to CoreAudio.
    driver.aggregate_device_id_ = 0;
    return created && driver.startRouteMonitor();
  }

  static CoreAudioRoutePollResult pollMonitor(CoreAudioDriver& driver) {
    return driver.route_monitor_->poll();
  }

  // Synthetic output-only route without sample-rate conversion: the render
  // callback follows the device's own sample timeline.
  static SessionGraphError
  prepareDeviceTimelineOutput(CoreAudioDriver& driver, AudioUnit output,
                              detail::CoreAudioDriverControlTestHooks hooks,
                              detail::AudioOutputUnitStartFunction start_unit) {
    driver.control_test_hooks_ = hooks;
    driver.audio_unit_start_ = start_unit;
    driver.config_.sample_rate = 48000;
    driver.config_.buffer_size = 128;
    driver.config_.num_inputs = 0;
    driver.config_.num_outputs = 2;
    driver.output_device_id_ = 7201;
    driver.device_id_ = 7201;
    driver.audio_unit_ = output;
    driver.output_physical_rate_ = 48000;
    driver.output_client_channels_ = 2;
    driver.available_output_channels_ = 2;
    driver.output_channel_map_ = {0, 1};
    driver.render_capacity_frames_ = 128;
    driver.route_monitor_ = std::make_unique<CoreAudioRouteMonitor>(
        *driver.property_api_, 48000, 128,
        std::vector<CoreAudioRouteDevice>{{7201, false, true, false, 48000}},
        std::vector<CoreAudioRouteStream>{});
    driver.refreshActiveRoute();
    return driver.prepareConverters() &&
                   driver.allocateRenderBuffers(driver.render_capacity_frames_)
               ? SessionGraphError::OK
               : SessionGraphError::InternalError;
  }

  // Synthetic output-only route at a 48 kHz host rate whose device runs at
  // `physical_rate` (output conversion when it differs), delivering at most
  // `device_frames` per callback that the driver renders in host blocks of at
  // most `host_block_frames`. The monitor's callback interval is timed by `clock`.
  static SessionGraphError prepareMonitoredOutput(CoreAudioDriver& driver, AudioUnit output,
                                                  detail::CoreAudioDriverControlTestHooks hooks,
                                                  detail::AudioOutputUnitStartFunction start_unit,
                                                  uint32_t physical_rate, uint32_t device_frames,
                                                  uint32_t host_block_frames,
                                                  uint64_t (*clock)() noexcept) {
    driver.control_test_hooks_ = hooks;
    driver.audio_unit_start_ = start_unit;
    driver.callback_clock_ns_ = clock;
    driver.config_.sample_rate = 48000;
    driver.config_.buffer_size = host_block_frames;
    driver.config_.num_inputs = 0;
    driver.config_.num_outputs = 2;
    driver.output_device_id_ = 7201;
    driver.device_id_ = 7201;
    driver.audio_unit_ = output;
    driver.output_physical_rate_ = physical_rate;
    driver.output_conversion_active_ = physical_rate != 48000;
    driver.output_client_channels_ = 2;
    driver.available_output_channels_ = 2;
    driver.output_channel_map_ = {0, 1};
    driver.render_capacity_frames_ = device_frames;
    driver.route_monitor_ = std::make_unique<CoreAudioRouteMonitor>(
        *driver.property_api_, physical_rate, device_frames,
        std::vector<CoreAudioRouteDevice>{{7201, false, true, false, physical_rate}},
        std::vector<CoreAudioRouteStream>{});
    driver.refreshActiveRoute();
    return driver.prepareConverters() &&
                   driver.allocateRenderBuffers(driver.render_capacity_frames_)
               ? SessionGraphError::OK
               : SessionGraphError::InternalError;
  }

  static bool mutexBusy(CoreAudioDriver& driver) {
    std::unique_lock<std::mutex> lock(driver.mutex_, std::try_to_lock);
    return !lock.owns_lock();
  }

  // Widens the synthetic route to `output_channels` client lanes, then runs
  // the production converter preparation and render-storage allocation that
  // initialize() runs, so a started fixture drives the production render
  // callback without an AudioUnit.
  static bool prepareRenderPath(CoreAudioDriver& driver, uint16_t output_channels) {
    driver.config_.num_outputs = output_channels;
    driver.output_client_channels_ = output_channels;
    driver.available_output_channels_ = output_channels;
    driver.output_channel_map_.resize(output_channels);
    for (uint16_t channel = 0; channel < output_channels; ++channel) {
      driver.output_channel_map_[channel] = channel;
    }
    return driver.prepareConverters() &&
           driver.allocateRenderBuffers(driver.render_capacity_frames_);
  }

  static bool inputPrimed(CoreAudioDriver& driver) {
    return driver.input_converter_.isPrimed();
  }

  static audio_utils::DirectionalSrcTransfer supplyInput(CoreAudioDriver& driver) {
    std::array<float, 256> input{};
    input.fill(0.25f);
    const float* channels[] = {input.data()};
    return driver.input_converter_.pushInput(channels, 1, input.size());
  }

  static bool inputAdmitted(CoreAudioDriver& driver) {
    return static_cast<bool>(driver.input_callback_target_.tryAcquire());
  }

  static bool outputAdmitted(CoreAudioDriver& driver) {
    return static_cast<bool>(driver.output_callback_target_.tryAcquire());
  }

  static bool clientAdmitted(CoreAudioDriver& driver) {
    return static_cast<bool>(driver.callback_target_.tryAcquire());
  }

  static bool completelyCleaned(CoreAudioDriver& driver) {
    return !driver.audio_unit_ && !driver.input_audio_unit_ && !driver.route_monitor_ &&
           driver.render_capacity_frames_ == 0 && driver.input_render_capacity_frames_ == 0 &&
           driver.render_sample_rate_.load() == 0 &&
           driver.input_converter_.bufferedInputFrames() == 0 && !inputAdmitted(driver) &&
           !outputAdmitted(driver) && !clientAdmitted(driver);
  }
};

namespace {

constexpr AudioDeviceID kSyntheticStream = 7001;

class OutputOnlyRouteQuery final : public detail::ICoreAudioRouteQuery {
public:
  OutputOnlyRouteQuery(AudioDeviceID output_id, uint32_t channels, double rate)
      : output_id_(output_id), channels_(channels), rate_(rate) {}

  detail::CoreAudioRouteQueryResult<detail::ResolvedCoreAudioEndpoint>
  resolveDefault(bool output) const override {
    if (!output) {
      return {detail::CoreAudioRouteQueryStatus::PermissionDenied, {}};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, {output_id_, "injected.output"}};
  }

  detail::CoreAudioRouteQueryResult<detail::ResolvedCoreAudioEndpoint>
  resolveDeviceUID(std::string_view device_uid) const override {
    if (device_uid == "injected.output") {
      return {detail::CoreAudioRouteQueryStatus::Success, {output_id_, "injected.output"}};
    }
    return {detail::CoreAudioRouteQueryStatus::Missing, {}};
  }

  detail::CoreAudioRouteQueryResult<uint32_t>
  channelCount(AudioDeviceID device_id, AudioObjectPropertyScope scope) const override {
    if (device_id != output_id_ || scope != kAudioObjectPropertyScopeOutput) {
      return {detail::CoreAudioRouteQueryStatus::PermissionDenied, 0};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, channels_};
  }

  detail::CoreAudioRouteQueryResult<std::vector<detail::CoreAudioEndpointRange>>
  advertisedSampleRateRanges(AudioDeviceID device_id) const override {
    if (device_id != output_id_) {
      return {detail::CoreAudioRouteQueryStatus::Missing, {}};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, {{44100.0, 48000.0}}};
  }

  detail::CoreAudioRouteQueryResult<double>
  currentSampleRate(AudioDeviceID device_id) const override {
    if (device_id != output_id_) {
      return {detail::CoreAudioRouteQueryStatus::Missing, 0.0};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, rate_};
  }

  detail::CoreAudioRouteQueryResult<bool>
  isRunningSomewhere(AudioDeviceID device_id) const override {
    if (device_id != output_id_) {
      return {detail::CoreAudioRouteQueryStatus::Missing, false};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, false};
  }
  detail::CoreAudioRouteQueryResult<uint32_t>
  transportType(AudioDeviceID device_id) const override {
    if (device_id != output_id_) {
      return {detail::CoreAudioRouteQueryStatus::Missing, 0};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, kAudioDeviceTransportTypeBuiltIn};
  }

  detail::CoreAudioRouteQueryResult<std::vector<AudioDeviceID>>
  relatedDeviceIDs(AudioDeviceID device_id) const override {
    if (device_id != output_id_) {
      return {detail::CoreAudioRouteQueryStatus::Missing, {}};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, {output_id_}};
  }

  detail::CoreAudioRouteQueryResult<detail::CoreAudioStreamFormat>
  physicalStreamFormat(AudioDeviceID device_id, AudioObjectPropertyScope scope) const override {
    if (device_id != output_id_ || scope != kAudioObjectPropertyScopeOutput) {
      return {detail::CoreAudioRouteQueryStatus::Missing, {}};
    }
    return {detail::CoreAudioRouteQueryStatus::Success,
            {static_cast<uint32_t>(rate_), static_cast<uint16_t>(channels_)}};
  }

  detail::CoreAudioRouteQueryResult<detail::CoreAudioStreamFormat>
  virtualStreamFormat(AudioDeviceID device_id, AudioObjectPropertyScope scope) const override {
    return physicalStreamFormat(device_id, scope);
  }

  detail::CoreAudioRouteQueryResult<bool>
  nominalSampleRateSettable(AudioDeviceID device_id) const override {
    if (device_id != output_id_) {
      return {detail::CoreAudioRouteQueryStatus::Missing, false};
    }
    return {detail::CoreAudioRouteQueryStatus::Success, true};
  }

private:
  AudioDeviceID output_id_;
  uint32_t channels_;
  double rate_;
};

class DirectionAudit final : public detail::CoreAudioDriverDirectionAudit {
public:
  void beforeInputOperation(InputDirectionOperation operation) noexcept override {
    operations.push_back(operation);
  }

  std::vector<InputDirectionOperation> operations;
};

using OutputCallback = orpheus::tests::support::CountingSilenceCallback;

AudioObjectPropertyAddress
address(AudioObjectPropertySelector selector,
        AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  return {selector, scope, kAudioObjectPropertyElementMain};
}

bool readUInt32(AudioDeviceID device_id, AudioObjectPropertySelector selector, UInt32& value) {
  auto property = address(selector);
  UInt32 size = sizeof(value);
  return AudioObjectGetPropertyData(device_id, &property, 0, nullptr, &size, &value) == noErr &&
         size == sizeof(value);
}

bool readRate(AudioDeviceID device_id, Float64& value) {
  auto property = address(kAudioDevicePropertyNominalSampleRate);
  UInt32 size = sizeof(value);
  return AudioObjectGetPropertyData(device_id, &property, 0, nullptr, &size, &value) == noErr &&
         size == sizeof(value) && value > 0.0;
}

uint32_t outputChannels(AudioDeviceID device_id) {
  auto property = address(kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput);
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(device_id, &property, 0, nullptr, &size) != noErr ||
      size < sizeof(AudioBufferList)) {
    return 0;
  }
  std::vector<uint8_t> storage(size);
  auto* buffers = reinterpret_cast<AudioBufferList*>(storage.data());
  if (AudioObjectGetPropertyData(device_id, &property, 0, nullptr, &size, buffers) != noErr) {
    return 0;
  }
  uint32_t channels = 0;
  for (UInt32 index = 0; index < buffers->mNumberBuffers; ++index) {
    channels += buffers->mBuffers[index].mNumberChannels;
  }
  return channels;
}

struct HardwareOutputOnlyRoute {
  std::shared_ptr<test_support::FakeCoreAudioPropertyApi> property_api;
  std::shared_ptr<OutputOnlyRouteQuery> query;
  AudioDeviceID output_id;
  uint32_t sample_rate;
  uint16_t buffer_size;
};

std::optional<HardwareOutputOnlyRoute> makeHardwareOutputOnlyRoute(std::string& skip_reason) {
  AudioObjectPropertyAddress default_output = {kAudioHardwarePropertyDefaultOutputDevice,
                                               kAudioObjectPropertyScopeGlobal,
                                               kAudioObjectPropertyElementMain};
  AudioDeviceID output_id = 0;
  UInt32 default_size = sizeof(output_id);
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_output, 0, nullptr,
                                 &default_size, &output_id) != noErr ||
      output_id == 0) {
    skip_reason = "No readable CoreAudio default output";
    return std::nullopt;
  }

  const uint32_t channels = outputChannels(output_id);
  Float64 rate = 0.0;
  UInt32 buffer = 0;
  if (channels < 2 || !readRate(output_id, rate) ||
      !readUInt32(output_id, kAudioDevicePropertyBufferFrameSize, buffer) || buffer == 0 ||
      buffer > 0xffffu || rate > 0xffffu) {
    skip_reason = "Default output lacks a usable stereo rate/buffer route";
    return std::nullopt;
  }

  auto property_api = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
  property_api->setAlive(output_id, 1);
  property_api->setDeviceUID(output_id, "injected.output");
  property_api->setRate(output_id, rate);
  property_api->setBuffer(output_id, buffer);
  property_api->setBufferRange(output_id, buffer, buffer, kAudioObjectPropertyScopeOutput);
  property_api->setBufferRange(output_id, buffer, buffer, kAudioObjectPropertyScopeGlobal);
  property_api->setStreams(output_id, kAudioObjectPropertyScopeOutput, {kSyntheticStream});

  AudioStreamBasicDescription format{};
  format.mSampleRate = rate;
  format.mFormatID = kAudioFormatLinearPCM;
  format.mFormatFlags =
      kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
  format.mBytesPerPacket = sizeof(float);
  format.mFramesPerPacket = 1;
  format.mBytesPerFrame = sizeof(float);
  format.mChannelsPerFrame = channels;
  format.mBitsPerChannel = 32;
  property_api->setFormat(kSyntheticStream, kAudioStreamPropertyVirtualFormat, format);
  property_api->setFormat(kSyntheticStream, kAudioStreamPropertyPhysicalFormat, format);

  auto query = std::make_shared<OutputOnlyRouteQuery>(output_id, channels, rate);
  return HardwareOutputOnlyRoute{std::move(property_api), std::move(query), output_id,
                                 static_cast<uint32_t>(rate), static_cast<uint16_t>(buffer)};
}
void waitForNativeTeardown(const CoreAudioDriver& driver) {
  while (driver.getAudioIoRouteState().native_teardown_pending) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

constexpr OSStatus kInjectedOutputStartStatus = static_cast<OSStatus>(-50'001);

OSStatus injectedOutputUnitStart(AudioUnit) {
  return kInjectedOutputStartStatus;
}

TEST(CoreAudioOutputOnlyInjectedTest, NeverTouchesStaleInputDirection) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }

  DirectionAudit audit;
  CoreAudioDriver driver(setup->query, setup->property_api, &audit);

  AudioDriverConfig config;
  config.sample_rate = setup->sample_rate;
  config.buffer_size = setup->buffer_size;
  config.num_inputs = 0;
  config.num_outputs = 2;
  config.input_device_id = "stale.input.uid";
  config.channel_map.input_channels = {7, 8, 9};

  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  OutputCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);

  EXPECT_TRUE(audit.operations.empty());
  EXPECT_TRUE(setup->property_api->writeLedger().empty());

  setup->property_api->clearLedgers();
  setup->property_api->setHogModeAllowed(1);
  setup->property_api->setHogModeSettable(true);
  config.sample_rate_policy = AudioSampleRatePolicy::RequestExactRate;
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  auto writes = setup->property_api->writeLedger();
  ASSERT_EQ(writes.size(), 1u);
  EXPECT_EQ(writes[0].address.mSelector, kAudioHardwarePropertyHogModeIsAllowed);
  UInt32 disabled_hog_mode = 99;
  ASSERT_EQ(writes[0].bytes.size(), sizeof(disabled_hog_mode));
  std::memcpy(&disabled_hog_mode, writes[0].bytes.data(), sizeof(disabled_hog_mode));
  EXPECT_EQ(disabled_hog_mode, 0u);

  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);
  waitForNativeTeardown(driver);
  writes = setup->property_api->writeLedger();
  ASSERT_EQ(writes.size(), 2u);
  UInt32 restored_hog_mode = 0;
  ASSERT_EQ(writes[1].bytes.size(), sizeof(restored_hog_mode));
  std::memcpy(&restored_hog_mode, writes[1].bytes.data(), sizeof(restored_hog_mode));
  EXPECT_EQ(restored_hog_mode, 1u);
}

TEST(CoreAudioOutputOnlyInjectedTest, RefusesDeviceAboveCallbackFrameCeiling) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }

  // The device advertises a maximum buffer-frame capacity above the SDK's
  // callback-frame ceiling, even though it currently runs at a small buffer.
  // The capacity the driver consults is the maximum of the device's supported
  // range, so the route must be refused.
  setup->property_api->setBufferRange(setup->output_id, 64.0, 8192.0,
                                      kAudioObjectPropertyScopeOutput);
  setup->property_api->setBufferRange(setup->output_id, 64.0, 8192.0,
                                      kAudioObjectPropertyScopeGlobal);

  DirectionAudit audit;
  CoreAudioDriver driver(setup->query, setup->property_api, &audit);

  AudioDriverConfig config;
  config.sample_rate = setup->sample_rate;
  config.buffer_size = setup->buffer_size;
  config.num_inputs = 0;
  config.num_outputs = 2;

  EXPECT_EQ(driver.initialize(config), SessionGraphError::NotSupported);
  EXPECT_FALSE(driver.isRunning());
  EXPECT_TRUE(CoreAudioDriverTestAccess::completelyCleaned(driver))
      << "the refused route must not allocate render buffers or start an AudioUnit";
  EXPECT_TRUE(setup->property_api->writeLedger().empty());
}

TEST(CoreAudioOutputOnlyInjectedTest, OutputStartFailurePublishesNativeStatus) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }

  DirectionAudit audit;
  CoreAudioDriver driver(setup->query, setup->property_api, &audit, &injectedOutputUnitStart);

  AudioDriverConfig config;
  config.sample_rate = setup->sample_rate;
  config.buffer_size = setup->buffer_size;
  config.num_inputs = 0;
  config.num_outputs = 2;
  config.output_device_id = "injected.output";

  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  OutputCallback callback;
  EXPECT_EQ(driver.start(&callback), SessionGraphError::InternalError);
  EXPECT_FALSE(driver.isRunning());

  const auto telemetry = driver.getTelemetry();
  EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
  EXPECT_EQ(telemetry.route_backend_error, static_cast<int32_t>(kInjectedOutputStartStatus));
  EXPECT_EQ(callback.calls.load(std::memory_order_relaxed), 0u);

  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_backend_error, 0);
}

TEST(CoreAudioOutputOnlyInjectedTest, OutputRouteRequestUsesCooperativeRatePolicy) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }

  DirectionAudit audit;
  CoreAudioDriver driver(setup->query, setup->property_api, &audit);

  AudioOutputRouteRequest request;
  request.output_device_id = "injected.output";
  request.output_channel_map = {0, 1};
  request.requested_sample_rate = setup->sample_rate;
  request.requested_buffer_size = setup->buffer_size;

  ASSERT_EQ(driver.initializeAudioOutput(request), SessionGraphError::OK);
  OutputCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);

  const auto& config = driver.getConfig();
  EXPECT_EQ(config.num_inputs, 0);
  EXPECT_TRUE(config.input_device_id.empty());
  EXPECT_TRUE(config.channel_map.input_channels.empty());
  EXPECT_EQ(config.output_device_id, "injected.output");
  EXPECT_EQ(config.channel_map.output_channels, (std::vector<uint16_t>{0, 1}));
  EXPECT_EQ(config.num_outputs, request.output_channel_map.size());
  EXPECT_EQ(config.sample_rate, request.requested_sample_rate);
  EXPECT_EQ(config.buffer_size, request.requested_buffer_size);
  EXPECT_EQ(config.sample_rate_policy, AudioSampleRatePolicy::RequestExactRateOrConvert);
  EXPECT_TRUE(audit.operations.empty());
}

TEST(CoreAudioOutputOnlyInjectedTest, PreserveRateMismatchIsRejectedWithoutPropertyWrites) {
  auto property_api = std::make_shared<test_support::FakeCoreAudioPropertyApi>();
  auto query = std::make_shared<OutputOnlyRouteQuery>(11, 2, 48000.0);
  DirectionAudit audit;
  CoreAudioDriver driver(query, property_api, &audit);

  AudioDriverConfig config;
  config.sample_rate = 44100;
  config.buffer_size = 256;
  config.num_inputs = 0;
  config.num_outputs = 2;
  config.output_device_id = "injected.output";
  config.sample_rate_policy = AudioSampleRatePolicy::PreserveDeviceRate;

  EXPECT_EQ(driver.initialize(config), SessionGraphError::InvalidParameter);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::SampleRateChanged);
  EXPECT_EQ(driver.getTelemetry().route_backend_error, 0);
  EXPECT_TRUE(property_api->writeLedger().empty());
  EXPECT_TRUE(audit.operations.empty());
}

void useBufferRange(const HardwareOutputOnlyRoute& setup, double minimum, double maximum,
                    uint32_t current) {
  setup.property_api->setBufferRange(setup.output_id, minimum, maximum,
                                     kAudioObjectPropertyScopeOutput);
  setup.property_api->setBufferRange(setup.output_id, minimum, maximum,
                                     kAudioObjectPropertyScopeGlobal);
  setup.property_api->setBuffer(setup.output_id, current);
}

AudioDriverConfig bufferRequest(const HardwareOutputOnlyRoute& setup, uint16_t buffer_size) {
  AudioDriverConfig config;
  config.sample_rate = setup.sample_rate;
  config.buffer_size = buffer_size;
  config.num_inputs = 0;
  config.num_outputs = 2;
  return config;
}

UInt32 writtenValue(const test_support::FakeCoreAudioPropertyApi::Write& write) {
  UInt32 value = 0;
  EXPECT_EQ(write.bytes.size(), sizeof(value));
  if (write.bytes.size() == sizeof(value)) {
    std::memcpy(&value, write.bytes.data(), sizeof(value));
  }
  return value;
}

TEST(CoreAudioOutputOnlyInjectedTest, BufferSizeIsClampedToTheDeviceRangeAndWritten) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }
  useBufferRange(*setup, 64.0, 512.0, 256);
  CoreAudioDriver driver(setup->query, setup->property_api);

  // A request above the device maximum is clamped to it.
  ASSERT_EQ(driver.initialize(bufferRequest(*setup, 1024)), SessionGraphError::OK);
  auto writes = setup->property_api->writeLedger();
  ASSERT_EQ(writes.size(), 1u);
  EXPECT_EQ(writes[0].object_id, setup->output_id);
  EXPECT_EQ(writes[0].address.mSelector, kAudioDevicePropertyBufferFrameSize);
  EXPECT_EQ(writtenValue(writes[0]), 512u);
  EXPECT_EQ(driver.getAudioIoRouteState().actual_buffer_size, 512u);

  // The route monitor expects the negotiated size, so starting reports no change.
  OutputCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);

  // A size inside the range is written as requested.
  ASSERT_EQ(driver.initialize(bufferRequest(*setup, 128)), SessionGraphError::OK);
  writes = setup->property_api->writeLedger();
  ASSERT_EQ(writes.size(), 2u);
  EXPECT_EQ(writtenValue(writes[1]), 128u);
  EXPECT_EQ(driver.getAudioIoRouteState().actual_buffer_size, 128u);
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);

  // The device already runs at the requested size: no write.
  ASSERT_EQ(driver.initialize(bufferRequest(*setup, 128)), SessionGraphError::OK);
  EXPECT_EQ(setup->property_api->writeLedger().size(), 2u);
}

TEST(CoreAudioOutputOnlyInjectedTest, UnsettableBufferSizeStillInitializes) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }
  useBufferRange(*setup, 64.0, 512.0, 256);
  setup->property_api->setSettable(setup->output_id, address(kAudioDevicePropertyBufferFrameSize),
                                   false);
  CoreAudioDriver driver(setup->query, setup->property_api);

  ASSERT_EQ(driver.initialize(bufferRequest(*setup, 128)), SessionGraphError::OK);
  EXPECT_TRUE(setup->property_api->writeLedger().empty());
  const auto state = driver.getAudioIoRouteState();
  EXPECT_EQ(state.requested_buffer_size, 128u);
  EXPECT_EQ(state.actual_buffer_size, 256u);

  OutputCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(CoreAudioOutputOnlyInjectedTest, RefusedBufferSizeWriteStillInitializes) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }
  useBufferRange(*setup, 64.0, 512.0, 256);
  setup->property_api->failSet(kAudioHardwareUnspecifiedError);
  CoreAudioDriver driver(setup->query, setup->property_api);

  ASSERT_EQ(driver.initialize(bufferRequest(*setup, 128)), SessionGraphError::OK);
  EXPECT_EQ(driver.getAudioIoRouteState().actual_buffer_size, 256u);

  OutputCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().route_outcome, AudioRouteRuntimeOutcome::Healthy);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);
}

TEST(CoreAudioOutputOnlyInjectedTest, ProcessorOverloadNotificationsAreCountedWhileRunning) {
  std::string skip_reason;
  const auto setup = makeHardwareOutputOnlyRoute(skip_reason);
  if (!setup.has_value()) {
    GTEST_SKIP() << skip_reason;
  }
  CoreAudioDriver driver(setup->query, setup->property_api);
  const auto config = bufferRequest(*setup, setup->buffer_size);

  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  EXPECT_EQ(driver.getTelemetry().output_overloads, 0u);
  OutputCallback callback;
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  for (int notification = 0; notification < 3; ++notification) {
    setup->property_api->notify(setup->output_id, kAudioDeviceProcessorOverload);
  }
  auto telemetry = driver.getTelemetry();
  EXPECT_EQ(telemetry.output_overloads, 3u);
  EXPECT_EQ(telemetry.output_discontinuities, 0u);
  EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::Healthy)
      << "an overload is a glitch report, not a route change";
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);

  // Notifications after the native stop have no listener, and the count survives
  // a re-initialisation of the same driver instance.
  waitForNativeTeardown(driver);
  setup->property_api->notify(setup->output_id, kAudioDeviceProcessorOverload);
  EXPECT_EQ(driver.getTelemetry().output_overloads, 3u);
  ASSERT_EQ(driver.initialize(config), SessionGraphError::OK);
  ASSERT_EQ(driver.start(&callback), SessionGraphError::OK);
  setup->property_api->notify(setup->output_id, kAudioDeviceProcessorOverload);
  EXPECT_EQ(driver.getTelemetry().output_overloads, 4u);
  ASSERT_EQ(driver.stop(), SessionGraphError::OK);
}

using ControlOperation = detail::CoreAudioDriverControlTestHooks::Operation;
using ControlClock = std::chrono::steady_clock;

struct SyntheticPrimeState {
  CoreAudioDriver* driver{nullptr};
  std::mutex mutex;
  std::condition_variable changed;
  bool paused{false};
  bool release_poll{false};
  size_t arrivals{0};
  std::atomic<bool> observe_controls{false};
  std::atomic<bool> stop_saw_busy_mutex{false};
  std::atomic<int64_t> elapsed_ns{0};
  std::atomic<uint32_t> polls{0};
  std::atomic<int64_t> cadence_ms{0};

  static ControlClock::time_point now(void* context) {
    auto& state = *static_cast<SyntheticPrimeState*>(context);
    return ControlClock::time_point(std::chrono::nanoseconds(state.elapsed_ns.load()));
  }

  static void pollWait(void* context, std::chrono::milliseconds cadence) {
    auto& state = *static_cast<SyntheticPrimeState*>(context);
    state.polls.fetch_add(1);
    state.cadence_ms.store(cadence.count());
    {
      std::unique_lock<std::mutex> lock(state.mutex);
      state.paused = true;
      state.changed.notify_all();
      state.changed.wait(lock, [&] { return state.release_poll; });
    }
    // Preserve cadence after the deterministic gate opens. This is not the
    // success condition: only actual converter input can satisfy readiness.
    std::this_thread::sleep_for(cadence);
  }

  static void beforeLock(void* context, ControlOperation operation) {
    auto& state = *static_cast<SyntheticPrimeState*>(context);
    if (!state.observe_controls.load() || operation == ControlOperation::Start) {
      return;
    }
    state.stop_saw_busy_mutex.store(CoreAudioDriverTestAccess::mutexBusy(*state.driver));
    std::lock_guard<std::mutex> lock(state.mutex);
    ++state.arrivals;
    state.changed.notify_all();
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex);
    release_poll = true;
    changed.notify_all();
  }
};

// These are opaque synthetic handles, not AudioComponent instances. Every
// native operation reachable from start/status/stop/destruction is intercepted.
struct SyntheticUnit {
  std::atomic<uint32_t> starts{0};
  std::atomic<uint32_t> stops{0};
  std::atomic<uint32_t> uninitializes{0};
  std::atomic<uint32_t> disposals{0};
  OSStatus start_status{noErr};

  AudioUnit handle() {
    return reinterpret_cast<AudioUnit>(this);
  }
  static SyntheticUnit& from(AudioUnit unit) {
    return *reinterpret_cast<SyntheticUnit*>(unit);
  }
  static OSStatus start(AudioUnit unit) {
    auto& fake = from(unit);
    fake.starts.fetch_add(1);
    return fake.start_status;
  }
  static OSStatus stop(AudioUnit unit) {
    from(unit).stops.fetch_add(1);
    return noErr;
  }
  static OSStatus uninitialize(AudioUnit unit) {
    from(unit).uninitializes.fetch_add(1);
    return noErr;
  }
  static OSStatus dispose(AudioUnit unit) {
    from(unit).disposals.fetch_add(1);
    return noErr;
  }
  static OSStatus getProperty(AudioUnit, AudioUnitPropertyID property, AudioUnitScope,
                              AudioUnitElement, void* data, UInt32* size) {
    if (property != kAudioUnitProperty_Latency || *size != sizeof(Float64)) {
      return kAudioUnitErr_InvalidProperty;
    }
    *static_cast<Float64*>(data) = 0.0;
    return noErr;
  }
};

struct SyntheticStartup {
  SyntheticPrimeState state;
  SyntheticUnit input;
  SyntheticUnit output;
  std::shared_ptr<test_support::FakeCoreAudioPropertyApi> properties =
      std::make_shared<test_support::FakeCoreAudioPropertyApi>();
  CoreAudioDriver driver{std::make_shared<OutputOnlyRouteQuery>(7201, 1, 48000.0), properties};
  OutputCallback callback;

  SessionGraphError prepare(bool controlled_clock) {
    state.driver = &driver;
    for (const AudioDeviceID device : {7201u, 7202u}) {
      const bool input_device = device == 7202;
      const auto scope =
          input_device ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
      properties->setAlive(device, 1);
      properties->setRate(device, input_device ? 44100.0 : 48000.0);
      properties->setBuffer(device, 128);
      properties->setDeviceUID(device, input_device ? "synthetic.input" : "synthetic.output");
      properties->setLatency(device, scope, 0);
      properties->setSafetyOffset(device, scope, 0);
      properties->setStreams(device, scope, {device + 100});
      properties->setStreamLatency(device + 100, 0);
    }
    detail::CoreAudioDriverControlTestHooks hooks;
    hooks.context = &state;
    hooks.stopUnit = &SyntheticUnit::stop;
    hooks.uninitializeUnit = &SyntheticUnit::uninitialize;
    hooks.disposeUnit = &SyntheticUnit::dispose;
    hooks.getUnitProperty = &SyntheticUnit::getProperty;
    hooks.primeNow = controlled_clock ? &SyntheticPrimeState::now : nullptr;
    hooks.primePollWait = &SyntheticPrimeState::pollWait;
    hooks.beforeControlLock = &SyntheticPrimeState::beforeLock;
    return CoreAudioDriverTestAccess::prepareConvertedInput(driver, input.handle(), output.handle(),
                                                            hooks, &SyntheticUnit::start);
  }
};

using ControlMeasurements = std::array<std::vector<double>, 5>;

double millisecondsSince(ControlClock::time_point begin) {
  return std::chrono::duration<double, std::milli>(ControlClock::now() - begin).count();
}

void reportControlMeasurements(const char* scenario, ControlMeasurements measurements) {
  struct utsname host {};
  const bool host_available = uname(&host) == 0;
#ifdef NDEBUG
  constexpr const char* build_mode = "Release";
#else
  constexpr const char* build_mode = "Debug";
#endif
  std::cout << "CoreAudio synthetic control distribution scenario=" << scenario
            << " clock=steady_clock rates=input44100/session48000 frames=128"
            << " physical_playback=false end_to_end_bound=false"
            << " host=" << (host_available ? host.nodename : "unavailable")
            << " arch=" << (host_available ? host.machine : "unavailable")
            << " os=" << (host_available ? host.release : "unavailable")
            << " compiler=" << __VERSION__ << " build=" << build_mode;
  std::cout << '\n';
  const std::array<const char*, 5> names = {"start", "getActiveRoute", "getLatencySamples", "stop",
                                            "imposed_prime_pause"};
  for (size_t index = 0; index < measurements.size(); ++index) {
    auto& values = measurements[index];
    if (values.empty()) {
      continue;
    }
    std::sort(values.begin(), values.end());
    const auto percentile = [&](double quantile) {
      return values[static_cast<size_t>(std::ceil(quantile * values.size())) - 1];
    };
    std::cout << "  operation=" << names[index] << " n=" << values.size()
              << " p50_ms=" << percentile(0.50) << " p95_ms=" << percentile(0.95)
              << " p99_ms=" << percentile(0.99) << " max_ms=" << values.back() << '\n';
    const std::string key = std::string(scenario) + "_" + names[index];
    testing::Test::RecordProperty(key + "_sample_count", static_cast<int>(values.size()));
    testing::Test::RecordProperty(key + "_p50_ms", std::to_string(percentile(0.50)));
    testing::Test::RecordProperty(key + "_p95_ms", std::to_string(percentile(0.95)));
    testing::Test::RecordProperty(key + "_p99_ms", std::to_string(percentile(0.99)));
    testing::Test::RecordProperty(key + "_max_ms", std::to_string(values.back()));
  }
}

void measureContendedPrime(bool timeout, bool real_deadline, size_t count,
                           ControlMeasurements& measurements) {
  for (size_t sample = 0; sample < count; ++sample) {
    SCOPED_TRACE(sample);
    SyntheticStartup fixture;
    ASSERT_EQ(fixture.prepare(!real_deadline), SessionGraphError::OK);
    SessionGraphError start_result = SessionGraphError::InternalError;
    SessionGraphError stop_result = SessionGraphError::InternalError;
    ActiveAudioRoute observed_route;
    uint32_t observed_latency = 0;
    double start_ms = 0;
    std::array<double, 3> control_ms{};
    std::atomic<bool> start_done{false};
    std::atomic<bool> stop_done{false};
    std::thread starter([&] {
      const auto begin = ControlClock::now();
      start_result = fixture.driver.start(&fixture.callback);
      start_ms = millisecondsSince(begin);
      start_done.store(true);
    });
    bool paused = false;
    {
      std::unique_lock<std::mutex> lock(fixture.state.mutex);
      paused = fixture.state.changed.wait_for(lock, std::chrono::seconds(5),
                                              [&] { return fixture.state.paused; });
    }
    EXPECT_TRUE(paused);
    if (!paused) {
      fixture.state.release();
      starter.join();
      return;
    }
    EXPECT_FALSE(start_done.load());
    EXPECT_EQ(fixture.input.starts.load(), 1u);
    EXPECT_EQ(fixture.output.starts.load(), 0u);
    EXPECT_TRUE(CoreAudioDriverTestAccess::inputAdmitted(fixture.driver));
    EXPECT_FALSE(CoreAudioDriverTestAccess::outputAdmitted(fixture.driver));
    EXPECT_FALSE(CoreAudioDriverTestAccess::clientAdmitted(fixture.driver));
    fixture.state.observe_controls.store(true);
    std::thread stopper([&] {
      const auto begin = ControlClock::now();
      stop_result = fixture.driver.stop();
      control_ms[2] = millisecondsSince(begin);
      stop_done.store(true);
    });
    bool arrived = false;
    double pause_ms = 0;
    {
      std::unique_lock<std::mutex> lock(fixture.state.mutex);
      arrived = fixture.state.changed.wait_for(lock, std::chrono::seconds(5),
                                               [&] { return fixture.state.arrivals == 1; });
      // This imposed delay is measurement workload only. Readiness is released
      // explicitly below, after stop() observes the held production mutex.
      const auto begin = ControlClock::now();
      const auto hold_until = begin + std::chrono::milliseconds(sample % 2 == 0 ? 5 : 20);
      fixture.state.changed.wait_until(lock, hold_until, [] { return false; });
      pause_ms = millisecondsSince(begin);
    }
    EXPECT_TRUE(arrived);
    EXPECT_TRUE(fixture.state.stop_saw_busy_mutex.load());
    EXPECT_FALSE(stop_done.load());
    // Status reads return the published route while start() still holds the
    // control mutex. Reading here, on the thread that releases the prime, would
    // hang rather than fail if they waited for it.
    {
      auto begin = ControlClock::now();
      observed_route = fixture.driver.getActiveRoute();
      control_ms[0] = millisecondsSince(begin);
      begin = ControlClock::now();
      observed_latency = fixture.driver.getLatencySamples();
      control_ms[1] = millisecondsSince(begin);
    }
    EXPECT_EQ(observed_route.output_device_id, "synthetic.output");
    EXPECT_GT(observed_latency, 0u);
    EXPECT_FALSE(start_done.load());
    EXPECT_EQ(fixture.callback.calls.load(), 0u);
    if (timeout) {
      if (!real_deadline) {
        // Exercise the production two-second comparison without making every
        // distribution sample sleep two seconds. Real wall-deadline evidence
        // is collected separately, not inferred from this synthetic clock.
        fixture.state.elapsed_ns.store(2'000'000'000);
      }
    } else {
      const auto transfer = CoreAudioDriverTestAccess::supplyInput(fixture.driver);
      EXPECT_EQ(transfer.status, audio_utils::DirectionalSrcStatus::Ok);
      EXPECT_EQ(transfer.input_frames_consumed, 256u);
    }
    fixture.state.release();
    starter.join();
    stopper.join();
    fixture.state.observe_controls.store(false);
    // stop() returns before the route worker has finished the native part.
    waitForNativeTeardown(fixture.driver);
    EXPECT_EQ(start_result, timeout ? SessionGraphError::NotReady : SessionGraphError::OK);
    EXPECT_EQ(stop_result, SessionGraphError::OK);
    EXPECT_FALSE(fixture.driver.isRunning());
    EXPECT_EQ(fixture.callback.calls.load(), 0u);
    EXPECT_EQ(fixture.state.cadence_ms.load(), 1);
    EXPECT_GE(fixture.state.polls.load(), 1u);
    EXPECT_EQ(fixture.properties->listenerCount(), 0u);
    EXPECT_FALSE(CoreAudioDriverTestAccess::inputAdmitted(fixture.driver));
    EXPECT_FALSE(CoreAudioDriverTestAccess::outputAdmitted(fixture.driver));
    EXPECT_FALSE(CoreAudioDriverTestAccess::clientAdmitted(fixture.driver));
    const auto telemetry = fixture.driver.getTelemetry();
    if (timeout) {
      EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::InputConversionFailed);
      EXPECT_EQ(telemetry.input_conversion_failures, 1u);
      EXPECT_EQ(telemetry.route_backend_error, 0);
      EXPECT_EQ(fixture.output.starts.load(), 0u);
      EXPECT_TRUE(CoreAudioDriverTestAccess::completelyCleaned(fixture.driver));
      EXPECT_TRUE(fixture.driver.getActiveRoute().output_device_id.empty());
      EXPECT_EQ(fixture.driver.getLatencySamples(), 0u);
      EXPECT_EQ(fixture.input.uninitializes.load(), 1u);
      EXPECT_EQ(fixture.output.uninitializes.load(), 1u);
      EXPECT_EQ(fixture.input.disposals.load(), 1u);
      EXPECT_EQ(fixture.output.disposals.load(), 1u);
      EXPECT_EQ(fixture.input.stops.load(), 1u);
      EXPECT_EQ(fixture.driver.start(&fixture.callback), SessionGraphError::NotReady);
      EXPECT_EQ(fixture.driver.getAudioIoRouteState().state, AudioRouteState::Failed);
      if (real_deadline) {
        EXPECT_GE(start_ms, 2000.0);
      } else {
        EXPECT_EQ(fixture.state.polls.load(), 1u);
      }
    } else {
      EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::Healthy);
      EXPECT_EQ(telemetry.input_conversion_failures, 0u);
      EXPECT_EQ(fixture.output.starts.load(), 1u);
      EXPECT_EQ(fixture.input.disposals.load(), 0u);
      EXPECT_EQ(fixture.output.disposals.load(), 0u);
      EXPECT_EQ(fixture.state.polls.load(), 1u);
    }
    measurements[0].push_back(start_ms);
    for (size_t index = 0; index < control_ms.size(); ++index) {
      measurements[index + 1].push_back(control_ms[index]);
    }
    measurements[4].push_back(pause_ms);
  }
}

TEST(CoreAudioSyntheticPrimeTest, DelayedInputHoldsStopButNotStatus) {
  ControlMeasurements measurements;
  measureContendedPrime(false, false, 24, measurements);
  reportControlMeasurements("delayed_input", std::move(measurements));
}

TEST(CoreAudioSyntheticPrimeTest, ControlledTimeoutCleansUpAndHoldsStopButNotStatus) {
  ControlMeasurements measurements;
  measureContendedPrime(true, false, 24, measurements);
  reportControlMeasurements("controlled_timeout", std::move(measurements));
}

TEST(CoreAudioSyntheticPrimeTest, RealPrimePollDeadlineIsNotAnEndToEndBound) {
  ControlMeasurements measurements;
  measureContendedPrime(true, true, 1, measurements);
  reportControlMeasurements("real_two_second_poll", std::move(measurements));
}

TEST(CoreAudioSyntheticPrimeTest, SeparateDevicesMayRunAtTheirOwnBufferSizes) {
  constexpr AudioDeviceID kOutput = 7201;
  constexpr AudioDeviceID kInput = 7202;
  constexpr AudioDeviceID kAggregate = 7203;
  struct Case {
    AudioDeviceID aggregate;
    AudioDeviceID changed;
  };
  for (const auto& [aggregate, changed] :
       {Case{0, kInput}, Case{0, kOutput}, Case{kAggregate, kInput}, Case{kAggregate, kOutput},
        Case{kAggregate, kAggregate}}) {
    SCOPED_TRACE(testing::Message() << "aggregate " << aggregate << ", changed " << changed);
    SyntheticStartup startup;
    ASSERT_EQ(startup.prepare(true), SessionGraphError::OK);
    AudioStreamBasicDescription format{};
    format.mFormatID = kAudioFormatLinearPCM;
    format.mChannelsPerFrame = 1;
    for (const AudioDeviceID device : {kOutput, kInput}) {
      startup.properties->setFormat(device + 100, kAudioStreamPropertyVirtualFormat, format);
      startup.properties->setFormat(device + 100, kAudioStreamPropertyPhysicalFormat, format);
    }
    startup.properties->setAlive(kAggregate, 1);
    startup.properties->setRate(kAggregate, 48000.0);
    startup.properties->setBuffer(kAggregate, 256);
    startup.properties->setBuffer(kOutput, 512);
    startup.properties->setBuffer(kInput, 128);

    ASSERT_TRUE(CoreAudioDriverTestAccess::startProductionMonitor(startup.driver, aggregate));
    EXPECT_EQ(startup.driver.getActiveRoute().actual_buffer_frames, aggregate != 0 ? 256u : 512u);

    startup.properties->setBuffer(changed, 1024);
    startup.properties->notify(changed, kAudioDevicePropertyBufferFrameSize);
    EXPECT_EQ(CoreAudioDriverTestAccess::pollMonitor(startup.driver),
              CoreAudioRoutePollResult::BufferSizeChanged);
  }
}

TEST(CoreAudioSyntheticPrimeTest, InputAndOutputStartFailuresPublishBackendStatusWithoutPlayback) {
  for (const bool fail_input : {true, false}) {
    SCOPED_TRACE(fail_input);
    SyntheticStartup fixture;
    ASSERT_EQ(fixture.prepare(true), SessionGraphError::OK);
    (fail_input ? fixture.input : fixture.output).start_status = kInjectedOutputStartStatus;
    if (!fail_input) {
      ASSERT_EQ(CoreAudioDriverTestAccess::supplyInput(fixture.driver).status,
                audio_utils::DirectionalSrcStatus::Ok);
    }
    EXPECT_EQ(fixture.driver.start(&fixture.callback), SessionGraphError::InternalError);
    EXPECT_FALSE(fixture.driver.isRunning());
    const auto telemetry = fixture.driver.getTelemetry();
    EXPECT_EQ(telemetry.route_outcome, AudioRouteRuntimeOutcome::BackendFailure);
    EXPECT_EQ(telemetry.route_backend_error, kInjectedOutputStartStatus);
    EXPECT_EQ(telemetry.input_conversion_failures, 0u);
    EXPECT_EQ(fixture.callback.calls.load(), 0u);
    EXPECT_EQ(fixture.properties->listenerCount(), 0u);
    EXPECT_FALSE(CoreAudioDriverTestAccess::inputAdmitted(fixture.driver));
    EXPECT_FALSE(CoreAudioDriverTestAccess::outputAdmitted(fixture.driver));
    EXPECT_FALSE(CoreAudioDriverTestAccess::clientAdmitted(fixture.driver));
    EXPECT_EQ(fixture.input.starts.load(), 1u);
    EXPECT_EQ(fixture.output.starts.load(), fail_input ? 0u : 1u);
    EXPECT_EQ(fixture.driver.start(&fixture.callback), SessionGraphError::NotReady);
  }
}

constexpr uint32_t kRenderFrames = 128;
constexpr uint16_t kRenderLanes = 2;
constexpr float kHostSample = 0.5f;
constexpr float kIoSentinel = -7.0f;

// processAudio call `n` writes kHostSample to every lane whose bit is set in
// write_masks[n] and leaves every other lane untouched, as a host may.
class ScriptedOutputCallback final : public IAudioCallback {
public:
  explicit ScriptedOutputCallback(std::vector<uint32_t> masks) : write_masks(std::move(masks)) {}

  void processAudio(const AudioProcessBlock& block) noexcept override {
    const uint32_t call = calls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t mask = call < write_masks.size() ? write_masks[call] : 0u;
    for (uint16_t channel = 0; channel < block.num_output_channels; ++channel) {
      if ((mask & (uint32_t{1} << channel)) != 0) {
        std::fill_n(block.output_buffers[channel], block.num_frames, kHostSample);
      }
    }
  }

  const std::vector<uint32_t> write_masks;
  std::atomic<uint32_t> calls{0};
};

struct RenderTarget {
  alignas(AudioBufferList) std::array<
      std::byte, sizeof(AudioBufferList) + (kRenderLanes - 1) * sizeof(AudioBuffer)> storage{};
  std::array<std::array<float, kRenderFrames>, kRenderLanes> lanes{};

  AudioBufferList* list() {
    return reinterpret_cast<AudioBufferList*>(storage.data());
  }

  // Pre-fills ioData with a sentinel so every asserted value was written by
  // the callback under test.
  void reset(uint16_t lane_count) {
    AudioBufferList* buffers = list();
    buffers->mNumberBuffers = lane_count;
    for (uint16_t lane = 0; lane < lane_count; ++lane) {
      lanes[lane].fill(kIoSentinel);
      buffers->mBuffers[lane].mNumberChannels = 1u;
      buffers->mBuffers[lane].mDataByteSize = kRenderFrames * sizeof(float);
      buffers->mBuffers[lane].mData = lanes[lane].data();
    }
  }
};

void startRenderingFixture(SyntheticStartup& fixture, ScriptedOutputCallback& callback,
                           uint16_t lane_count) {
  ASSERT_EQ(fixture.prepare(true), SessionGraphError::OK);
  ASSERT_TRUE(CoreAudioDriverTestAccess::prepareRenderPath(fixture.driver, lane_count));
  // Satisfy the production prime target before start() so its readiness poll
  // never waits on the synthetic clock.
  for (int supply = 0; supply < 16 && !CoreAudioDriverTestAccess::inputPrimed(fixture.driver);
       ++supply) {
    ASSERT_EQ(CoreAudioDriverTestAccess::supplyInput(fixture.driver).status,
              audio_utils::DirectionalSrcStatus::Ok);
  }
  ASSERT_TRUE(CoreAudioDriverTestAccess::inputPrimed(fixture.driver));
  ASSERT_EQ(fixture.driver.start(&callback), SessionGraphError::OK);
  ASSERT_TRUE(fixture.driver.isRunning());
}

void renderOnce(SyntheticStartup& fixture, RenderTarget& target, uint16_t lane_count) {
  ASSERT_EQ(CoreAudioDriverTestAccess::supplyInput(fixture.driver).status,
            audio_utils::DirectionalSrcStatus::Ok);
  target.reset(lane_count);
  AudioUnitRenderActionFlags action_flags = 0;
  ASSERT_EQ(CoreAudioDriver::renderCallbackForTesting(&fixture.driver, &action_flags, nullptr, 0,
                                                      kRenderFrames, target.list()),
            noErr);
}

void expectLane(const RenderTarget& target, uint16_t lane, float expected) {
  for (uint32_t frame = 0; frame < kRenderFrames; ++frame) {
    ASSERT_EQ(target.lanes[lane][frame], expected) << "lane " << lane << " frame " << frame;
  }
}

TEST(CoreAudioOutputOnlyInjectedTest, HostWritingNothingYieldsSilence) {
  SyntheticStartup fixture;
  ScriptedOutputCallback callback({0b11u, 0b00u});
  ASSERT_NO_FATAL_FAILURE(startRenderingFixture(fixture, callback, kRenderLanes));
  RenderTarget target;

  ASSERT_NO_FATAL_FAILURE(renderOnce(fixture, target, kRenderLanes));
  ASSERT_EQ(callback.calls.load(), 1u);
  for (uint16_t lane = 0; lane < kRenderLanes; ++lane) {
    expectLane(target, lane, kHostSample);
  }

  // The host writes nothing: the previous callback's audio must not reappear.
  ASSERT_NO_FATAL_FAILURE(renderOnce(fixture, target, kRenderLanes));
  ASSERT_EQ(callback.calls.load(), 2u);
  for (uint16_t lane = 0; lane < kRenderLanes; ++lane) {
    expectLane(target, lane, 0.0f);
  }

  EXPECT_EQ(fixture.driver.stop(), SessionGraphError::OK);
}

TEST(CoreAudioOutputOnlyInjectedTest, HostWritingOneChannelLeavesOthersSilent) {
  SyntheticStartup fixture;
  ScriptedOutputCallback callback({0b11u, 0b01u});
  ASSERT_NO_FATAL_FAILURE(startRenderingFixture(fixture, callback, kRenderLanes));
  RenderTarget target;

  ASSERT_NO_FATAL_FAILURE(renderOnce(fixture, target, kRenderLanes));
  ASSERT_EQ(callback.calls.load(), 1u);
  expectLane(target, 0, kHostSample);
  expectLane(target, 1, kHostSample);

  // Only lane 0 is written; lane 1 must be silence, not the previous chunk.
  ASSERT_NO_FATAL_FAILURE(renderOnce(fixture, target, kRenderLanes));
  ASSERT_EQ(callback.calls.load(), 2u);
  expectLane(target, 0, kHostSample);
  expectLane(target, 1, 0.0f);

  EXPECT_EQ(fixture.driver.stop(), SessionGraphError::OK);
}

class TimelineRecorder final : public IAudioCallback {
public:
  void processAudio(const AudioProcessBlock& block) noexcept override {
    discontinuities.push_back(block.discontinuity);
  }

  std::vector<bool> discontinuities;
};

struct DeviceTimelineStartup {
  SyntheticUnit output;
  std::shared_ptr<test_support::FakeCoreAudioPropertyApi> properties =
      std::make_shared<test_support::FakeCoreAudioPropertyApi>();
  CoreAudioDriver driver{std::make_shared<OutputOnlyRouteQuery>(7201, 2, 48000.0), properties};
  TimelineRecorder callback;

  SessionGraphError prepare() {
    properties->setAlive(7201, 1);
    properties->setRate(7201, 48000.0);
    properties->setBuffer(7201, 128);
    properties->setDeviceUID(7201, "synthetic.output");
    properties->setLatency(7201, kAudioObjectPropertyScopeOutput, 0);
    properties->setSafetyOffset(7201, kAudioObjectPropertyScopeOutput, 0);
    properties->setStreams(7201, kAudioObjectPropertyScopeOutput, {7301});
    properties->setStreamLatency(7301, 0);
    detail::CoreAudioDriverControlTestHooks hooks;
    hooks.stopUnit = &SyntheticUnit::stop;
    hooks.uninitializeUnit = &SyntheticUnit::uninitialize;
    hooks.disposeUnit = &SyntheticUnit::dispose;
    hooks.getUnitProperty = &SyntheticUnit::getProperty;
    return CoreAudioDriverTestAccess::prepareDeviceTimelineOutput(driver, output.handle(), hooks,
                                                                  &SyntheticUnit::start);
  }
};

// Renders one block whose device timestamp starts at `sample_time`; a negative
// value renders without a timestamp.
void renderAt(DeviceTimelineStartup& fixture, RenderTarget& target, double sample_time) {
  target.reset(kRenderLanes);
  AudioTimeStamp timestamp{};
  timestamp.mFlags = kAudioTimeStampSampleTimeValid;
  timestamp.mSampleTime = sample_time;
  AudioUnitRenderActionFlags action_flags = 0;
  ASSERT_EQ(CoreAudioDriver::renderCallbackForTesting(&fixture.driver, &action_flags,
                                                      sample_time < 0.0 ? nullptr : &timestamp, 0,
                                                      kRenderFrames, target.list()),
            noErr);
}

TEST(CoreAudioOutputOnlyInjectedTest, DeviceTimelineJumpsAreCountedButNeverTheFirstBlock) {
  DeviceTimelineStartup fixture;
  ASSERT_EQ(fixture.prepare(), SessionGraphError::OK);
  RenderTarget target;
  ASSERT_EQ(fixture.driver.start(&fixture.callback), SessionGraphError::OK);

  // The first block after start() has no expected position to compare with.
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, 90000.0));
  EXPECT_EQ(fixture.driver.getTelemetry().output_discontinuities, 0u);
  // A contiguous block is not a glitch.
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, 90000.0 + kRenderFrames));
  EXPECT_EQ(fixture.driver.getTelemetry().output_discontinuities, 0u);
  // The device skipped ahead by three blocks: exactly one discontinuity.
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, 90000.0 + 5 * kRenderFrames));
  EXPECT_EQ(fixture.driver.getTelemetry().output_discontinuities, 1u);
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, 90000.0 + 6 * kRenderFrames));
  EXPECT_EQ(fixture.driver.getTelemetry().output_discontinuities, 1u);

  // Without a device timestamp there is nothing to compare, and the block
  // after it starts a new timeline instead of counting.
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, -1.0));
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, 5000.0));
  EXPECT_EQ(fixture.driver.getTelemetry().output_discontinuities, 1u);

  // A restart begins a new timeline: its first block never counts.
  ASSERT_EQ(fixture.driver.stop(), SessionGraphError::OK);
  ASSERT_EQ(fixture.driver.start(&fixture.callback), SessionGraphError::OK);
  ASSERT_NO_FATAL_FAILURE(renderAt(fixture, target, 777.0));
  EXPECT_EQ(fixture.driver.getTelemetry().output_discontinuities, 1u);
  ASSERT_EQ(fixture.driver.stop(), SessionGraphError::OK);

  // The host still sees the same blocks flagged: first, jump, no timestamp
  // and its successor, then the restart's first block.
  EXPECT_EQ(fixture.callback.discontinuities,
            (std::vector<bool>{true, false, true, false, true, true, true}));
}

// Scripted monitor clock: each device callback reads it twice (start, end).
// Callback n starts at n seconds and lasts g_callback_duration_ns.
std::atomic<uint64_t> g_clock_reads{0};
std::atomic<uint64_t> g_callback_duration_ns{0};

uint64_t scriptedCallbackClock() noexcept {
  const uint64_t read = g_clock_reads.fetch_add(1, std::memory_order_relaxed);
  const uint64_t start = (read / 2) * 1'000'000'000ull;
  return (read % 2) == 0 ? start : start + g_callback_duration_ns.load(std::memory_order_relaxed);
}

// A host that reports each block it renders in host scope, as a host timing
// its own processing does, and counts the frames it was asked to render.
class HostScopeRecorder final : public IAudioCallback {
public:
  explicit HostScopeRecorder(IPerformanceMonitor& monitor) : monitor_(monitor) {}

  void processAudio(const AudioProcessBlock& block) noexcept override {
    frames_rendered += block.num_frames;
    ++blocks;
    monitor_.recordHostProcessing(25, (uint64_t{block.num_frames} * 1'000'000u) / 48000u, 3);
  }

  uint32_t activeClipCount() const noexcept override {
    return 3;
  }

  uint64_t frames_rendered = 0;
  uint64_t blocks = 0;

private:
  IPerformanceMonitor& monitor_;
};

constexpr uint32_t kMonitoredMaxFrames = 512;

struct MonitoredOutputStartup {
  SyntheticUnit output;
  std::shared_ptr<test_support::FakeCoreAudioPropertyApi> properties =
      std::make_shared<test_support::FakeCoreAudioPropertyApi>();
  std::unique_ptr<IPerformanceMonitor> monitor = createStandalonePerformanceMonitor();
  HostScopeRecorder host{*monitor};
  std::unique_ptr<CoreAudioDriver> driver; // Destroyed before the host and monitor it borrows.
  alignas(AudioBufferList) std::array<
      std::byte, sizeof(AudioBufferList) + (kRenderLanes - 1) * sizeof(AudioBuffer)> storage{};
  std::array<std::array<float, kMonitoredMaxFrames>, kRenderLanes> lanes{};

  SessionGraphError start(uint32_t physical_rate, uint32_t host_block_frames) {
    g_clock_reads.store(0);
    g_callback_duration_ns.store(1'000'000); // 1 ms per device callback
    driver = std::make_unique<CoreAudioDriver>(
        std::make_shared<OutputOnlyRouteQuery>(7201, 2, static_cast<double>(physical_rate)),
        properties);
    properties->setAlive(7201, 1);
    properties->setRate(7201, physical_rate);
    properties->setBuffer(7201, kMonitoredMaxFrames);
    properties->setDeviceUID(7201, "synthetic.output");
    properties->setLatency(7201, kAudioObjectPropertyScopeOutput, 0);
    properties->setSafetyOffset(7201, kAudioObjectPropertyScopeOutput, 0);
    properties->setStreams(7201, kAudioObjectPropertyScopeOutput, {7301});
    properties->setStreamLatency(7301, 0);
    detail::CoreAudioDriverControlTestHooks hooks;
    hooks.stopUnit = &SyntheticUnit::stop;
    hooks.uninitializeUnit = &SyntheticUnit::uninitialize;
    hooks.disposeUnit = &SyntheticUnit::dispose;
    hooks.getUnitProperty = &SyntheticUnit::getProperty;
    const auto prepared = CoreAudioDriverTestAccess::prepareMonitoredOutput(
        *driver, output.handle(), hooks, &SyntheticUnit::start, physical_rate, kMonitoredMaxFrames,
        host_block_frames, &scriptedCallbackClock);
    if (prepared != SessionGraphError::OK) {
      return prepared;
    }
    driver->setPerformanceMonitor(monitor.get());
    return driver->start(&host);
  }

  // One device callback of `device_frames` at the device rate.
  void render(uint32_t device_frames) {
    auto* buffers = reinterpret_cast<AudioBufferList*>(storage.data());
    buffers->mNumberBuffers = kRenderLanes;
    for (uint16_t lane = 0; lane < kRenderLanes; ++lane) {
      buffers->mBuffers[lane].mNumberChannels = 1u;
      buffers->mBuffers[lane].mDataByteSize = device_frames * sizeof(float);
      buffers->mBuffers[lane].mData = lanes[lane].data();
    }
    AudioUnitRenderActionFlags action_flags = 0;
    ASSERT_EQ(CoreAudioDriver::renderCallbackForTesting(driver.get(), &action_flags, nullptr, 0,
                                                        device_frames, buffers),
              noErr);
  }

  uint64_t histogramTotal() const {
    uint64_t total = 0;
    for (const auto& bucket : monitor->getCallbackTimingHistogram()) {
      total += bucket.second;
    }
    return total;
  }
};

TEST(CoreAudioMonitorAccountingTest, HostRecordingCountsA256FrameCallbackOnce) {
  MonitoredOutputStartup fixture;
  ASSERT_EQ(fixture.start(48000, 256), SessionGraphError::OK);

  ASSERT_NO_FATAL_FAILURE(fixture.render(256));

  const auto metrics = fixture.monitor->getMetrics();
  EXPECT_EQ(fixture.host.blocks, 1u);
  EXPECT_EQ(metrics.totalSamplesProcessed, 256u);
  EXPECT_EQ(fixture.histogramTotal(), 1u);
  EXPECT_NEAR(metrics.latencyMs, 256.0f / 48.0f, 0.00001f);
  // Driver CPU: 1 ms of a 5333 us callback, smoothed once from zero.
  EXPECT_NEAR(metrics.cpuUsagePercent, 0.1f * (1000.0f / 5333.0f) * 100.0f, 0.0001f);
  EXPECT_EQ(metrics.activeClipCount, 3u);
  EXPECT_EQ(metrics.hostProcessingCount, 1u);
  EXPECT_EQ(metrics.hostProcessingTimeUs, 25u);
  EXPECT_EQ(metrics.hostBufferTimeUs, 5333u);
  EXPECT_EQ(fixture.driver->stop(), SessionGraphError::OK);
}

TEST(CoreAudioMonitorAccountingTest, UnequalCallbacksAndAnIsolatedSpikeTotalFramesRendered) {
  MonitoredOutputStartup fixture;
  ASSERT_EQ(fixture.start(48000, 128), SessionGraphError::OK);

  // 480 renders as 128 + 128 + 128 + 96; the 200-frame callback is the spike.
  const std::array<uint32_t, 5> device_frames = {480, 96, 200, 512, 256};
  uint64_t delivered = 0;
  for (size_t index = 0; index < device_frames.size(); ++index) {
    g_callback_duration_ns.store(index == 2 ? 40'000'000u : 1'000'000u);
    ASSERT_NO_FATAL_FAILURE(fixture.render(device_frames[index]));
    delivered += device_frames[index];
  }

  const auto metrics = fixture.monitor->getMetrics();
  EXPECT_EQ(fixture.host.frames_rendered, delivered);
  EXPECT_EQ(metrics.totalSamplesProcessed, delivered);
  EXPECT_EQ(fixture.histogramTotal(), device_frames.size());
  EXPECT_EQ(fixture.monitor->getCallbackTimingHistogram()[6].second, 1u);
  EXPECT_GT(fixture.monitor->getPeakCpuUsage(), 100.0f);
  EXPECT_NEAR(metrics.latencyMs, 256.0f / 48.0f, 0.00001f);
  EXPECT_EQ(metrics.hostProcessingCount, 4u + 1u + 2u + 4u + 2u);
  EXPECT_EQ(metrics.hostProcessingCount, fixture.host.blocks);
  EXPECT_EQ(metrics.hostDeadlineMissCount, 0u);
  EXPECT_EQ(fixture.driver->stop(), SessionGraphError::OK);
}

TEST(CoreAudioMonitorAccountingTest, ConvertedOutputTotalsTheHostFramesRendered) {
  MonitoredOutputStartup fixture;
  ASSERT_EQ(fixture.start(44100, 128), SessionGraphError::OK);

  for (int callback = 0; callback < 8; ++callback) {
    ASSERT_NO_FATAL_FAILURE(fixture.render(callback % 2 == 0 ? 512 : 441));
  }

  const auto metrics = fixture.monitor->getMetrics();
  // The host renders at 48 kHz for a 44.1 kHz device: the total is the frames
  // the host rendered, each counted once, never the device frames.
  EXPECT_GT(fixture.host.frames_rendered, 4u * 512u + 4u * 441u);
  EXPECT_EQ(metrics.totalSamplesProcessed, fixture.host.frames_rendered);
  EXPECT_EQ(fixture.histogramTotal(), 8u);
  EXPECT_EQ(metrics.hostProcessingCount, fixture.host.blocks);
  EXPECT_EQ(fixture.driver->stop(), SessionGraphError::OK);
}

} // namespace
} // namespace orpheus
#endif
