// SPDX-License-Identifier: MIT
#pragma once

#include "wav_write.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace orpheus::tests::support {

// ---------------------------------------------------------------------------------------------
// AIFF / AIFF-C writer.
//
// sample_at(frame, channel) returns an integer or a floating value:
//   integer sample formats  integral: signed value stored verbatim in `bits` bits (8-bit AIFF is
//                           signed, unlike 8-bit WAV); floating: clamped to [-1, 1] then
//                           truncated after scaling by 2^(bits-1) - 1.
//   Fl32 / Fl64             converted to float / double and stored verbatim.
// ---------------------------------------------------------------------------------------------

enum class AiffFormat {
  Aiff,     // FORM/AIFF, big-endian integer PCM, no compression fields
  AifcNone, // FORM/AIFC, 'NONE' (big-endian integer PCM)
  AifcTwos, // FORM/AIFC, 'twos' (big-endian integer PCM)
  AifcSowt, // FORM/AIFC, 'sowt' (little-endian integer PCM)
  AifcFl32, // FORM/AIFC, 'fl32' (big-endian float32)
  AifcFl64, // FORM/AIFC, 'fl64' (big-endian float64)
};

struct AiffChunk {
  std::string id; // four characters
  std::vector<std::uint8_t> payload;
};

struct AiffOptions {
  std::uint16_t bits = 16; // 8, 16, 24 or 32 for the integer formats; ignored for Fl32 / Fl64
  // SSND header fields. Each byte of ssnd_offset is filler written between the SSND header and the
  // first sample, so a reader must honour it to find the audio.
  std::uint32_t ssnd_offset = 0;
  std::uint32_t ssnd_block_size = 0;
  std::vector<AiffChunk> chunks_before_ssnd; // after FVER / COMM
  std::vector<AiffChunk> chunks_after_ssnd;
};

// Chunk payload of `size` bytes, each `fill`. An odd size gets a pad byte when written.
inline AiffChunk MakeAiffChunk(const std::string& id, std::size_t size, std::uint8_t fill = 0x5a) {
  return AiffChunk{id, std::vector<std::uint8_t>(size, fill)};
}

// "ANNO" annotation; the text is not padded or terminated, so an odd length gives an odd chunk.
inline AiffChunk MakeAnnoChunk(const std::string& text) {
  return AiffChunk{"ANNO", std::vector<std::uint8_t>(text.begin(), text.end())};
}

// "COMT" with one comment.
inline AiffChunk MakeComtChunk(const std::string& text) {
  AiffChunk chunk{"COMT", {}};
  auto put16 = [&chunk](std::uint32_t v) {
    chunk.payload.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
    chunk.payload.push_back(static_cast<std::uint8_t>(v & 0xffu));
  };
  put16(1); // number of comments
  put16(0); // time stamp, high
  put16(0); // time stamp, low
  put16(0); // marker id
  put16(static_cast<std::uint32_t>(text.size()));
  chunk.payload.insert(chunk.payload.end(), text.begin(), text.end());
  return chunk;
}

namespace aiff_write_detail {

inline void PutBe16(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
  out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

inline void PutBe32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
  }
}

inline void PutBe64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
  }
}

// IEEE 754 80-bit extended, big-endian, for a positive integer (the COMM sample rate).
inline void PutExtended80(std::vector<std::uint8_t>& out, std::uint32_t value) {
  if (value == 0) {
    out.insert(out.end(), 10u, 0);
    return;
  }
  int msb = 31;
  while (((value >> msb) & 1u) == 0u) {
    --msb;
  }
  PutBe16(out, static_cast<std::uint32_t>(16383 + msb));         // sign 0, biased exponent
  PutBe64(out, static_cast<std::uint64_t>(value) << (63 - msb)); // explicit integer bit set
}

inline void PutId(std::vector<std::uint8_t>& out, const std::string& id) {
  if (id.size() != 4) {
    throw std::invalid_argument("AIFF chunk id must be four characters: " + id);
  }
  out.insert(out.end(), id.begin(), id.end());
}

