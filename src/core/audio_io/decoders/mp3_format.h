// SPDX-License-Identifier: MIT
#pragma once

// MPEG audio stream layout: frame headers, Xing/Info/VBRI/LAME tags, trailing
// tags and the header-only scan that builds the frame index. First-party code;
// the vendored decoder core is used only for the frame decode itself.

#include "audio_file_stream.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace orpheus::audio_io::mp3 {

/// Garbage bytes accepted between the start of the content (after any ID3v2
/// tags) and the first frame header. The front end hands `sniff` 64 KiB, so the
/// limit leaves room to verify a run of frames after the garbage.
inline constexpr size_t kMaxLeadingGarbageBytes = 32 * 1024;

/// Consecutive consistent headers required to accept a frame start (fewer when
/// the run reaches the end of the data or a trailing tag).
inline constexpr int kRequiredFrameRun = 3;

/// Largest Layer III frame (MPEG-1, 320 kbps, 32 kHz, padded).
inline constexpr size_t kMaxLayer3FrameBytes = 1441;

/// PCM frames per MPEG-1 Layer III frame (MPEG-2 and 2.5 use half).
inline constexpr uint32_t kMpeg1SamplesPerFrame = 1152;

/// Decoder delay of the Layer III synthesis filterbank, in PCM frames.
inline constexpr uint32_t kDecoderDelayFrames = 529;

struct FrameHeader {
  uint8_t layer = 0;   ///< 1, 2 or 3
  uint8_t version = 0; ///< 1 (MPEG-1), 2 (MPEG-2) or 25 (MPEG-2.5)
  bool crc_protected = false;
  bool free_format = false; ///< Bit rate index 0: frame size is not in the header
  uint8_t channels = 0;     ///< 1 or 2
  uint32_t sample_rate = 0;
  uint32_t bitrate_bps = 0;       ///< 0 for free format
  uint32_t samples_per_frame = 0; ///< PCM frames per channel
  uint32_t padding_bytes = 0;     ///< 0, 1 (Layer II/III) or 4 (Layer I)
  uint32_t frame_bytes = 0;       ///< Including padding; 0 for free format
  uint32_t side_info_bytes = 0;   ///< Layer III only

  /// Same stream parameters: version, layer, sample rate and channel count.
  bool sameStreamAs(const FrameHeader& other) const noexcept {
    return version == other.version && layer == other.layer && sample_rate == other.sample_rate &&
           channels == other.channels;
  }
};

/// Decodes the 4-byte header at `h`; false when it is not a valid MPEG audio
/// header.
bool parseFrameHeader(const uint8_t* h, FrameHeader& out) noexcept;

/// Finds the first frame of an MPEG audio stream in `data`: a valid header at
/// an offset <= kMaxLeadingGarbageBytes that starts a run of consistent frames.
/// Layer I and II are recognised (open refuses them); free-format frames are
/// recognised when the run can be verified from the frame spacing.
bool findStreamStart(const uint8_t* data, size_t size, size_t& offset,
                     FrameHeader& header) noexcept;

/// What the first frame says about the stream.
struct StreamTag {
  enum class Kind : uint8_t { None, Xing, Info, Vbri };
  Kind kind = Kind::None;
  bool has_frame_count = false;
  uint32_t frame_count = 0;
  bool has_byte_count = false;
  uint32_t byte_count = 0;
  bool has_lame = false; ///< Encoder delay and padding are present
  uint32_t encoder_delay = 0;
  uint32_t encoder_padding = 0;
};

/// Parses a Xing, Info or VBRI frame. `frame` holds the whole frame; every
/// access is bounds-checked against `size`. Kind::None when it is audio.
StreamTag parseTagFrame(const uint8_t* frame, size_t size, const FrameHeader& header) noexcept;

/// Where the frames of a stream lie and what the scan found.
struct StreamLayout {
  FrameHeader first;                   ///< Header of the first audio frame
  StreamTag tag;                       ///< Tag frame before the audio, if any
  uint64_t frame_count = 0;            ///< Complete audio frames in the consistent run
  uint64_t audio_bytes = 0;            ///< Bytes of those frames
  bool constant_bitrate = true;        ///< Every frame has the first frame's bit rate
  std::vector<uint64_t> frame_offsets; ///< frame_count + 1 entries (last = end); Read only
  /// Bytes between the end of the last frame and audioEndOffset(): nonzero when
  /// the scan stopped at an invalid, inconsistent or cut-short frame.
  uint64_t undecoded_bytes = 0;
};

enum class ScanStatus : uint8_t {
  Ok,
  NotMp3,           ///< No frame run found
  UnsupportedLayer, ///< Layer I or II
  FreeFormat,       ///< Free-format bit rate
  ReadError
};

/// Scans the stream's view: finds the first frame, parses a leading tag frame,
/// then walks frame headers (no decoding) while each is valid, complete and
/// consistent with the first. Trailing tags (audioEndOffset()) are not audio;
/// any other bytes after the last such frame are ignored and counted in
/// `undecoded_bytes`. `keep_offsets` stores the frame index.
ScanStatus scanStream(AudioFileStream& stream, bool keep_offsets, StreamLayout& layout);

/// Start of the trailing tags (ID3v1, APEv2, Lyrics3 v1 and v2, appended ID3v2)
/// of the view; the view's size when there are none.
uint64_t audioEndOffset(AudioFileStream& stream) noexcept;

} // namespace orpheus::audio_io::mp3
