// SPDX-License-Identifier: MIT
#include "mp3_decoder.h"

#include "dr_libs_config.h"
#include "mp3_format.h"

#include <algorithm>
#include <string>
#include <vector>

namespace orpheus::audio_io {

namespace {

// Largest bit-reservoir back reference in main-data bytes: 9 bits in MPEG-1,
// 8 bits in MPEG-2 and 2.5.
constexpr uint64_t kMpeg1ReservoirBytes = 511;
constexpr uint64_t kMpeg2ReservoirBytes = 255;

// Frames decoded before the target frame whose reservoir bytes must be covered
// by the pre-roll (see mp3_decoder.h): frames k-2 and k-1 prime the overlap-add
// and filterbank state, so the bytes are counted up to frame k - 3.
constexpr size_t kReservoirLeadFrames = 3;

enum class FrameDecode : uint8_t { Ok, ReadFailed, Invalid };

class Mp3Decoder final : public IAudioDecoder {
public:
  Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                 DecoderOpenMode mode) override {
    close();
    Result<AudioFileMetadata> result;
    const bool read_mode = mode == DecoderOpenMode::Read;
    mp3::StreamLayout layout;
    switch (mp3::scanStream(*stream, read_mode, layout)) {
    case mp3::ScanStatus::Ok:
      break;
    case mp3::ScanStatus::NotMp3:
      result.error = SessionGraphError::InternalError;
      result.errorMessage = std::string(kOpenFailedPrefix) + "unrecognised audio format";
      return result;
    case mp3::ScanStatus::UnsupportedLayer:
      result.error = SessionGraphError::NotSupported;
      result.errorMessage = std::string(kUnsupportedPrefix) + "MPEG audio Layer " +
                            (layout.first.layer == 1 ? "I" : "II");
      return result;
    case mp3::ScanStatus::FreeFormat:
      result.error = SessionGraphError::NotSupported;
      result.errorMessage = std::string(kUnsupportedPrefix) + "MPEG audio free-format bit rate";
      return result;
    case mp3::ScanStatus::ReadError:
      result.error = SessionGraphError::InternalError;
      result.errorMessage = std::string(kOpenFailedPrefix) + "read error";
      return result;
    }
    if (layout.frame_count == 0) {
      result.error = SessionGraphError::InvalidParameter;
      result.errorMessage = kInvalidFormatMessage;
      return result;
    }

    const mp3::FrameHeader& first = layout.first;
    const int64_t total = static_cast<int64_t>(layout.frame_count * first.samples_per_frame);
    int64_t leading = 0;
    int64_t trailing = 0;
    const mp3::StreamTag& tag = layout.tag;
    if (tag.has_lame) {
      leading = static_cast<int64_t>(tag.encoder_delay) + mp3::kDecoderDelayFrames;
      trailing = tag.encoder_padding > mp3::kDecoderDelayFrames
                     ? static_cast<int64_t>(tag.encoder_padding) - mp3::kDecoderDelayFrames
                     : 0;
      if (!tag.has_frame_count || tag.frame_count != layout.frame_count) {
        trailing = 0; // A cut or extended file: the padding frame is not where the tag says.
      }
      leading = std::min(leading, total);
      trailing = std::min(trailing, total - leading);
    }

    AudioFileMetadata metadata{};
    metadata.format = AudioFileFormat::MP3;
    metadata.sample_rate = first.sample_rate;
    metadata.num_channels = first.channels;
    metadata.duration_samples = total - leading - trailing;
    metadata.bit_depth = 0;
    metadata.codec = "MP3";
    metadata.is_lossy = true;
    metadata.bit_rate_bps = statedBitRate(layout);
    metadata.leading_trim_frames = static_cast<uint32_t>(leading);
    metadata.trailing_trim_frames = static_cast<uint32_t>(trailing);
    metadata.gapless_info_present = tag.has_lame;
    metadata.stream_truncated = layout.undecoded_bytes != 0;
    metadata.undecoded_bytes = layout.undecoded_bytes;

    if (read_mode) {
      stream_ = std::move(stream);
      layout_ = std::move(layout);
      leading_ = leading;
      duration_ = metadata.duration_samples;
      decoder_ = std::make_unique<drmp3dec>();
      frame_.assign(mp3::kMaxLayer3FrameBytes, 0);
      pcm_.assign(static_cast<size_t>(first.samples_per_frame) * first.channels, 0.0f);
      seekFrame(0);
    }
    result.value = std::move(metadata);
    return result;
  }

  Result<size_t> readFrames(float* out, size_t frames) override {
    Result<size_t> result;
    result.value = 0;
    if (!decoder_) {
      result.error = SessionGraphError::NotReady;
      result.errorMessage = "File not open";
      return result;
    }
    const mp3::FrameHeader& format = layout_.first;
    const size_t channels = format.channels;
    const size_t spf = format.samples_per_frame;
    const int64_t left = duration_ - position_;
    const size_t wanted = left <= 0 ? 0 : std::min<size_t>(frames, static_cast<size_t>(left));

    size_t done = 0;
    while (done < wanted) {
      if (pcm_pos_ == pcm_len_) {
        if (next_frame_ >= layout_.frame_count) {
          break;
        }
        const FrameDecode status = decodeFrame(next_frame_);
        if (status != FrameDecode::Ok) {
          result.error = SessionGraphError::InternalError;
          result.errorMessage =
              std::string(kReadFailedPrefix) +
              (status == FrameDecode::ReadFailed ? "read error" : "invalid MP3 frame");
          return result;
        }
        ++next_frame_;
        pcm_len_ = spf;
        const size_t dropped =
            static_cast<size_t>(std::min<int64_t>(skip_, static_cast<int64_t>(spf)));
        skip_ -= static_cast<int64_t>(dropped);
        pcm_pos_ = dropped;
        continue;
      }
      const size_t count = std::min(wanted - done, pcm_len_ - pcm_pos_);
      std::copy_n(pcm_.data() + pcm_pos_ * channels, count * channels, out + done * channels);
      pcm_pos_ += count;
      done += count;
    }
    position_ += static_cast<int64_t>(done);
    result.value = done;
    return result;
  }

