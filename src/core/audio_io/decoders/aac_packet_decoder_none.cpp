// SPDX-License-Identifier: MIT
// Platforms without an operating-system AAC decoder in this build (Linux, and
// Windows until its Media Foundation decoder is added): the container is still
// parsed, so probeAudioFile works, and a Read open reports the decoder as
// unavailable.
#include "aac_packet_decoder.h"

namespace orpheus::audio_io {
namespace {

std::unique_ptr<IAacPacketDecoder> createNone() {
  return nullptr;
}

AudioDecoderAvailability availabilityNone() noexcept {
  return AudioDecoderAvailability::UnavailableOnThisSystem;
}

constexpr AacPacketDecoderProvider kProvider{"AAC (no operating-system AAC decoder in this build)",
                                             createNone, availabilityNone};

} // namespace

const AacPacketDecoderProvider& platformAacPacketDecoderProvider() noexcept {
  return kProvider;
}

} // namespace orpheus::audio_io
