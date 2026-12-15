// SPDX-License-Identifier: MIT
// MP3 decode through the reader front end: exact length and alignment (R11), seek that is
// bit-identical to a sequential decode (R14), refusals and malformed inputs (R10), and the
// allocation-free read path (R3).

#include "../support/audio_compare.hpp"
#include "../support/audio_fixtures.hpp"
#include "../support/decode_evidence.hpp"
#include "../support/fnv1a64.hpp"
#include "../support/rt_guard.hpp"
#include "../support/synth.hpp"
#include "../support/unique_temp_dir.hpp"

#include "audio_io/decoders/audio_decoder.h"
#include "audio_io/decoders/mp3_format.h"

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace orpheus;
using orpheus::tests::support::AppendDecodeEvidence;
using orpheus::tests::support::DecodeEvidence;
using orpheus::tests::support::FindAudioFixture;
using orpheus::tests::support::Fnv1a64;
using orpheus::tests::support::MaterializeAudioFixture;
using orpheus::tests::support::ReadFileBytes;
using orpheus::tests::support::RtGuardState;
using orpheus::tests::support::RtSection;
using orpheus::tests::support::UniqueTempDir;
using orpheus::tests::support::WriteDecodedPcmEvidence;
using orpheus::tests::support::WriteFileBytes;
using Bytes = std::vector<std::uint8_t>;

constexpr uint32_t kFrameSamplesMpeg1 = 1152;

// ---- A small independent reader of Layer III frame boundaries (not the SDK's) ----------------

struct Boundaries {
  size_t first = 0;               // offset of the first frame (after any ID3v2 tag)
  std::vector<size_t> starts;     // offset of every frame, Xing/Info frame included
  size_t end = 0;                 // offset after the last complete frame
  uint32_t samples_per_frame = 0; // PCM frames per frame
};

size_t id3v2Size(const Bytes& bytes) {
  if (bytes.size() >= 10 && std::memcmp(bytes.data(), "ID3", 3) == 0) {
    return 10 + ((static_cast<size_t>(bytes[6]) << 21) | (static_cast<size_t>(bytes[7]) << 14) |
                 (static_cast<size_t>(bytes[8]) << 7) | static_cast<size_t>(bytes[9]));
  }
  return 0;
}

Boundaries walkFrames(const Bytes& bytes) {
  static constexpr uint16_t kKbpsMpeg1[16] = {0,   32,  40,  48,  56,  64,  80,  96,
                                              112, 128, 160, 192, 224, 256, 320, 0};
  static constexpr uint16_t kKbpsMpeg2[16] = {0,  8,  16, 24,  32,  40,  48,  56,
                                              64, 80, 96, 112, 128, 144, 160, 0};
  Boundaries result;
  result.first = id3v2Size(bytes);
  size_t pos = result.first;
  while (pos + 4 <= bytes.size() && bytes[pos] == 0xFF && (bytes[pos + 1] & 0xE0) == 0xE0) {
    const bool mpeg1 = (bytes[pos + 1] & 0x18) == 0x18;
    const unsigned rate_index = (bytes[pos + 2] >> 2) & 3u;
    const unsigned divider =
        (bytes[pos + 1] & 0x18) == 0x18 ? 1 : ((bytes[pos + 1] & 0x18) == 0x10 ? 2 : 4);
    const uint32_t rate = std::array<uint32_t, 3>{44100, 48000, 32000}[rate_index] / divider;
    const uint16_t* kbps_table = mpeg1 ? kKbpsMpeg1 : kKbpsMpeg2;
    const uint32_t kbps = kbps_table[bytes[pos + 2] >> 4];
    result.samples_per_frame = mpeg1 ? 1152 : 576;
    const size_t size =
        (result.samples_per_frame / 8) * kbps * 1000 / rate + ((bytes[pos + 2] >> 1) & 1u);
    if (kbps == 0 || pos + size > bytes.size()) {
      break;
    }
    result.starts.push_back(pos);
    pos += size;
  }
  result.end = pos;
  return result;
}

Bytes slice(const Bytes& bytes, size_t begin, size_t end) {
  return Bytes(bytes.begin() + static_cast<std::ptrdiff_t>(begin),
               bytes.begin() + static_cast<std::ptrdiff_t>(end));
}

void append(Bytes& to, const Bytes& from) {
  to.insert(to.end(), from.begin(), from.end());
}

// ---- Reader helpers ----------------------------------------------------------------------------

struct Decoded {
  AudioFileMetadata metadata;
  std::vector<float> pcm; // interleaved
};

::testing::AssertionResult decodeAll(const std::filesystem::path& path, Decoded& out) {
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path.string());
  if (!opened.isOk()) {
    return ::testing::AssertionFailure() << "open: " << opened.errorMessage;
  }
  out.metadata = opened.value;
  const size_t channels = opened.value.num_channels;
  out.pcm.assign(static_cast<size_t>(opened.value.duration_samples) * channels, 0.0f);
  size_t frames = 0;
  while (frames < static_cast<size_t>(opened.value.duration_samples)) {
    const auto read = reader->readSamples(out.pcm.data() + frames * channels, 1000);
    if (!read.isOk()) {
      return ::testing::AssertionFailure() << "read: " << read.errorMessage;
    }
    if (read.value == 0) {
      break;
    }
    frames += read.value;
  }
  if (frames != static_cast<size_t>(opened.value.duration_samples)) {
    return ::testing::AssertionFailure()
           << "decoded " << frames << " of " << opened.value.duration_samples << " frames";
  }
  // Nothing beyond the duration.
  float extra[16] = {};
  const auto tail = reader->readSamples(extra, 8);
  if (!tail.isOk() || tail.value != 0) {
    return ::testing::AssertionFailure() << "frames beyond duration_samples";
  }
  return ::testing::AssertionSuccess();
}

