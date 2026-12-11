// SPDX-License-Identifier: MIT
// R19: a format added through the internal decoder seam (one decoder and one
// registry row) flows through the reader front end, probeAudioFile,
// ResamplingAudioFileReader, the waveform processor, PreparedClipSource and a
// StreamingClipSource with no format-specific code in any of them.

#include "../support/unique_temp_dir.hpp"

#include "audio_io/decoders/audio_decoder.h"
#include "audio_io/resampling_audio_file_reader.h"

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>
#include <orpheus/audio_file_reader_extended.h>
#include <orpheus/clip_source.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace orpheus;
using orpheus::audio_io::AudioDecoderEntry;
using orpheus::audio_io::AudioFileStream;
using orpheus::audio_io::DecoderOpenMode;
using orpheus::audio_io::IAudioDecoder;

// "Encoded" fake file: magic, rate, channels, raw frames, delay, padding.
constexpr char kMagic[8] = {'T', 'F', 'A', 'K', 'E', 'D', 'E', 'C'};
constexpr size_t kHeaderBytes = 8 + 4 + 2 + 8 + 4 + 4;

struct FakeHeader {
  uint32_t rate = 0;
  uint16_t channels = 0;
  uint64_t raw_frames = 0;
  uint32_t delay = 0;
  uint32_t padding = 0;
};

// Deterministic "decoded" value of raw (untrimmed) frame `raw`, channel `channel`.
float rawSample(int64_t raw, uint16_t channel) {
  const int64_t step = (raw * 7 + static_cast<int64_t>(channel) * 131) % 2000;
  return static_cast<float>(step - 1000) / 1024.0f;
}

void writeFake(const std::filesystem::path& path, const FakeHeader& header) {
  std::vector<uint8_t> bytes(kMagic, kMagic + sizeof(kMagic));
  auto put = [&bytes](uint64_t value, int count) {
    for (int i = 0; i < count; ++i) {
      bytes.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFu));
    }
  };
  put(header.rate, 4);
  put(header.channels, 2);
  put(header.raw_frames, 8);
  put(header.delay, 4);
  put(header.padding, 4);
  std::ofstream(path, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
}

class FakeDecoder final : public IAudioDecoder {
public:
  Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                 DecoderOpenMode) override {
    Result<AudioFileMetadata> result;
    uint8_t bytes[kHeaderBytes] = {};
    if (stream->readAt(0, bytes, sizeof(bytes)) != sizeof(bytes)) {
      result.error = SessionGraphError::InternalError;
      result.errorMessage = std::string(audio_io::kOpenFailedPrefix) + "short fake header";
      return result;
    }
    auto get = [&bytes](size_t offset, int count) {
      uint64_t value = 0;
      for (int i = 0; i < count; ++i) {
        value |= static_cast<uint64_t>(bytes[offset + static_cast<size_t>(i)]) << (8 * i);
      }
      return value;
    };
    header_.rate = static_cast<uint32_t>(get(8, 4));
    header_.channels = static_cast<uint16_t>(get(12, 2));
    header_.raw_frames = get(14, 8);
    header_.delay = static_cast<uint32_t>(get(22, 4));
    header_.padding = static_cast<uint32_t>(get(26, 4));
    duration_ = static_cast<int64_t>(header_.raw_frames) - header_.delay - header_.padding;
    position_ = 0;

    AudioFileMetadata metadata{};
    metadata.format = AudioFileFormat::OGG;
    metadata.sample_rate = header_.rate;
    metadata.num_channels = header_.channels;
    metadata.duration_samples = duration_;
    metadata.bit_depth = 0;
    metadata.codec = "FAKE";
    metadata.is_lossy = true;
    metadata.bit_rate_bps = 96000;
    metadata.leading_trim_frames = header_.delay;
    metadata.trailing_trim_frames = header_.padding;
    metadata.gapless_info_present = true;
    result.value = metadata;
    result.error = SessionGraphError::OK;
    return result;
  }

  Result<size_t> readFrames(float* out, size_t frames) override {
    Result<size_t> result;
    const int64_t available = std::max<int64_t>(0, duration_ - position_);
    const size_t count = std::min<size_t>(frames, static_cast<size_t>(available));
    for (size_t f = 0; f < count; ++f) {
      const int64_t raw = position_ + static_cast<int64_t>(f) + header_.delay;
      for (uint16_t c = 0; c < header_.channels; ++c) {
        out[f * header_.channels + c] = rawSample(raw, c);
      }
    }
    position_ += static_cast<int64_t>(count);
    result.value = count;
    return result;
  }

  SessionGraphError seekFrame(int64_t frame) override {
    position_ = frame;
    return SessionGraphError::OK;
  }

  void close() noexcept override {}

private:
  FakeHeader header_;
  int64_t duration_ = 0;
  int64_t position_ = 0;
};

bool sniffFake(const uint8_t* head, size_t size) noexcept {
  return size >= sizeof(kMagic) && std::memcmp(head, kMagic, sizeof(kMagic)) == 0;
}

