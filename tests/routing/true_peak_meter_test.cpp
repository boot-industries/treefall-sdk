// SPDX-License-Identifier: MIT
// True-peak readings of known signals, in dB relative to full scale.
#include <orpheus/true_peak_meter.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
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

// Every output against a plain convolution with the table printed in ITU-R
// BS.1770-4, Annex 2. Phases 2 and 3 are phases 1 and 0 reversed.
TEST(TruePeakMeterTest, EverySampleMatchesThePublishedFilter) {
  constexpr std::array<std::array<double, 12>, 2> published = {{
      {0.0017089843750, 0.0109863281250, -0.0196533203125, 0.0332031250000, -0.0594482421875,
       0.1373291015625, 0.9721679687500, -0.1022949218750, 0.0476074218750, -0.0266113281250,
       0.0148925781250, -0.0083007812500},
      {-0.0291748046875, 0.0292968750000, -0.0517578125000, 0.0891113281250, -0.1665039062500,
       0.4650878906250, 0.7797851562500, -0.2003173828125, 0.1015625000000, -0.0582275390625,
       0.0330810546875, -0.0189208984375},
  }};

  std::vector<double> newestFirst(12, 0.0);
  orpheus::TruePeakMeter meter;
  for (std::uint32_t index = 0; index < 4096; ++index) {
    const int quantized = static_cast<int>((index * 73u + 19u) % 257u) - 128;
    const float sample = static_cast<float>(quantized) / 128.0f;
    newestFirst.insert(newestFirst.begin(), sample);
    newestFirst.pop_back();

    double expected = std::abs(static_cast<double>(sample));
    for (const auto& phase : published) {
      double forward = 0.0;
      double reversed = 0.0;
      for (std::size_t tap = 0; tap < phase.size(); ++tap) {
        forward += newestFirst[tap] * phase[tap];
        reversed += newestFirst[tap] * phase[phase.size() - 1 - tap];
      }
      expected = std::max({expected, std::abs(forward), std::abs(reversed)});
    }
    ASSERT_NEAR(meter.process(sample), expected, 2.0e-6) << "sample " << index;
  }
}

TEST(TruePeakMeterTest, ResetForgetsEarlierSamples) {
  orpheus::TruePeakMeter meter;
  const std::vector<float> loud(64, 1.0f);
  (void)meter.processBuffer(loud.data(), loud.size());
  meter.reset();
  EXPECT_EQ(meter.process(0.0f), 0.0f);
  EXPECT_EQ(meter.processBuffer(nullptr, 0), 0.0f);
}

// The documented way to catch a peak at the end of a signal.
TEST(TruePeakMeterTest, TrailingSilenceCompletesTheLastPeak) {
  const std::array<float, 2> ending = {0.9f, 0.9f};
  const std::array<float, 12> silence{};
  orpheus::TruePeakMeter meter;
  EXPECT_FLOAT_EQ(meter.processBuffer(ending.data(), ending.size()), 0.9f);
  EXPECT_GT(meter.processBuffer(silence.data(), silence.size()), 1.0f);
  EXPECT_EQ(meter.process(0.0f), 0.0f);
}

TEST(TruePeakMeterTest, SteadyLevelReadsItsOwnValue) {
  const std::vector<float> steady(4800, 0.5f);
  orpheus::TruePeakMeter meter;
  // Let the step at the start leave the filter: it overshoots by design.
  (void)meter.processBuffer(steady.data(), 64);
  EXPECT_NEAR(toDb(meter.processBuffer(steady.data(), steady.size())), toDb(0.5), 0.05);
}

} // namespace