std::filesystem::path writeBytes(const UniqueTempDir& dir, const std::string& name,
                                 const Bytes& bytes) {
  const std::filesystem::path path = dir.path() / name;
  WriteFileBytes(path, bytes);
  return path;
}

uint64_t pcmHash(const std::vector<float>& pcm) {
  return Fnv1a64(pcm);
}

std::string hex(uint64_t value) {
  char text[17];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
  return text;
}

// Duration, rate and channels of a probe equal the open's, and probing hashes nothing.
void expectProbeMatchesOpen(const std::filesystem::path& path) {
  const auto probed = probeAudioFile(path.string());
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path.string());
  ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
  ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
  EXPECT_EQ(probed.value.duration_samples, opened.value.duration_samples);
  EXPECT_EQ(probed.value.sample_rate, opened.value.sample_rate);
  EXPECT_EQ(probed.value.num_channels, opened.value.num_channels);
  EXPECT_EQ(probed.value.leading_trim_frames, opened.value.leading_trim_frames);
  EXPECT_EQ(probed.value.trailing_trim_frames, opened.value.trailing_trim_frames);
  EXPECT_EQ(probed.value.gapless_info_present, opened.value.gapless_info_present);
  EXPECT_EQ(probed.value.bit_rate_bps, opened.value.bit_rate_bps);
  EXPECT_EQ(probed.value.stream_truncated, opened.value.stream_truncated);
  EXPECT_EQ(probed.value.undecoded_bytes, opened.value.undecoded_bytes);
  EXPECT_TRUE(probed.value.file_hash_sha256.empty());
  EXPECT_EQ(opened.value.file_hash_sha256.size(), 64u);
}

// After any seek the next read returns what the uninterrupted decode returns from there.
void expectSeeksBitIdentical(const std::filesystem::path& path, const Decoded& reference) {
  const int64_t duration = reference.metadata.duration_samples;
  const size_t channels = reference.metadata.num_channels;
  std::vector<int64_t> positions = {0,    1,    1151,         1152,         1153,    2047,
                                    2048, 2049, duration / 2, duration - 1, duration};
  std::mt19937_64 rng(20261211);
  for (int i = 0; i < 200; ++i) {
    positions.push_back(static_cast<int64_t>(rng() % static_cast<uint64_t>(duration + 1)));
  }
  auto reader = createAudioFileReader();
  ASSERT_TRUE(reader->open(path.string()).isOk());
  std::vector<float> buffer(6000 * channels);
  for (const int64_t position : positions) {
    SCOPED_TRACE("seek to " + std::to_string(position));
    ASSERT_EQ(reader->seek(position), SessionGraphError::OK);
    ASSERT_EQ(reader->getCurrentPosition(), position);
    const size_t expected = static_cast<size_t>(std::min<int64_t>(6000, duration - position));
    const auto read = reader->readSamples(buffer.data(), 6000);
    ASSERT_TRUE(read.isOk()) << read.errorMessage;
    ASSERT_EQ(read.value, expected);
    ASSERT_EQ(reader->getCurrentPosition(), position + static_cast<int64_t>(expected));
    ASSERT_EQ(std::memcmp(buffer.data(),
                          reference.pcm.data() + static_cast<size_t>(position) * channels,
                          expected * channels * sizeof(float)),
              0);
  }
  // A backward window leaves the position alone and returns the same samples.
  ASSERT_EQ(reader->seek(duration / 3), SessionGraphError::OK);
  const int64_t end = duration / 2;
  const auto window = reader->readSamplesEndingAt(end, buffer.data(), 3000);
  ASSERT_TRUE(window.isOk()) << window.errorMessage;
  ASSERT_EQ(window.value, 3000u);
  EXPECT_EQ(reader->getCurrentPosition(), duration / 3);
  EXPECT_EQ(std::memcmp(buffer.data(),
                        reference.pcm.data() + static_cast<size_t>(end - 2999) * channels,
                        3000 * channels * sizeof(float)),
            0);
}

// ---- Corpus judging (OCC423 section 7) -----------------------------------------------------

struct CorpusRow {
  const char* name;
  int64_t duration;      // frames the reader must report
  uint32_t leading;      // metadata leading_trim_frames
  uint32_t trailing;     // metadata trailing_trim_frames
  bool gapless;          // metadata gapless_info_present
  uint32_t bit_rate_min; // metadata bit_rate_bps range
  uint32_t bit_rate_max;
  int64_t lag;         // cross-correlation lag against the source: 0 when aligned
  double min_error_db; // error floor against the source (after the lag)
};

// Error floors are 2 dB under the values measured on macOS (about 26 dB for 128 kbps tonal
// material, 44.8 dB for the VBR file); the sources are tone, chirp and burst, not noise.
// The tag rows are exact: duration equals the source's frame count and the lag is 0. Files with no
// Xing/Info frame carry no trim, so the decoder's own 1105 frames of delay (576 encoder + 529
// decoder) remain and the length is the whole frames decoded.
const CorpusRow kCorpus[] = {
    {"mp3_cbr128_stereo_44100.mp3", 44100, 1105, 875, true, 128000, 128000, 0, 24.0},
    {"mp3_vbr_v2_stereo_48000.mp3", 48000, 1105, 431, true, 60000, 110000, 0, 42.0},
    {"mp3_abr160_stereo_44100.mp3", 35000, 1105, 759, true, 140000, 170000, 0, 24.0},
    {"mp3_mpeg2_mono_22050.mp3", 22050, 1105, 461, true, 64000, 64000, 0, 24.0},
    {"mp3_mpeg25_mono_11025.mp3", 10368, 0, 0, false, 24000, 24000, 1105, 24.0},
    {"mp3_cbr128_stereo_44100_noinfo.mp3", 32256, 0, 0, false, 128000, 128000, 1105, 24.0},
    {"mp3_cbr128_stereo_44100_id3v2.mp3", 26000, 1105, 543, true, 128000, 128000, 0, 24.0},
    {"mp3_cbr128_stereo_44100_id3v1.mp3", 28000, 1105, 847, true, 128000, 128000, 0, 24.0},
};

