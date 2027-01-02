// SPDX-License-Identifier: MIT
#pragma once

#include "decoders/audio_decoder.h"

#include <orpheus/audio_file_reader.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace orpheus {

/// The SDK's only IAudioFileReader over files: picks a decoder by content,
/// owns the read position, the SHA-256 and the locking rules.
///
/// open, seek, close and readSamplesEndingAt take the reader's mutex.
/// readSamples takes no lock and must not run concurrently with them; with an
/// in-SDK decoder it does not allocate either.
class DecodingAudioFileReader final : public IAudioFileReader {
public:
  DecodingAudioFileReader() = default;
  ~DecodingAudioFileReader() override;

  Result<AudioFileMetadata> open(const std::string& file_path) override;
  Result<size_t> readSamples(float* buffer, size_t num_samples) override;
  Result<size_t> readSamplesEndingAt(int64_t end_sample, float* buffer, size_t num_frames) override;
  SessionGraphError seek(int64_t sample_position) override;
  void close() override;
  int64_t getCurrentPosition() const override;
  bool isOpen() const override;

private:
  std::unique_ptr<audio_io::IAudioDecoder> m_decoder;
  AudioFileMetadata m_metadata{};
  mutable std::mutex m_mutex;
  std::atomic<int64_t> m_current_position{0};
  std::atomic<bool> m_is_open{false};
};

namespace audio_io {

/// Opens `file_path` with the decoder its content selects. Shared by the reader
/// and probeAudioFile so both report the same metadata. `decoder` receives the
/// open decoder on success.
Result<AudioFileMetadata> openAudioDecoder(const std::string& file_path, DecoderOpenMode mode,
                                           std::unique_ptr<IAudioDecoder>& decoder);

/// Test seam: DecodingAudioFileReader opens and whole-file hashes in this process so far.
struct ReaderOpenCounts {
  uint64_t opens{0};
  uint64_t hashes{0};
};
ReaderOpenCounts readerOpenCountsForTesting() noexcept;

} // namespace audio_io
} // namespace orpheus
