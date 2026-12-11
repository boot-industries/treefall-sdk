// SPDX-License-Identifier: MIT
//
// Tests of the shared test-support helpers: the WAV and AIFF writers, the deterministic signal
// generators, the analysis helpers and the fixture loader's parsers. Other suites rely on these
// to build their inputs, so a defect here would hide or fake failures elsewhere.

#include "../support/aiff_write.hpp"
#include "../support/audio_compare.hpp"
#include "../support/audio_fixtures.hpp"
#include "../support/synth.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_parse.hpp"
#include "../support/wav_write.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace orpheus::tests::support;

std::uint32_t Le32(const std::vector<std::uint8_t>& b, std::size_t at) {
  return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
         (static_cast<std::uint32_t>(b[at + 2]) << 16) |
         (static_cast<std::uint32_t>(b[at + 3]) << 24);
}

std::uint16_t Le16(const std::vector<std::uint8_t>& b, std::size_t at) {
  return static_cast<std::uint16_t>(b[at] | (b[at + 1] << 8));
}

std::uint64_t Le64(const std::vector<std::uint8_t>& b, std::size_t at) {
  return static_cast<std::uint64_t>(Le32(b, at)) |
         (static_cast<std::uint64_t>(Le32(b, at + 4)) << 32);
}

std::uint32_t Be32(const std::vector<std::uint8_t>& b, std::size_t at) {
  return (static_cast<std::uint32_t>(b[at]) << 24) | (static_cast<std::uint32_t>(b[at + 1]) << 16) |
         (static_cast<std::uint32_t>(b[at + 2]) << 8) | static_cast<std::uint32_t>(b[at + 3]);
}

std::uint16_t Be16(const std::vector<std::uint8_t>& b, std::size_t at) {
  return static_cast<std::uint16_t>((b[at] << 8) | b[at + 1]);
}

std::string Tag(const std::vector<std::uint8_t>& b, std::size_t at) {
  return std::string(reinterpret_cast<const char*>(b.data() + at), 4);
}

// Little-endian signed integer of `bytes` bytes.
std::int64_t LeSigned(const std::vector<std::uint8_t>& b, std::size_t at, int bytes) {
  std::uint64_t raw = 0;
  for (int i = 0; i < bytes; ++i) {
    raw |= static_cast<std::uint64_t>(b[at + static_cast<std::size_t>(i)]) << (8 * i);
  }
  const std::uint64_t sign = std::uint64_t{1} << (8 * bytes - 1);
  return static_cast<std::int64_t>((raw ^ sign) - sign);
}

// ---------------------------------------------------------------------------------------------
// WAV writers
// ---------------------------------------------------------------------------------------------

struct WavChunks {
  std::map<std::string, std::pair<std::size_t, std::uint32_t>> found; // id -> payload offset, size
  std::vector<std::string> order;
};

// Walks RIFF chunks from offset 12, honouring pad bytes; stops at the first chunk that does not
// fit. Does not trust a streaming or oversized data size.
WavChunks WalkRiff(const std::vector<std::uint8_t>& bytes, std::size_t start = 12) {
  WavChunks chunks;
  std::size_t at = start;
  while (at + 8 <= bytes.size()) {
    const std::string id = Tag(bytes, at);
    const std::uint32_t size = Le32(bytes, at + 4);
    chunks.found[id] = {at + 8, size};
    chunks.order.push_back(id);
    if (at + 8 + size > bytes.size()) {
      break;
    }
    at += 8 + size + (size & 1u);
  }
  return chunks;
}

TEST(WavWriterTest, EightBitIsUnsignedAndStoredVerbatim) {
  UniqueTempDir dir("wav-pcm8");
  const std::uint8_t values[] = {0, 1, 127, 128, 129, 254, 255};
  const auto path = dir / "a.wav";
  WritePcm8Wav(path, 8000, 1, 7, [&](std::uint64_t f, std::uint16_t) { return values[f]; });
  const ParsedWav wav = ReadWav(path);
  EXPECT_EQ(wav.bits_per_sample, 8);
  EXPECT_EQ(wav.audio_format, 1);
  ASSERT_EQ(wav.data.size(), 7u);
  for (std::size_t i = 0; i < 7; ++i) {
    EXPECT_EQ(wav.data[i], values[i]);
  }
}

TEST(WavWriterTest, FloatSamplesScaleAroundUnsignedEightBitSilence) {
  const std::vector<float> in = {0.0f, 1.0f, -1.0f, 2.0f};
  const auto bytes = MakeWavBytes(WavSampleFormat::Pcm8, 8000, 1, 4,
                                  [&](std::uint64_t f, std::uint16_t) { return in[f]; });
  const auto chunks = WalkRiff(bytes);
  const std::size_t data = chunks.found.at("data").first;
  EXPECT_EQ(bytes[data + 0], 128);
  EXPECT_EQ(bytes[data + 1], 255);
  EXPECT_EQ(bytes[data + 2], 1);
  EXPECT_EQ(bytes[data + 3], 255); // clamped
}

