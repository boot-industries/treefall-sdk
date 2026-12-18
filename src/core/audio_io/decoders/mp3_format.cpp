// SPDX-License-Identifier: MIT
#include "mp3_format.h"

#include <algorithm>
#include <cstring>

namespace orpheus::audio_io::mp3 {

namespace {

// Bit rate in kbps by [MPEG-1][layer - 1][index].
constexpr uint16_t kBitrateKbps[2][3][15] = {
    {{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
     {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
     {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}},
    {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
     {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
     {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}}};

constexpr uint32_t kMpeg1SampleRates[3] = {44100, 48000, 32000};

// A free-format frame is at most this long (the vendored core's limit).
constexpr uint32_t kMaxFreeFormatFrameBytes = 2304;
constexpr uint32_t kMinFreeFormatFrameBytes = 24;

// Bytes the header scan reads at a time.
constexpr size_t kScanBlockBytes = 64 * 1024;

uint32_t readBe32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint32_t readLe32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[1]) << 8) | static_cast<uint32_t>(p[0]);
}

bool isTrailerStart(const uint8_t* p, size_t available) noexcept {
  return (available >= 3 && std::memcmp(p, "TAG", 3) == 0) ||
         (available >= 8 && std::memcmp(p, "APETAGEX", 8) == 0);
}

// Frame size (without padding) of a free-format stream whose first header is at
// `p`: the spacing at which the next consistent free-format header, itself
// followed by another or by the end of the data, appears. 0 when there is none.
uint32_t freeFormatBaseBytes(const uint8_t* data, size_t size, size_t p,
                             const FrameHeader& first) noexcept {
  if (first.layer == 1) {
    return 0;
  }
  const size_t last = std::min<size_t>(kMaxFreeFormatFrameBytes, size - p);
  for (size_t k = kMinFreeFormatFrameBytes; k + 4 <= last; ++k) {
    FrameHeader candidate;
    if (!parseFrameHeader(data + p + k, candidate) || !candidate.free_format ||
        !candidate.sameStreamAs(first) || k < first.padding_bytes) {
      continue;
    }
    const size_t base = k - first.padding_bytes;
    const size_t following = p + k + base + candidate.padding_bytes;
    if (following + 4 > size) {
      return static_cast<uint32_t>(base);
    }
    FrameHeader third;
    if (parseFrameHeader(data + following, third) && third.free_format &&
        third.sameStreamAs(first)) {
      return static_cast<uint32_t>(base);
    }
  }
  return 0;
}

// True when the header at `p` starts a run of consistent frames.
bool startsFrameRun(const uint8_t* data, size_t size, size_t p, const FrameHeader& first) noexcept {
  uint32_t free_base = 0;
  if (first.free_format) {
    free_base = freeFormatBaseBytes(data, size, p, first);
    if (free_base == 0) {
      return false;
    }
  }
  FrameHeader current = first;
  size_t pos = p;
  for (int run = 1;; ++run) {
    if (run >= kRequiredFrameRun) {
      return true;
    }
    const size_t bytes =
        first.free_format ? free_base + current.padding_bytes : current.frame_bytes;
    const size_t next = pos + bytes;
    if (next > size) {
      return run >= 2; // The data ends inside this frame.
    }
    if (next + 4 > size) {
      return true; // The data ends at the frame boundary.
    }
    FrameHeader following;
    if (parseFrameHeader(data + next, following) && following.sameStreamAs(first) &&
        following.free_format == first.free_format) {
      current = following;
      pos = next;
      continue;
    }
    return isTrailerStart(data + next, size - next);
  }
}

// Sequential reader of 4-byte headers over big blocks.
class HeaderWindow {
public:
  HeaderWindow(AudioFileStream& stream, uint64_t end) : stream_(stream), end_(end) {
    buffer_.resize(kScanBlockBytes);
  }

