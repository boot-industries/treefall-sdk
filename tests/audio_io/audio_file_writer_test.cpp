// SPDX-License-Identifier: MIT
// ORP134 G5 / FTR007: IAudioFileWriter tests.
//
// The writer is SDK-owned and identical on every build, so the byte-level tests
// (container layout, quantization, determinism, chunking, size limits) run
// everywhere and read files back with a small parser of their own. The round-trip
// tests also read the files back through the SDK's reader and are skipped on a
// build that has no reader.

#include <orpheus/audio_file_reader.h>
#include <orpheus/audio_file_writer.h>

#include "../support/fnv1a64.hpp"
#include "../support/synth.hpp"
#include "../support/unique_temp_dir.hpp"
#include "audio_io/audio_file_writer.h"
#include "audio_io/flac_encoder.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace orpheus;
using orpheus::tests::support::Fnv1a64;
using orpheus::tests::support::GenerateSine;

namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint32_t kSampleRate = 48000;
constexpr size_t kFrames = 24000; // 0.5s

struct FormatCase {
  AudioFileFormat format;
  AudioSampleFormat sample_format;
  const char* name;
};

constexpr std::array<FormatCase, 8> kAllCases = {{
    {AudioFileFormat::WAV, AudioSampleFormat::Int16, "wav16"},
    {AudioFileFormat::WAV, AudioSampleFormat::Int24, "wav24"},
    {AudioFileFormat::WAV, AudioSampleFormat::Float32, "wav32f"},
    {AudioFileFormat::AIFF, AudioSampleFormat::Int16, "aiff16"},
    {AudioFileFormat::AIFF, AudioSampleFormat::Int24, "aiff24"},
    {AudioFileFormat::AIFF, AudioSampleFormat::Float32, "aiff32f"},
    {AudioFileFormat::FLAC, AudioSampleFormat::Int16, "flac16"},
    {AudioFileFormat::FLAC, AudioSampleFormat::Int24, "flac24"},
}};

uint32_t bitsOf(AudioSampleFormat format) {
  switch (format) {
  case AudioSampleFormat::Int16:
    return 16;
  case AudioSampleFormat::Int24:
    return 24;
  case AudioSampleFormat::Float32:
    return 32;
  }
  return 0;
}

const char* extensionOf(AudioFileFormat format) {
  switch (format) {
  case AudioFileFormat::WAV:
    return ".wav";
  case AudioFileFormat::AIFF:
    return ".aiff";
  default:
    return ".flac";
  }
}

AudioFileWriterConfig configFor(const FormatCase& c, uint16_t channels = 2,
                                uint32_t rate = kSampleRate) {
  AudioFileWriterConfig config;
  config.format = c.format;
  config.sample_format = c.sample_format;
  config.num_channels = channels;
  config.sample_rate = rate;
  return config;
}

Bytes readFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

uint32_t le(const Bytes& b, size_t offset, size_t count) {
  uint32_t value = 0;
  for (size_t i = count; i > 0; --i)
    value = (value << 8) | b.at(offset + i - 1);
  return value;
}

uint32_t be(const Bytes& b, size_t offset, size_t count) {
  uint32_t value = 0;
  for (size_t i = 0; i < count; ++i)
    value = (value << 8) | b.at(offset + i);
  return value;
}

std::string tagAt(const Bytes& b, size_t offset) {
  return std::string(reinterpret_cast<const char*>(b.data()) + offset, 4);
}

struct Chunk {
  std::string id;
  uint32_t size = 0;
  size_t payload = 0; // file offset of the payload
};

/// Walk the chunks of a RIFF/WAVE or FORM/AIFF file (starting after the 12-byte
/// container header), honouring the even-length padding rule.
std::vector<Chunk> listChunks(const Bytes& b, bool big_endian) {
  std::vector<Chunk> chunks;
  size_t offset = 12;
  while (offset + 8 <= b.size()) {
    Chunk chunk;
    chunk.id = tagAt(b, offset);
    chunk.size = big_endian ? be(b, offset + 4, 4) : le(b, offset + 4, 4);
    chunk.payload = offset + 8;
    chunks.push_back(chunk);
    offset += 8 + chunk.size + (chunk.size & 1u);
  }
  return chunks;
}

const Chunk& chunkNamed(const std::vector<Chunk>& chunks, const std::string& id) {
  for (const Chunk& chunk : chunks) {
    if (chunk.id == id)
      return chunk;
  }
  throw std::runtime_error("missing chunk " + id);
}

/// Decoded view of a WAV or AIFF file written by the SDK.
struct PcmFile {
  uint16_t channels = 0;
  uint32_t bits = 0;
  uint64_t frames = 0;
  Bytes data;
  std::vector<std::string> chunk_ids;
};

PcmFile parsePcmFile(const Bytes& b) {
  PcmFile file;
  const bool wav = tagAt(b, 0) == "RIFF";
  const auto chunks = listChunks(b, !wav);
  for (const Chunk& chunk : chunks)
    file.chunk_ids.push_back(chunk.id);
  if (wav) {
    const Chunk& fmt = chunkNamed(chunks, "fmt ");
    const Chunk& data = chunkNamed(chunks, "data");
    file.channels = static_cast<uint16_t>(le(b, fmt.payload + 2, 2));
    file.bits = le(b, fmt.payload + 14, 2);
    file.data.assign(b.begin() + static_cast<std::ptrdiff_t>(data.payload),
                     b.begin() + static_cast<std::ptrdiff_t>(data.payload + data.size));
    file.frames = data.size / (file.channels * (file.bits / 8));
  } else {
    const Chunk& comm = chunkNamed(chunks, "COMM");
    const Chunk& ssnd = chunkNamed(chunks, "SSND");
    file.channels = static_cast<uint16_t>(be(b, comm.payload, 2));
    file.frames = be(b, comm.payload + 2, 4);
    file.bits = be(b, comm.payload + 6, 2);
    const size_t length = file.frames * file.channels * (file.bits / 8);
    const size_t start = ssnd.payload + 8;
    file.data.assign(b.begin() + static_cast<std::ptrdiff_t>(start),
                     b.begin() + static_cast<std::ptrdiff_t>(start + length));
  }
  return file;
}

/// Integer samples of a PCM payload (sign-extended), or raw float bit patterns.
std::vector<int64_t> decodeSamples(const PcmFile& file, bool big_endian) {
  const size_t width = file.bits / 8;
  std::vector<int64_t> out;
  out.reserve(file.data.size() / width);
  for (size_t offset = 0; offset + width <= file.data.size(); offset += width) {
    uint32_t raw = big_endian ? be(file.data, offset, width) : le(file.data, offset, width);
    if (file.bits == 16)
      out.push_back(static_cast<int16_t>(raw));
    else if (file.bits == 24)
      out.push_back(static_cast<int32_t>(raw << 8) >> 8);
    else
      out.push_back(raw);
  }
  return out;
}

