// SPDX-License-Identifier: MIT
#pragma once

// Packets-to-PCM seam for AAC. The SDK demuxes the file itself (mp4_demuxer.h),
// trims by its own gapless numbers and seeks by its own packet table; the
// operating system only turns one raw AAC-LC access unit into PCM. One
// implementation per platform (AudioToolbox on Apple; none elsewhere until the
// Media Foundation one lands), plus fakes in tests.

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

  /// Decodes one access unit into `out`, which holds at least
  /// kAacFramesPerPacket * channels floats. Contract: exactly
  /// kAacFramesPerPacket frames per access unit, including the first one after
  /// configure() or reset() (a system decoder that delays its output
  /// compensates inside the implementation). Returns the frame count; any other
  /// count is treated as a read failure by the caller.
  virtual Result<size_t> decode(const uint8_t* packet, size_t size, float* out) = 0;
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
/// (aac_packet_decoder_apple.cpp, aac_packet_decoder_none.cpp, and the Windows
/// Media Foundation file when it lands, chosen in src/core/audio_io/CMakeLists.txt).
/// aac_decoder.cpp calls nothing else platform-specific.
const AacPacketDecoderProvider& platformAacPacketDecoderProvider() noexcept;

} // namespace orpheus::audio_io
