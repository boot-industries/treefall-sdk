// SPDX-License-Identifier: MIT
#pragma once

#include "utf8_path.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace orpheus::tests::support {

namespace wav_write_detail {

inline constexpr float kPiF = 3.14159265358979323846f;

inline void PutU16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value & 0xffu));
  out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

inline void PutU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
  }
}

inline void PutTag(std::vector<std::uint8_t>& out, const char (&tag)[5]) {
  out.insert(out.end(), tag, tag + 4);
}

// Canonical 44-byte RIFF/WAVE header for an uncompressed fmt chunk.
inline void PutHeader(std::vector<std::uint8_t>& out, std::uint16_t format_tag,
                      std::uint32_t sample_rate, std::uint16_t channels,
                      std::uint16_t bits_per_sample, std::uint64_t frames) {
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * (bits_per_sample / 8u));
  const std::uint32_t data_bytes = static_cast<std::uint32_t>(frames * block_align);
  PutTag(out, "RIFF");
  PutU32(out, 36u + data_bytes);
  PutTag(out, "WAVE");
  PutTag(out, "fmt ");
  PutU32(out, 16u);
  PutU16(out, format_tag);
  PutU16(out, channels);
  PutU32(out, sample_rate);
  PutU32(out, sample_rate * block_align);
  PutU16(out, block_align);
  PutU16(out, bits_per_sample);
  PutTag(out, "data");
  PutU32(out, data_bytes);
}

inline void Flush(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
  std::ofstream file(path, std::ios::binary);
  if (!file) {
    throw std::runtime_error("Unable to open WAV for writing: " + Utf8Path(path));
  }
  file.write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
  file.close();
  if (!file) {
    throw std::runtime_error("Unable to write WAV: " + Utf8Path(path));
  }
}

template <class Value> std::int16_t ToPcm16(Value value) {
  if constexpr (std::is_integral_v<Value>) {
    return static_cast<std::int16_t>(value);
  } else {
    const auto clamped = std::clamp(static_cast<float>(value), -1.0f, 1.0f);
    return static_cast<std::int16_t>(clamped * 32767.0f);
  }
}

} // namespace wav_write_detail

// 16-bit PCM WAV. sample_at(frame, channel) returns an integer (stored verbatim as int16) or a
// floating value (clamped to [-1, 1], then truncated via static_cast<int16_t>(v * 32767.0f)).
template <class SampleAt>
std::string WritePcm16Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                          std::uint16_t channels, std::uint64_t frames, SampleAt&& sample_at) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(44u + frames * channels * 2u);
  wav_write_detail::PutHeader(bytes, 1u, sample_rate, channels, 16u, frames);
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < channels; ++channel) {
      const auto sample = wav_write_detail::ToPcm16(sample_at(frame, channel));
      wav_write_detail::PutU16(bytes, static_cast<std::uint16_t>(sample));
    }
  }
  wav_write_detail::Flush(path, bytes);
  return Utf8Path(path);
}

// IEEE float32 WAV (format tag 3); sample_at returns float, stored verbatim.
template <class SampleAt>
std::string WriteFloat32Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                            std::uint16_t channels, std::uint64_t frames, SampleAt&& sample_at) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(44u + frames * channels * 4u);
  wav_write_detail::PutHeader(bytes, 3u, sample_rate, channels, 32u, frames);
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < channels; ++channel) {
      const float sample = sample_at(frame, channel);
      std::uint32_t raw = 0;
      static_assert(sizeof(raw) == sizeof(sample));
      std::copy_n(reinterpret_cast<const std::uint8_t*>(&sample), sizeof(raw),
                  reinterpret_cast<std::uint8_t*>(&raw));
      wav_write_detail::PutU32(bytes, raw);
    }
  }
  wav_write_detail::Flush(path, bytes);
  return Utf8Path(path);
}

inline std::string WriteSilentPcm16Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                                       std::uint16_t channels, std::uint64_t frames) {
  return WritePcm16Wav(path, sample_rate, channels, frames,
                       [](std::uint64_t, std::uint16_t) { return std::int16_t{0}; });
}

