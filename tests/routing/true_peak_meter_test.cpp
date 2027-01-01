// SPDX-License-Identifier: MIT
// True-peak readings of known signals, in dB relative to full scale.
#include "../../src/core/routing/true_peak_meter.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <gtest/gtest.h>
#include <numbers>
#include <ostream>
#include <string>
#include <vector>

namespace {

constexpr double kSampleRate = 48000.0;

// Accepted error of a true-peak reading, EBU Tech 3341 (2023), Table 1.
constexpr double kOverReadDb = 0.2;
constexpr double kUnderReadDb = 0.4;

double toDb(double linear) {
  return 20.0 * std::log10(linear);
}

/// Reading of a sine with a 10 ms fade at both ends.
double readSineDb(double cyclesPerSample, double phaseDegrees, double amplitude) {
  constexpr std::size_t kFrames = 48000;
  constexpr std::size_t kFadeFrames = 480;
  const double phase = phaseDegrees * std::numbers::pi / 180.0;

  std::vector<float> signal(kFrames);
  for (std::size_t n = 0; n < kFrames; ++n) {
    const double fromEdge = static_cast<double>(std::min(n, kFrames - 1 - n));
    const double fade = std::min(1.0, fromEdge / static_cast<double>(kFadeFrames));
    const double angle = 2.0 * std::numbers::pi * cyclesPerSample * static_cast<double>(n) + phase;
    signal[n] = static_cast<float>(amplitude * fade * std::sin(angle));
  }

  orpheus::TruePeakMeter meter;
  return toDb(meter.processBuffer(signal.data(), signal.size()));
}

struct KnownSine {
  const char* name;
  double cyclesPerSample;
  double phaseDegrees;
  double amplitude;
};

void PrintTo(const KnownSine& sine, std::ostream* os) {
  *os << sine.name;
}

class TruePeakKnownSineTest : public ::testing::TestWithParam<KnownSine> {};

TEST_P(TruePeakKnownSineTest, ReadsTheContinuousPeak) {
  const KnownSine& sine = GetParam();
  const double expected = toDb(sine.amplitude);
  const double reading = readSineDb(sine.cyclesPerSample, sine.phaseDegrees, sine.amplitude);
  EXPECT_LE(reading, expected + kOverReadDb) << sine.name;
  EXPECT_GE(reading, expected - kUnderReadDb) << sine.name;
}

INSTANTIATE_TEST_SUITE_P(KnownSignals, TruePeakKnownSineTest,
                         ::testing::Values(
                             // EBU Tech 3341 (2023), Table 1, cases 15 to 19.
                             KnownSine{"Ebu15_QuarterRate_0deg", 1.0 / 4.0, 0.0, 0.5},
                             KnownSine{"Ebu16_QuarterRate_45deg", 1.0 / 4.0, 45.0, 0.5},
                             KnownSine{"Ebu17_SixthRate_60deg", 1.0 / 6.0, 60.0, 0.5},
                             KnownSine{"Ebu18_EighthRate_67_5deg", 1.0 / 8.0, 67.5, 0.5},
                             KnownSine{"Ebu19_QuarterRate_45deg_Over", 1.0 / 4.0, 45.0, 1.41},
                             KnownSine{"QuarterRate_45deg_FullScale", 1.0 / 4.0, 45.0, 1.0},
                             KnownSine{"ThirdRate_0deg_FullScale", 1.0 / 3.0, 0.0, 1.0}),
                         [](const auto& info) { return std::string(info.param.name); });

// Below 1 kHz the sample peak is already within 0.01 dB of the true peak, so a
// correct interpolator has nothing to add.
TEST(TruePeakMeterTest, LowFrequenciesReadWithinFiveHundredthsOfADb) {
  for (const double hz : {20.0, 100.0, 440.0, 997.0}) {
    EXPECT_NEAR(readSineDb(hz / kSampleRate, 0.0, 1.0), 0.0, 0.05) << hz << " Hz";
  }
}

TEST(TruePeakMeterTest, SteadyLevelReadsItsOwnValue) {
  const std::vector<float> steady(4800, 0.5f);
  orpheus::TruePeakMeter meter;
  // Let the step at the start leave the filter: it overshoots by design.
  meter.processBuffer(steady.data(), 64);
  EXPECT_NEAR(toDb(meter.processBuffer(steady.data(), steady.size())), toDb(0.5), 0.05);
}

} // namespace
