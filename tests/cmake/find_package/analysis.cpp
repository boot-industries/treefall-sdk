// SPDX-License-Identifier: MIT
#include <orpheus/audio_analysis.h>
#include <orpheus/directional_sample_rate_converter.h>

#include <array>

int main() {
  constexpr std::array<float, 8> impulse{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  const auto spectrum = orpheus::analysis::magnitudeSpectrum(
      impulse.data(), impulse.size(), 48000, orpheus::analysis::WindowType::Rectangular);
  if (spectrum.fftSize != impulse.size() || spectrum.magnitudes.empty()) {
    return 1;
  }

  using Converter = orpheus::audio_utils::DirectionalSampleRateConverter;
  orpheus::audio_utils::DirectionalSrcConfig config;
  config.input_rate = 48000;
  config.output_rate = 96000;
  config.channels = Converter::kMaxChannels;
  config.max_input_frames = 64;
  config.max_output_frames = 64;
  config.fifo_capacity_frames = 1024;
  Converter converter;
  return Converter::supportsRates(48000, 96000) && !Converter::supportsRates(96000, 192000) &&
                 converter.prepare(config) == orpheus::SessionGraphError::OK
             ? 0
             : 2;
}