/// Quantized value the contract promises for a float: nearest integer on the
/// grid of the sample width, saturated; NaN is zero. Inputs used with this are
/// exact grid values or beyond full scale, where every container agrees.
int64_t expectedInt(float x, uint32_t bits) {
  if (std::isnan(x))
    return 0;
  const double full = std::ldexp(1.0, static_cast<int>(bits) - 1);
  const double scaled = std::nearbyint(static_cast<double>(x) * full);
  return static_cast<int64_t>(std::clamp(scaled, -full, full - 1.0));
}

float gridValue(int64_t value, uint32_t bits) {
  return static_cast<float>(static_cast<double>(value) /
                            std::ldexp(1.0, static_cast<int>(bits) - 1));
}

/// Deterministic integer-grid signal covering the extremes, then pseudo-random
/// values over the full range, interleaved.
std::vector<float> gridSignal(uint32_t bits, uint16_t channels, size_t frames, uint32_t seed = 1) {
  const int64_t high = (int64_t{1} << (bits - 1)) - 1;
  const int64_t low = -(int64_t{1} << (bits - 1));
  const int64_t edges[] = {0, 1, -1, high, low, high - 1, low + 1, 0};
  std::vector<float> out(frames * channels);
  uint32_t state = seed;
  for (size_t i = 0; i < out.size(); ++i) {
    int64_t value;
    if (i < std::size(edges)) {
      value = edges[i];
    } else {
      state = state * 1664525u + 1013904223u;
      const int64_t span = high - low + 1;
      value = low + static_cast<int64_t>(((static_cast<uint64_t>(state) << 8) ^ state) %
                                         static_cast<uint64_t>(span));
    }
    out[i] = gridValue(value, bits);
  }
  return out;
}

std::vector<float> noiseSignal(size_t samples, uint32_t seed = 99) {
  std::vector<float> out(samples);
  uint32_t state = seed;
  for (float& sample : out) {
    state = state * 1664525u + 1013904223u;
    sample = static_cast<float>(static_cast<int32_t>(state)) / 2147483648.0f * 0.9f;
  }
  return out;
}

/// Write `samples` (interleaved) through a fresh writer in calls of the given
/// sizes (cycled); an empty list means one call.
bool writeFile(const std::filesystem::path& path, const AudioFileWriterConfig& config,
               const std::vector<float>& samples, const std::vector<size_t>& chunks = {}) {
  auto writer = createAudioFileWriter();
  if (!writer || writer->open(path.string(), config) != SessionGraphError::OK)
    return false;
  const size_t frames = samples.size() / config.num_channels;
  size_t done = 0;
  size_t index = 0;
  while (done < frames) {
    const size_t want = chunks.empty() ? frames : chunks[index++ % chunks.size()];
    const size_t n = std::min(want, frames - done);
    const auto result = writer->writeSamples(samples.data() + done * config.num_channels, n);
    if (!result.isOk() || result.value != n)
      return false;
    done += n;
  }
  return writer->close() == SessionGraphError::OK;
}

std::vector<float> makeStereoTestSignal(size_t frames) {
  auto left = GenerateSine(frames, kSampleRate, 440, 0.5f);
  auto right = GenerateSine(frames, kSampleRate, 554, 0.4f);
  std::vector<float> interleaved(frames * 2, 0.0f);
  for (size_t i = 0; i < frames; ++i) {
    interleaved[i * 2] = left[i];
    interleaved[i * 2 + 1] = right[i];
  }
  return interleaved;
}

class AudioFileWriterTest : public ::testing::Test {
protected:
  void SetUp() override {
    m_writer = createAudioFileWriter();
    m_tempDir = orpheus::tests::support::UniqueTempPath("orp134_writer");
    std::filesystem::create_directories(m_tempDir);
    m_signal = makeStereoTestSignal(kFrames);
  }

  void TearDown() override {
    m_writer.reset();
    std::error_code ec;
    std::filesystem::remove_all(m_tempDir, ec);
  }

  std::filesystem::path pathFor(const std::string& name) const {
    return m_tempDir / name;
  }

  std::unique_ptr<IAudioFileWriter> m_writer;
  std::filesystem::path m_tempDir;
  std::vector<float> m_signal;
};

/// Tests that read written files back through the SDK reader.
class AudioFileWriterRoundTripTest : public AudioFileWriterTest {
protected:
  void SetUp() override {
    AudioFileWriterTest::SetUp();
    if (HasFatalFailure())
      return;
    if (!createAudioFileReader())
      GTEST_SKIP() << "no audio file reader on this build";
  }

  /// Read `path` back in full. Returns false (with a failure recorded) on any error.
  bool readBack(const std::filesystem::path& path, AudioFileMetadata& meta,
                std::vector<float>& samples) {
    auto reader = createAudioFileReader();
    if (!reader) {
      ADD_FAILURE() << "reader vanished";
      return false;
    }
    const auto opened = reader->open(path.string());
    if (!opened.isOk()) {
      ADD_FAILURE() << "open: " << opened.errorMessage;
      return false;
    }
    meta = opened.value;
    samples.assign(static_cast<size_t>(meta.duration_samples) * meta.num_channels, 0.0f);
    if (meta.duration_samples > 0) {
      const auto read =
          reader->readSamples(samples.data(), static_cast<size_t>(meta.duration_samples));
      if (!read.isOk() || read.value != static_cast<size_t>(meta.duration_samples)) {
        ADD_FAILURE() << "read: " << read.errorMessage;
        return false;
      }
    }
    reader->close();
    return true;
  }

  static float maxAbsDiff(const std::vector<float>& a, const std::vector<float>& b) {
    float maxDiff = 0.0f;
    for (size_t i = 0; i < a.size(); ++i) {
      maxDiff = std::max(maxDiff, std::abs(a[i] - b[i]));
    }
    return maxDiff;
  }

  // Write the standard stereo signal with the given config in uneven chunks, read
  // it back with the SDK reader, and return the decoded samples + metadata.
  void roundTrip(const AudioFileWriterConfig& config, const std::string& name,
                 std::vector<float>& decoded, AudioFileMetadata& readMeta) {
    const std::string path = pathFor(name).string();

    ASSERT_EQ(m_writer->open(path, config), SessionGraphError::OK);
    EXPECT_TRUE(m_writer->isOpen());

    size_t written = 0;
    const size_t chunks[] = {1000, 3000, 7000, 13000};
    for (size_t chunk : chunks) {
      auto result = m_writer->writeSamples(m_signal.data() + written * 2, chunk);
      ASSERT_TRUE(result.isOk()) << result.errorMessage;
      EXPECT_EQ(result.value, chunk);
      written += chunk;
    }
    ASSERT_EQ(written, kFrames);
    EXPECT_EQ(m_writer->getFramesWritten(), static_cast<int64_t>(kFrames));

    AudioFileMetadata writeMeta = m_writer->metadata();
    EXPECT_EQ(writeMeta.format, config.format);
    EXPECT_EQ(writeMeta.sample_rate, config.sample_rate);
    EXPECT_EQ(writeMeta.num_channels, config.num_channels);
    EXPECT_EQ(writeMeta.duration_samples, static_cast<int64_t>(kFrames));

    ASSERT_EQ(m_writer->close(), SessionGraphError::OK);
    EXPECT_FALSE(m_writer->isOpen());
    EXPECT_EQ(m_writer->close(), SessionGraphError::OK) << "close must be idempotent";

    ASSERT_TRUE(readBack(pathFor(name), readMeta, decoded));
    ASSERT_EQ(decoded.size(), kFrames * 2);
  }
};

} // namespace

