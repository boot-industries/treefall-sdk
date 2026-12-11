// SPDX-License-Identifier: MIT
// AAC-LC in MP4/M4A (R10, R12, R14, R17, R18). Three groups:
//  - fake packet decoder (every platform): gapless arithmetic, seek arithmetic,
//    container layouts, refusals, corrupt and fuzzed files;
//  - unavailable decoder (every platform through a fake; the real registry where
//    the system has no AAC decoder);
//  - the operating-system decoder against the committed corpus (skipped with a
//    reason where it is unavailable; must not skip on macOS).

#include "../support/audio_compare.hpp"
#include "../support/audio_fixtures.hpp"
#include "../support/decode_evidence.hpp"
#include "../support/fnv1a64.hpp"
#include "../support/synth.hpp"
#include "../support/unique_temp_dir.hpp"
#include "aac_test_mp4.hpp"

#include "audio_io/decoders/aac_decoder.h"
#include "audio_io/decoders/audio_decoder.h"

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace orpheus;
using namespace orpheus::tests::aac;
using orpheus::audio_io::AacConfig;
using orpheus::audio_io::AacDecoder;
using orpheus::audio_io::AacPacketDecoderProvider;
using orpheus::audio_io::AudioDecoderEntry;
using orpheus::audio_io::IAacPacketDecoder;
using orpheus::audio_io::IAudioDecoder;
namespace support = orpheus::tests::support;

constexpr int64_t kFrames = static_cast<int64_t>(audio_io::kAacFramesPerPacket);

// ---------------------------------------------------------------------------
// Fake packet decoder: PCM is a function of the packet index (first four bytes
// of the access unit) and, for the first 256 frames of a packet, of the packet
// decoded before it, like the overlap of a real transform codec. A decoder
// that skips the pre-roll therefore returns different samples. With
// `hold_packets` set it holds that many access units of output back, as the
// Windows transform holds the first one, and hands them out from drain().

float fakeSample(int64_t packet, int64_t previous, int64_t frame_in_packet, uint16_t channel) {
  const int64_t k = packet * kFrames + frame_in_packet;
  const float base = static_cast<float>(((k * 37 + channel * 101) % 4001) - 2000) / 2048.0f;
  const float overlap =
      frame_in_packet < 256 ? static_cast<float>((previous + 2) % 13) / 64.0f : 0.0f;
  return base + overlap;
}

struct FakeStats {
  std::atomic<int> decodes{0};
  std::atomic<int> configures{0};
  std::atomic<int> resets{0};
  std::atomic<int64_t> fail_packet{-1};
  std::atomic<int> hold_packets{0};
};

FakeStats& stats() {
  static FakeStats instance;
  return instance;
}

class FakePacketDecoder final : public IAacPacketDecoder {
public:
  SessionGraphError configure(const AacConfig& config, std::string&) override {
    channels_ = config.channels;
    previous_ = -1;
    held_.clear();
    ++stats().configures;
    return SessionGraphError::OK;
  }
  void reset() noexcept override {
    previous_ = -1;
    held_.clear();
    ++stats().resets;
  }
  Result<size_t> drain(float* out) override {
    Result<size_t> result;
    result.value = handOut(out);
    return result;
  }
  Result<size_t> decode(const uint8_t* packet, size_t size, float* out) override {
    Result<size_t> result;
    result.value = 0;
    ++stats().decodes;
    const int64_t index = size >= 4 ? (static_cast<int64_t>(packet[0]) << 24) |
                                          (static_cast<int64_t>(packet[1]) << 16) |
                                          (static_cast<int64_t>(packet[2]) << 8) | packet[3]
                                    : -1;
    if (index == stats().fail_packet.load()) {
      result.error = SessionGraphError::InternalError;
      result.errorMessage = "fake decode failure";
      return result;
    }
    std::vector<float> pcm(static_cast<size_t>(kFrames) * channels_);
    for (int64_t j = 0; j < kFrames; ++j) {
      for (uint16_t c = 0; c < channels_; ++c) {
        pcm[static_cast<size_t>(j) * channels_ + c] = fakeSample(index, previous_, j, c);
      }
    }
    previous_ = index;
    held_.push_back(std::move(pcm));
    if (held_.size() > static_cast<size_t>(stats().hold_packets.load())) {
      result.value = handOut(out);
    }
    return result;
  }

private:
  size_t handOut(float* out) {
    if (held_.empty()) {
      return 0;
    }
    std::copy(held_.front().begin(), held_.front().end(), out);
    held_.pop_front();
    return static_cast<size_t>(kFrames);
  }

  uint16_t channels_ = 0;
  int64_t previous_ = -1;
  std::deque<std::vector<float>> held_;
};

std::unique_ptr<IAacPacketDecoder> createFakePacketDecoder() {
  return std::make_unique<FakePacketDecoder>();
}
AudioDecoderAvailability fakeAvailable() noexcept {
  return AudioDecoderAvailability::Available;
}
AudioDecoderAvailability fakeUnavailable() noexcept {
  return AudioDecoderAvailability::UnavailableOnThisSystem;
}

const AacPacketDecoderProvider kFakeProvider{"Fake AAC", createFakePacketDecoder, fakeAvailable};
const AacPacketDecoderProvider kMissingProvider{"Fake AAC (not installed)", nullptr,
                                                fakeUnavailable};

std::unique_ptr<IAudioDecoder> createWithFake() {
  return std::make_unique<AacDecoder>(kFakeProvider);
}
std::unique_ptr<IAudioDecoder> createWithMissing() {
  return std::make_unique<AacDecoder>(kMissingProvider);
}

const AudioDecoderEntry kFakeEntry{AudioFileFormat::AAC, "AAC (fake)", audio_io::sniffAacInMp4,
                                   createWithFake, fakeAvailable};
const AudioDecoderEntry kMissingEntry{AudioFileFormat::AAC, "AAC (missing)",
                                      audio_io::sniffAacInMp4, createWithMissing, fakeUnavailable};

// ---------------------------------------------------------------------------

