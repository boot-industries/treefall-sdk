// SPDX-License-Identifier: MIT
#pragma once

// Packets-to-PCM seam for AAC. The SDK demuxes the file itself (mp4_demuxer.h),
// trims by its own gapless numbers and seeks by its own packet table; the
// operating system only turns raw AAC-LC access units into PCM. One
// implementation per platform (AudioToolbox on Apple, Media Foundation on
// Windows, none elsewhere), plus fakes in tests.

#include "mp4_demuxer.h"

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/errors.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace orpheus::audio_io {

/// Converts raw AAC-LC access units to interleaved float PCM. One instance is
/// used by one reader; calls are serialised by the owner. Implementations may
/// allocate or block inside the operating system's decoder (R17).
class IAacPacketDecoder {
public:
  virtual ~IAacPacketDecoder() = default;

  /// Prepares a fresh decoder for `config` (AAC-LC, mono or stereo). On failure
  /// returns NotSupported (the system decoder refuses this configuration) or
  /// InternalError, and sets `error_text`.
  virtual SessionGraphError configure(const AacConfig& config, std::string& error_text) = 0;

  /// Returns the decoder to the state right after configure(): the next access
  /// unit decodes as the first of a stream, with the overlap carried between
  /// access units and any other internal state (for example a noise-substitution
  /// generator) as at the start. Implementations whose reset call does not
  /// restore all of that recreate the system decoder instead.
  virtual void reset() noexcept = 0;

  /// Decodes one access unit and writes the PCM the system decoder has ready
  /// into `out`, which holds kAacFramesPerPacket * channels floats; returns the
  /// frame count, at most kAacFramesPerPacket. Frames come out in stream order:
  /// output frame k is always frame k of the stream decoded from the first
  /// access unit fed after configure() or reset(). A system decoder that holds
  /// its output back (Windows holds the first access unit's PCM until the second
  /// arrives) returns fewer frames, even 0, and hands the held frames out on
  /// later calls and from drain(); one that emits exactly kAacFramesPerPacket
  /// per access unit (AudioToolbox) never holds any.
  virtual Result<size_t> decode(const uint8_t* packet, size_t size, float* out) = 0;

  /// After the last access unit of the stream: writes up to kAacFramesPerPacket
  /// frames the decoder still holds into `out` and returns their count; 0 once
  /// nothing is left. Called repeatedly until it returns 0. The default holds
  /// nothing.
  virtual Result<size_t> drain(float* /*out*/) {
    Result<size_t> result;
    result.value = 0;
    return result;
  }
};

/// The platform's packet decoder.
struct AacPacketDecoderProvider {
  /// Names the decoder in "Audio decoder unavailable: <name>" messages.
  const char* name;
  /// Null when the platform has no decoder at all.
  std::unique_ptr<IAacPacketDecoder> (*create)();
  /// Queried once and cached; callable from a control thread.
  AudioDecoderAvailability (*availability)() noexcept;
};

/// The one platform selection point: defined by exactly one platform file
/// (aac_packet_decoder_apple.cpp, aac_packet_decoder_windows.cpp or
/// aac_packet_decoder_none.cpp, chosen in src/core/audio_io/CMakeLists.txt).
/// aac_decoder.cpp calls nothing else platform-specific.
const AacPacketDecoderProvider& platformAacPacketDecoderProvider() noexcept;

} // namespace orpheus::audio_io
