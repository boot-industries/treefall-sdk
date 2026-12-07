// SPDX-License-Identifier: MIT
#include "../../include/orpheus/routing_matrix.h"
#include "../../src/core/routing/gain_smoother.h"
#include "../../src/core/routing/routing_matrix.h"
#include "../../src/core/routing/true_peak_meter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>

#include <cmath>
#include <gtest/gtest.h>
#include <memory>
#include <thread>
#include <vector>

using namespace orpheus;

namespace orpheus {
class RoutingMatrixTestAccess {
public:
  static void beginRoutePublication(RoutingMatrix& matrix) noexcept {
    matrix.beginChannelRouteWrite();
  }

  static void publishRoute(RoutingMatrix& matrix, RoutingChannelIndex channel,
                           RoutingGroupIndex group, RoutingOutputIndex lane) noexcept {
    matrix.m_channels[channel].packed_route.store(detail::packRoutingRoute(group, lane),
                                                  std::memory_order_release);
    matrix.m_channel_route_generation.fetch_add(1, std::memory_order_release);
  }
  static void endRoutePublication(RoutingMatrix& matrix) noexcept {
    matrix.endChannelRouteWrite();
  }
};

struct TruePeakMeterTestAccess {
  static const auto& coefficients() noexcept {
    return TruePeakMeter::s_filterCoeffs;
  }
};
} // namespace orpheus
TEST(TruePeakMeterTest, KernelMatchesScalarPhaseAccumulator) {
  TruePeakMeter meter;
  std::array<float, TruePeakMeter::TAPS_PER_PHASE> history{};
  size_t historyHead = 0;
  const auto& coefficients = TruePeakMeterTestAccess::coefficients();

  auto processScalar = [&](float sample) {
    historyHead =
        historyHead == 0 ? static_cast<size_t>(TruePeakMeter::TAPS_PER_PHASE - 1) : historyHead - 1;
    history[historyHead] = sample;
    float peak = std::abs(sample);
    for (size_t phase = 0; phase < static_cast<size_t>(TruePeakMeter::OVERSAMPLE_FACTOR); ++phase) {
      float interpolated = 0.0f;
      for (size_t tap = 0; tap < static_cast<size_t>(TruePeakMeter::TAPS_PER_PHASE); ++tap) {
        volatile float product =
            history[(historyHead + tap) % static_cast<size_t>(TruePeakMeter::TAPS_PER_PHASE)] *
            coefficients[phase][tap];
        interpolated += product;
      }
      peak = std::max(peak, std::abs(interpolated));
    }
    return peak;
  };

  for (uint32_t index = 0; index < 4096; ++index) {
    const int32_t quantized = static_cast<int32_t>((index * 73u + 19u) % 257u) - 128;
    const float sample = static_cast<float>(quantized) / 128.0f;
    EXPECT_NEAR(meter.process(sample), processScalar(sample), 2.0e-6f) << "sample " << index;
  }
}

class RoutingMatrixTest : public ::testing::Test {
protected:
  static constexpr uint32_t SAMPLE_RATE = 48000;
  static constexpr uint32_t BUFFER_SIZE = 512;
  static constexpr float TOLERANCE = 0.0001f; // 0.01% tolerance for float comparison

  void SetUp() override {
    // Create routing matrix
    matrix = createRoutingMatrix();

    // Default configuration: 4 channels, 2 groups, 2 outputs (stereo)
    config.num_channels = 4;
    config.num_groups = 2;
    config.num_outputs = 2;
    config.metering_mode = MeteringMode::Peak;
    config.gain_smoothing_ms = 10.0f;
    config.enable_metering = true;
    config.enable_clipping_protection = false;
  }

  // Helper to create test input buffers
  std::vector<std::vector<float>> createTestInputs(uint32_t num_channels, uint32_t num_frames,
                                                   float amplitude = 0.5f) {
    std::vector<std::vector<float>> inputs(num_channels);
    for (uint32_t ch = 0; ch < num_channels; ++ch) {
      inputs[ch].resize(num_frames);
      for (uint32_t i = 0; i < num_frames; ++i) {
        // Generate simple sine wave per channel (different frequencies)
        float freq = 440.0f * (ch + 1); // 440, 880, 1320, 1760 Hz...
        inputs[ch][i] = amplitude * std::sin(2.0f * 3.14159f * freq * i / SAMPLE_RATE);
      }
    }
    return inputs;
  }

  // Helper to convert vector of vectors to array of pointers
  std::vector<float*> toPointerArray(std::vector<std::vector<float>>& data) {
    std::vector<float*> ptrs;
    for (auto& vec : data) {
      ptrs.push_back(vec.data());
    }
    return ptrs;
  }

  std::unique_ptr<IRoutingMatrix> matrix;
  RoutingConfig config;
};

// ============================================================================
// Initialization Tests
// ============================================================================

TEST_F(RoutingMatrixTest, InitializeWithValidConfig) {
  auto result = matrix->initialize(config);

  EXPECT_EQ(result, SessionGraphError::OK);

  auto retrieved_config = matrix->getConfig();
  EXPECT_EQ(retrieved_config.num_channels, 4);
  EXPECT_EQ(retrieved_config.num_groups, 2);
  EXPECT_EQ(retrieved_config.num_outputs, 2);
}

TEST_F(RoutingMatrixTest, InitializeWithInvalidChannelCount) {
  config.num_channels = 0; // Invalid
  auto result = matrix->initialize(config);

  EXPECT_EQ(result, SessionGraphError::InvalidParameter);
}

TEST_F(RoutingMatrixTest, InitializeWithTooManyChannels) {
  config.num_channels = 257; // > 256 logical source lanes
  auto result = matrix->initialize(config);

  EXPECT_EQ(result, SessionGraphError::InvalidParameter);
}

TEST_F(RoutingMatrixTest, InitializeWithInvalidGroupCount) {
  config.num_groups = 0; // Invalid
  auto result = matrix->initialize(config);

  EXPECT_EQ(result, SessionGraphError::InvalidParameter);
}

TEST_F(RoutingMatrixTest, InitializeAcceptsMaxOutputsAndRejectsOneMore) {
  config.num_outputs = kRoutingMaxOutputs;
  EXPECT_EQ(matrix->initialize(config), SessionGraphError::OK);

  auto rejected = createRoutingMatrix();
  config.num_outputs = static_cast<RoutingOutputIndex>(kRoutingMaxOutputs + 1);
  EXPECT_EQ(rejected->initialize(config), SessionGraphError::InvalidParameter);
}

TEST_F(RoutingMatrixTest, InitializeWithMonoOutput) {
  config.num_outputs = 1;
  auto result = matrix->initialize(config);

  EXPECT_EQ(result, SessionGraphError::OK);
  EXPECT_EQ(matrix->getConfig().num_outputs, 1);
}

// ============================================================================
// Basic Routing Tests
// ============================================================================

