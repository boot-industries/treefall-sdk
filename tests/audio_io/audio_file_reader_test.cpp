// SPDX-License-Identifier: MIT
#include "../support/aiff_write.hpp"
#include "../support/audio_fixtures.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"

#include <gtest/gtest.h>
#include <orpheus/audio_file_reader.h>

#include <vector>

using namespace orpheus;

// Test fixture
class AudioFileReaderTest : public ::testing::Test {
protected:
  void SetUp() override {
    m_reader = createAudioFileReader();
  }

  void TearDown() override {
    m_reader->close();
    m_reader.reset();
  }

  std::unique_ptr<IAudioFileReader> m_reader;
  orpheus::tests::support::UniqueTempDir m_dir{"orpheus-reader"};
};

// Basic Tests

TEST_F(AudioFileReaderTest, InitialState) {
  // Initially, no file should be open
  EXPECT_FALSE(m_reader->isOpen());
  EXPECT_EQ(m_reader->getCurrentPosition(), 0);
}

TEST_F(AudioFileReaderTest, OpenNonExistentFile) {
  auto result = m_reader->open("/nonexistent/file.wav");

  EXPECT_FALSE(result.isOk());
  EXPECT_EQ(result.error, SessionGraphError::InternalError);
  EXPECT_FALSE(m_reader->isOpen());
}

TEST_F(AudioFileReaderTest, ReadWithoutOpening) {
  std::vector<float> buffer(1024);
  auto result = m_reader->readSamples(buffer.data(), 1024);

  EXPECT_FALSE(result.isOk());
  EXPECT_EQ(result.error, SessionGraphError::NotReady);
  EXPECT_EQ(result.value, 0);
}

TEST_F(AudioFileReaderTest, SeekWithoutOpening) {
  auto error = m_reader->seek(0);
  EXPECT_EQ(error, SessionGraphError::NotReady);
}

TEST_F(AudioFileReaderTest, CloseWhenNotOpen) {
  // Should not crash
  m_reader->close();
  EXPECT_FALSE(m_reader->isOpen());
}

// Reading real files: a stereo ramp whose left channel counts frames and whose right channel
// counts them backwards, so a misplaced frame cannot go unnoticed.

namespace {
constexpr uint64_t kRampFrames = 48000;

int16_t RampSample(uint64_t frame, uint16_t channel) {
  return static_cast<int16_t>(channel == 0 ? frame % 30000 : 30000 - frame % 30000);
}
} // namespace

TEST_F(AudioFileReaderTest, OpenWavFile) {
  const auto path = orpheus::tests::support::WritePcm16Wav(m_dir.path() / "ramp.wav", 48000, 2,
                                                           kRampFrames, RampSample);
  auto result = m_reader->open(path);
  ASSERT_TRUE(result.isOk()) << result.errorMessage;

  const auto& metadata = result.value;
  EXPECT_EQ(metadata.format, AudioFileFormat::WAV);
  EXPECT_EQ(metadata.sample_rate, 48000u);
  EXPECT_EQ(metadata.num_channels, 2u);
  EXPECT_EQ(metadata.duration_samples, static_cast<int64_t>(kRampFrames));
  EXPECT_EQ(metadata.bit_depth, 16u);
  EXPECT_EQ(metadata.codec, "PCM_16");
  EXPECT_EQ(metadata.file_hash_sha256.size(), 64u);
  EXPECT_TRUE(m_reader->isOpen());
  EXPECT_EQ(m_reader->getCurrentPosition(), 0);
}

TEST_F(AudioFileReaderTest, ReadSamplesAdvancesThePosition) {
  const auto path = orpheus::tests::support::WritePcm16Wav(m_dir.path() / "ramp.wav", 48000, 2,
                                                           kRampFrames, RampSample);
  ASSERT_TRUE(m_reader->open(path).isOk());

  std::vector<float> buffer(1024 * 2);
  auto result = m_reader->readSamples(buffer.data(), 1024);
  ASSERT_TRUE(result.isOk());
  EXPECT_EQ(result.value, 1024u);
  EXPECT_EQ(m_reader->getCurrentPosition(), 1024);
  EXPECT_EQ(buffer[2 * 5], 5.0f / 32768.0f);
  EXPECT_EQ(buffer[2 * 5 + 1], 29995.0f / 32768.0f);
}

