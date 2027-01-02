// SPDX-License-Identifier: MIT
#include "decoding_audio_file_reader.h"

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/media_integrity.h>

#include <algorithm>
#include <vector>

namespace orpheus {
namespace {

std::atomic<uint64_t> g_readerOpens{0};
std::atomic<uint64_t> g_readerHashes{0};

} // namespace

namespace audio_io {

ReaderOpenCounts readerOpenCountsForTesting() noexcept {
  return {g_readerOpens.load(std::memory_order_relaxed),
          g_readerHashes.load(std::memory_order_relaxed)};
}

Result<AudioFileMetadata> openAudioDecoder(const std::string& file_path, DecoderOpenMode mode,
                                           std::unique_ptr<IAudioDecoder>& decoder) {
  decoder.reset();
  Result<AudioFileMetadata> result;
  auto stream = std::make_unique<AudioFileStream>();
  std::string reason;
  if (stream->open(file_path, &reason) != FileOpenStatus::OK) {
    result.error = SessionGraphError::InternalError;
    result.errorMessage = kOpenFailedPrefix + reason;
    return result;
  }

  stream->setBase(id3v2TagsSize(*stream));
  std::vector<uint8_t> head(
      static_cast<size_t>(std::min<uint64_t>(stream->size(), kAudioSniffBytes)));
  const size_t head_size = stream->readAt(0, head.data(), head.size());
  if (stream->hadReadError()) {
    result.error = SessionGraphError::InternalError;
    result.errorMessage = std::string(kOpenFailedPrefix) + "read error";
    return result;
  }

  const AudioDecoderEntry* entry = findAudioDecoder(head.data(), head_size);
  if (entry == nullptr) {
    result.error = SessionGraphError::InternalError;
    result.errorMessage = std::string(kOpenFailedPrefix) + "unrecognised audio format";
    return result;
  }
  if (entry->create == nullptr) {
    result.error = SessionGraphError::NotSupported;
    result.errorMessage = std::string(kUnsupportedPrefix) + entry->name;
    return result;
  }

  std::unique_ptr<IAudioDecoder> candidate = entry->create();
  result = candidate->open(std::move(stream), mode);
  if (!result.isOk()) {
    return result;
  }
  const AudioFileMetadata& metadata = result.value;
  if (metadata.duration_samples <= 0 || metadata.sample_rate == 0 || metadata.num_channels == 0) {
    candidate->close();
    result.value = AudioFileMetadata{};
    result.error = SessionGraphError::InvalidParameter;
    result.errorMessage = kInvalidFormatMessage;
    return result;
  }
  decoder = std::move(candidate);
  return result;
}

} // namespace audio_io

DecodingAudioFileReader::~DecodingAudioFileReader() {
  close();
}

Result<AudioFileMetadata> DecodingAudioFileReader::open(const std::string& file_path) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_decoder) {
    m_decoder->close();
    m_decoder.reset();
  }
  m_is_open.store(false, std::memory_order_release);
  m_current_position.store(0, std::memory_order_release);

  g_readerOpens.fetch_add(1, std::memory_order_relaxed);
  Result<AudioFileMetadata> result =
      audio_io::openAudioDecoder(file_path, audio_io::DecoderOpenMode::Read, m_decoder);
  if (!result.isOk()) {
    return result;
  }
  // A hash failure leaves the field empty without failing the open.
  g_readerHashes.fetch_add(1, std::memory_order_relaxed);
  const FileHashResult hash = sha256File(file_path);
  result.value.file_hash_sha256 = hash.isOK() ? hash.digestHex : std::string{};
  m_metadata = result.value;
  m_is_open.store(true, std::memory_order_release);
  return result;
}