std::unique_ptr<IAudioDecoder> createFake() {
  return std::make_unique<FakeDecoder>();
}

AudioDecoderAvailability fakeAvailable() noexcept {
  return AudioDecoderAvailability::Available;
}

constexpr AudioDecoderEntry kFakeEntry{AudioFileFormat::OGG, "Fake", sniffFake, createFake,
                                       fakeAvailable};

// The same PCM, served by a plain in-memory IAudioFileReader: the reference
// each pipeline must match exactly.
class MemoryReader final : public IAudioFileReader {
public:
  explicit MemoryReader(const FakeHeader& header) : header_(header) {}
  Result<AudioFileMetadata> open(const std::string&) override {
    Result<AudioFileMetadata> result;
    result.value.format = AudioFileFormat::OGG;
    result.value.sample_rate = header_.rate;
    result.value.num_channels = header_.channels;
    result.value.duration_samples = duration();
    result.value.bit_depth = 0;
    open_ = true;
    position_ = 0;
    return result;
  }
  Result<size_t> readSamples(float* buffer, size_t frames) override {
    Result<size_t> result;
    const size_t count =
        std::min<size_t>(frames, static_cast<size_t>(std::max<int64_t>(0, duration() - position_)));
    for (size_t f = 0; f < count; ++f) {
      for (uint16_t c = 0; c < header_.channels; ++c) {
        buffer[f * header_.channels + c] =
            rawSample(position_ + static_cast<int64_t>(f) + header_.delay, c);
      }
    }
    position_ += static_cast<int64_t>(count);
    result.value = count;
    return result;
  }
  SessionGraphError seek(int64_t position) override {
    position_ = std::clamp<int64_t>(position, 0, duration());
    return SessionGraphError::OK;
  }
  void close() override {
    open_ = false;
  }
  int64_t getCurrentPosition() const override {
    return position_;
  }
  bool isOpen() const override {
    return open_;
  }

private:
  int64_t duration() const {
    return static_cast<int64_t>(header_.raw_frames) - header_.delay - header_.padding;
  }
  FakeHeader header_;
  int64_t position_ = 0;
  bool open_ = false;
};

class AudioDecoderSeamTest : public ::testing::Test {
protected:
  void SetUp() override {
    audio_io::setAudioDecoderOverrideForTesting(&kFakeEntry);
    // A misleading extension: content, not the name, selects the decoder.
    path_ = (dir_.path() / "fake.wav").string();
    writeFake(path_, header_);
  }
  void TearDown() override {
    audio_io::setAudioDecoderOverrideForTesting(nullptr);
  }

  int64_t duration() const {
    return static_cast<int64_t>(header_.raw_frames) - header_.delay - header_.padding;
  }

  float expected(int64_t frame, uint16_t channel) const {
    return rawSample(frame + header_.delay, channel);
  }

  orpheus::tests::support::UniqueTempDir dir_{"audio_decoder_seam"};
  FakeHeader header_{44100, 2, 140000, 2112, 777};
  std::string path_;
};

TEST_F(AudioDecoderSeamTest, ReaderFrontEndOpensReadsAndSeeksTheFakeFormat) {
  auto reader = createAudioFileReader();
  ASSERT_NE(reader, nullptr);
  const auto opened = reader->open(path_);
  ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
  EXPECT_EQ(opened.value.format, AudioFileFormat::OGG);
  EXPECT_EQ(opened.value.duration_samples, duration());
  EXPECT_TRUE(opened.value.is_lossy);
  EXPECT_EQ(opened.value.leading_trim_frames, header_.delay);
  EXPECT_EQ(opened.value.trailing_trim_frames, header_.padding);
  EXPECT_TRUE(opened.value.gapless_info_present);
  EXPECT_EQ(opened.value.file_hash_sha256.size(), 64u);

  std::vector<float> buffer(1000 * header_.channels);
  ASSERT_EQ(reader->seek(54321), SessionGraphError::OK);
  EXPECT_EQ(reader->getCurrentPosition(), 54321);
  const auto read = reader->readSamples(buffer.data(), 1000);
  ASSERT_TRUE(read.isOk());
  ASSERT_EQ(read.value, 1000u);
  EXPECT_EQ(reader->getCurrentPosition(), 55321);
  for (size_t f = 0; f < 1000; ++f) {
    for (uint16_t c = 0; c < header_.channels; ++c) {
      ASSERT_EQ(buffer[f * header_.channels + c], expected(54321 + static_cast<int64_t>(f), c));
    }
  }

  // Seek clamps to [0, duration]; reading at the end yields nothing.
  ASSERT_EQ(reader->seek(duration() + 50), SessionGraphError::OK);
  EXPECT_EQ(reader->getCurrentPosition(), duration());
  EXPECT_EQ(reader->readSamples(buffer.data(), 10).value, 0u);

  // Backward window ending at the last frame restores the position.
  ASSERT_EQ(reader->seek(10), SessionGraphError::OK);
  const auto window = reader->readSamplesEndingAt(duration() - 1, buffer.data(), 4);
  ASSERT_TRUE(window.isOk());
  ASSERT_EQ(window.value, 4u);
  EXPECT_EQ(buffer[0], expected(duration() - 4, 0));
  EXPECT_EQ(reader->getCurrentPosition(), 10);
}

