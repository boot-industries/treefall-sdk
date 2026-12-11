// SPDX-License-Identifier: MIT
#pragma once

// Internal decoder seam (not installed). Adding a format is one IAudioDecoder
// implementation and one registry row in audio_decoder_registry.cpp; the reader
// front end, ResamplingAudioFileReader, the waveform processor, probeAudioFile
// and the transport do not change.

#include "audio_file_stream.h"

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>
#include <orpheus/errors.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace orpheus::audio_io {

/// Message prefixes shared by every decoder (callers match on them).
inline constexpr const char* kOpenFailedPrefix = "Failed to open audio file: ";
inline constexpr const char* kReadFailedPrefix = "Failed to read samples: ";
inline constexpr const char* kInvalidFormatMessage = "Invalid audio file format";
inline constexpr const char* kUnsupportedPrefix = "Unsupported audio format: ";
inline constexpr const char* kDecoderUnavailablePrefix = "Audio decoder unavailable: ";

/// Probe opens parse headers (and, for MP3, scan frame headers) so the metadata
/// equals a Read open's, but never decode audio or create an OS decoder.
enum class DecoderOpenMode : uint8_t { Read, Probe };

/// One open file of one format. Owned by a single reader; the reader serialises
/// open, seekFrame and close, and never calls readFrames concurrently with them.
class IAudioDecoder {
public:
  virtual ~IAudioDecoder() = default;

  /// Takes the stream, whose base is the start of the format's own data (any
  /// leading ID3v2 tags already skipped). On success the metadata describes the
  /// PCM readFrames returns: duration after gapless trimming, codec strings and
  /// bit depth per the SDK mapping, `file_hash_sha256` empty (the front end
  /// fills it). Errors:
  /// - InvalidParameter + kInvalidFormatMessage: no frames, rate or channels <= 0,
  ///   or more than 65535 channels;
  /// - NotSupported + kUnsupportedPrefix: recognised content this decoder refuses;
  /// - NotSupported + kDecoderUnavailablePrefix: the OS decoder is missing (Read only);
  /// - InternalError + kOpenFailedPrefix: corrupt or unreadable content.
  virtual Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                         DecoderOpenMode mode) = 0;

  /// Up to `frames` interleaved float frames from the current position; 0 at
  /// the end. In-SDK decoders neither lock nor allocate here.
  virtual Result<size_t> readFrames(float* out, size_t frames) = 0;

  /// Exact seek: the next readFrames returns what an uninterrupted decode
  /// returns from `frame`. The front end clamps `frame` to [0, duration].
  virtual SessionGraphError seekFrame(int64_t frame) = 0;

  virtual void close() noexcept = 0;
};

/// Bytes of content the front end hands to `sniff` (fewer for short files).
inline constexpr size_t kAudioSniffBytes = 64 * 1024;

struct AudioDecoderEntry {
  AudioFileFormat format; ///< Format reported for this content
  const char* name;       ///< Used in NotSupported messages
  /// True when `head` (the first bytes after any ID3v2 tags) is this format.
  bool (*sniff)(const uint8_t* head, size_t size) noexcept;
  /// Null: the content is recognised but not decoded (open fails NotSupported).
  std::unique_ptr<IAudioDecoder> (*create)();
  AudioDecoderAvailability (*availability)() noexcept;
};

/// Built-in rows in sniff order (most specific magic first).
std::span<const AudioDecoderEntry> builtInAudioDecoders() noexcept;

/// First matching row, consulting the test override first; null when nothing
/// recognises the content.
const AudioDecoderEntry* findAudioDecoder(const uint8_t* head, size_t size) noexcept;

/// Test seam (R19): a row consulted before the built-in table; null removes it.
/// The pointee must outlive every reader opened while it is set.
void setAudioDecoderOverrideForTesting(const AudioDecoderEntry* entry) noexcept;

/// Total size of the consecutive ID3v2 tags at the start of the stream's view
/// (0 when there are none). Reads only the 10-byte tag headers; a tag whose
/// stated size runs past the end of the file counts as running to the end.
uint64_t id3v2TagsSize(AudioFileStream& stream) noexcept;

} // namespace orpheus::audio_io
