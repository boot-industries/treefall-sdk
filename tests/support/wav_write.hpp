// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <type_traits>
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
    throw std::runtime_error("Unable to open WAV for writing: " + path.string());
  }
  file.write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
  file.close();
  if (!file) {
    throw std::runtime_error("Unable to write WAV: " + path.string());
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
  return path.string();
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
  return path.string();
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

} // namespace orpheus::tests::support
