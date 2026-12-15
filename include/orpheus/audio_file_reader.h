// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/errors.h>
#include <orpheus/export.h>

#include <cstdint>
#include <memory>
#include <string>

namespace orpheus {

/// Audio file format types. Values are stable; new formats are appended.
enum class AudioFileFormat : uint8_t {
  Unknown = 0,
  WAV = 1,
  AIFF = 2,
  FLAC = 3,
  MP3 = 4, ///< MPEG-1, MPEG-2 and MPEG-2.5 Layer III
  OGG = 5, ///< Recognised, refused with NotSupported
  AAC = 6  ///< AAC-LC in an MP4 or M4A container
};

/// Audio file metadata. Fields after `file_hash_sha256` were appended in 0.9.7
/// and have default member initialisers, so aggregate initialisation written
/// against earlier headers still compiles.
struct AudioFileMetadata {
  AudioFileFormat format;       ///< File format type
  uint32_t sample_rate;         ///< Sample rate in Hz of the PCM the reader returns
  uint16_t num_channels;        ///< Number of audio channels (1=mono, 2=stereo, etc.)
  int64_t duration_samples;     ///< Frames the reader returns (after any gapless trim)
  uint16_t bit_depth;           ///< Represented bit depth (16, 24, 32), or 0 for other subtypes
  std::string codec;            ///< Codec name (e.g. "PCM_16", "FLOAT", "MP3", "AAC")
  std::string file_hash_sha256; ///< SHA-256 on reader open; empty for header-only probeAudioFile
  bool is_lossy = false;        ///< True for MP3 and AAC sources
  uint32_t bit_rate_bps = 0;    ///< Bit rate the file states, or 0 when it states none
  uint32_t leading_trim_frames = 0;  ///< Frames removed before frame 0 (encoder and decoder delay)
  uint32_t trailing_trim_frames = 0; ///< Frames removed after the last frame (encoder padding)
  bool gapless_info_present = false; ///< True when the trims come from the file, not a default
  /// True when decoding stops before the end of the file's audio data: an MP3
  /// whose frames stop at an invalid, inconsistent or cut-short frame with
  /// bytes left that are not a recognised trailing tag (ID3v1, APEv2, Lyrics3,
  /// appended ID3v2). duration_samples still counts exactly the frames the
  /// reader returns. False for a stream that ends on its last valid frame, and
  /// for formats that do not report it.
  bool stream_truncated = false;
  /// Bytes of audio data that were not decoded because of the stop above
  /// (0 when stream_truncated is false).
  uint64_t undecoded_bytes = 0;

  /// Derived: Duration in seconds
  double durationSeconds() const {
    return static_cast<double>(duration_samples) / static_cast<double>(sample_rate);
  }
};

/// Audio file reader interface
///
/// Provides non-blocking, thread-safe access to audio files.
/// Designed for real-time playback with streaming support.
///
/// Thread Safety:
/// - open(), close(): Must be called from background/UI thread (NOT audio thread)
/// - readSamples(), seek(): Can be called from background thread
/// - getCurrentPosition(): Thread-safe, can be called from any thread
/// - WAV, AIFF, FLAC and MP3: readSamples() takes no SDK lock and allocates nothing
///   after open(); open(), seek(), close() and readSamplesEndingAt() may lock and allocate.
/// - AAC (decoded by the operating system): readSamples() takes no SDK lock but may
///   allocate and block inside AudioToolbox or Media Foundation. Control and worker
///   threads only.
///
/// Typical Usage:
/// 1. Open file on background thread
/// 2. Pre-load initial buffer
/// 3. Stream remaining data in background while audio thread reads from ring buffer
class IAudioFileReader {
public:
  virtual ~IAudioFileReader() = default;

  /// Open an audio file and read metadata
  ///
  /// This function opens the file, validates the format, and extracts metadata.
  /// It should be called from a background or UI thread (NOT audio thread).
  ///
  /// @param file_path Path to audio file (absolute or relative; UTF-8)
  /// @return Result containing metadata, or error
  ///
  /// @note The decoder is chosen from the file's content, not its extension.
  ///       WAV, AIFF and FLAC read on every platform, as does MP3 (MPEG-1, MPEG-2 and
  ///       MPEG-2.5 Layer III). AAC-LC in MP4/M4A reads where the operating system has
  ///       a decoder: AudioToolbox on macOS, the Media Foundation AAC decoder on
  ///       Windows where present, not Linux (see `queryAudioFileDecoder()`).
  /// @note Errors: a missing, unreadable, corrupt or unrecognised file is InternalError
  ///       ("Failed to open audio file: ..."); a recognised format the SDK does not
  ///       decode (RIFX, Wave64, AU, CAF, Ogg, raw ADTS AAC, MPEG Layer I/II,
  ///       free-format MP3, HE-AAC, multichannel AAC, ALAC, fragmented MP4) is
  ///       NotSupported ("Unsupported audio format: ..."); a valid AAC file on a
  ///       system without an AAC decoder is NotSupported ("Audio decoder unavailable:
  ///       ..."); a file with no frames or an invalid rate or channel count is
  ///       InvalidParameter ("Invalid audio file format").
  /// @note duration_samples is the frame count after any gapless trim: MP3 from the
  ///       LAME header (leading = encoder delay + 529, trailing = max(0, padding - 529)),
  ///       AAC from iTunSMPB, else the edit list; with no such data nothing is trimmed
  ///       and gapless_info_present is false.
  /// @note The SHA-256 of the file is computed here; a failed hash leaves it empty
  ///       without failing the open.
  /// @note The file must exist and be readable
  virtual Result<AudioFileMetadata> open(const std::string& file_path) = 0;

