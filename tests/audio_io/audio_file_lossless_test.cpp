// SPDX-License-Identifier: MIT
// The in-SDK lossless readers (WAV, AIFF, AIFF-C, FLAC): sample values, metadata, malformed
// edges, refusals and exact seeking, all through the public reader and probe.
#include "lossless_corpus.hpp"
#include "lossless_test_support.hpp"

#include "../support/audio_fixtures.hpp"
#include "../support/unique_temp_dir.hpp"

#include "audio_io/decoders/audio_decoder.h"

#include <gtest/gtest.h>
#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace orpheus;
using namespace orpheus::tests::lossless;
using namespace orpheus::tests::support;
using orpheus::audio_io::kInvalidFormatMessage;
using orpheus::audio_io::kOpenFailedPrefix;
using orpheus::audio_io::kUnsupportedPrefix;

class LosslessTest : public ::testing::Test {
protected:
  UniqueTempDir dir{"orpheus-lossless"};

  std::string Store(const std::string& name, const std::vector<std::uint8_t>& bytes) {
    const auto path = dir.path() / name;
    WriteFileBytes(path, bytes);
    return path.string();
  }
};

// ---------------------------------------------------------------------------------------------
// Corpus: every layout at every rate and channel count equals the reference PCM.
// ---------------------------------------------------------------------------------------------

TEST_F(LosslessTest, CorpusDecodesToTheReferenceSamples) {
  const std::vector<CorpusFile> corpus = WriteLosslessCorpus(dir.path());
  ASSERT_EQ(corpus.size(), 15u * 4u * 3u);
  for (const CorpusFile& file : corpus) {
    SCOPED_TRACE(file.name);
    const Decoded decoded = DecodeAll(file.path.string());
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    const AudioFileMetadata& metadata = decoded.opened.value;
    EXPECT_EQ(metadata.format, file.format);
    EXPECT_EQ(metadata.sample_rate, file.sample_rate);
    EXPECT_EQ(metadata.num_channels, file.channels);
    EXPECT_EQ(static_cast<std::uint64_t>(metadata.duration_samples), file.frames);
    EXPECT_EQ(metadata.codec, file.codec);
    EXPECT_EQ(metadata.bit_depth, file.bit_depth);
    EXPECT_EQ(metadata.file_hash_sha256.size(), 64u);
    EXPECT_FALSE(metadata.is_lossy);
    EXPECT_EQ(metadata.leading_trim_frames, 0u);
    EXPECT_EQ(metadata.trailing_trim_frames, 0u);
    EXPECT_FALSE(metadata.gapless_info_present);
    EXPECT_TRUE(
        SamplesMatch(decoded.samples, file.expected, file.integer ? 0.0 : 1e-6, file.channels));

    const auto probe = probeAudioFile(file.path.string());
    ASSERT_TRUE(probe.isOk()) << probe.errorMessage;
    EXPECT_TRUE(probe.value.file_hash_sha256.empty());
    EXPECT_EQ(probe.value.format, metadata.format);
    EXPECT_EQ(probe.value.sample_rate, metadata.sample_rate);
    EXPECT_EQ(probe.value.num_channels, metadata.num_channels);
    EXPECT_EQ(probe.value.duration_samples, metadata.duration_samples);
    EXPECT_EQ(probe.value.codec, metadata.codec);
    EXPECT_EQ(probe.value.bit_depth, metadata.bit_depth);
  }
}

// ---------------------------------------------------------------------------------------------
// Value sweeps: integer PCM equals value / 2^(bits-1) in float32, bit for bit.
// ---------------------------------------------------------------------------------------------

std::vector<std::int32_t> RandomValues(int bits, std::size_t count, std::uint32_t seed) {
  std::mt19937 generator(seed);
  const std::int64_t low = -(std::int64_t{1} << (bits - 1));
  const std::int64_t high = (std::int64_t{1} << (bits - 1)) - 1;
  std::uniform_int_distribution<std::int64_t> distribution(low, high);
  std::vector<std::int32_t> values;
  values.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    values.push_back(static_cast<std::int32_t>(distribution(generator)));
  }
  return values;
}

class SweepTest : public LosslessTest {
protected:
  // Writes `values` as a mono file in each integer layout of `bits` and checks the decode.
  void ExpectIntegerSweep(int bits, const std::vector<std::int32_t>& values) {
    std::vector<float> expected;
    expected.reserve(values.size());
    for (const std::int32_t value : values) {
      expected.push_back(IntegerToFloat(bits, value));
    }
    const auto sample_at = [&](std::uint64_t frame, std::uint16_t) {
      return values[static_cast<std::size_t>(frame)];
    };
    const std::uint64_t frames = values.size();
    const WavSampleFormat wav_format = bits == 16   ? WavSampleFormat::Pcm16
                                       : bits == 24 ? WavSampleFormat::Pcm24
                                                    : WavSampleFormat::Pcm32;
    AiffOptions aiff_options;
    aiff_options.bits = static_cast<std::uint16_t>(bits);
    const std::string wav =
        WriteWav(dir.path() / "sweep.wav", wav_format, 48000, 1, frames, sample_at);
    const std::string aiff = WriteAiff(dir.path() / "sweep.aif", AiffFormat::Aiff, 48000, 1, frames,
                                       sample_at, aiff_options);
    const std::string aifc = WriteAiff(dir.path() / "sweep.aifc", AiffFormat::AifcSowt, 48000, 1,
                                       frames, sample_at, aiff_options);
    for (const std::string& path : {wav, aiff, aifc}) {
      SCOPED_TRACE(path);
      const Decoded decoded = DecodeAll(path, 4096);
      ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
      EXPECT_EQ(decoded.opened.value.bit_depth, bits);
      EXPECT_TRUE(SamplesMatch(decoded.samples, expected, 0.0));
    }
  }
};

