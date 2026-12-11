// SPDX-License-Identifier: MIT
#pragma once

// The WAV and AIFF corpus of the lossless reader tests, generated into a test's own directory:
// 44.1, 48, 96 and 192 kHz, mono, stereo and 5.1, in every sample layout the reader decodes.
// Each file carries the float32 PCM a correct reader returns, computed from the integer samples.

#include "../support/aiff_write.hpp"
#include "../support/synth.hpp"
#include "../support/wav_write.hpp"

#include <orpheus/audio_file_reader.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace orpheus::tests::lossless {

inline constexpr std::uint64_t kCorpusFrames = 2100; // covers every segment of the integer pattern

// An integer sample divided by 2^(bits-1), in float32. Bits 8 to 32.
inline float IntegerToFloat(int bits, std::int64_t value) {
  return static_cast<float>(value) / static_cast<float>(std::int64_t{1} << (bits - 1));
}

enum class Layout {
  WavPcm8,
  WavPcm16,
  WavPcm24,
  WavPcm32,
  WavFloat32,
  WavFloat64,
  AiffPcm8,
  AiffPcm16,
  AiffPcm24,
  AiffPcm32,
  AifcSowt16,
  AifcSowt24,
  AifcTwos24,
  AifcFl32,
  AifcFl64,
};

struct CorpusFile {
  std::string name;
  std::filesystem::path path;
  AudioFileFormat format = AudioFileFormat::Unknown;
  std::uint32_t sample_rate = 0;
  std::uint16_t channels = 0;
  std::uint64_t frames = 0;
  std::string codec;
  std::uint16_t bit_depth = 0;
  bool integer = true;         // false: float source, compared within 1e-6
  std::vector<float> expected; // interleaved
};

inline int BitsOf(Layout layout) {
  switch (layout) {
  case Layout::WavPcm8:
  case Layout::AiffPcm8:
    return 8;
  case Layout::WavPcm16:
  case Layout::AiffPcm16:
  case Layout::AifcSowt16:
    return 16;
  case Layout::WavPcm24:
  case Layout::AiffPcm24:
  case Layout::AifcSowt24:
  case Layout::AifcTwos24:
    return 24;
  case Layout::WavPcm32:
  case Layout::AiffPcm32:
    return 32;
  default:
    return 0;
  }
}

inline const char* NameOf(Layout layout) {
  switch (layout) {
  case Layout::WavPcm8:
    return "wav_pcm8";
  case Layout::WavPcm16:
    return "wav_pcm16";
  case Layout::WavPcm24:
    return "wav_pcm24";
  case Layout::WavPcm32:
    return "wav_pcm32";
  case Layout::WavFloat32:
    return "wav_float32";
  case Layout::WavFloat64:
    return "wav_float64";
  case Layout::AiffPcm8:
    return "aiff_pcm8";
  case Layout::AiffPcm16:
    return "aiff_pcm16";
  case Layout::AiffPcm24:
    return "aiff_pcm24";
  case Layout::AiffPcm32:
    return "aiff_pcm32";
  case Layout::AifcSowt16:
    return "aifc_sowt16";
  case Layout::AifcSowt24:
    return "aifc_sowt24";
  case Layout::AifcTwos24:
    return "aifc_twos24";
  case Layout::AifcFl32:
    return "aifc_fl32";
  case Layout::AifcFl64:
    return "aifc_fl64";
  }
  return "";
}

inline bool IsAiff(Layout layout) {
  return layout >= Layout::AiffPcm8;
}

// The codec string and depth the reader has always reported for a layout: 16/24/32-bit integer
// PCM and float32 are named, everything else is UNKNOWN with depth 0.
inline void CodecOf(Layout layout, std::string& codec, std::uint16_t& depth) {
  codec = "UNKNOWN";
  depth = 0;
  const int bits = BitsOf(layout);
  if (bits == 16 || bits == 24 || bits == 32) {
    codec = "PCM_" + std::to_string(bits);
    depth = static_cast<std::uint16_t>(bits);
  } else if (layout == Layout::WavFloat32 || layout == Layout::AifcFl32) {
    codec = "FLOAT";
    depth = 32;
  }
}

