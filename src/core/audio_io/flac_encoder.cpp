// SPDX-License-Identifier: MIT
#include "flac_encoder.h"

#include "audio_file_write_limits.h"
#include "pcm_sample_convert.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace orpheus {

namespace {

// ---------------------------------------------------------------------------
// CRCs (FLAC frame header CRC-8 and frame CRC-16, both MSB first, init 0)
// ---------------------------------------------------------------------------

constexpr std::array<uint8_t, 256> makeCrc8Table() {
  std::array<uint8_t, 256> table{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x80u) != 0 ? ((crc << 1) ^ 0x07u) & 0xFFu : (crc << 1) & 0xFFu;
    table[i] = static_cast<uint8_t>(crc);
  }
  return table;
}

constexpr std::array<uint16_t, 256> makeCrc16Table() {
  std::array<uint16_t, 256> table{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = i << 8;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x8000u) != 0 ? ((crc << 1) ^ 0x8005u) & 0xFFFFu : (crc << 1) & 0xFFFFu;
    table[i] = static_cast<uint16_t>(crc);
  }
  return table;
}

constexpr auto kCrc8Table = makeCrc8Table();
constexpr auto kCrc16Table = makeCrc16Table();

uint8_t crc8(const uint8_t* data, size_t size) noexcept {
  uint8_t crc = 0;
  for (size_t i = 0; i < size; ++i)
    crc = kCrc8Table[crc ^ data[i]];
  return crc;
}

uint16_t crc16(const uint8_t* data, size_t size) noexcept {
  uint16_t crc = 0;
  for (size_t i = 0; i < size; ++i)
    crc = static_cast<uint16_t>((crc << 8) ^ kCrc16Table[(crc >> 8) ^ data[i]]);
  return crc;
}

// ---------------------------------------------------------------------------
// Residual coding helpers
// ---------------------------------------------------------------------------

constexpr uint8_t kEscapeParam = 0xFF;
constexpr uint32_t kRiceMaxParam = 14;
constexpr uint32_t kRice2MaxParam = 30;
constexpr uint32_t kRiceParamBits = 4;
constexpr uint32_t kRice2ParamBits = 5;
constexpr uint32_t kRiceEscapeCode = 15;
constexpr uint32_t kRice2EscapeCode = 31;
constexpr uint32_t kEscapeWidthBits = 5;

inline uint32_t fold(int32_t value) noexcept {
  return (static_cast<uint32_t>(value) << 1) ^ static_cast<uint32_t>(value >> 31);
}

inline uint32_t lowMask(uint32_t bits) noexcept {
  return bits >= 32 ? 0xFFFFFFFFu : (uint32_t{1} << bits) - 1u;
}

/// Estimated Rice-coded size of a partition at parameter k: exact for k == 0,
/// and for larger k the expected quotient sum (sum / 2^k less half a bit per
/// sample for the truncation). Used only to rank candidates; the size of the
/// chosen plan is measured exactly.
uint64_t estimateRiceBits(uint64_t sum, uint64_t count, uint32_t k) noexcept {
  const uint64_t base = count * (k + 1u);
  if (k == 0)
    return base + sum;
  const uint64_t quotient = sum >> k;
  const uint64_t half = count >> 1;
  return base + (quotient > half ? quotient - half : 0);
}

struct PartitionChoice {
  uint32_t k = 0;
  uint64_t rice_bits = 0; // estimated, without the parameter field
  uint32_t width = 0;     // raw width of an escaped partition
  uint64_t escape_bits = 0;
};

PartitionChoice choosePartition(uint64_t sum, uint32_t max_folded, uint64_t count,
                                uint32_t max_param) noexcept {
  PartitionChoice choice;
  const uint32_t mean_bits = static_cast<uint32_t>(std::bit_width(sum / count));
  const uint32_t high = std::min(mean_bits, max_param);
  const uint32_t low = std::min(mean_bits >= 2 ? mean_bits - 2 : 0u, high);
  choice.k = low;
  choice.rice_bits = estimateRiceBits(sum, count, low);
  for (uint32_t k = low + 1; k <= high; ++k) {
    const uint64_t bits = estimateRiceBits(sum, count, k);
    if (bits < choice.rice_bits) {
      choice.k = k;
      choice.rice_bits = bits;
    }
  }
  choice.width = static_cast<uint32_t>(std::bit_width(max_folded));
  choice.escape_bits = kEscapeWidthBits + count * choice.width;
  return choice;
}

} // namespace