TEST_F(SweepTest, Pcm16EveryValue) {
  std::vector<std::int32_t> values;
  for (std::int32_t value = -32768; value <= 32767; ++value) {
    values.push_back(value);
  }
  ASSERT_EQ(values.size(), 65536u);
  ExpectIntegerSweep(16, values);
}

TEST_F(SweepTest, Pcm24BoundariesAndRandomValues) {
  std::vector<std::int32_t> values = {-8388608, -8388607, -2, -1, 0, 1, 2, 8388606, 8388607};
  for (int bit = 0; bit < 23; ++bit) {
    const std::int32_t power = std::int32_t{1} << bit;
    values.insert(values.end(), {power, -power, power - 1, -power + 1});
  }
  const std::vector<std::int32_t> random = RandomValues(24, 40000, 24);
  values.insert(values.end(), random.begin(), random.end());
  ExpectIntegerSweep(24, values);
}

TEST_F(SweepTest, Pcm32ExtremesAndRandomValues) {
  constexpr std::int32_t kMin = std::numeric_limits<std::int32_t>::min();
  constexpr std::int32_t kMax = std::numeric_limits<std::int32_t>::max();
  // Values above 2^24 do not fit a float32 mantissa: they round, like (float)value / 2^31.
  std::vector<std::int32_t> values = {
      kMin, kMin + 1, kMin + 255, -16777217, -16777216, -16777215,  -2,       -1,  0,
      1,    2,        16777215,   16777216,  16777217,  kMax - 255, kMax - 1, kMax};
  const std::vector<std::int32_t> random = RandomValues(32, 40000, 32);
  values.insert(values.end(), random.begin(), random.end());
  ExpectIntegerSweep(32, values);
}

TEST_F(SweepTest, Pcm8UnsignedWavAndSignedAiffExtremes) {
  std::vector<std::int32_t> signed_values;
  std::vector<float> expected;
  for (std::int32_t value = -128; value <= 127; ++value) {
    signed_values.push_back(value);
    expected.push_back(static_cast<float>(value) / 128.0f);
  }
  const std::uint64_t frames = signed_values.size();
  const std::string wav =
      WriteWav(dir.path() / "u8.wav", WavSampleFormat::Pcm8, 8000, 1, frames,
               [&](std::uint64_t frame, std::uint16_t) { return signed_values[frame] + 128; });
  AiffOptions aiff_options;
  aiff_options.bits = 8;
  const std::string aiff = WriteAiff(
      dir.path() / "s8.aif", AiffFormat::Aiff, 8000, 1, frames,
      [&](std::uint64_t frame, std::uint16_t) { return signed_values[frame]; }, aiff_options);
  for (const std::string& path : {wav, aiff}) {
    SCOPED_TRACE(path);
    const Decoded decoded = DecodeAll(path);
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    EXPECT_EQ(decoded.opened.value.codec, "UNKNOWN");
    EXPECT_EQ(decoded.opened.value.bit_depth, 0u);
    EXPECT_TRUE(SamplesMatch(decoded.samples, expected, 0.0));
  }
}

TEST_F(SweepTest, FloatSourcesKeepTheirValues) {
  const std::vector<float> values = {0.0f, -0.0f, 1.0f,  -1.0f,        0.5f,          -0.25f,
                                     1.5f, -3.0f, 1e-7f, 0.123456789f, -0.987654321f, 1e-30f};
  const std::uint64_t frames = values.size();
  const std::string wav32 =
      WriteWav(dir.path() / "f32.wav", WavSampleFormat::Float32, 48000, 1, frames,
               [&](std::uint64_t f, std::uint16_t) { return values[f]; });
  const std::string wav64 = WriteWav(
      dir.path() / "f64.wav", WavSampleFormat::Float64, 48000, 1, frames,
      [&](std::uint64_t f, std::uint16_t) { return static_cast<double>(values[f]) + 1e-9; });
  const std::string fl32 =
      WriteAiff(dir.path() / "f32.aifc", AiffFormat::AifcFl32, 48000, 1, frames,
                [&](std::uint64_t f, std::uint16_t) { return values[f]; });
  const std::string fl64 = WriteAiff(
      dir.path() / "f64.aifc", AiffFormat::AifcFl64, 48000, 1, frames,
      [&](std::uint64_t f, std::uint16_t) { return static_cast<double>(values[f]) + 1e-9; });
  std::vector<float> from_double;
  for (const float value : values) {
    from_double.push_back(static_cast<float>(static_cast<double>(value) + 1e-9));
  }
  for (const auto& [path, expected, name, depth] :
       {std::tuple{wav32, values, "FLOAT", 32}, std::tuple{fl32, values, "FLOAT", 32},
        std::tuple{wav64, from_double, "UNKNOWN", 0},
        std::tuple{fl64, from_double, "UNKNOWN", 0}}) {
    SCOPED_TRACE(path);
    const Decoded decoded = DecodeAll(path);
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    EXPECT_EQ(decoded.opened.value.codec, name);
    EXPECT_EQ(decoded.opened.value.bit_depth, depth);
    EXPECT_TRUE(SamplesMatch(decoded.samples, expected, 1e-6));
  }
}

// ---------------------------------------------------------------------------------------------
// Metadata for every layout the reader decodes.
// ---------------------------------------------------------------------------------------------