// ---------------------------------------------------------------------------
// Round trips through the SDK reader
// ---------------------------------------------------------------------------

TEST_F(AudioFileWriterRoundTripTest, WavFloat32RoundTripIsBitExact) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_format = AudioSampleFormat::Float32;

  std::vector<float> decoded;
  AudioFileMetadata meta;
  roundTrip(config, "rt_float32.wav", decoded, meta);

  EXPECT_EQ(meta.format, AudioFileFormat::WAV);
  EXPECT_EQ(meta.sample_rate, kSampleRate);
  EXPECT_EQ(meta.num_channels, 2u);
  EXPECT_EQ(meta.duration_samples, static_cast<int64_t>(kFrames));
  EXPECT_EQ(meta.bit_depth, 32u);

  // Float in, float container, float out: bit-exact.
  EXPECT_EQ(Fnv1a64(decoded), Fnv1a64(m_signal)) << "float32 WAV round-trip must be bit-exact";
}

TEST_F(AudioFileWriterRoundTripTest, WavInt16RoundTripWithinOneLsb) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_format = AudioSampleFormat::Int16;

  std::vector<float> decoded;
  AudioFileMetadata meta;
  roundTrip(config, "rt_int16.wav", decoded, meta);

  EXPECT_EQ(meta.bit_depth, 16u);
  EXPECT_LT(maxAbsDiff(decoded, m_signal), 1.5f / 32768.0f)
      << "int16 quantization error exceeded one LSB";
}

TEST_F(AudioFileWriterRoundTripTest, AiffInt24RoundTripWithinOneLsb) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::AIFF;
  config.sample_format = AudioSampleFormat::Int24;

  std::vector<float> decoded;
  AudioFileMetadata meta;
  roundTrip(config, "rt_int24.aiff", decoded, meta);

  EXPECT_EQ(meta.format, AudioFileFormat::AIFF);
  EXPECT_EQ(meta.bit_depth, 24u);
  EXPECT_LT(maxAbsDiff(decoded, m_signal), 1.5f / 8388608.0f)
      << "int24 quantization error exceeded one LSB";
}

TEST_F(AudioFileWriterRoundTripTest, AiffFloat32RoundTripIsBitExact) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::AIFF;
  config.sample_format = AudioSampleFormat::Float32;

  std::vector<float> decoded;
  AudioFileMetadata meta;
  roundTrip(config, "rt_float32.aiff", decoded, meta);

  EXPECT_EQ(meta.format, AudioFileFormat::AIFF);
  EXPECT_EQ(meta.duration_samples, static_cast<int64_t>(kFrames));
  EXPECT_EQ(Fnv1a64(decoded), Fnv1a64(m_signal)) << "float32 AIFF round-trip must be bit-exact";
}

TEST_F(AudioFileWriterRoundTripTest, FlacInt16RoundTripIsLossless) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::FLAC;
  config.sample_format = AudioSampleFormat::Int16;

  std::vector<float> decoded;
  AudioFileMetadata meta;
  roundTrip(config, "rt_flac16.flac", decoded, meta);

  EXPECT_EQ(meta.format, AudioFileFormat::FLAC);
  EXPECT_EQ(meta.duration_samples, static_cast<int64_t>(kFrames));
  // FLAC is lossless over the quantized integers: same tolerance as int16 PCM.
  EXPECT_LT(maxAbsDiff(decoded, m_signal), 1.5f / 32768.0f);
}

TEST_F(AudioFileWriterRoundTripTest,
       IntegerRoundTripIsSampleExactForEveryContainerAndChannelCount) {
  // 4097 frames: one full FLAC block plus a one-frame remainder.
  for (const FormatCase& c : kAllCases) {
    if (c.sample_format == AudioSampleFormat::Float32)
      continue;
    const uint32_t bits = bitsOf(c.sample_format);
    for (uint16_t channels = 1; channels <= 8; ++channels) {
      SCOPED_TRACE(std::string(c.name) + " ch=" + std::to_string(channels));
      const auto input = gridSignal(bits, channels, 4097);
      const auto path = pathFor(std::string("exact_") + c.name + std::to_string(channels) +
                                extensionOf(c.format));
      ASSERT_TRUE(writeFile(path, configFor(c, channels), input));

      AudioFileMetadata meta;
      std::vector<float> decoded;
      ASSERT_TRUE(readBack(path, meta, decoded));
      EXPECT_EQ(meta.num_channels, channels);
      EXPECT_EQ(meta.duration_samples, 4097);
      EXPECT_EQ(decoded, input);
      std::filesystem::remove(path);
    }
  }
}

TEST_F(AudioFileWriterRoundTripTest, IntegerEncodingsSaturateAtAndBeyondFullScale) {
  const std::vector<float> input = {0.0f,
                                    1.0f,
                                    -1.0f,
                                    1.5f,
                                    -1.5f,
                                    100.0f,
                                    -100.0f,
                                    1e30f,
                                    -1e30f,
                                    std::numeric_limits<float>::infinity(),
                                    -std::numeric_limits<float>::infinity(),
                                    0.5f};
  for (const FormatCase& c : kAllCases) {
    if (c.sample_format == AudioSampleFormat::Float32)
      continue;
    const uint32_t bits = bitsOf(c.sample_format);
    SCOPED_TRACE(c.name);
    const auto path = pathFor(std::string("sat_") + c.name + extensionOf(c.format));
    ASSERT_TRUE(writeFile(path, configFor(c, 1), input));
    AudioFileMetadata meta;
    std::vector<float> decoded;
    ASSERT_TRUE(readBack(path, meta, decoded));
    ASSERT_EQ(decoded.size(), input.size());
    for (size_t i = 0; i < input.size(); ++i)
      EXPECT_EQ(decoded[i], gridValue(expectedInt(input[i], bits), bits)) << "sample " << i;
    // Full scale: +1.0 and beyond sit one step below +1; -1.0 and beyond sit at -1.
    EXPECT_EQ(decoded[1], decoded[3]);
    EXPECT_EQ(decoded[2], -1.0f);
    EXPECT_GT(decoded[1], 0.9999f);
    EXPECT_LT(decoded[1], 1.0f);
    std::filesystem::remove(path);
  }
}