class Mp3Test : public ::testing::Test {
protected:
  std::filesystem::path fixture(const std::string& name) {
    return MaterializeAudioFixture(name, dir_.path());
  }

  Bytes fixtureBytes(const std::string& name) {
    return ReadFileBytes(fixture(name));
  }

  UniqueTempDir dir_{"audio_file_mp3"};
};

void judgeCorpusFile(const CorpusRow& row, const std::filesystem::path& path) {
  SCOPED_TRACE(row.name);
  const auto facts = FindAudioFixture(row.name);
  Decoded decoded;
  ASSERT_TRUE(decodeAll(path, decoded));
  const AudioFileMetadata& meta = decoded.metadata;

  EXPECT_EQ(meta.format, AudioFileFormat::MP3);
  EXPECT_EQ(meta.codec, "MP3");
  EXPECT_EQ(meta.bit_depth, 0u);
  EXPECT_TRUE(meta.is_lossy);
  EXPECT_EQ(meta.sample_rate, facts.sample_rate);
  EXPECT_EQ(meta.num_channels, facts.channels);
  EXPECT_EQ(meta.duration_samples, row.duration);
  EXPECT_EQ(meta.leading_trim_frames, row.leading);
  EXPECT_EQ(meta.trailing_trim_frames, row.trailing);
  EXPECT_EQ(meta.gapless_info_present, row.gapless);
  EXPECT_FALSE(meta.stream_truncated);
  EXPECT_EQ(meta.undecoded_bytes, 0u);
  EXPECT_GE(meta.bit_rate_bps, row.bit_rate_min);
  EXPECT_LE(meta.bit_rate_bps, row.bit_rate_max);
  if (row.gapless) {
    // Length: exactly the source's frames.
    EXPECT_EQ(meta.duration_samples, static_cast<int64_t>(facts.frames));
  }

  const auto source = orpheus::tests::support::GenerateTonalTestSignal(
      facts.sample_rate, facts.channels, facts.frames);
  const auto layout = orpheus::tests::support::TonalLayout(facts.frames);
  const size_t channels = facts.channels;
  double worst_error_db = 1e9;
  int64_t reported_lag = 0;
  int64_t reported_onset = -1;
  for (size_t channel = 0; channel < channels; ++channel) {
    SCOPED_TRACE("channel " + std::to_string(channel));
    const auto decoded_channel =
        orpheus::tests::support::ExtractChannel(decoded.pcm, channels, channel);
    const auto source_channel = orpheus::tests::support::ExtractChannel(source, channels, channel);

    // Alignment: the correlation peak around the marker burst.
    const auto peak = orpheus::tests::support::CrossCorrelationPeak(
        decoded_channel, source_channel,
        static_cast<size_t>(layout.marker_frame + layout.burst_length / 2),
        static_cast<size_t>(layout.burst_length / 2 + 256), 2048);
    EXPECT_EQ(peak.lag, row.lag);
    EXPECT_GT(peak.correlation, 0.99);

    // Marker: the burst starts where the source's does, shifted by the stated lag.
    const double level = orpheus::tests::support::EnvelopePeak(source_channel);
    const auto source_onset =
        orpheus::tests::support::EstimateOnset(source_channel, 32, 0.5, level);
    const auto decoded_onset =
        orpheus::tests::support::EstimateOnset(decoded_channel, 32, 0.5, level);
    ASSERT_TRUE(source_onset.has_value());
    ASSERT_TRUE(decoded_onset.has_value());
    EXPECT_NEAR(static_cast<double>(*decoded_onset) - static_cast<double>(*source_onset),
                static_cast<double>(row.lag), 8.0);

    // Error floor against the source, after the stated lag.
    const size_t shift = static_cast<size_t>(row.lag);
    const std::span<const float> aligned(decoded_channel.data() + shift,
                                         decoded_channel.size() - shift);
    const double error_db = orpheus::tests::support::WindowedErrorRatioDb(aligned, source_channel,
                                                                          0, source_channel.size());
    EXPECT_GE(error_db, row.min_error_db);
    worst_error_db = std::min(worst_error_db, error_db);
    if (channel == 0) {
      reported_lag = peak.lag;
      reported_onset = static_cast<int64_t>(*decoded_onset);
    }
  }

  DecodeEvidence evidence;
  evidence.file = row.name;
  evidence.decoder = "MP3";
  evidence.frames = meta.duration_samples;
  evidence.sample_rate = meta.sample_rate;
  evidence.channels = meta.num_channels;
  evidence.leading_trim = meta.leading_trim_frames;
  evidence.trailing_trim = meta.trailing_trim_frames;
  evidence.lag = reported_lag;
  evidence.marker_frame = reported_onset;
  evidence.error_ratio_db = worst_error_db;
  evidence.pcm_hash = hex(pcmHash(decoded.pcm));
  AppendDecodeEvidence(evidence);
  WriteDecodedPcmEvidence(row.name, decoded.pcm.data(), decoded.pcm.size());
}

const CorpusRow& row(const char* name) {
  for (const CorpusRow& candidate : kCorpus) {
    if (std::string(candidate.name) == name) {
      return candidate;
    }
  }
  throw std::runtime_error(std::string("no corpus row ") + name);
}

} // namespace

// ---- R10 rows, R11 length and alignment ----------------------------------------------------

TEST_F(Mp3Test, InfoTagOnConstantBitRateIsExactAndAligned) {
  judgeCorpusFile(row("mp3_cbr128_stereo_44100.mp3"), fixture("mp3_cbr128_stereo_44100.mp3"));
}

