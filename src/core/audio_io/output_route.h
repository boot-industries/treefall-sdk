// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// Header-only: the platform driver libraries do not link orpheus_audio_io.
namespace orpheus::detail {

/// The driver configuration an output-only route request asks for, or nothing
/// when the request is malformed: no lanes, a zero rate, a zero or oversized
/// buffer, or more lanes than `max_outputs` (at most 0xffff).
inline std::optional<AudioDriverConfig> makeOutputOnlyConfig(const AudioOutputRouteRequest& request,
                                                             size_t max_outputs = 0xffffu) {
  if (request.output_channel_map.empty() || request.requested_sample_rate == 0 ||
      request.requested_buffer_size == 0 || request.requested_buffer_size > 0xffffu ||
      request.output_channel_map.size() > max_outputs) {
    return std::nullopt;
  }
  AudioDriverConfig config;
  config.sample_rate = request.requested_sample_rate;
  config.buffer_size = static_cast<uint16_t>(request.requested_buffer_size);
  config.num_inputs = 0;
  config.num_outputs = static_cast<uint16_t>(request.output_channel_map.size());
  config.output_device_id = request.output_device_id;
  config.channel_map.output_channels = request.output_channel_map;
  config.output_device_sample_rate = request.output_device_sample_rate;
  return config;
}

/// Resolves a requested logical-to-physical channel map against an endpoint
/// with `physical_count` channels. An empty request selects the first
/// `logical_count` channels; otherwise it must name `logical_count` distinct
/// channels the endpoint has. `resolved` is empty on failure.
inline bool resolveChannelMap(const std::vector<uint16_t>& requested, uint16_t logical_count,
                              size_t physical_count, std::vector<uint16_t>& resolved) {
  resolved.clear();
  if (logical_count > physical_count) {
    return false;
  }
  if (requested.empty()) {
    resolved.resize(logical_count);
    for (uint16_t channel = 0; channel < logical_count; ++channel) {
      resolved[channel] = channel;
    }
    return true;
  }
  if (requested.size() != logical_count) {
    return false;
  }

  resolved.reserve(requested.size());
  for (const uint16_t channel : requested) {
    if (channel >= physical_count ||
        std::find(resolved.begin(), resolved.end(), channel) != resolved.end()) {
      resolved.clear();
      return false;
    }
    resolved.push_back(channel);
  }
  return true;
}

} // namespace orpheus::detail
