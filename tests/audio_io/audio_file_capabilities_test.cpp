// SPDX-License-Identifier: MIT
#include <orpheus/audio_file_capabilities.h>

#include <gtest/gtest.h>

#include "../support/aiff_write.hpp"
#include "../support/audio_fixtures.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"

#include <array>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
using namespace orpheus;

class AudioFileCapabilitiesTest : public ::testing::Test {
protected:
  void SetUp() override {
    directory = orpheus::tests::support::UniqueTempPath("orpheus-capabilities");
    ASSERT_TRUE(std::filesystem::create_directory(directory));
  }
  void TearDown() override {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  }
  std::filesystem::path directory;
};

TEST_F(AudioFileCapabilitiesTest, RegistrySeparatesPolicyFromProviderAvailability) {
  const auto capabilities = getAudioFileCapabilities();
  ASSERT_EQ(capabilities.codecs.size(), 7u);
  constexpr std::array formats{
      AudioFileFormat::Unknown, AudioFileFormat::WAV, AudioFileFormat::AIFF, AudioFileFormat::FLAC,
      AudioFileFormat::MP3,     AudioFileFormat::OGG, AudioFileFormat::AAC};
  for (size_t i = 0; i < formats.size(); ++i) {
    const auto& codec = capabilities.codecs[i];
    EXPECT_EQ(codec.format, formats[i]);
    EXPECT_EQ(codec.documented_read_support, (i >= 1 && i <= 4) || i == 6);
    if (i >= 1 && i <= 3) {
      ASSERT_EQ(codec.write_sample_formats.size(), i == 3 ? 2u : 3u);
      EXPECT_EQ(codec.write_sample_formats[0], AudioSampleFormat::Int16);
      EXPECT_EQ(codec.write_sample_formats[1], AudioSampleFormat::Int24);
      if (i != 3)
        EXPECT_EQ(codec.write_sample_formats[2], AudioSampleFormat::Float32);
    } else {
      EXPECT_TRUE(codec.write_sample_formats.empty());
    }
  }
  const AudioFileWriterConfig valid{AudioFileFormat::WAV, 48000, 2, AudioSampleFormat::Int16};
  EXPECT_EQ(preflightAudioFileWrite(valid), SessionGraphError::OK)
      << "the writer is first-party, so preflight answers the same on every build";
  EXPECT_TRUE(capabilities.file_io_available); // reading is built in, whatever else is present
  const auto missing = probeAudioFile((directory / "missing.wav").string());
  EXPECT_EQ(missing.error, SessionGraphError::InternalError);
  EXPECT_EQ(missing.errorMessage.rfind("Failed to open audio file: ", 0), 0u)
      << missing.errorMessage;
}

TEST_F(AudioFileCapabilitiesTest, RefusedConfigurationsNeverCreateDestination) {
  auto writer = createAudioFileWriter();
  const auto destination = directory / "refused.wav";
  const auto check = [&](AudioFileWriterConfig config, SessionGraphError expected) {
    EXPECT_EQ(preflightAudioFileWrite(config), expected);
    EXPECT_EQ(writer->open(destination.string(), config), expected);
    EXPECT_FALSE(std::filesystem::exists(destination));
  };
  AudioFileWriterConfig config{AudioFileFormat::MP3, 0, 2, AudioSampleFormat::Int16};
  check(config, SessionGraphError::InvalidParameter); // Rate precedes unsupported container.
  config.sample_rate = 48000;
  check(config, SessionGraphError::NotSupported);
  config.format = AudioFileFormat::OGG;
  check(config, SessionGraphError::NotSupported);
  config.format = AudioFileFormat::WAV;
  config.sample_rate = UINT32_MAX;
  check(config, SessionGraphError::InvalidParameter);
  config.sample_rate = 48000;
  config.num_channels = 0;
  check(config, SessionGraphError::InvalidParameter);
  config.num_channels = 2;
  config.sample_format = static_cast<AudioSampleFormat>(255);
  check(config, SessionGraphError::InvalidParameter);
  config.format = AudioFileFormat::FLAC;
  config.sample_format = AudioSampleFormat::Float32;
  check(config, SessionGraphError::InvalidParameter);
  // Container precedes encoding, encoding precedes the channel/rate limits.
  config.format = AudioFileFormat::FLAC;
  config.num_channels = 9;
  config.sample_rate = 655351;
  check(config, SessionGraphError::InvalidParameter);
  config.format = AudioFileFormat::MP3;
  config.sample_format = static_cast<AudioSampleFormat>(255);
  check(config, SessionGraphError::NotSupported);
}