TEST_F(Mp3Test, XingTagOnVariableBitRateIsExactAndAligned) {
  judgeCorpusFile(row("mp3_vbr_v2_stereo_48000.mp3"), fixture("mp3_vbr_v2_stereo_48000.mp3"));
}

TEST_F(Mp3Test, AverageBitRateIsExactAndAligned) {
  judgeCorpusFile(row("mp3_abr160_stereo_44100.mp3"), fixture("mp3_abr160_stereo_44100.mp3"));
}

TEST_F(Mp3Test, Mpeg2MonoIsExactAndAligned) {
  judgeCorpusFile(row("mp3_mpeg2_mono_22050.mp3"), fixture("mp3_mpeg2_mono_22050.mp3"));
}

TEST_F(Mp3Test, Mpeg25MonoWithNoTagKeepsTheEncoderDelay) {
  judgeCorpusFile(row("mp3_mpeg25_mono_11025.mp3"), fixture("mp3_mpeg25_mono_11025.mp3"));
}

TEST_F(Mp3Test, FileWithNoTagKeepsTheEncoderDelay) {
  judgeCorpusFile(row("mp3_cbr128_stereo_44100_noinfo.mp3"),
                  fixture("mp3_cbr128_stereo_44100_noinfo.mp3"));
}

TEST_F(Mp3Test, Id3v2PrefixIsSkipped) {
  judgeCorpusFile(row("mp3_cbr128_stereo_44100_id3v2.mp3"),
                  fixture("mp3_cbr128_stereo_44100_id3v2.mp3"));
}

TEST_F(Mp3Test, Id3v1SuffixIsIgnored) {
  judgeCorpusFile(row("mp3_cbr128_stereo_44100_id3v1.mp3"),
                  fixture("mp3_cbr128_stereo_44100_id3v1.mp3"));
}

TEST_F(Mp3Test, ProbeReportsTheOpenMetadataForEveryCorpusFile) {
  for (const CorpusRow& corpus : kCorpus) {
    SCOPED_TRACE(corpus.name);
    expectProbeMatchesOpen(fixture(corpus.name));
  }
}

TEST_F(Mp3Test, ContentNotExtensionSelectsTheDecoder) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const auto renamed = writeBytes(dir_, "actually_mp3.wav", bytes);
  Decoded decoded;
  ASSERT_TRUE(decodeAll(renamed, decoded));
  EXPECT_EQ(decoded.metadata.format, AudioFileFormat::MP3);
  EXPECT_EQ(decoded.metadata.duration_samples, 44100);
}

TEST_F(Mp3Test, CapabilityTableAndDecoderQueryReportMp3) {
  EXPECT_EQ(queryAudioFileDecoder(AudioFileFormat::MP3), AudioDecoderAvailability::Available);
  bool found = false;
  for (const auto& codec : getAudioFileCapabilities().codecs) {
    if (codec.format == AudioFileFormat::MP3) {
      found = true;
      EXPECT_TRUE(codec.documented_read_support);
    }
  }
  EXPECT_TRUE(found);
}

// ---- R14 seek ----------------------------------------------------------------------------------

TEST_F(Mp3Test, SeekIsBitIdenticalToSequentialDecodeForEveryCorpusFile) {
  for (const CorpusRow& corpus : kCorpus) {
    SCOPED_TRACE(corpus.name);
    const auto path = fixture(corpus.name);
    Decoded reference;
    ASSERT_TRUE(decodeAll(path, reference));
    expectSeeksBitIdentical(path, reference);
  }
}

TEST_F(Mp3Test, SeekAcrossManyFramesOfALongerStreamIsBitIdentical) {
  // Six copies of the 128 kbps audio frames: a stream long enough for the pre-roll to start
  // well inside the file, with no tag, so the length is whole frames.
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  ASSERT_GT(frames.starts.size(), 2u);
  const Bytes audio = slice(bytes, frames.starts[1], frames.end);
  Bytes longer;
  for (int copy = 0; copy < 6; ++copy) {
    append(longer, audio);
  }
  const auto path = writeBytes(dir_, "longer.mp3", longer);
  Decoded reference;
  ASSERT_TRUE(decodeAll(path, reference));
  EXPECT_EQ(reference.metadata.duration_samples,
            static_cast<int64_t>(6 * (frames.starts.size() - 1) * kFrameSamplesMpeg1));
  EXPECT_FALSE(reference.metadata.gapless_info_present);
  expectSeeksBitIdentical(path, reference);
}

// ---- R10 refusals --------------------------------------------------------------------------

TEST_F(Mp3Test, LayerTwoIsRefusedAsUnsupported) {
  const auto path = fixture("mp2_ffmpeg_stereo_44100.mp2");
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path.string());
  EXPECT_EQ(opened.error, SessionGraphError::NotSupported);
  EXPECT_EQ(opened.errorMessage.rfind(audio_io::kUnsupportedPrefix, 0), 0u) << opened.errorMessage;
  const auto probed = probeAudioFile(path.string());
  EXPECT_EQ(probed.error, SessionGraphError::NotSupported);
  EXPECT_EQ(probed.errorMessage.rfind(audio_io::kUnsupportedPrefix, 0), 0u);
}

TEST_F(Mp3Test, FreeFormatBitRateIsRefusedAsUnsupported) {
  Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100_noinfo.mp3");
  const Boundaries frames = walkFrames(bytes);
  ASSERT_GT(frames.starts.size(), 10u);
  for (const size_t start : frames.starts) {
    bytes[start + 2] = static_cast<std::uint8_t>(bytes[start + 2] & 0x0F); // bit rate index 0
  }
  const auto path = writeBytes(dir_, "free_format.mp3", bytes);
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path.string());
  EXPECT_EQ(opened.error, SessionGraphError::NotSupported);
  EXPECT_EQ(opened.errorMessage.rfind(audio_io::kUnsupportedPrefix, 0), 0u) << opened.errorMessage;
}

