// SPDX-License-Identifier: MIT
// R5 and R15: files whose path holds Cyrillic, CJK and a non-BMP character, or runs past 260
// characters, probe, open (with a SHA-256) and read like any other. The sources are built so
// that further decoders add a row to `Sources()` and nothing else.
#include "lossless_test_support.hpp"

#include "../support/audio_fixtures.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"

#include <gtest/gtest.h>
#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace {

using namespace orpheus;
using namespace orpheus::tests::lossless;
using namespace orpheus::tests::support;
namespace fs = std::filesystem;

// One audio file kind: how to put a copy of it at an arbitrary path, and what it decodes to.
struct Source {
  std::string name;
  std::u8string extension; // without the dot
  AudioFileFormat format;
  std::uint32_t sample_rate;
  std::uint16_t channels;
  std::int64_t frames;
  std::function<void(const fs::path& destination)> create;
};

fs::path FixtureCopyInto(const std::string& fixture, const fs::path& scratch,
                         const fs::path& destination) {
  const fs::path original = MaterializeAudioFixture(fixture, scratch);
  fs::copy_file(original, destination, fs::copy_options::overwrite_existing);
  return destination;
}

// A committed fixture as a source; `frames` is the length a correct decoder reports.
Source FixtureSource(const std::string& name, std::u8string extension, AudioFileFormat format,
                     const fs::path& scratch) {
  const AudioFixtureEntry& entry = FindAudioFixture(name);
  return Source{name,
                std::move(extension),
                format,
                entry.sample_rate,
                entry.channels,
                static_cast<std::int64_t>(entry.frames),
                [name, scratch](const fs::path& destination) {
                  FixtureCopyInto(name, scratch, destination);
                }};
}

// The kinds of file every decoder family has to open by an arbitrary path. A new decoder adds
// a row here (and nothing else).
std::vector<Source> Sources(const fs::path& scratch) {
  std::vector<Source> sources;
  sources.push_back(Source{
      "wav", u8"wav", AudioFileFormat::WAV, 48000, 2, 4800, [](const fs::path& destination) {
        WritePcm16Wav(destination, 48000, 2, 4800, [](std::uint64_t frame, std::uint16_t channel) {
          return static_cast<std::int16_t>(frame * 7 + channel);
        });
      }});
  sources.push_back(Source{"flac", u8"flac", AudioFileFormat::FLAC, 44100, 1, 5555,
                           [scratch](const fs::path& destination) {
                             FixtureCopyInto("flac_16bit_mono_44100.flac", scratch, destination);
                           }});
  sources.push_back(
      FixtureSource("mp3_cbr128_stereo_44100.mp3", u8"mp3", AudioFileFormat::MP3, scratch));
  if (queryAudioFileDecoder(AudioFileFormat::AAC) == AudioDecoderAvailability::Available) {
    sources.push_back(FixtureSource("m4a_afconvert_aac_stereo_48000.m4a", u8"m4a",
                                    AudioFileFormat::AAC, scratch));
  }
  return sources;
}

std::string Utf8(const fs::path& path) {
  const std::u8string text = path.u8string();
  std::string result;
  result.reserve(text.size());
  std::transform(text.begin(), text.end(), std::back_inserter(result),
                 [](char8_t unit) { return static_cast<char>(unit); });
  return result;
}

// Windows needs the extended-length prefix to create or write below MAX_PATH-deep paths; the
// reader under test is given the plain path and must add it itself.
fs::path ForFileSystem(const fs::path& path) {
#if defined(_WIN32)
  const std::wstring text = fs::absolute(path).native();
  return text.rfind(L"\\\\?\\", 0) == 0 ? fs::path(text) : fs::path(L"\\\\?\\" + text);
#else
  return path;
#endif
}

class PathTest : public ::testing::Test {
protected:
  UniqueTempDir dir{"orpheus-paths"};