  /// Read audio samples into interleaved buffer
  ///
  /// Reads up to num_samples sample frames into the provided buffer.
  /// Each frame contains num_channels samples (interleaved).
  ///
  /// @param buffer Output buffer (must be at least num_samples * num_channels)
  /// @param num_samples Number of sample frames to read
  /// @return Result containing actual number of frames read, or error
  ///
  /// @note Returns fewer samples than requested at end-of-file
  /// @note Returns 0 when EOF reached
  /// @note Buffer format: [L0, R0, L1, R1, ...] for stereo
  virtual Result<size_t> readSamples(float* buffer, size_t num_samples) = 0;

  /// Read a window of frames ending at (and including) `end_sample`, for
  /// reverse / backward playback.
  ///
  /// Fills `buffer` with up to `num_frames` interleaved frames whose absolute
  /// frame indices are `[end_sample - num_frames + 1, end_sample]`, written in
  /// FORWARD (ascending-index) order — the caller walks them out in reverse.
  /// Frame indices below 0 are clamped away (the corresponding leading slots of
  /// `buffer` are left as written by the reader; the returned count reflects only
  /// the frames actually read, always the trailing/most-recent frames of the
  /// window). This is the minimal primitive that lets a host stream backward
  /// without buffering forward history itself, lifting the reverse-depth bound of
  /// a fixed local ring.
  ///
  /// The base implementation is a portable seek + read that restores the prior
  /// read position, so every reader supports reverse out of the box; concrete
  /// readers may override with a more efficient path. This is a DEFAULTED virtual
  /// (not pure) precisely so existing readers and consumers keep compiling.
  ///
  /// @param end_sample Absolute frame index of the last (highest-index) frame to
  ///        read. If `end_sample < 0`, nothing is read (returns 0).
  /// @param buffer Output buffer (must hold at least `num_frames * num_channels`
  ///        floats). Frames are written contiguously starting at buffer[0]; when
  ///        the window is clamped at the file start, fewer than `num_frames` are
  ///        written (the caller sees the count in the Result).
  /// @param num_frames Window length in frames.
  /// @return Result containing the number of frames actually read (<= num_frames),
  ///         or an error.
  ///
  /// @note Real-time-safe on readers that pre-reserve scratch; the base
  ///       implementation performs I/O and is intended for background/streaming
  ///       use unless the concrete reader documents otherwise.
  /// @note Restores the read position (`getCurrentPosition()`) it observed on
  ///       entry, so it composes with ordinary forward `readSamples()` streaming.
  virtual Result<size_t> readSamplesEndingAt(int64_t end_sample, float* buffer, size_t num_frames);

  /// Seek to a specific sample position
  ///
  /// Sets the read position for subsequent readSamples() calls.
  ///
  /// @param sample_position Target position in sample frames (0 = start)
  /// @return Error code
  ///
  /// @note Position is clamped to [0, duration_samples]
  /// @note Sample-exact for every format. MP3 matches an uninterrupted decode bit for
  ///       bit; AAC matches it except for files coded with perceptual noise
  ///       substitution, where noise bands differ (length and alignment stay exact).
  ///       Seeking to the current position does nothing. Compressed formats cost an
  ///       index lookup plus a short pre-roll, not a decode from the start.
  virtual SessionGraphError seek(int64_t sample_position) = 0;

  /// Close the audio file
  ///
  /// Releases all resources associated with the file.
  /// Must be called from background/UI thread.
  ///
  /// @note After close(), file must be re-opened before reading
  virtual void close() = 0;

  /// Get current read position
  ///
  /// Thread-safe query of current position.
  ///
  /// @return Current position in sample frames
  virtual int64_t getCurrentPosition() const = 0;

  /// Check if file is currently open
  ///
  /// @return true if file is open and ready to read
  virtual bool isOpen() const = 0;
};

/// Create an audio file reader instance
///
/// The reader selects a decoder from the file's content, not its extension.
/// It never returns null; whether a format decodes on this system is reported
/// by `queryAudioFileDecoder()` (audio_file_capabilities.h) and by `open()`.
///
/// @return Unique pointer to audio file reader
ORPHEUS_API std::unique_ptr<IAudioFileReader> createAudioFileReader();

} // namespace orpheus