// ---------------------------------------------------------------------------
// MD5
// ---------------------------------------------------------------------------

namespace {

constexpr std::array<uint32_t, 64> kMd5K = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u,
    0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u,
    0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du,
    0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u, 0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u,
    0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
    0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u, 0xf4292244u,
    0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu,
    0xeb86d391u};

constexpr std::array<uint8_t, 16> kMd5Shift = {7, 12, 17, 22, 5, 9,  14, 20,
                                               4, 11, 16, 23, 6, 10, 15, 21};

inline uint32_t rotl(uint32_t value, uint32_t bits) noexcept {
  return (value << bits) | (value >> (32u - bits));
}

} // namespace

FlacMd5::FlacMd5() noexcept
    : m_state{0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u}, m_buffer{}, m_length(0) {}

void FlacMd5::transform(const uint8_t* block) noexcept {
  std::array<uint32_t, 16> words{};
  for (size_t i = 0; i < 16; ++i) {
    words[i] = static_cast<uint32_t>(block[i * 4]) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
  }
  uint32_t a = m_state[0];
  uint32_t b = m_state[1];
  uint32_t c = m_state[2];
  uint32_t d = m_state[3];
  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t f;
    uint32_t g;
    if (i < 16) {
      f = (b & c) | (~b & d);
      g = i;
    } else if (i < 32) {
      f = (d & b) | (~d & c);
      g = (5 * i + 1) % 16;
    } else if (i < 48) {
      f = b ^ c ^ d;
      g = (3 * i + 5) % 16;
    } else {
      f = c ^ (b | ~d);
      g = (7 * i) % 16;
    }
    const uint32_t temp = d;
    d = c;
    c = b;
    b = b + rotl(a + f + kMd5K[i] + words[g], kMd5Shift[(i / 16) * 4 + (i % 4)]);
    a = temp;
  }
  m_state[0] += a;
  m_state[1] += b;
  m_state[2] += c;
  m_state[3] += d;
}

void FlacMd5::update(const uint8_t* data, size_t size) noexcept {
  size_t buffered = static_cast<size_t>(m_length % 64);
  m_length += size;
  if (buffered > 0) {
    const size_t take = std::min(size, size_t{64} - buffered);
    std::memcpy(m_buffer.data() + buffered, data, take);
    data += take;
    size -= take;
    buffered += take;
    if (buffered < 64)
      return;
    transform(m_buffer.data());
  }
  while (size >= 64) {
    transform(data);
    data += 64;
    size -= 64;
  }
  if (size > 0)
    std::memcpy(m_buffer.data(), data, size);
}

std::array<uint8_t, 16> FlacMd5::digest() const noexcept {
  FlacMd5 copy = *this;
  const uint64_t bit_length = m_length * 8u;
  const size_t buffered = static_cast<size_t>(m_length % 64);
  std::array<uint8_t, 72> padding{};
  padding[0] = 0x80;
  const size_t pad_size = (buffered < 56 ? 56 - buffered : 120 - buffered);
  for (size_t i = 0; i < 8; ++i)
    padding[pad_size + i] = static_cast<uint8_t>(bit_length >> (8 * i));
  copy.update(padding.data(), pad_size + 8);
  std::array<uint8_t, 16> out{};
  for (size_t i = 0; i < 4; ++i)
    for (size_t j = 0; j < 4; ++j)
      out[i * 4 + j] = static_cast<uint8_t>(copy.m_state[i] >> (8 * j));
  return out;
}

// ---------------------------------------------------------------------------
// Bit writer
// ---------------------------------------------------------------------------

/// MSB-first bit packer over a fixed buffer. Writes past the end set `overflow`
/// instead of storing, so a sizing mistake cannot corrupt memory.
class FlacEncoder::BitWriter {
public:
  BitWriter(uint8_t* data, size_t capacity) noexcept : m_data(data), m_capacity(capacity) {}

  /// Append the low `bits` bits of `value`; `bits` <= 32.
  void put(uint32_t value, uint32_t bits) noexcept {
    m_accumulator = (m_accumulator << bits) | (value & lowMask(bits));
    m_bits += bits;
    while (m_bits >= 8) {
      m_bits -= 8;
      store(static_cast<uint8_t>(m_accumulator >> m_bits));
    }
    m_accumulator &= (uint64_t{1} << m_bits) - 1u;
  }