TEST_F(AudioFileWriterRoundTripTest, Float32RoundTripIsExactForEveryChannelCount) {
  for (const FormatCase& c : kAllCases) {
    if (c.sample_format != AudioSampleFormat::Float32)
      continue;
    for (uint16_t channels = 1; channels <= 8; ++channels) {
      SCOPED_TRACE(std::string(c.name) + " ch=" + std::to_string(channels));
      std::vector<float> input = noiseSignal(size_t{channels} * 1001);
      input[0] = 1.5f; // float containers keep out-of-range values
      input[1] = -3.25f;
      const auto path =
          pathFor(std::string("f32_") + c.name + std::to_string(channels) + extensionOf(c.format));
      ASSERT_TRUE(writeFile(path, configFor(c, channels), input));
      AudioFileMetadata meta;
      std::vector<float> decoded;
      ASSERT_TRUE(readBack(path, meta, decoded));
      EXPECT_EQ(Fnv1a64(decoded), Fnv1a64(input));
      std::filesystem::remove(path);
    }
  }
}

TEST_F(AudioFileWriterRoundTripTest, SingleFrameFilesRoundTrip) {
  // (Empty files are covered at byte level; readers may refuse to open them.)
  for (const FormatCase& c : kAllCases) {
    SCOPED_TRACE(c.name);
    const uint32_t bits = bitsOf(c.sample_format);
    const std::vector<float> input = bits == 32 ? noiseSignal(2) : gridSignal(bits, 2, 1);
    const auto path = pathFor(std::string("tiny_") + c.name + extensionOf(c.format));
    ASSERT_TRUE(writeFile(path, configFor(c, 2), input));
    AudioFileMetadata meta;
    std::vector<float> decoded;
    ASSERT_TRUE(readBack(path, meta, decoded));
    EXPECT_EQ(meta.duration_samples, 1);
    EXPECT_EQ(meta.num_channels, 2u);
    EXPECT_EQ(decoded, input);
    std::filesystem::remove(path);
  }
}

TEST_F(AudioFileWriterRoundTripTest, FlacBlockRemaindersAndSignalShapesDecodeExactly) {
  // Block boundaries (4096), partial last blocks, and signals that steer the
  // encoder through constant, fixed-predictor, verbatim and escape-coded subframes.
  const size_t frame_counts[] = {4095, 4096, 4097, 8191, 8192, 10000};
  for (uint32_t bits : {16u, 24u}) {
    const FormatCase& c = bits == 16 ? kAllCases[6] : kAllCases[7];
    const int64_t high = (int64_t{1} << (bits - 1)) - 1;
    const int64_t low = -(int64_t{1} << (bits - 1));
    for (size_t frames : frame_counts) {
      for (uint16_t channels : {uint16_t{1}, uint16_t{2}, uint16_t{8}}) {
        std::vector<float> silence(frames * channels, 0.0f);
        std::vector<float> square(frames * channels);
        std::vector<float> tone(frames * channels);
        for (size_t f = 0; f < frames; ++f) {
          for (size_t ch = 0; ch < channels; ++ch) {
            square[f * channels + ch] = gridValue(((f / 37 + ch) % 2) != 0 ? high : low, bits);
            tone[f * channels + ch] = gridValue(
                std::llround(std::sin(0.03 * static_cast<double>(f) + static_cast<double>(ch)) *
                             static_cast<double>(high) * 0.9),
                bits);
          }
        }
        const std::pair<const char*, const std::vector<float>*> shapes[] = {
            {"silence", &silence},
            {"square", &square},
            {"tone", &tone},
            {"noise", nullptr},
        };
        const auto noise = gridSignal(bits, channels, frames, 5);
        for (const auto& [shape_name, signal] : shapes) {
          const std::vector<float>& input = signal ? *signal : noise;
          SCOPED_TRACE(std::string(shape_name) + " bits=" + std::to_string(bits) +
                       " frames=" + std::to_string(frames) + " ch=" + std::to_string(channels));
          const auto path = pathFor("flac_shapes.flac");
          ASSERT_TRUE(writeFile(path, configFor(c, channels), input));
          AudioFileMetadata meta;
          std::vector<float> decoded;
          ASSERT_TRUE(readBack(path, meta, decoded));
          EXPECT_EQ(meta.duration_samples, static_cast<int64_t>(frames));
          EXPECT_EQ(decoded, input);
        }
      }
    }
  }
}

TEST_F(AudioFileWriterRoundTripTest, FlacRoundTripsAtEveryFrameHeaderSampleRateForm) {
  // Table codes (44100), kHz (12000), Hz (44101), tens of Hz (256000, 100010),
  // and rates the frame header cannot carry (655349, 65537), which come from STREAMINFO.
  const uint32_t rates[] = {8000,   44100, 48000, 96000, 192000, 12000,  44101, 100000, 256000,
                            100010, 65535, 65536, 65537, 655349, 655350, 1,     7};
  const auto input = gridSignal(16, 2, 5000);
  for (uint32_t rate : rates) {
    SCOPED_TRACE("rate=" + std::to_string(rate));
    const auto path = pathFor("rates.flac");
    ASSERT_TRUE(writeFile(path, configFor(kAllCases[6], 2, rate), input));
    AudioFileMetadata meta;
    std::vector<float> decoded;
    ASSERT_TRUE(readBack(path, meta, decoded));
    EXPECT_EQ(meta.sample_rate, rate);
    EXPECT_EQ(decoded, input);
  }
}

TEST_F(AudioFileWriterRoundTripTest, WavAndAiffCarryTheConfiguredSampleRate) {
  const uint32_t rates[] = {1, 8000, 44100, 48000, 96000, 192000, 655350, 1000000, 536870911};
  const auto input = gridSignal(16, 2, 64);
  for (const FormatCase& c : {kAllCases[0], kAllCases[3], kAllCases[2], kAllCases[5]}) {
    for (uint32_t rate : rates) {
      SCOPED_TRACE(std::string(c.name) + " rate=" + std::to_string(rate));
      const auto path = pathFor(std::string("rate") + extensionOf(c.format));
      const auto signal = c.sample_format == AudioSampleFormat::Float32 ? noiseSignal(128) : input;
      ASSERT_TRUE(writeFile(path, configFor(c, 2, rate), signal));
      AudioFileMetadata meta;
      std::vector<float> decoded;
      ASSERT_TRUE(readBack(path, meta, decoded));
      EXPECT_EQ(meta.sample_rate, rate);
    }
  }
}

// ---------------------------------------------------------------------------
// Contract: errors and state
// ---------------------------------------------------------------------------

TEST_F(AudioFileWriterTest, FlacRejectsFloat32) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::FLAC;
  config.sample_format = AudioSampleFormat::Float32;

  EXPECT_EQ(m_writer->open(pathFor("bad.flac").string(), config),
            SessionGraphError::InvalidParameter)
      << "FLAC is integer-only; Float32 must be rejected at open";
  EXPECT_FALSE(m_writer->isOpen());
}

TEST_F(AudioFileWriterTest, UnsupportedContainerIsRejected) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::MP3;
  EXPECT_EQ(m_writer->open(pathFor("bad.mp3").string(), config), SessionGraphError::NotSupported);

  config.format = AudioFileFormat::OGG;
  EXPECT_EQ(m_writer->open(pathFor("bad.ogg").string(), config), SessionGraphError::NotSupported);
}

