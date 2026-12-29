// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_file_reader.h> // AudioFileFormat, AudioFileMetadata
#include <orpheus/errors.h>
#include <orpheus/export.h>

#include <cstdint>
#include <memory>
#include <string>

namespace orpheus {

/// Sample encoding for written audio files.
enum class AudioSampleFormat : uint8_t {
  Int16 = 0,  ///< 16-bit signed PCM
  Int24 = 1,  ///< 24-bit signed PCM
  Float32 = 2 ///< 32-bit IEEE float (not valid for FLAC)
};

/// Configuration for a file to be written.
struct AudioFileWriterConfig {
  AudioFileFormat format = AudioFileFormat::WAV;                ///< Container (WAV/AIFF/FLAC)
  uint32_t sample_rate = 48000;                                 ///< Sample rate in Hz
  uint16_t num_channels = 2;                                    ///< Channel count (interleaved)
  AudioSampleFormat sample_format = AudioSampleFormat::Float32; ///< Sample encoding
};

/// Audio file writer interface (requested by a recording host).
///
/// Mirrors IAudioFileReader's shape and error model: open/write/close with
/// Result<> returns. Streams interleaved float32 frames to disk, encoding to
/// the configured container/sample format.
///
/// Thread Safety (same contract as IAudioFileReader):
/// - open(), close(): background/UI thread only (NOT the audio thread)
/// - writeSamples(): background thread only — writing performs blocking file
///   I/O and must NEVER be called from an audio callback. Real-time capture
///   feeds a lock-free ring buffer that a background writer thread drains
///   into this interface (see the recorder primitives in audio_input.h).
/// - getFramesWritten(), isOpen(): thread-safe queries
///
/// Format support (SDK-owned encoders; no third-party library, so identical on
/// every build and platform):
/// - WAV:  Int16 / Int24 / Float32 (1 to 1024 channels)
/// - AIFF: Int16 / Int24 / Float32 (AIFF-C `FL32`; 1 to 1024 channels)
/// - FLAC: Int16 / Int24, 1 to 8 channels, up to 655350 Hz (Float32 is rejected —
///   FLAC is integer-only)
/// - Other formats (MP3/OGG) are not supported and are rejected at open.
///
/// Output is deterministic: the same input produces the same bytes on every
/// run (no timestamps). WAV and AIFF keep the layout and quantization that
/// earlier SDK releases wrote, except for two cases the previous encoder wrote
/// damaged (AIFF-C float files shorter than 16 + 8 * channels bytes, and AIFF
/// rates of 2^30 Hz or more). FLAC uses 4096-frame blocks and fixed polynomial
/// prediction only: its bytes differ from the reference encoder's, it decodes to
/// the same samples, and it carries the MD5 of the audio.
///
/// WAV and AIFF sizes are 32-bit: a write that would pass 4 GiB stores the whole
/// frames that fit and returns InternalError with the count stored; the file
/// stays valid. Use FLAC (or several files) for longer recordings.
class IAudioFileWriter {
public:
  virtual ~IAudioFileWriter() = default;

  /// Create/overwrite the target file and write its header.
  ///
  /// @param file_path Destination path (parent directory must exist)
  /// @param config Container format, sample rate, channels, sample encoding
  /// @return SessionGraphError::OK on success;
  ///         InvalidParameter for a bad config (e.g. FLAC + Float32,
  ///         zero channels/rate); NotSupported for unsupported containers;
  ///         InternalError when the file cannot be created.
  virtual SessionGraphError open(const std::string& file_path,
                                 const AudioFileWriterConfig& config) = 0;

  /// Append interleaved float32 frames.
  ///
  /// Samples are expected in [-1.0, 1.0]; integer encodings saturate beyond that
  /// (out-of-range floats never wrap) and encode NaN as zero. Float32 stores the
  /// input bits unchanged.
  ///
  /// @param buffer Interleaved samples (num_frames * num_channels floats)
  /// @param num_frames Number of sample frames to write
  /// @return Result containing frames actually written, or an error
  virtual Result<size_t> writeSamples(const float* buffer, size_t num_frames) = 0;

  /// Finalize the file (flush + header fixup) and release resources.
  ///
  /// @return SessionGraphError::OK on success (also when already closed)
  virtual SessionGraphError close() = 0;

  /// Total frames written since open().
  virtual int64_t getFramesWritten() const = 0;

  /// True while a file is open for writing.
  virtual bool isOpen() const = 0;

  /// Metadata describing the file being written (format, rate, channels,
  /// frames written so far). Valid while open and after close().
  virtual AudioFileMetadata metadata() const = 0;
};

/// Create an audio file writer instance (WAV/AIFF/FLAC). Never returns nullptr.
ORPHEUS_API std::unique_ptr<IAudioFileWriter> createAudioFileWriter();

} // namespace orpheus
