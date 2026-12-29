// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <limits>

namespace orpheus::detail {

enum class WASAPISampleType { Unsupported, Pcm16, Float32 };

/// Native descriptor facts; zero channel mask means unspecified speaker placement.
struct WASAPIFormatShape {
  uint32_t sample_rate{0};
  uint16_t channels{0};
  uint16_t bits_per_sample{0};
  uint16_t block_align{0};
  uint32_t average_bytes_per_second{0};
  uint32_t channel_mask{0};
  uint16_t valid_bits_per_sample{0};
  bool extensible{false};
  WASAPISampleType encoding{WASAPISampleType::Unsupported};
};

/// Allocation-free validation shared by the native descriptor bridge and driver.
///
/// The shape is the endpoint's own stream format: the driver opens the stream
/// at the endpoint's channel count and writes the host's channels into the
/// lanes its channel map names, so the channel count is not compared with a
/// request here.
inline constexpr bool validateWASAPIFormatShape(const WASAPIFormatShape& shape) noexcept {
  if (shape.sample_rate == 0 || shape.channels == 0) {
    return false;
  }
  const uint16_t supported_bits = shape.encoding == WASAPISampleType::Pcm16
                                      ? 16
                                      : (shape.encoding == WASAPISampleType::Float32 ? 32 : 0);
  if (supported_bits == 0 || shape.bits_per_sample != supported_bits ||
      (shape.extensible && shape.valid_bits_per_sample != supported_bits)) {
    return false;
  }
  const uint32_t block_align = static_cast<uint32_t>(shape.channels) * (supported_bits / 8u);
  const uint64_t average_bytes = static_cast<uint64_t>(shape.sample_rate) * block_align;
  if (block_align > std::numeric_limits<uint16_t>::max() || shape.block_align != block_align ||
      average_bytes > std::numeric_limits<uint32_t>::max() ||
      shape.average_bytes_per_second != average_bytes) {
    return false;
  }
  // The speaker mask is not checked. The stream opens on the format the
  // endpoint itself reported, and Windows accepts that format whatever its
  // mask says; some drivers report a mask whose bit count is not the channel
  // count.
  return true;
}

} // namespace orpheus::detail