TEST_F(AudioFileWriterTest, InvalidConfigsAreRejected) {
  AudioFileWriterConfig config;
  config.sample_rate = 0;
  EXPECT_EQ(m_writer->open(pathFor("bad_rate.wav").string(), config),
            SessionGraphError::InvalidParameter);

  config = AudioFileWriterConfig{};
  config.num_channels = 0;
  EXPECT_EQ(m_writer->open(pathFor("bad_ch.wav").string(), config),
            SessionGraphError::InvalidParameter);

  EXPECT_EQ(m_writer->open("", AudioFileWriterConfig{}), SessionGraphError::InvalidParameter);
}

TEST_F(AudioFileWriterTest, WriteBeforeOpenReturnsNotReady) {
  float dummy[2] = {0.0f, 0.0f};
  auto result = m_writer->writeSamples(dummy, 1);
  EXPECT_EQ(result.error, SessionGraphError::NotReady);
  EXPECT_EQ(m_writer->getFramesWritten(), 0);
}

TEST_F(AudioFileWriterTest, NullBufferIsRejectedAndEmptyWriteIsAccepted) {
  ASSERT_EQ(m_writer->open(pathFor("null.wav").string(), configFor(kAllCases[0])),
            SessionGraphError::OK);
  const auto bad = m_writer->writeSamples(nullptr, 4);
  EXPECT_EQ(bad.error, SessionGraphError::InvalidParameter);
  EXPECT_EQ(bad.value, 0u);
  const auto empty = m_writer->writeSamples(nullptr, 0);
  EXPECT_TRUE(empty.isOk());
  EXPECT_EQ(empty.value, 0u);
  EXPECT_EQ(m_writer->getFramesWritten(), 0);
}

TEST_F(AudioFileWriterTest, UncreatableDestinationIsInternalError) {
  EXPECT_EQ(m_writer->open(pathFor("no-such-dir/out.wav").string(), configFor(kAllCases[0])),
            SessionGraphError::InternalError);
  EXPECT_FALSE(m_writer->isOpen());
}

TEST_F(AudioFileWriterTest, OpenClosesThePreviousFileWithItsHeaderFinished) {
  const auto first = pathFor("first.wav");
  const auto second = pathFor("second.flac");
  ASSERT_EQ(m_writer->open(first.string(), configFor(kAllCases[0])), SessionGraphError::OK);
  const auto input = gridSignal(16, 2, 100);
  ASSERT_TRUE(m_writer->writeSamples(input.data(), 100).isOk());
  ASSERT_EQ(m_writer->open(second.string(), configFor(kAllCases[6])), SessionGraphError::OK);
  EXPECT_EQ(m_writer->getFramesWritten(), 0) << "a new file starts at zero frames";
  EXPECT_EQ(m_writer->metadata().format, AudioFileFormat::FLAC);

  const PcmFile wav = parsePcmFile(readFile(first));
  EXPECT_EQ(wav.frames, 100u);
  EXPECT_EQ(wav.data.size(), 400u);
  ASSERT_EQ(m_writer->close(), SessionGraphError::OK);
}

TEST_F(AudioFileWriterTest, MetadataDescribesTheFileAndSurvivesClose) {
  for (const FormatCase& c : kAllCases) {
    SCOPED_TRACE(c.name);
    const uint32_t bits = bitsOf(c.sample_format);
    ASSERT_EQ(
        m_writer->open(pathFor(std::string("meta_") + c.name).string(), configFor(c, 3, 44100)),
        SessionGraphError::OK);
    const auto input = bits == 32 ? noiseSignal(30) : gridSignal(bits, 3, 10);
    ASSERT_TRUE(m_writer->writeSamples(input.data(), 10).isOk());
    ASSERT_EQ(m_writer->close(), SessionGraphError::OK);
    const AudioFileMetadata meta = m_writer->metadata();
    EXPECT_EQ(meta.format, c.format);
    EXPECT_EQ(meta.sample_rate, 44100u);
    EXPECT_EQ(meta.num_channels, 3u);
    EXPECT_EQ(meta.bit_depth, bits);
    EXPECT_EQ(meta.duration_samples, 10);
    EXPECT_EQ(meta.codec, c.format == AudioFileFormat::FLAC
                              ? "FLAC"
                              : (c.sample_format == AudioSampleFormat::Float32 ? "Float" : "PCM"));
  }
}

TEST_F(AudioFileWriterTest, NonAsciiPathsAreCreated) {
  const std::filesystem::path unicode_name(std::u8string(u8"запись-录音-\U0001F3B5.wav"));
  const auto path = m_tempDir / unicode_name;
  const auto utf8 = path.u8string();
  ASSERT_EQ(m_writer->open(std::string(utf8.begin(), utf8.end()), configFor(kAllCases[0])),
            SessionGraphError::OK);
  const auto input = gridSignal(16, 2, 10);
  ASSERT_TRUE(m_writer->writeSamples(input.data(), 10).isOk());
  ASSERT_EQ(m_writer->close(), SessionGraphError::OK);
  ASSERT_TRUE(std::filesystem::exists(path));
  EXPECT_EQ(parsePcmFile(readFile(path)).frames, 10u);
}

// ---------------------------------------------------------------------------
// Container layout and quantization (byte level, every build)
// ---------------------------------------------------------------------------

TEST_F(AudioFileWriterTest, WavInt16LayoutMatchesLibsndfileBytes) {
  const std::vector<float> input = {0.5f, -0.5f, 1.0f, -1.0f, 2.0f, -2.0f, 0.0f, 0.25f};
  ASSERT_TRUE(writeFile(pathFor("golden.wav"), configFor(kAllCases[0], 2, 8000), input));
  const Bytes expected = {0x52, 0x49, 0x46, 0x46, 0x34, 0x00, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45,
                          0x66, 0x6d, 0x74, 0x20, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00,
                          0x40, 0x1f, 0x00, 0x00, 0x00, 0x7d, 0x00, 0x00, 0x04, 0x00, 0x10, 0x00,
                          0x64, 0x61, 0x74, 0x61, 0x10, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0xc0,
                          0xff, 0x7f, 0x00, 0x80, 0xff, 0x7f, 0x00, 0x80, 0x00, 0x00, 0x00, 0x20};
  EXPECT_EQ(readFile(pathFor("golden.wav")), expected);
}

TEST_F(AudioFileWriterTest, WavFloat32LayoutMatchesLibsndfileBytes) {
  // Float WAV carries `fact` and a zero `PAD ` chunk (8 + 8 * channels bytes) ahead
  // of `data`, with no timestamp.
  const std::vector<float> input = {0.25f, -1.5f, 0.0f};
  ASSERT_TRUE(writeFile(pathFor("golden_f.wav"), configFor(kAllCases[2], 1, 44100), input));
  const Bytes expected = {0x52, 0x49, 0x46, 0x46, 0x54, 0x00, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45,
                          0x66, 0x6d, 0x74, 0x20, 0x10, 0x00, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00,
                          0x44, 0xac, 0x00, 0x00, 0x10, 0xb1, 0x02, 0x00, 0x04, 0x00, 0x20, 0x00,
                          0x66, 0x61, 0x63, 0x74, 0x04, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
                          0x50, 0x41, 0x44, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                          0x64, 0x61, 0x74, 0x61, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3e,
                          0x00, 0x00, 0xc0, 0xbf, 0x00, 0x00, 0x00, 0x00};
  EXPECT_EQ(readFile(pathFor("golden_f.wav")), expected);
}

