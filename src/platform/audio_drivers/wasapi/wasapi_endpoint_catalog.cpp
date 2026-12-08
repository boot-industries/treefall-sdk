// SPDX-License-Identifier: MIT
#include "wasapi_endpoint_catalog.h"

#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <vector>

namespace orpheus::detail {
namespace {

void insertSortedUnique(std::vector<uint32_t>& values, uint32_t value) {
  if (value == 0) {
    return;
  }
  const auto position = std::lower_bound(values.begin(), values.end(), value);
  if (position == values.end() || *position != value) {
    values.insert(position, value);
  }
}

constexpr std::array<uint32_t, 4> kSessionSampleRates = {44100, 48000, 88200, 96000};
constexpr std::array<uint32_t, 5> kSessionBufferSizes = {128, 256, 512, 1024, 2048};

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

  for (const uint32_t rate : readings.verified_sample_rates) {
    insertSortedUnique(facts.info.supportedSampleRates, rate);
  }
  insertSortedUnique(facts.info.supportedSampleRates, format.sample_rate);
  for (const uint32_t size : readings.buffer_sizes) {
    insertSortedUnique(facts.info.supportedBufferSizes, size);
  }
  return facts;
}

AudioEndpointCapabilities makeWasapiEndpointCapabilities(const WasapiEndpointFacts& facts) {
  if (facts.format_source != WasapiFormatSource::Unknown) {
    // An engine that offers a shorter period than its default can open a
    // low-latency stream at it, so buffer sizes down to that period are real.
    const uint32_t smallest_period =
        facts.minimum_period_frames != 0 &&
                facts.minimum_period_frames < facts.default_period_frames
            ? facts.minimum_period_frames
            : facts.default_period_frames;
    return makeWasapiEndpointCapabilities(facts.info, facts.mix_sample_rate, smallest_period);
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

  endpoint.supported_sample_rates.assign(kSessionSampleRates.begin(), kSessionSampleRates.end());
  if (mixSampleRate != 0 &&
      std::find(endpoint.supported_sample_rates.begin(), endpoint.supported_sample_rates.end(),
                mixSampleRate) == endpoint.supported_sample_rates.end()) {
    endpoint.supported_sample_rates.push_back(mixSampleRate);
  }
  std::sort(endpoint.supported_sample_rates.begin(), endpoint.supported_sample_rates.end());
  endpoint.nominal_sample_rate = mixSampleRate;

  for (const uint32_t size : kSessionBufferSizes) {
    if (size >= smallestPeriodFrames) {
      endpoint.supported_buffer_sizes.push_back(size);
    }
  }
  endpoint.current_buffer_size = 0;
  return endpoint;
}

} // namespace orpheus::detail
