// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/errors.h>

#include <cstdint>

namespace orpheus::detail {

/// Values of AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM and
/// AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY. The Windows driver asserts they
/// match the platform headers, so the decision below stays host-neutral.
inline constexpr uint32_t kWASAPIStreamFlagAutoConvertPcm = 0x80000000u;
inline constexpr uint32_t kWASAPIStreamFlagSrcDefaultQuality = 0x08000000u;

/// Stream flags that let the shared-mode engine convert a client stream whose
/// rate differs from the device mix rate. Zero when the rates agree or either
/// is unknown.
constexpr uint32_t wasapiRateConversionFlags(uint32_t stream_rate, uint32_t mix_rate) noexcept {
  return stream_rate != 0 && mix_rate != 0 && stream_rate != mix_rate
             ? kWASAPIStreamFlagAutoConvertPcm | kWASAPIStreamFlagSrcDefaultQuality
             : 0u;
}

/// What IAudioClient::IsFormatSupported said about the requested format.
enum class WASAPIFormatSupport : uint8_t {
  Exact,       ///< S_OK
  Closest,     ///< S_FALSE with a closest-match format
  Unsupported, ///< S_FALSE without a closest match, or any other success code
  Failed,      ///< A failure HRESULT
};

enum class WASAPIFormatSource : uint8_t {
  None,      ///< The request is refused; see `error`
  Requested, ///< Initialize with the self-authored request
  Closest,   ///< Initialize with the format the device proposed
};

struct WASAPIFormatOffer {
  WASAPIFormatSupport support{WASAPIFormatSupport::Failed};
  uint32_t mix_rate{0};
  uint32_t requested_rate{0};
  uint16_t requested_channels{0};
  uint32_t closest_rate{0};
  uint16_t closest_channels{0};
};

struct WASAPIFormatChoice {
  SessionGraphError error{SessionGraphError::InvalidParameter};
  WASAPIFormatSource source{WASAPIFormatSource::None};
  /// Stream flags to pass to Initialize in addition to the driver's own.
  uint32_t stream_flags{0};
};

/// Chooses the shared-mode format to initialize with.
///
/// The channel count is always exact: a device that proposes a different
/// channel count is refused, because a host-routed physical map must not be
/// silently remixed. A rate-only difference is not a refusal: the request is
/// kept and the engine converts it (AUTOCONVERTPCM with the default
/// sample-rate-conversion quality).
constexpr WASAPIFormatChoice chooseWASAPIFormat(const WASAPIFormatOffer& offer) noexcept {
  switch (offer.support) {
  case WASAPIFormatSupport::Exact:
    return {SessionGraphError::OK, WASAPIFormatSource::Requested,
            wasapiRateConversionFlags(offer.requested_rate, offer.mix_rate)};
  case WASAPIFormatSupport::Closest:
    if (offer.closest_channels != offer.requested_channels) {
      return {SessionGraphError::InvalidParameter, WASAPIFormatSource::None, 0u};
    }
    if (offer.requested_rate != offer.mix_rate && offer.closest_rate == offer.mix_rate) {
      return {SessionGraphError::OK, WASAPIFormatSource::Requested,
              wasapiRateConversionFlags(offer.requested_rate, offer.mix_rate)};
    }
    return {SessionGraphError::OK, WASAPIFormatSource::Closest,
            wasapiRateConversionFlags(offer.closest_rate, offer.mix_rate)};
  case WASAPIFormatSupport::Unsupported:
    return {SessionGraphError::InvalidParameter, WASAPIFormatSource::None, 0u};
  case WASAPIFormatSupport::Failed:
    break;
  }
  return {SessionGraphError::NotReady, WASAPIFormatSource::None, 0u};
}

} // namespace orpheus::detail