void writeFile(const std::filesystem::path& path, const Bytes& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

/// Expected audible sample of a fake-decoded file.
float expectedSample(int64_t priming, int64_t frame, uint16_t channel) {
  const int64_t k = frame + priming;
  const int64_t packet = k / kFrames;
  return fakeSample(packet, packet == 0 ? -1 : packet - 1, k % kFrames, channel);
}

class AacFakeTest : public ::testing::Test {
protected:
  void SetUp() override {
    audio_io::setAudioDecoderOverrideForTesting(&kFakeEntry);
    stats().decodes = 0;
    stats().fail_packet = -1;
    stats().hold_packets = 0;
  }
  void TearDown() override {
    audio_io::setAudioDecoderOverrideForTesting(nullptr);
  }

  std::string write(const Bytes& bytes, const char* name = "t.m4a") {
    const std::filesystem::path path = dir_.path() / name;
    writeFile(path, bytes);
    return path.string();
  }
  std::string write(const Mp4Spec& spec, const char* name = "t.m4a") {
    return write(buildMp4(spec), name);
  }

  AudioFileMetadata open(const Mp4Spec& spec) {
    reader_ = createAudioFileReader();
    const auto opened = reader_->open(write(spec));
    EXPECT_TRUE(opened.isOk()) << opened.errorMessage;
    return opened.value;
  }

  /// Reads `count` frames from `position` and compares them with the formula.
  void expectFrames(int64_t priming, uint16_t channels, int64_t position, size_t count) {
    ASSERT_EQ(reader_->seek(position), SessionGraphError::OK);
    ASSERT_EQ(reader_->getCurrentPosition(), position);
    std::vector<float> buffer(count * channels);
    const auto read = reader_->readSamples(buffer.data(), count);
    ASSERT_TRUE(read.isOk()) << read.errorMessage;
    ASSERT_EQ(read.value, count) << "position " << position;
    EXPECT_EQ(reader_->getCurrentPosition(), position + static_cast<int64_t>(count));
    for (size_t f = 0; f < count; ++f) {
      for (uint16_t c = 0; c < channels; ++c) {
        ASSERT_EQ(buffer[f * channels + c],
                  expectedSample(priming, position + static_cast<int64_t>(f), c))
            << "position " << position << " frame " << f << " channel " << c;
      }
    }
  }

  support::UniqueTempDir dir_{"audio_file_aac"};
  std::unique_ptr<IAudioFileReader> reader_;
};

Mp4Spec stereo67() {
  Mp4Spec spec;
  spec.packets = 67; // 68608 decoded frames
  return spec;
}

// ---------------------------------------------------------------------------
// R12: where the trims come from.

TEST_F(AacFakeTest, ITunSmpbAloneSetsPrimingValidLengthAndRemainder) {
  Mp4Spec spec = stereo67();
  spec.smpb = SmpbSpec{2112, 346, 66150};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66150);
  EXPECT_EQ(m.leading_trim_frames, 2112u);
  EXPECT_EQ(m.trailing_trim_frames, 346u);
  EXPECT_TRUE(m.gapless_info_present);
  EXPECT_EQ(m.format, AudioFileFormat::AAC);
  EXPECT_EQ(m.codec, "AAC");
  EXPECT_TRUE(m.is_lossy);
  EXPECT_EQ(m.bit_depth, 0u);
  EXPECT_EQ(m.bit_rate_bps, 96000u);
  EXPECT_EQ(m.file_hash_sha256.size(), 64u);
  expectFrames(2112, 2, 0, 300);
}

TEST_F(AacFakeTest, ITunSmpbIsReadWhateverTheHexCaseOrTrailingWords) {
  Mp4Spec spec = stereo67();
  spec.smpb_text = " 00000000 00000840 0000015a 0000000000010266";
  EXPECT_EQ(open(spec).duration_samples, 66150);
  spec.smpb_text = " 00000000 00000840 0000015A 0000000000010266 00000000 00000000\n";
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66150);
  EXPECT_EQ(m.leading_trim_frames, 2112u);
}

TEST_F(AacFakeTest, EditListAloneMatchesTheTagWhenTheMovieTimescaleIsTheSampleRate) {
  Mp4Spec spec = stereo67();
  spec.elst = {ElstEntrySpec{2112, 66150}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66150);
  EXPECT_EQ(m.leading_trim_frames, 2112u);
  EXPECT_EQ(m.trailing_trim_frames, 346u);
  EXPECT_TRUE(m.gapless_info_present);
  expectFrames(2112, 2, 0, 300);
}

TEST_F(AacFakeTest, EditListInMillisecondsIsRefinedByTheMediaDurationWhenTheyAgree) {
  // Priming 1024, valid 66171 frames (1.50048 s). The movie timescale of 1000
  // rounds the segment to 1500 ms = 66150 frames; the media duration states
  // 1024 + 66171 exactly and lies within one movie tick (45 frames) of it.
  Mp4Spec spec;
  spec.packets = 66;
  spec.movie_timescale = 1000;
  spec.media_duration_frames = 1024 + 66171;
  spec.elst = {ElstEntrySpec{1024, 1500}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66171);
  EXPECT_EQ(m.leading_trim_frames, 1024u);
  EXPECT_EQ(m.trailing_trim_frames, static_cast<uint32_t>(66 * 1024 - 1024 - 66171));
}

TEST_F(AacFakeTest, EditListInMillisecondsKeepsItsOwnRescaledLengthWhenTheMediaDurationDisagrees) {
  Mp4Spec spec;
  spec.packets = 66; // media duration = all 67584 decoded frames, far from 1024 + 66150
  spec.movie_timescale = 1000;
  spec.elst = {ElstEntrySpec{1024, 1500}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66150);
  EXPECT_EQ(m.trailing_trim_frames, static_cast<uint32_t>(66 * 1024 - 1024 - 66150));
}

TEST_F(AacFakeTest, EditListWithSegmentZeroRunsToTheEndOfTheMedia) {
  Mp4Spec spec;
  spec.packets = 30;
  spec.elst = {ElstEntrySpec{1024, 0}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 30 * 1024 - 1024);
  EXPECT_EQ(m.trailing_trim_frames, 0u);
  EXPECT_TRUE(m.gapless_info_present);
}

TEST_F(AacFakeTest, TagWinsWhenTagAndEditListDisagree) {
  Mp4Spec spec = stereo67();
  spec.smpb = SmpbSpec{2112, 346, 66150};
  spec.elst = {ElstEntrySpec{1024, 60000}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66150);
  EXPECT_EQ(m.leading_trim_frames, 2112u);
  expectFrames(2112, 2, 0, 100);
}

TEST_F(AacFakeTest, IncoherentTagFallsBackToTheEditList) {
  Mp4Spec spec = stereo67();
  spec.smpb = SmpbSpec{2112, 0, 1'000'000}; // longer than the decoded frames
  spec.elst = {ElstEntrySpec{1024, 60000}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 60000);
  EXPECT_EQ(m.leading_trim_frames, 1024u);
  EXPECT_TRUE(m.gapless_info_present);
}

TEST_F(AacFakeTest, GarbledTagTextIsIgnored) {
  Mp4Spec spec = stereo67();
  spec.smpb_text = " 00000000 zzzzzzzz 0000015A 0000000000010266";
  spec.elst = {ElstEntrySpec{2112, 66150}};
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.duration_samples, 66150); // from the edit list
  spec.elst.clear();
  const AudioFileMetadata none = open(spec);
  EXPECT_FALSE(none.gapless_info_present);
}

TEST_F(AacFakeTest, NeitherSourceMeansNoTrimAndNoGaplessFlag) {
  const AudioFileMetadata m = open(stereo67());
  EXPECT_EQ(m.duration_samples, 67 * 1024);
  EXPECT_EQ(m.leading_trim_frames, 0u);
  EXPECT_EQ(m.trailing_trim_frames, 0u);
  EXPECT_FALSE(m.gapless_info_present);
  expectFrames(0, 2, 0, 500);
  expectFrames(0, 2, 67 * 1024 - 10, 10);
}