TEST_F(AudioFileCapabilitiesTest, PreflightFollowsTheWriterLimits) {
  // The tuples libsndfile's format check accepted (WAV and AIFF up to 1024
  // channels, FLAC up to 8) with the 655350 Hz FLAC rate rule on top.
  constexpr auto Int16 = AudioSampleFormat::Int16;
  constexpr auto Int24 = AudioSampleFormat::Int24;
  constexpr auto Float32 = AudioSampleFormat::Float32;
  constexpr auto WAV = AudioFileFormat::WAV;
  constexpr auto AIFF = AudioFileFormat::AIFF;
  constexpr auto FLAC = AudioFileFormat::FLAC;
  constexpr auto kOk = SessionGraphError::OK;
  constexpr auto kRefused = SessionGraphError::InvalidParameter;
  struct Row {
    AudioFileFormat format;
    AudioSampleFormat sample_format;
    uint16_t channels;
    uint32_t rate;
    SessionGraphError expected;
  };
  const Row rows[] = {
      {WAV, Int16, 1, 1, kOk},
      {WAV, Int24, 2, 8000, kOk},
      {WAV, Float32, 8, 655350, kOk},
      {WAV, Float32, 9, 655351, kOk},
      {WAV, Int16, 255, 1000000, kOk},
      {WAV, Int24, 256, INT_MAX, kOk},
      {WAV, Int16, 1024, INT_MAX, kOk},
      {WAV, Int16, 1025, 48000, kRefused},
      {WAV, Float32, 65535, 48000, kRefused},
      {AIFF, Int16, 1, 1, kOk},
      {AIFF, Int24, 9, 8000, kOk},
      {AIFF, Float32, 1024, 655351, kOk},
      {AIFF, Float32, 1025, 48000, kRefused},
      {AIFF, Int16, 65535, INT_MAX, kRefused},
      {FLAC, Int16, 1, 1, kOk},
      {FLAC, Int24, 8, 655350, kOk},
      {FLAC, Int16, 2, 655351, kRefused},
      {FLAC, Int24, 1, 1000000, kRefused},
      {FLAC, Int24, 1, INT_MAX, kRefused},
      {FLAC, Int16, 9, 48000, kRefused},
      {FLAC, Int24, 255, 8000, kRefused},
      {FLAC, Int16, 1024, 48000, kRefused},
      {FLAC, Int24, 65535, 48000, kRefused},
      {FLAC, Float32, 1, 48000, kRefused},
      {FLAC, Float32, 8, 8000, kRefused},
  };
  auto writer = createAudioFileWriter();
  for (const Row& row : rows) {
    SCOPED_TRACE("format=" + std::to_string(static_cast<int>(row.format)) +
                 " sample=" + std::to_string(static_cast<int>(row.sample_format)) +
                 " channels=" + std::to_string(row.channels) + " rate=" + std::to_string(row.rate));
    const AudioFileWriterConfig config{row.format, row.rate, row.channels, row.sample_format};
    EXPECT_EQ(preflightAudioFileWrite(config), row.expected);
    // Every accepted tuple opens, and the writer agrees with preflight about refusals.
    const auto destination = directory / "tuple.bin";
    EXPECT_EQ(writer->open(destination.string(), config), row.expected);
    EXPECT_EQ(writer->close(), SessionGraphError::OK);
    std::filesystem::remove(destination);
  }
}

TEST_F(AudioFileCapabilitiesTest, EmptyProbeIsInvalidEvenWithoutProvider) {
  EXPECT_EQ(probeAudioFile("").error, SessionGraphError::InvalidParameter);
}