  SessionGraphError seekFrame(int64_t frame) override {
    if (!decoder_) {
      return SessionGraphError::NotReady;
    }
    frame = std::clamp<int64_t>(frame, 0, duration_);
    position_ = frame;
    pcm_pos_ = 0;
    pcm_len_ = 0;
    skip_ = 0;
    if (frame >= duration_) {
      next_frame_ = layout_.frame_count;
      return SessionGraphError::OK;
    }
    const int64_t spf = layout_.first.samples_per_frame;
    const int64_t target = frame + leading_;
    const uint64_t k = static_cast<uint64_t>(target / spf);
    const uint64_t start = preRollStart(k);
    drmp3dec_init(decoder_.get());
    next_frame_ = start;
    skip_ = target - static_cast<int64_t>(start) * spf;
    return SessionGraphError::OK;
  }

  void close() noexcept override {
    decoder_.reset();
    stream_.reset();
    layout_ = mp3::StreamLayout{};
    std::vector<uint8_t>().swap(frame_);
    std::vector<float>().swap(pcm_);
    position_ = 0;
    duration_ = 0;
    leading_ = 0;
    next_frame_ = 0;
    skip_ = 0;
    pcm_pos_ = 0;
    pcm_len_ = 0;
  }

private:
  // The bit rate the file states: the frames' common rate, or the average a
  // Xing, Info or VBRI frame gives from its byte and frame counts.
  static uint32_t statedBitRate(const mp3::StreamLayout& layout) noexcept {
    if (layout.constant_bitrate) {
      return layout.first.bitrate_bps;
    }
    const mp3::StreamTag& tag = layout.tag;
    if (tag.kind != mp3::StreamTag::Kind::None && tag.has_byte_count && tag.has_frame_count &&
        tag.frame_count > 0) {
      const uint64_t bits = static_cast<uint64_t>(tag.byte_count) * 8u * layout.first.sample_rate;
      const uint64_t frames =
          static_cast<uint64_t>(tag.frame_count) * layout.first.samples_per_frame;
      return static_cast<uint32_t>(std::min<uint64_t>(bits / frames, UINT32_MAX));
    }
    return 0;
  }

  // First frame to decode so that frame `k` comes out bit-identical to an
  // uninterrupted decode (rule in mp3_decoder.h).
  uint64_t preRollStart(uint64_t k) const noexcept {
    if (k < kReservoirLeadFrames) {
      return 0;
    }
    const mp3::FrameHeader& format = layout_.first;
    const uint64_t needed = format.version == 1 ? kMpeg1ReservoirBytes : kMpeg2ReservoirBytes;
    // Header, a CRC (counted even when absent: a lower bound) and the side info.
    const uint64_t overhead = 4u + 2u + format.side_info_bytes;
    const std::vector<uint64_t>& offsets = layout_.frame_offsets;
    uint64_t sum = 0;
    for (uint64_t j = k - kReservoirLeadFrames;; --j) {
      const uint64_t bytes = offsets[j + 1] - offsets[j];
      sum += bytes > overhead ? bytes - overhead : 0;
      if (sum >= needed || j == 0) {
        return sum >= needed ? j : 0;
      }
    }
  }

  FrameDecode decodeFrame(uint64_t index) {
    const uint64_t offset = layout_.frame_offsets[index];
    const size_t bytes = static_cast<size_t>(layout_.frame_offsets[index + 1] - offset);
    if (stream_->readAt(offset, frame_.data(), bytes) != bytes) {
      return FrameDecode::ReadFailed;
    }
    drmp3dec_frame_info info{};
    const int samples = drmp3dec_decode_frame(decoder_.get(), frame_.data(),
                                              static_cast<int>(bytes), pcm_.data(), &info);
    if (samples == static_cast<int>(layout_.first.samples_per_frame)) {
      return FrameDecode::Ok;
    }
    if (samples == 0 && info.layer == 3) {
      // The reservoir bytes the frame refers to are missing (or its side info is
      // invalid): silence, and the same silence in every decode order.
      std::fill(pcm_.begin(), pcm_.end(), 0.0f);
      return FrameDecode::Ok;
    }
    return FrameDecode::Invalid;
  }

  std::unique_ptr<AudioFileStream> stream_;
  mp3::StreamLayout layout_;
  std::unique_ptr<drmp3dec> decoder_;
  std::vector<uint8_t> frame_;
  std::vector<float> pcm_;
  size_t pcm_pos_ = 0; ///< Next frame to hand out of pcm_
  size_t pcm_len_ = 0; ///< Frames in pcm_ (0 or samples per frame)
  uint64_t next_frame_ = 0;
  int64_t skip_ = 0; ///< Output frames still to discard (leading trim, seek pre-roll)
  int64_t position_ = 0;
  int64_t duration_ = 0;
  int64_t leading_ = 0;
};

} // namespace

bool sniffMp3(const uint8_t* head, size_t size) noexcept {
  size_t offset = 0;
  mp3::FrameHeader header;
  return mp3::findStreamStart(head, size, offset, header);
}

std::unique_ptr<IAudioDecoder> createMp3Decoder() {
  return std::make_unique<Mp3Decoder>();
}

AudioDecoderAvailability mp3Availability() noexcept {
  return AudioDecoderAvailability::Available;
}

} // namespace orpheus::audio_io
