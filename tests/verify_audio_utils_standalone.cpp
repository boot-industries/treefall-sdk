// SPDX-License-Identifier: MIT
#include <orpheus/audio_file_reader.h>
#include <orpheus/channel_format.h>

#include <array>
#include <cstddef>
#include <cstdio>

namespace {

// MixMatrix::apply() must overwrite every output sample: callers may pass
// buffers that still hold the previous block.
bool applyOverwritesStaleOutput(const orpheus::MixMatrix& mix) {
  const std::array<float, 4> mono{0.5f, -0.25f, 1.0f, 0.0f};
  std::array<float, 4> left{};
  std::array<float, 4> right{};
  left.fill(9.0f);
  right.fill(9.0f);
  const float* inputs[] = {mono.data()};
  float* outputs[] = {left.data(), right.data()};

  mix.apply(inputs, outputs, mono.size());
  for (std::size_t frame = 0; frame < mono.size(); ++frame) {
    if (left[frame] != mono[frame] * mix.coefficients[0][0] ||
        right[frame] != mono[frame] * mix.coefficients[1][0]) {
      std::fprintf(stderr, "MixMatrix::apply left stale or wrong output at frame %zu\n", frame);
      return false;
    }
  }

  orpheus::MixMatrix no_inputs = mix;
  no_inputs.input_channels = 0;
  left.fill(9.0f);
  right.fill(9.0f);
  no_inputs.apply(inputs, outputs, mono.size());
  for (std::size_t frame = 0; frame < mono.size(); ++frame) {
    if (left[frame] != 0.0f || right[frame] != 0.0f) {
      std::fprintf(stderr, "MixMatrix::apply with no inputs left output at frame %zu\n", frame);
      return false;
    }
  }
  return true;
}

} // namespace

int main() {
  auto reader = orpheus::createAudioFileReader();
  if (reader != nullptr) {
    (void)reader->isOpen();
  }

  const auto mix = orpheus::MixMatrix::Upmix_Mono_to_Stereo();
  if (mix.input_channels != 1 || mix.output_channels != 2 || !applyOverwritesStaleOutput(mix)) {
    return 1;
  }

  const auto format = orpheus::ChannelFormat::Stereo();
  (void)format.num_channels;
  return 0;
}
