// SPDX-License-Identifier: MIT
// AAC-LC access units to float PCM through AudioToolbox's AudioConverter. The
// SDK feeds one raw access unit per AudioConverterFillComplexBuffer call and
// resets the converter on a seek; AudioToolbox never sees the container.
#include "aac_packet_decoder.h"

#include <AudioToolbox/AudioToolbox.h>

#include <string>

namespace orpheus::audio_io {
namespace {

/// Returned from the input callback once the single access unit was handed
/// over; FillComplexBuffer then reports it together with the frames produced.
constexpr OSStatus kNoMoreInput = 0x6E6F6D72; // 'nomr'

struct InputState {
  const uint8_t* data = nullptr;
  UInt32 size = 0;
  UInt32 channels = 0;
  bool consumed = false;
  AudioStreamPacketDescription description{};
};

OSStatus supplyPacket(AudioConverterRef, UInt32* packets, AudioBufferList* data,
                      AudioStreamPacketDescription** descriptions, void* user) {
  auto* state = static_cast<InputState*>(user);
  if (state->consumed) {
    *packets = 0;
    data->mBuffers[0].mDataByteSize = 0;
    return kNoMoreInput;
  }
  state->consumed = true;
  state->description.mStartOffset = 0;
  state->description.mVariableFramesInPacket = 0;
  state->description.mDataByteSize = state->size;
  data->mNumberBuffers = 1;
  data->mBuffers[0].mNumberChannels = state->channels;
  data->mBuffers[0].mDataByteSize = state->size;
  data->mBuffers[0].mData = const_cast<uint8_t*>(state->data);
  *packets = 1;
  if (descriptions != nullptr) {
    *descriptions = &state->description;
  }
  return noErr;
}

class AppleAacPacketDecoder final : public IAacPacketDecoder {
public:
  ~AppleAacPacketDecoder() override {
    dispose();
  }

  SessionGraphError configure(const AacConfig& config, std::string& error_text) override {
    config_ = config;
    return createConverter(error_text);
  }

  /// AudioConverterReset leaves part of the decoder state behind (measured: the
  /// first packet after a reset differs from a fresh decoder's), so a reset
  /// makes a new converter.
  void reset() noexcept override {
    std::string unused;
    createConverter(unused);
  }

  Result<size_t> decode(const uint8_t* packet, size_t size, float* out) override {
    Result<size_t> result;
    result.value = 0;
    if (converter_ == nullptr) {
      result.error = SessionGraphError::NotReady;
      result.errorMessage = "AAC decoder not configured";
      return result;
    }
    InputState state;
    state.data = packet;
    state.size = static_cast<UInt32>(size);
    state.channels = channels_;

    AudioBufferList output{};
    output.mNumberBuffers = 1;
    output.mBuffers[0].mNumberChannels = channels_;
    output.mBuffers[0].mDataByteSize = kAacFramesPerPacket * channels_ * sizeof(float);
    output.mBuffers[0].mData = out;

    UInt32 frames = kAacFramesPerPacket;
    const OSStatus status = AudioConverterFillComplexBuffer(converter_, supplyPacket, &state,
                                                            &frames, &output, nullptr);
    if (status != noErr && !(status == kNoMoreInput && frames > 0)) {
      result.error = SessionGraphError::InternalError;
      result.errorMessage = "AudioConverter decode failed (" + std::to_string(status) + ")";
      return result;
    }
    result.value = frames;
    return result;
  }

private:
  SessionGraphError createConverter(std::string& error_text) {
    dispose();
    const AacConfig& config = config_;
    AudioStreamBasicDescription input{};
    input.mSampleRate = static_cast<Float64>(config.sample_rate);
    input.mFormatID = kAudioFormatMPEG4AAC;
    input.mFormatFlags = static_cast<UInt32>(config.audio_object_type);
    input.mFramesPerPacket = kAacFramesPerPacket;
    input.mChannelsPerFrame = config.channels;

    AudioStreamBasicDescription output{};
    output.mSampleRate = input.mSampleRate;
    output.mFormatID = kAudioFormatLinearPCM;
    output.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    output.mFramesPerPacket = 1;
    output.mChannelsPerFrame = config.channels;
    output.mBitsPerChannel = 32;
    output.mBytesPerFrame = 4 * config.channels;
    output.mBytesPerPacket = output.mBytesPerFrame;

    OSStatus status = AudioConverterNew(&input, &output, &converter_);
    if (status != noErr) {
      converter_ = nullptr;
      error_text = "AudioConverterNew failed (" + std::to_string(status) + ")";
      return SessionGraphError::NotSupported;
    }
    if (!config.es_descriptor.empty()) {
      status = AudioConverterSetProperty(converter_, kAudioConverterDecompressionMagicCookie,
                                         static_cast<UInt32>(config.es_descriptor.size()),
                                         config.es_descriptor.data());
      if (status != noErr) {
        dispose();
        error_text = "AAC magic cookie refused (" + std::to_string(status) + ")";
        return SessionGraphError::NotSupported;
      }
    }
    channels_ = config.channels;
    return SessionGraphError::OK;
  }

  void dispose() noexcept {
    if (converter_ != nullptr) {
      AudioConverterDispose(converter_);
      converter_ = nullptr;
    }
  }

  AacConfig config_;
  AudioConverterRef converter_ = nullptr;
  UInt32 channels_ = 0;
};

std::unique_ptr<IAacPacketDecoder> createApple() {
  return std::make_unique<AppleAacPacketDecoder>();
}

/// A converter for a reference configuration (stereo 44.1 kHz AAC-LC) decides
/// the answer once; it is cached for the life of the process.
AudioDecoderAvailability probeApple() noexcept {
  AacConfig reference;
  reference.audio_object_type = 2;
  reference.sample_rate = 44100;
  reference.channels = 2;
  reference.audio_specific_config = {0x12, 0x10};
  // ES_Descriptor: ES_ID 0, DecoderConfig (MPEG-4 audio, 4 bytes ASC), SLConfig.
  reference.es_descriptor = {0x03, 0x19, 0x00, 0x00, 0x00, 0x04, 0x11, 0x40, 0x15,
                             0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                             0x00, 0x00, 0x05, 0x02, 0x12, 0x10, 0x06, 0x01, 0x02};
  AppleAacPacketDecoder decoder;
  std::string unused;
  return decoder.configure(reference, unused) == SessionGraphError::OK
             ? AudioDecoderAvailability::Available
             : AudioDecoderAvailability::UnavailableOnThisSystem;
}

AudioDecoderAvailability availabilityApple() noexcept {
  static const AudioDecoderAvailability cached = probeApple();
  return cached;
}

constexpr AacPacketDecoderProvider kProvider{"AAC (AudioToolbox)", createApple, availabilityApple};

} // namespace

const AacPacketDecoderProvider& platformAacPacketDecoderProvider() noexcept {
  return kProvider;
}

} // namespace orpheus::audio_io