TEST_F(AacFakeTest, EditListsThatCannotBeHonouredAreRefusedUnlessTheTagDecides) {
  Mp4Spec spec = stereo67();
  const std::vector<std::vector<ElstEntrySpec>> unsupported = {
      {ElstEntrySpec{-1, 1000}, ElstEntrySpec{0, 60000}}, // leading silence
      {ElstEntrySpec{0, 30000}, ElstEntrySpec{40000, 30000}},
      {ElstEntrySpec{-1, 60000}},
      {ElstEntrySpec{1024, 60000, 2}}}; // rate 2
  for (const auto& elst : unsupported) {
    spec.elst = elst;
    auto reader = createAudioFileReader();
    const auto refused = reader->open(write(spec));
    EXPECT_EQ(refused.error, SessionGraphError::NotSupported) << refused.errorMessage;
    EXPECT_EQ(probeAudioFile(write(spec)).error, SessionGraphError::NotSupported);
  }
  spec.elst = unsupported[0];
  spec.smpb = SmpbSpec{2112, 346, 66150};
  EXPECT_EQ(open(spec).duration_samples, 66150);
}

// ---------------------------------------------------------------------------
// R14: seek arithmetic, with a decoder whose output depends on the previous
// packet.

TEST_F(AacFakeTest, SeekMatchesAnUninterruptedDecodeAtPacketBoundariesAndTheMiddle) {
  for (const uint32_t priming : {0u, 1u, 1023u, 1024u, 2112u}) {
    Mp4Spec spec;
    spec.packets = 40;
    spec.smpb = SmpbSpec{priming, 0, static_cast<uint64_t>(40 * 1024 - priming - 100)};
    const AudioFileMetadata m = open(spec);
    const int64_t duration = m.duration_samples;
    ASSERT_EQ(duration, 40 * 1024 - static_cast<int64_t>(priming) - 100);
    std::vector<int64_t> positions = {
        0,    1,    1023, 1024, 1025,         2047,           2048,
        2049, 4095, 4096, 4097, duration / 2, duration - 300, duration - 1};
    for (const int64_t position : positions) {
      const size_t count = static_cast<size_t>(std::min<int64_t>(300, duration - position));
      expectFrames(priming, 2, position, count);
    }
    // At the end: nothing to read, position equals the duration.
    ASSERT_EQ(reader_->seek(duration), SessionGraphError::OK);
    EXPECT_EQ(reader_->getCurrentPosition(), duration);
    float sample[2];
    EXPECT_EQ(reader_->readSamples(sample, 1).value, 0u);
    // Past the end clamps.
    ASSERT_EQ(reader_->seek(duration + 5000), SessionGraphError::OK);
    EXPECT_EQ(reader_->getCurrentPosition(), duration);
    ASSERT_EQ(reader_->seek(-17), SessionGraphError::OK);
    EXPECT_EQ(reader_->getCurrentPosition(), 0);
  }
}

TEST_F(AacFakeTest, ADecoderThatHoldsOutputBackReadsAndSeeksTheSameFrames) {
  // The Windows transform answers the first access unit with nothing and hands
  // its PCM out after the next one; the last access unit's PCM then comes only
  // from drain(). The audible frames, length and seeks must not change.
  for (const int hold : {1, 2}) {
    SCOPED_TRACE("hold " + std::to_string(hold));
    stats().hold_packets = hold;
    Mp4Spec spec;
    spec.packets = 40;
    spec.smpb = SmpbSpec{2112, 0, static_cast<uint64_t>(40 * 1024 - 2112 - 100)};
    const AudioFileMetadata m = open(spec);
    const int64_t duration = m.duration_samples;
    ASSERT_EQ(duration, 40 * 1024 - 2112 - 100);
    expectFrames(2112, 2, 0, static_cast<size_t>(duration)); // to the end, through drain()
    float sample[2];
    EXPECT_EQ(reader_->readSamples(sample, 1).value, 0u);
    for (const int64_t position :
         {int64_t{1}, int64_t{1023}, int64_t{2048}, duration / 2, duration - 1100, duration - 1}) {
      expectFrames(2112, 2, position,
                   static_cast<size_t>(std::min<int64_t>(1500, duration - position)));
    }
  }
}

TEST_F(AacFakeTest, TwoHundredSeededSeeksMatchTheFormula) {
  Mp4Spec spec;
  spec.packets = 90;
  spec.channels = 1;
  spec.smpb = SmpbSpec{2112, 0, static_cast<uint64_t>(90 * 1024 - 2112 - 700)};
  const AudioFileMetadata m = open(spec);
  std::mt19937_64 rng(0x5EEDu);
  for (int i = 0; i < 200; ++i) {
    const auto position = static_cast<int64_t>(rng() % static_cast<uint64_t>(m.duration_samples));
    const size_t count = static_cast<size_t>(
        std::min<int64_t>(1 + static_cast<int64_t>(rng() % 3000), m.duration_samples - position));
    expectFrames(2112, 1, position, count);
  }
}

TEST_F(AacFakeTest, ASeekDecodesPreRollPlusOnePacketsNeverFromTheStart) {
  Mp4Spec spec;
  spec.packets = 200;
  spec.smpb = SmpbSpec{2112, 0, static_cast<uint64_t>(200 * 1024 - 2112 - 50)};
  open(spec);
  float sample[2];
  // Audible frame 100000 is decoded frame 102112 in packet 99.
  stats().decodes = 0;
  ASSERT_EQ(reader_->seek(100000), SessionGraphError::OK);
  EXPECT_EQ(stats().decodes.load(), 0) << "a seek decodes lazily";
  ASSERT_EQ(reader_->readSamples(sample, 1).value, 1u);
  EXPECT_EQ(stats().decodes.load(), static_cast<int>(audio_io::kAacPreRollPackets) + 1);
  // Near the start there is less history to decode.
  stats().decodes = 0;
  ASSERT_EQ(reader_->seek(10), SessionGraphError::OK);
  ASSERT_EQ(reader_->readSamples(sample, 1).value, 1u);
  EXPECT_EQ(stats().decodes.load(),
            2); // decoded frame 2122 is in packet 2; packet 1 is the pre-roll
}

TEST_F(AacFakeTest, TheFilesRollDistanceRaisesThePreRoll) {
  Mp4Spec spec;
  spec.packets = 100;
  spec.roll_distance = -4;
  spec.smpb = SmpbSpec{0, 0, 100 * 1024 - 10};
  open(spec);
  float sample[2];
  stats().decodes = 0;
  ASSERT_EQ(reader_->seek(50 * 1024 + 7), SessionGraphError::OK);
  ASSERT_EQ(reader_->readSamples(sample, 1).value, 1u);
  EXPECT_EQ(stats().decodes.load(), 5);
  expectFrames(0, 2, 70 * 1024 + 3, 50);
}

