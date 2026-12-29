// SPDX-License-Identifier: MIT
// WAV (RIFF, RF64, BW64, WAVE_FORMAT_EXTENSIBLE) and AIFF/AIFF-C over dr_wav.
//
// Metadata follows the codec table the reader has always reported: 16, 24 and
// 32-bit integer PCM and 32-bit float get a name and a depth, everything else
// (8-bit, float64, A-law, mu-law, ADPCM) is "UNKNOWN" with depth 0. Frame
// counts come from the data chunk (clamped to the file), as libsndfile counted
// them, not from the AIFF COMM frame count.
#include "dr_libs_config.h"
#include "lossless_decoders.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace orpheus::audio_io {
namespace {

bool fourccAt(const uint8_t* data, size_t offset, const char (&tag)[5]) noexcept {
  return std::memcmp(data + offset, tag, 4) == 0;
}

uint32_t readBigEndian32(const uint8_t* data) noexcept {
  return (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
         (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
}

struct AiffChunks {
  uint64_t sound_position = 0;       ///< First sample byte, relative to the stream base
  uint64_t sound_bytes = 0;          ///< Bytes the SSND chunk declares for samples
  uint64_t compression_position = 0; ///< AIFF-C compression type in COMM (0: none)
  uint64_t rate_position = 0;        ///< The COMM sample rate (0: no COMM seen)
  bool has_sound = false;
};

// The first SSND chunk and the COMM compression type. dr_wav takes the COMM
// frame count and the SSND size including its 8-byte offset/block-size prefix,
// so neither is used for the length.
AiffChunks scanAiffChunks(AudioFileStream& stream) noexcept {
  AiffChunks found;
  uint64_t position = 12;
  while (position + 8 <= stream.size()) {
    uint8_t header[8];
    if (stream.readAt(position, header, sizeof(header)) != sizeof(header)) {
      break;
    }
    const uint64_t size = readBigEndian32(header + 4);
    if (fourccAt(header, 0, "COMM") && found.rate_position == 0 && size >= 18) {
      found.rate_position = position + 8 + 8;
      found.compression_position = size >= 24 ? position + 8 + 18 : 0;
    } else if (fourccAt(header, 0, "SSND")) {
      uint8_t prefix[8];
      if (stream.readAt(position + 8, prefix, sizeof(prefix)) != sizeof(prefix)) {
        break;
      }
      const uint64_t offset = readBigEndian32(prefix);
      found.sound_position = position + 16 + offset;
      found.sound_bytes = size >= 8 + offset ? size - 8 - offset : 0;
      found.has_sound = true;
      break;
    }
    position += 8 + size + (size & 1);
  }
  return found;
}

// What dr_wav reads through its callbacks. A few header fields that dr_wav is
// stricter about than the files in circulation are presented in a form it
// accepts: a BW64 magic reads as RF64, an RF64 size is -1, an AIFF form size
// below its minimum is the maximum, and the QuickTime/Mac PCM compression
// types `twos`, `in24` and `in32` read as `NONE` (big-endian PCM). A sample rate of
// exactly 1 Hz reads as 2 Hz, which dr_wav can represent, and is restored afterwards.
struct HeaderIo {
  AudioFileStream* stream = nullptr;
  uint64_t compression_position = 0;
  uint64_t rate_position = 0;
  bool rate_is_one = false;
  bool rf64 = false;
  bool aiff = false;
};

size_t onRead(void* user, void* destination, size_t bytes) {
  auto* io = static_cast<HeaderIo*>(user);
  const uint64_t start = io->stream->tell();
  const size_t count = io->stream->read(destination, bytes);
  auto* data = static_cast<uint8_t*>(destination);
  if (start == 0 && count >= 4) {
    if (std::memcmp(data, "BW64", 4) == 0) {
      std::memcpy(data, "RF64", 4);
    }
    io->rf64 = std::memcmp(data, "RF64", 4) == 0;
    io->aiff = std::memcmp(data, "FORM", 4) == 0;
  } else if (start <= 4 && start + count >= 8 && (io->rf64 || io->aiff)) {
    uint8_t* size = data + (4 - start);
    if (io->rf64) {
      std::memset(size, 0xFF, 4);
    } else if (readBigEndian32(size) < 18) {
      static constexpr uint8_t kMaximum[4] = {0x7F, 0xFF, 0xFF, 0xFF};
      std::memcpy(size, kMaximum, 4);
    }
  }
  if (io->compression_position != 0 && count >= 4) {
    uint8_t* type = data;
    const uint64_t offset = io->compression_position - start;
    if (io->compression_position >= start && offset + 4 <= count) {
      type += offset;
      if (std::memcmp(type, "twos", 4) == 0 || std::memcmp(type, "in24", 4) == 0 ||
          std::memcmp(type, "in32", 4) == 0) {
        std::memcpy(type, "NONE", 4);
      }
    }
  }
  if (io->rate_position != 0 && io->rate_position >= start &&
      io->rate_position - start + 10 <= count) {
    uint8_t* rate = data + (io->rate_position - start);
    static constexpr uint8_t kOneHertz[10] = {0x3F, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0};
    if (std::memcmp(rate, kOneHertz, sizeof(kOneHertz)) == 0) {
      rate[0] = 0x40;
      rate[1] = 0x00;
      io->rate_is_one = true;
    }
  }
  return count;
}

// Seeks past the end fail: a chunk size claiming gigabytes would otherwise
// keep dr_wav seeking in 2 GiB steps for minutes.
drwav_bool32 onSeek(void* user, int offset, drwav_seek_origin origin) {
  AudioFileStream* stream = static_cast<HeaderIo*>(user)->stream;
  const uint64_t anchor = origin == DRWAV_SEEK_SET   ? 0
                          : origin == DRWAV_SEEK_CUR ? stream->tell()
                                                     : stream->size();
  if (offset > 0 && anchor + static_cast<uint64_t>(offset) > stream->size()) {
    return DRWAV_FALSE;
  }
  const AudioFileStream::Origin from = origin == DRWAV_SEEK_SET   ? AudioFileStream::Origin::Begin
                                       : origin == DRWAV_SEEK_CUR ? AudioFileStream::Origin::Current
                                                                  : AudioFileStream::Origin::End;
  return stream->seek(static_cast<int64_t>(offset), from) ? DRWAV_TRUE : DRWAV_FALSE;
}

drwav_bool32 onTell(void* user, drwav_int64* cursor) {
  *cursor = static_cast<drwav_int64>(static_cast<HeaderIo*>(user)->stream->tell());
  return DRWAV_TRUE;
}

class WavAiffDecoder final : public IAudioDecoder {
public:
  ~WavAiffDecoder() override {
    close();
  }

  Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                 DecoderOpenMode) override {
    close();
    stream_ = std::move(stream);
    io_ = HeaderIo{};
    io_.stream = stream_.get();
    uint8_t magic[4] = {};
    if (stream_->readAt(0, magic, sizeof(magic)) == sizeof(magic) &&
        std::memcmp(magic, "FORM", 4) == 0) {
      const AiffChunks chunks = scanAiffChunks(*stream_);
      io_.compression_position = chunks.compression_position;
      io_.rate_position = chunks.rate_position;
    }
    if (drwav_init_ex(&wav_, onRead, onSeek, onTell, nullptr, &io_, nullptr, 0, nullptr) ==
        DRWAV_FALSE) {
      stream_.reset();
      return failure("not a readable WAV or AIFF file");
    }
    initialised_ = true;

    const bool aiff = wav_.container == drwav_container_aiff;
    if (io_.rate_is_one) {
      wav_.sampleRate = 1;
      wav_.fmt.sampleRate = 1;
    }
    const char* refusal = layoutRefusal();
    if (refusal != nullptr) {
      close();
      return failure(refusal);
    }
    if (aiff && !correctAiffLength()) {
      close();
      return failure("AIFF sample data not found");
    }
    if (compressed() && !countAdpcmFrames()) {
      close();
      return failure("unsupported ADPCM block layout");
    }

    Result<AudioFileMetadata> result;
    AudioFileMetadata& metadata = result.value;
    metadata.format = aiff ? AudioFileFormat::AIFF : AudioFileFormat::WAV;
    metadata.sample_rate = wav_.sampleRate;
    metadata.num_channels = wav_.channels;
    metadata.duration_samples = static_cast<int64_t>(std::min<drwav_uint64>(
        wav_.totalPCMFrameCount, static_cast<drwav_uint64>(std::numeric_limits<int64_t>::max())));
    describeSamples(metadata);
    result.error = SessionGraphError::OK;
    return result;
  }

  Result<size_t> readFrames(float* out, size_t frames) override {
    Result<size_t> result;
    result.value = 0;
    if (!initialised_ || frames == 0) {
      return result;
    }
    result.value = static_cast<size_t>(drwav_read_pcm_frames_f32(&wav_, frames, out));
    return result;
  }

  SessionGraphError seekFrame(int64_t frame) override {
    if (!initialised_ || frame < 0) {
      return SessionGraphError::InvalidParameter;
    }
    return drwav_seek_to_pcm_frame(&wav_, static_cast<drwav_uint64>(frame)) == DRWAV_TRUE
               ? SessionGraphError::OK
               : SessionGraphError::InternalError;
  }

  void close() noexcept override {
    if (initialised_) {
      drwav_uninit(&wav_);
      initialised_ = false;
    }
    stream_.reset();
  }

private:
  static Result<AudioFileMetadata> failure(const char* reason) {
    Result<AudioFileMetadata> result;
    result.error = SessionGraphError::InternalError;
    result.errorMessage = std::string(kOpenFailedPrefix) + reason;
    return result;
  }

  // Bytes per sample of integer PCM as stored: 1 to 4 (a 12-bit file is stored
  // in two bytes, a 20-bit file in three).
  uint32_t pcmBytesPerSample() const noexcept {
    return (static_cast<uint32_t>(wav_.bitsPerSample) + 7u) / 8u;
  }

  uint32_t bytesPerFrame() const noexcept {
    return (wav_.bitsPerSample % 8u) == 0u
               ? static_cast<uint32_t>(wav_.bitsPerSample) * wav_.channels / 8u
               : wav_.fmt.blockAlign;
  }

  // Null when the sample layout is one the SDK decodes.
  const char* layoutRefusal() const noexcept {
    switch (wav_.translatedFormatTag) {
    case DR_WAVE_FORMAT_PCM: {
      const uint32_t width = pcmBytesPerSample();
      if (width < 1 || width > 4 || bytesPerFrame() != width * wav_.channels) {
        return "unsupported PCM sample layout";
      }
      return nullptr;
    }
    case DR_WAVE_FORMAT_IEEE_FLOAT:
      return wav_.bitsPerSample == 32 || wav_.bitsPerSample == 64 ? nullptr
                                                                  : "unsupported float width";
    case DR_WAVE_FORMAT_ALAW:
    case DR_WAVE_FORMAT_MULAW:
    case DR_WAVE_FORMAT_ADPCM:
    case DR_WAVE_FORMAT_DVI_ADPCM:
      return nullptr;
    default:
      return "unsupported WAV format tag";
    }
  }

  bool compressed() const noexcept {
    return wav_.translatedFormatTag == DR_WAVE_FORMAT_ADPCM ||
           wav_.translatedFormatTag == DR_WAVE_FORMAT_DVI_ADPCM;
  }

  // Length of an AIFF from its SSND chunk, clamped to the file.
  bool correctAiffLength() noexcept {
    const AiffChunks chunks = scanAiffChunks(*stream_);
    const uint64_t frame_bytes = bytesPerFrame();
    if (!chunks.has_sound || frame_bytes == 0) {
      return false;
    }
    const uint64_t available =
        chunks.sound_position < stream_->size() ? stream_->size() - chunks.sound_position : 0;
    const uint64_t bytes = std::min(chunks.sound_bytes, available) / frame_bytes * frame_bytes;
    if (chunks.sound_position != wav_.dataChunkDataPos &&
        !stream_->seek(static_cast<int64_t>(chunks.sound_position),
                       AudioFileStream::Origin::Begin)) {
      return false;
    }
    wav_.dataChunkDataPos = chunks.sound_position;
    wav_.dataChunkDataSize = bytes;
    wav_.bytesRemaining = bytes;
    wav_.totalPCMFrameCount = bytes / frame_bytes;
    return true;
  }

  // ADPCM length from the blocks in the data chunk, as libsndfile counts it:
  // dr_wav takes the `fact` sample count, which writers get wrong.
  bool countAdpcmFrames() noexcept {
    const bool microsoft = wav_.translatedFormatTag == DR_WAVE_FORMAT_ADPCM;
    const uint64_t channels = wav_.channels;
    const uint64_t header = (microsoft ? 7u : 4u) * channels;
    const uint64_t header_frames = microsoft ? 2 : 1;
    const uint64_t block = wav_.fmt.blockAlign;
    if (block <= header) {
      return false;
    }
    const uint64_t per_block = (block - header) * 2 / channels + header_frames;
    const uint64_t rest = wav_.dataChunkDataSize % block;
    wav_.totalPCMFrameCount = wav_.dataChunkDataSize / block * per_block +
                              (rest > header ? (rest - header) * 2 / channels + header_frames : 0);
    return true;
  }

  void describeSamples(AudioFileMetadata& metadata) const {
    metadata.codec = "UNKNOWN";
    metadata.bit_depth = 0;
    if (wav_.translatedFormatTag == DR_WAVE_FORMAT_PCM) {
      switch (pcmBytesPerSample()) {
      case 2:
        metadata.codec = "PCM_16";
        metadata.bit_depth = 16;
        break;
      case 3:
        metadata.codec = "PCM_24";
        metadata.bit_depth = 24;
        break;
      case 4:
        metadata.codec = "PCM_32";
        metadata.bit_depth = 32;
        break;
      default:
        break;
      }
    } else if (wav_.translatedFormatTag == DR_WAVE_FORMAT_IEEE_FLOAT && wav_.bitsPerSample == 32) {
      metadata.codec = "FLOAT";
      metadata.bit_depth = 32;
    }
  }

  std::unique_ptr<AudioFileStream> stream_;
  HeaderIo io_;
  drwav wav_{};
  bool initialised_ = false;
};

} // namespace

bool sniffWav(const uint8_t* head, size_t size) noexcept {
  if (size < 12 || !fourccAt(head, 8, "WAVE")) {
    return false;
  }
  return fourccAt(head, 0, "RIFF") || fourccAt(head, 0, "RF64") || fourccAt(head, 0, "BW64");
}

bool sniffAiff(const uint8_t* head, size_t size) noexcept {
  if (size < 12 || !fourccAt(head, 0, "FORM")) {
    return false;
  }
  return fourccAt(head, 8, "AIFF") || fourccAt(head, 8, "AIFC");
}

std::unique_ptr<IAudioDecoder> createWavAiffDecoder() {
  return std::make_unique<WavAiffDecoder>();
}

} // namespace orpheus::audio_io
