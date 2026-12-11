// SPDX-License-Identifier: MIT
// Differential test, built only with ORPHEUS_LIBSNDFILE_PARITY_TEST (never in CI): decodes the
// lossless corpus with libsndfile and with the SDK reader and reports, per file, the largest
// absolute sample difference and any difference in frame count. Integer PCM must be identical
// and float sources within 1e-6.
#include "lossless_corpus.hpp"
#include "lossless_test_support.hpp"

#include "../support/audio_fixtures.hpp"
#include "../support/unique_temp_dir.hpp"

#include <gtest/gtest.h>
#include <orpheus/audio_file_reader.h>
#include <sndfile.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace orpheus;
using namespace orpheus::tests::lossless;
using namespace orpheus::tests::support;

struct SndfileDecode {
  bool opened = false;
  std::int64_t frames = 0;
  std::vector<float> samples;
};

SndfileDecode DecodeWithSndfile(const std::string& path) {
  SndfileDecode decoded;
  SF_INFO info{};
  SNDFILE* file = sf_open(path.c_str(), SFM_READ, &info);
  if (file == nullptr) {
    return decoded;
  }
  decoded.opened = true;
  decoded.frames = info.frames;
  decoded.samples.resize(static_cast<std::size_t>(info.frames) *
                         static_cast<std::size_t>(info.channels));
  const sf_count_t read = sf_readf_float(file, decoded.samples.data(), info.frames);
  decoded.samples.resize(static_cast<std::size_t>(read) * static_cast<std::size_t>(info.channels));
  sf_close(file);
  return decoded;
}

class ParityTest : public ::testing::Test {
protected:
  UniqueTempDir dir{"orpheus-parity"};
  double largest_overall = 0.0;
  std::int64_t frame_count_differences = 0;

  // `tolerance`: 0 for integer sources.
  void Compare(const std::string& name, const std::string& path, double tolerance) {
    SCOPED_TRACE(name);
    const SndfileDecode reference = DecodeWithSndfile(path);
    const Decoded sdk = DecodeAll(path);
    ASSERT_TRUE(reference.opened) << "libsndfile cannot open " << name;
    ASSERT_TRUE(sdk.opened.isOk()) << sdk.opened.errorMessage;
    const bool counts_equal = reference.frames == sdk.opened.value.duration_samples &&
                              static_cast<std::size_t>(reference.frames) == sdk.frames;
    double largest = 0.0;
    const std::size_t common = std::min(reference.samples.size(), sdk.samples.size());
    for (std::size_t i = 0; i < common; ++i) {
      largest = std::max(largest, std::fabs(static_cast<double>(reference.samples[i]) -
                                            static_cast<double>(sdk.samples[i])));
    }
    std::cout << "PARITY " << name << " frames libsndfile=" << reference.frames
              << " sdk=" << sdk.opened.value.duration_samples << " largest_difference=" << largest
              << std::endl;
    EXPECT_TRUE(counts_equal);
    EXPECT_LE(largest, tolerance);
    largest_overall = std::max(largest_overall, largest);
    frame_count_differences += counts_equal ? 0 : 1;
  }

  void TearDown() override {
    std::cout << "PARITY SUMMARY largest_difference=" << largest_overall
              << " frame_count_differences=" << frame_count_differences << std::endl;
  }
};

TEST_F(ParityTest, GeneratedWavAndAiffCorpus) {
  for (const CorpusFile& file : WriteLosslessCorpus(dir.path())) {
    Compare(file.name, file.path.string(), file.integer ? 0.0 : 1e-6);
  }
}

TEST_F(ParityTest, FlacFixtures) {
  for (const AudioFixtureEntry& entry : AudioFixtureManifest()) {
    if (entry.format != "flac" || entry.name.find("unknown_total") != std::string::npos) {
      continue;
    }
    Compare(entry.name, MaterializeAudioFixture(entry.name, dir.path()).string(), 0.0);
  }
}

} // namespace
