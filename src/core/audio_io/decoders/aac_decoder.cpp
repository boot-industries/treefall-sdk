// SPDX-License-Identifier: MIT
#include "aac_decoder.h"

#include <algorithm>
#include <cstring>

namespace orpheus::audio_io {
namespace {

Result<AudioFileMetadata> metadataError(SessionGraphError error, std::string message) {
  Result<AudioFileMetadata> result;
  result.error = error;
  result.errorMessage = std::move(message);
  return result;
}

} // namespace

AacDecoder::AacDecoder(const AacPacketDecoderProvider& provider) : provider_(provider) {}

AacDecoder::~AacDecoder() {
  close();
}

Result<AudioFileMetadata> AacDecoder::open(std::unique_ptr<AudioFileStream> stream,
                                           DecoderOpenMode mode) {
  close();
  stream_ = std::move(stream);
  Mp4ParseResult parsed = parseMp4AudioTrack(*stream_);
  if (parsed.status == Mp4Status::Unsupported) {
    stream_.reset();
    return metadataError(SessionGraphError::NotSupported,
                         std::string(kUnsupportedPrefix) + "MP4: " + parsed.message);
  }
  if (parsed.status == Mp4Status::Corrupt) {
    stream_.reset();
    return metadataError(SessionGraphError::InternalError,
                         std::string(kOpenFailedPrefix) + parsed.message);
  }
  track_ = std::move(parsed.track);
  if (track_.valid_frames <= 0) {
    stream_.reset();
    return metadataError(SessionGraphError::InvalidParameter, kInvalidFormatMessage);
  }

  Result<AudioFileMetadata> result;
  AudioFileMetadata& metadata = result.value;
  metadata.format = AudioFileFormat::AAC;
  metadata.sample_rate = track_.config.sample_rate;
  metadata.num_channels = track_.config.channels;
  metadata.duration_samples = track_.valid_frames;
  metadata.bit_depth = 0;
  metadata.codec = "AAC";
  metadata.is_lossy = true;
  metadata.bit_rate_bps = track_.bit_rate_bps;
  metadata.leading_trim_frames = static_cast<uint32_t>(track_.leading_trim_frames);
  metadata.trailing_trim_frames = static_cast<uint32_t>(track_.trailing_trim_frames);
  metadata.gapless_info_present = track_.gapless_source != Mp4GaplessSource::None;

  if (mode == DecoderOpenMode::Probe) {
    return result;
  }

  if (provider_.create == nullptr ||
      provider_.availability() != AudioDecoderAvailability::Available) {
    stream_.reset();
    return metadataError(SessionGraphError::NotSupported,
                         std::string(kDecoderUnavailablePrefix) + provider_.name);
  }
  decoder_ = provider_.create();
  std::string reason;
  if (!decoder_) {
    stream_.reset();
    return metadataError(SessionGraphError::NotSupported,
                         std::string(kDecoderUnavailablePrefix) + provider_.name);
  }
  const SessionGraphError configured = decoder_->configure(track_.config, reason);
  if (configured != SessionGraphError::OK) {
    decoder_.reset();
    stream_.reset();
    return metadataError(configured, std::string(configured == SessionGraphError::NotSupported
                                                     ? kUnsupportedPrefix
                                                     : kOpenFailedPrefix) +
                                         reason);
  }

  pre_roll_packets_ = std::max(kAacPreRollPackets, track_.roll_distance_packets);
  packet_.assign(track_.max_packet_bytes, 0);
  pcm_.assign(static_cast<size_t>(kAacFramesPerPacket) * track_.config.channels, 0.0f);
  rewindTo(0);
  return result;
}

void AacDecoder::rewindTo(int64_t frame) {
  const int64_t decoded = frame + track_.leading_trim_frames;
  const auto packet = static_cast<size_t>(decoded / kAacFramesPerPacket);
  const size_t start = packet >= pre_roll_packets_ ? packet - pre_roll_packets_ : 0;
  decoder_->reset();
  next_packet_ = start;
  pcm_pos_ = 0;
  pcm_frames_ = 0;
  skip_frames_ = decoded - static_cast<int64_t>(start) * kAacFramesPerPacket;
  position_ = frame;
}

bool AacDecoder::decodeNextPacket(std::string& error) {
  Result<size_t> decoded;
  const bool packet_left = next_packet_ < track_.packets.size();
  if (packet_left) {
    const Mp4Packet& packet = track_.packets[next_packet_];
    if (stream_->readAt(packet.offset, packet_.data(), packet.size) != packet.size) {
      error = "short read of an access unit";
      return false;
    }
    decoded = decoder_->decode(packet_.data(), packet.size, pcm_.data());
  } else {
    decoded = decoder_->drain(pcm_.data()); // frames the decoder still holds
  }
  if (!decoded.isOk()) {
    error = decoded.errorMessage;
    return false;
  }
  if (decoded.value > kAacFramesPerPacket) {
    error = "decoder returned " + std::to_string(decoded.value) + " frames for an access unit";
    return false;
  }
  if (!packet_left && decoded.value == 0) {
    error = "ran out of access units";
    return false;
  }
  if (packet_left) {
    ++next_packet_;
  }
  pcm_frames_ = decoded.value;
  pcm_pos_ =
      static_cast<size_t>(std::min<int64_t>(skip_frames_, static_cast<int64_t>(pcm_frames_)));
  skip_frames_ -= static_cast<int64_t>(pcm_pos_);
  return true;
}

Result<size_t> AacDecoder::readFrames(float* out, size_t frames) {
  Result<size_t> result;
  result.value = 0;
  if (!decoder_) {
    result.error = SessionGraphError::NotReady;
    result.errorMessage = "File not open";
    return result;
  }
  const int64_t left = track_.valid_frames - position_;
  const size_t want = left <= 0 ? 0 : std::min(frames, static_cast<size_t>(left));
  const size_t channels = track_.config.channels;
  size_t produced = 0;
  while (produced < want) {
    if (pcm_pos_ == pcm_frames_) {
      std::string error;
      if (!decodeNextPacket(error)) {
        if (produced == 0) {
          result.error = SessionGraphError::InternalError;
          result.errorMessage = std::string(kReadFailedPrefix) + error;
        }
        break; // frames already produced are returned; the next call fails again
      }
      continue;
    }
    const size_t count = std::min(want - produced, pcm_frames_ - pcm_pos_);
    std::memcpy(out + produced * channels, pcm_.data() + pcm_pos_ * channels,
                count * channels * sizeof(float));
    pcm_pos_ += count;
    produced += count;
  }
  position_ += static_cast<int64_t>(produced);
  result.value = produced;
  return result;
}

SessionGraphError AacDecoder::seekFrame(int64_t frame) {
  if (!decoder_) {
    return SessionGraphError::NotReady;
  }
  frame = std::clamp<int64_t>(frame, 0, track_.valid_frames);
  if (frame != position_) {
    rewindTo(frame);
  }
  return SessionGraphError::OK;
}

void AacDecoder::close() noexcept {
  decoder_.reset();
  stream_.reset();
  track_ = Mp4AudioTrack{};
  packet_.clear();
  pcm_.clear();
  pcm_pos_ = pcm_frames_ = 0;
  next_packet_ = 0;
  skip_frames_ = 0;
  position_ = 0;
}

bool sniffAacInMp4(const uint8_t* head, size_t size) noexcept {
  return sniffMp4(head, size);
}

namespace {

/// Length in bytes of the ADTS frame whose header starts at `p`, or 0.
size_t adtsFrameLength(const uint8_t* p) noexcept {
  // 12-bit sync, layer 00, sampling index <= 12, 13-bit frame length >= 7.
  if (p[0] != 0xFF || (p[1] & 0xF6) != 0xF0 || ((p[2] >> 2) & 0x0F) > 12) {
    return 0;
  }
  const size_t length = (static_cast<size_t>(p[3] & 0x03) << 11) |
                        (static_cast<size_t>(p[4]) << 3) | (static_cast<size_t>(p[5]) >> 5);
  return length >= 7 ? length : 0;
}

} // namespace

bool sniffAdtsAac(const uint8_t* head, size_t size) noexcept {
  if (size < 7) {
    return false;
  }
  const size_t length = adtsFrameLength(head);
  if (length == 0) {
    return false;
  }
  // A second consecutive header rules out chance matches; a file that holds a
  // single frame has nothing further to check.
  if (size >= length + 7) {
    return adtsFrameLength(head + length) != 0;
  }
  return true;
}

std::unique_ptr<IAudioDecoder> createAacDecoder() {
  return std::make_unique<AacDecoder>(platformAacPacketDecoderProvider());
}

AudioDecoderAvailability aacDecoderAvailability() noexcept {
  return platformAacPacketDecoderProvider().availability();
}

} // namespace orpheus::audio_io