TEST_F(RoutingMatrixTest, ProcessRoutingWithSilence) {
  matrix->initialize(config);

  // Create silent inputs
  auto inputs = createTestInputs(4, BUFFER_SIZE, 0.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  EXPECT_EQ(result, SessionGraphError::OK);

  // Verify output is silence
  for (uint32_t i = 0; i < BUFFER_SIZE; ++i) {
    EXPECT_FLOAT_EQ(outputs[0][i], 0.0f);
    EXPECT_FLOAT_EQ(outputs[1][i], 0.0f);
  }
}

TEST_F(RoutingMatrixTest, ProcessRoutingWithSignal) {
  matrix->initialize(config);

  // Create test inputs (amplitude 0.5)
  auto inputs = createTestInputs(4, BUFFER_SIZE, 0.5f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  EXPECT_EQ(result, SessionGraphError::OK);

  // Verify output is NOT silence (has signal)
  bool has_signal = false;
  for (uint32_t i = 0; i < BUFFER_SIZE; ++i) {
    if (std::abs(outputs[0][i]) > 0.01f || std::abs(outputs[1][i]) > 0.01f) {
      has_signal = true;
      break;
    }
  }
  EXPECT_TRUE(has_signal);
}

TEST_F(RoutingMatrixTest, ChannelAssignmentToGroups) {
  matrix->initialize(config);

  // Assign channels to groups: ch0/1 → group0, ch2/3 → group1
  matrix->setChannelGroup(0, 0);
  matrix->setChannelGroup(1, 0);
  matrix->setChannelGroup(2, 1);
  matrix->setChannelGroup(3, 1);

  // Create test inputs
  auto inputs = createTestInputs(4, BUFFER_SIZE, 0.5f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  EXPECT_EQ(result, SessionGraphError::OK);

  // Both groups should contribute to output
  EXPECT_TRUE(std::abs(outputs[0][100]) > 0.01f); // Has signal
}

// ============================================================================
// Gain Control Tests
// ============================================================================

TEST_F(RoutingMatrixTest, ChannelGainAttenuation) {
  // Configure for single channel
  config.num_channels = 1;
  config.num_groups = 1;
  matrix->initialize(config);

  // Set channel 0 to -6 dB (half amplitude)
  matrix->setChannelGain(0, -6.0f);

  // Create single-channel input
  auto inputs = createTestInputs(1, BUFFER_SIZE, 1.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process multiple buffers to let gain smoothing settle
  for (int i = 0; i < 10; ++i) {
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // After smoothing, output should be attenuated
  // -6 dB = 0.5 linear, so peak should be ~0.5
  // For sine wave: avg(abs(x)) = (2/π) * amplitude ≈ 0.637 * amplitude
  // ORP121 C-04: Constant-power pan law applies -3 dB (0.707) at center
  // Expected: 0.637 * 0.5 * 0.707 = 0.225
  float avg_output = 0.0f;
  for (uint32_t i = BUFFER_SIZE / 2; i < BUFFER_SIZE; ++i) { // Second half (after transient)
    avg_output += std::abs(outputs[0][i]);
  }
  avg_output /= (BUFFER_SIZE / 2);

  // Expect approximately 0.225 (0.5 peak × 0.637 sine × 0.707 pan law)
  EXPECT_NEAR(avg_output, 0.225f, 0.05f);
}

TEST_F(RoutingMatrixTest, MasterGainAttenuation) {
  // Configure for single channel
  config.num_channels = 1;
  config.num_groups = 1;
  matrix->initialize(config);

  // Set master gain to -6 dB
  matrix->setMasterGain(-6.0f);

  // Create test inputs
  auto inputs = createTestInputs(1, BUFFER_SIZE, 1.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process multiple buffers to let gain smoothing settle
  for (int i = 0; i < 10; ++i) {
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // Output should be attenuated by master gain
  // For sine wave with -6 dB gain: avg(abs(x)) ≈ 0.318
  // ORP121 C-04: Constant-power pan law applies -3 dB (0.707) at center
  // Expected: 0.637 * 0.5 * 0.707 = 0.225
  float avg_output = 0.0f;
  for (uint32_t i = BUFFER_SIZE / 2; i < BUFFER_SIZE; ++i) {
    avg_output += std::abs(outputs[0][i]);
  }
  avg_output /= (BUFFER_SIZE / 2);

  // Expect approximately 0.225 (0.5 peak × 0.637 sine × 0.707 pan law)
  EXPECT_NEAR(avg_output, 0.225f, 0.05f);
}

// ============================================================================
// Mute/Solo Tests
// ============================================================================

TEST_F(RoutingMatrixTest, ChannelMuteSilencesOutput) {
  // Configure for single channel
  config.num_channels = 1;
  config.num_groups = 1;
  matrix->initialize(config);

  // Mute channel 0
  matrix->setChannelMute(0, true);

  // Create test inputs
  auto inputs = createTestInputs(1, BUFFER_SIZE, 1.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  // Output should be silence
  for (uint32_t i = 0; i < BUFFER_SIZE; ++i) {
    EXPECT_FLOAT_EQ(outputs[0][i], 0.0f);
    EXPECT_FLOAT_EQ(outputs[1][i], 0.0f);
  }
}

TEST_F(RoutingMatrixTest, MasterMuteSilencesOutput) {
  // Configure for single channel
  config.num_channels = 1;
  config.num_groups = 1;
  matrix->initialize(config);

  // Enable master mute
  matrix->setMasterMute(true);

  // Create test inputs
  auto inputs = createTestInputs(1, BUFFER_SIZE, 1.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  // Output should be silence
  for (uint32_t i = 0; i < BUFFER_SIZE; ++i) {
    EXPECT_FLOAT_EQ(outputs[0][i], 0.0f);
    EXPECT_FLOAT_EQ(outputs[1][i], 0.0f);
  }
}

TEST_F(RoutingMatrixTest, SoloChannelMutesOthers) {
  matrix->initialize(config);

  // Solo channel 0 (others should be muted)
  matrix->setChannelSolo(0, true);

  // Verify solo is active
  EXPECT_TRUE(matrix->isSoloActive());

  // Channel 0 should NOT be muted
  EXPECT_FALSE(matrix->isChannelMuted(0));

  // Channel 1 should be effectively muted (solo active, not solo'd)
  EXPECT_TRUE(matrix->isChannelMuted(1));
}

TEST_F(RoutingMatrixTest, GroupSoloDoesNotMuteSourceChannels) {
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupSolo(0, true), SessionGraphError::OK);

  EXPECT_TRUE(matrix->isSoloActive());
  for (RoutingChannelIndex channel = 0; channel < config.num_channels; ++channel)
    EXPECT_FALSE(matrix->isChannelMuted(channel));
  EXPECT_FALSE(matrix->isGroupMuted(0));
  EXPECT_TRUE(matrix->isGroupMuted(1));
}

TEST_F(RoutingMatrixTest, ChannelSoloDoesNotMuteLogicalGroups) {
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelSolo(0, true), SessionGraphError::OK);

  EXPECT_TRUE(matrix->isSoloActive());
  EXPECT_FALSE(matrix->isChannelMuted(0));
  EXPECT_TRUE(matrix->isChannelMuted(1));
  for (RoutingGroupIndex group = 0; group < config.num_groups; ++group)
    EXPECT_FALSE(matrix->isGroupMuted(group));
}

// ============================================================================
// Metering Tests
// ============================================================================

TEST_F(RoutingMatrixTest, MeteringDetectsPeak) {
  // Configure for single channel
  config.num_channels = 1;
  config.num_groups = 1;
  matrix->initialize(config);

  // Create input with known peak (1.0)
  auto inputs = createTestInputs(1, BUFFER_SIZE, 1.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  // Check master meter
  auto meter = matrix->getMasterMeter();

  // ORP121 C-04: Constant-power pan law applies -3 dB (0.707) at center
  // Peak should be close to -3 dB (unity input × 0.707 pan law)
  EXPECT_NEAR(meter.peak_db, -3.0f, 1.0f); // -3 dB due to pan law at center
}

TEST_F(RoutingMatrixTest, SoftClippingPreservesKneeCeilingAndSign) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  config.enable_clipping_protection = true;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelRoute(0, 0, 0), SessionGraphError::OK);

  const std::array<float, 16> input{-std::numeric_limits<float>::max(),
                                    -2.0f,
                                    -1.1f,
                                    -0.9f,
                                    -0.794f,
                                    -0.5f,
                                    -0.0f,
                                    0.0f,
                                    0.5f,
                                    0.794f,
                                    std::nextafter(0.794f, 1.0f),
                                    0.9f,
                                    1.0f,
                                    1.1f,
                                    2.0f,
                                    std::numeric_limits<float>::max()};
  std::array<float, input.size()> left{};
  std::array<float, input.size()> right{};
  const float* inputs[] = {input.data()};
  float* outputs[] = {left.data(), right.data()};
  ASSERT_EQ(matrix->processRouting(inputs, outputs, static_cast<uint32_t>(input.size())),
            SessionGraphError::OK);

  for (size_t frame = 0; frame < input.size(); ++frame) {
    const float magnitude = std::abs(input[frame]);
    const float expected =
        magnitude <= 0.794f
            ? input[frame]
            : std::copysign(
                  std::min(0.794f + std::tanh((magnitude - 0.794f) / 0.3f) * 0.3f, 0.9999f),
                  input[frame]);
    EXPECT_NEAR(left[frame], expected, 2.0e-7f) << "frame " << frame;
    EXPECT_LE(std::abs(left[frame]), 0.9999f);
    EXPECT_EQ(right[frame], 0.0f);
    if (frame > 0) {
      EXPECT_GE(left[frame], left[frame - 1]);
    }
  }
  EXPECT_GT(matrix->getMasterMeter().clip_count, 0u);
}

namespace {

constexpr std::array<float, 4> kLimiterProbe{0.9f, 1.0f, 1.1f, 2.0f};

RoutingConfig limiterProbeConfig(bool clippingProtection) {
  RoutingConfig config;
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  config.enable_clipping_protection = clippingProtection;
  return config;
}

std::array<float, 4> renderLimiterProbe(RoutingMatrix& matrix) {
  std::array<float, 4> left{};
  std::array<float, 4> right{};
  const float* inputs[] = {kLimiterProbe.data()};
  float* outputs[] = {left.data(), right.data()};
  EXPECT_EQ(matrix.processRouting(inputs, outputs, static_cast<uint32_t>(kLimiterProbe.size())),
            SessionGraphError::OK);
  return left;
}

} // namespace

TEST(RoutingMatrixClippingProtectionTest, SwitchedOffAtInitializePassesPeaksAboveFullScale) {
  RoutingMatrix matrix;
  ASSERT_EQ(matrix.initialize(limiterProbeConfig(false)), SessionGraphError::OK);
  ASSERT_EQ(matrix.setChannelRoute(0, 0, 0), SessionGraphError::OK);
  EXPECT_FALSE(matrix.clippingProtectionEnabled());

  const auto left = renderLimiterProbe(matrix);
  for (size_t frame = 0; frame < kLimiterProbe.size(); ++frame) {
    EXPECT_EQ(left[frame], kLimiterProbe[frame]) << "frame " << frame;
  }
  // Metering is taken ahead of the limiter, so the master still reports the over-full-scale peak.
  EXPECT_GT(matrix.getMasterMeter().clip_count, 0u);
}

TEST(RoutingMatrixClippingProtectionTest, RuntimeToggleAppliesFromTheNextBlockAndSurvivesResets) {
  RoutingMatrix matrix;
  ASSERT_EQ(matrix.initialize(limiterProbeConfig(true)), SessionGraphError::OK);
  ASSERT_EQ(matrix.setChannelRoute(0, 0, 0), SessionGraphError::OK);
  ASSERT_TRUE(matrix.clippingProtectionEnabled());

  auto left = renderLimiterProbe(matrix);
  for (const float sample : left) {
    EXPECT_LE(std::abs(sample), 0.9999f);
  }

  matrix.setClippingProtection(false);
  EXPECT_FALSE(matrix.clippingProtectionEnabled());
  left = renderLimiterProbe(matrix);
  for (size_t frame = 0; frame < kLimiterProbe.size(); ++frame) {
    EXPECT_EQ(left[frame], kLimiterProbe[frame]) << "frame " << frame;
  }

  // Snapshots and reset never carry the switch.
  const RoutingSnapshot snapshot = matrix.saveSnapshot("limiter off");
  matrix.setClippingProtection(true);
  ASSERT_EQ(matrix.loadSnapshot(snapshot), SessionGraphError::OK);
  EXPECT_TRUE(matrix.clippingProtectionEnabled());
  matrix.setClippingProtection(false);
  ASSERT_EQ(matrix.reset(), SessionGraphError::OK);
  EXPECT_FALSE(matrix.clippingProtectionEnabled());
  left = renderLimiterProbe(matrix);
  EXPECT_EQ(left[3], 2.0f);

  matrix.setClippingProtection(true);
  left = renderLimiterProbe(matrix);
  for (const float sample : left) {
    EXPECT_LE(std::abs(sample), 0.9999f);
  }
}

TEST_F(RoutingMatrixTest, StereoMetersIncludeRightOnlySignal) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelPan(0, 1.0f), SessionGraphError::OK);

  std::array<float, BUFFER_SIZE> input{};
  input.fill(0.5f);
  std::array<float, BUFFER_SIZE> left{};
  std::array<float, BUFFER_SIZE> right{};
  const float* inputs[] = {input.data()};
  float* outputs[] = {left.data(), right.data()};

  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);

  const auto groupMeter = matrix->getGroupMeter(0);
  const auto masterMeter = matrix->getMasterMeter();
  EXPECT_GT(groupMeter.peak_db, -7.0f);
  EXPECT_GT(masterMeter.peak_db, -7.0f);
  EXPECT_GT(groupMeter.rms_db, -10.0f);
}

TEST_F(RoutingMatrixTest, OutputMetersReportEachPhysicalLane) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelPan(0, 1.0f), SessionGraphError::OK);

  std::array<float, BUFFER_SIZE> input{};
  input.fill(0.5f);
  std::array<float, BUFFER_SIZE> left{};
  std::array<float, BUFFER_SIZE> right{};
  const float* inputs[] = {input.data()};
  float* outputs[] = {left.data(), right.data()};

  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);
  EXPECT_FLOAT_EQ(matrix->getOutputMeter(0).peak_db, -100.0f);
  EXPECT_GT(matrix->getOutputMeter(1).peak_db, -7.0f);
  EXPECT_GT(matrix->getOutputMeter(1).rms_db, -7.0f);
  EXPECT_FLOAT_EQ(matrix->getOutputMeter(2).peak_db, -100.0f);
}

TEST_F(RoutingMatrixTest, ChannelMetersReportIsolatedEffectiveContributions) {
  config.num_channels = 2;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.gain_smoothing_ms = 0.0f;

  const auto render = [&](bool reverse_channels) {
    auto routed = createRoutingMatrix();
    EXPECT_EQ(routed->initialize(config), SessionGraphError::OK);

    std::array<std::array<float, BUFFER_SIZE>, 2> input{};
    for (RoutingChannelIndex channel = 0; channel < 2; ++channel) {
      const bool source_a = reverse_channels ? channel == 1 : channel == 0;
      input[channel].fill(source_a ? 0.8f : 0.5f);
      EXPECT_EQ(routed->setChannelGroup(channel, 0), SessionGraphError::OK);
      EXPECT_EQ(routed->setChannelGain(channel, source_a ? -6.0f : -12.0f), SessionGraphError::OK);
      EXPECT_EQ(routed->setChannelPan(channel, source_a ? -1.0f : 1.0f), SessionGraphError::OK);
    }

    const float* inputs[] = {input[0].data(), input[1].data()};
    std::array<float, BUFFER_SIZE> left{};
    std::array<float, BUFFER_SIZE> right{};
    float* outputs[] = {left.data(), right.data()};
    EXPECT_EQ(routed->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);

    std::array<AudioMeter, 2> readings = {routed->getChannelMeter(0), routed->getChannelMeter(1)};
    if (reverse_channels) {
      std::swap(readings[0], readings[1]);
    }
    return readings;
  };

  const auto forward = render(false);
  const auto reversed = render(true);
  const float source_a_peak = 0.8f * std::pow(10.0f, -6.0f / 20.0f);
  const float source_b_peak = 0.5f * std::pow(10.0f, -12.0f / 20.0f);
  const auto to_db = [](float linear) { return 20.0f * std::log10(linear); };

  EXPECT_NEAR(forward[0].peak_db, to_db(source_a_peak), 0.01f);
  EXPECT_NEAR(forward[0].rms_db, to_db(source_a_peak / std::sqrt(2.0f)), 0.01f);
  EXPECT_NEAR(forward[1].peak_db, to_db(source_b_peak), 0.01f);
  EXPECT_NEAR(forward[1].rms_db, to_db(source_b_peak / std::sqrt(2.0f)), 0.01f);
  EXPECT_NEAR(reversed[0].peak_db, forward[0].peak_db, 0.0001f);
  EXPECT_NEAR(reversed[0].rms_db, forward[0].rms_db, 0.0001f);
  EXPECT_NEAR(reversed[1].peak_db, forward[1].peak_db, 0.0001f);
  EXPECT_NEAR(reversed[1].rms_db, forward[1].rms_db, 0.0001f);
}