TEST_F(AudioFileReaderTest, SeekToPositionThenRead) {
  const auto path = orpheus::tests::support::WritePcm16Wav(m_dir.path() / "ramp.wav", 48000, 2,
                                                           kRampFrames, RampSample);
  ASSERT_TRUE(m_reader->open(path).isOk());

  ASSERT_EQ(m_reader->seek(12345), SessionGraphError::OK);
  EXPECT_EQ(m_reader->getCurrentPosition(), 12345);

  std::vector<float> buffer(1024 * 2);
  auto result = m_reader->readSamples(buffer.data(), 1024);
  ASSERT_TRUE(result.isOk());
  EXPECT_EQ(m_reader->getCurrentPosition(), 12345 + 1024);
  EXPECT_EQ(buffer[0], 12345.0f / 32768.0f);
  EXPECT_EQ(buffer[1], 17655.0f / 32768.0f);
}

TEST_F(AudioFileReaderTest, ReadUntilEndDeliversEveryFrameOnce) {
  const auto path = orpheus::tests::support::WritePcm16Wav(m_dir.path() / "ramp.wav", 48000, 2,
                                                           kRampFrames, RampSample);
  auto open_result = m_reader->open(path);
  ASSERT_TRUE(open_result.isOk());

  int64_t total_read = 0;
  std::vector<float> buffer(1000 * 2);
  for (;;) {
    auto result = m_reader->readSamples(buffer.data(), 1000);
    ASSERT_TRUE(result.isOk());
    if (result.value == 0) {
      break;
    }
    for (size_t i = 0; i < result.value; ++i) {
      ASSERT_EQ(buffer[2 * i],
                static_cast<float>(RampSample(static_cast<uint64_t>(total_read) + i, 0)) /
                    32768.0f);
    }
    total_read += static_cast<int64_t>(result.value);
  }
  EXPECT_EQ(total_read, open_result.value.duration_samples);
  EXPECT_EQ(m_reader->getCurrentPosition(), total_read);
}

TEST_F(AudioFileReaderTest, ReopeningReplacesTheOpenFile) {
  const auto wav = orpheus::tests::support::WritePcm16Wav(
      m_dir.path() / "a.wav", 44100, 1, 100, [](uint64_t, uint16_t) { return int16_t{0}; });
  const auto aiff = orpheus::tests::support::WriteAiff(
      m_dir.path() / "b.aif", orpheus::tests::support::AiffFormat::Aiff, 96000, 2, 200,
      [](uint64_t, uint16_t) { return int16_t{0}; });
  ASSERT_TRUE(m_reader->open(wav).isOk());
  std::vector<float> buffer(20);
  ASSERT_EQ(m_reader->readSamples(buffer.data(), 10).value, 10u);

  auto result = m_reader->open(aiff);
  ASSERT_TRUE(result.isOk());
  EXPECT_EQ(result.value.sample_rate, 96000u);
  EXPECT_EQ(m_reader->getCurrentPosition(), 0);

  // A failed open leaves the reader closed.
  EXPECT_FALSE(m_reader->open((m_dir.path() / "missing.wav").string()).isOk());
  EXPECT_FALSE(m_reader->isOpen());
}

TEST_F(AudioFileReaderTest, OpenMultipleFormats) {
  const auto wav = orpheus::tests::support::WritePcm16Wav(
      m_dir.path() / "test.wav", 48000, 2, 100, [](uint64_t, uint16_t) { return int16_t{1}; });
  const auto aiff = orpheus::tests::support::WriteAiff(
      m_dir.path() / "test.aiff", orpheus::tests::support::AiffFormat::Aiff, 48000, 2, 100,
      [](uint64_t, uint16_t) { return int16_t{1}; });
  const auto flac =
      orpheus::tests::support::MaterializeAudioFixture("flac_16bit_mono_44100.flac", m_dir.path());

  auto wav_result = m_reader->open(wav);
  ASSERT_TRUE(wav_result.isOk());
  EXPECT_EQ(wav_result.value.format, AudioFileFormat::WAV);
  m_reader->close();

  auto aiff_result = m_reader->open(aiff);
  ASSERT_TRUE(aiff_result.isOk());
  EXPECT_EQ(aiff_result.value.format, AudioFileFormat::AIFF);
  m_reader->close();

  auto flac_result = m_reader->open(flac.string());
  ASSERT_TRUE(flac_result.isOk());
  EXPECT_EQ(flac_result.value.format, AudioFileFormat::FLAC);
  m_reader->close();
}
