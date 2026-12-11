// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_file_reader.h>
#include <orpheus/audio_file_writer.h>
#include <orpheus/errors.h>
#include <orpheus/export.h>

#include <span>
#include <string>

namespace orpheus {

/// Immutable SDK codec policy registry. Spans reference static storage for the
/// lifetime of the SDK module; this query performs no file I/O or media setup.
struct AudioFileCodecCapabilities {
  AudioFileFormat format;
  bool documented_read_support;
  std::span<const AudioSampleFormat> write_sample_formats;
};

struct AudioFileCapabilities {
  bool file_io_available; ///< Always true: every build reads and writes audio files.
  std::span<const AudioFileCodecCapabilities> codecs;
};

/// Return codec policy without allocating or probing.
/// Rows describe SDK policy, independently of what this system can decode: WAV,
/// AIFF, FLAC, MP3 and AAC have documented decoding coverage (AAC still needs an
/// operating-system decoder). Whether a decoder works on this machine is
/// `queryAudioFileDecoder`; actual-file acceptance is `probeAudioFile`.
ORPHEUS_API AudioFileCapabilities getAudioFileCapabilities() noexcept;

/// Whether a format's decoder works in this build on this system.
enum class AudioDecoderAvailability : uint8_t {
  Available = 0,               ///< Files of this format decode here
  UnavailableOnThisSystem = 1, ///< Built, but the operating-system decoder is missing
  NotBuilt = 2                 ///< This build does not decode the format
};

/// Runtime decoder query for control threads (not the audio thread). The first
/// call for an operating-system decoder (AAC) may probe the system; the answer
/// is cached for the life of the process. No file is opened.
ORPHEUS_API AudioDecoderAvailability queryAudioFileDecoder(AudioFileFormat format) noexcept;

/// Validate a proposed writer tuple before creating a writer or destination.
/// No file I/O, media-object allocation, or fixed sample-rate menu. Positive
/// rates up to INT_MAX and positive channel counts are checked against the
/// writer's own limits and answered identically on every build. Error precedence:
/// invalid rate/channels -> InvalidParameter; unsupported container ->
/// NotSupported; invalid encoding (including float FLAC) -> InvalidParameter;
/// a tuple beyond the writer's limits -> InvalidParameter; acceptance -> OK.
/// Opening a destination may still fail with InternalError independently of
/// successful preflight.
/// Limits: WAV and AIFF accept up to 1024 channels; FLAC accepts up to 8
/// channels and rates up to 655350 Hz, refused before destination creation.
ORPHEUS_API SessionGraphError preflightAudioFileWrite(const AudioFileWriterConfig& config) noexcept;
/// Background/control-only header probe; does not decode, hash, or create media.
/// Successful metadata has an empty file_hash_sha256; unknown bit depth is zero.
/// This probe opens/closes a file and may allocate header state; it is not
/// allocation-free or realtime-safe. It reports the same `duration_samples`,
/// `sample_rate` and `num_channels` as `IAudioFileReader::open`, and works for a
/// format whose decoder is unavailable on this system when its container can be
/// parsed. Empty path -> InvalidParameter; unreadable/missing/corrupt input or
/// unrecognised content -> InternalError ("Failed to open audio file: ...");
/// recognised content the SDK does not decode -> NotSupported; invalid header
/// fields -> InvalidParameter.
ORPHEUS_API Result<AudioFileMetadata> probeAudioFile(const std::string& file_path);

} // namespace orpheus
