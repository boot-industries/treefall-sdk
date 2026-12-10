// SPDX-License-Identifier: MIT
#pragma once

#include "../../src/core/transport/transport_controller.h"

#include <orpheus/audio_driver.h>

#include <atomic>

namespace orpheus::tests::support {

/// Adapter that connects a TransportController to an IAudioCallback driver.
class TransportAudioAdapter : public orpheus::IAudioCallback {
public:
  explicit TransportAudioAdapter(TransportController* transport) : m_transport(transport) {}

  void processAudio(const AudioProcessBlock& block) noexcept override {
    if (m_transport) {
      TransportTimeReference reference;
      reference.device_sample_position = block.device_sample_position;
      reference.host_time_nanoseconds = block.host_time_nanoseconds;
      reference.discontinuity = block.discontinuity;
      m_transport->processAudioWithTimeReference(block.output_buffers, block.num_output_channels,
                                                 block.num_frames, reference);
    }

    m_callback_count.fetch_add(1, std::memory_order_relaxed);
  }

  int getCallbackCount() const {
    return m_callback_count.load(std::memory_order_relaxed);
  }

private:
  TransportController* m_transport;
  std::atomic<int> m_callback_count{0};
};

} // namespace orpheus::tests::support