TEST_F(AacFakeTest, SequentialReadsOfAnySizeReproduceTheWholeFile) {
  Mp4Spec spec;
  spec.packets = 25;
  spec.smpb = SmpbSpec{2112, 0, static_cast<uint64_t>(25 * 1024 - 2112 - 333)};
  const AudioFileMetadata m = open(spec);
  for (const size_t chunk : {size_t{1}, size_t{7}, size_t{1000}, size_t{1024}, size_t{4097}}) {
    ASSERT_EQ(reader_->seek(0), SessionGraphError::OK);
    int64_t frame = 0;
    std::vector<float> buffer(chunk * 2);
    for (;;) {
      const auto read = reader_->readSamples(buffer.data(), chunk);
      ASSERT_TRUE(read.isOk());
      if (read.value == 0) {
        break;
      }
      ASSERT_LE(read.value, chunk);
      for (size_t f = 0; f < read.value; ++f) {
        ASSERT_EQ(buffer[f * 2 + 1], expectedSample(2112, frame + static_cast<int64_t>(f), 1))
            << "chunk " << chunk << " frame " << frame + static_cast<int64_t>(f);
      }
      frame += static_cast<int64_t>(read.value);
      if (chunk == 1 && frame > 3000) {
        frame = -1;
        break;
      }
    }
    if (frame >= 0) {
      EXPECT_EQ(frame, m.duration_samples) << "chunk " << chunk;
    }
  }
}

TEST_F(AacFakeTest, BackwardWindowAndPositionRestoreWorkThroughTheFrontEnd) {
  Mp4Spec spec;
  spec.packets = 30;
  spec.smpb = SmpbSpec{2112, 0, static_cast<uint64_t>(30 * 1024 - 2112 - 10)};
  const AudioFileMetadata m = open(spec);
  ASSERT_EQ(reader_->seek(5000), SessionGraphError::OK);
  std::vector<float> window(100 * 2);
  const auto read = reader_->readSamplesEndingAt(m.duration_samples - 1, window.data(), 100);
  ASSERT_TRUE(read.isOk()) << read.errorMessage;
  ASSERT_EQ(read.value, 100u);
  EXPECT_EQ(window[0], expectedSample(2112, m.duration_samples - 100, 0));
  EXPECT_EQ(window[199], expectedSample(2112, m.duration_samples - 1, 1));
  EXPECT_EQ(reader_->getCurrentPosition(), 5000);
  std::vector<float> next(10 * 2);
  ASSERT_EQ(reader_->readSamples(next.data(), 10).value, 10u);
  EXPECT_EQ(next[0], expectedSample(2112, 5000, 0));
}

TEST_F(AacFakeTest, ADecodeFailureSurfacesAsAReadErrorAndFramesBeforeItAreKept) {
  Mp4Spec spec;
  spec.packets = 10;
  spec.smpb = SmpbSpec{0, 0, 10 * 1024};
  open(spec);
  stats().fail_packet = 4;
  std::vector<float> buffer(8192 * 2);
  const auto first = reader_->readSamples(buffer.data(), 8192);
  ASSERT_TRUE(first.isOk());
  EXPECT_EQ(first.value, 4u * 1024u);
  const auto second = reader_->readSamples(buffer.data(), 8192);
  EXPECT_EQ(second.error, SessionGraphError::InternalError);
  EXPECT_EQ(second.errorMessage.rfind(audio_io::kReadFailedPrefix, 0), 0u) << second.errorMessage;
}

// ---------------------------------------------------------------------------
// Container layouts: the same audio however the boxes are arranged.

TEST_F(AacFakeTest, EveryLayoutOfTheSameAudioDecodesIdentically) {
  struct Variant {
    const char* name;
    void (*apply)(Mp4Spec&);
  };
  const Variant variants[] = {
      {"moov before mdat", [](Mp4Spec&) {}},
      {"moov after mdat", [](Mp4Spec& s) { s.moov_last = true; }},
      {"co64 chunk offsets", [](Mp4Spec& s) { s.co64 = true; }},
      {"64-bit mdat size", [](Mp4Spec& s) { s.mdat_largesize = true; }},
      {"mdat size 0 (to the end)", [](Mp4Spec& s) { s.mdat_size_zero = true; }},
      {"one packet per chunk", [](Mp4Spec& s) { s.packets_per_chunk = 1; }},
      {"uniform packet size", [](Mp4Spec& s) { s.uniform_packet_size = true; }},
      {"all packets in one chunk", [](Mp4Spec& s) { s.packets_per_chunk = 1000; }},
      {"SBR extension present but off", [](Mp4Spec& s) { s.sbr_signalling = 1; }},
      {"48 kHz mono",
       [](Mp4Spec& s) {
         s.sample_rate = 48000;
         s.channels = 1;
       }},
  };
  for (const Variant& variant : variants) {
    SCOPED_TRACE(variant.name);
    Mp4Spec spec;
    spec.packets = 20;
    variant.apply(spec);
    spec.smpb = SmpbSpec{2112, 0, static_cast<uint64_t>(20 * 1024 - 2112 - 60)};
    const AudioFileMetadata m = open(spec);
    ASSERT_EQ(m.duration_samples, 20 * 1024 - 2112 - 60);
    ASSERT_EQ(m.num_channels, spec.channels);
    ASSERT_EQ(m.sample_rate, spec.sample_rate);
    expectFrames(2112, spec.channels, 0, 3000);
    expectFrames(2112, spec.channels, m.duration_samples - 400, 400);
  }
}

TEST_F(AacFakeTest, ProbeAgreesWithOpenAndNeedsNoDecoder) {
  Mp4Spec spec = stereo67();
  spec.smpb = SmpbSpec{2112, 346, 66150};
  const std::string path = write(spec);
  const auto opened = createAudioFileReader()->open(path);
  const auto before = stats().configures.load();
  const auto probed = probeAudioFile(path);
  ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
  EXPECT_EQ(stats().configures.load(), before) << "probe must not create a packet decoder";
  EXPECT_EQ(probed.value.duration_samples, opened.value.duration_samples);
  EXPECT_EQ(probed.value.sample_rate, opened.value.sample_rate);
  EXPECT_EQ(probed.value.num_channels, opened.value.num_channels);
  EXPECT_EQ(probed.value.leading_trim_frames, opened.value.leading_trim_frames);
  EXPECT_EQ(probed.value.trailing_trim_frames, opened.value.trailing_trim_frames);
  EXPECT_TRUE(probed.value.file_hash_sha256.empty());
}

// ---------------------------------------------------------------------------
// R10: recognised and refused.

