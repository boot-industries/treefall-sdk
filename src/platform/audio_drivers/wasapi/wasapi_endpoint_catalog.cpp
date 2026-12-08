// SPDX-License-Identifier: MIT
#include "wasapi_endpoint_catalog.h"

#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <vector>

namespace orpheus::detail {
namespace {

constexpr std::array<uint32_t, 4> kSessionSampleRates = {44100, 48000, 88200, 96000};
constexpr std::array<uint32_t, 5> kSessionBufferSizes = {128, 256, 512, 1024, 2048};

// The session rates plus the endpoint's own: the engine converts the others.
std::vector<uint32_t> sessionSampleRates(uint32_t mix_sample_rate) {
  std::vector<uint32_t> rates(kSessionSampleRates.begin(), kSessionSampleRates.end());
  if (mix_sample_rate != 0 &&
      std::find(rates.begin(), rates.end(), mix_sample_rate) == rates.end()) {
    rates.push_back(mix_sample_rate);
  }
  std::sort(rates.begin(), rates.end());
  return rates;
}

// The session buffer sizes a stream can open at: none below the shortest
// engine period.
std::vector<uint32_t> sessionBufferSizes(uint32_t smallest_period_frames) {
  std::vector<uint32_t> sizes;
  for (const uint32_t size : kSessionBufferSizes) {
    if (size >= smallest_period_frames) {
      sizes.push_back(size);
    }
  }
  return sizes;
}

// An engine that offers a shorter period than its default can open a
// low-latency stream at it, so buffer sizes down to that period are real.
uint32_t smallestEnginePeriod(const WasapiEndpointFacts& facts) {
  return facts.minimum_period_frames != 0 &&
                 facts.minimum_period_frames < facts.default_period_frames
             ? facts.minimum_period_frames
             : facts.default_period_frames;
}

} // namespace

WasapiEndpointFacts makeWasapiEndpointFacts(const WasapiEndpointReadings& readings) {
  WasapiEndpointFacts facts;
  facts.info.deviceId = "wasapi:" + readings.endpoint_id;
  facts.info.name = readings.friendly_name.empty() ? readings.endpoint_id : readings.friendly_name;
  facts.info.driverType = "WASAPI";
  facts.info.isDefaultDevice = readings.is_default;
  facts.default_period_frames = readings.default_period_frames;
  facts.minimum_period_frames = readings.minimum_period_frames;

  WasapiFormatReading format;
  if (readings.mix_format.usable()) {
    format = readings.mix_format;
    facts.format_source = WasapiFormatSource::MixFormat;
  } else if (readings.device_format.usable()) {
    format = readings.device_format;
    facts.format_source = WasapiFormatSource::DeviceFormatProperty;
  }
  facts.info.minChannels = format.channels;
  facts.info.maxChannels = format.channels;
  facts.mix_sample_rate = format.sample_rate;

  if (facts.format_source != WasapiFormatSource::Unknown) {
    // The same lists the capability record carries, so setActiveDevice accepts
    // every rate and buffer size either record offers.
    facts.info.supportedSampleRates = sessionSampleRates(format.sample_rate);
    facts.info.supportedBufferSizes = sessionBufferSizes(smallestEnginePeriod(facts));
  }
  return facts;
}

AudioEndpointCapabilities makeWasapiEndpointCapabilities(const WasapiEndpointFacts& facts) {
  if (facts.format_source != WasapiFormatSource::Unknown) {
    return makeWasapiEndpointCapabilities(facts.info, facts.mix_sample_rate,
                                          smallestEnginePeriod(facts));
  }
  AudioEndpointCapabilities endpoint;
  endpoint.device_id = facts.info.deviceId;
  endpoint.display_name = facts.info.name;
  endpoint.availability = AudioEndpointAvailability::FormatUnavailable;
  endpoint.is_default_output = facts.info.isDefaultDevice;
  endpoint.supports_output = true;
  return endpoint;
}

AudioEndpointCapabilities makeWasapiEndpointCapabilities(const AudioDeviceInfo& info,
                                                         uint32_t mixSampleRate,
                                                         uint32_t smallestPeriodFrames) {
  AudioEndpointCapabilities endpoint;
  endpoint.device_id = info.deviceId;
  endpoint.display_name = info.name;
  endpoint.availability = AudioEndpointAvailability::Available;
  endpoint.is_default_output = info.isDefaultDevice;
  endpoint.supports_output = true;

  const uint32_t channels =
      std::min<uint32_t>(info.maxChannels, std::numeric_limits<uint16_t>::max());
  endpoint.output_channels.reserve(channels);
  for (uint32_t channel = 0; channel < channels; ++channel) {
    endpoint.output_channels.push_back({static_cast<uint16_t>(channel),
                                        info.deviceId + ":output:" + std::to_string(channel),
                                        info.name + " Output " + std::to_string(channel + 1)});
  }

  endpoint.supported_sample_rates = sessionSampleRates(mixSampleRate);
  endpoint.nominal_sample_rate = mixSampleRate;
  endpoint.supported_buffer_sizes = sessionBufferSizes(smallestPeriodFrames);
  endpoint.current_buffer_size = 0;
  return endpoint;
}

} // namespace orpheus::detail
