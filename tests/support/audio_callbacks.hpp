// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace orpheus::tests::support {

/// Audio callback that renders silence into every output buffer and counts its invocations.
class CountingSilenceCallback : public orpheus::IAudioCallback {
public:
  void processAudio(const AudioProcessBlock& block) noexcept override {
    calls.fetch_add(1, std::memory_order_relaxed);
    for (uint16_t channel = 0; channel < block.num_output_channels; ++channel) {
      std::fill_n(block.output_buffers[channel], static_cast<size_t>(block.num_frames), 0.0f);
    }
  }

  int getCallbackCount() const {
    return static_cast<int>(calls.load(std::memory_order_relaxed));
  }

  std::atomic<uint32_t> calls{0};
};

} // namespace orpheus::tests::support