TEST_F(Mp3Test, StreamStopsAtTheFirstFrameOfAnotherVersionOrSampleRate) {
  const Bytes first = fixtureBytes("mp3_cbr128_stereo_44100_noinfo.mp3");
  const Boundaries first_frames = walkFrames(first);
  constexpr size_t kKept = 20;
  ASSERT_GT(first_frames.starts.size(), kKept + 1);
  const Bytes head = slice(first, first_frames.starts[0], first_frames.starts[kKept]);

  Decoded whole;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100_noinfo.mp3"), whole));

  for (const char* other_name : {"mp3_mpeg2_mono_22050.mp3", "mp3_vbr_v2_stereo_48000.mp3"}) {
    SCOPED_TRACE(other_name);
    const Bytes other = fixtureBytes(other_name);
    Bytes joined = head;
    append(joined, slice(other, 0, other.size()));
    const auto path = writeBytes(dir_, "joined.mp3", joined);
    Decoded decoded;
    ASSERT_TRUE(decodeAll(path, decoded));
    EXPECT_EQ(decoded.metadata.sample_rate, 44100u);
    EXPECT_EQ(decoded.metadata.duration_samples, static_cast<int64_t>(kKept * kFrameSamplesMpeg1));
    EXPECT_TRUE(decoded.metadata.stream_truncated);
    EXPECT_GT(decoded.metadata.undecoded_bytes, 0u);
    ASSERT_GE(whole.pcm.size(), decoded.pcm.size());
    EXPECT_EQ(std::memcmp(decoded.pcm.data(), whole.pcm.data(), decoded.pcm.size() * sizeof(float)),
              0);
    expectProbeMatchesOpen(path);
  }
}

TEST_F(Mp3Test, ContentThatIsNotAudioFailsToOpen) {
  auto reader = createAudioFileReader();
  const auto zero = writeBytes(dir_, "empty.mp3", Bytes{});
  const auto opened = reader->open(zero.string());
  EXPECT_EQ(opened.error, SessionGraphError::InternalError);
  EXPECT_EQ(opened.errorMessage.rfind(audio_io::kOpenFailedPrefix, 0), 0u);

  const auto text = writeBytes(dir_, "text.mp3", Bytes(2000, static_cast<std::uint8_t>('x')));
  EXPECT_EQ(reader->open(text.string()).error, SessionGraphError::InternalError);
  EXPECT_EQ(probeAudioFile(text.string()).error, SessionGraphError::InternalError);
}

// ---- Malformed inputs made from the fixtures ----------------------------------------------

TEST_F(Mp3Test, TagFrameWithNoAudioIsAnInvalidFormat) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  const auto path = writeBytes(dir_, "tag_only.mp3", slice(bytes, 0, frames.starts[1]));
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path.string());
  EXPECT_EQ(opened.error, SessionGraphError::InvalidParameter);
  EXPECT_EQ(opened.errorMessage, audio_io::kInvalidFormatMessage);
  EXPECT_EQ(probeAudioFile(path.string()).error, SessionGraphError::InvalidParameter);
}

TEST_F(Mp3Test, FileCutInsideAFrameDecodesTheCompleteFramesWithoutTheTrailingTrim) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  constexpr size_t kComplete = 21; // audio frames before the cut
  ASSERT_GT(frames.starts.size(), kComplete + 2);
  const size_t cut = frames.starts[1 + kComplete] + 200; // 200 bytes into the next frame
  const auto path = writeBytes(dir_, "cut.mp3", slice(bytes, 0, cut));

  Decoded cut_decoded;
  ASSERT_TRUE(decodeAll(path, cut_decoded));
  EXPECT_EQ(cut_decoded.metadata.leading_trim_frames, 1105u);
  EXPECT_EQ(cut_decoded.metadata.trailing_trim_frames, 0u);
  EXPECT_TRUE(cut_decoded.metadata.gapless_info_present);
  EXPECT_EQ(cut_decoded.metadata.duration_samples,
            static_cast<int64_t>(kComplete * kFrameSamplesMpeg1) - 1105);
  EXPECT_TRUE(cut_decoded.metadata.stream_truncated);
  EXPECT_EQ(cut_decoded.metadata.undecoded_bytes, 200u);
  expectProbeMatchesOpen(path);

  // The same samples as the whole file's first frames.
  Decoded whole;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100.mp3"), whole));
  EXPECT_EQ(
      std::memcmp(cut_decoded.pcm.data(), whole.pcm.data(), cut_decoded.pcm.size() * sizeof(float)),
      0);
}

TEST_F(Mp3Test, TrailingTagsDoNotTurnACutFrameIntoACompleteOne) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100_noinfo.mp3");
  const Boundaries frames = walkFrames(bytes);
  constexpr size_t kComplete = 15;
  ASSERT_GT(frames.starts.size(), kComplete + 2);
  // 300 bytes of the next 417-byte frame plus a 128-byte tag would span a whole frame.
  const Bytes cut = slice(bytes, 0, frames.starts[kComplete] + 300);

  Bytes id3v1(128, 0);
  std::memcpy(id3v1.data(), "TAG", 3);
  Bytes ape(32 + 64, 0);
  std::memcpy(ape.data() + 64, "APETAGEX", 8);
  ape[64 + 8] = 0xD0; // version 2000, little endian
  ape[64 + 9] = 0x07;
  ape[64 + 12] = 96; // tag size: items and footer, no header
  // Flags stay 0: this is a footer and the tag has no header.

  struct Variant {
    const char* name;
    Bytes tail;
  };
  Bytes id3v1_then_ape = ape;
  append(id3v1_then_ape, id3v1);
  const std::vector<Variant> variants = {
      {"none", {}}, {"id3v1", id3v1}, {"apev2", ape}, {"apev2 then id3v1", id3v1_then_ape}};
  int64_t expected_duration = -1;
  for (const Variant& variant : variants) {
    SCOPED_TRACE(variant.name);
    Bytes file = cut;
    append(file, variant.tail);
    const auto path = writeBytes(dir_, "tagged.mp3", file);
    Decoded decoded;
    ASSERT_TRUE(decodeAll(path, decoded));
    EXPECT_EQ(decoded.metadata.duration_samples,
              static_cast<int64_t>(kComplete * kFrameSamplesMpeg1));
    if (expected_duration < 0) {
      expected_duration = decoded.metadata.duration_samples;
    }
    EXPECT_EQ(decoded.metadata.duration_samples, expected_duration);
    EXPECT_TRUE(decoded.metadata.stream_truncated);
    EXPECT_EQ(decoded.metadata.undecoded_bytes, 300u);
    expectProbeMatchesOpen(path);
  }
}