TEST_F(LosslessTest, ExtensibleAndRf64WavReportWav) {
  const auto sample_at = [](std::uint64_t frame, std::uint16_t channel) {
    return IntegerPatternSample(24, frame, channel, 3);
  };
  WavOptions extensible;
  extensible.extensible = true;
  extensible.valid_bits = 20; // 20 valid bits in a 24-bit container
  WavOptions rf64;
  rf64.rf64 = true;
  const std::string a = WriteWav(dir.path() / "ext.wav", WavSampleFormat::Pcm24, 48000, 2, 700,
                                 sample_at, extensible);
  const std::string b =
      WriteWav(dir.path() / "rf64.wav", WavSampleFormat::Pcm24, 48000, 2, 700, sample_at, rf64);
  for (const std::string& path : {a, b}) {
    SCOPED_TRACE(path);
    const Decoded decoded = DecodeAll(path);
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    EXPECT_EQ(decoded.opened.value.format, AudioFileFormat::WAV);
    EXPECT_EQ(decoded.opened.value.codec, "PCM_24");
    EXPECT_EQ(decoded.opened.value.bit_depth, 24u);
    EXPECT_EQ(decoded.frames, 700u);
    ASSERT_EQ(decoded.samples.size(), 1400u);
    EXPECT_EQ(decoded.samples[0], IntegerToFloat(24, sample_at(0, 0)));
    EXPECT_EQ(decoded.samples[1399], IntegerToFloat(24, sample_at(699, 1)));
  }
}

// A WAV file image with a hand-written fmt chunk, for layouts the test writers do not produce.
std::vector<std::uint8_t> RawWav(std::uint16_t tag, std::uint16_t channels, std::uint32_t rate,
                                 std::uint16_t bits, std::uint16_t block_align,
                                 const std::vector<std::uint8_t>& fmt_extra,
                                 const std::vector<std::uint8_t>& data) {
  std::vector<std::uint8_t> bytes;
  const auto put16 = [&](std::uint32_t v) {
    bytes.push_back(static_cast<std::uint8_t>(v & 0xffu));
    bytes.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
  };
  const auto put32 = [&](std::uint32_t v) {
    put16(v & 0xffffu);
    put16(v >> 16);
  };
  const auto tag4 = [&](const char* text) { bytes.insert(bytes.end(), text, text + 4); };
  const std::uint32_t fmt_size = 16u + static_cast<std::uint32_t>(fmt_extra.size());
  tag4("RIFF");
  put32(4u + 8u + fmt_size + 8u + static_cast<std::uint32_t>(data.size() + (data.size() & 1u)));
  tag4("WAVE");
  tag4("fmt ");
  put32(fmt_size);
  put16(tag);
  put16(channels);
  put32(rate);
  put32(rate * block_align);
  put16(block_align);
  put16(bits);
  bytes.insert(bytes.end(), fmt_extra.begin(), fmt_extra.end());
  tag4("data");
  put32(static_cast<std::uint32_t>(data.size()));
  bytes.insert(bytes.end(), data.begin(), data.end());
  if ((data.size() & 1u) != 0u) {
    bytes.push_back(0);
  }
  return bytes;
}

TEST_F(LosslessTest, G711WavIsUnnamedAndDecodesSymmetrically) {
  std::vector<std::uint8_t> data(256);
  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<std::uint8_t>(i);
  }
  for (const std::uint16_t tag : {std::uint16_t{6}, std::uint16_t{7}}) { // A-law, mu-law
    SCOPED_TRACE(tag);
    const std::string path = Store("g711.wav", RawWav(tag, 1, 8000, 8, 1, {0, 0}, data));
    const Decoded decoded = DecodeAll(path);
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    EXPECT_EQ(decoded.opened.value.codec, "UNKNOWN");
    EXPECT_EQ(decoded.opened.value.bit_depth, 0u);
    ASSERT_EQ(decoded.frames, 256u);
    // The sign bit mirrors a code word: byte i and i ^ 0x80 decode to opposite values (mu-law),
    // or to opposite values with the A-law even-bit inversion applied to both (A-law).
    for (std::size_t i = 0; i < 128; ++i) {
      const std::size_t mirrored = tag == 7 ? i ^ 0x80u : i ^ 0x80u;
      EXPECT_EQ(decoded.samples[i], -decoded.samples[mirrored]) << "code " << i;
    }
  }
}