TEST(WavWriterTest, TwentyFourBitStoresSignedExtremesVerbatim) {
  const std::int32_t values[] = {-8388608, 8388607, -1, 0, 1, 305419};
  const auto bytes =
      MakeWavBytes(WavSampleFormat::Pcm24, 48000, 2, 3,
                   [&](std::uint64_t f, std::uint16_t c) { return values[f * 2 + c]; });
  const auto chunks = WalkRiff(bytes);
  const auto data = chunks.found.at("data");
  ASSERT_EQ(data.second, 18u);
  EXPECT_EQ(Le16(bytes, chunks.found.at("fmt ").first + 14), 24);
  for (std::size_t i = 0; i < 6; ++i) {
    EXPECT_EQ(LeSigned(bytes, data.first + i * 3, 3), values[i]) << i;
  }
}

TEST(WavWriterTest, FloatSamplesFillTwentyFourBitFullScale) {
  const auto bytes =
      MakeWavBytes(WavSampleFormat::Pcm24, 48000, 1, 2,
                   [](std::uint64_t f, std::uint16_t) { return f == 0 ? 1.0f : -1.0f; });
  const std::size_t data = WalkRiff(bytes).found.at("data").first;
  EXPECT_EQ(LeSigned(bytes, data, 3), 8388607);
  EXPECT_EQ(LeSigned(bytes, data + 3, 3), -8388607);
}

TEST(WavWriterTest, ThirtyTwoBitAndFloat64RoundTripValues) {
  const auto ints =
      MakeWavBytes(WavSampleFormat::Pcm32, 44100, 1, 3, [](std::uint64_t f, std::uint16_t) {
        const std::int32_t v[] = {INT32_MIN, INT32_MAX, -123456789};
        return v[f];
      });
  const auto int_chunks = WalkRiff(ints);
  const std::size_t d = int_chunks.found.at("data").first;
  EXPECT_EQ(static_cast<std::int32_t>(Le32(ints, d)), INT32_MIN);
  EXPECT_EQ(static_cast<std::int32_t>(Le32(ints, d + 4)), INT32_MAX);
  EXPECT_EQ(static_cast<std::int32_t>(Le32(ints, d + 8)), -123456789);

  const double sample = 0.1234567890123456789; // not representable in float32
  const auto doubles = MakeWavBytes(WavSampleFormat::Float64, 44100, 1, 1,
                                    [&](std::uint64_t, std::uint16_t) { return sample; });
  const auto double_chunks = WalkRiff(doubles);
  const std::size_t fmt = double_chunks.found.at("fmt ").first;
  EXPECT_EQ(Le16(doubles, fmt), 3);
  EXPECT_EQ(Le16(doubles, fmt + 14), 64);
  EXPECT_EQ(Le16(doubles, fmt + 12), 8); // block align
  const std::uint64_t raw = Le64(doubles, double_chunks.found.at("data").first);
  double back = 0.0;
  std::memcpy(&back, &raw, sizeof(back));
  EXPECT_EQ(back, sample);
}

TEST(WavWriterTest, GeneralWriterMatchesTheCanonicalSixteenBitAndFloatWriters) {
  UniqueTempDir dir("wav-canonical");
  auto sample = [](std::uint64_t f, std::uint16_t c) {
    return static_cast<std::int16_t>(static_cast<int>(f) * 37 - static_cast<int>(c) * 1000);
  };
  WritePcm16Wav(dir / "old16.wav", 44100, 2, 100, sample);
  WriteWav(dir / "new16.wav", WavSampleFormat::Pcm16, 44100, 2, 100, sample);
  EXPECT_EQ(ReadFileBytes(dir / "old16.wav"), ReadFileBytes(dir / "new16.wav"));

  auto real = [](std::uint64_t f, std::uint16_t c) {
    return 0.25f * static_cast<float>(f) - static_cast<float>(c);
  };
  WriteFloat32Wav(dir / "oldf.wav", 48000, 2, 50, real);
  WriteWav(dir / "newf.wav", WavSampleFormat::Float32, 48000, 2, 50, real);
  EXPECT_EQ(ReadFileBytes(dir / "oldf.wav"), ReadFileBytes(dir / "newf.wav"));
}

