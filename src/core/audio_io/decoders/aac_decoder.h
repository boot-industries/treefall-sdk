// SPDX-License-Identifier: MIT
#pragma once

// AAC-LC in an MP4 or M4A container behind the decoder seam. The SDK demuxes
// (mp4_demuxer.h), trims by the file's gapless numbers and seeks by its packet
// table; an IAacPacketDecoder (AudioToolbox on Apple) only converts one access
// unit to PCM.
//
// Alignment. Decoded frame k is output frame k of a decoder fed packet 0 first;
// the first `leading_trim_frames` (priming) are dropped, the audible
// `duration_samples` frames follow, the rest is dropped. The packet decoder hands
// its frames out in stream order however long it holds them back
// (IAacPacketDecoder::decode), and after the last access unit the front end
// drains it, so no output-delay term enters this arithmetic.
//
// Seek. seek(n) maps to decoded frame d = n + priming and packet p = d / 1024,
// resets the packet decoder, and the next readFrames decodes from packet
// max(0, p - pre_roll) and discards (p - start) * 1024 + d % 1024 frames, where
// pre_roll = max(kAacPreRollPackets, the file's `roll` distance). The cost is
// the packet-table lookup plus pre_roll + 1 packet decodes; no seek decodes from
// the start of the file.
//
// Threads (R17). readFrames takes no SDK lock and does one positioned file read
// per packet, but the packet decoder is an operating-system decoder that may
// allocate or block inside it, which the SDK cannot prove otherwise: it is for
// control and media-worker threads only, never the audio thread, and a call that
// blocks stalls the media stream worker for every streaming source. The SDK sets
// no deadline on a call. open, seek and close may lock and allocate.

#include "aac_packet_decoder.h"
#include "audio_decoder.h"
#include "mp4_demuxer.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace orpheus::audio_io {

/// Packets decoded and discarded before the target after a reset. AAC-LC output
/// frame n overlaps packets n-1 and n (50% MDCT overlap-add), so one packet of
/// history restores the decoder state exactly; the file's `roll` distance raises
/// it, capped at 16.
inline constexpr uint32_t kAacPreRollPackets = 1;

class AacDecoder final : public IAudioDecoder {
public:
  explicit AacDecoder(const AacPacketDecoderProvider& provider);
  ~AacDecoder() override;

  Result<AudioFileMetadata> open(std::unique_ptr<AudioFileStream> stream,
                                 DecoderOpenMode mode) override;
  Result<size_t> readFrames(float* out, size_t frames) override;
  SessionGraphError seekFrame(int64_t frame) override;
  void close() noexcept override;

private:
  /// Positions the decoder so the next readFrames returns audible frame `frame`.
  void rewindTo(int64_t frame);
  /// Decodes the next packet into pcm_ (after the last one, drains the packet
  /// decoder); pcm_ may come back empty. False (and `error`) on failure or once
  /// nothing is left.
  bool decodeNextPacket(std::string& error);

  const AacPacketDecoderProvider& provider_;
  std::unique_ptr<AudioFileStream> stream_;
  Mp4AudioTrack track_;
  std::unique_ptr<IAacPacketDecoder> decoder_;
  uint32_t pre_roll_packets_ = kAacPreRollPackets;

  std::vector<uint8_t> packet_; ///< Read buffer, max_packet_bytes
  std::vector<float> pcm_;      ///< One decoded packet, interleaved
  size_t pcm_pos_ = 0;          ///< Next frame of pcm_ to hand out
  size_t pcm_frames_ = 0;       ///< Valid frames in pcm_
  size_t next_packet_ = 0;
  int64_t skip_frames_ = 0; ///< Decoded frames still to discard
  int64_t position_ = 0;    ///< Next audible frame
};

/// Registry hooks.
bool sniffAacInMp4(const uint8_t* head, size_t size) noexcept;
/// Raw ADTS AAC: recognised so it is refused with NotSupported rather than
/// reported as unrecognised content.
bool sniffAdtsAac(const uint8_t* head, size_t size) noexcept;
std::unique_ptr<IAudioDecoder> createAacDecoder();
AudioDecoderAvailability aacDecoderAvailability() noexcept;

} // namespace orpheus::audio_io
