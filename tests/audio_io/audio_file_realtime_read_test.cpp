// SPDX-License-Identifier: MIT
// R3: after open, readSamples of an in-SDK decoder neither allocates nor frees. The vendored
// decoders allocate through C++ operator new (decoders/dr_libs_config.h), so the guard that
// hooks operator new counts their allocations too.
#include "lossless_corpus.hpp"
#include "lossless_test_support.hpp"

#include "../support/audio_fixtures.hpp"
#include "../support/rt_guard.hpp"
#include "../support/unique_temp_dir.hpp"

#include <gtest/gtest.h>
#include <orpheus/audio_file_reader.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace orpheus;
using namespace orpheus::tests::lossless;
using namespace orpheus::tests::support;

class RealtimeReadTest : public ::testing::Test {
protected:
  UniqueTempDir dir{"orpheus-rt-read"};

  // Opens `path`, then reads it to the end inside an RtSection and returns the frames read.
  void ExpectAllocationFreeRead(const std::string& path, std::size_t block_frames = 333) {
    SCOPED_TRACE(path);
    auto reader = createAudioFileReader();
    const auto opened = reader->open(path);
    ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
    std::vector<float> block(block_frames * opened.value.num_channels);
    std::uint64_t frames = 0;

    RtGuardState::reset();
    {
      RtSection section;
      for (;;) {
        const auto read = reader->readSamples(block.data(), block_frames);
        if (read.value == 0) {
          break;
        }
        frames += read.value;
      }
    }
    if (!kStlDebugAllocatesProxies) {
      EXPECT_EQ(RtGuardState::allocViolations(), 0u);
      EXPECT_EQ(RtGuardState::deallocViolations(), 0u);
    }
    EXPECT_EQ(frames, static_cast<std::uint64_t>(opened.value.duration_samples));
  }
};

TEST_F(RealtimeReadTest, WavAndAiffLayoutsReadWithoutAllocating) {
  for (const Layout layout :
       {Layout::WavPcm8, Layout::WavPcm16, Layout::WavPcm24, Layout::WavPcm32, Layout::WavFloat32,
        Layout::WavFloat64, Layout::AiffPcm16, Layout::AiffPcm24, Layout::AifcSowt16,
        Layout::AifcTwos24, Layout::AifcFl32, Layout::AifcFl64}) {
    ExpectAllocationFreeRead(WriteCorpusFile(dir.path(), layout, 48000, 2).path.string());
  }
  ExpectAllocationFreeRead(WriteCorpusFile(dir.path(), Layout::WavPcm24, 96000, 6).path.string());
}

TEST_F(RealtimeReadTest, AdpcmWavReadsWithoutAllocating) {
  // Mono IMA ADPCM, 256-byte blocks (505 frames each); the nibbles are arbitrary.
  std::vector<std::uint8_t> bytes = {
      'R', 'I', 'F', 'F', 0,    0, 0,    0, 'W',  'A',  'V', 'E', 'f',  'm',  't', ' ',
      20,  0,   0,   0,   0x11, 0, 1,    0, 0x22, 0x56, 0,   0,   0x87, 0x56, 0,   0,
      0,   1,   4,   0,   2,    0, 0xf9, 1, 'd',  'a',  't', 'a', 0,    4,    0,   0};
  for (std::size_t i = 0; i < 1024; ++i) {
    const std::size_t at = i % 256;
    bytes.push_back(at == 0   ? 0x40
                    : at == 1 ? 0x00
                    : at == 2 ? 20
                    : at == 3 ? 0
                              : static_cast<std::uint8_t>(i * 29));
  }
  const auto path = dir.path() / "ima.wav";
  WriteFileBytes(path, bytes);
  ExpectAllocationFreeRead(path.string());
}

TEST_F(RealtimeReadTest, FlacReadsWithAndWithoutASeekTableWithoutAllocating) {
  for (const char* name :
       {"flac_16bit_stereo_44100_noseektable.flac", "flac_16bit_stereo_48000_blk1024.flac",
        "flac_24bit_mono_48000_noseektable.flac", "flac_24bit_stereo_96000.flac",
        "flac_24bit_8ch_48000.flac"}) {
    ExpectAllocationFreeRead(MaterializeAudioFixture(name, dir.path()).string(), 129);
  }
}

TEST_F(RealtimeReadTest, TheGuardCountsTheDecodersOwnAllocations) {
  // Control for the tests above: opening a FLAC allocates its decode buffers through the
  // vendored library, and the guard must see that, or a clean read proves nothing.
  const std::string path =
      MaterializeAudioFixture("flac_16bit_stereo_44100_noseektable.flac", dir.path()).string();
  auto reader = createAudioFileReader();
  RtGuardState::reset();
  {
    RtSection section;
    ASSERT_TRUE(reader->open(path).isOk());
  }
  EXPECT_GT(RtGuardState::allocViolations(), 0u);
}

} // namespace