TEST_F(AacFakeTest, VariantsOutsideAacLcAreRefusedWithNotSupported) {
  struct Case {
    const char* name;
    void (*apply)(Mp4Spec&);
  };
  const Case cases[] = {
      {"ALAC", [](Mp4Spec& s) { s.sample_entry = "alac"; }},
      {"FLAC in MP4", [](Mp4Spec& s) { s.sample_entry = "fLaC"; }},
      {"HE-AAC explicit SBR", [](Mp4Spec& s) { s.sbr_signalling = 3; }},
      {"HE-AAC sync extension with SBR on", [](Mp4Spec& s) { s.sbr_signalling = 2; }},
      {"HE-AAC implicit SBR",
       [](Mp4Spec& s) {
         s.sample_rate = 22050;
         s.implicit_sbr_sample_entry = true;
       }},
      {"AAC Main", [](Mp4Spec& s) { s.object_type = 1; }},
      {"AAC-LD", [](Mp4Spec& s) { s.object_type = 23; }},
      {"5.1 channels",
       [](Mp4Spec& s) {
         s.channels = 6;
         s.channel_config = 6;
       }},
      {"three channels",
       [](Mp4Spec& s) {
         s.channels = 3;
         s.channel_config = 3;
       }},
      {"program config element",
       [](Mp4Spec& s) {
         s.channel_config = 15;
         s.channels = 2;
       }},
      {"no audio track", [](Mp4Spec& s) { s.audio_track = false; }},
      {"fragmented", [](Mp4Spec& s) { s.fragmented = true; }},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    Mp4Spec spec = stereo67();
    c.apply(spec);
    const std::string path = write(spec);
    const auto opened = createAudioFileReader()->open(path);
    EXPECT_EQ(opened.error, SessionGraphError::NotSupported) << opened.errorMessage;
    EXPECT_EQ(opened.errorMessage.rfind(audio_io::kUnsupportedPrefix, 0), 0u)
        << opened.errorMessage;
    const auto probed = probeAudioFile(path);
    EXPECT_EQ(probed.error, SessionGraphError::NotSupported);
  }
}

TEST_F(AacFakeTest, ItunesLayoutFilesThatMeanAacLcAreNotMistakenForHeAac) {
  // A 22.05 kHz AAC-LC file whose sample entry also says 22.05 kHz is plain LC.
  Mp4Spec spec = stereo67();
  spec.sample_rate = 22050;
  const AudioFileMetadata m = open(spec);
  EXPECT_EQ(m.sample_rate, 22050u);
  Mp4Spec ps = stereo67();
  ps.sbr_signalling = 1; // extension flag off
  EXPECT_EQ(open(ps).sample_rate, 44100u);
}

// ---------------------------------------------------------------------------
// Corrupt and truncated files are InternalError, never a wrong length.

void expectOpenFailed(const std::string& path, const char* what) {
  auto reader = createAudioFileReader();
  const auto opened = reader->open(path);
  EXPECT_EQ(opened.error, SessionGraphError::InternalError) << what << ": " << opened.errorMessage;
  EXPECT_EQ(opened.errorMessage.rfind(audio_io::kOpenFailedPrefix, 0), 0u) << opened.errorMessage;
  const auto probed = probeAudioFile(path);
  EXPECT_EQ(probed.error, SessionGraphError::InternalError) << what;
}

TEST_F(AacFakeTest, EveryTruncationOfAFileIsRejected) {
  for (const bool moov_last : {false, true}) {
    Mp4Spec spec;
    spec.packets = 8;
    spec.moov_last = moov_last;
    spec.smpb = SmpbSpec{1024, 0, 7 * 1024};
    const Bytes file = buildMp4(spec);
    for (size_t cut = 0; cut < file.size(); ++cut) {
      const Bytes part(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(cut));
      const std::string path = write(part, "cut.m4a");
      auto reader = createAudioFileReader();
      const auto opened = reader->open(path);
      ASSERT_FALSE(opened.isOk()) << "cut " << cut << " moov_last " << moov_last;
      ASSERT_EQ(opened.error, SessionGraphError::InternalError)
          << "cut " << cut << " moov_last " << moov_last << ": " << opened.errorMessage;
    }
  }
}

TEST_F(AacFakeTest, DamagedBoxesAreRejected) {
  Mp4Spec spec;
  spec.packets = 12;
  spec.smpb = SmpbSpec{1024, 0, 11 * 1024};
  const Bytes good = buildMp4(spec);

  auto patch32 = [&](const char* type, size_t payload_offset, uint32_t value) {
    Bytes bad = good;
    const int64_t at = findBox(bad, type);
    EXPECT_GE(at, 0) << type;
    const size_t pos = static_cast<size_t>(at) + 8 + payload_offset;
    for (int i = 0; i < 4; ++i) {
      bad[pos + static_cast<size_t>(i)] = static_cast<uint8_t>(value >> (24 - 8 * i));
    }
    return bad;
  };
  auto setSize = [&](const char* type, uint32_t size) {
    Bytes bad = good;
    const int64_t at = findBox(bad, type);
    EXPECT_GE(at, 0) << type;
    for (int i = 0; i < 4; ++i) {
      bad[static_cast<size_t>(at) + static_cast<size_t>(i)] =
          static_cast<uint8_t>(size >> (24 - 8 * i));
    }
    return bad;
  };

  expectOpenFailed(write(setSize("moov", 0x7FFFFFF0u), "a.m4a"), "moov larger than the file");
  expectOpenFailed(write(setSize("trak", 0x00FFFFFFu), "b.m4a"), "trak larger than moov");
  expectOpenFailed(write(setSize("stbl", 4), "c.m4a"), "box size below its header");
  expectOpenFailed(write(setSize("stsd", 0x00FFFFFFu), "d.m4a"), "stsd larger than stbl");
  expectOpenFailed(write(patch32("stsz", 8, 0xFFFFFFFFu), "e.m4a"), "absurd access unit count");
  expectOpenFailed(write(patch32("stsz", 8, 13), "f.m4a"), "stsz count beyond the table");
  expectOpenFailed(write(patch32("stsz", 12, 0), "g.m4a"), "zero-size access unit");
  expectOpenFailed(write(patch32("stsz", 12, 0x7FFFFFFFu), "h.m4a"), "huge access unit");
  expectOpenFailed(write(patch32("stco", 4, 0xFFFFFFFFu), "i.m4a"), "chunk count beyond the table");
  expectOpenFailed(write(patch32("stco", 8, 0x7FFFFFFFu), "j.m4a"), "chunk outside the file");
  expectOpenFailed(write(patch32("stsc", 4, 0xFFFFFFFFu), "k.m4a"), "run count beyond the table");
  expectOpenFailed(write(patch32("stsc", 8, 2), "l.m4a"), "first chunk is not 1");
  expectOpenFailed(write(patch32("stsc", 12, 0), "m.m4a"), "zero samples per chunk");
  expectOpenFailed(write(patch32("mdhd", 12, 0), "n.m4a"), "zero media timescale");
  expectOpenFailed(write(patch32("esds", 4, 0x04000000u), "o.m4a"), "wrong descriptor tag");
  expectOpenFailed(write(patch32("stsc", 16, 0), "p.m4a"), "bad description index");
}