TEST_F(RoutingMatrixTest, ChannelMetersPublishCurrentSilenceForMuteSoloAndNullInput) {
  config.num_channels = 2;
  config.num_groups = 1;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  std::array<float, BUFFER_SIZE> source_a{};
  std::array<float, BUFFER_SIZE> source_b{};
  source_a.fill(0.4f);
  source_b.fill(0.3f);
  std::array<float, BUFFER_SIZE> left{};
  std::array<float, BUFFER_SIZE> right{};
  float* outputs[] = {left.data(), right.data()};
  const float* inputs[] = {source_a.data(), source_b.data()};

  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);
  EXPECT_GT(matrix->getChannelMeter(1).peak_db, -100.0f);

  ASSERT_EQ(matrix->setChannelMute(1, true), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(1).peak_db, -100.0f);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(1).rms_db, -100.0f);
  EXPECT_GT(matrix->getGroupMeter(0).peak_db, -100.0f);
  EXPECT_GT(matrix->getMasterMeter().peak_db, -100.0f);
  ASSERT_EQ(matrix->setChannelMute(1, false), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelMute(0, true), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(0).peak_db, -100.0f);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(0).rms_db, -100.0f);
  EXPECT_GT(matrix->getChannelMeter(1).peak_db, -100.0f);
  EXPECT_GT(matrix->getGroupMeter(0).peak_db, -100.0f);
  EXPECT_GT(matrix->getMasterMeter().peak_db, -100.0f);

  ASSERT_EQ(matrix->setChannelMute(0, false), SessionGraphError::OK);

  ASSERT_EQ(matrix->setChannelSolo(0, true), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(1).peak_db, -100.0f);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(1).rms_db, -100.0f);

  ASSERT_EQ(matrix->setChannelSolo(0, false), SessionGraphError::OK);
  const float* null_input[] = {source_a.data(), nullptr};
  ASSERT_EQ(matrix->processRouting(null_input, outputs, BUFFER_SIZE), SessionGraphError::OK);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(1).peak_db, -100.0f);
  EXPECT_FLOAT_EQ(matrix->getChannelMeter(1).rms_db, -100.0f);
}

TEST_F(RoutingMatrixTest, GroupAndMasterMetersRetainSummedStageReadings) {
  config.num_channels = 2;
  config.num_groups = 1;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  std::array<float, BUFFER_SIZE> source_a{};
  std::array<float, BUFFER_SIZE> source_b{};
  source_a.fill(0.25f);
  source_b.fill(0.25f);
  const float* inputs[] = {source_a.data(), source_b.data()};
  std::array<float, BUFFER_SIZE> left{};
  std::array<float, BUFFER_SIZE> right{};
  float* outputs[] = {left.data(), right.data()};
  ASSERT_EQ(matrix->processRouting(inputs, outputs, BUFFER_SIZE), SessionGraphError::OK);

  const AudioMeter channel = matrix->getChannelMeter(0);
  const AudioMeter group = matrix->getGroupMeter(0);
  const AudioMeter master = matrix->getMasterMeter();
  EXPECT_NEAR(group.peak_db - channel.peak_db, 6.0206f, 0.01f);
  EXPECT_NEAR(group.rms_db - channel.rms_db, 6.0206f, 0.01f);
  EXPECT_NEAR(master.peak_db, group.peak_db, 0.01f);
  EXPECT_NEAR(master.rms_db, group.rms_db, 0.01f);
}

// ============================================================================
// Snapshot Tests
// ============================================================================

TEST_F(RoutingMatrixTest, SaveSnapshotCapturesState) {
  matrix->initialize(config);

  // Configure channels
  matrix->setChannelGain(0, -6.0f);
  matrix->setChannelMute(1, true);
  matrix->setChannelSolo(2, true);

  // Save snapshot
  auto snapshot = matrix->saveSnapshot("Test Snapshot");

  EXPECT_EQ(snapshot.name, "Test Snapshot");
  EXPECT_EQ(snapshot.channels.size(), 4);
  EXPECT_EQ(snapshot.groups.size(), 2);
}

TEST_F(RoutingMatrixTest, SnapshotRevisionAndProvenanceAreDeterministic) {
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  RoutingSnapshotContext firstContext;
  firstContext.controlTimeMs = 1234;
  firstContext.audioPosition = TimePoint::fromSamples(2048);
  const auto first = matrix->saveSnapshot("First", firstContext);

  RoutingSnapshotContext secondContext;
  secondContext.controlTimeMs = 9999;
  const auto second = matrix->saveSnapshot("Second", secondContext);

  EXPECT_EQ(first.captureRevision, 1u);
  EXPECT_EQ(second.captureRevision, 2u);
  ASSERT_TRUE(first.controlTimeMs.has_value());
  EXPECT_EQ(*first.controlTimeMs, 1234u);
  ASSERT_TRUE(first.audioPosition.has_value());
  EXPECT_EQ(first.audioPosition->samples(), 2048);
  EXPECT_FALSE(second.audioPosition.has_value());

  ASSERT_EQ(first.channels.size(), second.channels.size());
  ASSERT_EQ(first.groups.size(), second.groups.size());
  EXPECT_FLOAT_EQ(first.master_gain_db, second.master_gain_db);
  EXPECT_EQ(first.master_mute, second.master_mute);
}

TEST_F(RoutingMatrixTest, LoadSnapshotRestoresState) {
  matrix->initialize(config);

  // Configure channels
  matrix->setChannelGain(0, -6.0f);
  matrix->setChannelMute(1, true);

  // Save snapshot
  auto snapshot = matrix->saveSnapshot("Saved State");

  // Change state
  matrix->setChannelGain(0, 0.0f);
  matrix->setChannelMute(1, false);

  // Load snapshot (restore)
  auto result = matrix->loadSnapshot(snapshot);

  EXPECT_EQ(result, SessionGraphError::OK);

  // Verify state restored (channels should have original settings)
  // (Direct verification requires getChannelConfig, which is not in interface)
  // For now, just verify load succeeded
}

TEST_F(RoutingMatrixTest, ResetClearsAllState) {
  matrix->initialize(config);

  // Configure channels
  matrix->setChannelGain(0, -6.0f);
  matrix->setChannelMute(1, true);
  matrix->setMasterGain(-3.0f);

  // Reset
  auto result = matrix->reset();

  EXPECT_EQ(result, SessionGraphError::OK);

  // Solo should be inactive after reset
  EXPECT_FALSE(matrix->isSoloActive());
}

// ============================================================================
// Stress Tests
// ============================================================================

TEST_F(RoutingMatrixTest, Process64ChannelsSimultaneously) {
  // Reconfigure for maximum channels
  config.num_channels = 64;
  config.num_groups = 16;
  config.num_outputs = 2;

  matrix->initialize(config);

  // Create 64-channel input
  auto inputs = createTestInputs(64, BUFFER_SIZE, 0.1f); // Low amplitude to avoid clipping
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process
  auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  EXPECT_EQ(result, SessionGraphError::OK);

  // Verify output has signal (sum of 64 channels)
  bool has_signal = false;
  for (uint32_t i = 0; i < BUFFER_SIZE; ++i) {
    if (std::abs(outputs[0][i]) > 0.01f) {
      has_signal = true;
      break;
    }
  }
  EXPECT_TRUE(has_signal);
}

TEST_F(RoutingMatrixTest, RapidParameterChanges) {
  matrix->initialize(config);

  // Create test inputs
  auto inputs = createTestInputs(4, BUFFER_SIZE, 0.5f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Rapidly change parameters while processing
  for (int i = 0; i < 100; ++i) {
    // Change gains
    float gain = -12.0f + (i % 24); // Cycle through -12 to +12 dB
    matrix->setChannelGain(0, gain);
    matrix->setGroupGain(0, gain);
    matrix->setMasterGain(gain / 2.0f);

    // Process
    auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
    EXPECT_EQ(result, SessionGraphError::OK);
  }

  // Should complete without crashes or errors
  EXPECT_TRUE(true);
}

// ============================================================================
// Edge Cases
// ============================================================================

TEST_F(RoutingMatrixTest, UnassignedChannelProducesNoOutput) {
  // Configure for single channel
  config.num_channels = 1;
  config.num_groups = 1;
  matrix->initialize(config);

  // Unassign channel 0 from all groups
  matrix->setChannelGroup(0, UNASSIGNED_GROUP);

  // Create test inputs (1 channel to match config)
  auto inputs = createTestInputs(1, BUFFER_SIZE, 1.0f);
  auto input_ptrs = toPointerArray(inputs);

  // Create outputs
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(inputs); // Using inputs array just has pointers to test code
                                             // for outputs Fixed - create proper output pointers
  auto output_ptrs_fixed = toPointerArray(outputs);

  // Process
  matrix->processRouting(input_ptrs.data(), output_ptrs_fixed.data(), BUFFER_SIZE);

  // Output should be silence (unassigned channel doesn't route)
  for (uint32_t i = 0; i < BUFFER_SIZE; ++i) {
    EXPECT_FLOAT_EQ(outputs[0][i], 0.0f);
  }
}

TEST_F(RoutingMatrixTest, ProcessWithoutInitializeFails) {
  // Don't initialize

  // Create dummy buffers
  auto inputs = createTestInputs(1, BUFFER_SIZE);
  auto input_ptrs = toPointerArray(inputs);

  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process should fail
  auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);

  EXPECT_EQ(result, SessionGraphError::NotInitialized);
}

TEST_F(RoutingMatrixTest, ProcessWithOversizedBufferSucceeds) {
  // FTR028: a block larger than the internal slice (MAX_BUFFER_SIZE = 2048) is
  // no longer rejected — processRouting() chunks it internally and processes
  // the whole block. (Previously this returned InvalidParameter and produced
  // no output, which silently summed FourTrack bounces to silence.)
  matrix->initialize(config); // 4 channels per SetUp()

  // Inputs must match config.num_channels (4) to be dereferenced safely.
  auto inputs = createTestInputs(4, 4096);
  auto input_ptrs = toPointerArray(inputs);

  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(4096, 0.0f);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process should succeed for the oversized block.
  auto result = matrix->processRouting(input_ptrs.data(), output_ptrs.data(), 4096);

  EXPECT_EQ(result, SessionGraphError::OK);
}

// ============================================================================
// ORP121 Q-05: Headroom Management Tests
// ============================================================================

TEST_F(RoutingMatrixTest, HeadroomModeNoneNoAttenuation) {
  // HeadroomMode::None should not attenuate the signal
  config.headroom_mode = HeadroomMode::None;
  config.num_channels = 2;
  config.num_groups = 1;
  config.gain_smoothing_ms = 0.1f; // Fast smoothing for test
  config.enable_clipping_protection = false;
  matrix->initialize(config);

  // Assign both channels to group 0
  matrix->setChannelGroup(0, 0);
  matrix->setChannelGroup(1, 0);
  matrix->setChannelGain(0, 0.0f); // Unity gain
  matrix->setChannelGain(1, 0.0f); // Unity gain
  matrix->setGroupGain(0, 0.0f);   // Unity gain
  matrix->setMasterGain(0.0f);     // Unity gain

  // Create constant amplitude test inputs (0.5 for both channels)
  std::vector<std::vector<float>> inputs(2);
  for (auto& in : inputs) {
    in.resize(BUFFER_SIZE, 0.5f);
  }
  auto input_ptrs = toPointerArray(inputs);

  // Create output buffers
  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE, 0.0f);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process a few times to let gain smoothers settle
  for (int i = 0; i < 10; ++i) {
    std::fill(outputs[0].begin(), outputs[0].end(), 0.0f);
    std::fill(outputs[1].begin(), outputs[1].end(), 0.0f);
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // With HeadroomMode::None, output should be sum of inputs: 0.5 + 0.5 = 1.0
  // (allowing for constant-power pan law at center, each channel contributes ~0.707 * 0.5)
  // Two centered channels: 2 * (0.707 * 0.5) ≈ 0.707
  float expected = 2.0f * (0.707107f * 0.5f);
  EXPECT_NEAR(outputs[0][BUFFER_SIZE - 1], expected, 0.05f);
}

