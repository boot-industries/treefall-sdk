// SPDX-License-Identifier: MIT
#include <orpheus/loudness_meter.h>

#include "../support/rt_guard.hpp"

#include <array>
#include <cmath>
#include <complex>
#include <random>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr double kSampleRate = 48000.0;
constexpr std::size_t kBlockSize = 480;
constexpr double kFrequencyHz = 440.0;

std::vector<float> makeSineBlock(float amplitude, double& phase) {
  std::vector<float> block(kBlockSize, 0.0f);
  const double phaseIncrement = 2.0 * 3.14159265358979323846 * kFrequencyHz / kSampleRate;

  for (std::size_t index = 0; index < block.size(); ++index) {
    block[index] = amplitude * static_cast<float>(std::sin(phase));
    phase += phaseIncrement;
  }

  return block;
}

void processSeconds(orpheus::LoudnessMeter& meter, float amplitude, double seconds) {
  double phase = 0.0;
  const int totalBlocks =
      static_cast<int>(std::llround((seconds * kSampleRate) / static_cast<double>(kBlockSize)));

  for (int block = 0; block < totalBlocks; ++block) {
    auto left = makeSineBlock(amplitude, phase);
    meter.processBuffer(left.data(), left.data(), left.size());
  }
}

// A part of a test signal: a 1 kHz tone at a per-channel peak level in dBFS.
struct Tone {
  double level_db;
  double seconds;
};

std::vector<float> makeTones(const std::vector<Tone>& tones) {
  std::vector<float> signal;
  for (const Tone& tone : tones) {
    const double amplitude = std::pow(10.0, tone.level_db / 20.0);
    const auto frames = static_cast<std::size_t>(std::llround(tone.seconds * kSampleRate));
    for (std::size_t n = 0; n < frames; ++n) {
      const double phase =
          2.0 * 3.14159265358979323846 * static_cast<double>(signal.size() % 48) / 48.0;
      signal.push_back(static_cast<float>(amplitude * std::sin(phase)));
    }
  }
  return signal;
}

// Short-term loudness of five seconds of a full-scale sine in one channel.
double readMonoTone(double sampleRate, double frequency) {
  std::vector<float> tone(static_cast<std::size_t>(5.0 * sampleRate));
  for (std::size_t n = 0; n < tone.size(); ++n) {
    tone[n] = static_cast<float>(
        std::sin(2.0 * 3.14159265358979323846 * frequency * static_cast<double>(n) / sampleRate));
  }
  orpheus::LoudnessMeter meter(sampleRate);
  meter.processBuffer(tone.data(), tone.size());
  return meter.shortTermLufs();
}

orpheus::LoudnessMeter measureStereo(const std::vector<float>& signal) {
  orpheus::LoudnessMeter meter(kSampleRate);
  meter.processBuffer(signal.data(), signal.data(), signal.size());
  return meter;
}

} // namespace

// ITU-R BS.1770-4: a 0 dBFS sine at 997 Hz in one channel reads -3.01 LKFS.
TEST(LoudnessMeterTest, FullScaleReferenceToneReadsThePublishedValue) {
  for (const double sampleRate : {44100.0, 48000.0, 88200.0, 96000.0, 192000.0}) {
    EXPECT_NEAR(readMonoTone(sampleRate, 997.0), -3.01, 0.05) << sampleRate << " Hz";
  }
}

// The expected readings are the response of the 48 kHz coefficients printed in
// ITU-R BS.1770-4, Annex 1, Tables 1 and 2; other rates must match it.
TEST(LoudnessMeterTest, WeightingFollowsThePublishedResponse) {
  const auto gainDb = [](const std::array<double, 3>& b, const std::array<double, 3>& a,
                         double frequency) {
    const std::complex<double> z =
        std::polar(1.0, -2.0 * 3.14159265358979323846 * frequency / 48000.0);
    return 20.0 * std::log10(std::abs((b[0] + b[1] * z + b[2] * z * z) /
                                      (a[0] + a[1] * z + a[2] * z * z)));
  };
  for (const double frequency : {50.0, 100.0, 500.0, 1500.0, 3000.0, 10000.0}) {
    const double weighting =
        gainDb({1.53512485958697, -2.69169618940638, 1.19839281085285},
               {1.0, -1.69065929318241, 0.73248077421585}, frequency) +
        gainDb({1.0, -2.0, 1.0}, {1.0, -1.99004745483398, 0.99007225036621}, frequency);
    const double expected = -0.691 - 10.0 * std::log10(2.0) + weighting;
    for (const double sampleRate : {44100.0, 48000.0, 96000.0}) {
      EXPECT_NEAR(readMonoTone(sampleRate, frequency), expected, 0.05)
          << frequency << " Hz at " << sampleRate << " Hz";
    }
  }
}