  // Pointer to the 4 bytes at `position`; null at the end of the audio or on a read error.
  const uint8_t* at(uint64_t position) {
    if (position < start_ || position + 4 > start_ + length_) {
      if (position + 4 > end_) {
        return nullptr;
      }
      const size_t want = static_cast<size_t>(std::min<uint64_t>(kScanBlockBytes, end_ - position));
      const size_t got = stream_.readAt(position, buffer_.data(), want);
      start_ = position;
      length_ = got;
      if (got < 4) {
        length_ = 0;
        return nullptr;
      }
    }
    return buffer_.data() + (position - start_);
  }

private:
  AudioFileStream& stream_;
  uint64_t end_;
  std::vector<uint8_t> buffer_;
  uint64_t start_ = 0;
  size_t length_ = 0;
};

} // namespace

bool parseFrameHeader(const uint8_t* h, FrameHeader& out) noexcept {
  if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) {
    return false;
  }
  const unsigned b1 = h[1];
  const unsigned b2 = h[2];
  const unsigned b3 = h[3];
  const unsigned version_bits = (b1 >> 3) & 3u;
  const unsigned layer_bits = (b1 >> 1) & 3u;
  const unsigned bitrate_index = b2 >> 4;
  const unsigned rate_index = (b2 >> 2) & 3u;
  if (version_bits == 1 || layer_bits == 0 || bitrate_index == 15 || rate_index == 3) {
    return false;
  }
  if (version_bits == 0 && layer_bits != 1) {
    return false; // MPEG-2.5 is defined for Layer III only.
  }

  FrameHeader header;
  header.layer = static_cast<uint8_t>(4u - layer_bits);
  header.version = version_bits == 3 ? 1 : (version_bits == 2 ? 2 : 25);
  header.crc_protected = (b1 & 1u) == 0;
  header.channels = ((b3 >> 6) & 3u) == 3u ? 1 : 2;
  header.sample_rate =
      kMpeg1SampleRates[rate_index] >> (version_bits == 3 ? 0 : (version_bits == 2 ? 1 : 2));
  const uint32_t kbps = kBitrateKbps[version_bits == 3 ? 1 : 0][header.layer - 1][bitrate_index];
  header.bitrate_bps = kbps * 1000u;
  header.free_format = bitrate_index == 0;
  const bool padded = ((b2 >> 1) & 1u) != 0;
  if (header.layer == 1) {
    header.samples_per_frame = 384;
    header.padding_bytes = padded ? 4 : 0;
  } else {
    header.samples_per_frame = header.layer == 2 || header.version == 1 ? 1152 : 576;
    header.padding_bytes = padded ? 1 : 0;
  }
  if (!header.free_format) {
    const uint32_t base = header.layer == 1 ? (12u * header.bitrate_bps / header.sample_rate) * 4u
                                            : (header.samples_per_frame / 8u) * header.bitrate_bps /
                                                  header.sample_rate;
    header.frame_bytes = base + header.padding_bytes;
  }
  if (header.layer == 3) {
    header.side_info_bytes = header.version == 1 ? (header.channels == 1 ? 17u : 32u)
                                                 : (header.channels == 1 ? 9u : 17u);
    if (!header.free_format &&
        header.frame_bytes < 4u + (header.crc_protected ? 2u : 0u) + header.side_info_bytes) {
      return false;
    }
  }
  out = header;
  return true;
}

bool findStreamStart(const uint8_t* data, size_t size, size_t& offset,
                     FrameHeader& header) noexcept {
  if (size < 4) {
    return false;
  }
  const size_t last = std::min(kMaxLeadingGarbageBytes, size - 4);
  for (size_t p = 0; p <= last; ++p) {
    if (data[p] != 0xFF) {
      continue;
    }
    FrameHeader candidate;
    if (parseFrameHeader(data + p, candidate) && startsFrameRun(data, size, p, candidate)) {
      offset = p;
      header = candidate;
      return true;
    }
  }
  return false;
}