TEST_F(RoutingMatrixTest, HeadroomModePerGroupAttenuates) {
  // HeadroomMode::PerGroup should attenuate by 1/n where n = active channels in group
  config.headroom_mode = HeadroomMode::PerGroup;
  config.num_channels = 2;
  config.num_groups = 1;
  config.gain_smoothing_ms = 0.1f;
  config.enable_clipping_protection = false;
  matrix->initialize(config);

  // Assign both channels to group 0
  matrix->setChannelGroup(0, 0);
  matrix->setChannelGroup(1, 0);
  matrix->setChannelGain(0, 0.0f);
  matrix->setChannelGain(1, 0.0f);
  matrix->setGroupGain(0, 0.0f);
  matrix->setMasterGain(0.0f);

  // Create constant amplitude test inputs
  std::vector<std::vector<float>> inputs(2);
  for (auto& in : inputs) {
    in.resize(BUFFER_SIZE, 0.5f);
  }
  auto input_ptrs = toPointerArray(inputs);

  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE, 0.0f);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process multiple times to let smoothers settle
  for (int i = 0; i < 10; ++i) {
    std::fill(outputs[0].begin(), outputs[0].end(), 0.0f);
    std::fill(outputs[1].begin(), outputs[1].end(), 0.0f);
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // With 2 channels in group, headroom = 1/2 = 0.5
  // Expected: (2 * 0.707 * 0.5) * 0.5 ≈ 0.354
  float expected_none = 2.0f * (0.707107f * 0.5f);
  float expected_per_group = expected_none * 0.5f;
  EXPECT_NEAR(outputs[0][BUFFER_SIZE - 1], expected_per_group, 0.05f);
}

TEST_F(RoutingMatrixTest, HeadroomModeGlobalAttenuatesAcrossGroups) {
  // HeadroomMode::Global attenuates by 1/n where n is the number of active
  // channels across every group, not the number in one group.
  config.headroom_mode = HeadroomMode::Global;
  config.num_channels = 4;
  config.num_groups = 2;
  config.gain_smoothing_ms = 0.1f;
  config.enable_clipping_protection = false;
  matrix->initialize(config);

  // Two channels carry the signal in group 0; two silent channels occupy
  // group 1. The global count is therefore 4 while group 0 alone holds 2, so
  // the two modes attenuate differently.
  matrix->setChannelGroup(0, 0);
  matrix->setChannelGroup(1, 0);
  matrix->setChannelGroup(2, 1);
  matrix->setChannelGroup(3, 1);
  for (RoutingChannelIndex channel = 0; channel < 4; ++channel) {
    matrix->setChannelGain(channel, 0.0f);
  }
  matrix->setGroupGain(0, 0.0f);
  matrix->setGroupGain(1, 0.0f);
  matrix->setMasterGain(0.0f);

  std::vector<std::vector<float>> inputs(4);
  for (auto& in : inputs) {
    in.resize(BUFFER_SIZE, 0.0f);
  }
  inputs[0].assign(BUFFER_SIZE, 0.5f);
  inputs[1].assign(BUFFER_SIZE, 0.5f);
  auto input_ptrs = toPointerArray(inputs);

  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE, 0.0f);
  }
  auto output_ptrs = toPointerArray(outputs);

  for (int i = 0; i < 10; ++i) {
    std::fill(outputs[0].begin(), outputs[0].end(), 0.0f);
    std::fill(outputs[1].begin(), outputs[1].end(), 0.0f);
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // Four active channels: the global headroom is 1/4, where the per-group
  // headroom for group 0 would have been 1/2.
  const float expected_none = 2.0f * (0.707107f * 0.5f);
  const float expected_global = expected_none * 0.25f;
  EXPECT_NEAR(outputs[0][BUFFER_SIZE - 1], expected_global, 0.05f);
}

TEST_F(RoutingMatrixTest, TruePeakMeteringDetectsInterSamplePeaks) {
  // ORP121 Q-04: True-peak metering should detect peaks between samples
  config.metering_mode = MeteringMode::TruePeak;
  config.num_channels = 1;
  config.num_groups = 1;
  config.gain_smoothing_ms = 0.1f;
  config.enable_metering = true;
  config.enable_clipping_protection = false;
  matrix->initialize(config);

  matrix->setChannelGroup(0, 0);
  matrix->setChannelGain(0, 0.0f);
  matrix->setGroupGain(0, 0.0f);
  matrix->setMasterGain(0.0f);

  // Create test signal: two samples that will create an inter-sample peak
  // At samples [0.7, -0.7], the true peak between them is higher than 0.7
  std::vector<std::vector<float>> inputs(1);
  inputs[0].resize(BUFFER_SIZE, 0.0f);
  // Create a pattern that will produce inter-sample peaks
  for (uint32_t i = 0; i < BUFFER_SIZE; i += 2) {
    inputs[0][i] = 0.7f;
    inputs[0][i + 1] = -0.7f;
  }
  auto input_ptrs = toPointerArray(inputs);

  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE, 0.0f);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process multiple times to let smoothers settle
  for (int i = 0; i < 10; ++i) {
    std::fill(outputs[0].begin(), outputs[0].end(), 0.0f);
    std::fill(outputs[1].begin(), outputs[1].end(), 0.0f);
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // Get meter reading
  AudioMeter meter = matrix->getMasterMeter();

  // True-peak should detect inter-sample peaks higher than sample peak
  // The sample peak is 0.7, but true-peak may be higher due to interpolation
  // We just verify it detected a significant peak (> 0.5 after pan law)
  float peak_linear = std::pow(10.0f, meter.peak_db / 20.0f);
  EXPECT_GT(peak_linear, 0.3f);

  std::cout << "[True-Peak] Detected peak: " << meter.peak_db << " dBFS (" << peak_linear
            << " linear)\n";
}

TEST_F(RoutingMatrixTest, HeadroomModeLogarithmicAttenuates) {
  // HeadroomMode::Logarithmic should attenuate by 1/sqrt(n)
  config.headroom_mode = HeadroomMode::Logarithmic;
  config.num_channels = 4;
  config.num_groups = 1;
  config.gain_smoothing_ms = 0.1f;
  config.enable_clipping_protection = false;
  matrix->initialize(config);

  // Assign all 4 channels to group 0
  for (int i = 0; i < 4; ++i) {
    matrix->setChannelGroup(i, 0);
    matrix->setChannelGain(i, 0.0f);
  }
  matrix->setGroupGain(0, 0.0f);
  matrix->setMasterGain(0.0f);

  // Create constant amplitude test inputs
  std::vector<std::vector<float>> inputs(4);
  for (auto& in : inputs) {
    in.resize(BUFFER_SIZE, 0.5f);
  }
  auto input_ptrs = toPointerArray(inputs);

  std::vector<std::vector<float>> outputs(2);
  for (auto& out : outputs) {
    out.resize(BUFFER_SIZE, 0.0f);
  }
  auto output_ptrs = toPointerArray(outputs);

  // Process multiple times to let smoothers settle
  for (int i = 0; i < 10; ++i) {
    std::fill(outputs[0].begin(), outputs[0].end(), 0.0f);
    std::fill(outputs[1].begin(), outputs[1].end(), 0.0f);
    matrix->processRouting(input_ptrs.data(), output_ptrs.data(), BUFFER_SIZE);
  }

  // With 4 channels, logarithmic headroom = 1/sqrt(4) = 0.5
  // Expected: (4 * 0.707 * 0.5) * 0.5 ≈ 0.707
  float expected_none = 4.0f * (0.707107f * 0.5f);
  float expected_log = expected_none * (1.0f / std::sqrt(4.0f));
  EXPECT_NEAR(outputs[0][BUFFER_SIZE - 1], expected_log, 0.1f);
}

// ============================================================================
// FTR028: Block-size ceiling / internal chunking
// ============================================================================
//
// Regression coverage for FTR028: processRouting() must accept blocks larger
// than the internal slice size (kRoutingSliceFrames == 2048) by chunking
// internally, rather than silently rejecting them and producing no output.
// A large offline bounce/export block must pass signal through at the correct
// gain across the ENTIRE block, including past the 2048-frame boundary.

// Helper: single-channel, single-group config with a DC (constant) input so
// the expected output is exactly predictable (no smoothing transient: gain and
// pan default to unity/center and never change, so the smoothers sit still).
namespace {
constexpr float kConstantPowerCenter = 0.707f; // pan law at center (-3 dB)

void configureSingleChannelDC(IRoutingMatrix& matrix, RoutingConfig& config) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.enable_metering = false;
  config.enable_clipping_protection = false; // keep math linear for assertions
  ASSERT_EQ(matrix.initialize(config), SessionGraphError::OK);
}
} // namespace

TEST_F(RoutingMatrixTest, ExposesMaxBlockFramesContract) {
  matrix->initialize(config);
  // FTR028: the internal slice granularity is exposed publicly and matches the
  // documented constant.
  EXPECT_EQ(matrix->maxBlockFrames(), kRoutingSliceFrames);
  EXPECT_EQ(kRoutingSliceFrames, 2048u);
}

TEST_F(RoutingMatrixTest, ProcessRoutingBoundaryBlockPassesSignal) {
  // Exactly the slice boundary (2048) must still work and pass signal.
  configureSingleChannelDC(*matrix, config);

  const uint32_t frames = kRoutingSliceFrames; // 2048
  const float amplitude = 0.5f;

  std::vector<float> input(frames, amplitude);
  const float* input_ptrs[1] = {input.data()};

  std::vector<std::vector<float>> outputs(2, std::vector<float>(frames, -999.0f));
  auto output_ptrs = toPointerArray(outputs);

  auto result = matrix->processRouting(input_ptrs, output_ptrs.data(), frames);
  ASSERT_EQ(result, SessionGraphError::OK);

  // DC input through unity gain + constant-power center pan.
  const float expected = amplitude * kConstantPowerCenter; // ~0.3535
  EXPECT_NEAR(outputs[0][frames - 1], expected, 0.01f);
  EXPECT_NEAR(outputs[1][frames - 1], expected, 0.01f);
}

TEST_F(RoutingMatrixTest, ProcessRoutingOnePastBoundaryPassesTailSample) {
  configureSingleChannelDC(*matrix, config);
  const uint32_t frames = kRoutingSliceFrames + 1;
  const float amplitude = 0.5f;
  std::vector<float> input(frames, amplitude);
  const float* input_ptrs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(frames, -999.0f));
  auto output_ptrs = toPointerArray(outputs);

  ASSERT_EQ(matrix->processRouting(input_ptrs, output_ptrs.data(), frames), SessionGraphError::OK);
  const float expected = amplitude * kConstantPowerCenter;
  EXPECT_NEAR(outputs[0][2048], expected, 0.01f);
  EXPECT_NEAR(outputs[1][2048], expected, 0.01f);
}

TEST_F(RoutingMatrixTest, ProcessRoutingLargeBlockChunksAndPassesSignal) {
  // FTR028 core: a 4096-frame block (2x the internal slice) must NOT be
  // rejected and must pass signal across the WHOLE block, including samples
  // past the 2048 boundary that the old ceiling would have dropped.
  configureSingleChannelDC(*matrix, config);

  const uint32_t frames = 4096; // 2 * kRoutingSliceFrames
  const float amplitude = 0.5f;

  std::vector<float> input(frames, amplitude);
  const float* input_ptrs[1] = {input.data()};

  // Pre-fill outputs with a sentinel so untouched samples are detectable.
  std::vector<std::vector<float>> outputs(2, std::vector<float>(frames, -999.0f));
  auto output_ptrs = toPointerArray(outputs);

  auto result = matrix->processRouting(input_ptrs, output_ptrs.data(), frames);
  ASSERT_EQ(result, SessionGraphError::OK);

  const float expected = amplitude * kConstantPowerCenter; // ~0.3535

  // Assert CONTENT at exact sample positions across the entire block:
  // first sample, just before the boundary, exactly at the boundary (first
  // sample of the second slice), and the last sample.
  for (uint32_t pos : {0u, 2047u, 2048u, frames - 1}) {
    EXPECT_NEAR(outputs[0][pos], expected, 0.01f) << "left @ frame " << pos;
    EXPECT_NEAR(outputs[1][pos], expected, 0.01f) << "right @ frame " << pos;
  }

  // No sentinel survived anywhere: every sample was written (no silent tail).
  for (uint32_t i = 0; i < frames; ++i) {
    ASSERT_GT(outputs[0][i], expected - 0.05f) << "left silent/untouched @ " << i;
    ASSERT_GT(outputs[1][i], expected - 0.05f) << "right silent/untouched @ " << i;
  }
}