  /// `zeros` zero bits then a one bit.
  void putUnary(uint32_t zeros) noexcept {
    while (zeros >= 32) {
      put(0, 32);
      zeros -= 32;
    }
    put(1, zeros + 1);
  }

  void alignToByte() noexcept {
    if (m_bits > 0)
      put(0, 8 - m_bits);
  }

  size_t size() const noexcept {
    return m_size;
  }
  bool overflow() const noexcept {
    return m_size > m_capacity;
  }
  uint8_t* data() noexcept {
    return m_data;
  }

private:
  void store(uint8_t byte) noexcept {
    if (m_size < m_capacity)
      m_data[m_size] = byte;
    ++m_size;
  }

  uint8_t* m_data;
  size_t m_capacity;
  size_t m_size = 0;
  uint64_t m_accumulator = 0;
  uint32_t m_bits = 0;
};

namespace {

/// Frame/sample number in the extended UTF-8 form of the frame header.
void putUtf8(uint64_t value, uint8_t* out, size_t& size) noexcept {
  if (value < 0x80) {
    out[size++] = static_cast<uint8_t>(value);
    return;
  }
  uint32_t extra = 1;
  uint64_t limit = 0x800;
  while (value >= limit && extra < 6) {
    ++extra;
    limit <<= 5;
  }
  const uint32_t lead_ones = extra + 1;
  const uint8_t lead_marker = static_cast<uint8_t>((0xFF00u >> lead_ones) & 0xFFu);
  out[size++] = static_cast<uint8_t>(lead_marker | (value >> (6 * extra)));
  for (uint32_t i = extra; i > 0; --i)
    out[size++] = static_cast<uint8_t>(0x80u | ((value >> (6 * (i - 1))) & 0x3Fu));
}

uint32_t blockSizeCode(uint32_t block_size) noexcept {
  switch (block_size) {
  case 192:
    return 1;
  case 576:
    return 2;
  case 1152:
    return 3;
  case 2304:
    return 4;
  case 256:
    return 8;
  case 512:
    return 9;
  case 1024:
    return 10;
  case 2048:
    return 11;
  case 4096:
    return 12;
  default:
    return block_size <= 256 ? 6 : 7;
  }
}

uint32_t sampleRateCode(uint32_t rate) noexcept {
  switch (rate) {
  case 88200:
    return 1;
  case 176400:
    return 2;
  case 192000:
    return 3;
  case 8000:
    return 4;
  case 16000:
    return 5;
  case 22050:
    return 6;
  case 24000:
    return 7;
  case 32000:
    return 8;
  case 44100:
    return 9;
  case 48000:
    return 10;
  case 96000:
    return 11;
  default:
    break;
  }
  if (rate % 1000 == 0 && rate / 1000 <= 255)
    return 12;
  if (rate <= 65535)
    return 13;
  if (rate % 10 == 0 && rate / 10 <= 65535)
    return 14;
  return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------

bool FlacEncoder::configure(uint32_t sample_rate, uint16_t channels, uint8_t bits_per_sample) {
  if (sample_rate == 0 || sample_rate > kMaxFlacWriteSampleRate || channels == 0 ||
      channels > kMaxFlacWriteChannels || (bits_per_sample != 16 && bits_per_sample != 24)) {
    return false;
  }
  m_sample_rate = sample_rate;
  m_channels = channels;
  m_bps = bits_per_sample;
  m_pending = 0;
  m_total_samples = 0;
  m_frame_count = 0;
  m_min_frame_size = 0;
  m_max_frame_size = 0;
  m_frame_size = 0;
  m_md5 = FlacMd5();

  m_samples.assign(size_t{m_channels} * kBlockSize, 0);
  m_residual.assign(size_t{kMaxFixedOrder} * kBlockSize, 0);
  m_folded.assign(kBlockSize, 0);
  // Worst case is every subframe verbatim, which the plan search never exceeds.
  const size_t worst_bits = size_t{m_channels} * (8u + size_t{kBlockSize} * m_bps);
  m_frame.assign(16 + (worst_bits + 7) / 8 + 2 + 16, 0);
  m_pcm.assign(size_t{m_channels} * kBlockSize * (m_bps / 8), 0);
  return true;
}

size_t FlacEncoder::append(const float* interleaved, size_t frames) noexcept {
  const size_t take = std::min(frames, size_t{kBlockSize - m_pending});
  const unsigned bits = static_cast<unsigned>(m_bps);
  for (size_t f = 0; f < take; ++f) {
    for (size_t c = 0; c < m_channels; ++c) {
      m_samples[c * kBlockSize + m_pending + f] =
          pcmToFlacSample(interleaved[f * m_channels + c], bits);
    }
  }
  m_pending += static_cast<uint32_t>(take);
  return take;
}

FlacEncoder::Choice FlacEncoder::chooseSubframe(const int32_t* x, uint32_t n, bool force_verbatim) {
  Choice best;
  if (force_verbatim)
    return best;
  bool constant = true;
  for (uint32_t i = 1; i < n; ++i) {
    if (x[i] != x[0]) {
      constant = false;
      break;
    }
  }
  if (constant) {
    best.kind = Kind::Constant;
    return best;
  }

  uint64_t best_bits = 8u + uint64_t{n} * m_bps;
  const uint32_t max_order = std::min(kMaxFixedOrder, n - 1);
  const int32_t* previous = x;
  for (uint32_t order = 0; order <= max_order; ++order) {
    const int32_t* residual = previous;
    if (order > 0) {
      int32_t* out = m_residual.data() + size_t{order - 1} * kBlockSize;
      for (uint32_t i = order; i < n; ++i)
        out[i] = previous[i] - previous[i - 1];
      residual = out;
    }
    planFixed(residual, n, order, m_plans[order]);
    if (m_plans[order].bits < best_bits) {
      best_bits = m_plans[order].bits;
      best.kind = Kind::Fixed;
      best.order = order;
    }
    previous = residual;
  }
  return best;
}

void FlacEncoder::planFixed(const int32_t* residual, uint32_t n, uint32_t order, Plan& plan) {
  const uint32_t count = n - order;
  uint32_t* folded = m_folded.data();
  for (uint32_t i = 0; i < count; ++i)
    folded[i] = fold(residual[order + i]);

  // Largest partition order the block length and predictor order allow.
  uint32_t max_porder = 0;
  while (max_porder < kMaxPartitionOrder && (n & ((2u << max_porder) - 1u)) == 0 &&
         (n >> (max_porder + 1)) > order) {
    ++max_porder;
  }

  std::array<uint64_t, size_t{1} << kMaxPartitionOrder> sums{};
  std::array<uint32_t, size_t{1} << kMaxPartitionOrder> maxima{};
  auto partitionLength = [&](uint32_t porder, uint32_t index) -> uint32_t {
    return (n >> porder) - (index == 0 ? order : 0u);
  };

  {
    uint32_t cursor = 0;
    for (uint32_t i = 0; i < (1u << max_porder); ++i) {
      const uint32_t length = partitionLength(max_porder, i);
      uint64_t sum = 0;
      uint32_t peak = 0;
      for (uint32_t j = 0; j < length; ++j) {
        const uint32_t value = folded[cursor + j];
        sum += value;
        peak = std::max(peak, value);
      }
      sums[i] = sum;
      maxima[i] = peak;
      cursor += length;
    }
  }

  // Rank every (partition order, method) pair by estimated size, coarsening the
  // finest level in place as the order falls.
  uint64_t best_estimate = ~uint64_t{0};
  uint32_t best_porder = 0;
  uint32_t best_method = 0;
  for (uint32_t porder = max_porder;; --porder) {
    for (uint32_t method = 0; method < 2; ++method) {
      const uint32_t max_param = method == 0 ? kRiceMaxParam : kRice2MaxParam;
      const uint32_t param_bits = method == 0 ? kRiceParamBits : kRice2ParamBits;
      uint64_t total = 2u + 4u;
      for (uint32_t i = 0; i < (1u << porder); ++i) {
        const PartitionChoice choice =
            choosePartition(sums[i], maxima[i], partitionLength(porder, i), max_param);
        total += param_bits + std::min(choice.rice_bits, choice.escape_bits);
      }
      if (total < best_estimate) {
        best_estimate = total;
        best_porder = porder;
        best_method = method;
      }
    }
    if (porder == 0)
      break;
    for (uint32_t i = 0; i < (1u << (porder - 1)); ++i) {
      sums[i] = sums[2 * i] + sums[2 * i + 1];
      maxima[i] = std::max(maxima[2 * i], maxima[2 * i + 1]);
    }
  }

  // Fix the chosen layout and measure it exactly.
  plan.method = static_cast<uint8_t>(best_method);
  plan.porder = static_cast<uint8_t>(best_porder);
  const uint32_t max_param = best_method == 0 ? kRiceMaxParam : kRice2MaxParam;
  const uint32_t param_bits = best_method == 0 ? kRiceParamBits : kRice2ParamBits;
  uint64_t bits = 8u + uint64_t{order} * m_bps + 2u + 4u;
  uint32_t cursor = 0;
  for (uint32_t i = 0; i < (1u << best_porder); ++i) {
    const uint32_t length = partitionLength(best_porder, i);
    uint64_t sum = 0;
    uint32_t peak = 0;
    for (uint32_t j = 0; j < length; ++j) {
      const uint32_t value = folded[cursor + j];
      sum += value;
      peak = std::max(peak, value);
    }
    const PartitionChoice choice = choosePartition(sum, peak, length, max_param);
    uint64_t rice_bits = uint64_t{length} * (choice.k + 1u);
    for (uint32_t j = 0; j < length; ++j)
      rice_bits += folded[cursor + j] >> choice.k;
    if (choice.escape_bits < rice_bits) {
      plan.param[i] = kEscapeParam;
      plan.width[i] = static_cast<uint8_t>(choice.width);
      bits += param_bits + choice.escape_bits;
    } else {
      plan.param[i] = static_cast<uint8_t>(choice.k);
      plan.width[i] = 0;
      bits += param_bits + rice_bits;
    }
    cursor += length;
  }
  plan.bits = bits;
}

void FlacEncoder::writeSubframe(BitWriter& bw, const int32_t* x, uint32_t n,
                                const Choice& choice) const {
  const uint32_t sample_mask = lowMask(m_bps);
  switch (choice.kind) {
  case Kind::Constant:
    bw.put(0, 8);
    bw.put(static_cast<uint32_t>(x[0]) & sample_mask, m_bps);
    return;
  case Kind::Verbatim:
    bw.put(0x02, 8);
    for (uint32_t i = 0; i < n; ++i)
      bw.put(static_cast<uint32_t>(x[i]) & sample_mask, m_bps);
    return;
  case Kind::Fixed:
    break;
  }

  const uint32_t order = choice.order;
  const Plan& plan = m_plans[order];
  const int32_t* residual = order == 0 ? x : m_residual.data() + size_t{order - 1} * kBlockSize;
  bw.put((0x08u | order) << 1, 8);
  for (uint32_t i = 0; i < order; ++i)
    bw.put(static_cast<uint32_t>(x[i]) & sample_mask, m_bps);
  const bool rice2 = plan.method == 1;
  bw.put(plan.method, 2);
  bw.put(plan.porder, 4);
  const uint32_t param_bits = rice2 ? kRice2ParamBits : kRiceParamBits;
  const uint32_t escape_code = rice2 ? kRice2EscapeCode : kRiceEscapeCode;
  uint32_t cursor = order;
  for (uint32_t i = 0; i < (1u << plan.porder); ++i) {
    const uint32_t end = (n >> plan.porder) * (i + 1);
    if (plan.param[i] == kEscapeParam) {
      const uint32_t width = plan.width[i];
      bw.put(escape_code, param_bits);
      bw.put(width, kEscapeWidthBits);
      if (width > 0) {
        for (; cursor < end; ++cursor)
          bw.put(static_cast<uint32_t>(residual[cursor]), width);
      }
      cursor = end;
      continue;
    }
    const uint32_t k = plan.param[i];
    bw.put(k, param_bits);
    for (; cursor < end; ++cursor) {
      const uint32_t value = fold(residual[cursor]);
      bw.putUnary(value >> k);
      bw.put(value, k);
    }
  }
}

bool FlacEncoder::writeFrame(uint32_t n, bool force_verbatim) {
  BitWriter bw(m_frame.data(), m_frame.size());

  // Frame header.
  uint8_t header[24];
  size_t size = 0;
  header[size++] = 0xFF;
  header[size++] = 0xF8; // sync, fixed block size strategy
  const uint32_t block_code = blockSizeCode(n);
  const uint32_t rate_code = sampleRateCode(m_sample_rate);
  header[size++] = static_cast<uint8_t>((block_code << 4) | rate_code);
  const uint32_t bps_code = m_bps == 16 ? 4u : 6u;
  header[size++] = static_cast<uint8_t>(((m_channels - 1u) << 4) | (bps_code << 1));
  putUtf8(m_frame_count, header, size);
  if (block_code == 6) {
    header[size++] = static_cast<uint8_t>(n - 1u);
  } else if (block_code == 7) {
    header[size++] = static_cast<uint8_t>((n - 1u) >> 8);
    header[size++] = static_cast<uint8_t>((n - 1u) & 0xFFu);
  }
  if (rate_code == 12) {
    header[size++] = static_cast<uint8_t>(m_sample_rate / 1000);
  } else if (rate_code == 13) {
    header[size++] = static_cast<uint8_t>(m_sample_rate >> 8);
    header[size++] = static_cast<uint8_t>(m_sample_rate & 0xFFu);
  } else if (rate_code == 14) {
    header[size++] = static_cast<uint8_t>((m_sample_rate / 10) >> 8);
    header[size++] = static_cast<uint8_t>((m_sample_rate / 10) & 0xFFu);
  }
  header[size] = crc8(header, size);
  ++size;
  for (size_t i = 0; i < size; ++i)
    bw.put(header[i], 8);

  for (uint32_t c = 0; c < m_channels; ++c) {
    const int32_t* x = m_samples.data() + size_t{c} * kBlockSize;
    const Choice choice = chooseSubframe(x, n, force_verbatim);
    writeSubframe(bw, x, n, choice);
  }
  bw.alignToByte();
  if (bw.overflow() || bw.size() + 2 > m_frame.size())
    return false;
  const uint16_t checksum = crc16(bw.data(), bw.size());
  bw.put(checksum >> 8, 8);
  bw.put(checksum & 0xFFu, 8);
  m_frame_size = bw.size();
  return true;
}

std::span<const uint8_t> FlacEncoder::encodeBlock() {
  const uint32_t n = m_pending;

  // The signature covers the unencoded samples, interleaved, little-endian, in
  // whole bytes.
  const size_t bytes_per_sample = m_bps / 8;
  uint8_t* out = m_pcm.data();
  for (uint32_t f = 0; f < n; ++f) {
    for (uint32_t c = 0; c < m_channels; ++c) {
      const uint32_t value = static_cast<uint32_t>(m_samples[size_t{c} * kBlockSize + f]);
      for (size_t b = 0; b < bytes_per_sample; ++b)
        *out++ = static_cast<uint8_t>(value >> (8 * b));
    }
  }
  m_md5.update(m_pcm.data(), static_cast<size_t>(out - m_pcm.data()));

  if (!writeFrame(n, false))
    writeFrame(n, true);

  const uint32_t frame_size = static_cast<uint32_t>(m_frame_size);
  m_min_frame_size = m_frame_count == 0 ? frame_size : std::min(m_min_frame_size, frame_size);
  m_max_frame_size = std::max(m_max_frame_size, frame_size);
  ++m_frame_count;
  m_total_samples += n;
  m_pending = 0;
  return std::span<const uint8_t>(m_frame.data(), m_frame_size);
}

std::array<uint8_t, FlacEncoder::kStreamHeaderSize> FlacEncoder::streamHeader() const noexcept {
  // Every block but the last has the nominal size and the last may be shorter, so
  // the minimum (which excludes the last block) and the maximum are both the
  // nominal size. A stream of one short block reports the nominal size too, as the
  // reference encoder does: the field must stay at least 16 for decoders.
  std::array<uint8_t, kStreamHeaderSize> out{};
  size_t pos = 0;
  auto put = [&](uint64_t value, size_t bytes) {
    for (size_t i = bytes; i > 0; --i)
      out[pos++] = static_cast<uint8_t>(value >> (8 * (i - 1)));
  };
  out[pos++] = 'f';
  out[pos++] = 'L';
  out[pos++] = 'a';
  out[pos++] = 'C';
  out[pos++] = 0x80; // last metadata block, type STREAMINFO
  put(34, 3);
  put(kBlockSize, 2);
  put(kBlockSize, 2);
  put(m_min_frame_size, 3);
  put(m_max_frame_size, 3);
  // 20-bit rate, 3-bit channels - 1, 5-bit bits per sample - 1, 36-bit total samples.
  const uint64_t packed = (uint64_t{m_sample_rate} << 44) | (uint64_t{m_channels - 1u} << 41) |
                          (uint64_t{m_bps - 1u} << 36) | m_total_samples;
  put(packed, 8);
  const auto md5 = m_md5.digest();
  for (const uint8_t byte : md5)
    out[pos++] = byte;
  return out;
}

} // namespace orpheus
