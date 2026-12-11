// SPDX-License-Identifier: MIT
#pragma once

// First-party, read-only MP4 / M4A demuxer for AAC-LC audio. Host-neutral: it
// reads boxes through AudioFileStream and needs no operating-system decoder, so
// the packet table and the gapless numbers are the same on every platform and
// probeAudioFile works where no AAC decoder exists.
//
// Boxes read: ftyp (sniff only), moov, mvhd, mvex (refused), trak, edts/elst,
// mdia/mdhd, mdia/hdlr (soun), minf/stbl/stsd (mp4a, esds, also inside the
// QuickTime `wave` wrapper), stts, stsc, stsz, stco, co64, sgpd/sbgp (`roll`),
// and udta/meta/ilst (also moov/meta/ilst) with the `----` item
// com.apple.iTunes / iTunSMPB. Every size is checked against its enclosing box
// and the file; box size 0 means "to the end of the enclosing box" and size 1
// selects the 64-bit largesize. Containers are descended by a fixed path (no
// recursion), the moov payload is read once (bounded by the file size), and the
// packet table is bounded (kMp4MaxPackets, kMp4MaxPacketBytes) before anything
// is allocated for it.

#include "audio_file_stream.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace orpheus::audio_io {

/// Output frames per AAC-LC access unit (the only layout decoded).
inline constexpr uint32_t kAacFramesPerPacket = 1024;
/// Largest access-unit count accepted (about 26 hours at 44.1 kHz). Keeps the
/// packet table and the frame arithmetic inside 32 bits.
inline constexpr uint32_t kMp4MaxPackets = 4'000'000;
/// Largest single access unit accepted (an AAC access unit is far smaller).
inline constexpr uint32_t kMp4MaxPacketBytes = 64 * 1024;

/// One access unit in the file: absolute position (relative to the stream's
/// base) and size in bytes.
struct Mp4Packet {
  uint64_t offset = 0;
  uint32_t size = 0;
};

/// AAC decoder configuration from the esds box.
struct AacConfig {
  uint32_t audio_object_type = 0; ///< 2 for AAC-LC (the only type accepted)
  uint32_t sample_rate = 0;       ///< From the AudioSpecificConfig, Hz
  uint16_t channels = 0;          ///< 1 or 2
  /// DecoderSpecificInfo: the AudioSpecificConfig bytes.
  std::vector<uint8_t> audio_specific_config;
  /// ES_Descriptor bytes of the esds box (after its version/flags): the "magic
  /// cookie" Core Audio's AAC decoder takes.
  std::vector<uint8_t> es_descriptor;
};

/// Where the trims came from.
enum class Mp4GaplessSource : uint8_t {
  None = 0,     ///< No usable information: no trim
  ITunSmpb = 1, ///< The iTunSMPB freeform tag
  EditList = 2  ///< The elst edit list (rescaled, refined by the media duration)
};

struct Mp4AudioTrack {
  AacConfig config;
  uint32_t bit_rate_bps = 0;      ///< esds average bit rate; 0 when it states none
  std::vector<Mp4Packet> packets; ///< One entry per access unit, decode order
  uint32_t max_packet_bytes = 0;  ///< Largest packet (read-buffer size)
  /// Packets before the target that a seek must decode and discard: the
  /// most negative `roll` roll distance the file states, else 0.
  uint32_t roll_distance_packets = 0;

  /// packets.size() * kAacFramesPerPacket: every frame the decoder outputs.
  int64_t decoded_frames = 0;
  Mp4GaplessSource gapless_source = Mp4GaplessSource::None;
  /// Decoded frames before the first audible frame (priming).
  int64_t leading_trim_frames = 0;
  /// Audible frames: what the reader reports as duration.
  int64_t valid_frames = 0;
  /// Decoded frames after the last audible frame.
  int64_t trailing_trim_frames = 0;
};

enum class Mp4Status : uint8_t {
  Ok = 0,
  Unsupported, ///< Well-formed but outside what is decoded (NotSupported)
  Corrupt      ///< Malformed or truncated (InternalError)
};

struct Mp4ParseResult {
  Mp4Status status = Mp4Status::Ok;
  std::string message; ///< Short reason when status != Ok
  Mp4AudioTrack track;
};

/// True when `head` starts with an ISO base media `ftyp` box.
bool sniffMp4(const uint8_t* head, size_t size) noexcept;

/// Parses the first audio track of the file behind `stream` (whose base is the
/// first byte of the container).
///
/// Gapless rule (R12): decoded frame k of the track is output frame k of the
/// decoder fed packet 0 first. `iTunSMPB` wins when it is present and coherent
/// (priming + valid <= decoded frames, valid > 0); otherwise a single-entry
/// `elst` (media time = priming, segment duration = valid length rescaled from
/// the movie timescale; refined to the exact frame count from the media
/// duration when the two agree within one movie tick); otherwise no trim and
/// valid_frames = decoded_frames. A tag that is present but incoherent is
/// ignored, not an error.
Mp4ParseResult parseMp4AudioTrack(AudioFileStream& stream);

} // namespace orpheus::audio_io