Result<size_t> DecodingAudioFileReader::readSamples(float* buffer, size_t num_samples) {
  // No lock: the media worker reads while control threads only query the
  // position. open/seek/close must not run concurrently with this call.
  Result<size_t> result;
  result.value = 0;
  if (!m_is_open.load(std::memory_order_acquire) || !m_decoder) {
    result.error = SessionGraphError::NotReady;
    result.errorMessage = "File not open";
    return result;
  }
  if (num_samples == 0) {
    return result;
  }
  if (buffer == nullptr) {
    result.error = SessionGraphError::InvalidParameter;
    result.errorMessage = "readSamples: null buffer";
    return result;
  }
  result = m_decoder->readFrames(buffer, num_samples);
  if (!result.isOk()) {
    return result;
  }
  const int64_t position =
      m_current_position.load(std::memory_order_relaxed) + static_cast<int64_t>(result.value);
  m_current_position.store(position, std::memory_order_release);
  return result;
}

Result<size_t> DecodingAudioFileReader::readSamplesEndingAt(int64_t end_sample, float* buffer,
                                                            size_t num_frames) {
  // Reads [end_sample - num_frames + 1, end_sample] in forward order and
  // restores the prior read position. Locked like seek/open/close.
  Result<size_t> result;
  result.value = 0;
  if (buffer == nullptr) {
    result.error = SessionGraphError::InvalidParameter;
    result.errorMessage = "readSamplesEndingAt: null buffer";
    return result;
  }

  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_decoder) {
    result.error = SessionGraphError::NotReady;
    result.errorMessage = "readSamplesEndingAt: file not open";
    return result;
  }
  if (num_frames == 0 || end_sample < 0) {
    return result;
  }

  const int64_t requested_start = end_sample - static_cast<int64_t>(num_frames) + 1;
  const int64_t start = requested_start < 0 ? 0 : requested_start;
  const size_t in_range = static_cast<size_t>(end_sample - start + 1);
  const int64_t prior_position = m_current_position.load(std::memory_order_relaxed);

  if (start > m_metadata.duration_samples || m_decoder->seekFrame(start) != SessionGraphError::OK) {
    m_decoder->seekFrame(prior_position);
    result.error = SessionGraphError::InternalError;
    result.errorMessage = "readSamplesEndingAt: seek failed";
    return result;
  }

  const Result<size_t> read = m_decoder->readFrames(buffer, in_range);
  m_decoder->seekFrame(prior_position);
  m_current_position.store(prior_position, std::memory_order_release);
  if (!read.isOk()) {
    result.error = read.error;
    result.errorMessage = "readSamplesEndingAt: " + read.errorMessage;
    return result;
  }
  result.value = read.value;
  return result;
}

SessionGraphError DecodingAudioFileReader::seek(int64_t sample_position) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_decoder) {
    return SessionGraphError::NotReady;
  }
  if (sample_position < 0) {
    sample_position = 0;
  }
  if (sample_position > m_metadata.duration_samples) {
    sample_position = m_metadata.duration_samples;
  }
  const SessionGraphError error = m_decoder->seekFrame(sample_position);
  if (error != SessionGraphError::OK) {
    return error;
  }
  m_current_position.store(sample_position, std::memory_order_release);
  return SessionGraphError::OK;
}

void DecodingAudioFileReader::close() {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_decoder) {
    m_decoder->close();
    m_decoder.reset();
  }
  m_is_open.store(false, std::memory_order_release);
  m_current_position.store(0, std::memory_order_release);
}

int64_t DecodingAudioFileReader::getCurrentPosition() const {
  return m_current_position.load(std::memory_order_acquire);
}

bool DecodingAudioFileReader::isOpen() const {
  return m_is_open.load(std::memory_order_acquire);
}

std::unique_ptr<IAudioFileReader> createAudioFileReader() {
  return std::make_unique<DecodingAudioFileReader>();
}

Result<AudioFileMetadata> probeAudioFile(const std::string& file_path) {
  Result<AudioFileMetadata> result{};
  if (file_path.empty()) {
    result.error = SessionGraphError::InvalidParameter;
    result.errorMessage = "Audio file path must not be empty";
    return result;
  }
  std::unique_ptr<audio_io::IAudioDecoder> decoder;
  result = audio_io::openAudioDecoder(file_path, audio_io::DecoderOpenMode::Probe, decoder);
  if (decoder) {
    decoder->close();
  }
  return result;
}

} // namespace orpheus