// ---- End of stream: recognised trailers versus an unexplained stop -----------------------------

Bytes id3v1Tag() {
  Bytes tag(128, 0);
  std::memcpy(tag.data(), "TAG", 3);
  return tag;
}

Bytes apeV2Footer() {
  Bytes ape(32 + 64, 0);
  std::memcpy(ape.data() + 64, "APETAGEX", 8);
  ape[64 + 8] = 0xD0; // version 2000, little endian
  ape[64 + 9] = 0x07;
  ape[64 + 12] = 96; // tag size: items and footer, no header
  return ape;
}

Bytes lyrics3v2Tag() {
  const std::string body = "LYRICSBEGININD0000210LYR00010a la la la";
  // The size field is six decimal digits, zero padded.
  std::string size = std::to_string(body.size());
  size.insert(0, 6 - size.size(), '0');
  const std::string tag = body + size + "LYRICS200";
  return Bytes(tag.begin(), tag.end());
}

Bytes lyrics3v1Tag() {
  const std::string tag = "LYRICSBEGIN[00:01]la la laLYRICSEND";
  return Bytes(tag.begin(), tag.end());
}

TEST_F(Mp3Test, RecognisedTrailersEndTheStreamWithoutTruncation) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  const Bytes audio = slice(bytes, 0, frames.end);
  Decoded whole;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100.mp3"), whole));
  ASSERT_FALSE(whole.metadata.stream_truncated);

  struct Variant {
    const char* name;
    std::vector<Bytes> tags; // in file order
  };
  const std::vector<Variant> variants = {
      {"none", {}},
      {"id3v1", {id3v1Tag()}},
      {"apev2", {apeV2Footer()}},
      {"lyrics3 v2 then id3v1", {lyrics3v2Tag(), id3v1Tag()}},
      {"lyrics3 v1 then id3v1", {lyrics3v1Tag(), id3v1Tag()}},
      {"apev2, lyrics3 v2, id3v1", {apeV2Footer(), lyrics3v2Tag(), id3v1Tag()}},
  };
  for (const Variant& variant : variants) {
    SCOPED_TRACE(variant.name);
    Bytes file = audio;
    for (const Bytes& tag : variant.tags) {
      append(file, tag);
    }
    const auto path = writeBytes(dir_, "trailers.mp3", file);
    Decoded decoded;
    ASSERT_TRUE(decodeAll(path, decoded));
    EXPECT_FALSE(decoded.metadata.stream_truncated);
    EXPECT_EQ(decoded.metadata.undecoded_bytes, 0u);
    EXPECT_EQ(decoded.metadata.duration_samples, whole.metadata.duration_samples);
    EXPECT_EQ(decoded.metadata.trailing_trim_frames, whole.metadata.trailing_trim_frames);
    EXPECT_EQ(decoded.pcm, whole.pcm);
    expectProbeMatchesOpen(path);
  }
}

TEST_F(Mp3Test, MidFileDamageReportsTheUndecodedBytesAndEndsOnTheLastDecodedSample) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  constexpr size_t kDamaged = 12; // starts[0] is the Info frame: 11 audio frames survive
  ASSERT_GT(frames.starts.size(), kDamaged + 4);
  Bytes damaged = slice(bytes, 0, frames.end);
  std::fill_n(damaged.begin() + static_cast<std::ptrdiff_t>(frames.starts[kDamaged]), 4, 0x00);
  append(damaged, id3v1Tag());
  const auto path = writeBytes(dir_, "damaged.mp3", damaged);

  Decoded decoded;
  ASSERT_TRUE(decodeAll(path, decoded));
  EXPECT_TRUE(decoded.metadata.stream_truncated);
  EXPECT_EQ(decoded.metadata.undecoded_bytes, frames.end - frames.starts[kDamaged]);
  // The stated frame count no longer matches: no padding trim, and the
  // duration ends on the last sample decoded before the damage.
  EXPECT_EQ(decoded.metadata.trailing_trim_frames, 0u);
  EXPECT_EQ(decoded.metadata.duration_samples,
            static_cast<int64_t>((kDamaged - 1) * kFrameSamplesMpeg1) - 1105);
  expectProbeMatchesOpen(path);

  Decoded whole;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100.mp3"), whole));
  ASSERT_GE(whole.pcm.size(), decoded.pcm.size());
  EXPECT_EQ(std::memcmp(decoded.pcm.data(), whole.pcm.data(), decoded.pcm.size() * sizeof(float)),
            0);
}

TEST_F(Mp3Test, TruncatedTailBehindATrailerIsStillReported) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  const size_t last = frames.starts.back();
  // The final frame loses its last 100 bytes, then an ID3v1 tag follows.
  Bytes cut = slice(bytes, 0, frames.end - 100);
  append(cut, id3v1Tag());
  const auto path = writeBytes(dir_, "cut_tail.mp3", cut);

  Decoded decoded;
  ASSERT_TRUE(decodeAll(path, decoded));
  EXPECT_TRUE(decoded.metadata.stream_truncated);
  EXPECT_EQ(decoded.metadata.undecoded_bytes, frames.end - 100 - last);
  EXPECT_EQ(decoded.metadata.trailing_trim_frames, 0u);
  EXPECT_EQ(decoded.metadata.duration_samples,
            static_cast<int64_t>((frames.starts.size() - 2) * kFrameSamplesMpeg1) - 1105);
  expectProbeMatchesOpen(path);
}

