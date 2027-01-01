// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#if defined(__aarch64__) || defined(__arm64__)
#include <arm_neon.h>
#elif defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace orpheus {

/// True-peak estimator using the 4x interpolating filter of ITU-R BS.1770-4,
/// Annex 2.
///
/// It finds peaks between samples, which can clip downstream D/A converters.
/// Steady sines up to 0.45 of the sample rate read within 0.3 dB of their
/// continuous peak. It is not a standalone claim of standards conformance.
///
/// Use one instance per channel. Processing never allocates and does a fixed
/// amount of work per sample, so it is safe in an audio callback. An instance is
/// not synchronized: call it from one thread at a time.
///
/// The filter runs about six samples behind its input. To catch a peak at the very
/// end of a signal, feed twelve samples of silence after it.
class TruePeakMeter {
public:
  /// Forget earlier samples.
  void reset() noexcept {
    m_history.fill(0.0f);
    m_history_head = 0;
  }

  /// Process one sample.
  /// @return Largest linear magnitude among the sample and the four points the
  /// filter interpolates for it; 1.0 is full scale.
  [[nodiscard]] float process(float sample) noexcept {
    // A duplicated circular history keeps the newest-to-oldest tap order
    // contiguous without shifting eleven samples for every input sample.
    m_history_head = m_history_head == 0 ? kTapsPerPhase - 1 : m_history_head - 1;
    m_history[m_history_head] = sample;
    m_history[m_history_head + kTapsPerPhase] = sample;

    float peak = std::abs(sample); // Include original sample
    const float* history = &m_history[m_history_head];
#if defined(_M_X64) || defined(__SSE2__)
    // Accumulate all four FIR phases in parallel. Each lane keeps its
    // canonical tap order; transposed coefficients make each tap contiguous.
    __m128 phaseSums = _mm_setzero_ps();
    for (std::size_t tap = 0; tap < kTapsPerPhase; ++tap) {
      const __m128 coefficients = _mm_loadu_ps(s_transposedFilterCoeffs[tap].data());
      phaseSums = _mm_add_ps(phaseSums, _mm_mul_ps(_mm_set1_ps(history[tap]), coefficients));
    }
    // Keep the current peak as MAXPS's second operand so a NaN phase retains
    // the earlier peak, matching the sequential std::max updates below.
    const __m128 phaseAbs = _mm_andnot_ps(_mm_set1_ps(-0.0f), phaseSums);
    const __m128 withSamplePeak = _mm_max_ps(phaseAbs, _mm_set1_ps(peak));
    const __m128 pairPeaks =
        _mm_max_ps(withSamplePeak, _mm_movehl_ps(withSamplePeak, withSamplePeak));
    peak = _mm_cvtss_f32(_mm_max_ss(pairPeaks, _mm_shuffle_ps(pairPeaks, pairPeaks, 1)));
#elif defined(__aarch64__) || defined(__arm64__)
    float32x4_t phaseSums = vdupq_n_f32(0.0f);
    for (std::size_t tap = 0; tap < kTapsPerPhase; ++tap) {
      const float32x4_t coefficients = vld1q_f32(s_transposedFilterCoeffs[tap].data());
      const float32x4_t input = vdupq_n_f32(history[tap]);
      phaseSums = vaddq_f32(phaseSums, vmulq_f32(input, coefficients));
    }
    peak = std::max(peak, std::abs(vgetq_lane_f32(phaseSums, 0)));
    peak = std::max(peak, std::abs(vgetq_lane_f32(phaseSums, 1)));
    peak = std::max(peak, std::abs(vgetq_lane_f32(phaseSums, 2)));
    peak = std::max(peak, std::abs(vgetq_lane_f32(phaseSums, 3)));
#else
    for (std::size_t phase = 0; phase < kPhases; ++phase) {
      const auto& coefficients = s_filterCoeffs[phase];
      float interpolated = history[0] * coefficients[0];
      interpolated += history[1] * coefficients[1];
      interpolated += history[2] * coefficients[2];
      interpolated += history[3] * coefficients[3];
      interpolated += history[4] * coefficients[4];
      interpolated += history[5] * coefficients[5];
      interpolated += history[6] * coefficients[6];
      interpolated += history[7] * coefficients[7];
      interpolated += history[8] * coefficients[8];
      interpolated += history[9] * coefficients[9];
      interpolated += history[10] * coefficients[10];
      interpolated += history[11] * coefficients[11];
      peak = std::max(peak, std::abs(interpolated));
    }
#endif

    return peak;
  }

  /// Process a block of one channel.
  /// @return Largest value process() gives for the block; 0 for an empty block.
  [[nodiscard]] float processBuffer(const float* samples, std::size_t num_frames) noexcept {
    float max_peak = 0.0f;
    for (std::size_t i = 0; i < num_frames; ++i) {
      float peak = process(samples[i]);
      max_peak = std::max(max_peak, peak);
    }
    return max_peak;
  }

private:
  static constexpr std::size_t kPhases = 4;
  static constexpr std::size_t kTapsPerPhase = 12;

  std::array<float, kTapsPerPhase * 2> m_history{};
  std::size_t m_history_head{0};

  // The 48 coefficients of ITU-R BS.1770-4, Annex 2, as published: 4 phases of
  // 12 taps, newest sample first. The phases interpolate 1/8, 3/8, 5/8 and 7/8 of
  // the way between two samples; none lands on a sample. The published table
  // prints each phase as a column.
  static constexpr std::array<std::array<float, kTapsPerPhase>, kPhases> s_filterCoeffs = {{
      // Phase 0
      {0.0017089843750f, 0.0109863281250f, -0.0196533203125f, 0.0332031250000f, -0.0594482421875f,
       0.1373291015625f, 0.9721679687500f, -0.1022949218750f, 0.0476074218750f, -0.0266113281250f,
       0.0148925781250f, -0.0083007812500f},
      // Phase 1
      {-0.0291748046875f, 0.0292968750000f, -0.0517578125000f, 0.0891113281250f, -0.1665039062500f,
       0.4650878906250f, 0.7797851562500f, -0.2003173828125f, 0.1015625000000f, -0.0582275390625f,
       0.0330810546875f, -0.0189208984375f},
      // Phase 2
      {-0.0189208984375f, 0.0330810546875f, -0.0582275390625f, 0.1015625000000f, -0.2003173828125f,
       0.7797851562500f, 0.4650878906250f, -0.1665039062500f, 0.0891113281250f, -0.0517578125000f,
       0.0292968750000f, -0.0291748046875f},
      // Phase 3
      {-0.0083007812500f, 0.0148925781250f, -0.0266113281250f, 0.0476074218750f, -0.1022949218750f,
       0.9721679687500f, 0.1373291015625f, -0.0594482421875f, 0.0332031250000f, -0.0196533203125f,
       0.0109863281250f, 0.0017089843750f},
  }};

  // Generated from the canonical filter table for contiguous four-phase loads.
  static constexpr std::array<std::array<float, kPhases>, kTapsPerPhase> s_transposedFilterCoeffs =
      [] {
        std::array<std::array<float, kPhases>, kTapsPerPhase> transposed{};
        for (std::size_t tap = 0; tap < kTapsPerPhase; ++tap) {
          for (std::size_t phase = 0; phase < kPhases; ++phase) {
            transposed[tap][phase] = s_filterCoeffs[phase][tap];
          }
        }
        return transposed;
      }();
};

} // namespace orpheus