StreamTag parseTagFrame(const uint8_t* frame, size_t size, const FrameHeader& header) noexcept {
  StreamTag tag;
  constexpr size_t kVbriOffset = 4 + 32;
  if (size >= kVbriOffset + 18 && std::memcmp(frame + kVbriOffset, "VBRI", 4) == 0) {
    tag.kind = StreamTag::Kind::Vbri;
    tag.has_byte_count = true;
    tag.byte_count = readBe32(frame + kVbriOffset + 10);
    tag.has_frame_count = true;
    tag.frame_count = readBe32(frame + kVbriOffset + 14);
    return tag;
  }

  const size_t id = 4 + (header.crc_protected ? 2u : 0u) + header.side_info_bytes;
  if (size < id + 8) {
    return tag;
  }
  if (std::memcmp(frame + id, "Xing", 4) == 0) {
    tag.kind = StreamTag::Kind::Xing;
  } else if (std::memcmp(frame + id, "Info", 4) == 0) {
    tag.kind = StreamTag::Kind::Info;
  } else {
    return tag;
  }

  const uint32_t flags = readBe32(frame + id + 4);
  size_t cursor = id + 8;
  if ((flags & 0x1u) != 0) {
    if (size < cursor + 4) {
      return tag;
    }
    tag.has_frame_count = true;
    tag.frame_count = readBe32(frame + cursor);
    cursor += 4;
  }
  if ((flags & 0x2u) != 0) {
    if (size < cursor + 4) {
      return tag;
    }
    tag.has_byte_count = true;
    tag.byte_count = readBe32(frame + cursor);
    cursor += 4;
  }
  if ((flags & 0x4u) != 0) {
    cursor += 100; // Table of contents.
  }
  if ((flags & 0x8u) != 0) {
    cursor += 4; // Quality.
  }

  // The LAME extension: a 9-byte encoder string, then fields up to the 3 bytes
  // that hold the encoder delay and padding at offset 21; 36 bytes in all.
  constexpr size_t kLameBytes = 36;
  if (size < cursor + kLameBytes) {
    return tag;
  }
  for (size_t i = 0; i < 4; ++i) {
    if (frame[cursor + i] < 0x20 || frame[cursor + i] > 0x7E) {
      return tag;
    }
  }
  const uint8_t* delay = frame + cursor + 21;
  tag.has_lame = true;
  tag.encoder_delay =
      (static_cast<uint32_t>(delay[0]) << 4) | (static_cast<uint32_t>(delay[1]) >> 4);
  tag.encoder_padding = ((static_cast<uint32_t>(delay[1]) & 0xFu) << 8) | delay[2];
  return tag;
}

namespace {

constexpr char kLyricsBegin[] = "LYRICSBEGIN";
constexpr size_t kLyricsBeginBytes = sizeof(kLyricsBegin) - 1;
// Lyrics3 v1 holds at most 5100 bytes of lyrics between its markers.
constexpr size_t kLyrics3v1MaxBytes = kLyricsBeginBytes + 5100 + 9;

// Bytes of a Lyrics3 tag (v2: 6-digit size then "LYRICS200"; v1: "LYRICSBEGIN"
// ... "LYRICSEND") ending at `end`, or 0 when there is none.
uint64_t lyrics3Bytes(AudioFileStream& stream, uint64_t end) noexcept {
  uint8_t tail[15];
  if (end < sizeof(tail) || stream.readAt(end - sizeof(tail), tail, sizeof(tail)) != sizeof(tail)) {
    return 0;
  }
  uint8_t begin[kLyricsBeginBytes];
  if (std::memcmp(tail + 6, "LYRICS200", 9) == 0) {
    uint64_t size = 0;
    for (size_t i = 0; i < 6; ++i) {
      if (tail[i] < '0' || tail[i] > '9') {
        return 0;
      }
      size = size * 10 + (tail[i] - '0');
    }
    const uint64_t total = size + sizeof(tail);
    if (size < kLyricsBeginBytes || total > end ||
        stream.readAt(end - total, begin, sizeof(begin)) != sizeof(begin) ||
        std::memcmp(begin, kLyricsBegin, kLyricsBeginBytes) != 0) {
      return 0;
    }
    return total;
  }
  if (std::memcmp(tail + 6, "LYRICSEND", 9) != 0) {
    return 0;
  }
  uint8_t window[kLyrics3v1MaxBytes];
  const size_t span = static_cast<size_t>(std::min<uint64_t>(end, sizeof(window)));
  if (span < kLyricsBeginBytes + 9 || stream.readAt(end - span, window, span) != span) {
    return 0;
  }
  // The last "LYRICSBEGIN" that fits before the end marker starts the tag.
  for (size_t at = span - 9 - kLyricsBeginBytes + 1; at-- > 0;) {
    if (std::memcmp(window + at, kLyricsBegin, kLyricsBeginBytes) == 0) {
      return span - at;
    }
  }
  return 0;
}

} // namespace