TEST_F(AudioFileCapabilitiesTest, WriterRefusesFlacRateBeforeCreatingFile) {
  auto writer = createAudioFileWriter();
  AudioFileWriterConfig config{AudioFileFormat::FLAC, 48000, 2, AudioSampleFormat::Int16};
  ASSERT_EQ(preflightAudioFileWrite(config), SessionGraphError::OK);
  ASSERT_EQ(writer->open((directory / "valid.flac").string(), config), SessionGraphError::OK);
  ASSERT_EQ(writer->close(), SessionGraphError::OK);
  config.sample_rate = 655351;
  const auto destination = directory / "refused-rate.flac";
  EXPECT_EQ(preflightAudioFileWrite(config), SessionGraphError::InvalidParameter);
  EXPECT_EQ(writer->open(destination.string(), config), SessionGraphError::InvalidParameter);
  EXPECT_FALSE(writer->isOpen());
  EXPECT_FALSE(std::filesystem::exists(destination));
}

TEST_F(AudioFileCapabilitiesTest, WriterRefusesNineChannelFlacBeforeCreatingFile) {
  AudioFileWriterConfig config{AudioFileFormat::FLAC, 48000, 9, AudioSampleFormat::Int16};
  EXPECT_EQ(preflightAudioFileWrite(config), SessionGraphError::InvalidParameter);
  auto writer = createAudioFileWriter();
  const auto destination = directory / "nine-channel.flac";
  EXPECT_EQ(writer->open(destination.string(), config), SessionGraphError::InvalidParameter);
  EXPECT_FALSE(std::filesystem::exists(destination));
}

TEST_F(AudioFileCapabilitiesTest, UncreatableDestinationIsNotACapabilityRefusal) {
  AudioFileWriterConfig config{AudioFileFormat::WAV, 48000, 2, AudioSampleFormat::Int16};
  ASSERT_EQ(preflightAudioFileWrite(config), SessionGraphError::OK);
  auto writer = createAudioFileWriter();
  EXPECT_EQ(writer->open((directory / "absent" / "output.wav").string(), config),
            SessionGraphError::InternalError);
}

TEST_F(AudioFileCapabilitiesTest, RuntimeFileFailuresAreNotCapabilityRefusals) {
  const auto missing = probeAudioFile((directory / "missing.wav").string());
  EXPECT_EQ(missing.error, SessionGraphError::InternalError);
  EXPECT_FALSE(missing.errorMessage.empty());
  const auto corrupt = directory / "corrupt.wav";
  {
    std::ofstream stream(corrupt, std::ios::binary);
    stream << "not an audio header";
    ASSERT_TRUE(stream.good());
  }
  EXPECT_EQ(probeAudioFile(corrupt.string()).error, SessionGraphError::InternalError);
}

TEST_F(AudioFileCapabilitiesTest, ProbeReportsHeaderWithoutHashingUnlikeReaderOpen) {
  const auto path = directory / "source.wav";
  AudioFileWriterConfig config{AudioFileFormat::WAV, 44100, 2, AudioSampleFormat::Int16};
  auto writer = createAudioFileWriter();
  ASSERT_EQ(writer->open(path.string(), config), SessionGraphError::OK);
  const std::array<float, 6> samples{0.25f, -0.25f, 0.5f, -0.5f, 0.0f, 0.0f};
  const auto written = writer->writeSamples(samples.data(), 3);
  ASSERT_EQ(written.error, SessionGraphError::OK);
  ASSERT_EQ(written.value, 3u);
  ASSERT_EQ(writer->close(), SessionGraphError::OK);
  const auto probe = probeAudioFile(path.string());
  ASSERT_EQ(probe.error, SessionGraphError::OK) << probe.errorMessage;
  EXPECT_EQ(probe.value.format, AudioFileFormat::WAV);
  EXPECT_EQ(probe.value.sample_rate, 44100u);
  EXPECT_EQ(probe.value.num_channels, 2u);
  EXPECT_EQ(probe.value.duration_samples, 3);
  EXPECT_EQ(probe.value.bit_depth, 16u);
  EXPECT_EQ(probe.value.codec, "PCM_16");
  EXPECT_TRUE(probe.value.file_hash_sha256.empty());
  auto reader = createAudioFileReader();
  ASSERT_NE(reader, nullptr);
  const auto opened = reader->open(path.string());
  ASSERT_EQ(opened.error, SessionGraphError::OK);
  EXPECT_EQ(opened.value.file_hash_sha256.size(), 64u);
  EXPECT_EQ(opened.value.duration_samples, probe.value.duration_samples);
  EXPECT_EQ(opened.value.bit_depth, probe.value.bit_depth);
}

