// SPDX-License-Identifier: MIT
//
// Developer tool, built with the tests and never run by ctest: writes the source WAV files the
// committed audio fixtures were encoded from, plus sources.json describing each one.
// tools/make_audio_fixtures.py builds and runs it, then runs the encoders.
//
//   make_audio_fixture_sources <output-dir>
//
// Every source is a pure function of the generators in tests/support/synth.hpp, so a test
// regenerates the exact signal a fixture was made from:
//   integer_pattern  IntegerPatternSample(bits, frame, channel, seed); lossless (FLAC) twins.
//   tonal_test_signal GenerateTonalTestSignal(rate, channels, frames), rounded to 16-bit PCM for
//                    the encoders; the marker (tone-burst onset) is
//                    TonalLayout(frames).marker_frame.

#include "../support/synth.hpp"
#include "../support/wav_write.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using orpheus::tests::support::GenerateTonalTestSignal;
using orpheus::tests::support::IntegerPatternSample;
using orpheus::tests::support::TonalLayout;
using orpheus::tests::support::WavOptions;
using orpheus::tests::support::WavSampleFormat;
using orpheus::tests::support::WriteWav;

struct SourceSpec {
  const char* name;
  bool tonal;
  int bits; // integer pattern only; tonal sources are written as 16-bit PCM
  std::uint32_t sample_rate;
  std::uint16_t channels;
  std::uint64_t frames;
  std::uint64_t seed;
  bool streaming_header; // RIFF and data sizes 0xFFFFFFFF, as when a pipe feeds an encoder
};

constexpr SourceSpec kSources[] = {
    // Lossless twins for FLAC.
    {"int_16bit_mono_44100", false, 16, 44100, 1, 5555, 1, false},
    {"int_16bit_stereo_48000", false, 16, 48000, 2, 4321, 2, false},
    {"int_24bit_stereo_96000", false, 24, 96000, 2, 3000, 3, false},
    {"int_16bit_6ch_48000", false, 16, 48000, 6, 1300, 4, false},
    {"int_24bit_6ch_44100", false, 24, 44100, 6, 1200, 5, false},
    {"int_24bit_8ch_48000", false, 24, 48000, 8, 1100, 6, false},
    {"int_16bit_stereo_192000", false, 16, 192000, 2, 3500, 7, false},
    {"int_24bit_mono_192000", false, 24, 192000, 1, 3000, 8, false},
    {"int_16bit_stereo_44100", false, 16, 44100, 2, 5000, 9, false},
    {"int_24bit_mono_48000", false, 24, 48000, 1, 4100, 10, false},
    {"int_16bit_stereo_44100_unknown", false, 16, 44100, 2, 3333, 11, true},
    // Tonal signal for the lossy codecs.
    {"tonal_44100_2ch_44100", true, 16, 44100, 2, 44100, 0, false},
    {"tonal_48000_2ch_48000", true, 16, 48000, 2, 48000, 0, false},
    {"tonal_44100_2ch_35000", true, 16, 44100, 2, 35000, 0, false},
    {"tonal_22050_1ch_22050", true, 16, 22050, 1, 22050, 0, false},
    {"tonal_11025_1ch_9000", true, 16, 11025, 1, 9000, 0, false},
    {"tonal_44100_2ch_30000", true, 16, 44100, 2, 30000, 0, false},
    {"tonal_44100_2ch_26000", true, 16, 44100, 2, 26000, 0, false},
    {"tonal_44100_2ch_28000", true, 16, 44100, 2, 28000, 0, false},
    {"tonal_44100_2ch_20000", true, 16, 44100, 2, 20000, 0, false},
    {"tonal_44100_1ch_43210", true, 16, 44100, 1, 43210, 0, false},
    {"tonal_48000_2ch_47001", true, 16, 48000, 2, 47001, 0, false},
    {"tonal_48000_1ch_36000", true, 16, 48000, 1, 36000, 0, false},
    {"tonal_48000_6ch_24000", true, 16, 48000, 6, 24000, 0, false},
};

std::int16_t Quantize(float value) {
  const double scaled = std::round(static_cast<double>(value) * 32768.0);
  return static_cast<std::int16_t>(std::fmax(-32768.0, std::fmin(32767.0, scaled)));
}

WavOptions OptionsFor(const SourceSpec& spec) {
  WavOptions options;
  options.extensible = spec.channels > 2; // flac and the AAC encoders need a mask beyond stereo
  if (spec.streaming_header) {
    options.size_fields = orpheus::tests::support::WavSizeFields::Max;
  }
  return options;
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <output-dir>\n", argv[0]);
    return 2;
  }
  try {
    const std::filesystem::path dir(argv[1]);
    std::filesystem::create_directories(dir);
    std::string json = "{\n  \"schema\": 1,\n  \"sources\": [\n";
    bool first = true;
    for (const SourceSpec& spec : kSources) {
      const std::filesystem::path path = dir / (std::string(spec.name) + ".wav");
      const WavSampleFormat format =
          spec.bits == 24 ? WavSampleFormat::Pcm24 : WavSampleFormat::Pcm16;
      std::int64_t marker = -1;
      std::string generator;
      std::string parameters;
      if (spec.tonal) {
        const std::vector<float> signal =
            GenerateTonalTestSignal(spec.sample_rate, spec.channels, spec.frames);
        const std::uint16_t channels = spec.channels;
        WriteWav(
            path, format, spec.sample_rate, channels, spec.frames,
            [&](std::uint64_t frame, std::uint16_t channel) {
              return Quantize(signal[static_cast<std::size_t>(frame) * channels + channel]);
            },
            OptionsFor(spec));
        marker = static_cast<std::int64_t>(TonalLayout(spec.frames).marker_frame);
        generator = "tonal_test_signal";
        parameters = "rounded to 16-bit PCM";
      } else {
        WriteWav(
            path, format, spec.sample_rate, spec.channels, spec.frames,
            [&](std::uint64_t frame, std::uint16_t channel) {
              return IntegerPatternSample(spec.bits, frame, channel, spec.seed);
            },
            OptionsFor(spec));
        generator = "integer_pattern";
        parameters = "bits=" + std::to_string(spec.bits) + ";seed=" + std::to_string(spec.seed);
      }
      if (!first) {
        json += ",\n";
      }
      first = false;
      json += "    {\"name\": \"" + std::string(spec.name) + "\", \"file\": \"" + spec.name +
              ".wav\", \"generator\": \"" + generator + "\", \"parameters\": \"" + parameters +
              "\", \"sample_rate\": " + std::to_string(spec.sample_rate) +
              ", \"channels\": " + std::to_string(spec.channels) +
              ", \"frames\": " + std::to_string(spec.frames) +
              ", \"bits\": " + std::to_string(spec.bits) +
              ", \"extensible\": " + (OptionsFor(spec).extensible ? "true" : "false") +
              ", \"streaming_header\": " + (spec.streaming_header ? "true" : "false") +
              ", \"marker_frame\": " + std::to_string(marker) + "}";
    }
    json += "\n  ]\n}\n";
    std::ofstream out(dir / "sources.json", std::ios::binary);
    out << json;
    if (!out) {
      throw std::runtime_error("cannot write sources.json");
    }
  } catch (const std::exception& error) {
    std::fprintf(stderr, "error: %s\n", error.what());
    return 1;
  }
  return 0;
}