inline std::string WriteConstantPcm16Wav(const std::filesystem::path& path,
                                         std::uint32_t sample_rate, std::uint16_t channels,
                                         std::uint64_t frames, std::int16_t level) {
  return WritePcm16Wav(path, sample_rate, channels, frames,
                       [level](std::uint64_t, std::uint16_t) { return level; });
}

// amplitude * sin(2 * pi * frequency_hz * frame / sample_rate), the same value on every channel.
inline std::string WriteSinePcm16Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                                     std::uint16_t channels, std::uint64_t frames,
                                     float frequency_hz, float amplitude = 0.3f) {
  return WritePcm16Wav(
      path, sample_rate, channels, frames, [=](std::uint64_t frame, std::uint16_t) {
        return amplitude * std::sin(2.0f * wav_write_detail::kPiF * frequency_hz *
                                    static_cast<float>(frame) / static_cast<float>(sample_rate));
      });
}

// ---------------------------------------------------------------------------------------------
// General WAV writer: unsigned 8-bit, 16/24/32-bit PCM, float32/float64, WAVE_FORMAT_EXTENSIBLE,
// RF64, and malformed-edge controls. The functions above are unchanged.
//
// sample_at(frame, channel) returns an integer (stored verbatim) or a floating value:
//   integer PCM  integral: low `bits` bits written as-is (Pcm8 is the unsigned byte 0..255);
//                floating: clamped to [-1, 1] then truncated after scaling by 2^(bits-1) - 1
//                (Pcm8: 128 + trunc(v * 127)).
//   float        converted to float / double and stored verbatim.
// ---------------------------------------------------------------------------------------------

enum class WavSampleFormat { Pcm8, Pcm16, Pcm24, Pcm32, Float32, Float64 };

// How the RIFF and data size fields relate to the bytes actually written.
enum class WavSizeFields {
  Exact,     // true sizes
  Zero,      // both fields 0 (a streaming header)
  Max,       // both fields 0xFFFFFFFF (a streaming header)
  Oversized, // both fields claim `oversize_bytes` more than is in the file (a truncated file)
};

struct WavChunk {
  std::string id; // four characters
  std::vector<std::uint8_t> payload;
};

struct WavOptions {
  // WAVE_FORMAT_EXTENSIBLE fmt chunk (40 bytes): channel mask, valid bits, subformat GUID.
  bool extensible = false;
  std::optional<std::uint32_t> channel_mask; // default: the conventional mask for the channel count
  std::uint16_t valid_bits = 0;              // 0: the container width
  // RF64: "RF64" + ds64 chunk, RIFF and data size fields 0xFFFFFFFF. size_fields then only
  // matters for Oversized, which inflates the sizes in ds64.
  bool rf64 = false;
  WavSizeFields size_fields = WavSizeFields::Exact;
  std::uint32_t oversize_bytes = 4096;
  std::vector<WavChunk> chunks_before_data; // between fmt and data
  std::vector<WavChunk> chunks_after_data;
};

// Chunk payload of `size` bytes, each `fill`. An odd size gets a pad byte when written.
inline WavChunk MakeWavChunk(const std::string& id, std::size_t size, std::uint8_t fill = 0x5a) {
  return WavChunk{id, std::vector<std::uint8_t>(size, fill)};
}

// LIST/INFO with an ISFT software string.
inline WavChunk MakeListInfoChunk() {
  const std::string text = "treefall-test"; // 13 characters + NUL = 14 bytes, even
  WavChunk chunk{"LIST", {}};
  chunk.payload.insert(chunk.payload.end(), {'I', 'N', 'F', 'O', 'I', 'S', 'F', 'T'});
  wav_write_detail::PutU32(chunk.payload, static_cast<std::uint32_t>(text.size() + 1));
  chunk.payload.insert(chunk.payload.end(), text.begin(), text.end());
  chunk.payload.push_back(0);
  return chunk;
}

