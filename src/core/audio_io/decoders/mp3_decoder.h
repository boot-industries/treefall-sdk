// SPDX-License-Identifier: MIT
#pragma once

// MPEG-1, MPEG-2 and MPEG-2.5 Layer III decoder behind the internal decoder
// seam. The SDK owns frame sync, tag parsing, the frame index and the gapless
// arithmetic (mp3_format.h); the vendored core only turns one frame at a time
// into PCM.
//
// Rules (frozen once released: sessions store trims in samples):
//
// Length. With a LAME extension in the Xing or Info frame, the leading trim is
// the encoder delay + 529 (decoder delay) and the trailing trim is
// max(0, encoder padding - 529); duration = frames * samples per frame - leading
// - trailing. The trailing trim applies only when the scanned frame count equals
// the frame count the tag states. With no LAME extension (no tag, a Xing or Info
// frame without it, or a VBRI frame) nothing is trimmed and
// `gapless_info_present` is false. The Xing, Info or VBRI frame is not audio.
//
// Seek. Frame k = (position + leading) / samples per frame is decoded after a
// pre-roll that starts at the nearest frame s <= k - 3 such that the main-data
// bytes of frames s..k-3 sum to at least 511 (MPEG-1) or 255 (MPEG-2, 2.5), the
// largest bit-reservoir back reference; s = 0 when the file has fewer. The
// result is bit-identical to an uninterrupted decode.
//
// A frame whose bit reservoir is not satisfied decodes to silence, as in a
// sequential decode. Decoding stops at the first frame that is invalid, cut
// short or not the first frame's version, layer, sample rate and channel
// count; what follows is ignored. The stream ends where it should when the
// last frame ends at the end of the file or at its trailing tags (ID3v1,
// APEv2, Lyrics3, appended ID3v2); otherwise `stream_truncated` is set and
// `undecoded_bytes` counts the bytes up to those tags that were not decoded.
//
// Threads. `readFrames` takes no lock and does not allocate; `open`, `seekFrame`
// and `close` may allocate.

#include "audio_decoder.h"

namespace orpheus::audio_io {

/// True when `head` holds an MPEG audio stream (any layer), allowing up to
/// mp3::kMaxLeadingGarbageBytes of garbage before the first frame.
bool sniffMp3(const uint8_t* head, size_t size) noexcept;

std::unique_ptr<IAudioDecoder> createMp3Decoder();

AudioDecoderAvailability mp3Availability() noexcept;

} // namespace orpheus::audio_io