uint64_t audioEndOffset(AudioFileStream& stream) noexcept {
  uint64_t end = stream.size();
  for (int pass = 0; pass < 4; ++pass) {
    uint8_t tail[32];
    if (end >= 128 && stream.readAt(end - 128, tail, 3) == 3 && std::memcmp(tail, "TAG", 3) == 0) {
      end -= 128; // ID3v1
      continue;
    }
    if (end >= 32 && stream.readAt(end - 32, tail, 32) == 32 &&
        std::memcmp(tail, "APETAGEX", 8) == 0) {
      const uint32_t tag_bytes = readLe32(tail + 12);
      const uint32_t flags = readLe32(tail + 20);
      const uint64_t total =
          static_cast<uint64_t>(tag_bytes) + ((flags & 0x80000000u) != 0 ? 32u : 0u);
      if ((flags & 0x20000000u) == 0 && tag_bytes >= 32 && total <= end) {
        end -= total; // APEv2 (footer, with its header when present)
        continue;
      }
    }
    if (end >= 10 && stream.readAt(end - 10, tail, 10) == 10 && std::memcmp(tail, "3DI", 3) == 0 &&
        tail[6] < 0x80 && tail[7] < 0x80 && tail[8] < 0x80 && tail[9] < 0x80) {
      const uint64_t body = (static_cast<uint64_t>(tail[6]) << 21) |
                            (static_cast<uint64_t>(tail[7]) << 14) |
                            (static_cast<uint64_t>(tail[8]) << 7) | static_cast<uint64_t>(tail[9]);
      if (body + 20 <= end) {
        end -= body + 20; // ID3v2.4 appended: header, body and footer
        continue;
      }
    }
    if (const uint64_t lyrics = lyrics3Bytes(stream, end); lyrics != 0) {
      end -= lyrics;
      continue;
    }
    break;
  }
  return end;
}

ScanStatus scanStream(AudioFileStream& stream, bool keep_offsets, StreamLayout& layout) {
  layout = StreamLayout{};
  const uint64_t end = audioEndOffset(stream);
  std::vector<uint8_t> head(static_cast<size_t>(std::min<uint64_t>(end, kScanBlockBytes)));
  if (stream.readAt(0, head.data(), head.size()) != head.size()) {
    return ScanStatus::ReadError;
  }

  size_t start = 0;
  FrameHeader reference;
  if (!findStreamStart(head.data(), head.size(), start, reference)) {
    return ScanStatus::NotMp3;
  }
  layout.first = reference;
  if (reference.layer != 3) {
    return ScanStatus::UnsupportedLayer;
  }
  if (reference.free_format) {
    return ScanStatus::FreeFormat;
  }

  uint64_t position = start;
  if (position + reference.frame_bytes <= end) {
    layout.tag = parseTagFrame(head.data() + start, reference.frame_bytes, reference);
    if (layout.tag.kind != StreamTag::Kind::None) {
      position += reference.frame_bytes;
    }
  }

  if (keep_offsets) {
    layout.frame_offsets.reserve(static_cast<size_t>((end - position) / reference.frame_bytes) +
                                 16);
  }
  layout.first = reference;
  uint32_t first_bitrate = 0;
  HeaderWindow window(stream, end);
  for (;;) {
    const uint8_t* bytes = window.at(position);
    FrameHeader header;
    if (bytes == nullptr || !parseFrameHeader(bytes, header) || header.layer != 3 ||
        header.free_format || !header.sameStreamAs(reference) ||
        position + header.frame_bytes > end) {
      break;
    }
    if (layout.frame_count == 0) {
      layout.first = header;
      first_bitrate = header.bitrate_bps;
    } else if (header.bitrate_bps != first_bitrate) {
      layout.constant_bitrate = false;
    }
    if (keep_offsets) {
      layout.frame_offsets.push_back(position);
    }
    ++layout.frame_count;
    layout.audio_bytes += header.frame_bytes;
    position += header.frame_bytes;
  }
  if (stream.hadReadError()) {
    return ScanStatus::ReadError;
  }
  if (keep_offsets) {
    layout.frame_offsets.push_back(position);
  }
  layout.undecoded_bytes = end - position;
  return ScanStatus::Ok;
}

} // namespace orpheus::audio_io::mp3