  // Probe, open and read `path`, which holds a copy of `source`.
  void ExpectReadable(const Source& source, const fs::path& path) {
    SCOPED_TRACE(source.name + " at " + Utf8(path));
    const std::string utf8 = Utf8(path);
    const auto probe = probeAudioFile(utf8);
    ASSERT_TRUE(probe.isOk()) << probe.errorMessage;
    EXPECT_EQ(probe.value.format, source.format);
    EXPECT_EQ(probe.value.sample_rate, source.sample_rate);
    EXPECT_EQ(probe.value.num_channels, source.channels);
    EXPECT_EQ(probe.value.duration_samples, source.frames);

    auto reader = createAudioFileReader();
    const auto opened = reader->open(utf8);
    ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
    ASSERT_EQ(opened.value.file_hash_sha256.size(), 64u);
    EXPECT_TRUE(
        std::all_of(opened.value.file_hash_sha256.begin(), opened.value.file_hash_sha256.end(),
                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
    EXPECT_EQ(opened.value.duration_samples, source.frames);

    std::vector<float> samples(256 * source.channels);
    const auto read = reader->readSamples(samples.data(), 256);
    ASSERT_TRUE(read.isOk()) << read.errorMessage;
    EXPECT_EQ(read.value, 256u);
    const bool silent =
        std::all_of(samples.begin(), samples.end(), [](float s) { return s == 0.0f; });
    EXPECT_FALSE(silent);
  }
};

TEST_F(PathTest, NamesInCyrillicCjkAndBeyondTheBasicMultilingualPlane) {
  // Directory and file names: Cyrillic, CJK, and U+1F3B5 (a non-BMP character, a surrogate pair
  // in UTF-16).
  const fs::path directory =
      dir.path() /
      fs::path(u8"\u0442\u0435\u0441\u0442-\u30c6\u30b9\u30c8-\u6d4b\u8bd5-\U0001F3B5");
  ASSERT_TRUE(fs::create_directories(ForFileSystem(directory)));
  for (const Source& source : Sources(dir.path())) {
    const std::u8string stem = u8"\u0444\u0430\u0439\u043b-\u97f3\u58f0-\U0001F3B6.";
    const fs::path file = directory / fs::path(stem + source.extension);
    source.create(ForFileSystem(file));
    ExpectReadable(source, file);
  }
}

TEST_F(PathTest, PathsLongerThan260Characters) {
  fs::path directory = dir.path();
  for (int level = 0; directory.native().size() < 300; ++level) {
    directory /= std::string(40, static_cast<char>('a' + level % 26));
  }
  ASSERT_GT(directory.native().size(), 260u);
  ASSERT_TRUE(fs::create_directories(ForFileSystem(directory)));
  for (const Source& source : Sources(dir.path())) {
    const fs::path file = directory / fs::path(std::u8string(u8"long.") + source.extension);
    source.create(ForFileSystem(file));
    ExpectReadable(source, file);
  }
}

#if defined(__APPLE__)
TEST_F(PathTest, ComposedAndDecomposedSpellingsOpenTheSameFile) {
  const fs::path composed = dir.path() / fs::path(u8"caf\u00e9-\u00fcber.wav");     // NFC
  const fs::path decomposed = dir.path() / fs::path(u8"cafe\u0301-u\u0308ber.wav"); // NFD
  const Source source = Sources(dir.path()).front();
  source.create(composed);
  ExpectReadable(source, composed);
  ExpectReadable(source, decomposed);
}
#endif

TEST_F(PathTest, InvalidUtf8AndMissingPathsFailWithTheOpenError) {
  const std::string invalid = (dir.path() / "caf").string() + "\xc3\x28.wav";
  const std::string missing = Utf8(dir.path() / fs::path(u8"\u043d\u0435\u0442.wav"));
  for (const std::string& path : {invalid, missing}) {
    SCOPED_TRACE(path);
    const auto opened = createAudioFileReader()->open(path);
    EXPECT_EQ(opened.error, SessionGraphError::InternalError);
    EXPECT_EQ(opened.errorMessage.rfind("Failed to open audio file: ", 0), 0u)
        << opened.errorMessage;
    EXPECT_EQ(probeAudioFile(path).error, SessionGraphError::InternalError);
  }
}

} // namespace