TEST_F(AacFakeTest, NoMoovBoxIsCorruptAndGarbageIsUnrecognised) {
  Mp4Spec spec;
  spec.packets = 4;
  Bytes file = buildMp4(spec);
  const int64_t moov = findBox(file, "moov");
  ASSERT_GE(moov, 0);
  file[static_cast<size_t>(moov) + 4] = 'x'; // moov becomes xoov
  expectOpenFailed(write(file), "no moov");

  Bytes garbage(4096, 0x5A);
  auto reader = createAudioFileReader();
  const auto opened = reader->open(write(garbage, "garbage.bin"));
  EXPECT_EQ(opened.error, SessionGraphError::InternalError);
}

TEST_F(AacFakeTest, ZeroAudibleFramesIsInvalidFormat) {
  Mp4Spec spec;
  spec.packets = 0;
  auto reader = createAudioFileReader();
  const auto opened = reader->open(write(spec));
  EXPECT_EQ(opened.error, SessionGraphError::InvalidParameter);
  EXPECT_EQ(opened.errorMessage, audio_io::kInvalidFormatMessage);
}

TEST_F(AacFakeTest, RandomDamageNeverCrashesAndNeverYieldsAnUndefinedResult) {
  Mp4Spec spec;
  spec.packets = 24;
  spec.smpb = SmpbSpec{1024, 0, 23 * 1024};
  spec.elst = {ElstEntrySpec{1024, 23 * 1024}};
  const Bytes good = buildMp4(spec);
  std::mt19937_64 rng(0xBADF00Du);
  int accepted = 0;
  for (int i = 0; i < 1500; ++i) {
    Bytes bad = good;
    const int flips = 1 + static_cast<int>(rng() % 4);
    for (int f = 0; f < flips; ++f) {
      bad[rng() % bad.size()] = static_cast<uint8_t>(rng());
    }
    const std::string path = write(bad, "fuzz.m4a");
    auto reader = createAudioFileReader();
    const auto opened = reader->open(path);
    if (!opened.isOk()) {
      EXPECT_TRUE(opened.error == SessionGraphError::InternalError ||
                  opened.error == SessionGraphError::NotSupported ||
                  opened.error == SessionGraphError::InvalidParameter)
          << static_cast<int>(opened.error);
      continue;
    }
    ++accepted;
    EXPECT_GT(opened.value.duration_samples, 0);
    EXPECT_LE(opened.value.duration_samples, 24 * 1024);
    std::vector<float> buffer(4096 * opened.value.num_channels);
    int64_t total = 0;
    for (;;) {
      const auto read = reader->readSamples(buffer.data(), 4096);
      if (!read.isOk() || read.value == 0) {
        break;
      }
      total += static_cast<int64_t>(read.value);
    }
    EXPECT_LE(total, opened.value.duration_samples);
  }
  EXPECT_GT(accepted, 0);
}

// ---------------------------------------------------------------------------
// R18 with a decoder that is not installed (runs on every platform).

TEST(AacUnavailableDecoderTest, ValidFileOpenNamesTheMissingDecoderAndProbeStillWorks) {
  audio_io::setAudioDecoderOverrideForTesting(&kMissingEntry);
  support::UniqueTempDir dir("audio_file_aac_missing");
  Mp4Spec spec;
  spec.packets = 67;
  spec.smpb = SmpbSpec{2112, 346, 66150};
  const auto good = dir.path() / "good.m4a";
  writeFile(good, buildMp4(spec));

  const auto opened = createAudioFileReader()->open(good.string());
  EXPECT_EQ(opened.error, SessionGraphError::NotSupported);
  EXPECT_EQ(opened.errorMessage.rfind(audio_io::kDecoderUnavailablePrefix, 0), 0u)
      << opened.errorMessage;
  EXPECT_NE(opened.errorMessage.find("Fake AAC (not installed)"), std::string::npos)
      << opened.errorMessage;

  const auto probed = probeAudioFile(good.string());
  ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
  EXPECT_EQ(probed.value.format, AudioFileFormat::AAC);
  EXPECT_EQ(probed.value.duration_samples, 66150);
  EXPECT_EQ(probed.value.sample_rate, 44100u);
  EXPECT_EQ(probed.value.num_channels, 2u);
  EXPECT_EQ(probed.value.leading_trim_frames, 2112u);
  EXPECT_EQ(probed.value.trailing_trim_frames, 346u);
  EXPECT_TRUE(probed.value.gapless_info_present);
  EXPECT_TRUE(probed.value.is_lossy);

  // A corrupt file stays distinguishable: InternalError, not NotSupported.
  Bytes bad = buildMp4(spec);
  bad.resize(bad.size() / 2);
  const auto corrupt = dir.path() / "bad.m4a";
  writeFile(corrupt, bad);
  const auto failed = createAudioFileReader()->open(corrupt.string());
  EXPECT_EQ(failed.error, SessionGraphError::InternalError);
  EXPECT_EQ(failed.errorMessage.rfind(audio_io::kOpenFailedPrefix, 0), 0u);
  audio_io::setAudioDecoderOverrideForTesting(nullptr);
}

// ---------------------------------------------------------------------------
// The committed corpus through the real registry.

std::string fixture(support::UniqueTempDir& dir, const char* name) {
  return support::MaterializeAudioFixture(name, dir.path()).string();
}

struct RefusedFixture {
  const char* name;
  const char* what;
};

TEST(AacCorpusRefusalTest, RecognisedButUndecodedFilesAreRefusedOnEveryPlatform) {
  support::UniqueTempDir dir("audio_file_aac_refused");
  const RefusedFixture refused[] = {
      {"m4a_afconvert_heaac_stereo_44100.m4a", "HE-AAC"},
      {"m4a_afconvert_alac_stereo_44100.m4a", "ALAC"},
      {"m4a_ffmpeg_aac_6ch_48000.m4a", "5.1 AAC"},
      {"adts_ffmpeg_aac_stereo_44100.aac", "raw ADTS AAC"},
  };
  for (const RefusedFixture& f : refused) {
    SCOPED_TRACE(f.what);
    const std::string path = fixture(dir, f.name);
    const auto opened = createAudioFileReader()->open(path);
    EXPECT_EQ(opened.error, SessionGraphError::NotSupported) << opened.errorMessage;
    EXPECT_EQ(opened.errorMessage.rfind(audio_io::kUnsupportedPrefix, 0), 0u)
        << opened.errorMessage;
    EXPECT_EQ(probeAudioFile(path).error, SessionGraphError::NotSupported);
  }
}

const char* const kAacFixtures[] = {
    "m4a_afconvert_aac_mono_44100.m4a",   "m4a_afconvert_aac_stereo_48000.m4a",
    "mp4_afconvert_aac_stereo_44100.mp4", "m4a_ffmpeg_aac_stereo_44100.m4a",
    "m4a_ffmpeg_aac_mono_48000.m4a",
};