TEST_F(RoutingMatrixTest, ProcessRoutingLargeBlockMatchesChunkedEquivalent) {
  // The chunked large-block path must produce identical output to feeding the
  // same signal as consecutive 2048-frame calls — proving chunking is a pure
  // decomposition, not an approximation. Uses a fresh matrix per path.
  const uint32_t total = 5000; // deliberately not a multiple of 2048
  const float amplitude = 0.4f;
  std::vector<float> input(total, amplitude);

  // Path A: single large call.
  auto matrixA = createRoutingMatrix();
  RoutingConfig cfgA = config;
  configureSingleChannelDC(*matrixA, cfgA);
  const float* inA[1] = {input.data()};
  std::vector<std::vector<float>> outA(2, std::vector<float>(total, 0.0f));
  std::vector<float*> outAptr = {outA[0].data(), outA[1].data()};
  ASSERT_EQ(matrixA->processRouting(inA, outAptr.data(), total), SessionGraphError::OK);

  // Path B: consecutive slices of <= 2048.
  auto matrixB = createRoutingMatrix();
  RoutingConfig cfgB = config;
  configureSingleChannelDC(*matrixB, cfgB);
  std::vector<std::vector<float>> outB(2, std::vector<float>(total, 0.0f));
  uint32_t off = 0;
  while (off < total) {
    uint32_t slice = std::min<uint32_t>(total - off, kRoutingSliceFrames);
    const float* inB[1] = {input.data() + off};
    float* outBptr[2] = {outB[0].data() + off, outB[1].data() + off};
    ASSERT_EQ(matrixB->processRouting(inB, outBptr, slice), SessionGraphError::OK);
    off += slice;
  }

  for (uint32_t i = 0; i < total; ++i) {
    EXPECT_NEAR(outA[0][i], outB[0][i], 1e-6f) << "left mismatch @ " << i;
    EXPECT_NEAR(outA[1][i], outB[1][i], 1e-6f) << "right mismatch @ " << i;
  }
}

// ============================================================================
// Coherent group-control contract
// ============================================================================

TEST_F(RoutingMatrixTest, GroupControlSnapshotReportsConfiguredAndEffectiveState) {
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  const auto initial = matrix->getRoutingControlSnapshot();
  ASSERT_EQ(initial.schema_version, kRoutingControlSnapshotSchemaVersion);
  ASSERT_EQ(initial.group_count, 2);
  EXPECT_EQ(initial.revision, 0u);

  ASSERT_EQ(matrix->setGroupGain(0, -6.0f), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupMute(0, true), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupSolo(1, true), SessionGraphError::OK);

  const auto snapshot = matrix->getRoutingControlSnapshot();
  EXPECT_EQ(snapshot.revision, 3u);
  EXPECT_FLOAT_EQ(snapshot.groups[0].gain_db, -6.0f);
  EXPECT_TRUE(snapshot.groups[0].configured_mute);
  EXPECT_FALSE(snapshot.groups[0].configured_solo);
  EXPECT_TRUE(snapshot.groups[0].effective_mute);
  EXPECT_FALSE(snapshot.groups[1].configured_mute);
  EXPECT_TRUE(snapshot.groups[1].configured_solo);
  EXPECT_FALSE(snapshot.groups[1].effective_mute);
}

TEST_F(RoutingMatrixTest, GroupControlTransactionRejectsInvalidStateWithoutMutation) {
  config.num_outputs = 4;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  const auto before = matrix->getRoutingControlSnapshot();

  auto invalid = before;
  invalid.groups[0].gain_db = -9.0f;
  invalid.groups[0].configured_mute = true;
  invalid.groups[1].output_start = 3;
  invalid.groups[1].output_width = 2;
  EXPECT_EQ(matrix->applyGroupControlSnapshot(invalid), SessionGraphError::InvalidParameter);

  const auto after = matrix->getRoutingControlSnapshot();
  EXPECT_EQ(after.revision, before.revision);
  EXPECT_FLOAT_EQ(after.groups[0].gain_db, before.groups[0].gain_db);
  EXPECT_EQ(after.groups[0].configured_mute, before.groups[0].configured_mute);
  EXPECT_EQ(after.groups[1].output_start, before.groups[1].output_start);
  EXPECT_EQ(after.groups[1].output_width, before.groups[1].output_width);
}

TEST_F(RoutingMatrixTest, GroupControlTransactionPublishesOneCoherentRevision) {
  config.num_outputs = 4;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  auto desired = matrix->getRoutingControlSnapshot();
  desired.groups[0].gain_db = -3.0f;
  desired.groups[0].configured_mute = true;
  desired.groups[0].output_start = 0;
  desired.groups[0].output_width = 2;
  desired.groups[1].gain_db = 4.0f;
  desired.groups[1].configured_solo = true;
  desired.groups[1].output_start = 2;
  desired.groups[1].output_width = 2;

  ASSERT_EQ(matrix->applyGroupControlSnapshot(desired), SessionGraphError::OK);
  const auto applied = matrix->getRoutingControlSnapshot();
  EXPECT_EQ(applied.revision, desired.revision + 1u);
  EXPECT_FLOAT_EQ(applied.groups[0].gain_db, -3.0f);
  EXPECT_TRUE(applied.groups[0].configured_mute);
  EXPECT_EQ(applied.groups[0].output_width, 2);
  EXPECT_FLOAT_EQ(applied.groups[1].gain_db, 4.0f);
  EXPECT_TRUE(applied.groups[1].configured_solo);
  EXPECT_EQ(applied.groups[1].output_start, 2);
}

TEST_F(RoutingMatrixTest, AcceptedGroupTransactionTakesEffectAtNextRenderBoundary) {
  config.num_channels = 2;
  config.num_groups = 2;
  config.num_outputs = 4;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.enable_metering = false;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  ChannelConfig channel0;
  channel0.group_index = 0;
  channel0.output_channel = 0;
  ChannelConfig channel1;
  channel1.group_index = 1;
  channel1.output_channel = 0;
  ASSERT_EQ(matrix->configureChannel(0, channel0), SessionGraphError::OK);
  ASSERT_EQ(matrix->configureChannel(1, channel1), SessionGraphError::OK);

  auto profile = matrix->getRoutingControlSnapshot();
  profile.groups[0].output_start = 1;
  profile.groups[0].output_width = 1;
  profile.groups[1].configured_mute = true;
  profile.groups[1].output_start = 3;
  profile.groups[1].output_width = 1;
  ASSERT_EQ(matrix->applyGroupControlSnapshot(profile), SessionGraphError::OK);

  std::vector<float> source0(BUFFER_SIZE, 0.25f);
  std::vector<float> source1(BUFFER_SIZE, 0.5f);
  const float* inputs[2] = {source0.data(), source1.data()};
  std::vector<std::vector<float>> outputs(config.num_outputs,
                                          std::vector<float>(BUFFER_SIZE, -999.0f));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  EXPECT_FLOAT_EQ(outputs[0].front(), 0.0f);
  EXPECT_NEAR(outputs[1].front(), 0.25f, TOLERANCE);
  EXPECT_FLOAT_EQ(outputs[2].front(), 0.0f);
  EXPECT_FLOAT_EQ(outputs[3].front(), 0.0f);
}

TEST_F(RoutingMatrixTest, RoutingPresetRecallPublishesSavedGroupControls) {
  config.num_outputs = 4;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelRoute(1, 1, 0), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelGroup(2, UNASSIGNED_GROUP), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelGroup(3, UNASSIGNED_GROUP), SessionGraphError::OK);
  auto expected = matrix->getRoutingControlSnapshot();
  expected.groups[0].gain_db = -12.0f;
  expected.groups[0].configured_mute = true;
  expected.groups[0].output_width = 1;
  expected.groups[1].gain_db = 3.0f;
  expected.groups[1].output_start = 2;
  expected.groups[1].output_width = 2;
  ASSERT_EQ(matrix->applyGroupControlSnapshot(expected), SessionGraphError::OK);
  const auto preset = matrix->saveSnapshot("routing");

  auto changed = matrix->getRoutingControlSnapshot();
  changed.groups[0].gain_db = 0.0f;
  changed.groups[0].configured_mute = false;
  changed.groups[0].output_width = 4;
  changed.groups[1].gain_db = 0.0f;
  changed.groups[1].output_start = 0;
  changed.groups[1].output_width = 4;
  ASSERT_EQ(matrix->applyGroupControlSnapshot(changed), SessionGraphError::OK);
  ASSERT_EQ(matrix->loadSnapshot(preset), SessionGraphError::OK);

  const auto recalled = matrix->getRoutingControlSnapshot();
  EXPECT_FLOAT_EQ(recalled.groups[0].gain_db, -12.0f);
  EXPECT_TRUE(recalled.groups[0].configured_mute);
  EXPECT_EQ(recalled.groups[0].output_width, 1);
  EXPECT_FLOAT_EQ(recalled.groups[1].gain_db, 3.0f);
  EXPECT_EQ(recalled.groups[1].output_start, 2);
  EXPECT_EQ(recalled.groups[1].output_width, 2);
}