// Broadcast Wave "bext": the 602-byte fixed part (no coding history).
inline WavChunk MakeBextChunk() {
  WavChunk chunk{"bext", std::vector<std::uint8_t>(602, 0)};
  const std::string description = "treefall bext";
  std::copy(description.begin(), description.end(), chunk.payload.begin());
  return chunk;
}

// "cue " with one cue point at sample offset 1000.
inline WavChunk MakeCueChunk() {
  WavChunk chunk{"cue ", {}};
  wav_write_detail::PutU32(chunk.payload, 1u);    // cue point count
  wav_write_detail::PutU32(chunk.payload, 1u);    // id
  wav_write_detail::PutU32(chunk.payload, 1000u); // position
  chunk.payload.insert(chunk.payload.end(), {'d', 'a', 't', 'a'});
  wav_write_detail::PutU32(chunk.payload, 0u);    // chunk start
  wav_write_detail::PutU32(chunk.payload, 0u);    // block start
  wav_write_detail::PutU32(chunk.payload, 1000u); // sample offset
  return chunk;
}

// An odd-sized (7-byte) chunk: written followed by one pad byte not counted in its size.
inline WavChunk MakeOddSizedChunk() {
  return MakeWavChunk("odd ", 7);
}

namespace wav_write_detail {

inline void PutU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  PutU32(out, static_cast<std::uint32_t>(value & 0xffffffffu));
  PutU32(out, static_cast<std::uint32_t>(value >> 32));
}

inline void PutId(std::vector<std::uint8_t>& out, const std::string& id) {
  if (id.size() != 4) {
    throw std::invalid_argument("WAV chunk id must be four characters: " + id);
  }
  out.insert(out.end(), id.begin(), id.end());
}

