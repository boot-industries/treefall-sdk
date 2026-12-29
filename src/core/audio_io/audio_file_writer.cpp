// SPDX-License-Identifier: MIT
#include "audio_file_writer.h"

#include "audio_file_write_limits.h"
#include "pcm_sample_convert.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <memory>
#include <orpheus/audio_file_capabilities.h>

namespace orpheus {

namespace {

constexpr uint64_t kRiffSizeLimit = 0xFFFFFFFFull;
constexpr size_t kStageBytes = 64 * 1024;

uint32_t bytesPerSample(AudioSampleFormat format) noexcept {
  switch (format) {
  case AudioSampleFormat::Int16:
    return 2;
  case AudioSampleFormat::Int24:
    return 3;
  case AudioSampleFormat::Float32:
    return 4;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Header assembly
// ---------------------------------------------------------------------------

class HeaderBuilder {
public:
  explicit HeaderBuilder(size_t reserve) {
    m_bytes.reserve(reserve);
  }
  void tag(const char (&id)[5]) {
    m_bytes.insert(m_bytes.end(), id, id + 4);
  }
  void u8(uint8_t value) {
    m_bytes.push_back(value);
  }
  void zeros(size_t count) {
    m_bytes.insert(m_bytes.end(), count, uint8_t{0});
  }
  void le16(uint32_t value) {
    for (unsigned i = 0; i < 2; ++i)
      m_bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
  }
  void le32(uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
      m_bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
  }
  void be16(uint32_t value) {
    for (unsigned i = 2; i > 0; --i)
      m_bytes.push_back(static_cast<uint8_t>(value >> (8 * (i - 1))));
  }
  void be32(uint32_t value) {
    for (unsigned i = 4; i > 0; --i)
      m_bytes.push_back(static_cast<uint8_t>(value >> (8 * (i - 1))));
  }
  void be64(uint64_t value) {
    for (unsigned i = 8; i > 0; --i)
      m_bytes.push_back(static_cast<uint8_t>(value >> (8 * (i - 1))));
  }
  /// IEEE 754 80-bit extended precision (AIFF COMM sample rate) of a positive integer.
  void extended80(uint32_t value) {
    const unsigned top = static_cast<unsigned>(std::bit_width(value)) - 1u;
    be16(16383u + top);
    be64(uint64_t{value} << (63u - top));
  }
  std::vector<uint8_t> take() {
    return std::move(m_bytes);
  }

private:
  std::vector<uint8_t> m_bytes;
};

/// RIFF/WAVE: PCM (tag 1) or IEEE float (tag 3). Float files carry the `fact`
/// chunk and a zero `PAD ` chunk of 8 + 8 * channels bytes (the space a PEAK
/// chunk would take) ahead of `data`, with no timestamp or other volatile bytes.
size_t wavHeaderSize(const AudioFileWriterConfig& config) noexcept {
  const bool is_float = config.sample_format == AudioSampleFormat::Float32;
  return is_float ? 72u + 8u * size_t{config.num_channels} : 44u;
}

std::vector<uint8_t> buildWavHeader(const AudioFileWriterConfig& config, uint64_t frames,
                                    uint64_t data_bytes) {
  const bool is_float = config.sample_format == AudioSampleFormat::Float32;
  const uint32_t sample_bytes = bytesPerSample(config.sample_format);
  const uint32_t block_align = sample_bytes * config.num_channels;
  const size_t header_size = wavHeaderSize(config);
  const uint64_t riff_size = header_size + data_bytes + (data_bytes & 1u) - 8u;

  HeaderBuilder h(header_size);
  h.tag("RIFF");
  h.le32(static_cast<uint32_t>(riff_size));
  h.tag("WAVE");
  h.tag("fmt ");
  h.le32(16);
  h.le16(is_float ? 3u : 1u);
  h.le16(config.num_channels);
  h.le32(config.sample_rate);
  h.le32(static_cast<uint32_t>(uint64_t{config.sample_rate} * block_align));
  h.le16(block_align);
  h.le16(sample_bytes * 8u);
  if (is_float) {
    h.tag("fact");
    h.le32(4);
    h.le32(static_cast<uint32_t>(frames));
    h.tag("PAD ");
    const uint32_t pad = 8u + 8u * config.num_channels;
    h.le32(pad);
    h.zeros(pad);
  }
  h.tag("data");
  h.le32(static_cast<uint32_t>(data_bytes));
  return h.take();
}

/// AIFF (16/24-bit PCM) or AIFF-C with `FL32` (float, the spelling libsndfile writes). As
/// libsndfile writes them, the SSND size counts the pad byte of an odd-length payload.
size_t aiffHeaderSize(const AudioFileWriterConfig& config) noexcept {
  return config.sample_format == AudioSampleFormat::Float32 ? 72u : 54u;
}

std::vector<uint8_t> buildAiffHeader(const AudioFileWriterConfig& config, uint64_t frames,
                                     uint64_t data_bytes) {
  const bool is_float = config.sample_format == AudioSampleFormat::Float32;
  const size_t header_size = aiffHeaderSize(config);
  const uint64_t padded = data_bytes + (data_bytes & 1u);
  const uint64_t form_size = header_size + padded - 8u;

  HeaderBuilder h(header_size);
  h.tag("FORM");
  h.be32(static_cast<uint32_t>(form_size));
  h.tag(is_float ? "AIFC" : "AIFF");
  if (is_float) {
    h.tag("FVER");
    h.be32(4);
    h.be32(0xA2805140u); // AIFF-C version 1
  }
  h.tag("COMM");
  h.be32(is_float ? 24u : 18u);
  h.be16(config.num_channels);
  h.be32(static_cast<uint32_t>(frames));
  h.be16(bytesPerSample(config.sample_format) * 8u);
  h.extended80(config.sample_rate);
  if (is_float) {
    h.tag("FL32");
    h.u8(0); // empty Pascal string and its pad byte
    h.u8(0);
  }
  h.tag("SSND");
  h.be32(static_cast<uint32_t>(padded + 8u));
  h.be32(0); // offset
  h.be32(0); // block size
  return h.take();
}

// ---------------------------------------------------------------------------
// PCM conversion
// ---------------------------------------------------------------------------

/// Store the low `Width` bytes of `value` in the container's byte order.
template <bool BigEndian, unsigned Width> void storeSample(uint8_t* out, uint32_t value) noexcept {
  for (unsigned i = 0; i < Width; ++i) {
    unsigned shift;
    if constexpr (BigEndian)
      shift = 8u * (Width - 1u - i);
    else
      shift = 8u * i;
    out[i] = static_cast<uint8_t>(value >> shift);
  }
}

template <bool BigEndian>
void convertPcm(AudioSampleFormat format, const float* src, size_t count, uint8_t* dst) noexcept {
  switch (format) {
  case AudioSampleFormat::Int16:
    for (size_t i = 0; i < count; ++i, dst += 2)
      storeSample<BigEndian, 2>(dst, static_cast<uint16_t>(pcmToInt16(src[i])));
    break;
  case AudioSampleFormat::Int24:
    for (size_t i = 0; i < count; ++i, dst += 3)
      storeSample<BigEndian, 3>(dst, static_cast<uint32_t>(pcmToInt24(src[i])));
    break;
  case AudioSampleFormat::Float32:
    for (size_t i = 0; i < count; ++i, dst += 4)
      storeSample<BigEndian, 4>(dst, std::bit_cast<uint32_t>(src[i]));
    break;
  }
}

std::filesystem::path pathFromUtf8(const std::string& utf8) {
  return std::filesystem::path(
      std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

} // namespace

AudioFileWriter::AudioFileWriter(uint64_t max_data_bytes) : m_max_data_bytes(max_data_bytes) {}

AudioFileWriter::~AudioFileWriter() {
  close();
}

bool AudioFileWriter::writeBytes(const uint8_t* data, size_t size) {
  m_stream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  if (!m_stream.good())
    m_failed = true;
  return !m_failed;
}

bool AudioFileWriter::rewriteHeader() {
  std::vector<uint8_t> pcm_header;
  const uint8_t* header = nullptr;
  size_t header_size = 0;
  std::array<uint8_t, FlacEncoder::kStreamHeaderSize> flac_header{};
  if (m_config.format == AudioFileFormat::FLAC) {
    flac_header = m_flac.streamHeader();
    header = flac_header.data();
    header_size = flac_header.size();
  } else {
    const uint64_t frames = static_cast<uint64_t>(m_frames_written.load(std::memory_order_acquire));
    const uint64_t data_bytes = frames * m_block_align;
    pcm_header = m_config.format == AudioFileFormat::WAV
                     ? buildWavHeader(m_config, frames, data_bytes)
                     : buildAiffHeader(m_config, frames, data_bytes);
    header = pcm_header.data();
    header_size = pcm_header.size();
  }
  m_stream.seekp(0);
  return m_stream.good() && writeBytes(header, header_size);
}

SessionGraphError AudioFileWriter::open(const std::string& file_path,
                                        const AudioFileWriterConfig& config) {
  std::lock_guard<std::mutex> lock(m_mutex);

  // Close any previously open file first.
  closeLocked();
  if (file_path.empty())
    return SessionGraphError::InvalidParameter;
  const auto preflight = preflightAudioFileWrite(config);
  if (preflight != SessionGraphError::OK)
    return preflight;

  const bool is_flac = config.format == AudioFileFormat::FLAC;
  std::vector<uint8_t> header;
  std::array<uint8_t, FlacEncoder::kStreamHeaderSize> flac_header{};
  size_t header_size = 0;
  if (is_flac) {
    if (!m_flac.configure(config.sample_rate, config.num_channels,
                          static_cast<uint8_t>(bytesPerSample(config.sample_format) * 8u))) {
      return SessionGraphError::InvalidParameter;
    }
    m_block_align = 0;
    m_max_frames = FlacEncoder::kMaxTotalSamples;
    flac_header = m_flac.streamHeader();
    header_size = flac_header.size();
  } else {
    m_block_align = bytesPerSample(config.sample_format) * config.num_channels;
    const bool is_wav = config.format == AudioFileFormat::WAV;
    header = is_wav ? buildWavHeader(config, 0, 0) : buildAiffHeader(config, 0, 0);
    header_size = header.size();
    // The container sizes (RIFF size / FORM size) are 32-bit and include the
    // header and the pad byte of an odd payload.
    const uint64_t container_limit = kRiffSizeLimit - (header_size - 8u) - 1u;
    m_max_frames = std::min(m_max_data_bytes, container_limit) / m_block_align;
    const size_t chunk_frames = std::max<size_t>(1, kStageBytes / m_block_align);
    m_stage.assign(chunk_frames * m_block_align, 0);
  }

  try {
    m_stream.clear();
    m_stream.open(pathFromUtf8(file_path), std::ios::binary | std::ios::out | std::ios::trunc);
  } catch (const std::exception&) {
    return SessionGraphError::InternalError;
  }
  if (!m_stream.is_open())
    return SessionGraphError::InternalError;
  m_stream_open = true;
  m_failed = false;
  m_config = config;

  const bool header_ok = is_flac ? writeBytes(flac_header.data(), flac_header.size())
                                 : writeBytes(header.data(), header.size());
  if (!header_ok) {
    m_stream.close();
    m_stream_open = false;
    return SessionGraphError::InternalError;
  }

  m_frames_written.store(0, std::memory_order_release);
  m_metadata = AudioFileMetadata{};
  m_metadata.format = config.format;
  m_metadata.sample_rate = config.sample_rate;
  m_metadata.num_channels = config.num_channels;
  m_metadata.duration_samples = 0;
  switch (config.sample_format) {
  case AudioSampleFormat::Int16:
    m_metadata.bit_depth = 16;
    m_metadata.codec = "PCM";
    break;
  case AudioSampleFormat::Int24:
    m_metadata.bit_depth = 24;
    m_metadata.codec = "PCM";
    break;
  case AudioSampleFormat::Float32:
    m_metadata.bit_depth = 32;
    m_metadata.codec = "Float";
    break;
  }
  if (is_flac)
    m_metadata.codec = "FLAC";

  m_is_open.store(true, std::memory_order_release);
  return SessionGraphError::OK;
}

size_t AudioFileWriter::writePcm(const float* buffer, size_t frames) {
  const bool big_endian = m_config.format == AudioFileFormat::AIFF;
  const size_t chunk_frames = m_stage.size() / m_block_align;
  size_t done = 0;
  while (done < frames) {
    const size_t n = std::min(chunk_frames, frames - done);
    const float* src = buffer + done * m_config.num_channels;
    const size_t samples = n * m_config.num_channels;
    if (big_endian)
      convertPcm<true>(m_config.sample_format, src, samples, m_stage.data());
    else
      convertPcm<false>(m_config.sample_format, src, samples, m_stage.data());
    if (!writeBytes(m_stage.data(), n * m_block_align))
      break;
    done += n;
  }
  return done;
}

size_t AudioFileWriter::writeFlac(const float* buffer, size_t frames) {
  size_t done = 0;
  while (done < frames) {
    const size_t taken = m_flac.append(buffer + done * m_config.num_channels, frames - done);
    done += taken;
    if (m_flac.blockFull()) {
      const auto block = m_flac.encodeBlock();
      if (!writeBytes(block.data(), block.size()))
        return done - taken;
    }
  }
  return done;
}

Result<size_t> AudioFileWriter::writeSamples(const float* buffer, size_t num_frames) {
  std::lock_guard<std::mutex> lock(m_mutex);

  Result<size_t> result;
  if (!m_stream_open || !m_is_open.load(std::memory_order_acquire)) {
    result.error = SessionGraphError::NotReady;
    result.errorMessage = "Writer is not open";
    result.value = 0;
    return result;
  }
  if (buffer == nullptr && num_frames > 0) {
    result.error = SessionGraphError::InvalidParameter;
    result.errorMessage = "Null buffer";
    result.value = 0;
    return result;
  }

  const uint64_t current = static_cast<uint64_t>(m_frames_written.load(std::memory_order_acquire));
  const uint64_t room = m_max_frames - std::min(m_max_frames, current);
  const size_t wanted = static_cast<size_t>(std::min<uint64_t>(num_frames, room));
  const size_t stored = m_config.format == AudioFileFormat::FLAC ? writeFlac(buffer, wanted)
                                                                 : writePcm(buffer, wanted);
  const int64_t total =
      m_frames_written.fetch_add(static_cast<int64_t>(stored), std::memory_order_acq_rel) +
      static_cast<int64_t>(stored);
  m_metadata.duration_samples = total;
  result.value = stored;

  if (stored < num_frames) {
    result.error = SessionGraphError::InternalError;
    result.errorMessage = m_failed ? "Short write: stream error"
                                   : "Short write: the container's 32-bit size limit was reached";
    return result;
  }
  result.error = SessionGraphError::OK;
  return result;
}

SessionGraphError AudioFileWriter::closeLocked() {
  if (!m_stream_open)
    return SessionGraphError::OK; // Already closed — idempotent

  // Finish the stream, fix up the header with the final sizes and release the
  // file. This flushes buffered bytes to the OS; it deliberately does NOT fsync.
  // Durability ordering is host policy — hosts with an explicit fsync discipline
  // (for example a commit marker written after the data) fsync at their own
  // commit points. An unconditional sync here put a multi-millisecond blocking
  // fsync inside every close, which hosts cannot opt out of and which broke the
  // sub-millisecond transport transition bound when close() sat on a
  // record-stop path.
  bool ok = !m_failed;
  if (ok) {
    if (m_config.format == AudioFileFormat::FLAC) {
      if (m_flac.hasPending()) {
        const auto block = m_flac.encodeBlock();
        ok = writeBytes(block.data(), block.size());
      }
    } else {
      const uint64_t frames =
          static_cast<uint64_t>(m_frames_written.load(std::memory_order_acquire));
      if (((frames * m_block_align) & 1u) != 0) {
        const uint8_t pad = 0;
        ok = writeBytes(&pad, 1);
      }
    }
  }
  if (ok)
    ok = rewriteHeader();
  m_stream.close();
  ok = ok && !m_stream.fail();
  m_stream_open = false;
  m_is_open.store(false, std::memory_order_release);
  return ok ? SessionGraphError::OK : SessionGraphError::InternalError;
}

SessionGraphError AudioFileWriter::close() {
  std::lock_guard<std::mutex> lock(m_mutex);
  return closeLocked();
}

int64_t AudioFileWriter::getFramesWritten() const {
  return m_frames_written.load(std::memory_order_acquire);
}

bool AudioFileWriter::isOpen() const {
  return m_is_open.load(std::memory_order_acquire);
}

AudioFileMetadata AudioFileWriter::metadata() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  AudioFileMetadata meta = m_metadata;
  meta.duration_samples = m_frames_written.load(std::memory_order_acquire);
  return meta;
}

std::unique_ptr<IAudioFileWriter> createAudioFileWriter() {
  return std::make_unique<AudioFileWriter>();
}

} // namespace orpheus