TEST(AacCorpusGaplessTest, ProbeReportsTheSourceLengthFromBothEncodersWithoutADecoder) {
  support::UniqueTempDir dir("audio_file_aac_probe");
  for (const char* name : kAacFixtures) {
    SCOPED_TRACE(name);
    const auto entry = support::FindAudioFixture(name);
    const auto probed = probeAudioFile(fixture(dir, name));
    ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
    EXPECT_EQ(probed.value.duration_samples, entry.frames);
    EXPECT_EQ(probed.value.sample_rate, entry.sample_rate);
    EXPECT_EQ(probed.value.num_channels, entry.channels);
    EXPECT_TRUE(probed.value.gapless_info_present);
    EXPECT_GT(probed.value.leading_trim_frames, 0u);
    EXPECT_TRUE(probed.value.is_lossy);
    EXPECT_EQ(probed.value.codec, "AAC");
    EXPECT_EQ(probed.value.format, AudioFileFormat::AAC);
  }
}

// Removing the edit list from an ffmpeg file leaves nothing to trim by: the
// whole decoded length is reported and the file says so.
TEST(AacCorpusGaplessTest, AnEditListRenamedToFreeLeavesNoGaplessInformation) {
  support::UniqueTempDir dir("audio_file_aac_noedts");
  const auto entry = support::FindAudioFixture("m4a_ffmpeg_aac_stereo_44100.m4a");
  const auto with = probeAudioFile(fixture(dir, "m4a_ffmpeg_aac_stereo_44100.m4a"));
  ASSERT_TRUE(with.isOk());
  Bytes bytes = support::ReadFileBytes(dir.path() / "m4a_ffmpeg_aac_stereo_44100.m4a");
  const int64_t edts = findBox(bytes, "edts");
  ASSERT_GE(edts, 0);
  bytes[static_cast<size_t>(edts) + 4] = 'f';
  bytes[static_cast<size_t>(edts) + 5] = 'r';
  bytes[static_cast<size_t>(edts) + 6] = 'e';
  bytes[static_cast<size_t>(edts) + 7] = 'e';
  const auto stripped = dir.path() / "noedts.m4a";
  writeFile(stripped, bytes);
  const auto without = probeAudioFile(stripped.string());
  ASSERT_TRUE(without.isOk()) << without.errorMessage;
  EXPECT_FALSE(without.value.gapless_info_present);
  EXPECT_EQ(without.value.leading_trim_frames, 0u);
  EXPECT_EQ(without.value.trailing_trim_frames, 0u);
  EXPECT_EQ(without.value.duration_samples,
            with.value.duration_samples + static_cast<int64_t>(with.value.leading_trim_frames) +
                static_cast<int64_t>(with.value.trailing_trim_frames));
  EXPECT_GT(without.value.duration_samples, entry.frames);
}

// An Apple file made tag-less keeps working through its edit list; here the
// tag of an afconvert file is renamed so only the container's own tables remain
// (the mp4f file has an edit list and no tag, covered by the corpus above).
TEST(AacCorpusGaplessTest, ATagRenamedAwayLeavesNoGaplessInformationInAnItunesFile) {
  support::UniqueTempDir dir("audio_file_aac_notag");
  const char* name = "m4a_afconvert_aac_stereo_48000.m4a";
  fixture(dir, name);
  Bytes bytes = support::ReadFileBytes(dir.path() / name);
  const int64_t item = findBox(bytes, "iTunSMPB");
  ASSERT_GE(item, 0);
  bytes[static_cast<size_t>(item) + 4] = 'X'; // the tag's mean string no longer matches
  const auto altered = dir.path() / "notag.m4a";
  writeFile(altered, bytes);
  const auto probed = probeAudioFile(altered.string());
  ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
  EXPECT_FALSE(probed.value.gapless_info_present);
  EXPECT_GT(probed.value.duration_samples, support::FindAudioFixture(name).frames);
}

// ---------------------------------------------------------------------------
// R18 on a system with no AAC decoder: the real registry (Linux CI).

TEST(AacRealRegistryTest, WithoutADecoderAValidFileIsNotSupportedAndProbeStillWorks) {
  if (queryAudioFileDecoder(AudioFileFormat::AAC) == AudioDecoderAvailability::Available) {
    GTEST_SKIP() << "an AAC decoder is available on this system; the unavailable path does not run";
  }
  support::UniqueTempDir dir("audio_file_aac_unavailable");
  const char* name = "m4a_afconvert_aac_stereo_48000.m4a";
  const std::string path = fixture(dir, name);
  const auto opened = createAudioFileReader()->open(path);
  EXPECT_EQ(opened.error, SessionGraphError::NotSupported);
  EXPECT_EQ(opened.errorMessage.rfind(audio_io::kDecoderUnavailablePrefix, 0), 0u)
      << opened.errorMessage;
  const auto probed = probeAudioFile(path);
  ASSERT_TRUE(probed.isOk()) << probed.errorMessage;
  EXPECT_EQ(probed.value.duration_samples, support::FindAudioFixture(name).frames);

  Bytes bytes = support::ReadFileBytes(dir.path() / name);
  bytes.resize(bytes.size() / 3);
  const auto corrupt = dir.path() / "truncated.m4a";
  writeFile(corrupt, bytes);
  const auto failed = createAudioFileReader()->open(corrupt.string());
  EXPECT_EQ(failed.error, SessionGraphError::InternalError);
}

TEST(AacRealRegistryTest, TheDecoderIsAvailableOnMacOs) {
#if defined(__APPLE__)
  EXPECT_EQ(queryAudioFileDecoder(AudioFileFormat::AAC), AudioDecoderAvailability::Available);
#else
  GTEST_SKIP() << "AudioToolbox is the macOS decoder";
#endif
}

// ---------------------------------------------------------------------------
// The operating-system decoder against the synthetic sources.

struct CorpusThreshold {
  const char* name;
  double min_error_db; ///< Windowed error ratio floor against the source
  /// 0: seeks must be bit-identical to the sequential decode. Otherwise the file
  /// uses perceptual noise substitution, whose generator the system decoder
  /// advances through the whole stream, so a seek reproduces the audio but not
  /// the substituted noise: the seeked signal must stay this many dB above its
  /// difference from the sequential decode.
  double min_seek_db;
};

// Thresholds are the measured values minus a margin (see the sprint record).
const CorpusThreshold kThresholds[] = {
    {"m4a_afconvert_aac_mono_44100.m4a", 30.0, 0.0},
    {"m4a_afconvert_aac_stereo_48000.m4a", 30.0, 0.0},
    {"mp4_afconvert_aac_stereo_44100.mp4", 30.0, 0.0},
    {"m4a_ffmpeg_aac_stereo_44100.m4a", 25.0, 30.0},
    {"m4a_ffmpeg_aac_mono_48000.m4a", 25.0, 30.0},
};

class AacSystemDecoderTest : public ::testing::TestWithParam<CorpusThreshold> {
protected:
  void SetUp() override {
    if (queryAudioFileDecoder(AudioFileFormat::AAC) != AudioDecoderAvailability::Available) {
#if defined(__APPLE__)
      FAIL() << "the macOS AAC decoder (AudioToolbox) must be available";
#else
      GTEST_SKIP() << "no AAC decoder on this system";
#endif
    }
  }
  support::UniqueTempDir dir_{"audio_file_aac_system"};
};