// Chunk header + payload + pad byte when the payload is odd-sized.
inline void PutChunk(std::vector<std::uint8_t>& out, const std::string& id,
                     const std::vector<std::uint8_t>& payload) {
  PutId(out, id);
  PutU32(out, static_cast<std::uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  if ((payload.size() & 1u) != 0u) {
    out.push_back(0);
  }
}

inline std::uint16_t BitsOf(WavSampleFormat format) {
  switch (format) {
  case WavSampleFormat::Pcm8:
    return 8;
  case WavSampleFormat::Pcm16:
    return 16;
  case WavSampleFormat::Pcm24:
    return 24;
  case WavSampleFormat::Pcm32:
  case WavSampleFormat::Float32:
    return 32;
  case WavSampleFormat::Float64:
    return 64;
  }
  return 0;
}

inline bool IsFloat(WavSampleFormat format) {
  return format == WavSampleFormat::Float32 || format == WavSampleFormat::Float64;
}

// Conventional speaker mask for a channel count (0 when there is no convention).
inline std::uint32_t DefaultChannelMask(std::uint16_t channels) {
  switch (channels) {
  case 1:
    return 0x4u; // front centre
  case 2:
    return 0x3u; // front left, front right
  case 4:
    return 0x33u; // quad
  case 6:
    return 0x3fu; // 5.1
  case 8:
    return 0x63fu; // 7.1
  default:
    return 0u;
  }
}

template <class Value> std::int64_t ToScaledInteger(Value value, int bits) {
  if constexpr (std::is_integral_v<Value>) {
    return static_cast<std::int64_t>(value);
  } else {
    const double clamped = std::clamp(static_cast<double>(value), -1.0, 1.0);
    const double full_scale = static_cast<double>((std::int64_t{1} << (bits - 1)) - 1);
    return static_cast<std::int64_t>(clamped * full_scale);
  }
}

template <class Value>
void PutSample(std::vector<std::uint8_t>& out, WavSampleFormat format, Value value) {
  switch (format) {
  case WavSampleFormat::Pcm8: {
    std::int64_t byte = 0;
    if constexpr (std::is_integral_v<Value>) {
      byte = static_cast<std::int64_t>(value);
    } else {
      byte = 128 + ToScaledInteger(value, 8);
    }
    out.push_back(static_cast<std::uint8_t>(byte & 0xff));
    break;
  }
  case WavSampleFormat::Pcm16:
  case WavSampleFormat::Pcm24:
  case WavSampleFormat::Pcm32: {
    const int bits = BitsOf(format);
    const auto raw = static_cast<std::uint64_t>(ToScaledInteger(value, bits));
    for (int shift = 0; shift < bits; shift += 8) {
      out.push_back(static_cast<std::uint8_t>((raw >> shift) & 0xffu));
    }
    break;
  }
  case WavSampleFormat::Float32: {
    const float sample = static_cast<float>(value);
    std::uint32_t raw = 0;
    static_assert(sizeof(raw) == sizeof(sample));
    std::memcpy(&raw, &sample, sizeof(raw));
    PutU32(out, raw);
    break;
  }
  case WavSampleFormat::Float64: {
    const double sample = static_cast<double>(value);
    std::uint64_t raw = 0;
    static_assert(sizeof(raw) == sizeof(sample));
    std::memcpy(&raw, &sample, sizeof(raw));
    PutU64(out, raw);
    break;
  }
  }
}

inline std::vector<std::uint8_t> MakeFmtPayload(WavSampleFormat format, std::uint32_t sample_rate,
                                                std::uint16_t channels, const WavOptions& options) {
  const std::uint16_t bits = BitsOf(format);
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * (bits / 8u));
  const std::uint16_t base_tag = IsFloat(format) ? 3u : 1u;
  std::vector<std::uint8_t> fmt;
  PutU16(fmt, options.extensible ? std::uint16_t{0xfffe} : base_tag);
  PutU16(fmt, channels);
  PutU32(fmt, sample_rate);
  PutU32(fmt, sample_rate * block_align);
  PutU16(fmt, block_align);
  PutU16(fmt, bits);
  if (options.extensible) {
    PutU16(fmt, 22u); // cbSize
    PutU16(fmt, options.valid_bits != 0 ? options.valid_bits : bits);
    PutU32(fmt, options.channel_mask.value_or(DefaultChannelMask(channels)));
    // KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT: {tag-0000-0010-8000-00aa00389b71}.
    PutU16(fmt, base_tag);
    const std::uint8_t tail[14] = {0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
    fmt.insert(fmt.end(), tail, tail + sizeof(tail));
  }
  return fmt;
}

} // namespace wav_write_detail