// Writes one corpus file. The pattern seed varies with the file so equal layouts differ.
inline CorpusFile WriteCorpusFile(const std::filesystem::path& dir, Layout layout,
                                  std::uint32_t sample_rate, std::uint16_t channels,
                                  std::uint64_t frames = kCorpusFrames) {
  using namespace orpheus::tests::support;
  CorpusFile file;
  file.name = std::string(NameOf(layout)) + "_" + std::to_string(sample_rate) + "_" +
              std::to_string(channels) + "ch" + (IsAiff(layout) ? ".aif" : ".wav");
  file.path = dir / file.name;
  file.format = IsAiff(layout) ? AudioFileFormat::AIFF : AudioFileFormat::WAV;
  file.sample_rate = sample_rate;
  file.channels = channels;
  file.frames = frames;
  CodecOf(layout, file.codec, file.bit_depth);
  const int bits = BitsOf(layout);
  file.integer = bits != 0;
  const std::uint64_t seed = sample_rate / 1000u + channels;
  file.expected.reserve(static_cast<std::size_t>(frames) * channels);

  const auto pattern = [=](std::uint64_t frame, std::uint16_t channel) {
    return IntegerPatternSample(bits != 0 ? bits : 24, frame, channel, seed);
  };
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < channels; ++channel) {
      file.expected.push_back(IntegerToFloat(bits != 0 ? bits : 24, pattern(frame, channel)));
    }
  }

  WavOptions wav_options;
  wav_options.extensible =
      channels > 2; // exercise WAVE_FORMAT_EXTENSIBLE on the multichannel files
  AiffOptions aiff_options;
  aiff_options.bits = static_cast<std::uint16_t>(bits);
  switch (layout) {
  case Layout::WavPcm8:
    WriteWav(
        file.path, WavSampleFormat::Pcm8, sample_rate, channels, frames,
        [&](std::uint64_t f, std::uint16_t c) { return pattern(f, c) + 128; }, wav_options);
    break;
  case Layout::WavPcm16:
    WriteWav(file.path, WavSampleFormat::Pcm16, sample_rate, channels, frames, pattern,
             wav_options);
    break;
  case Layout::WavPcm24:
    WriteWav(file.path, WavSampleFormat::Pcm24, sample_rate, channels, frames, pattern,
             wav_options);
    break;
  case Layout::WavPcm32:
    WriteWav(file.path, WavSampleFormat::Pcm32, sample_rate, channels, frames, pattern,
             wav_options);
    break;
  case Layout::WavFloat32:
    WriteWav(
        file.path, WavSampleFormat::Float32, sample_rate, channels, frames,
        [&](std::uint64_t f, std::uint16_t c) { return IntegerToFloat(24, pattern(f, c)); },
        wav_options);
    break;
  case Layout::WavFloat64:
    WriteWav(
        file.path, WavSampleFormat::Float64, sample_rate, channels, frames,
        [&](std::uint64_t f, std::uint16_t c) {
          return static_cast<double>(pattern(f, c)) / 8388608.0;
        },
        wav_options);
    break;
  case Layout::AiffPcm8:
  case Layout::AiffPcm16:
  case Layout::AiffPcm24:
  case Layout::AiffPcm32:
    WriteAiff(file.path, AiffFormat::Aiff, sample_rate, channels, frames, pattern, aiff_options);
    break;
  case Layout::AifcSowt16:
  case Layout::AifcSowt24:
    WriteAiff(file.path, AiffFormat::AifcSowt, sample_rate, channels, frames, pattern,
              aiff_options);
    break;
  case Layout::AifcTwos24:
    WriteAiff(file.path, AiffFormat::AifcTwos, sample_rate, channels, frames, pattern,
              aiff_options);
    break;
  case Layout::AifcFl32:
    WriteAiff(file.path, AiffFormat::AifcFl32, sample_rate, channels, frames,
              [&](std::uint64_t f, std::uint16_t c) { return IntegerToFloat(24, pattern(f, c)); });
    break;
  case Layout::AifcFl64:
    WriteAiff(file.path, AiffFormat::AifcFl64, sample_rate, channels, frames,
              [&](std::uint64_t f, std::uint16_t c) {
                return static_cast<double>(pattern(f, c)) / 8388608.0;
              });
    break;
  }
  return file;
}

// The corpus: every layout at 44.1, 48, 96 and 192 kHz in mono, stereo and 5.1.
inline std::vector<CorpusFile> WriteLosslessCorpus(const std::filesystem::path& dir) {
  constexpr Layout kLayouts[] = {Layout::WavPcm8,    Layout::WavPcm16,   Layout::WavPcm24,
                                 Layout::WavPcm32,   Layout::WavFloat32, Layout::WavFloat64,
                                 Layout::AiffPcm8,   Layout::AiffPcm16,  Layout::AiffPcm24,
                                 Layout::AiffPcm32,  Layout::AifcSowt16, Layout::AifcSowt24,
                                 Layout::AifcTwos24, Layout::AifcFl32,   Layout::AifcFl64};
  constexpr std::uint32_t kRates[] = {44100, 48000, 96000, 192000};
  constexpr std::uint16_t kChannels[] = {1, 2, 6};
  std::vector<CorpusFile> corpus;
  for (const Layout layout : kLayouts) {
    for (const std::uint32_t rate : kRates) {
      for (const std::uint16_t channels : kChannels) {
        corpus.push_back(WriteCorpusFile(dir, layout, rate, channels));
      }
    }
  }
  return corpus;
}

} // namespace orpheus::tests::lossless