TEST_F(Mp3Test, AppendedId3v24TagWithFooterIsIgnored) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100_noinfo.mp3");
  const Boundaries frames = walkFrames(bytes);
  const Bytes cut = slice(bytes, 0, frames.starts[12] + 300);
  Bytes tag = {'I', 'D', '3', 4, 0, 0x10, 0, 0, 0, 90};
  tag.resize(10 + 90, 0);
  const Bytes footer = {'3', 'D', 'I', 4, 0, 0x10, 0, 0, 0, 90};
  append(tag, footer);
  Bytes file = cut;
  append(file, tag);
  const auto path = writeBytes(dir_, "appended_id3v2.mp3", file);
  Decoded decoded;
  ASSERT_TRUE(decodeAll(path, decoded));
  EXPECT_EQ(decoded.metadata.duration_samples, static_cast<int64_t>(12 * kFrameSamplesMpeg1));
}

TEST_F(Mp3Test, ExtraFramesAfterTheTaggedCountAreDecodedWithoutTheTrailingTrim) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  const Boundaries frames = walkFrames(bytes);
  Bytes longer = slice(bytes, 0, frames.end);
  append(longer, slice(bytes, frames.starts[1], frames.starts[6])); // five more frames
  const auto path = writeBytes(dir_, "extended.mp3", longer);
  Decoded decoded;
  ASSERT_TRUE(decodeAll(path, decoded));
  EXPECT_EQ(decoded.metadata.trailing_trim_frames, 0u);
  EXPECT_EQ(decoded.metadata.leading_trim_frames, 1105u);
  EXPECT_EQ(decoded.metadata.duration_samples,
            static_cast<int64_t>((frames.starts.size() - 1 + 5) * kFrameSamplesMpeg1) - 1105);
}

TEST_F(Mp3Test, ID3v2TagPrependedToAFileLeavesTheDecodeUnchanged) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  // A 10-byte ID3v2.3 header stating 256 bytes of tag body (synchsafe 0x02 0x00), then the body.
  const uint8_t header[] = {'I', 'D', '3', 3, 0, 0, 0, 0, 0x02, 0x00};
  Bytes tagged(10 + 256, 0x41);
  std::copy(std::begin(header), std::end(header), tagged.begin());
  append(tagged, bytes);
  Decoded plain;
  Decoded with_tag;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100.mp3"), plain));
  ASSERT_TRUE(decodeAll(writeBytes(dir_, "tagged.mp3", tagged), with_tag));
  EXPECT_EQ(with_tag.pcm, plain.pcm);
  EXPECT_EQ(with_tag.metadata.duration_samples, 44100);
}

TEST_F(Mp3Test, GarbageBeforeTheFirstFrameIsSkippedUpToTheScanLimit) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  Decoded plain;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100.mp3"), plain));

  // Bytes without 0xFF, so the garbage holds no frame sync.
  const auto garbage = [](size_t count) {
    Bytes junk(count);
    uint32_t state = 12345;
    for (std::uint8_t& byte : junk) {
      state = state * 1664525u + 1013904223u;
      byte = static_cast<std::uint8_t>((state >> 16) & 0x7Fu);
    }
    return junk;
  };

  for (const size_t count : {size_t{1}, size_t{4000}, audio_io::mp3::kMaxLeadingGarbageBytes}) {
    SCOPED_TRACE(count);
    Bytes file = garbage(count);
    append(file, bytes);
    Decoded decoded;
    ASSERT_TRUE(decodeAll(writeBytes(dir_, "garbage.mp3", file), decoded));
    EXPECT_EQ(decoded.pcm, plain.pcm);
    EXPECT_EQ(decoded.metadata.duration_samples, 44100);
  }

  for (const size_t count : {audio_io::mp3::kMaxLeadingGarbageBytes + 1, size_t{100000}}) {
    SCOPED_TRACE(count);
    Bytes file = garbage(count);
    append(file, bytes);
    const auto path = writeBytes(dir_, "too_much_garbage.mp3", file);
    auto reader = createAudioFileReader();
    const auto opened = reader->open(path.string());
    EXPECT_EQ(opened.error, SessionGraphError::InternalError);
    EXPECT_EQ(opened.errorMessage.rfind(audio_io::kOpenFailedPrefix, 0), 0u);
  }
}

TEST_F(Mp3Test, VbriFrameIsNotAudioAndCarriesNoTrim) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100_noinfo.mp3");
  const Boundaries frames = walkFrames(bytes);
  ASSERT_GT(frames.starts.size(), 12u);
  // A frame with the stream's header, a silent body and a VBRI block at byte 36.
  const size_t size = frames.starts[1] - frames.starts[0];
  Bytes vbri(size, 0);
  std::memcpy(vbri.data(), bytes.data() + frames.starts[0], 4);
  vbri[2] = static_cast<std::uint8_t>(vbri[2] & ~0x02u); // no padding: the size just measured
  if ((bytes[frames.starts[0] + 2] & 0x02) != 0) {
    vbri.pop_back();
  }
  std::memcpy(vbri.data() + 36, "VBRI", 4);
  vbri[36 + 5] = 1; // version
  const uint32_t stated_frames = 20;
  vbri[36 + 17] = static_cast<std::uint8_t>(stated_frames);
  Bytes file = vbri;
  append(file, slice(bytes, frames.starts[0], frames.starts[20]));
  const auto path = writeBytes(dir_, "vbri.mp3", file);

  Decoded decoded;
  ASSERT_TRUE(decodeAll(path, decoded));
  EXPECT_EQ(decoded.metadata.duration_samples, static_cast<int64_t>(20 * kFrameSamplesMpeg1));
  EXPECT_FALSE(decoded.metadata.gapless_info_present);
  EXPECT_EQ(decoded.metadata.leading_trim_frames, 0u);
  EXPECT_EQ(decoded.metadata.trailing_trim_frames, 0u);
  Decoded whole;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100_noinfo.mp3"), whole));
  EXPECT_EQ(std::memcmp(decoded.pcm.data(), whole.pcm.data(), decoded.pcm.size() * sizeof(float)),
            0);
}