TEST_F(AudioFileCapabilitiesTest, ProbeEqualsOpenMetadataForEveryLosslessFormat) {
  using namespace orpheus::tests::support;
  const auto sample_at = [](std::uint64_t frame, std::uint16_t channel) {
    return static_cast<std::int16_t>(frame * 3 + channel);
  };
  AiffOptions twenty_four;
  twenty_four.bits = 24;
  const std::vector<std::string> paths = {
      WritePcm16Wav(directory / "a.wav", 44100, 2, 900, sample_at),
      WriteWav(directory / "b.wav", WavSampleFormat::Float64, 96000, 1, 700, sample_at),
      WriteWav(directory / "c.wav", WavSampleFormat::Pcm24, 48000, 6, 500, sample_at,
               WavOptions{true}),
      WriteAiff(directory / "d.aif", AiffFormat::Aiff, 48000, 2, 800, sample_at, twenty_four),
      WriteAiff(directory / "e.aifc", AiffFormat::AifcFl32, 22050, 1, 600, sample_at),
      MaterializeAudioFixture("flac_24bit_stereo_96000.flac", directory).string(),
      MaterializeAudioFixture("flac_16bit_stereo_44100_noseektable.flac", directory).string()};
  for (const std::string& path : paths) {
    SCOPED_TRACE(path);
    const auto probe = probeAudioFile(path);
    ASSERT_EQ(probe.error, SessionGraphError::OK) << probe.errorMessage;
    const auto opened = createAudioFileReader()->open(path);
    ASSERT_EQ(opened.error, SessionGraphError::OK) << opened.errorMessage;
    EXPECT_EQ(probe.value.format, opened.value.format);
    EXPECT_EQ(probe.value.sample_rate, opened.value.sample_rate);
    EXPECT_EQ(probe.value.num_channels, opened.value.num_channels);
    EXPECT_EQ(probe.value.duration_samples, opened.value.duration_samples);
    EXPECT_EQ(probe.value.bit_depth, opened.value.bit_depth);
    EXPECT_EQ(probe.value.codec, opened.value.codec);
    EXPECT_TRUE(probe.value.file_hash_sha256.empty());
    EXPECT_EQ(opened.value.file_hash_sha256.size(), 64u);
  }
}

TEST_F(AudioFileCapabilitiesTest, FilesThatLibsndfileDecodedIncidentallyAreRefused) {
  // Sun AU, four signed PCM8 samples: recognised, never decoded.
  const std::array<unsigned char, 28> bytes{0x2e, 0x73, 0x6e, 0x64, 0, 0,  0,   24, 0,    0,
                                            0,    4,    0,    0,    0, 2,  0,   0,  0xbb, 0x80,
                                            0,    0,    0,    1,    0, 32, 224, 0};
  const auto path = directory / "incidental.au";
  {
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    ASSERT_TRUE(stream.good());
  }
  const auto probe = probeAudioFile(path.string());
  EXPECT_EQ(probe.error, SessionGraphError::NotSupported);
  EXPECT_EQ(probe.errorMessage, "Unsupported audio format: Sun AU");
  const auto opened = createAudioFileReader()->open(path.string());
  EXPECT_EQ(opened.error, SessionGraphError::NotSupported);
  EXPECT_EQ(opened.errorMessage, "Unsupported audio format: Sun AU");
}
} // namespace