TEST_F(AudioDecoderSeamTest, ProbeReportsTheSameMetadataWithoutHash) {
  const auto probed = probeAudioFile(path_);
  ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
  EXPECT_EQ(probed.value.duration_samples, duration());
  EXPECT_EQ(probed.value.sample_rate, header_.rate);
  EXPECT_EQ(probed.value.num_channels, header_.channels);
  EXPECT_TRUE(probed.value.is_lossy);
  EXPECT_TRUE(probed.value.file_hash_sha256.empty());
}

TEST_F(AudioDecoderSeamTest, ResamplingReaderMatchesTheSamePcmFromMemory) {
  ResamplingAudioFileReader fromFile(std::shared_ptr<IAudioFileReader>(createAudioFileReader()),
                                     48000);
  ResamplingAudioFileReader fromMemory(std::make_shared<MemoryReader>(header_), 48000);
  const auto a = fromFile.open(path_);
  const auto b = fromMemory.open("memory");
  ASSERT_TRUE(a.isOk()) << a.errorMessage;
  ASSERT_TRUE(b.isOk());
  ASSERT_EQ(a.value.duration_samples, b.value.duration_samples);
  ASSERT_EQ(a.value.sample_rate, 48000u);

  for (const int64_t position : {int64_t{0}, int64_t{70001}}) {
    ASSERT_EQ(fromFile.seek(position), SessionGraphError::OK);
    ASSERT_EQ(fromMemory.seek(position), SessionGraphError::OK);
    std::vector<float> x(4096 * header_.channels);
    std::vector<float> y(4096 * header_.channels);
    const auto rx = fromFile.readSamples(x.data(), 4096);
    const auto ry = fromMemory.readSamples(y.data(), 4096);
    ASSERT_TRUE(rx.isOk());
    ASSERT_EQ(rx.value, ry.value);
    EXPECT_EQ(x, y);
  }
}

TEST_F(AudioDecoderSeamTest, WaveformProcessorSeesTheDecodedPcm) {
  auto reader = createAudioFileReaderExtended();
  const auto opened = reader->open(path_);
  ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
  for (uint16_t c = 0; c < header_.channels; ++c) {
    float peak = 0.0f;
    for (int64_t f = 0; f < duration(); ++f) {
      peak = std::max(peak, std::fabs(expected(f, c)));
    }
    EXPECT_EQ(reader->getPeakLevel(c), peak);
  }
}

TEST_F(AudioDecoderSeamTest, PreparedAndStreamingClipSourcesServeTheTrimmedPcm) {
  auto preparedReader = createAudioFileReader();
  ASSERT_TRUE(preparedReader->open(path_).isOk());
  auto prepared = PreparedClipSource::decode(*preparedReader, header_.channels, duration());
  ASSERT_NE(prepared, nullptr);

  std::shared_ptr<IAudioFileReader> streamingReader(createAudioFileReader());
  ASSERT_TRUE(streamingReader->open(path_).isOk());
  StreamingClipSource streaming(streamingReader, header_.channels, duration());

  // A window that crosses the first page boundary.
  const int64_t position = static_cast<int64_t>(StreamingClipSource::kPageFrames) - 100;
  constexpr size_t kFrames = 200;
  StreamingClipSource::PrimeReservation reservation;
  ASSERT_EQ(streaming.primeForCommand(position, kFrames, reservation), SessionGraphError::OK);

  std::vector<float> fromPrepared(kFrames * header_.channels);
  std::vector<float> fromStreaming(kFrames * header_.channels);
  size_t preparedFrames = 0;
  size_t streamingFrames = 0;
  ASSERT_TRUE(prepared->read(position, fromPrepared.data(), kFrames, preparedFrames));
  ASSERT_TRUE(streaming.read(position, fromStreaming.data(), kFrames, streamingFrames));
  ASSERT_EQ(preparedFrames, kFrames);
  ASSERT_EQ(streamingFrames, kFrames);
  for (size_t f = 0; f < kFrames; ++f) {
    ASSERT_EQ(fromPrepared[f * header_.channels], expected(position + static_cast<int64_t>(f), 0));
  }
  EXPECT_EQ(fromPrepared, fromStreaming);
  streaming.releaseCommandPrime(reservation);
}

TEST(AudioDecoderRegistryTest, UnrecognisedContentFailsWithTheOpenPrefix) {
  orpheus::tests::support::UniqueTempDir dir("audio_decoder_unknown");
  const auto path = dir.path() / "noise.bin";
  std::ofstream(path, std::ios::binary) << std::string(4096, '\x5a');
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path.string());
  EXPECT_EQ(opened.error, SessionGraphError::InternalError);
  EXPECT_EQ(opened.errorMessage.rfind("Failed to open audio file: ", 0), 0u) << opened.errorMessage;
  EXPECT_FALSE(reader->isOpen());
}

} // namespace
