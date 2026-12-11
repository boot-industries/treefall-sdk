// SPDX-License-Identifier: MIT
// Native FLAC over dr_flac. Bit depths follow the codec table the reader has
// always reported: 16 and 24 bit are named, 8 bit is "UNKNOWN" with depth 0,
// and every other depth is refused when the file is opened.
#include "dr_libs_config.h"
#include "lossless_decoders.h"

#include <cstring>
#include <string>

namespace orpheus::audio_io {
namespace {

size_t onRead(void* user, void* destination, size_t bytes) {
  return static_cast<AudioFileStream*>(user)->read(destination, bytes);
}

drflac_bool32 onSeek(void* user, int offset, drflac_seek_origin origin) {
  const AudioFileStream::Origin from = origin == DRFLAC_SEEK_SET ? AudioFileStream::Origin::Begin
                                       : origin == DRFLAC_SEEK_CUR
                                           ? AudioFileStream::Origin::Current
                                           : AudioFileStream::Origin::End;
  return static_cast<AudioFileStream*>(user)->seek(static_cast<int64_t>(offset), from)
             ? DRFLAC_TRUE
             : DRFLAC_FALSE;
}

drflac_bool32 onTell(void* user, drflac_int64* cursor) {
  *cursor = static_cast<drflac_int64>(static_cast<AudioFileStream*>(user)->tell());
  return DRFLAC_TRUE;
}

class FlacDecoder final : public IAudioDecoder {
public:
  ~FlacDecoder() override {
    close();
  }

  Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                 DecoderOpenMode) override {
    close();
    stream_ = std::move(stream);
    flac_ = drflac_open(onRead, onSeek, onTell, stream_.get(), nullptr);
    Result<AudioFileMetadata> result;
    if (flac_ == nullptr) {
      return failure("not a readable FLAC file");
    }
    const unsigned bits = flac_->bitsPerSample;
    if (bits != 8 && bits != 16 && bits != 24) {
      close();
      return failure("unsupported FLAC bit depth");
    }

    total_frames_ = flac_->totalPCMFrameCount;
    at_end_ = false;
    AudioFileMetadata& metadata = result.value;
    metadata.format = AudioFileFormat::FLAC;
    metadata.sample_rate = flac_->sampleRate;
    metadata.num_channels = flac_->channels;
    // Unknown total samples (0) reports no frames, which the front end refuses.
    metadata.duration_samples = static_cast<int64_t>(total_frames_);
    metadata.codec = bits == 16 ? "PCM_16" : bits == 24 ? "PCM_24" : "UNKNOWN";
    metadata.bit_depth = bits == 16 || bits == 24 ? static_cast<uint16_t>(bits) : 0;
    result.error = SessionGraphError::OK;
    return result;
  }

  Result<size_t> readFrames(float* out, size_t frames) override {
    Result<size_t> result;
    result.value = 0;
    if (flac_ == nullptr || frames == 0 || at_end_) {
      return result;
    }
    result.value = static_cast<size_t>(drflac_read_pcm_frames_f32(flac_, frames, out));
    return result;
  }

  SessionGraphError seekFrame(int64_t frame) override {
    if (flac_ == nullptr || frame < 0) {
      return SessionGraphError::InvalidParameter;
    }
    const auto target = static_cast<drflac_uint64>(frame);
    if (target >= total_frames_) {
      // dr_flac cannot park on the end of the stream; reads return nothing.
      at_end_ = true;
      return SessionGraphError::OK;
    }
    at_end_ = false;
    return drflac_seek_to_pcm_frame(flac_, target) == DRFLAC_TRUE
               ? SessionGraphError::OK
               : SessionGraphError::InternalError;
  }

  void close() noexcept override {
    if (flac_ != nullptr) {
      drflac_close(flac_);
      flac_ = nullptr;
    }
    stream_.reset();
  }

private:
  Result<AudioFileMetadata> failure(const char* reason) {
    close();
    Result<AudioFileMetadata> result;
    result.error = SessionGraphError::InternalError;
    result.errorMessage = std::string(kOpenFailedPrefix) + reason;
    return result;
  }

  std::unique_ptr<AudioFileStream> stream_;
  drflac* flac_ = nullptr;
  drflac_uint64 total_frames_ = 0;
  bool at_end_ = false;
};

} // namespace

bool sniffFlac(const uint8_t* head, size_t size) noexcept {
  return size >= 4 && std::memcmp(head, "fLaC", 4) == 0;
}

std::unique_ptr<IAudioDecoder> createFlacDecoder() {
  return std::make_unique<FlacDecoder>();
}

} // namespace orpheus::audio_io
