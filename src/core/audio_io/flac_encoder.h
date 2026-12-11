// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace orpheus {

/// Incremental MD5 (RFC 1321) used for the STREAMINFO signature of the
/// unencoded audio. `digest()` does not disturb the running state.
class FlacMd5 {
public:
  FlacMd5() noexcept;
  void update(const uint8_t* data, size_t size) noexcept;
  std::array<uint8_t, 16> digest() const noexcept;

private:
  void transform(const uint8_t* block) noexcept;

  std::array<uint32_t, 4> m_state;
  std::array<uint8_t, 64> m_buffer;
  uint64_t m_length;
};

/// Deterministic first-party FLAC encoder for 16- and 24-bit audio, 1 to 8
/// channels. Fixed 4096-frame blocks (the last block may be shorter), one
/// subframe per channel chosen among CONSTANT, VERBATIM and FIXED orders 0-4 by
/// exact encoded size, partitioned Rice coding with a partition-order search.
///
/// Not thread-safe. Every buffer is sized in `configure()`; nothing allocates
/// afterwards. The caller owns the file: it writes `streamHeader()` first, every
/// block `encodeBlock()` returns in order, and rewrites `streamHeader()` at
/// offset 0 once the stream is complete.
class FlacEncoder {
public:
  static constexpr uint32_t kBlockSize = 4096;
  /// "fLaC" marker + metadata block header + STREAMINFO body.
  static constexpr size_t kStreamHeaderSize = 42;
  static constexpr uint32_t kMaxPartitionOrder = 8;
  static constexpr uint32_t kMaxFixedOrder = 4;
  /// Total samples are a 36-bit field of STREAMINFO.
  static constexpr uint64_t kMaxTotalSamples = (uint64_t{1} << 36) - 1;

  /// Sizes all buffers and resets the stream. Returns false for a tuple the
  /// encoder cannot represent (rate 0 or above 655350 Hz, channels outside 1..8,
  /// bits per sample other than 16 or 24).
  bool configure(uint32_t sample_rate, uint16_t channels, uint8_t bits_per_sample);

  /// Convert and append up to `frames` interleaved float frames to the pending
  /// block; returns how many were taken (fewer than `frames` once the block is
  /// full). Conversion saturates; NaN becomes 0.
  size_t append(const float* interleaved, size_t frames) noexcept;

  bool blockFull() const noexcept {
    return m_pending == kBlockSize;
  }
  bool hasPending() const noexcept {
    return m_pending > 0;
  }

  /// Encode the pending frames as one FLAC frame. The returned bytes stay valid
  /// until the next call. Requires `hasPending()`.
  std::span<const uint8_t> encodeBlock();

  /// STREAMINFO for the frames encoded so far. Complete once every pending frame
  /// has been through `encodeBlock()`.
  std::array<uint8_t, kStreamHeaderSize> streamHeader() const noexcept;

  uint64_t totalSamples() const noexcept {
    return m_total_samples;
  }

private:
  struct Plan {
    uint64_t bits = 0;  // exact subframe size
    uint8_t method = 0; // 0 = RICE (4-bit parameters), 1 = RICE2 (5-bit parameters)
    uint8_t porder = 0;
    std::array<uint8_t, size_t{1} << kMaxPartitionOrder> param{}; // k or escape marker
    std::array<uint8_t, size_t{1} << kMaxPartitionOrder> width{}; // raw width when escaped
  };
  enum class Kind : uint8_t { Constant, Verbatim, Fixed };
  struct Choice {
    Kind kind = Kind::Verbatim;
    uint32_t order = 0;
  };
  class BitWriter;

  Choice chooseSubframe(const int32_t* x, uint32_t n, bool force_verbatim);
  void planFixed(const int32_t* residual, uint32_t n, uint32_t order, Plan& plan);
  void writeSubframe(BitWriter& bw, const int32_t* x, uint32_t n, const Choice& choice) const;
  bool writeFrame(uint32_t n, bool force_verbatim);

  uint32_t m_sample_rate = 0;
  uint32_t m_channels = 0;
  uint32_t m_bps = 0;
  uint32_t m_pending = 0;
  uint64_t m_total_samples = 0;
  uint64_t m_frame_count = 0;
  uint32_t m_min_frame_size = 0;
  uint32_t m_max_frame_size = 0;
  FlacMd5 m_md5;

  std::vector<int32_t> m_samples;  // [channel][kBlockSize]
  std::vector<int32_t> m_residual; // orders 1..4, [order - 1][kBlockSize]
  std::vector<uint32_t> m_folded;  // zigzag residual of the order being planned
  std::vector<uint8_t> m_frame;    // encoded frame
  std::vector<uint8_t> m_pcm;      // interleaved little-endian PCM for the MD5
  std::array<Plan, kMaxFixedOrder + 1> m_plans;
  size_t m_frame_size = 0;
};

} // namespace orpheus
