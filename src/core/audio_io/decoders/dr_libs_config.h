// SPDX-License-Identifier: MIT
#pragma once

// The one place that configures the vendored dr_libs (third_party/dr_libs).
// Every SDK translation unit that uses dr_wav, dr_flac or dr_mp3 includes this
// header instead of the vendored files, so the configuration cannot diverge
// between the implementation unit and its users.

#include <cstddef>

namespace orpheus::audio_io {
// dr_libs allocate through C++ operator new, so allocation checks that hook
// operator new (the realtime guard in tests) see them. realloc keeps the size
// in a header in front of the block.
void* drLibsMalloc(size_t bytes) noexcept;
void* drLibsRealloc(void* block, size_t bytes) noexcept;
void drLibsFree(void* block) noexcept;
} // namespace orpheus::audio_io

// The SDK feeds every decoder through its own file stream (UTF-8 and long paths
// on Windows), so no dr_libs stdio entry point is compiled.
#define DR_WAV_NO_STDIO
#define DR_FLAC_NO_STDIO
#define DR_MP3_NO_STDIO
#define DR_FLAC_NO_OGG
// Layer I and II are refused by the SDK; only the Layer III core is compiled.
#define DR_MP3_ONLY_MP3
// drmp3dec_decode_frame writes float PCM.
#define DR_MP3_FLOAT_OUTPUT
// dr_wav caps the sample rate at 384 kHz by default; the reader has always
// accepted any positive 32-bit rate (176.4 kHz and 768 kHz files exist).
#define DRWAV_MAX_SAMPLE_RATE 0x7FFFFFFF

#define DRWAV_MALLOC(sz) ::orpheus::audio_io::drLibsMalloc(sz)
#define DRWAV_REALLOC(p, sz) ::orpheus::audio_io::drLibsRealloc((p), (sz))
#define DRWAV_FREE(p) ::orpheus::audio_io::drLibsFree(p)
#define DRFLAC_MALLOC(sz) ::orpheus::audio_io::drLibsMalloc(sz)
#define DRFLAC_REALLOC(p, sz) ::orpheus::audio_io::drLibsRealloc((p), (sz))
#define DRFLAC_FREE(p) ::orpheus::audio_io::drLibsFree(p)
#define DRMP3_MALLOC(sz) ::orpheus::audio_io::drLibsMalloc(sz)
#define DRMP3_REALLOC(p, sz) ::orpheus::audio_io::drLibsRealloc((p), (sz))
#define DRMP3_FREE(p) ::orpheus::audio_io::drLibsFree(p)

#include <dr_flac.h>
#include <dr_mp3.h>
#include <dr_wav.h>
