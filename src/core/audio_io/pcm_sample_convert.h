// SPDX-License-Identifier: MIT
#pragma once

#include <cmath>
#include <cstdint>

namespace orpheus {

/// Float to integer PCM conversions of the audio file writer.
///
/// Every conversion saturates (never wraps) and maps NaN to 0, so a file's bytes
/// depend only on the input values. The WAV/AIFF rule (scale to 32 bits,
/// round to nearest even, keep the top bits) and the FLAC rule (scale to the
/// sample width, round to nearest even) are different on purpose: each container
/// keeps the quantization the SDK has always written for it.

/// 32-bit intermediate of the WAV/AIFF rule: round-to-nearest-even of x * 2^31,
/// saturated to the int32 range.
inline int32_t pcmScaleToInt32(float x) noexcept {
  const float scaled = x * 2147483648.0f;
  if (scaled != scaled)
    return 0;
  if (scaled >= 2147483647.0f)
    return INT32_MAX;
  if (scaled <= -2147483648.0f)
    return INT32_MIN;
  return static_cast<int32_t>(std::lrintf(scaled));
}

/// 16-bit WAV/AIFF sample: the top 16 bits of the 32-bit intermediate.
inline int16_t pcmToInt16(float x) noexcept {
  return static_cast<int16_t>(pcmScaleToInt32(x) >> 16);
}

/// 24-bit WAV/AIFF sample (sign-extended in an int32): the top 24 bits of the
/// 32-bit intermediate.
inline int32_t pcmToInt24(float x) noexcept {
  return pcmScaleToInt32(x) >> 8;
}

/// FLAC sample of `bits` width (16 or 24): round-to-nearest-even of x * 2^(bits-1),
/// saturated to [-2^(bits-1), 2^(bits-1) - 1].
inline int32_t pcmToFlacSample(float x, unsigned bits) noexcept {
  const float full_scale = bits == 16 ? 32768.0f : 8388608.0f;
  const float scaled = x * full_scale;
  if (scaled != scaled)
    return 0;
  if (scaled >= full_scale - 1.0f)
    return static_cast<int32_t>(full_scale) - 1;
  if (scaled <= -full_scale)
    return -static_cast<int32_t>(full_scale);
  return static_cast<int32_t>(std::lrintf(scaled));
}

} // namespace orpheus