// The file's bytes; WriteWav stores them. Exposed so a test can damage a file further.
template <class SampleAt>
std::vector<std::uint8_t> MakeWavBytes(WavSampleFormat format, std::uint32_t sample_rate,
                                       std::uint16_t channels, std::uint64_t frames,
                                       SampleAt&& sample_at, const WavOptions& options = {}) {
  std::vector<std::uint8_t> data;
  data.reserve(static_cast<std::size_t>(frames) * channels *
               (wav_write_detail::BitsOf(format) / 8u));
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < channels; ++channel) {
      wav_write_detail::PutSample(data, format, sample_at(frame, channel));
    }
  }
  const std::uint64_t data_bytes = data.size();
  if (!options.rf64 && data_bytes > 0xffffffffull - 4096u) {
    throw std::length_error("WAV data too large for a RIFF file; use rf64");
  }
  const bool oversized = options.size_fields == WavSizeFields::Oversized;
  const std::uint64_t claimed_extra = oversized ? options.oversize_bytes : 0u;

  std::vector<std::uint8_t> body; // everything after the "WAVE" form type
  if (options.rf64) {
    // ds64 sizes are patched once the body length is known.
    wav_write_detail::PutId(body, "ds64");
    wav_write_detail::PutU32(body, 28u);
    body.insert(body.end(), 28u, 0);
  }
  wav_write_detail::PutChunk(
      body, "fmt ", wav_write_detail::MakeFmtPayload(format, sample_rate, channels, options));
  for (const WavChunk& chunk : options.chunks_before_data) {
    wav_write_detail::PutChunk(body, chunk.id, chunk.payload);
  }
  std::uint32_t data_field = static_cast<std::uint32_t>(data_bytes + claimed_extra);
  if (options.rf64 || options.size_fields == WavSizeFields::Max) {
    data_field = 0xffffffffu;
  } else if (options.size_fields == WavSizeFields::Zero) {
    data_field = 0;
  }
  wav_write_detail::PutId(body, "data");
  wav_write_detail::PutU32(body, data_field);
  body.insert(body.end(), data.begin(), data.end());
  if ((data_bytes & 1u) != 0u) {
    body.push_back(0);
  }
  for (const WavChunk& chunk : options.chunks_after_data) {
    wav_write_detail::PutChunk(body, chunk.id, chunk.payload);
  }

  const std::uint64_t riff_bytes = 4u + body.size();
  std::uint32_t riff_field = static_cast<std::uint32_t>(riff_bytes + claimed_extra);
  if (options.rf64 || options.size_fields == WavSizeFields::Max) {
    riff_field = 0xffffffffu;
  } else if (options.size_fields == WavSizeFields::Zero) {
    riff_field = 0;
  }
  if (options.rf64) {
    std::vector<std::uint8_t> ds64;
    wav_write_detail::PutU64(ds64, riff_bytes + claimed_extra);
    wav_write_detail::PutU64(ds64, data_bytes + claimed_extra);
    wav_write_detail::PutU64(ds64, frames);
    wav_write_detail::PutU32(ds64, 0u); // table length
    std::copy(ds64.begin(), ds64.end(), body.begin() + 8);
  }

  std::vector<std::uint8_t> bytes;
  bytes.reserve(12u + body.size());
  wav_write_detail::PutId(bytes, options.rf64 ? "RF64" : "RIFF");
  wav_write_detail::PutU32(bytes, riff_field);
  wav_write_detail::PutId(bytes, "WAVE");
  bytes.insert(bytes.end(), body.begin(), body.end());
  return bytes;
}

template <class SampleAt>
std::string WriteWav(const std::filesystem::path& path, WavSampleFormat format,
                     std::uint32_t sample_rate, std::uint16_t channels, std::uint64_t frames,
                     SampleAt&& sample_at, const WavOptions& options = {}) {
  wav_write_detail::Flush(path, MakeWavBytes(format, sample_rate, channels, frames,
                                             std::forward<SampleAt>(sample_at), options));
  return Utf8Path(path);
}

// Unsigned 8-bit: integral sample_at is the stored byte (0..255, 128 is silence).
template <class SampleAt>
std::string WritePcm8Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                         std::uint16_t channels, std::uint64_t frames, SampleAt&& sample_at,
                         const WavOptions& options = {}) {
  return WriteWav(path, WavSampleFormat::Pcm8, sample_rate, channels, frames,
                  std::forward<SampleAt>(sample_at), options);
}

// 24-bit packed PCM: integral sample_at is a signed value in [-2^23, 2^23).
template <class SampleAt>
std::string WritePcm24Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                          std::uint16_t channels, std::uint64_t frames, SampleAt&& sample_at,
                          const WavOptions& options = {}) {
  return WriteWav(path, WavSampleFormat::Pcm24, sample_rate, channels, frames,
                  std::forward<SampleAt>(sample_at), options);
}

template <class SampleAt>
std::string WritePcm32Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                          std::uint16_t channels, std::uint64_t frames, SampleAt&& sample_at,
                          const WavOptions& options = {}) {
  return WriteWav(path, WavSampleFormat::Pcm32, sample_rate, channels, frames,
                  std::forward<SampleAt>(sample_at), options);
}

template <class SampleAt>
std::string WriteFloat64Wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                            std::uint16_t channels, std::uint64_t frames, SampleAt&& sample_at,
                            const WavOptions& options = {}) {
  return WriteWav(path, WavSampleFormat::Float64, sample_rate, channels, frames,
                  std::forward<SampleAt>(sample_at), options);
}

} // namespace orpheus::tests::support