TEST_F(RoutingMatrixTest, ConcurrentRenderAndQueryObserveOnlyCompleteTransactions) {
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  auto stateA = matrix->getRoutingControlSnapshot();
  stateA.groups[0].gain_db = -8.0f;
  stateA.groups[0].configured_mute = true;
  stateA.groups[1].gain_db = 2.0f;
  stateA.groups[1].configured_solo = false;
  auto stateB = stateA;
  stateB.groups[0].gain_db = 5.0f;
  stateB.groups[0].configured_mute = false;
  stateB.groups[1].gain_db = -4.0f;
  stateB.groups[1].configured_solo = true;
  ASSERT_EQ(matrix->applyGroupControlSnapshot(stateA), SessionGraphError::OK);

  std::atomic<bool> writerDone{false};
  std::atomic<bool> failed{false};
  std::thread writer([&] {
    for (int iteration = 0; iteration < 2000; ++iteration) {
      const auto& state = (iteration & 1) == 0 ? stateB : stateA;
      if (matrix->applyGroupControlSnapshot(state) != SessionGraphError::OK) {
        failed.store(true, std::memory_order_release);
      }
    }
    writerDone.store(true, std::memory_order_release);
  });

  auto inputs = createTestInputs(config.num_channels, BUFFER_SIZE);
  auto inputPointers = toPointerArray(inputs);
  std::vector<std::vector<float>> outputs(config.num_outputs, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  do {
    if (matrix->processRouting(reinterpret_cast<const float* const*>(inputPointers.data()),
                               outputPointers.data(), BUFFER_SIZE) != SessionGraphError::OK) {
      failed.store(true, std::memory_order_release);
    }
    const auto observed = matrix->getRoutingControlSnapshot();
    const bool isA = observed.groups[0].gain_db == -8.0f && observed.groups[0].configured_mute &&
                     observed.groups[1].gain_db == 2.0f && !observed.groups[1].configured_solo;
    const bool isB = observed.groups[0].gain_db == 5.0f && !observed.groups[0].configured_mute &&
                     observed.groups[1].gain_db == -4.0f && observed.groups[1].configured_solo;
    if (!isA && !isB) {
      failed.store(true, std::memory_order_release);
    }
  } while (!writerDone.load(std::memory_order_acquire));

  writer.join();
  EXPECT_FALSE(failed.load(std::memory_order_acquire));
}

// ORP282 A2: the audio thread reads group controls through a non-waiting
// seqlock. Every rendered block must use one complete transaction: a torn read
// (gain from one snapshot, mute from the other) produces an output vector that
// matches neither reference. The race is probabilistic and masked by arm64's
// ordering; x86 hosts are the effective check.
TEST_F(RoutingMatrixTest, ConcurrentRenderObservesOnlyCompleteGroupControlTransactions) {
  constexpr uint16_t kGroups = 4;
  constexpr uint32_t kFrames = 32;
  config.num_channels = kGroups;
  config.num_groups = kGroups;
  config.num_outputs = kGroups;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  config.enable_metering = false;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  for (uint16_t index = 0; index < kGroups; ++index) {
    ChannelConfig channel;
    channel.group_index = index;
    channel.output_channel = 0;
    ASSERT_EQ(matrix->configureChannel(index, channel), SessionGraphError::OK);
  }

  auto stateA = matrix->getRoutingControlSnapshot();
  for (uint16_t index = 0; index < kGroups; ++index) {
    stateA.groups[index].gain_db = -6.0f;
    stateA.groups[index].configured_mute = false;
    stateA.groups[index].configured_solo = false;
    stateA.groups[index].output_start = index;
    stateA.groups[index].output_width = 1;
  }
  auto stateB = stateA;
  for (uint16_t index = 0; index < kGroups; ++index) {
    stateB.groups[index].gain_db = 0.0f;
  }
  stateB.groups[0].configured_mute = true;

  std::vector<std::vector<float>> inputs(kGroups, std::vector<float>(kFrames, 0.5f));
  auto inputPointers = toPointerArray(inputs);
  const auto* const* inputArray = reinterpret_cast<const float* const*>(inputPointers.data());
  std::vector<std::vector<float>> outputs(kGroups, std::vector<float>(kFrames));
  auto outputPointers = toPointerArray(outputs);

  auto renderReference = [&](const RoutingControlSnapshot& state) {
    EXPECT_EQ(matrix->applyGroupControlSnapshot(state), SessionGraphError::OK);
    EXPECT_EQ(matrix->processRouting(inputArray, outputPointers.data(), kFrames),
              SessionGraphError::OK);
    std::array<float, kGroups> values{};
    for (uint16_t output = 0; output < kGroups; ++output) {
      values[output] = outputs[output][0];
    }
    return values;
  };
  const auto expectedB = renderReference(stateB);
  const auto expectedA = renderReference(stateA);
  ASSERT_EQ(expectedB[0], 0.0f);
  ASSERT_NE(expectedA[0], expectedB[0]);
  ASSERT_NE(expectedA[1], expectedB[1]);

  std::atomic<bool> stop{false};
  std::atomic<uint32_t> writerIterations{0};
  std::atomic<bool> writerFailed{false};
  std::thread writer([&] {
    for (uint32_t iteration = 0; !stop.load(std::memory_order_acquire); ++iteration) {
      const auto& state = (iteration & 1u) == 0u ? stateB : stateA;
      if (matrix->applyGroupControlSnapshot(state) != SessionGraphError::OK) {
        writerFailed.store(true, std::memory_order_release);
      }
      writerIterations.fetch_add(1, std::memory_order_release);
    }
  });

  uint32_t blocks = 0;
  uint32_t tornBlocks = 0;
  while (blocks < 20000u || writerIterations.load(std::memory_order_acquire) < 2u) {
    ASSERT_EQ(matrix->processRouting(inputArray, outputPointers.data(), kFrames),
              SessionGraphError::OK);
    bool isA = true;
    bool isB = true;
    for (uint16_t output = 0; output < kGroups; ++output) {
      for (uint32_t frame = 0; frame < kFrames; ++frame) {
        isA = isA && outputs[output][frame] == expectedA[output];
        isB = isB && outputs[output][frame] == expectedB[output];
      }
    }
    if (!isA && !isB) {
      ++tornBlocks;
    }
    ++blocks;
  }
  stop.store(true, std::memory_order_release);
  writer.join();

  EXPECT_FALSE(writerFailed.load(std::memory_order_acquire));
  EXPECT_EQ(tornBlocks, 0u) << "of " << blocks << " blocks";
}

// ORP282 A3: copyGroupOutputMeterSnapshot is a fenced seqlock reader. A
// snapshot that reports coherent must hold lanes from one publication only:
// the render thread alternates loud and silent blocks on every lane, so a
// coherent snapshot mixing loud and silent lanes is a torn read. Single-frame
// blocks over 32 groups keep each publication short enough to overlap the
// reader's copy. Probabilistic; arm64 masks most of the race.
TEST_F(RoutingMatrixTest, GroupOutputMeterSnapshotNeverMixesPublications) {
  constexpr uint16_t kGroups = 32;
  constexpr uint16_t kLanesPerGroup = 1;
  constexpr uint16_t kChannels = kGroups * kLanesPerGroup;
  constexpr uint32_t kFrames = 1;
  config.num_channels = kChannels;
  config.num_groups = kGroups;
  config.num_outputs = kChannels;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.metering_mode = MeteringMode::Peak;
  config.gain_smoothing_ms = 0.0f;
  config.enable_metering = true;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  for (uint16_t group = 0; group < kGroups; ++group) {
    ASSERT_EQ(matrix->setGroupOutputRoute(group, group * kLanesPerGroup, kLanesPerGroup),
              SessionGraphError::OK);
  }
  for (uint16_t channelIndex = 0; channelIndex < kChannels; ++channelIndex) {
    ChannelConfig channel;
    channel.group_index = channelIndex / kLanesPerGroup;
    channel.output_channel = channelIndex % kLanesPerGroup;
    ASSERT_EQ(matrix->configureChannel(channelIndex, channel), SessionGraphError::OK);
  }

  std::vector<std::vector<float>> loud(kChannels, std::vector<float>(kFrames, 0.5f));
  std::vector<std::vector<float>> silent(kChannels, std::vector<float>(kFrames, 0.0f));
  auto loudPointers = toPointerArray(loud);
  auto silentPointers = toPointerArray(silent);
  std::vector<std::vector<float>> outputs(kChannels, std::vector<float>(kFrames));
  auto outputPointers = toPointerArray(outputs);

  std::atomic<bool> renderDone{false};
  std::atomic<bool> renderFailed{false};
  std::thread render([&] {
    for (uint32_t block = 0; block < 6000u; ++block) {
      auto& inputs = (block & 1u) == 0u ? loudPointers : silentPointers;
      if (matrix->processRouting(reinterpret_cast<const float* const*>(inputs.data()),
                                 outputPointers.data(), kFrames) != SessionGraphError::OK) {
        renderFailed.store(true, std::memory_order_release);
      }
      // Leave the publication closed for a moment so coherent reads occur.
      if ((block % 64u) == 63u) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
    }
    renderDone.store(true, std::memory_order_release);
  });

  uint32_t coherentSnapshots = 0;
  uint32_t mixedSnapshots = 0;
  GroupOutputMeterSnapshot snapshot;
  while (!renderDone.load(std::memory_order_acquire)) {
    matrix->copyGroupOutputMeterSnapshot(snapshot);
    if (snapshot.coherent != 1) {
      continue;
    }
    ++coherentSnapshots;
    uint32_t loudLanes = 0;
    uint32_t totalLanes = 0;
    for (uint16_t group = 0; group < kGroups; ++group) {
      const auto& frame = snapshot.groups[group];
      if (frame.logical_lane_count != kLanesPerGroup) {
        ++mixedSnapshots;
        continue;
      }
      for (uint16_t lane = 0; lane < kLanesPerGroup; ++lane) {
        ++totalLanes;
        if (frame.lane_meters[lane].peak_db > kAudioMeterSilenceDb) {
          ++loudLanes;
        }
      }
    }
    if (loudLanes != 0u && loudLanes != totalLanes) {
      ++mixedSnapshots;
    }
  }
  render.join();

  EXPECT_FALSE(renderFailed.load(std::memory_order_acquire));
  EXPECT_GT(coherentSnapshots, 0u);
  EXPECT_EQ(mixedSnapshots, 0u) << "of " << coherentSnapshots << " coherent snapshots";
}

TEST_F(RoutingMatrixTest, GroupOutputMeterFrameUsesPostGroupLogicalLanes) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  ChannelConfig channel;
  channel.group_index = 0;
  channel.output_channel = 0;
  ASSERT_EQ(matrix->configureChannel(0, channel), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupGain(0, -6.0f), SessionGraphError::OK);

  std::vector<float> input(BUFFER_SIZE, 0.5f);
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  GroupOutputMeterSnapshot snapshot;
  matrix->copyGroupOutputMeterSnapshot(snapshot);
  ASSERT_EQ(snapshot.availability, MeterAvailability::Measured);
  ASSERT_EQ(snapshot.coherent, 1);
  ASSERT_EQ(snapshot.groups[0].availability, MeterAvailability::Measured);
  ASSERT_EQ(snapshot.groups[0].logical_lane_count, 2);
  const float legacyPeak = std::pow(10.0f, matrix->getGroupMeter(0).peak_db / 20.0f);
  const float logicalPeak = std::pow(10.0f, snapshot.groups[0].lane_meters[0].peak_db / 20.0f);
  EXPECT_NEAR(legacyPeak, 0.5f, 0.001f);
  EXPECT_NEAR(logicalPeak, 0.5f * std::pow(10.0f, -6.0f / 20.0f), 0.001f);
  EXPECT_LT(logicalPeak, legacyPeak);
  EXPECT_EQ(snapshot.groups[0].peak_definition, MeterPeakDefinition::SamplePeak);
}

TEST_F(RoutingMatrixTest, GroupOutputMeterFrameSeparatesOverlappingPhysicalRoutes) {
  config.num_channels = 2;
  config.num_groups = 2;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  ChannelConfig channel0;
  channel0.group_index = 0;
  channel0.output_channel = 0;
  ChannelConfig channel1 = channel0;
  channel1.group_index = 1;
  ASSERT_EQ(matrix->configureChannel(0, channel0), SessionGraphError::OK);
  ASSERT_EQ(matrix->configureChannel(1, channel1), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(0, 0, 1), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(1, 0, 1), SessionGraphError::OK);

  std::vector<float> source0(BUFFER_SIZE, 0.25f);
  std::vector<float> source1(BUFFER_SIZE, 0.5f);
  const float* inputs[2] = {source0.data(), source1.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  GroupOutputMeterSnapshot snapshot;
  matrix->copyGroupOutputMeterSnapshot(snapshot);
  ASSERT_EQ(snapshot.coherent, 1);
  const auto linear = [](float db) { return std::pow(10.0f, db / 20.0f); };
  EXPECT_NEAR(linear(snapshot.groups[0].lane_meters[0].peak_db), 0.25f, 0.001f);
  EXPECT_NEAR(linear(snapshot.groups[1].lane_meters[0].peak_db), 0.5f, 0.001f);
  EXPECT_NEAR(outputs[0][BUFFER_SIZE - 1], 0.75f, 0.001f);
  EXPECT_FLOAT_EQ(outputs[1][BUFFER_SIZE - 1], 0.0f);
}

TEST_F(RoutingMatrixTest, SixtyFourOutputRenderRoutesGroupToLastTwoLanes) {
  static_assert(kRoutingMaxOutputs == 64);
  config.num_channels = 2;
  config.num_groups = 1;
  config.num_outputs = 64;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  ChannelConfig left;
  left.group_index = 0;
  left.output_channel = 0;
  ChannelConfig right = left;
  right.output_channel = 1;
  ASSERT_EQ(matrix->configureChannel(0, left), SessionGraphError::OK);
  ASSERT_EQ(matrix->configureChannel(1, right), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(0, 62, 2), SessionGraphError::OK);

  std::vector<float> source0(BUFFER_SIZE, 0.25f);
  std::vector<float> source1(BUFFER_SIZE, 0.5f);
  const float* inputs[2] = {source0.data(), source1.data()};
  std::vector<std::vector<float>> outputs(64, std::vector<float>(BUFFER_SIZE, 0.0f));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  for (size_t lane = 0; lane < 62; ++lane) {
    EXPECT_FLOAT_EQ(outputs[lane][BUFFER_SIZE - 1], 0.0f) << "lane " << lane;
  }
  EXPECT_NEAR(outputs[62][BUFFER_SIZE - 1], 0.25f, 0.001f);
  EXPECT_NEAR(outputs[63][BUFFER_SIZE - 1], 0.5f, 0.001f);

  const auto linear = [](float db) { return std::pow(10.0f, db / 20.0f); };
  // Output meters report true peak, which may exceed the sample peak of a DC step.
  EXPECT_GE(linear(matrix->getOutputMeter(62).peak_db), 0.25f - 0.001f);
  EXPECT_GE(linear(matrix->getOutputMeter(63).peak_db), 0.5f - 0.001f);
  EXPECT_LT(matrix->getOutputMeter(61).peak_db, -90.0f);

  GroupOutputMeterSnapshot snapshot;
  matrix->copyGroupOutputMeterSnapshot(snapshot);
  ASSERT_EQ(snapshot.coherent, 1);
  EXPECT_EQ(snapshot.groups[0].routing_output_start, 62);
  EXPECT_EQ(snapshot.groups[0].logical_lane_count, 2);
  EXPECT_NEAR(linear(snapshot.groups[0].lane_meters[0].peak_db), 0.25f, 0.001f);
  EXPECT_NEAR(linear(snapshot.groups[0].lane_meters[1].peak_db), 0.5f, 0.001f);
}

TEST_F(RoutingMatrixTest, LogicalLanesAtOrAboveThirtyTwoAreMarkedOccupied) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 64;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  ChannelConfig channel;
  channel.group_index = 0;
  channel.output_channel = 40;
  ASSERT_EQ(matrix->configureChannel(0, channel), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(0, 0, 64), SessionGraphError::OK);

  std::vector<float> source(BUFFER_SIZE, 0.5f);
  const float* inputs[1] = {source.data()};
  std::vector<std::vector<float>> outputs(64, std::vector<float>(BUFFER_SIZE, 0.0f));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  for (size_t lane = 0; lane < 64; ++lane) {
    const float expected = lane == 40 ? 0.5f : 0.0f;
    EXPECT_NEAR(outputs[lane][BUFFER_SIZE - 1], expected, 0.001f) << "lane " << lane;
  }
  GroupOutputMeterSnapshot snapshot;
  matrix->copyGroupOutputMeterSnapshot(snapshot);
  ASSERT_EQ(snapshot.coherent, 1);
  EXPECT_NEAR(std::pow(10.0f, snapshot.groups[0].lane_meters[40].peak_db / 20.0f), 0.5f, 0.001f);
  EXPECT_GE(std::pow(10.0f, matrix->getOutputMeter(40).peak_db / 20.0f), 0.5f - 0.001f);
}

