// SPDX-License-Identifier: MIT
#include "wasapi_endpoint_catalog.h"

#include <algorithm>
#include <array>
#include <limits>
#include <string>

namespace orpheus::detail {
namespace {

constexpr std::array<uint32_t, 4> kSessionSampleRates = {44100, 48000, 88200, 96000};
constexpr std::array<uint32_t, 5> kSessionBufferSizes = {128, 256, 512, 1024, 2048};

} // namespace

AudioEndpointCapabilities makeWasapiEndpointCapabilities(const AudioDeviceInfo& info,
                                                         uint32_t mixSampleRate,
                                                         uint32_t defaultPeriodFrames) {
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
    if (size >= defaultPeriodFrames) {
      endpoint.supported_buffer_sizes.push_back(size);
    }
  }
  endpoint.current_buffer_size = 0;
  return endpoint;
}

} // namespace orpheus::detail
