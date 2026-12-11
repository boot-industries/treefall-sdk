// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace orpheus {

/// Limits of the first-party audio file writer. preflightAudioFileWrite and the
/// writer share these so a tuple that preflight accepts is a tuple the writer
/// can encode.

/// WAV and AIFF accept any positive channel count up to this bound (the same
/// bound libsndfile enforced; it also keeps WAV's 16-bit block alignment valid).
constexpr uint16_t kMaxWavAiffWriteChannels = 1024;

/// FLAC encodes 1 to 8 channels (the format maximum).
constexpr uint16_t kMaxFlacWriteChannels = 8;

/// The frame header can carry the rate in 10 Hz units up to 65535, which is the
/// highest rate the FLAC encoder can represent.
constexpr uint32_t kMaxFlacWriteSampleRate = 655350;

} // namespace orpheus