TEST_F(LosslessTest, ImaAdpcmWavStartsAtItsBlockPredictorAndSeeksExactly) {
  // Mono IMA ADPCM, 256-byte blocks of 505 frames, four blocks with distinct predictors.
  constexpr std::size_t kBlock = 256;
  constexpr std::size_t kBlocks = 4;
  std::vector<std::uint8_t> data;
  std::vector<std::int16_t> predictors = {1000, -2000, 12345, -32768};
  for (std::size_t block = 0; block < kBlocks; ++block) {
    const auto predictor = static_cast<std::uint16_t>(predictors[block]);
    data.push_back(static_cast<std::uint8_t>(predictor & 0xffu));
    data.push_back(static_cast<std::uint8_t>(predictor >> 8));
    data.push_back(static_cast<std::uint8_t>(10 + block));
    data.push_back(0);
    for (std::size_t i = 4; i < kBlock; ++i) {
      data.push_back(static_cast<std::uint8_t>(37 * i + 11 * block));
    }
  }
  const std::string path =
      Store("ima.wav",
            RawWav(0x11, 1, 22050, 4, static_cast<std::uint16_t>(kBlock), {2, 0, 0xf9, 1}, data));
  const Decoded decoded = DecodeAll(path);
  ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
  EXPECT_EQ(decoded.opened.value.codec, "UNKNOWN");
  EXPECT_EQ(decoded.opened.value.duration_samples, 505 * 4);
  ASSERT_EQ(decoded.frames, 505u * 4u);
  for (std::size_t block = 0; block < kBlocks; ++block) {
    EXPECT_EQ(decoded.samples[block * 505], static_cast<float>(predictors[block]) / 32768.0f);
  }
  auto reader = createAudioFileReader();
  ASSERT_TRUE(reader->open(path).isOk());
  std::vector<float> after(300);
  for (const int64_t position : {int64_t{1300}, int64_t{10}, int64_t{505}, int64_t{1900}}) {
    ASSERT_EQ(reader->seek(position), SessionGraphError::OK);
    const auto read = reader->readSamples(after.data(), after.size());
    ASSERT_EQ(read.value, std::min<std::size_t>(300, 2020 - static_cast<std::size_t>(position)));
    for (std::size_t i = 0; i < read.value; ++i) {
      ASSERT_EQ(after[i], decoded.samples[static_cast<std::size_t>(position) + i])
          << "position " << position << " offset " << i;
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Malformed edges: frame counts the reader has always reported (libsndfile 1.2.2 measured them).
// ---------------------------------------------------------------------------------------------

constexpr std::uint16_t kEdgeChannels = 2;
constexpr std::uint64_t kEdgeFrames = 500;

std::int32_t EdgeSample(std::uint64_t frame, std::uint16_t channel) {
  return IntegerPatternSample(16, frame, channel, 5);
}

std::vector<float> EdgeExpected(std::uint64_t frames) {
  std::vector<float> expected;
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < kEdgeChannels; ++channel) {
      expected.push_back(IntegerToFloat(16, EdgeSample(frame, channel)));
    }
  }
  return expected;
}

class EdgeTest : public LosslessTest {
protected:
  void ExpectFrames(const std::string& path, std::uint64_t frames) {
    SCOPED_TRACE(path);
    const Decoded decoded = DecodeAll(path);
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    EXPECT_EQ(static_cast<std::uint64_t>(decoded.opened.value.duration_samples), frames);
    EXPECT_EQ(decoded.frames, frames);
    EXPECT_TRUE(SamplesMatch(decoded.samples, EdgeExpected(frames), 0.0, kEdgeChannels));
    const auto probe = probeAudioFile(path);
    ASSERT_TRUE(probe.isOk()) << probe.errorMessage;
    EXPECT_EQ(static_cast<std::uint64_t>(probe.value.duration_samples), frames);
  }

  void ExpectInvalidFormat(const std::string& path) {
    SCOPED_TRACE(path);
    for (const auto& result : {createAudioFileReader()->open(path), probeAudioFile(path)}) {
      EXPECT_EQ(result.error, SessionGraphError::InvalidParameter);
      EXPECT_EQ(result.errorMessage, kInvalidFormatMessage);
    }
  }

  void ExpectOpenFailure(const std::string& path) {
    SCOPED_TRACE(path);
    for (const auto& result : {createAudioFileReader()->open(path), probeAudioFile(path)}) {
      EXPECT_EQ(result.error, SessionGraphError::InternalError);
      EXPECT_EQ(result.errorMessage.rfind(kOpenFailedPrefix, 0), 0u) << result.errorMessage;
    }
  }

  std::vector<std::uint8_t> WavBytes(const WavOptions& options = {}) {
    return MakeWavBytes(WavSampleFormat::Pcm16, 44100, kEdgeChannels, kEdgeFrames, EdgeSample,
                        options);
  }
  std::vector<std::uint8_t> AiffBytes(const AiffOptions& options = {},
                                      AiffFormat format = AiffFormat::Aiff) {
    return MakeAiffBytes(format, 44100, kEdgeChannels, kEdgeFrames, EdgeSample, options);
  }
};

TEST_F(EdgeTest, DataSizeLargerThanTheFileCountsTheBytesThatAreThere) {
  WavOptions oversized;
  oversized.size_fields = WavSizeFields::Oversized;
  ExpectFrames(Store("oversized.wav", WavBytes(oversized)), kEdgeFrames);

  std::vector<std::uint8_t> cut = WavBytes();
  cut.resize(44 + 4 * 123 + 3); // 123 whole frames and a partial one
  ExpectFrames(Store("cut.wav", cut), 123);

  WavOptions rf64;
  rf64.rf64 = true;
  rf64.size_fields = WavSizeFields::Oversized;
  ExpectFrames(Store("rf64-oversized.wav", WavBytes(rf64)), kEdgeFrames);
}

TEST_F(EdgeTest, StreamingHeadersCountToTheEndOfTheFile) {
  WavOptions max;
  max.size_fields = WavSizeFields::Max;
  ExpectFrames(Store("max.wav", WavBytes(max)), kEdgeFrames);

  std::vector<std::uint8_t> partial = WavBytes(max);
  partial.insert(partial.end(), {1, 2, 3}); // stray bytes after the last whole frame
  ExpectFrames(Store("max-partial.wav", partial), kEdgeFrames);

  WavOptions zero;
  zero.size_fields = WavSizeFields::Zero; // a size of 0 means no frames, as it always has
  ExpectInvalidFormat(Store("zero.wav", WavBytes(zero)));
}

TEST_F(EdgeTest, ExtraAndOddChunksAroundTheDataAreSkipped) {
  WavOptions options;
  options.chunks_before_data = {MakeBextChunk(), MakeCueChunk(), MakeOddSizedChunk(),
                                MakeListInfoChunk()};
  options.chunks_after_data = {MakeListInfoChunk(), MakeOddSizedChunk(), MakeBextChunk(),
                               MakeCueChunk()};
  ExpectFrames(Store("chunks.wav", WavBytes(options)), kEdgeFrames);

  // An odd-sized data chunk is followed by a pad byte that is not part of the audio.
  WavOptions after;
  after.chunks_after_data = {MakeListInfoChunk()};
  const std::string path =
      Store("odd-data.wav", MakeWavBytes(
                                WavSampleFormat::Pcm8, 8000, 1, 101,
                                [](std::uint64_t frame, std::uint16_t) {
                                  return static_cast<std::int32_t>(128 + frame % 100);
                                },
                                after));
  const Decoded decoded = DecodeAll(path);
  ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
  EXPECT_EQ(decoded.frames, 101u);
}

TEST_F(EdgeTest, Rf64AndBw64CountFromTheDs64Chunk) {
  WavOptions rf64;
  rf64.rf64 = true;
  rf64.chunks_after_data = {MakeListInfoChunk()};
  std::vector<std::uint8_t> bytes = WavBytes(rf64);
  ExpectFrames(Store("rf64.wav", bytes), kEdgeFrames);
  std::memcpy(bytes.data(), "BW64", 4);
  ExpectFrames(Store("bw64.wav", bytes), kEdgeFrames);
}

TEST_F(EdgeTest, AiffLengthComesFromTheSoundChunkNotTheCommFrameCount) {
  AiffOptions chunky;
  chunky.chunks_before_ssnd = {MakeAnnoChunk("abc"), MakeAiffChunk("NAME", 5)};
  chunky.chunks_after_ssnd = {MakeAnnoChunk("odd"), MakeComtChunk("hello"),
                              MakeAiffChunk("MARK", 2)};
  ExpectFrames(Store("chunky.aif", AiffBytes(chunky)), kEdgeFrames);

  AiffOptions offset;
  offset.ssnd_offset = 6;
  offset.chunks_after_ssnd = {MakeAnnoChunk("tail")};
  ExpectFrames(Store("offset.aif", AiffBytes(offset)), kEdgeFrames);

  // COMM says 2^32-1 frames, then 3: the data chunk decides either way.
  for (const std::uint32_t claimed : {0xffffffffu, 3u, 0u}) {
    std::vector<std::uint8_t> bytes = AiffBytes();
    bytes[22] = static_cast<std::uint8_t>(claimed >> 24);
    bytes[23] = static_cast<std::uint8_t>(claimed >> 16);
    bytes[24] = static_cast<std::uint8_t>(claimed >> 8);
    bytes[25] = static_cast<std::uint8_t>(claimed);
    ExpectFrames(Store("claim.aif", bytes), kEdgeFrames);
  }

  std::vector<std::uint8_t> cut = AiffBytes();
  cut.resize(cut.size() - 4 * 100 - 1);
  ExpectFrames(Store("cut.aif", cut), kEdgeFrames - 101);

  // FORM size 0 (a streaming writer) and AIFF-C with twos / sowt.
  std::vector<std::uint8_t> streaming = AiffBytes();
  std::fill(streaming.begin() + 4, streaming.begin() + 8, std::uint8_t{0});
  ExpectFrames(Store("streaming.aif", streaming), kEdgeFrames);
  ExpectFrames(Store("twos.aifc", AiffBytes({}, AiffFormat::AifcTwos)), kEdgeFrames);
}

TEST_F(EdgeTest, AiffCFloatCompressionTypesInEitherCaseDecode) {
  // The first-party writer and libsndfile spell them FL32 / FL64; others write fl32 / fl64.
  for (const auto& [format, lower, upper] : {std::tuple{AiffFormat::AifcFl32, "fl32", "FL32"},
                                             std::tuple{AiffFormat::AifcFl64, "fl64", "FL64"}}) {
    for (const char* spelling : {lower, upper}) {
      SCOPED_TRACE(spelling);
      std::vector<std::uint8_t> bytes = AiffBytes({}, format);
      const auto at = std::search(bytes.begin(), bytes.end(), lower, lower + 4);
      ASSERT_NE(at, bytes.end());
      std::copy(spelling, spelling + 4, at);
      const Decoded decoded = DecodeAll(Store("float.aifc", bytes));
      ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
      EXPECT_EQ(decoded.opened.value.format, AudioFileFormat::AIFF);
      ASSERT_EQ(decoded.frames, kEdgeFrames);
      std::vector<float> expected;
      for (std::uint64_t frame = 0; frame < kEdgeFrames; ++frame) {
        for (std::uint16_t channel = 0; channel < kEdgeChannels; ++channel) {
          expected.push_back(static_cast<float>(EdgeSample(frame, channel)));
        }
      }
      EXPECT_TRUE(SamplesMatch(decoded.samples, expected, 0.0, kEdgeChannels));
    }
  }
}

TEST_F(EdgeTest, AiffSampleRatesRoundTripIncludingTheSmallestAndLargest) {
  for (const std::uint32_t rate : {1u, 2u, 3u, 8000u, 11025u, 44100u, 192000u, 705600u, 1000000u}) {
    SCOPED_TRACE(rate);
    const std::vector<std::uint8_t> bytes =
        MakeAiffBytes(AiffFormat::Aiff, rate, kEdgeChannels, 50, EdgeSample);
    const auto probe = probeAudioFile(Store("rate.aif", bytes));
    ASSERT_TRUE(probe.isOk()) << probe.errorMessage;
    EXPECT_EQ(probe.value.sample_rate, rate);
    EXPECT_EQ(probe.value.duration_samples, 50);
  }
}

TEST_F(EdgeTest, PcmThatLooksLikeMpegFramesStillOpensAsWav) {
  // Every frame's bytes are FF FB 90 44, an MPEG-1 Layer III frame header.
  const auto sample_at = [](std::uint64_t, std::uint16_t channel) {
    return static_cast<std::int32_t>(channel == 0 ? -1025 : 17552);
  };
  const std::string path =
      WriteWav(dir.path() / "sync.wav", WavSampleFormat::Pcm16, 44100, 2, 2000, sample_at);
  const Decoded decoded = DecodeAll(path);
  ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
  EXPECT_EQ(decoded.opened.value.format, AudioFileFormat::WAV);
  ASSERT_EQ(decoded.frames, 2000u);
  EXPECT_EQ(decoded.samples[0], IntegerToFloat(16, -1025));
  EXPECT_EQ(decoded.samples[1], IntegerToFloat(16, 17552));
  EXPECT_EQ(probeAudioFile(path).value.format, AudioFileFormat::WAV);

  // Sync-like bytes inside a leading ID3 tag do not turn a WAV into anything else either.
  std::vector<std::uint8_t> tagged = {'I', 'D', '3', 3, 0, 0, 0, 0, 0, 12};
  tagged.insert(tagged.end(),
                {0xff, 0xfb, 0x90, 0x44, 0xff, 0xfb, 0x90, 0x44, 0xff, 0xfb, 0x90, 0x44});
  const std::vector<std::uint8_t> wav = ReadFileBytes(path);
  tagged.insert(tagged.end(), wav.begin(), wav.end());
  const Decoded behind_tag = DecodeAll(Store("tagged.wav", tagged));
  ASSERT_TRUE(behind_tag.opened.isOk()) << behind_tag.opened.errorMessage;
  EXPECT_EQ(behind_tag.opened.value.format, AudioFileFormat::WAV);
  EXPECT_EQ(behind_tag.frames, 2000u);
}

TEST_F(EdgeTest, AiffSoundChunkWithoutASizeIsRefusedWithoutHanging) {
  std::vector<std::uint8_t> bytes = AiffBytes();
  // SSND starts after FORM (12) and COMM (8 + 18); zero its declared size.
  const std::size_t ssnd = 12 + 8 + 18;
  ASSERT_EQ(std::memcmp(bytes.data() + ssnd, "SSND", 4), 0);
  std::fill(bytes.begin() + static_cast<std::ptrdiff_t>(ssnd) + 4,
            bytes.begin() + static_cast<std::ptrdiff_t>(ssnd) + 8, std::uint8_t{0});
  const auto result = createAudioFileReader()->open(Store("nosize.aif", bytes));
  EXPECT_FALSE(result.isOk());
  // A chunk size of 0xFFFFFF00 must not send the parser seeking for minutes either.
  std::fill(bytes.begin() + static_cast<std::ptrdiff_t>(ssnd) + 4,
            bytes.begin() + static_cast<std::ptrdiff_t>(ssnd) + 7, std::uint8_t{0xff});
  ExpectFrames(Store("hugesize.aif", bytes), kEdgeFrames);
}

TEST_F(EdgeTest, UnreadableAndRefusedFilesFailWithDefinedErrors) {
  ExpectOpenFailure(Store("empty.wav", {}));
  ExpectOpenFailure(Store("text.wav", std::vector<std::uint8_t>(300, 'x')));
  std::vector<std::uint8_t> header = WavBytes();
  header.resize(30);
  ExpectOpenFailure(Store("header-only.wav", header));
  ExpectOpenFailure((dir.path() / "missing.wav").string());

  std::vector<std::uint8_t> unknown_tag = WavBytes();
  unknown_tag[20] = 0x55; // MPEG layer 3 in a WAV: not decoded here
  ExpectOpenFailure(Store("tag55.wav", unknown_tag));

  std::vector<std::uint8_t> no_frames = WavBytes();
  no_frames.resize(44);
  ExpectInvalidFormat(Store("no-frames.wav", no_frames));

  const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> refused = {
      {"RIFX", {'R', 'I', 'F', 'X', 0, 0, 0, 40, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}},
      {"Wave64",
       {'r', 'i', 'f', 'f', 0x2e, 0x91, 0xcf, 0x11, 0xa5, 0xd6, 0x28, 0xdb, 0x04, 0xc1, 0, 0}},
      {"Sun AU", {'.', 's', 'n', 'd', 0, 0, 0, 24, 0, 0, 0, 4, 0, 0, 0, 2, 0, 0, 0xbb, 0x80}},
      {"CAF", {'c', 'a', 'f', 'f', 0, 1, 0, 0, 'd', 'e', 's', 'c'}},
      {"Ogg", {'O', 'g', 'g', 'S', 0, 2, 0, 0, 0, 0, 0, 0, 0, 0}},
  };
  for (const auto& [name, bytes] : refused) {
    SCOPED_TRACE(name);
    const std::string path = Store("refused.bin", bytes);
    for (const auto& result : {createAudioFileReader()->open(path), probeAudioFile(path)}) {
      EXPECT_EQ(result.error, SessionGraphError::NotSupported);
      EXPECT_EQ(result.errorMessage, std::string(kUnsupportedPrefix) + name);
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Seeking: the next read equals an uninterrupted decode from that frame.
// ---------------------------------------------------------------------------------------------

std::vector<std::int64_t> SeekPositions(std::int64_t frames) {
  std::vector<std::int64_t> positions = {0,    1,    2,    1023, 1024, 1025,      2047,
                                         2048, 2049, 4095, 4096, 4097, frames / 2};
  positions.insert(positions.end(), {frames - 2, frames - 1, frames});
  std::mt19937 generator(77);
  std::uniform_int_distribution<std::int64_t> distribution(0, frames);
  for (int i = 0; i < 60; ++i) {
    positions.push_back(distribution(generator));
  }
  positions.erase(std::remove_if(positions.begin(), positions.end(),
                                 [&](std::int64_t p) { return p < 0 || p > frames; }),
                  positions.end());
  return positions;
}

// Seeks to each position in turn (in the given order) and compares the next 700 frames with the
// uninterrupted decode.
void ExpectSeeksMatchSequentialDecode(const std::string& path,
                                      const std::vector<std::int64_t>& positions) {
  SCOPED_TRACE(path);
  const Decoded whole = DecodeAll(path);
  ASSERT_TRUE(whole.opened.isOk()) << whole.opened.errorMessage;
  const std::size_t channels = whole.opened.value.num_channels;
  const auto frames = static_cast<std::int64_t>(whole.frames);
  ASSERT_EQ(frames, whole.opened.value.duration_samples);

  auto reader = createAudioFileReader();
  ASSERT_TRUE(reader->open(path).isOk());
  std::vector<float> got(700 * channels);
  for (const std::int64_t position : positions) {
    ASSERT_EQ(reader->seek(position), SessionGraphError::OK) << "seek " << position;
    ASSERT_EQ(reader->getCurrentPosition(), position);
    const auto read = reader->readSamples(got.data(), 700);
    ASSERT_TRUE(read.isOk()) << read.errorMessage;
    const auto expected_frames =
        static_cast<std::size_t>(std::min<std::int64_t>(700, frames - position));
    ASSERT_EQ(read.value, expected_frames) << "seek " << position;
    ASSERT_EQ(reader->getCurrentPosition(), position + static_cast<std::int64_t>(read.value));
    const std::vector<float> got_part(
        got.begin(), got.begin() + static_cast<std::ptrdiff_t>(expected_frames * channels));
    const std::vector<float> want_part(
        whole.samples.begin() +
            static_cast<std::ptrdiff_t>(static_cast<std::size_t>(position) * channels),
        whole.samples.begin() +
            static_cast<std::ptrdiff_t>((static_cast<std::size_t>(position) + expected_frames) *
                                        channels));
    ASSERT_TRUE(SamplesMatch(got_part, want_part, 0.0, channels)) << "seek " << position;
  }
  // Seeks are clamped to [0, duration].
  EXPECT_EQ(reader->seek(-9), SessionGraphError::OK);
  EXPECT_EQ(reader->getCurrentPosition(), 0);
  EXPECT_EQ(reader->seek(frames + 1000), SessionGraphError::OK);
  EXPECT_EQ(reader->getCurrentPosition(), frames);
  EXPECT_EQ(reader->readSamples(got.data(), 10).value, 0u);
  // Back from the end to the start.
  ASSERT_EQ(reader->seek(0), SessionGraphError::OK);
  const auto restart = reader->readSamples(got.data(), 700);
  ASSERT_GT(restart.value, 0u);
  EXPECT_TRUE(SamplesMatch(
      std::vector<float>(got.begin(),
                         got.begin() + static_cast<std::ptrdiff_t>(restart.value * channels)),
      std::vector<float>(whole.samples.begin(),
                         whole.samples.begin() +
                             static_cast<std::ptrdiff_t>(restart.value * channels)),
      0.0, channels));
}

class SeekTest : public LosslessTest {};

TEST_F(SeekTest, WavAndAiffSeekExactly) {
  for (const Layout layout : {Layout::WavPcm24, Layout::AiffPcm16, Layout::WavFloat32,
                              Layout::AifcSowt24, Layout::WavPcm8}) {
    const CorpusFile file = WriteCorpusFile(dir.path(), layout, 48000, 2, 5000);
    ExpectSeeksMatchSequentialDecode(file.path.string(), SeekPositions(5000));
  }
}

TEST_F(SeekTest, ReadSamplesEndingAtReturnsTheWindowAndKeepsThePosition) {
  const CorpusFile file = WriteCorpusFile(dir.path(), Layout::WavPcm16, 44100, 2, 3000);
  auto reader = createAudioFileReader();
  ASSERT_TRUE(reader->open(file.path.string()).isOk());
  std::vector<float> first(100 * 2);
  ASSERT_EQ(reader->readSamples(first.data(), 100).value, 100u);
  std::vector<float> window(50 * 2);
  const auto read = reader->readSamplesEndingAt(1999, window.data(), 50);
  ASSERT_TRUE(read.isOk()) << read.errorMessage;
  ASSERT_EQ(read.value, 50u);
  EXPECT_TRUE(SamplesMatch(
      window,
      std::vector<float>(file.expected.begin() + 1950 * 2, file.expected.begin() + 2000 * 2), 0.0,
      2));
  EXPECT_EQ(reader->getCurrentPosition(), 100);
  std::vector<float> next(2);
  ASSERT_EQ(reader->readSamples(next.data(), 1).value, 1u);
  EXPECT_EQ(next[0], file.expected[100 * 2]);
}

// ---------------------------------------------------------------------------------------------
// FLAC: the committed fixtures decode to the integer pattern they were encoded from.
// ---------------------------------------------------------------------------------------------

std::uint64_t ParameterOf(const std::string& parameters, const std::string& key) {
  const std::string needle = key + "=";
  const std::size_t at = parameters.find(needle);
  EXPECT_NE(at, std::string::npos) << parameters;
  return std::stoull(parameters.substr(at + needle.size()));
}

std::vector<const AudioFixtureEntry*> FlacFixtures(bool unknown_total) {
  std::vector<const AudioFixtureEntry*> entries;
  for (const AudioFixtureEntry& entry : AudioFixtureManifest()) {
    const bool unknown = entry.name.find("unknown_total") != std::string::npos;
    if (entry.format == "flac" && unknown == unknown_total) {
      entries.push_back(&entry);
    }
  }
  return entries;
}

std::vector<float> FixtureExpected(const AudioFixtureEntry& entry) {
  const auto bits = static_cast<int>(entry.bits_per_sample);
  const std::uint64_t seed = ParameterOf(entry.source_parameters, "seed");
  std::vector<float> expected;
  for (const std::int32_t value :
       GenerateIntegerPattern(bits, entry.channels, entry.frames, seed)) {
    expected.push_back(IntegerToFloat(bits, value));
  }
  return expected;
}

class FlacTest : public LosslessTest {};

TEST_F(FlacTest, FixturesEqualTheirSourceTwins) {
  const auto fixtures = FlacFixtures(false);
  ASSERT_EQ(fixtures.size(), 10u);
  for (const AudioFixtureEntry* entry : fixtures) {
    SCOPED_TRACE(entry->name);
    const std::string path = MaterializeAudioFixture(entry->name, dir.path()).string();
    const Decoded decoded = DecodeAll(path);
    ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
    const AudioFileMetadata& metadata = decoded.opened.value;
    EXPECT_EQ(metadata.format, AudioFileFormat::FLAC);
    EXPECT_EQ(metadata.sample_rate, entry->sample_rate);
    EXPECT_EQ(metadata.num_channels, entry->channels);
    EXPECT_EQ(static_cast<std::uint64_t>(metadata.duration_samples), entry->frames);
    EXPECT_EQ(metadata.bit_depth, entry->bits_per_sample);
    EXPECT_EQ(metadata.codec, "PCM_" + std::to_string(entry->bits_per_sample));
    EXPECT_EQ(metadata.file_hash_sha256.size(), 64u);
    EXPECT_TRUE(SamplesMatch(decoded.samples, FixtureExpected(*entry), 0.0, entry->channels));
    const auto probe = probeAudioFile(path);
    ASSERT_TRUE(probe.isOk()) << probe.errorMessage;
    EXPECT_EQ(probe.value.duration_samples, metadata.duration_samples);
    EXPECT_TRUE(probe.value.file_hash_sha256.empty());
  }
}

TEST_F(FlacTest, SeekIsExactWithAndWithoutASeekTable) {
  bool with_table = false;
  bool without_table = false;
  for (const AudioFixtureEntry* entry : FlacFixtures(false)) {
    const bool has_table = entry->tags.find("SEEKTABLE") != std::string::npos;
    with_table = with_table || has_table;
    without_table = without_table || !has_table;
    const std::string path = MaterializeAudioFixture(entry->name, dir.path()).string();
    ExpectSeeksMatchSequentialDecode(path, SeekPositions(static_cast<std::int64_t>(entry->frames)));
  }
  EXPECT_TRUE(with_table);
  EXPECT_TRUE(without_table);
}

TEST_F(FlacTest, EverySeekPositionOfAFileWithoutASeekTableIsExact) {
  const std::string path =
      MaterializeAudioFixture("flac_16bit_stereo_44100_noseektable.flac", dir.path()).string();
  std::vector<std::int64_t> positions;
  for (std::int64_t position = 0; position <= 5000; position += 7) {
    positions.push_back(position);
  }
  for (std::int64_t position = 5000; position >= 0; position -= 13) { // backwards too
    positions.push_back(position);
  }
  ExpectSeeksMatchSequentialDecode(path, positions);
}

TEST_F(FlacTest, UnknownTotalSamplesIsRefusedAsInvalidFormat) {
  const auto fixtures = FlacFixtures(true);
  ASSERT_EQ(fixtures.size(), 1u);
  const std::string path = MaterializeAudioFixture(fixtures[0]->name, dir.path()).string();
  for (const auto& result : {createAudioFileReader()->open(path), probeAudioFile(path)}) {
    EXPECT_EQ(result.error, SessionGraphError::InvalidParameter);
    EXPECT_EQ(result.errorMessage, kInvalidFormatMessage);
  }
}

TEST_F(FlacTest, LeadingId3TagsAreSkipped) {
  const AudioFixtureEntry& entry = FindAudioFixture("flac_16bit_stereo_48000_blk1024.flac");
  const std::string source = MaterializeAudioFixture(entry.name, dir.path()).string();
  std::vector<std::uint8_t> bytes = {'I', 'D', '3', 3, 0, 0, 0, 0, 0, 40};
  bytes.insert(bytes.end(), 40, 0x20);
  const std::vector<std::uint8_t> flac = ReadFileBytes(source);
  bytes.insert(bytes.end(), flac.begin(), flac.end());
  const Decoded decoded = DecodeAll(Store("tagged.flac", bytes));
  ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
  EXPECT_EQ(decoded.opened.value.format, AudioFileFormat::FLAC);
  EXPECT_TRUE(SamplesMatch(decoded.samples, FixtureExpected(entry), 0.0, entry.channels));
}

TEST_F(FlacTest, TruncatedStreamReadsWhatIsThereAndStops) {
  const AudioFixtureEntry& entry = FindAudioFixture("flac_16bit_stereo_44100_noseektable.flac");
  std::vector<std::uint8_t> bytes = ReadFileBytes(MaterializeAudioFixture(entry.name, dir.path()));
  bytes.resize(bytes.size() * 3 / 5);
  const Decoded decoded = DecodeAll(Store("cut.flac", bytes));
  ASSERT_TRUE(decoded.opened.isOk()) << decoded.opened.errorMessage;
  EXPECT_EQ(static_cast<std::uint64_t>(decoded.opened.value.duration_samples), entry.frames);
  EXPECT_GT(decoded.frames, 0u);
  EXPECT_LT(decoded.frames, entry.frames);
  const std::vector<float> expected = FixtureExpected(entry);
  EXPECT_TRUE(SamplesMatch(
      decoded.samples,
      std::vector<float>(expected.begin(),
                         expected.begin() + static_cast<std::ptrdiff_t>(decoded.samples.size())),
      0.0, entry.channels));
}

} // namespace