TEST_F(RoutingMatrixTest, GroupOutputMeterFrameDistinguishesSilenceUnmeasuredAndUnconfigured) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  GroupOutputMeterSnapshot before;
  matrix->copyGroupOutputMeterSnapshot(before);
  EXPECT_EQ(before.availability, MeterAvailability::Unmeasured);
  EXPECT_EQ(before.coherent, 0);

  std::vector<float> input(BUFFER_SIZE, 0.0f);
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot silent;
  matrix->copyGroupOutputMeterSnapshot(silent);
  ASSERT_EQ(silent.availability, MeterAvailability::Measured);
  ASSERT_EQ(silent.groups[0].availability, MeterAvailability::Measured);
  EXPECT_EQ(silent.groups[0].lane_meters[0].peak_db, kAudioMeterSilenceDb);

  ASSERT_EQ(matrix->setChannelRoute(0, 0, 1), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(0, 0, 1), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot narrower;
  matrix->copyGroupOutputMeterSnapshot(narrower);
  EXPECT_EQ(narrower.groups[0].logical_lane_count, 1);

  config.enable_metering = false;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  GroupOutputMeterSnapshot disabled;
  matrix->copyGroupOutputMeterSnapshot(disabled);
  EXPECT_EQ(disabled.availability, MeterAvailability::Unmeasured);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  matrix->copyGroupOutputMeterSnapshot(disabled);
  EXPECT_EQ(disabled.availability, MeterAvailability::Unmeasured);
}

TEST_F(RoutingMatrixTest, RoutingTopologyRevisionTracksChannelRouteChanges) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  std::vector<float> input(BUFFER_SIZE, 0.25f);
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot initial;
  matrix->copyGroupOutputMeterSnapshot(initial);
  ASSERT_EQ(initial.routing_topology_revision, 0u);

  ASSERT_EQ(matrix->setChannelRoute(0, 0, 1), SessionGraphError::OK);
  GroupOutputMeterSnapshot pending;
  matrix->copyGroupOutputMeterSnapshot(pending);
  EXPECT_EQ(pending.routing_topology_revision, initial.routing_topology_revision);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot applied;
  matrix->copyGroupOutputMeterSnapshot(applied);
  EXPECT_EQ(applied.routing_topology_revision, initial.routing_topology_revision + 1);
  EXPECT_NEAR(outputs[1][BUFFER_SIZE - 1], 0.25f, 0.001f);
}

TEST(RoutingMatrixTopologyPublicationTest, RejectsInProgressRoutePublication) {
  RoutingMatrix matrix;
  RoutingConfig config;
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix.initialize(config), SessionGraphError::OK);

  std::vector<float> input(512, 0.25f);
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(512));
  std::vector<float*> outputPointers = {outputs[0].data(), outputs[1].data()};
  ASSERT_EQ(matrix.processRouting(inputs, outputPointers.data(), 512), SessionGraphError::OK);

  GroupOutputMeterSnapshot initial;
  matrix.copyGroupOutputMeterSnapshot(initial);
  ASSERT_EQ(initial.coherent, 1);

  RoutingMatrixTestAccess::beginRoutePublication(matrix);
  RoutingMatrixTestAccess::publishRoute(matrix, 0, 0, 1);
  ASSERT_EQ(matrix.processRouting(inputs, outputPointers.data(), 512), SessionGraphError::OK);
  GroupOutputMeterSnapshot inProgress;
  matrix.copyGroupOutputMeterSnapshot(inProgress);
  EXPECT_EQ(inProgress.coherent, 0);
  EXPECT_EQ(inProgress.availability, MeterAvailability::Unmeasured);
  EXPECT_EQ(inProgress.routing_topology_revision, initial.routing_topology_revision);

  RoutingMatrixTestAccess::endRoutePublication(matrix);
  ASSERT_EQ(matrix.processRouting(inputs, outputPointers.data(), 512), SessionGraphError::OK);
  GroupOutputMeterSnapshot applied;
  matrix.copyGroupOutputMeterSnapshot(applied);
  EXPECT_EQ(applied.coherent, 1);
  EXPECT_EQ(applied.availability, MeterAvailability::Measured);
  EXPECT_EQ(applied.routing_topology_revision, initial.routing_topology_revision + 1);
  EXPECT_NEAR(outputs[1][511], 0.25f, 0.001f);
}

TEST_F(RoutingMatrixTest, RoutingTopologyRevisionResetsOnInitialize) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  std::vector<float> input(BUFFER_SIZE, 0.25f);
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelRoute(0, 0, 1), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  GroupOutputMeterSnapshot beforeReinitialize;
  matrix->copyGroupOutputMeterSnapshot(beforeReinitialize);
  ASSERT_GT(beforeReinitialize.routing_topology_revision, 0u);

  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot reinitialized;
  matrix->copyGroupOutputMeterSnapshot(reinitialized);
  EXPECT_EQ(reinitialized.coherent, 1);
  EXPECT_EQ(reinitialized.routing_topology_revision, 0u);
  EXPECT_NEAR(outputs[0][BUFFER_SIZE - 1], 0.25f, 0.001f);
}

TEST_F(RoutingMatrixTest, TruePeakMeterStateResetsOnSilenceMuteAndTopologyChange) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.metering_mode = MeteringMode::TruePeak;
  config.gain_smoothing_ms = 0.0f;
  config.enable_clipping_protection = false;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  std::vector<float> input(BUFFER_SIZE, 0.0f);
  input[0] = 1.2f;
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot clipped;
  matrix->copyGroupOutputMeterSnapshot(clipped);
  ASSERT_GT(clipped.groups[0].lane_meters[0].clip_count, 0u);
  const uint32_t clipCount = clipped.groups[0].lane_meters[0].clip_count;

  std::fill(input.begin(), input.end(), 0.0f);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot silent;
  matrix->copyGroupOutputMeterSnapshot(silent);
  EXPECT_EQ(silent.groups[0].lane_meters[0].peak_db, kAudioMeterSilenceDb);
  EXPECT_EQ(silent.groups[0].lane_meters[0].clip_count, clipCount);

  ASSERT_EQ(matrix->setChannelMute(0, true), SessionGraphError::OK);
  input[0] = 1.2f;
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot muted;
  matrix->copyGroupOutputMeterSnapshot(muted);
  EXPECT_EQ(muted.groups[0].lane_meters[0].peak_db, kAudioMeterSilenceDb);
  EXPECT_EQ(muted.groups[0].lane_meters[0].clip_count, clipCount);

  ASSERT_EQ(matrix->setChannelMute(0, false), SessionGraphError::OK);
  ASSERT_EQ(matrix->setChannelRoute(0, 0, 1), SessionGraphError::OK);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  GroupOutputMeterSnapshot moved;
  matrix->copyGroupOutputMeterSnapshot(moved);
  EXPECT_EQ(moved.routing_topology_revision, clipped.routing_topology_revision + 1);
  EXPECT_EQ(moved.groups[0].lane_meters[0].clip_count, clipCount);
}

TEST_F(RoutingMatrixTest, TruePeakImpulseProcessesTrailingZeros) {
  const auto renderSecondBlockPeak = [](uint32_t firstBlockFrames) {
    auto localMatrix = createRoutingMatrix();
    RoutingConfig localConfig;
    localConfig.num_channels = 1;
    localConfig.num_groups = 1;
    localConfig.num_outputs = 1;
    localConfig.source_channel_policy = SourceChannelPolicy::Discrete;
    localConfig.metering_mode = MeteringMode::TruePeak;
    localConfig.gain_smoothing_ms = 0.0f;
    localConfig.enable_clipping_protection = false;
    EXPECT_EQ(localMatrix->initialize(localConfig), SessionGraphError::OK);

    std::vector<float> first(firstBlockFrames, 0.0f);
    first[0] = 1.0f;
    const float* firstInputs[1] = {first.data()};
    std::vector<float> output(firstBlockFrames, 0.0f);
    float* firstOutputs[1] = {output.data()};
    EXPECT_EQ(localMatrix->processRouting(firstInputs, firstOutputs, firstBlockFrames),
              SessionGraphError::OK);

    std::vector<float> second(1, 0.01f);
    const float* secondInputs[1] = {second.data()};
    std::vector<float> secondOutput(1, 0.0f);
    float* secondOutputs[1] = {secondOutput.data()};
    EXPECT_EQ(localMatrix->processRouting(secondInputs, secondOutputs, 1), SessionGraphError::OK);
    GroupOutputMeterSnapshot snapshot;
    localMatrix->copyGroupOutputMeterSnapshot(snapshot);
    return std::pow(10.0f, snapshot.groups[0].lane_meters[0].peak_db / 20.0f);
  };

  const float peakAfterTrailingZeros = renderSecondBlockPeak(64);
  const float peakWithHistory = renderSecondBlockPeak(1);
  EXPECT_NEAR(peakAfterTrailingZeros, 0.01f, 0.001f);
  EXPECT_GT(peakWithHistory, peakAfterTrailingZeros + 0.005f);
}

TEST_F(RoutingMatrixTest, NonFiniteRoutingSamplesPublishFiniteSilence) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);

  std::vector<float> input(BUFFER_SIZE, 0.0f);
  input[0] = std::numeric_limits<float>::quiet_NaN();
  input[1] = std::numeric_limits<float>::infinity();
  input[2] = -std::numeric_limits<float>::infinity();
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE, 7.0f));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);
  for (const auto& output : outputs) {
    for (float sample : output) {
      EXPECT_TRUE(std::isfinite(sample));
      EXPECT_FLOAT_EQ(sample, 0.0f);
    }
  }
  const auto channelMeter = matrix->getChannelMeter(0);
  EXPECT_TRUE(std::isfinite(channelMeter.peak_db));
  EXPECT_TRUE(std::isfinite(channelMeter.rms_db));
  EXPECT_EQ(channelMeter.peak_db, kAudioMeterSilenceDb);
  GroupOutputMeterSnapshot snapshot;
  matrix->copyGroupOutputMeterSnapshot(snapshot);
  EXPECT_TRUE(std::isfinite(snapshot.groups[0].lane_meters[0].peak_db));
  EXPECT_EQ(snapshot.groups[0].lane_meters[0].peak_db, kAudioMeterSilenceDb);
}