std::vector<float> decodeAll(IAudioFileReader& reader, const AudioFileMetadata& m) {
  std::vector<float> pcm(static_cast<size_t>(m.duration_samples) * m.num_channels);
  size_t frames = 0;
  while (frames < static_cast<size_t>(m.duration_samples)) {
    const auto read = reader.readSamples(
        pcm.data() + frames * m.num_channels,
        std::min<size_t>(4096, static_cast<size_t>(m.duration_samples) - frames));
    if (!read.isOk() || read.value == 0) {
      break;
    }
    frames += read.value;
  }
  pcm.resize(frames * m.num_channels);
  return pcm;
}

TEST_P(AacSystemDecoderTest, LengthAlignmentMarkerAndErrorFloorAgainstTheSource) {
  const CorpusThreshold& threshold = GetParam();
  const auto entry = support::FindAudioFixture(threshold.name);
  auto reader = createAudioFileReader();
  const auto opened = reader->open(fixture(dir_, threshold.name));
  ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
  const AudioFileMetadata& m = opened.value;
  ASSERT_EQ(m.duration_samples, entry.frames); // exact: the hard check
  ASSERT_EQ(m.sample_rate, entry.sample_rate);
  ASSERT_EQ(m.num_channels, entry.channels);

  const std::vector<float> pcm = decodeAll(*reader, m);
  ASSERT_EQ(pcm.size(), static_cast<size_t>(entry.frames) * entry.channels);

  const std::vector<float> source = support::GenerateTonalTestSignal(
      entry.sample_rate, entry.channels, static_cast<uint64_t>(entry.frames));
  int64_t lag_sum = 0;
  double worst_db = 1e9;
  int64_t onset = -1;
  for (uint16_t c = 0; c < entry.channels; ++c) {
    const auto decoded = support::ExtractChannel(pcm, entry.channels, c);
    const auto reference = support::ExtractChannel(source, entry.channels, c);
    const auto peak = support::CrossCorrelationPeak(
        decoded, reference, static_cast<size_t>(entry.marker_frame), 1024, 2048);
    EXPECT_EQ(peak.lag, 0) << "channel " << c;
    lag_sum += peak.lag;
    const double db = support::WindowedErrorRatioDb(decoded, reference, 0, decoded.size());
    worst_db = std::min(worst_db, db);
    EXPECT_GE(db, threshold.min_error_db) << "channel " << c;
    const auto decoded_onset = support::EstimateOnset(decoded);
    const auto source_onset = support::EstimateOnset(reference);
    ASSERT_TRUE(decoded_onset.has_value());
    ASSERT_TRUE(source_onset.has_value());
    EXPECT_NEAR(static_cast<double>(*decoded_onset), static_cast<double>(*source_onset), 16.0)
        << "channel " << c;
    if (c == 0) {
      onset = static_cast<int64_t>(*decoded_onset);
    }
  }

  support::DecodeEvidence evidence;
  evidence.file = threshold.name;
  evidence.decoder = "AAC";
  evidence.frames = m.duration_samples;
  evidence.sample_rate = m.sample_rate;
  evidence.channels = m.num_channels;
  evidence.leading_trim = m.leading_trim_frames;
  evidence.trailing_trim = m.trailing_trim_frames;
  evidence.lag = lag_sum;
  evidence.marker_frame = onset;
  evidence.error_ratio_db = worst_db;
  char hash[17];
  std::snprintf(hash, sizeof(hash), "%016llx",
                static_cast<unsigned long long>(support::Fnv1a64(pcm)));
  evidence.pcm_hash = hash;
  support::AppendDecodeEvidence(evidence);
  support::WriteDecodedPcmEvidence(threshold.name, pcm.data(), pcm.size());
}

TEST_P(AacSystemDecoderTest, SeekReturnsWhatTheSequentialDecodeReturned) {
  const CorpusThreshold& threshold = GetParam();
  auto reader = createAudioFileReader();
  const auto opened = reader->open(fixture(dir_, threshold.name));
  ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
  const AudioFileMetadata& m = opened.value;
  const std::vector<float> pcm = decodeAll(*reader, m);
  ASSERT_EQ(pcm.size(), static_cast<size_t>(m.duration_samples) * m.num_channels);

  std::vector<int64_t> positions = {0,
                                    1,
                                    1023,
                                    1024,
                                    1025,
                                    2047,
                                    2048,
                                    2049,
                                    m.duration_samples / 2,
                                    m.duration_samples - 1,
                                    m.duration_samples};
  std::mt19937_64 rng(0xAAC5EEDu);
  for (int i = 0; i < 200; ++i) {
    positions.push_back(static_cast<int64_t>(rng() % static_cast<uint64_t>(m.duration_samples)));
  }
  double worst = 0.0;
  double signal_energy = 0.0;
  double error_energy = 0.0;
  for (const int64_t position : positions) {
    ASSERT_EQ(reader->seek(position), SessionGraphError::OK);
    ASSERT_EQ(reader->getCurrentPosition(), position);
    const size_t want = static_cast<size_t>(std::min<int64_t>(700, m.duration_samples - position));
    std::vector<float> chunk(std::max<size_t>(want, 1) * m.num_channels);
    const auto read = reader->readSamples(chunk.data(), want);
    ASSERT_TRUE(read.isOk()) << read.errorMessage;
    ASSERT_EQ(read.value, want) << "position " << position;
    for (size_t i = 0; i < want * m.num_channels; ++i) {
      const double reference = pcm[static_cast<size_t>(position) * m.num_channels + i];
      const double difference = static_cast<double>(chunk[i]) - reference;
      worst = std::max(worst, std::fabs(difference));
      signal_energy += reference * reference;
      error_energy += difference * difference;
    }
  }
  const double seek_db = error_energy > 0.0 ? 10.0 * std::log10(signal_energy / error_energy)
                                            : std::numeric_limits<double>::infinity();
  if (GetParam().min_seek_db == 0.0) {
    EXPECT_EQ(worst, 0.0) << "seeks must be bit-identical to the sequential decode";
  } else {
    EXPECT_GE(seek_db, GetParam().min_seek_db);
  }
  // Returning to the start reproduces the start of the first decode exactly.
  ASSERT_EQ(reader->seek(0), SessionGraphError::OK);
  std::vector<float> head(3000 * m.num_channels);
  ASSERT_EQ(reader->readSamples(head.data(), 3000).value, 3000u);
  EXPECT_TRUE(std::equal(head.begin(), head.end(), pcm.begin()));
}

INSTANTIATE_TEST_SUITE_P(Corpus, AacSystemDecoderTest, ::testing::ValuesIn(kThresholds),
                         [](const ::testing::TestParamInfo<CorpusThreshold>& info) {
                           std::string name = info.param.name;
                           std::replace(name.begin(), name.end(), '.', '_');
                           return name;
                         });

} // namespace