TEST_F(AudioFileWriterTest, AiffInt24LayoutMatchesLibsndfileBytes) {
  // Odd payload (3 x 3 bytes): one pad byte, which the SSND size counts.
  const std::vector<float> input = {0.5f, -1.0f, 0.25f};
  ASSERT_TRUE(writeFile(pathFor("golden.aiff"), configFor(kAllCases[4], 1, 48000), input));
  const Bytes expected = {0x46, 0x4f, 0x52, 0x4d, 0x00, 0x00, 0x00, 0x38, 0x41, 0x49, 0x46,
                          0x46, 0x43, 0x4f, 0x4d, 0x4d, 0x00, 0x00, 0x00, 0x12, 0x00, 0x01,
                          0x00, 0x00, 0x00, 0x03, 0x00, 0x18, 0x40, 0x0e, 0xbb, 0x80, 0x00,
                          0x00, 0x00, 0x00, 0x00, 0x00, 0x53, 0x53, 0x4e, 0x44, 0x00, 0x00,
                          0x00, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
                          0x00, 0x00, 0x80, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00};
  EXPECT_EQ(readFile(pathFor("golden.aiff")), expected);
}

TEST_F(AudioFileWriterTest, AiffFloat32IsAiffCWithFl32Compression) {
  const std::vector<float> input = {0.5f, -0.5f, 1.0f, -1.5f, 0.0f, 0.25f, -0.25f, 0.125f};
  ASSERT_TRUE(writeFile(pathFor("golden_f.aiff"), configFor(kAllCases[5], 2, 96000), input));
  const Bytes expected = {
      0x46, 0x4f, 0x52, 0x4d, 0x00, 0x00, 0x00, 0x60, 0x41, 0x49, 0x46, 0x43, 0x46, 0x56, 0x45,
      0x52, 0x00, 0x00, 0x00, 0x04, 0xa2, 0x80, 0x51, 0x40, 0x43, 0x4f, 0x4d, 0x4d, 0x00, 0x00,
      0x00, 0x18, 0x00, 0x02, 0x00, 0x00, 0x00, 0x04, 0x00, 0x20, 0x40, 0x0f, 0xbb, 0x80, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x4c, 0x33, 0x32, 0x00, 0x00, 0x53, 0x53, 0x4e, 0x44,
      0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x00, 0x00,
      0x00, 0xbf, 0x00, 0x00, 0x00, 0x3f, 0x80, 0x00, 0x00, 0xbf, 0xc0, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x3e, 0x80, 0x00, 0x00, 0xbe, 0x80, 0x00, 0x00, 0x3e, 0x00, 0x00, 0x00};
  EXPECT_EQ(readFile(pathFor("golden_f.aiff")), expected);
}

TEST_F(AudioFileWriterTest, AiffSampleRateIsAValidExtendedFloat) {
  // 80-bit extended precision: 16383 + floor(log2(rate)) in the exponent, the rate
  // shifted so its top bit is the explicit integer bit. Includes rates at and above
  // 2^30, where libsndfile 1.2.2 wrote an all-zero mantissa.
  const struct {
    uint32_t rate;
    uint32_t exponent;
    uint64_t mantissa;
  } cases[] = {{1, 0x3FFF, 0x8000000000000000ull},
               {44100, 0x400E, 0xAC44000000000000ull},
               {48000, 0x400E, 0xBB80000000000000ull},
               {1073741824u, 0x401D, 0x8000000000000000ull},
               {2147483647u, 0x401D, 0xFFFFFFFE00000000ull}};
  for (const auto& c : cases) {
    SCOPED_TRACE(c.rate);
    ASSERT_TRUE(writeFile(pathFor("rate.aiff"), configFor(kAllCases[3], 1, c.rate), {}));
    const Bytes file = readFile(pathFor("rate.aiff"));
    const Chunk comm = chunkNamed(listChunks(file, true), "COMM");
    EXPECT_EQ(be(file, comm.payload + 8, 2), c.exponent);
    const uint64_t mantissa =
        (uint64_t{be(file, comm.payload + 10, 4)} << 32) | be(file, comm.payload + 14, 4);
    EXPECT_EQ(mantissa, c.mantissa);
  }
}

TEST_F(AudioFileWriterTest, ChunkSizesDescribeTheFile) {
  for (const FormatCase& c : kAllCases) {
    if (c.format == AudioFileFormat::FLAC)
      continue;
    for (uint16_t channels : {uint16_t{1}, uint16_t{2}, uint16_t{3}, uint16_t{8}, uint16_t{1024}}) {
      for (size_t frames : {size_t{0}, size_t{1}, size_t{5}}) {
        SCOPED_TRACE(std::string(c.name) + " ch=" + std::to_string(channels) +
                     " frames=" + std::to_string(frames));
        const uint32_t bits = bitsOf(c.sample_format);
        const auto input =
            bits == 32 ? noiseSignal(frames * channels) : gridSignal(bits, channels, frames);
        const auto path = pathFor("sizes");
        ASSERT_TRUE(writeFile(path, configFor(c, channels), input));
        const Bytes file = readFile(path);
        const bool wav = c.format == AudioFileFormat::WAV;
        const uint32_t container_size = wav ? le(file, 4, 4) : be(file, 4, 4);
        EXPECT_EQ(container_size, file.size() - 8);
        EXPECT_EQ(file.size() % 2, 0u) << "chunks end on even offsets";

        const auto chunks = listChunks(file, !wav);
        const size_t payload_bytes = frames * channels * (bits / 8);
        if (wav) {
          const bool is_float = c.sample_format == AudioSampleFormat::Float32;
          const std::vector<std::string> expected_ids =
              is_float ? std::vector<std::string>{"fmt ", "fact", "PAD ", "data"}
                       : std::vector<std::string>{"fmt ", "data"};
          std::vector<std::string> ids;
          for (const Chunk& chunk : chunks)
            ids.push_back(chunk.id);
          EXPECT_EQ(ids, expected_ids);
          EXPECT_EQ(chunkNamed(chunks, "data").size, payload_bytes);
          EXPECT_EQ(le(file, chunkNamed(chunks, "fmt ").payload + 12, 2), channels * (bits / 8));
        } else {
          EXPECT_EQ(be(file, chunkNamed(chunks, "COMM").payload + 2, 4), frames);
          EXPECT_EQ(chunkNamed(chunks, "SSND").size, payload_bytes + (payload_bytes & 1u) + 8);
        }
        const PcmFile parsed = parsePcmFile(file);
        EXPECT_EQ(parsed.frames, frames);
        EXPECT_EQ(parsed.channels, channels);
        EXPECT_EQ(parsed.bits, bits);
      }
    }
  }
}