// EBU Tech 3341 (2023), Table 1, cases 1 to 5.
TEST(LoudnessMeterTest, GatingMatchesTheEbuTestSignals) {
  struct Case {
    std::vector<Tone> tones;
    double integrated;
  };
  const std::vector<Case> cases = {
      {{{-23.0, 20.0}}, -23.0},
      {{{-33.0, 20.0}}, -33.0},
      {{{-36.0, 10.0}, {-23.0, 60.0}, {-36.0, 10.0}}, -23.0},
      {{{-72.0, 10.0}, {-36.0, 10.0}, {-23.0, 60.0}, {-36.0, 10.0}, {-72.0, 10.0}}, -23.0},
      {{{-26.0, 20.0}, {-20.0, 20.1}, {-26.0, 20.0}}, -23.0},
  };
  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto meter = measureStereo(makeTones(cases[index].tones));
    EXPECT_NEAR(meter.integratedLufs(), cases[index].integrated, 0.1) << "case " << index + 1;
  }
}

// Levels spread across the relative gate, compared with gating every block exactly.
TEST(LoudnessMeterTest, GatingFollowsAVaryingProgramme) {
  std::mt19937 random(1770);
  std::vector<Tone> tones;
  for (int index = 0; index < 1200; ++index) {
    tones.push_back({-60.0 + 45.0 * static_cast<double>(random() % 1000) / 1000.0, 0.1});
  }

  const auto loudness = [](double power) { return 10.0 * std::log10(power); };
  std::vector<double> blocks;
  for (std::size_t last = 3; last < tones.size(); ++last) {
    double power = 0.0;
    for (std::size_t index = last - 3; index <= last; ++index) {
      power += std::pow(10.0, tones[index].level_db / 10.0) / 4.0;
    }
    blocks.push_back(power);
  }
  const auto meanAbove = [&](double gate) {
    double sum = 0.0;
    std::size_t count = 0;
    for (const double power : blocks) {
      if (loudness(power) >= gate) {
        sum += power;
        ++count;
      }
    }
    return loudness(sum / static_cast<double>(count));
  };
  const double expected = meanAbove(meanAbove(-70.0) - 10.0);

  EXPECT_NEAR(measureStereo(makeTones(tones)).integratedLufs(), expected, 0.1);
}

TEST(LoudnessMeterTest, LevelsFarAboveFullScaleStillRead) {
  EXPECT_NEAR(measureStereo(makeTones({{40.0, 5.0}})).integratedLufs(), 40.0, 0.1);
}

TEST(LoudnessMeterTest, ProcessingNeverTouchesTheHeap) {
  using orpheus::tests::support::RtGuardState;
  orpheus::LoudnessMeter meter(kSampleRate);
  const std::vector<float> second = makeTones({{-23.0, 1.0}});

  RtGuardState::reset();
  {
    orpheus::tests::support::RtSection section;
    for (int seconds = 0; seconds < 60; ++seconds) {
      meter.processBuffer(second.data(), second.data(), second.size());
    }
    meter.reset();
  }
  EXPECT_EQ(RtGuardState::allocViolations(), 0u);
  EXPECT_EQ(RtGuardState::deallocViolations(), 0u);
}

TEST(LoudnessMeterTest, ResetClearsShortTermAndIntegratedHistory) {
  orpheus::LoudnessMeter meter(kSampleRate);
  processSeconds(meter, 0.7f, 4.0);

  EXPECT_GT(meter.shortTermLufs(), orpheus::LoudnessMeter::kSilenceLufs);
  EXPECT_GT(meter.integratedLufs(), orpheus::LoudnessMeter::kSilenceLufs);

  meter.reset();

  EXPECT_FLOAT_EQ(meter.shortTermLufs(), orpheus::LoudnessMeter::kSilenceLufs);
  EXPECT_FLOAT_EQ(meter.integratedLufs(), orpheus::LoudnessMeter::kSilenceLufs);
}

TEST(LoudnessMeterTest, LouderInputProducesHigherShortTermLoudness) {
  orpheus::LoudnessMeter quietMeter(kSampleRate);
  orpheus::LoudnessMeter loudMeter(kSampleRate);

  processSeconds(quietMeter, 0.15f, 4.0);
  processSeconds(loudMeter, 0.65f, 4.0);

  EXPECT_GT(loudMeter.shortTermLufs(), quietMeter.shortTermLufs());
  EXPECT_GT(loudMeter.integratedLufs(), quietMeter.integratedLufs());
}

TEST(LoudnessMeterTest, SustainedSignalPopulatesIntegratedAndShortTermLoudness) {
  orpheus::LoudnessMeter meter(kSampleRate);
  processSeconds(meter, 0.5f, 4.0);

  EXPECT_GT(meter.shortTermLufs(), -80.0f);
  EXPECT_GT(meter.integratedLufs(), -80.0f);
  EXPECT_LE(std::abs(meter.shortTermLufs() - meter.integratedLufs()), 6.0f);
}
