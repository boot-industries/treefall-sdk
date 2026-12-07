// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver_manager.h>

#include <cstdint>

namespace orpheus::detail {

/// Facts the Windows enumerator reads from one render endpoint, kept beside the
/// public device info so the capability projection is host-neutral.
struct WasapiEndpointFacts {
  AudioDeviceInfo info{};
  /// Shared-mode mix sample rate of the endpoint.
  uint32_t mix_sample_rate = 0;
  /// Default shared-mode engine period in frames, or 0 when unknown.
  uint32_t default_period_frames = 0;
};

/// Projects one WASAPI render endpoint onto the public capability record.
///
/// `info.deviceId` is already the `wasapi:`-prefixed backend identifier. The
/// shared-mode engine converts the sample rate, so the common session rates are
/// offered together with the mix rate. Buffer sizes below the engine period are
/// not offered; an empty list means every standard size is below the engine
/// period, which hosts treat as unconstrained.
AudioEndpointCapabilities makeWasapiEndpointCapabilities(const AudioDeviceInfo& info,
                                                         uint32_t mixSampleRate,
                                                         uint32_t defaultPeriodFrames);

} // namespace orpheus::detail
