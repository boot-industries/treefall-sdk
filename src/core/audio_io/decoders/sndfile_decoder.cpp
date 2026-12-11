// SPDX-License-Identifier: MIT
// libsndfile behind the decoder seam. Compiled only when a libsndfile provider
// resolves; the built-in decoders replace it.
#include "../audio_file_format.h"
#include "audio_decoder.h"

#include <sndfile.h>

namespace orpheus::audio_io {
namespace {

sf_count_t streamLength(void* user) {
  return static_cast<sf_count_t>(static_cast<AudioFileStream*>(user)->size());
}

sf_count_t streamSeek(sf_count_t offset, int whence, void* user) {
  auto* stream = static_cast<AudioFileStream*>(user);
  const auto origin = whence == SEEK_SET   ? AudioFileStream::Origin::Begin
                      : whence == SEEK_CUR ? AudioFileStream::Origin::Current
                                           : AudioFileStream::Origin::End;
  if (!stream->seek(static_cast<int64_t>(offset), origin)) {
    return -1;
  }
  return static_cast<sf_count_t>(stream->tell());
}

sf_count_t streamRead(void* destination, sf_count_t count, void* user) {
  if (count <= 0) {
    return 0;
  }
  return static_cast<sf_count_t>(
      static_cast<AudioFileStream*>(user)->read(destination, static_cast<size_t>(count)));
}

sf_count_t streamWrite(const void*, sf_count_t, void*) {
  return 0;
}

sf_count_t streamTell(void* user) {
  return static_cast<sf_count_t>(static_cast<AudioFileStream*>(user)->tell());
}

class SndfileDecoder final : public IAudioDecoder {
public:
  ~SndfileDecoder() override {
    close();
  }

  Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                 DecoderOpenMode) override {
    close();
    stream_ = std::move(stream);
    io_ = SF_VIRTUAL_IO{streamLength, streamSeek, streamRead, streamWrite, streamTell};
    info_ = SF_INFO{};
    file_ = sf_open_virtual(&io_, SFM_READ, &info_, stream_.get());
    Result<AudioFileMetadata> result;
    if (file_ == nullptr) {
      result.error = SessionGraphError::InternalError;
      result.errorMessage = std::string(kOpenFailedPrefix) + sf_strerror(nullptr);
      stream_.reset();
      return result;
    }
    if (info_.frames <= 0 || info_.samplerate <= 0 || info_.channels <= 0 ||
        info_.channels > UINT16_MAX) {
      close();
      result.error = SessionGraphError::InvalidParameter;
      result.errorMessage = kInvalidFormatMessage;
      return result;
    }
    result.value = audioFileMetadataFromSndfile(info_);
    result.error = SessionGraphError::OK;
    return result;
  }

  Result<size_t> readFrames(float* out, size_t frames) override {
    Result<size_t> result;
    result.value = 0;
    const sf_count_t read = sf_readf_float(file_, out, static_cast<sf_count_t>(frames));
    if (read < 0) {
      result.error = SessionGraphError::InternalError;
      result.errorMessage = std::string(kReadFailedPrefix) + sf_strerror(file_);
      return result;
    }
    result.value = static_cast<size_t>(read);
    return result;
  }

  SessionGraphError seekFrame(int64_t frame) override {
    return sf_seek(file_, static_cast<sf_count_t>(frame), SEEK_SET) < 0
               ? SessionGraphError::InternalError
               : SessionGraphError::OK;
  }

  void close() noexcept override {
    if (file_ != nullptr) {
      sf_close(file_);
      file_ = nullptr;
    }
    stream_.reset();
  }

private:
  std::unique_ptr<AudioFileStream> stream_;
  SF_VIRTUAL_IO io_{};
  SF_INFO info_{};
  SNDFILE* file_ = nullptr;
};

} // namespace

std::unique_ptr<IAudioDecoder> createSndfileDecoder() {
  return std::make_unique<SndfileDecoder>();
}

} // namespace orpheus::audio_io
