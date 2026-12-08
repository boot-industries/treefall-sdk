// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver_manager.h>

#include <cstdint>
#include <string>
#include <vector>

namespace orpheus::detail {

/// Where the channel count and sample rate of an endpoint came from.
enum class WasapiFormatSource : uint8_t {
  /// No readable format: the endpoint exists but its facts are unknown.
  Unknown,
  /// `IAudioClient::GetMixFormat` on the activated endpoint.
  MixFormat,
  /// `PKEY_AudioEngine_DeviceFormat` in the endpoint's property store.
  DeviceFormatProperty,
};

/// Channel count and sample rate read from one format source. A reading is
/// usable only when both are known; a half-read format is treated as unread.
struct WasapiFormatReading {
  uint32_t channels = 0;
  uint32_t sample_rate = 0;

  bool usable() const {
    return channels != 0 && sample_rate != 0;
  }
};

/// What the Windows reader managed to learn about one render endpoint. Every
/// field except `endpoint_id` may be missing: an endpoint held in exclusive mode
/// by another application, or served by a failing driver, refuses activation.
struct WasapiEndpointReadings {
  /// MMDevice endpoint id without the `wasapi:` prefix. Never empty.
  std::string endpoint_id;
  /// Friendly name; empty when the property store could not supply it.
  std::string friendly_name;
  bool is_default = false;
  /// From the activated audio client; unusable when activation or
  /// `GetMixFormat` failed.
  WasapiFormatReading mix_format{};
  /// From the property store; unusable when the property is absent or invalid.
  WasapiFormatReading device_format{};
  /// Default shared-mode engine period in frames, or 0 when unknown.
  uint32_t default_period_frames = 0;
  /// Shortest shared-mode engine period `IAudioClient3` offers, in frames, or 0
  /// when the endpoint has no `IAudioClient3` or did not report one.
  uint32_t minimum_period_frames = 0;
  /// Sample rates the audio client confirmed. Empty when none were probed.
  std::vector<uint32_t> verified_sample_rates;
  /// Buffer sizes in frames the audio client reported. Empty when unknown.
  std::vector<uint32_t> buffer_sizes;
};

/// Facts the Windows enumerator reads from one render endpoint, kept beside the
/// public device info so the capability projection is host-neutral.
struct WasapiEndpointFacts {
  AudioDeviceInfo info{};
  /// Shared-mode mix sample rate of the endpoint, or 0 when unknown.
  uint32_t mix_sample_rate = 0;
  /// Default shared-mode engine period in frames, or 0 when unknown.
  uint32_t default_period_frames = 0;
  /// Shortest shared-mode engine period, in frames, or 0 when unknown.
  uint32_t minimum_period_frames = 0;
  /// Which source supplied the channel count and sample rate.
  WasapiFormatSource format_source = WasapiFormatSource::Unknown;
};

/// Decides which source supplies an endpoint's channel count and sample rate.
///
/// The activated mix format wins. When it is unusable the device-format
/// property supplies both values. When neither is usable the facts are
/// unknown: zero channels and no rate, never a guess. Sample rates are the
/// verified ones plus the rate of the chosen format; buffer sizes are the
/// reported ones. Both lists are sorted and free of duplicates and zeros.
WasapiEndpointFacts makeWasapiEndpointFacts(const WasapiEndpointReadings& readings);

/// Projects one WASAPI render endpoint onto the public capability record.
///
/// `info.deviceId` is already the `wasapi:`-prefixed backend identifier. The
/// shared-mode engine converts the sample rate, so the common session rates are
/// offered together with the mix rate. `smallestPeriodFrames` is the shortest
/// engine period a stream on the endpoint can open at. Buffer sizes below it
/// are not offered; an empty list means every standard size is below it, which
/// hosts treat as unconstrained.
AudioEndpointCapabilities makeWasapiEndpointCapabilities(const AudioDeviceInfo& info,
                                                         uint32_t mixSampleRate,
                                                         uint32_t smallestPeriodFrames);

/// Projects endpoint facts onto the public capability record.
///
/// Facts with a known format use the projection above, with the engine's
/// shortest period when it offers one below its default (a low-latency stream
/// can open at it) and its default period otherwise. Unknown facts keep the
/// endpoint listed as an output with `FormatUnavailable`, with no channels,
/// sample rates or buffer sizes and a zero nominal rate.
AudioEndpointCapabilities makeWasapiEndpointCapabilities(const WasapiEndpointFacts& facts);

} // namespace orpheus::detail