inline void PutChunk(std::vector<std::uint8_t>& out, const std::string& id,
                     const std::vector<std::uint8_t>& payload) {
  PutId(out, id);
  PutBe32(out, static_cast<std::uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  if ((payload.size() & 1u) != 0u) {
    out.push_back(0);
  }
}

inline bool IsFloat(AiffFormat format) {
  return format == AiffFormat::AifcFl32 || format == AiffFormat::AifcFl64;
}

inline std::uint16_t SampleBits(AiffFormat format, std::uint16_t bits) {
  if (format == AiffFormat::AifcFl32) {
    return 32;
  }
  return format == AiffFormat::AifcFl64 ? std::uint16_t{64} : bits;
}

template <class Value>
void PutSample(std::vector<std::uint8_t>& out, AiffFormat format, std::uint16_t bits, Value value) {
  if (format == AiffFormat::AifcFl32) {
    const float sample = static_cast<float>(value);
    std::uint32_t raw = 0;
    static_assert(sizeof(raw) == sizeof(sample));
    std::memcpy(&raw, &sample, sizeof(raw));
    PutBe32(out, raw);
    return;
  }
  if (format == AiffFormat::AifcFl64) {
    const double sample = static_cast<double>(value);
    std::uint64_t raw = 0;
    static_assert(sizeof(raw) == sizeof(sample));
    std::memcpy(&raw, &sample, sizeof(raw));
    PutBe64(out, raw);
    return;
  }
  const auto raw = static_cast<std::uint64_t>(wav_write_detail::ToScaledInteger(value, bits));
  const int bytes = bits / 8;
  if (format == AiffFormat::AifcSowt) {
    for (int i = 0; i < bytes; ++i) {
      out.push_back(static_cast<std::uint8_t>((raw >> (8 * i)) & 0xffu));
    }
  } else {
    for (int i = bytes - 1; i >= 0; --i) {
      out.push_back(static_cast<std::uint8_t>((raw >> (8 * i)) & 0xffu));
    }
  }
}

struct CompressionName {
  const char* type;
  const char* name;
};

inline CompressionName CompressionOf(AiffFormat format) {
  switch (format) {
  case AiffFormat::AifcTwos:
    return {"twos", "two's complement"};
  case AiffFormat::AifcSowt:
    return {"sowt", "little-endian"};
  case AiffFormat::AifcFl32:
    return {"fl32", "32-bit floating point"};
  case AiffFormat::AifcFl64:
    return {"fl64", "64-bit floating point"};
  default:
    return {"NONE", "not compressed"};
  }
}

} // namespace aiff_write_detail

// The file's bytes; WriteAiff stores them.
template <class SampleAt>
std::vector<std::uint8_t> MakeAiffBytes(AiffFormat format, std::uint32_t sample_rate,
                                        std::uint16_t channels, std::uint64_t frames,
                                        SampleAt&& sample_at, const AiffOptions& options = {}) {
  const bool aifc = format != AiffFormat::Aiff;
  const std::uint16_t bits = aiff_write_detail::SampleBits(format, options.bits);
  if (!aiff_write_detail::IsFloat(format) && bits != 8 && bits != 16 && bits != 24 && bits != 32) {
    throw std::invalid_argument("AIFF sample size must be 8, 16, 24 or 32 bits");
  }

  std::vector<std::uint8_t> samples;
  samples.reserve(static_cast<std::size_t>(frames) * channels * (bits / 8u));
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < channels; ++channel) {
      aiff_write_detail::PutSample(samples, format, bits, sample_at(frame, channel));
    }
  }

  std::vector<std::uint8_t> body; // after the form type
  if (aifc) {
    std::vector<std::uint8_t> fver;
    aiff_write_detail::PutBe32(fver, 0xa2805140u); // AIFC version 1
    aiff_write_detail::PutChunk(body, "FVER", fver);
  }
  std::vector<std::uint8_t> comm;
  aiff_write_detail::PutBe16(comm, channels);
  aiff_write_detail::PutBe32(comm, static_cast<std::uint32_t>(frames));
  aiff_write_detail::PutBe16(comm, bits);
  aiff_write_detail::PutExtended80(comm, sample_rate);
  if (aifc) {
    const aiff_write_detail::CompressionName compression = aiff_write_detail::CompressionOf(format);
    comm.insert(comm.end(), compression.type, compression.type + 4);
    const std::size_t name_length = std::strlen(compression.name);
    comm.push_back(static_cast<std::uint8_t>(name_length));
    comm.insert(comm.end(), compression.name, compression.name + name_length);
    if (((1u + name_length) & 1u) != 0u) {
      comm.push_back(0); // pstring padded to an even total length
    }
  }
  aiff_write_detail::PutChunk(body, "COMM", comm);
  for (const AiffChunk& chunk : options.chunks_before_ssnd) {
    aiff_write_detail::PutChunk(body, chunk.id, chunk.payload);
  }
  std::vector<std::uint8_t> ssnd;
  aiff_write_detail::PutBe32(ssnd, options.ssnd_offset);
  aiff_write_detail::PutBe32(ssnd, options.ssnd_block_size);
  ssnd.insert(ssnd.end(), options.ssnd_offset, 0xa5);
  ssnd.insert(ssnd.end(), samples.begin(), samples.end());
  aiff_write_detail::PutChunk(body, "SSND", ssnd);
  for (const AiffChunk& chunk : options.chunks_after_ssnd) {
    aiff_write_detail::PutChunk(body, chunk.id, chunk.payload);
  }

  std::vector<std::uint8_t> bytes;
  bytes.reserve(12u + body.size());
  aiff_write_detail::PutId(bytes, "FORM");
  aiff_write_detail::PutBe32(bytes, static_cast<std::uint32_t>(4u + body.size()));
  aiff_write_detail::PutId(bytes, aifc ? "AIFC" : "AIFF");
  bytes.insert(bytes.end(), body.begin(), body.end());
  return bytes;
}

template <class SampleAt>
std::string WriteAiff(const std::filesystem::path& path, AiffFormat format,
                      std::uint32_t sample_rate, std::uint16_t channels, std::uint64_t frames,
                      SampleAt&& sample_at, const AiffOptions& options = {}) {
  wav_write_detail::Flush(path, MakeAiffBytes(format, sample_rate, channels, frames,
                                              std::forward<SampleAt>(sample_at), options));
  return Utf8Path(path);
}

} // namespace orpheus::tests::support