TEST_F(Mp3Test, XingFrameWithoutALameExtensionCarriesNoTrim) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100_noinfo.mp3");
  const Boundaries frames = walkFrames(bytes);
  const size_t size = frames.starts[1] - frames.starts[0];
  Bytes xing(size, 0);
  std::memcpy(xing.data(), bytes.data() + frames.starts[0], 4);
  xing[2] = static_cast<std::uint8_t>(xing[2] & ~0x02u);
  if ((bytes[frames.starts[0] + 2] & 0x02) != 0) {
    xing.pop_back();
  }
  std::memcpy(xing.data() + 36, "Xing", 4);
  xing[36 + 7] = 0x01; // frame count only
  xing[36 + 11] = 20;
  Bytes file = xing;
  append(file, slice(bytes, frames.starts[0], frames.starts[20]));
  Decoded decoded;
  ASSERT_TRUE(decodeAll(writeBytes(dir_, "xing_only.mp3", file), decoded));
  EXPECT_EQ(decoded.metadata.duration_samples, static_cast<int64_t>(20 * kFrameSamplesMpeg1));
  EXPECT_FALSE(decoded.metadata.gapless_info_present);
}

TEST_F(Mp3Test, ReadAfterOpenAndSeekDoesNotAllocate) {
  auto reader = createAudioFileReader();
  const auto path = fixture("mp3_cbr128_stereo_44100.mp3");
  ASSERT_TRUE(reader->open(path.string()).isOk());
  std::vector<float> buffer(512 * 2);
  RtGuardState::reset();
  size_t total = 0;
  for (int round = 0; round < 2; ++round) {
    for (;;) {
      Result<size_t> read;
      {
        RtSection section;
        read = reader->readSamples(buffer.data(), 512);
      }
      ASSERT_TRUE(read.isOk());
      if (read.value == 0) {
        break;
      }
      total += read.value;
    }
    ASSERT_EQ(reader->seek(round == 0 ? 20000 : 1), SessionGraphError::OK);
  }
  EXPECT_GT(total, 44100u);
  if (!orpheus::tests::support::kStlDebugAllocatesProxies) {
    EXPECT_EQ(RtGuardState::allocViolations(), 0u);
    EXPECT_EQ(RtGuardState::deallocViolations(), 0u);
  }
}

// ---- R15: paths ---------------------------------------------------------------------------

namespace {

std::string utf8String(const std::filesystem::path& path) {
  const std::u8string text = path.u8string();
  return std::string(text.begin(), text.end());
}

// Windows needs the extended-length prefix to create files below MAX_PATH-deep paths; the reader
// under test is given the plain path and must cope with it itself.
std::filesystem::path forFileSystem(const std::filesystem::path& path) {
#if defined(_WIN32)
  const std::wstring text = std::filesystem::absolute(path).native();
  return text.rfind(L"\\\\?\\", 0) == 0 ? std::filesystem::path(text)
                                        : std::filesystem::path(L"\\\\?\\" + text);
#else
  return path;
#endif
}

} // namespace

TEST_F(Mp3Test, FilesBehindUnicodeAndVeryLongPathsProbeOpenAndRead) {
  const Bytes bytes = fixtureBytes("mp3_cbr128_stereo_44100.mp3");
  Decoded plain;
  ASSERT_TRUE(decodeAll(fixture("mp3_cbr128_stereo_44100.mp3"), plain));

  // Cyrillic, CJK and U+1F3B5 (a surrogate pair in UTF-16).
  const std::filesystem::path unicode_dir =
      dir_.path() /
      std::filesystem::path(u8"\u0442\u0435\u0441\u0442-\u30c6\u30b9\u30c8-\U0001F3B5");
  std::filesystem::path long_dir = dir_.path();
  for (int level = 0; long_dir.native().size() < 300; ++level) {
    long_dir /= std::string(40, static_cast<char>('a' + level % 26));
  }
  ASSERT_GT(long_dir.native().size(), 260u);

  for (const std::filesystem::path& directory : {unicode_dir, long_dir}) {
    ASSERT_TRUE(std::filesystem::create_directories(forFileSystem(directory)));
    const std::filesystem::path file = directory / std::filesystem::path(u8"\u97f3\u58f0.mp3");
    WriteFileBytes(forFileSystem(file), bytes);
    const std::string path = utf8String(file);
    SCOPED_TRACE(path);

    const auto probed = probeAudioFile(path);
    ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
    EXPECT_EQ(probed.value.duration_samples, 44100);
    auto reader = createAudioFileReader();
    const auto opened = reader->open(path);
    ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
    EXPECT_EQ(opened.value.file_hash_sha256.size(), 64u);
    std::vector<float> samples(4096 * 2);
    ASSERT_TRUE(reader->seek(20000) == SessionGraphError::OK);
    const auto read = reader->readSamples(samples.data(), 4096);
    ASSERT_TRUE(read.isOk());
    ASSERT_EQ(read.value, 4096u);
    EXPECT_EQ(std::memcmp(samples.data(), plain.pcm.data() + 20000 * 2, 4096 * 2 * sizeof(float)),
              0);
  }
}
