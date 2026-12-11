// SPDX-License-Identifier: MIT
#pragma once

#include "flac_encoder.h"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <orpheus/audio_file_writer.h>
#include <string>
#include <vector>

namespace orpheus {

/// First-party WAV / AIFF / FLAC writer behind createAudioFileWriter(). It has no
/// third-party dependency.
///
/// Thread safety matches IAudioFileWriter: open/write/close are serialized by a
/// mutex, the queries are lock-free reads of atomics (metadata() takes the mutex).
///
/// Container size limits: the 32-bit size fields of WAV and AIFF end the file
/// at 4 GiB. A write that would pass that limit stores the whole frames that
/// still fit and returns InternalError with the count it stored; the file stays
/// valid and readable. `max_data_bytes` lowers the PCM payload limit (tests use
/// it to reach the refusal without writing gigabytes).
class AudioFileWriter final : public IAudioFileWriter {
public:
  explicit AudioFileWriter(uint64_t max_data_bytes = UINT64_MAX);
  ~AudioFileWriter() override;

  SessionGraphError open(const std::string& file_path,
                         const AudioFileWriterConfig& config) override;
  Result<size_t> writeSamples(const float* buffer, size_t num_frames) override;
  SessionGraphError close() override;
  int64_t getFramesWritten() const override;
  bool isOpen() const override;
  AudioFileMetadata metadata() const override;

private:
  SessionGraphError closeLocked();
  bool writeBytes(const uint8_t* data, size_t size);
  bool rewriteHeader();
  size_t writePcm(const float* buffer, size_t frames);
  size_t writeFlac(const float* buffer, size_t frames);

  const uint64_t m_max_data_bytes;
  mutable std::mutex m_mutex;
  std::ofstream m_stream;
  AudioFileMetadata m_metadata;
  AudioFileWriterConfig m_config;
  bool m_stream_open = false;
  bool m_failed = false;
  uint32_t m_block_align = 0; // bytes per PCM frame
  uint64_t m_max_frames = 0;
  std::vector<uint8_t> m_stage; // converted PCM awaiting write
  FlacEncoder m_flac;
  std::atomic<int64_t> m_frames_written{0};
  std::atomic<bool> m_is_open{false};
};

} // namespace orpheus