TEST_F(AudioFileWriterTest, IntegerQuantizationSaturatesAndMapsNaNToZero) {
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  const std::vector<float> input = {
      0.0f,        1.0f, -1.0f, 1.5f, -1.5f, 1e30f,           -1e30f,           inf,
      -inf,        nan,  -nan,  0.5f, -0.5f, 1.0f / 32768.0f, -1.0f / 32768.0f, 0.99996948f,
      -0.99996948f};
  for (const FormatCase& c : kAllCases) {
    if (c.sample_format == AudioSampleFormat::Float32 || c.format == AudioFileFormat::FLAC)
      continue;
    SCOPED_TRACE(c.name);
    const uint32_t bits = bitsOf(c.sample_format);
    ASSERT_TRUE(writeFile(pathFor("quant"), configFor(c, 1), input));
    const PcmFile file = parsePcmFile(readFile(pathFor("quant")));
    const auto samples = decodeSamples(file, c.format == AudioFileFormat::AIFF);
    ASSERT_EQ(samples.size(), input.size());
    for (size_t i = 0; i < input.size(); ++i)
      EXPECT_EQ(samples[i], expectedInt(input[i], bits)) << "input " << input[i];
    EXPECT_EQ(samples[1], (int64_t{1} << (bits - 1)) - 1);
    EXPECT_EQ(samples[2], -(int64_t{1} << (bits - 1)));
    EXPECT_EQ(samples[9], 0) << "NaN encodes as zero";
  }
}

TEST_F(AudioFileWriterTest, Float32StoresInputBitsUnchanged) {
  const std::vector<float> input = {
      0.0f,
      -0.0f,
      1.5f,
      -3.0e30f,
      std::numeric_limits<float>::denorm_min(),
      std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity(),
      std::bit_cast<float>(uint32_t{0x7FC01234u}), // NaN with a payload
      std::bit_cast<float>(uint32_t{0xFFA00001u}), // signalling NaN, sign set
  };
  for (const FormatCase& c : {kAllCases[2], kAllCases[5]}) {
    SCOPED_TRACE(c.name);
    ASSERT_TRUE(writeFile(pathFor("bits"), configFor(c, 1), input));
    const PcmFile file = parsePcmFile(readFile(pathFor("bits")));
    const auto samples = decodeSamples(file, c.format == AudioFileFormat::AIFF);
    ASSERT_EQ(samples.size(), input.size());
    for (size_t i = 0; i < input.size(); ++i)
      EXPECT_EQ(static_cast<uint32_t>(samples[i]), std::bit_cast<uint32_t>(input[i])) << i;
  }
}

TEST_F(AudioFileWriterTest, FileBytesDoNotDependOnHowTheWritesAreSplit) {
  // Block-aligned and unaligned splits, including single frames and sizes that
  // straddle the FLAC block and the PCM staging buffer.
  const std::vector<size_t> splits[] = {{1}, {2, 3, 5, 7}, {4096}, {4095, 4097, 1}, {70000}, {}};
  for (const FormatCase& c : kAllCases) {
    SCOPED_TRACE(c.name);
    const uint32_t bits = bitsOf(c.sample_format);
    const auto input = bits == 32 ? noiseSignal(2 * 9000) : gridSignal(bits, 2, 9000);
    ASSERT_TRUE(writeFile(pathFor("whole"), configFor(c, 2), input));
    const Bytes whole = readFile(pathFor("whole"));
    for (const auto& split : splits) {
      ASSERT_TRUE(writeFile(pathFor("split"), configFor(c, 2), input, split));
      EXPECT_EQ(readFile(pathFor("split")), whole)
          << "first split size " << (split.empty() ? 0 : split[0]);
    }
  }
}

TEST_F(AudioFileWriterTest, RepeatedWritesAreByteIdentical) {
  // Determinism is a contract: the same samples must produce the same file bytes
  // on every run (no timestamps or other volatile bytes in any container).
  for (const FormatCase& c : kAllCases) {
    SCOPED_TRACE(c.name);
    const auto config = configFor(c);
    ASSERT_TRUE(writeFile(pathFor("det_0"), config, m_signal));
    ASSERT_TRUE(writeFile(pathFor("det_1"), config, m_signal));
    EXPECT_EQ(readFile(pathFor("det_0")), readFile(pathFor("det_1")));
  }
}

TEST_F(AudioFileWriterTest, MonoAndHighRateConfigs) {
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_format = AudioSampleFormat::Float32;
  config.num_channels = 1;
  config.sample_rate = 96000;

  const auto mono = GenerateSine(4800, 96000, 1000, 0.5f);
  const auto path = pathFor("mono96k.wav");
  ASSERT_TRUE(writeFile(path, config, mono));

  const Bytes file = readFile(path);
  const auto chunks = listChunks(file, false);
  EXPECT_EQ(le(file, chunkNamed(chunks, "fmt ").payload + 2, 2), 1u);
  EXPECT_EQ(le(file, chunkNamed(chunks, "fmt ").payload + 4, 4), 96000u);
  const PcmFile parsed = parsePcmFile(file);
  EXPECT_EQ(parsed.frames, mono.size());
  std::vector<float> decoded;
  for (int64_t bitsValue : decodeSamples(parsed, false))
    decoded.push_back(std::bit_cast<float>(static_cast<uint32_t>(bitsValue)));
  EXPECT_EQ(Fnv1a64(decoded), Fnv1a64(mono));
}

TEST_F(AudioFileWriterTest, WideChannelCountsAreWritten) {
  // 1024 channels is the largest count preflight accepts for WAV and AIFF.
  for (const FormatCase& c : {kAllCases[0], kAllCases[4], kAllCases[2]}) {
    SCOPED_TRACE(c.name);
    const uint32_t bits = bitsOf(c.sample_format);
    const auto input = bits == 32 ? noiseSignal(1024 * 3) : gridSignal(bits, 1024, 3);
    ASSERT_TRUE(writeFile(pathFor("wide"), configFor(c, 1024), input));
    const PcmFile file = parsePcmFile(readFile(pathFor("wide")));
    EXPECT_EQ(file.channels, 1024u);
    EXPECT_EQ(file.frames, 3u);
  }
}

// ---------------------------------------------------------------------------
// FLAC stream structure (byte level, every build)
// ---------------------------------------------------------------------------

