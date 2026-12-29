// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/errors.h>
#include <orpheus/export.h>

#include <cstdint>
#include <memory>

namespace orpheus::audio_utils {

/// Failure and transfer status for the bounded directional realtime converter.
enum class DirectionalSrcStatus : uint8_t {
  Ok = 0,
  NotPrepared = 1,
  InvalidArgument = 2,
  InputOverflow = 3,
  InputUnderflow = 4,
};

/// Fixed-resource configuration for one directional sample-rate boundary.
struct DirectionalSrcConfig {
  uint32_t input_rate = 0;
  uint32_t output_rate = 0;
  uint16_t channels = 0;
  uint32_t max_input_frames = 0;
  uint32_t max_output_frames = 0;
  uint32_t fifo_capacity_frames = 0;
  uint32_t prime_input_frames = 0;
  bool allow_input_rate_correction = false;
};

/// Result of one producer or consumer transfer.
struct DirectionalSrcTransfer {
  DirectionalSrcStatus status = DirectionalSrcStatus::NotPrepared;
  uint32_t input_frames_consumed = 0;
  uint32_t output_frames_produced = 0;
};

/// Bounded, planar, directional sample-rate conversion for continuous devices.
///
/// prepare() owns all allocation and coefficient generation. After preparation,
/// one producer may call pushInput() while one consumer calls
/// requiredInputFrames() and renderOutput(); those callback-facing operations
/// perform no allocation, locking, waiting, or I/O.
///
/// Every channel of one frame is converted at the same position with the same
/// coefficients, so channels stay sample-aligned, and a channel's output does
/// not depend on how many others are converted with it. Callback cost grows
/// with `channels` times the output rate.
class ORPHEUS_API DirectionalSampleRateConverter final {
public:
  /// Widest stream prepare() accepts: the SDK's routing limit (kRoutingMaxOutputs).
  static constexpr uint16_t kMaxChannels = 64;

  DirectionalSampleRateConverter() noexcept;
  ~DirectionalSampleRateConverter();
  DirectionalSampleRateConverter(const DirectionalSampleRateConverter&) = delete;
  DirectionalSampleRateConverter& operator=(const DirectionalSampleRateConverter&) = delete;
  DirectionalSampleRateConverter(DirectionalSampleRateConverter&&) noexcept;
  DirectionalSampleRateConverter& operator=(DirectionalSampleRateConverter&&) noexcept;

  /// True when prepare() accepts this pair of rates: each is 16, 24, 44.1, 48, 88.2, 96, 176.4
  /// or 192 kHz, and at least one is 44.1 or 48 kHz.
  static bool supportsRates(uint32_t input_rate, uint32_t output_rate) noexcept;

  SessionGraphError prepare(const DirectionalSrcConfig&) noexcept;
  DirectionalSrcStatus requiredInputFrames(uint32_t output_frames,
                                           uint32_t& input_frames) const noexcept;
  DirectionalSrcTransfer pushInput(const float* const* input, uint16_t channels,
                                   uint32_t frames) noexcept;
  DirectionalSrcTransfer renderOutput(float* const* output, uint16_t channels,
                                      uint32_t frames) noexcept;
  bool setInputRateCorrectionPpm(int32_t ppm) noexcept;
  bool isPrimed() const noexcept;
  uint32_t bufferedInputFrames() const noexcept;
  uint32_t latencyOutputFrames() const noexcept;
  void reset() noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace orpheus::audio_utils