TEST_F(RoutingMatrixTest, ConfigurationAndSnapshotValidationAreFailureAtomic) {
  config.num_channels = 2;
  config.num_groups = 2;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.gain_smoothing_ms = 0.0f;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ChannelConfig valid;
  valid.group_index = 0;
  valid.output_channel = 0;
  valid.gain_db = -3.0f;
  valid.pan = 0.25f;
  ASSERT_EQ(matrix->configureChannel(0, valid), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupGain(0, -4.0f), SessionGraphError::OK);
  ASSERT_EQ(matrix->setMasterGain(-2.0f), SessionGraphError::OK);
  const auto before = matrix->saveSnapshot("before");
  const auto controlsBefore = matrix->getRoutingControlSnapshot();

  auto invalidChannel = valid;
  invalidChannel.gain_db = std::numeric_limits<float>::quiet_NaN();
  EXPECT_EQ(matrix->configureChannel(0, invalidChannel), SessionGraphError::InvalidParameter);
  invalidChannel = valid;
  invalidChannel.pan = std::numeric_limits<float>::infinity();
  EXPECT_EQ(matrix->configureChannel(0, invalidChannel), SessionGraphError::InvalidParameter);
  const auto afterConfigure = matrix->saveSnapshot("after configure");
  EXPECT_EQ(afterConfigure.channels[0].group_index, before.channels[0].group_index);
  EXPECT_EQ(afterConfigure.channels[0].output_channel, before.channels[0].output_channel);
  EXPECT_FLOAT_EQ(afterConfigure.channels[0].gain_db, before.channels[0].gain_db);
  EXPECT_FLOAT_EQ(afterConfigure.channels[0].pan, before.channels[0].pan);

  auto invalidSnapshot = before;
  invalidSnapshot.channels[0].gain_db = std::numeric_limits<float>::infinity();
  EXPECT_EQ(matrix->loadSnapshot(invalidSnapshot), SessionGraphError::InvalidParameter);
  invalidSnapshot = before;
  invalidSnapshot.groups[0].gain_db = std::numeric_limits<float>::quiet_NaN();
  EXPECT_EQ(matrix->loadSnapshot(invalidSnapshot), SessionGraphError::InvalidParameter);
  invalidSnapshot = before;
  invalidSnapshot.master_gain_db = -std::numeric_limits<float>::infinity();
  EXPECT_EQ(matrix->loadSnapshot(invalidSnapshot), SessionGraphError::InvalidParameter);

  const auto afterSnapshot = matrix->saveSnapshot("after snapshot");
  const auto controlsAfter = matrix->getRoutingControlSnapshot();
  EXPECT_EQ(controlsAfter.revision, controlsBefore.revision);
  EXPECT_FLOAT_EQ(afterSnapshot.channels[0].gain_db, before.channels[0].gain_db);
  EXPECT_FLOAT_EQ(afterSnapshot.groups[0].gain_db, before.groups[0].gain_db);
  EXPECT_FLOAT_EQ(afterSnapshot.master_gain_db, before.master_gain_db);
}

TEST_F(RoutingMatrixTest, LufsModePreservesLegacyProxyAndLogicalSamplePeak) {
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.source_channel_policy = SourceChannelPolicy::Discrete;
  config.metering_mode = MeteringMode::LUFS;
  config.gain_smoothing_ms = 0.0f;
  config.enable_clipping_protection = false;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  ChannelConfig channel;
  channel.group_index = 0;
  channel.output_channel = 0;
  ASSERT_EQ(matrix->configureChannel(0, channel), SessionGraphError::OK);
  std::vector<float> input(BUFFER_SIZE, 0.5f);
  const float* inputs[1] = {input.data()};
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE));
  auto outputPointers = toPointerArray(outputs);
  ASSERT_EQ(matrix->processRouting(inputs, outputPointers.data(), BUFFER_SIZE),
            SessionGraphError::OK);

  const AudioMeter legacy = matrix->getGroupMeter(0);
  GroupOutputMeterSnapshot snapshot;
  matrix->copyGroupOutputMeterSnapshot(snapshot);
  const float logicalPeak = std::pow(10.0f, snapshot.groups[0].lane_meters[0].peak_db / 20.0f);
  EXPECT_EQ(snapshot.groups[0].peak_definition, MeterPeakDefinition::SamplePeak);
  EXPECT_NEAR(logicalPeak, 0.5f, 0.001f);
  EXPECT_LT(legacy.peak_db, snapshot.groups[0].lane_meters[0].peak_db);
}

// ============================================================================
// Main Entry Point
// ============================================================================

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace {
// True when every published field of a meter snapshot is unchanged. Compares
// fields rather than object representation: AudioMeter has a user-provided
// constructor and padding, so the trivially-copyable snapshot's padding is
// neither guaranteed to be initialized nor preserved by a copy.
bool meterSnapshotsMatch(const GroupOutputMeterSnapshot& lhs, const GroupOutputMeterSnapshot& rhs) {
  if (lhs.schema_version != rhs.schema_version || lhs.coherent != rhs.coherent ||
      lhs.availability != rhs.availability || lhs.group_count != rhs.group_count ||
      lhs.render_sequence != rhs.render_sequence ||
      lhs.routing_topology_revision != rhs.routing_topology_revision) {
    return false;
  }
  for (size_t group = 0; group < kRoutingControlMaxGroups; ++group) {
    if (lhs.groups[group].routing_output_start != rhs.groups[group].routing_output_start ||
        lhs.groups[group].logical_lane_count != rhs.groups[group].logical_lane_count ||
        lhs.groups[group].availability != rhs.groups[group].availability ||
        lhs.groups[group].peak_definition != rhs.groups[group].peak_definition ||
        lhs.groups[group].raw_block_frames != rhs.groups[group].raw_block_frames) {
      return false;
    }
    for (size_t lane = 0; lane < kRoutingMaxOutputs; ++lane) {
      const AudioMeter& a = lhs.groups[group].lane_meters[lane];
      const AudioMeter& b = rhs.groups[group].lane_meters[lane];
      if (a.peak_db != b.peak_db || a.rms_db != b.rms_db || a.clipping != b.clipping ||
          a.clip_count != b.clip_count) {
        return false;
      }
    }
  }
  return true;
}
} // namespace

TEST_F(RoutingMatrixTest, MalformedOutputShapeIsNoTouch) {
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  std::vector<float> left(BUFFER_SIZE, 13.0f);
  std::vector<float> right(BUFFER_SIZE, 13.0f);
  float* outputs[2] = {left.data(), right.data()};

  // One valid render establishes a measured, coherent publication. Every
  // rejected call below must leave that publication byte-for-byte identical
  // in its published fields.
  ASSERT_EQ(matrix->processRouting(nullptr, outputs, BUFFER_SIZE), SessionGraphError::OK);
  GroupOutputMeterSnapshot measured{};
  matrix->copyGroupOutputMeterSnapshot(measured);
  ASSERT_NE(measured.coherent, 0u);
  ASSERT_EQ(measured.availability, MeterAvailability::Measured);

  EXPECT_EQ(matrix->processRouting(nullptr, nullptr, BUFFER_SIZE),
            SessionGraphError::InvalidParameter);
  GroupOutputMeterSnapshot after_null_master{};
  matrix->copyGroupOutputMeterSnapshot(after_null_master);
  EXPECT_TRUE(meterSnapshotsMatch(measured, after_null_master));

  left.assign(BUFFER_SIZE, 13.0f);
  right.assign(BUFFER_SIZE, 13.0f);
  float* null_lane[2] = {left.data(), nullptr};
  EXPECT_EQ(matrix->processRouting(nullptr, null_lane, BUFFER_SIZE),
            SessionGraphError::InvalidParameter);
  GroupOutputMeterSnapshot after_null_lane{};
  matrix->copyGroupOutputMeterSnapshot(after_null_lane);
  EXPECT_TRUE(meterSnapshotsMatch(measured, after_null_lane));
  for (float sample : left) {
    EXPECT_FLOAT_EQ(sample, 13.0f);
  }
  for (float sample : right) {
    EXPECT_FLOAT_EQ(sample, 13.0f);
  }

  // Null input lanes remain valid and still produce a measured render.
  left.assign(BUFFER_SIZE, 13.0f);
  right.assign(BUFFER_SIZE, 13.0f);
  EXPECT_EQ(matrix->processRouting(nullptr, outputs, BUFFER_SIZE), SessionGraphError::OK);
  for (float sample : left) {
    EXPECT_FLOAT_EQ(sample, 0.0f);
  }
  for (float sample : right) {
    EXPECT_FLOAT_EQ(sample, 0.0f);
  }
}

// ============================================================================
// Transport output resize
// ============================================================================

TEST_F(RoutingMatrixTest, OutputResizeIsRefusedWhileAGroupRouteDoesNotFit) {
  config.num_outputs = 8;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  auto& concrete = static_cast<RoutingMatrix&>(*matrix);
  ASSERT_EQ(matrix->setChannelRoute(0, 0, 0), SessionGraphError::OK);
  for (RoutingChannelIndex channel = 1; channel < 4; ++channel) {
    ASSERT_EQ(matrix->setChannelGroup(channel, UNASSIGNED_GROUP), SessionGraphError::OK);
  }
  ASSERT_EQ(matrix->setGroupOutputRoute(0, 0, 2), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(1, 6, 2), SessionGraphError::OK);

  EXPECT_EQ(concrete.resizeOutputsForTransport(2), SessionGraphError::InvalidParameter);
  EXPECT_EQ(matrix->getConfig().num_outputs, 8u);

  ASSERT_EQ(matrix->setGroupOutputRoute(1, 0, 2), SessionGraphError::OK);
  EXPECT_EQ(concrete.resizeOutputsForTransport(2), SessionGraphError::OK);
  EXPECT_EQ(matrix->getConfig().num_outputs, 2u);

  auto inputs = createTestInputs(4, BUFFER_SIZE, 0.5f);
  auto inputPointers = toPointerArray(inputs);
  std::vector<std::vector<float>> outputs(2, std::vector<float>(BUFFER_SIZE, 0.0f));
  auto outputPointers = toPointerArray(outputs);
  float peak = 0.0f;
  for (int block = 0; block < 4; ++block) {
    ASSERT_EQ(matrix->processRouting(inputPointers.data(), outputPointers.data(), BUFFER_SIZE),
              SessionGraphError::OK);
    for (const auto& output : outputs) {
      for (const float sample : output) {
        ASSERT_TRUE(std::isfinite(sample));
        peak = std::max(peak, std::fabs(sample));
      }
    }
  }
  EXPECT_GT(peak, 0.01f);
}

TEST_F(RoutingMatrixTest, GroupRoutesAreValidatedAgainstTheResizedWidth) {
  config.num_outputs = 8;
  ASSERT_EQ(matrix->initialize(config), SessionGraphError::OK);
  auto& concrete = static_cast<RoutingMatrix&>(*matrix);
  ASSERT_EQ(matrix->setGroupOutputRoute(0, 0, 2), SessionGraphError::OK);
  ASSERT_EQ(matrix->setGroupOutputRoute(1, 0, 2), SessionGraphError::OK);
  ASSERT_EQ(concrete.resizeOutputsForTransport(2), SessionGraphError::OK);

  auto snapshot = matrix->getRoutingControlSnapshot();
  snapshot.groups[0].output_start = 4;
  snapshot.groups[0].output_width = 2;
  EXPECT_EQ(matrix->setGroupOutputRoute(0, 4, 2), SessionGraphError::InvalidParameter);
  EXPECT_EQ(matrix->applyGroupControlSnapshot(snapshot), SessionGraphError::InvalidParameter);
  EXPECT_EQ(matrix->getRoutingControlSnapshot().groups[0].output_start, 0u);

  ASSERT_EQ(concrete.resizeOutputsForTransport(8), SessionGraphError::OK);
  EXPECT_EQ(matrix->setGroupOutputRoute(0, 4, 2), SessionGraphError::OK);
  EXPECT_EQ(matrix->applyGroupControlSnapshot(snapshot), SessionGraphError::OK);
  EXPECT_EQ(matrix->getRoutingControlSnapshot().groups[0].output_start, 4u);
}