TEST_F(AudioFileWriterTest, FlacStreamInfoCarriesTotalsAndTheMd5OfThePcm) {
  for (uint32_t bits : {16u, 24u}) {
    for (uint16_t channels : {uint16_t{1}, uint16_t{2}, uint16_t{6}}) {
      for (size_t frames : {size_t{0}, size_t{1}, size_t{4096}, size_t{9001}}) {
        SCOPED_TRACE("bits=" + std::to_string(bits) + " ch=" + std::to_string(channels) +
                     " frames=" + std::to_string(frames));
        const FormatCase& c = bits == 16 ? kAllCases[6] : kAllCases[7];
        const auto input = gridSignal(bits, channels, frames);
        ASSERT_TRUE(writeFile(pathFor("info.flac"), configFor(c, channels, 44101), input));
        const Bytes file = readFile(pathFor("info.flac"));
        ASSERT_GE(file.size(), 42u);
        EXPECT_EQ(tagAt(file, 0), "fLaC");
        EXPECT_EQ(file[4], 0x80) << "STREAMINFO is the last metadata block";
        EXPECT_EQ(be(file, 5, 3), 34u);
        EXPECT_EQ(be(file, 8, 2), 4096u);
        EXPECT_EQ(be(file, 10, 2), 4096u);
        const uint64_t packed = (uint64_t{be(file, 18, 4)} << 32) | be(file, 22, 4);
        EXPECT_EQ(packed >> 44, 44101u);
        EXPECT_EQ(((packed >> 41) & 7u) + 1u, channels);
        EXPECT_EQ(((packed >> 36) & 31u) + 1u, bits);
        EXPECT_EQ(packed & ((uint64_t{1} << 36) - 1), frames);

        // MD5 of the unencoded samples: interleaved, little-endian, whole bytes.
        FlacMd5 md5;
        Bytes pcm;
        for (float x : input) {
          const int64_t value = expectedInt(x, bits);
          for (uint32_t b = 0; b < bits / 8; ++b)
            pcm.push_back(static_cast<uint8_t>(static_cast<uint64_t>(value) >> (8 * b)));
        }
        md5.update(pcm.data(), pcm.size());
        const auto digest = md5.digest();
        EXPECT_TRUE(std::equal(digest.begin(), digest.end(), file.begin() + 26));
        if (frames == 0) {
          EXPECT_EQ(file.size(), 42u) << "no frames, only the stream header";
          EXPECT_EQ(be(file, 12, 3), 0u);
          EXPECT_EQ(be(file, 15, 3), 0u);
        } else {
          EXPECT_EQ(be(file, 42, 2) >> 2, 0x3FFEu) << "first frame starts with the sync code";
          EXPECT_GT(be(file, 12, 3), 0u);
          EXPECT_GE(be(file, 15, 3), be(file, 12, 3));
        }
      }
    }
  }
}

TEST_F(AudioFileWriterTest, Md5MatchesTheRfc1321Vectors) {
  const auto hex = [](const std::array<uint8_t, 16>& d) {
    std::string s;
    char buf[3];
    for (uint8_t b : d) {
      std::snprintf(buf, sizeof buf, "%02x", b);
      s += buf;
    }
    return s;
  };
  const auto digestOf = [&](const std::string& text, size_t piece) {
    FlacMd5 md5;
    for (size_t i = 0; i < text.size(); i += piece)
      md5.update(reinterpret_cast<const uint8_t*>(text.data()) + i,
                 std::min(piece, text.size() - i));
    return hex(md5.digest());
  };
  EXPECT_EQ(digestOf("", 1), "d41d8cd98f00b204e9800998ecf8427e");
  EXPECT_EQ(digestOf("abc", 1), "900150983cd24fb0d6963f7d28e17f72");
  EXPECT_EQ(digestOf("message digest", 5), "f96b697d7cb7938d525a2f31aaf161d0");
  const std::string alnum = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  EXPECT_EQ(digestOf(alnum, 7), "d174ab98d277d9f5a5611c2c9f419d9f");
  EXPECT_EQ(digestOf(alnum, 64), "d174ab98d277d9f5a5611c2c9f419d9f");
  std::string eighty;
  for (int i = 0; i < 8; ++i)
    eighty += "1234567890";
  EXPECT_EQ(digestOf(eighty, 13), "57edf4a22be3c955ac49da2e2107b67a");
}

TEST_F(AudioFileWriterTest, FlacCompressesPredictableAudioAndNeverExpandsNoiseBeyondVerbatim) {
  // Silence collapses to constant subframes; a full-scale square wave and a slow
  // ramp are cheap for the fixed predictors; noise falls back to verbatim, so the
  // file stays within the raw PCM size plus per-frame overhead.
  const uint32_t bits = 16;
  const size_t frames = 40000;
  const size_t raw = frames * 2 * 2;
  std::vector<float> silence(frames * 2, 0.0f);
  std::vector<float> ramp(frames * 2);
  for (size_t i = 0; i < frames; ++i)
    ramp[2 * i] = ramp[2 * i + 1] = gridValue(static_cast<int64_t>(i % 20000) - 10000, bits);
  const auto noise = gridSignal(bits, 2, frames, 3);

  ASSERT_TRUE(writeFile(pathFor("silence.flac"), configFor(kAllCases[6]), silence));
  ASSERT_TRUE(writeFile(pathFor("ramp.flac"), configFor(kAllCases[6]), ramp));
  ASSERT_TRUE(writeFile(pathFor("noise.flac"), configFor(kAllCases[6]), noise));
  EXPECT_LT(std::filesystem::file_size(pathFor("silence.flac")), raw / 200);
  EXPECT_LT(std::filesystem::file_size(pathFor("ramp.flac")), raw / 20);
  const size_t blocks = (frames + 4095) / 4096;
  EXPECT_LE(std::filesystem::file_size(pathFor("noise.flac")),
            42 + raw + blocks * (16 + 2 * 1 + 2));
}

// ---------------------------------------------------------------------------
// Container size limit
// ---------------------------------------------------------------------------

TEST_F(AudioFileWriterTest, WritePastTheContainerLimitKeepsTheFileValid) {
  // A 100-byte payload limit stands in for the 4 GiB limit of the 32-bit sizes.
  for (const FormatCase& c : {kAllCases[0], kAllCases[4], kAllCases[2], kAllCases[5]}) {
    SCOPED_TRACE(c.name);
    const uint32_t bits = bitsOf(c.sample_format);
    const uint32_t frame_bytes = 2 * (bits / 8);
    AudioFileWriter writer(100);
    const auto path = pathFor("limit");
    ASSERT_EQ(writer.open(path.string(), configFor(c, 2)), SessionGraphError::OK);
    const size_t fit = 100 / frame_bytes;
    const auto input = bits == 32 ? noiseSignal(2 * (fit + 40)) : gridSignal(bits, 2, fit + 40);

    const auto first = writer.writeSamples(input.data(), fit - 1);
    EXPECT_TRUE(first.isOk());
    const auto over = writer.writeSamples(input.data(), 41);
    EXPECT_EQ(over.error, SessionGraphError::InternalError);
    EXPECT_EQ(over.value, 1u) << "the one frame that still fits is stored";
    EXPECT_FALSE(over.errorMessage.empty());
    EXPECT_EQ(writer.getFramesWritten(), static_cast<int64_t>(fit));
    const auto again = writer.writeSamples(input.data(), 1);
    EXPECT_EQ(again.error, SessionGraphError::InternalError);
    EXPECT_EQ(again.value, 0u);
    EXPECT_EQ(writer.close(), SessionGraphError::OK);

    const PcmFile file = parsePcmFile(readFile(path));
    EXPECT_EQ(file.frames, fit);
    EXPECT_EQ(file.data.size(), fit * frame_bytes);
    const Bytes bytes = readFile(path);
    EXPECT_EQ((c.format == AudioFileFormat::WAV ? le(bytes, 4, 4) : be(bytes, 4, 4)),
              bytes.size() - 8);
  }
}