TEST(WavWriterTest, ExtensibleHeaderCarriesMaskValidBitsAndSubformat) {
  WavOptions options;
  options.extensible = true;
  const auto pcm = MakeWavBytes(
      WavSampleFormat::Pcm24, 96000, 6, 4,
      [](std::uint64_t, std::uint16_t) { return std::int32_t{1}; }, options);
  const auto chunks = WalkRiff(pcm);
  const std::size_t fmt = chunks.found.at("fmt ").first;
  EXPECT_EQ(chunks.found.at("fmt ").second, 40u);
  EXPECT_EQ(Le16(pcm, fmt), 0xfffe);
  EXPECT_EQ(Le16(pcm, fmt + 2), 6);
  EXPECT_EQ(Le16(pcm, fmt + 14), 24);
  EXPECT_EQ(Le16(pcm, fmt + 16), 22);    // cbSize
  EXPECT_EQ(Le16(pcm, fmt + 18), 24);    // valid bits default to the container width
  EXPECT_EQ(Le32(pcm, fmt + 20), 0x3fu); // 5.1
  EXPECT_EQ(Le16(pcm, fmt + 24), 1);     // subformat PCM
  const std::uint8_t guid_tail[14] = {0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
  EXPECT_EQ(std::memcmp(pcm.data() + fmt + 26, guid_tail, 14), 0);

  options.channel_mask = 0x7u;
  options.valid_bits = 20;
  const auto flt = MakeWavBytes(
      WavSampleFormat::Float32, 48000, 3, 1, [](std::uint64_t, std::uint16_t) { return 0.5f; },
      options);
  const std::size_t fmt2 = WalkRiff(flt).found.at("fmt ").first;
  EXPECT_EQ(Le16(flt, fmt2 + 24), 3); // subformat IEEE float
  EXPECT_EQ(Le32(flt, fmt2 + 20), 0x7u);
  EXPECT_EQ(Le16(flt, fmt2 + 18), 20);
}

TEST(WavWriterTest, ExtensibleFileStillParsesAsAWavWithItsAudio) {
  UniqueTempDir dir("wav-ext");
  WavOptions options;
  options.extensible = true;
  const auto path = dir / "ext.wav";
  WritePcm24Wav(
      path, 48000, 2, 10,
      [](std::uint64_t f, std::uint16_t) { return static_cast<std::int32_t>(f); }, options);
  const ParsedWav wav = ReadWav(path);
  EXPECT_EQ(wav.audio_format, 0xfffe);
  EXPECT_EQ(wav.channels, 2);
  EXPECT_EQ(wav.sample_rate, 48000u);
  EXPECT_EQ(wav.data.size(), 10u * 2u * 3u);
}

TEST(WavWriterTest, Rf64CarriesTrueSizesInDs64) {
  WavOptions options;
  options.rf64 = true;
  const auto bytes = MakeWavBytes(
      WavSampleFormat::Pcm16, 44100, 2, 25,
      [](std::uint64_t, std::uint16_t) { return std::int16_t{7}; }, options);
  ASSERT_GE(bytes.size(), 12u + 8u + 28u);
  EXPECT_EQ(Tag(bytes, 0), "RF64");
  EXPECT_EQ(Le32(bytes, 4), 0xffffffffu);
  EXPECT_EQ(Tag(bytes, 8), "WAVE");
  EXPECT_EQ(Tag(bytes, 12), "ds64");
  EXPECT_EQ(Le32(bytes, 16), 28u);
  EXPECT_EQ(Le64(bytes, 20), bytes.size() - 8u); // RIFF size
  EXPECT_EQ(Le64(bytes, 28), 25u * 2u * 2u);     // data size
  EXPECT_EQ(Le64(bytes, 36), 25u);               // sample count
  EXPECT_EQ(Le32(bytes, 44), 0u);                // table length
  const auto chunks = WalkRiff(bytes, 12 + 8 + 28);
  EXPECT_EQ(chunks.order, (std::vector<std::string>{"fmt ", "data"}));
  EXPECT_EQ(chunks.found.at("data").second, 0xffffffffu);
}

TEST(WavWriterTest, SizeFieldModesDescribeStreamingAndTruncatedFiles) {
  auto make = [](WavSizeFields mode) {
    WavOptions options;
    options.size_fields = mode;
    options.oversize_bytes = 1000;
    return MakeWavBytes(
        WavSampleFormat::Pcm16, 8000, 1, 10,
        [](std::uint64_t, std::uint16_t) { return std::int16_t{1}; }, options);
  };
  const auto exact = make(WavSizeFields::Exact);
  EXPECT_EQ(Le32(exact, 4), exact.size() - 8u);
  EXPECT_EQ(Le32(exact, 40), 20u);

  const auto zero = make(WavSizeFields::Zero);
  EXPECT_EQ(Le32(zero, 4), 0u);
  EXPECT_EQ(Le32(zero, 40), 0u);
  EXPECT_EQ(zero.size(), exact.size());

  const auto max = make(WavSizeFields::Max);
  EXPECT_EQ(Le32(max, 4), 0xffffffffu);
  EXPECT_EQ(Le32(max, 40), 0xffffffffu);

  const auto oversized = make(WavSizeFields::Oversized);
  EXPECT_EQ(oversized.size(), exact.size()); // the bytes are real, the claim is not
  EXPECT_EQ(Le32(oversized, 40), 20u + 1000u);
  EXPECT_EQ(Le32(oversized, 4), exact.size() - 8u + 1000u);
}

TEST(WavWriterTest, ExtraChunksSitOnEitherSideOfDataWithPadding) {
  UniqueTempDir dir("wav-chunks");
  WavOptions options;
  options.chunks_before_data = {MakeListInfoChunk(), MakeBextChunk(), MakeOddSizedChunk()};
  options.chunks_after_data = {MakeCueChunk(), MakeOddSizedChunk()};
  const auto path = dir / "chunks.wav";
  // Odd data size (3 mono 8-bit frames) so the data chunk itself needs a pad byte.
  WritePcm8Wav(
      path, 8000, 1, 3,
      [](std::uint64_t f, std::uint16_t) { return static_cast<std::uint8_t>(100 + f); }, options);
  const auto bytes = ReadFileBytes(path);
  const auto chunks = WalkRiff(bytes);
  EXPECT_EQ(chunks.order,
            (std::vector<std::string>{"fmt ", "LIST", "bext", "odd ", "data", "cue ", "odd "}));
  EXPECT_EQ(Le32(bytes, 4), bytes.size() - 8u);
  EXPECT_EQ(chunks.found.at("odd ").second, 7u);
  EXPECT_EQ(bytes.size() % 2u, 0u); // every odd chunk got its pad byte

  const ParsedWav wav = ReadWav(path); // the existing parser skips pads on both sides
  EXPECT_EQ(wav.bits_per_sample, 8);
  EXPECT_EQ(wav.data, (std::vector<std::uint8_t>{100, 101, 102}));
}

// ---------------------------------------------------------------------------------------------
// AIFF writer
// ---------------------------------------------------------------------------------------------

struct AiffView {
  std::string form;
  std::vector<std::string> order;
  std::map<std::string, std::pair<std::size_t, std::uint32_t>> found; // payload offset, size
};

AiffView ParseAiff(const std::vector<std::uint8_t>& b) {
  AiffView view;
  EXPECT_EQ(Tag(b, 0), "FORM");
  EXPECT_EQ(Be32(b, 4), b.size() - 8u);
  view.form = Tag(b, 8);
  std::size_t at = 12;
  while (at + 8 <= b.size()) {
    const std::string id = Tag(b, at);
    const std::uint32_t size = Be32(b, at + 4);
    view.order.push_back(id);
    view.found[id] = {at + 8, size};
    at += 8u + size + (size & 1u);
  }
  EXPECT_EQ(at, b.size()) << "chunks must tile the form exactly, pads included";
  return view;
}

double Extended80(const std::vector<std::uint8_t>& b, std::size_t at) {
  const int exponent = (Be16(b, at) & 0x7fff) - 16383;
  std::uint64_t mantissa = 0;
  for (int i = 0; i < 8; ++i) {
    mantissa = (mantissa << 8) | b[at + 2 + static_cast<std::size_t>(i)];
  }
  return std::ldexp(static_cast<double>(mantissa), exponent - 63);
}

TEST(AiffWriterTest, CommCarriesExtendedSampleRateForEveryStandardRate) {
  for (const std::uint32_t rate : {8000u, 11025u, 22050u, 44100u, 48000u, 96000u, 192000u}) {
    const auto bytes = MakeAiffBytes(AiffFormat::Aiff, rate, 2, 3,
                                     [](std::uint64_t, std::uint16_t) { return std::int16_t{1}; });
    const AiffView view = ParseAiff(bytes);
    EXPECT_EQ(view.form, "AIFF");
    const std::size_t comm = view.found.at("COMM").first;
    EXPECT_EQ(view.found.at("COMM").second, 18u);
    EXPECT_EQ(Extended80(bytes, comm + 8), static_cast<double>(rate));
  }
  // The well-known byte pattern for 44100: 400E AC44 0000 0000 0000.
  const auto bytes = MakeAiffBytes(AiffFormat::Aiff, 44100, 1, 1,
                                   [](std::uint64_t, std::uint16_t) { return std::int16_t{0}; });
  const std::size_t rate_at = ParseAiff(bytes).found.at("COMM").first + 8;
  const std::uint8_t expected[10] = {0x40, 0x0e, 0xac, 0x44, 0, 0, 0, 0, 0, 0};
  EXPECT_EQ(std::memcmp(bytes.data() + rate_at, expected, 10), 0);
}

TEST(AiffWriterTest, BigEndianIntegerPcmAtEveryWidthStoresValuesVerbatim) {
  struct Case {
    std::uint16_t bits;
    std::int32_t values[3];
  };
  const Case cases[] = {{8, {-128, 127, -1}},
                        {16, {-32768, 32767, -2}},
                        {24, {-8388608, 8388607, 0x123456}},
                        {32, {INT32_MIN, INT32_MAX, -2}}};
  for (const Case& c : cases) {
    AiffOptions options;
    options.bits = c.bits;
    const auto bytes = MakeAiffBytes(
        AiffFormat::Aiff, 44100, 1, 3, [&](std::uint64_t f, std::uint16_t) { return c.values[f]; },
        options);
    const AiffView view = ParseAiff(bytes);
    const std::size_t comm = view.found.at("COMM").first;
    EXPECT_EQ(Be16(bytes, comm), 1);
    EXPECT_EQ(Be32(bytes, comm + 2), 3u);
    EXPECT_EQ(Be16(bytes, comm + 6), c.bits);
    const std::size_t data = view.found.at("SSND").first + 8;
    const std::size_t width = c.bits / 8u;
    for (std::size_t i = 0; i < 3; ++i) {
      std::uint64_t raw = 0;
      for (std::size_t k = 0; k < width; ++k) {
        raw = (raw << 8) | bytes[data + i * width + k];
      }
      const std::uint64_t sign = std::uint64_t{1} << (c.bits - 1);
      EXPECT_EQ(static_cast<std::int64_t>((raw ^ sign) - sign), c.values[i]) << "bits " << c.bits;
    }
  }
}

TEST(AiffWriterTest, AifcVariantsNameTheirCompressionAndOrderBytesAccordingly) {
  struct Case {
    AiffFormat format;
    const char* type;
    std::uint16_t bits;
    std::uint32_t comm_size;
  };
  // COMM = 22 bytes + pstring padded to an even total length.
  const Case cases[] = {{AiffFormat::AifcNone, "NONE", 16, 22u + 16u},
                        {AiffFormat::AifcTwos, "twos", 16, 22u + 18u},
                        {AiffFormat::AifcSowt, "sowt", 16, 22u + 14u},
                        {AiffFormat::AifcFl32, "fl32", 32, 22u + 22u},
                        {AiffFormat::AifcFl64, "fl64", 64, 22u + 22u}};
  for (const Case& c : cases) {
    const auto bytes = MakeAiffBytes(
        c.format, 48000, 1, 1, [](std::uint64_t, std::uint16_t) { return std::int16_t{0x0102}; });
    const AiffView view = ParseAiff(bytes);
    EXPECT_EQ(view.form, "AIFC");
    EXPECT_EQ(view.order.front(), "FVER");
    EXPECT_EQ(Be32(bytes, view.found.at("FVER").first), 0xa2805140u);
    const std::size_t comm = view.found.at("COMM").first;
    EXPECT_EQ(view.found.at("COMM").second, c.comm_size) << c.type;
    EXPECT_EQ(Tag(bytes, comm + 18), c.type);
    EXPECT_EQ(Be16(bytes, comm + 6), c.bits);
  }
  // sowt is little-endian; NONE / twos are big-endian.
  const auto sowt =
      MakeAiffBytes(AiffFormat::AifcSowt, 48000, 1, 1,
                    [](std::uint64_t, std::uint16_t) { return std::int16_t{0x0102}; });
  const std::size_t sowt_data = ParseAiff(sowt).found.at("SSND").first + 8;
  EXPECT_EQ(sowt[sowt_data], 0x02);
  EXPECT_EQ(sowt[sowt_data + 1], 0x01);
  const auto twos =
      MakeAiffBytes(AiffFormat::AifcTwos, 48000, 1, 1,
                    [](std::uint64_t, std::uint16_t) { return std::int16_t{0x0102}; });
  const std::size_t twos_data = ParseAiff(twos).found.at("SSND").first + 8;
  EXPECT_EQ(twos[twos_data], 0x01);
  EXPECT_EQ(twos[twos_data + 1], 0x02);
}

TEST(AiffWriterTest, FloatAifcStoresValuesVerbatimBigEndian) {
  const float f32 = -0.3141592653f;
  const auto b32 = MakeAiffBytes(AiffFormat::AifcFl32, 44100, 1, 1,
                                 [&](std::uint64_t, std::uint16_t) { return f32; });
  const std::size_t d32 = ParseAiff(b32).found.at("SSND").first + 8;
  std::uint32_t raw32 = Be32(b32, d32);
  float back32 = 0.0f;
  std::memcpy(&back32, &raw32, sizeof(back32));
  EXPECT_EQ(back32, f32);

  const double f64 = 0.1234567890123456789;
  const auto b64 = MakeAiffBytes(AiffFormat::AifcFl64, 44100, 1, 1,
                                 [&](std::uint64_t, std::uint16_t) { return f64; });
  const std::size_t d64 = ParseAiff(b64).found.at("SSND").first + 8;
  const std::uint64_t raw64 =
      (static_cast<std::uint64_t>(Be32(b64, d64)) << 32) | Be32(b64, d64 + 4);
  double back64 = 0.0;
  std::memcpy(&back64, &raw64, sizeof(back64));
  EXPECT_EQ(back64, f64);
}

TEST(AiffWriterTest, SsndOffsetAndOddChunksKeepTheFormTiledAndTheAudioFindable) {
  AiffOptions options;
  options.bits = 8;
  options.ssnd_offset = 6;
  options.ssnd_block_size = 4;
  options.chunks_before_ssnd = {MakeAnnoChunk("odd"), MakeComtChunk("c")};
  options.chunks_after_ssnd = {MakeAnnoChunk("tail")};
  // Three mono 8-bit frames: SSND payload 8 + 6 + 3 = 17 bytes, odd, so it needs a pad byte.
  const auto bytes = MakeAiffBytes(
      AiffFormat::Aiff, 8000, 1, 3,
      [](std::uint64_t f, std::uint16_t) { return static_cast<std::int8_t>(f + 10); }, options);
  const AiffView view = ParseAiff(bytes); // also checks the chunks tile the form exactly
  EXPECT_EQ(view.order, (std::vector<std::string>{"COMM", "ANNO", "COMT", "SSND", "ANNO"}));
  const auto ssnd = view.found.at("SSND");
  EXPECT_EQ(ssnd.second, 17u);
  EXPECT_EQ(Be32(bytes, ssnd.first), 6u);
  EXPECT_EQ(Be32(bytes, ssnd.first + 4), 4u);
  const std::size_t audio = ssnd.first + 8 + 6;
  EXPECT_EQ(bytes[audio], 10);
  EXPECT_EQ(bytes[audio + 1], 11);
  EXPECT_EQ(bytes[audio + 2], 12);
  EXPECT_EQ(view.found.at("ANNO").second, 4u); // the later "tail" chunk is the one recorded
  EXPECT_EQ(view.found.at("COMT").second % 2u, 1u);
}

// ---------------------------------------------------------------------------------------------
// Signal generators
// ---------------------------------------------------------------------------------------------

TEST(IntegerPatternTest, HitsBothBoundariesAtEveryBitDepthAndStaysInRange) {
  for (const int bits : {8, 16, 24, 32}) {
    const std::int64_t max = (std::int64_t{1} << (bits - 1)) - 1;
    const std::int64_t min = -max - 1;
    for (const std::uint16_t channels : std::vector<std::uint16_t>{1, 2, 6, 8}) {
      std::int64_t lowest = 0;
      std::int64_t highest = 0;
      for (std::uint16_t channel = 0; channel < channels; ++channel) {
        for (std::uint64_t frame = 0; frame < kIntegerPatternPeriod; ++frame) {
          const std::int64_t v = IntegerPatternSample(bits, frame, channel);
          ASSERT_GE(v, min);
          ASSERT_LE(v, max);
          lowest = std::min(lowest, v);
          highest = std::max(highest, v);
        }
        EXPECT_EQ(IntegerPatternSample(bits, 1u * kIntegerPatternSegment + 0, channel), min)
            << "triangle starts at the minimum";
      }
      EXPECT_EQ(lowest, min) << "bits " << bits;
      EXPECT_EQ(highest, max) << "bits " << bits;
    }
  }
}

TEST(IntegerPatternTest, IsAPureFunctionOfPositionAndSeedWithDistinctChannels) {
  const auto a = GenerateIntegerPattern(16, 2, 3000, 5);
  const auto b = GenerateIntegerPattern(16, 2, 3000, 5);
  EXPECT_EQ(a, b);
  EXPECT_NE(a, GenerateIntegerPattern(16, 2, 3000, 6));
  for (const std::uint64_t frame : {0ull, 17ull, 255ull, 256ull, 1999ull, 2999ull}) {
    for (std::uint16_t channel = 0; channel < 2; ++channel) {
      EXPECT_EQ(a[frame * 2 + channel], IntegerPatternSample(16, frame, channel, 5));
    }
  }
  std::size_t differing = 0;
  for (std::size_t i = 0; i < 3000; ++i) {
    differing += a[i * 2] != a[i * 2 + 1] ? 1u : 0u;
  }
  EXPECT_GT(differing, 2000u) << "a channel swap must change the data";
}

TEST(TonalSignalTest, MarkerIsPastTwoThousandFramesAwayFromTheEndsAndQuietBefore) {
  for (const std::uint64_t frames : {9000ull, 22050ull, 35000ull, 48000ull, 72000ull}) {
    const TonalSignalLayout layout = TonalLayout(frames);
    EXPECT_GT(layout.marker_frame, 2048u + 512u);
    EXPECT_LE(layout.marker_frame + layout.burst_length + 512u, frames);
    EXPECT_LT(layout.chirp_start + layout.chirp_length, layout.marker_frame);
    EXPECT_GT(layout.burst_length, 800u);
  }
  const std::uint32_t rate = 44100;
  const auto channel = GenerateTonalChannel(rate, 0, 30000);
  const TonalSignalLayout layout = TonalLayout(30000);
  float quiet_peak = 0.0f;
  for (std::size_t i = 0; i < layout.marker_frame; ++i) {
    quiet_peak = std::max(quiet_peak, std::fabs(channel[i]));
  }
  EXPECT_LT(quiet_peak, 0.2f);
  float burst_peak = 0.0f;
  for (std::size_t i = layout.marker_frame; i < layout.marker_frame + layout.burst_length; ++i) {
    burst_peak = std::max(burst_peak, std::fabs(channel[i]));
  }
  EXPECT_GT(burst_peak, 0.45f);
}

TEST(TonalSignalTest, OnsetEstimateLandsWithinTheWindowOfTheMarkerOnEveryChannel) {
  const std::uint32_t rate = 48000;
  const std::uint64_t frames = 40000;
  const auto interleaved = GenerateTonalTestSignal(rate, 6, frames);
  const std::uint64_t marker = TonalLayout(frames).marker_frame;
  for (std::size_t channel = 0; channel < 6; ++channel) {
    const auto x = ExtractChannel(interleaved, 6, channel);
    ASSERT_EQ(x.size(), frames);
    const auto onset = EstimateOnset(x, 32, 0.5);
    ASSERT_TRUE(onset.has_value());
    EXPECT_GE(*onset, marker);
    EXPECT_LE(*onset, marker + 32u) << "channel " << channel;
  }
}

TEST(TonalSignalTest, ChannelsAreDistinguishableByCorrelation) {
  const auto interleaved = GenerateTonalTestSignal(44100, 2, 30000);
  const auto left = ExtractChannel(interleaved, 2, 0);
  const auto right = ExtractChannel(interleaved, 2, 1);
  const std::size_t centre = TonalLayout(30000).marker_frame + 500;
  EXPECT_GT(CrossCorrelationPeak(left, left, centre, 1000, 16).correlation, 0.999);
  EXPECT_LT(CrossCorrelationPeak(right, left, centre, 1000, 16).correlation, 0.5)
      << "a swapped channel must not look aligned";
}

TEST(NoiseBurstTest, IsDeterministicBoundedAndSeedDependent) {
  const auto a = GenerateNoiseBurst(4000, 42, 0.5f);
  EXPECT_EQ(a, GenerateNoiseBurst(4000, 42, 0.5f));
  EXPECT_NE(a, GenerateNoiseBurst(4000, 43, 0.5f));
  double sum = 0.0;
  for (const float v : a) {
    ASSERT_GE(v, -0.5f);
    ASSERT_LT(v, 0.5f);
    sum += static_cast<double>(v);
  }
  EXPECT_LT(std::fabs(sum / 4000.0), 0.02);
}

TEST(ChirpTest, IsWindowedToSilenceAtBothEnds) {
  const auto chirp = GenerateChirp(2000, 44100, 200.0, 4000.0, 0.3f);
  EXPECT_EQ(chirp[0], 0.0f);
  EXPECT_LT(std::fabs(chirp[1999]), 1e-4f);
  float peak = 0.0f;
  for (const float v : chirp) {
    peak = std::max(peak, std::fabs(v));
  }
  EXPECT_GT(peak, 0.2f);
  EXPECT_LE(peak, 0.3f);
}

// ---------------------------------------------------------------------------------------------
// Analysis helpers
// ---------------------------------------------------------------------------------------------

// decoded[n + lag] = source[n]
std::vector<float> Delayed(const std::vector<float>& source, std::int64_t lag) {
  std::vector<float> out(source.size(), 0.0f);
  for (std::size_t n = 0; n < source.size(); ++n) {
    const std::int64_t m = static_cast<std::int64_t>(n) + lag;
    if (m >= 0 && m < static_cast<std::int64_t>(out.size())) {
      out[static_cast<std::size_t>(m)] = source[n];
    }
  }
  return out;
}

TEST(CrossCorrelationTest, RecoversKnownLagsIncludingTheSearchLimits) {
  const auto source = GenerateTonalChannel(44100, 0, 30000);
  const std::size_t centre = TonalLayout(30000).marker_frame + 600;
  for (const std::int64_t lag : {0, 1, -1, 37, -1105, 2048, -2048}) {
    const CorrelationPeak peak =
        CrossCorrelationPeak(Delayed(source, lag), source, centre, 1024, 2048);
    EXPECT_EQ(peak.lag, lag);
    EXPECT_GT(peak.correlation, 0.999);
  }
}

TEST(CrossCorrelationTest, RecoversLagOfNoiseAndReportsLowCorrelationForUnrelatedSignals) {
  const auto noise = GenerateNoiseBurst(8000, 9, 0.5f);
  EXPECT_EQ(CrossCorrelationPeak(Delayed(noise, 700), noise, 4000, 1500, 2048).lag, 700);
  const auto other = GenerateNoiseBurst(8000, 10, 0.5f);
  EXPECT_LT(CrossCorrelationPeak(other, noise, 4000, 1500, 2048).correlation, 0.2);
}

TEST(CrossCorrelationTest, ScaledAndLightlyNoisyCopiesKeepTheirLag) {
  const auto source = GenerateTonalChannel(48000, 1, 40000);
  auto decoded = Delayed(source, -300);
  const auto noise = GenerateNoiseBurst(decoded.size(), 3, 0.01f);
  for (std::size_t i = 0; i < decoded.size(); ++i) {
    decoded[i] = 0.7f * decoded[i] + noise[i];
  }
  const std::size_t centre = TonalLayout(40000).marker_frame + 800;
  EXPECT_EQ(CrossCorrelationPeak(decoded, source, centre, 1500, 2048).lag, -300);
}

TEST(ErrorRatioTest, MatchesTheDefinitionForScaledCopies) {
  const auto source = GenerateTonalChannel(44100, 0, 20000);
  std::vector<float> half(source.size());
  std::vector<float> tenth_off(source.size());
  for (std::size_t i = 0; i < source.size(); ++i) {
    half[i] = 0.5f * source[i];
    tenth_off[i] = 0.9f * source[i];
  }
  const std::size_t start = TonalLayout(20000).marker_frame;
  // error = -0.5 * source, so signal / error = 4, 6.02 dB; error 0.1 * source -> 20 dB.
  EXPECT_NEAR(WindowedErrorRatioDb(half, source, start, 1000), 10.0 * std::log10(4.0), 1e-3);
  EXPECT_NEAR(WindowedErrorRatioDb(tenth_off, source, start, 1000), 20.0, 1e-3);
  EXPECT_TRUE(std::isinf(WindowedErrorRatioDb(source, source, start, 1000)));
  EXPECT_GT(WindowedErrorRatioDb(source, source, start, 1000), 0.0);
}

TEST(ErrorRatioTest, WindowIsClippedToTheShorterSpanAndSilenceHasNoRatio) {
  const std::vector<float> source(100, 0.5f);
  std::vector<float> decoded(100, 0.25f);
  EXPECT_NEAR(WindowedErrorRatioDb(decoded, source, 90, 1000), 10.0 * std::log10(4.0), 1e-9);
  EXPECT_EQ(WindowedErrorRatioDb(decoded, source, 100, 10), std::numeric_limits<double>::infinity())
      << "an empty window has no error";
  const std::vector<float> silence(100, 0.0f);
  EXPECT_EQ(WindowedErrorRatioDb(decoded, silence, 0, 100),
            -std::numeric_limits<double>::infinity());
}

TEST(OnsetTest, ShiftedSignalOnsetMovesByExactlyTheShift) {
  const auto source = GenerateTonalChannel(44100, 0, 30000);
  const auto base = EstimateOnset(source);
  ASSERT_TRUE(base.has_value());
  const std::uint64_t marker = TonalLayout(30000).marker_frame;
  EXPECT_GE(*base, marker);
  EXPECT_LE(*base, marker + 32u);
  for (const std::int64_t shift : {-500, -1, 1, 7, 300, 1105}) {
    const auto moved = EstimateOnset(Delayed(source, shift), 32, 0.5, EnvelopePeak(source, 32));
    ASSERT_TRUE(moved.has_value());
    EXPECT_EQ(static_cast<std::int64_t>(*moved), static_cast<std::int64_t>(*base) + shift);
  }
}

TEST(OnsetTest, NeverReachingTheThresholdOrEmptyInputHasNoOnset) {
  EXPECT_FALSE(EstimateOnset(std::vector<float>(1000, 0.0f)).has_value());
  EXPECT_FALSE(EstimateOnset(std::vector<float>{}).has_value());
  const std::vector<float> quiet(1000, 0.01f);
  EXPECT_FALSE(EstimateOnset(quiet, 32, 0.5, 1.0).has_value());
  EXPECT_TRUE(EstimateOnset(quiet, 32, 0.5, 0.0).has_value());
}

TEST(AudioCompareTest, ExtractChannelAndMaxDifference) {
  const std::vector<float> interleaved = {1, 10, 2, 20, 3, 30};
  EXPECT_EQ(ExtractChannel(interleaved, 2, 1), (std::vector<float>{10, 20, 30}));
  EXPECT_TRUE(ExtractChannel(interleaved, 2, 2).empty());
  EXPECT_EQ(MaxAbsDifference(std::vector<float>{1, 2, 3}, std::vector<float>{1, 2.5f, 2}), 1.0);
}

// ---------------------------------------------------------------------------------------------
// Fixture loader parsers
// ---------------------------------------------------------------------------------------------

std::string Decoded(const std::string& text) {
  const auto bytes = DecodeBase64(text);
  return std::string(bytes.begin(), bytes.end());
}

TEST(AudioFixturesTest, Base64DecodesEveryPaddingCaseAndIgnoresLineBreaks) {
  EXPECT_EQ(Decoded(""), "");
  EXPECT_EQ(Decoded("Zg=="), "f");
  EXPECT_EQ(Decoded("Zm8="), "fo");
  EXPECT_EQ(Decoded("Zm9v"), "foo");
  EXPECT_EQ(Decoded("Zm9vYg=="), "foob");
  EXPECT_EQ(Decoded("Zm9v\nYmFy\r\n"), "foobar");
  const std::vector<std::uint8_t> all_values = DecodeBase64("AAECA/3+/w==");
  EXPECT_EQ(all_values, (std::vector<std::uint8_t>{0, 1, 2, 3, 0xfd, 0xfe, 0xff}));
  EXPECT_EQ(DecodeBase64("+/+/"), (std::vector<std::uint8_t>{0xfb, 0xff, 0xbf}));
  EXPECT_THROW(DecodeBase64("Zm9v*"), std::runtime_error);
}

TEST(AudioFixturesTest, ManifestParserReadsEscapesNumbersBooleansAndNull) {
  const std::string text = R"({
  "schema": 1,
  "fixtures": [
    {"name": "a.flac", "format": "flac", "source_generator": "integer_pattern",
     "source_parameters": "bits=16;seed=1", "encoder_name": "flac", "encoder_version": "flac 1.5.0",
     "encoder_command": "flac -o \"out.flac\" in\\x.wav", "sha256": "ab", "sample_rate": 44100,
     "channels": 2, "frames": 5555, "marker_frame": -1, "has_itunsmpb": true, "bits_per_sample": null,
     "notes": "caf\u00e9"},
    {"name": "b.mp3", "format": "mp3", "source_generator": "tonal_test_signal",
     "source_parameters": "", "encoder_name": "lame", "encoder_version": "3.100",
     "encoder_command": "lame", "sha256": "cd", "sample_rate": 22050, "channels": 1,
     "frames": 22050, "marker_frame": 12127, "has_edit_list": false}
  ]
})";
  const auto entries = ParseAudioFixtureManifest(text);
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries[0].name, "a.flac");
  EXPECT_EQ(entries[0].encoder_command, "flac -o \"out.flac\" in\\x.wav");
  EXPECT_EQ(entries[0].sample_rate, 44100u);
  EXPECT_EQ(entries[0].channels, 2);
  EXPECT_EQ(entries[0].frames, 5555u);
  EXPECT_EQ(entries[0].marker_frame, -1);
  EXPECT_EQ(entries[0].bits_per_sample, 0);
  EXPECT_TRUE(entries[0].has_itunsmpb);
  EXPECT_FALSE(entries[0].has_edit_list);
  EXPECT_EQ(entries[0].notes, "caf\xc3\xa9");
  EXPECT_EQ(entries[1].marker_frame, 12127);
  EXPECT_EQ(entries[1].fields.at("frames"), "22050");
}

TEST(AudioFixturesTest, ManifestParserRejectsAnEntryMissingARequiredFieldAndBrokenText) {
  EXPECT_THROW(ParseAudioFixtureManifest(R"({"fixtures": [{"name": "a"}]})"), std::runtime_error);
  EXPECT_THROW(ParseAudioFixtureManifest(R"({"fixtures": [{"name": "a")"), std::runtime_error);
  EXPECT_THROW(ParseAudioFixtureManifest("[]"), std::runtime_error);
  EXPECT_TRUE(ParseAudioFixtureManifest(R"({"schema": 1, "fixtures": []})").empty());
}

} // namespace
