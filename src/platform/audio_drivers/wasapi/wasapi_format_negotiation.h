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

/// Device periods a shared-mode buffer holds at least. The render thread fills
/// the whole buffer on each wake, so a wake may run late by the buffer minus
/// one period before the device runs dry; two periods leave a full period.
inline constexpr int64_t kWASAPIMinimumBufferPeriods = 2;

/// Shared-mode buffer duration to request, in 100-ns units: the host's buffer
/// size at the stream rate, raised to kWASAPIMinimumBufferPeriods device
/// periods. A device period of zero or less (unknown) leaves the host's size.
constexpr int64_t wasapiSharedBufferDuration(uint32_t buffer_frames, uint32_t sample_rate,
                                             int64_t device_period) noexcept {
  if (sample_rate == 0) {
    return 0;
  }
  const int64_t requested = static_cast<int64_t>(10'000'000ULL * buffer_frames / sample_rate);
  const int64_t minimum = device_period > 0 ? device_period * kWASAPIMinimumBufferPeriods : 0;
  return requested > minimum ? requested : minimum;
}

/// Engine period, in frames, for an IAudioClient3 low-latency shared stream, or
/// zero to open the classic two-period buffer instead.
///
/// A host that asks for a buffer shorter than the engine's default period is
/// asking for low latency. The period is the smallest one the engine allows
/// that holds the request: a multiple of the fundamental period inside
/// [minimum, maximum]. When that is no shorter than the default period, or the
/// engine reports no shorter period at all, the low-latency stream gains
/// nothing and the classic buffer keeps its late-wake margin.
constexpr uint32_t wasapiLowLatencyEnginePeriod(uint32_t requested_frames, uint32_t default_period,
                                                uint32_t fundamental_period,
                                                uint32_t minimum_period,
                                                uint32_t maximum_period) noexcept {
  if (requested_frames == 0 || default_period == 0 || fundamental_period == 0 ||
      minimum_period == 0 || minimum_period > maximum_period || minimum_period >= default_period ||
      requested_frames >= default_period) {
    return 0;
  }
  const uint32_t wanted = requested_frames > minimum_period ? requested_frames : minimum_period;
  const uint64_t steps =
      (static_cast<uint64_t>(wanted) + fundamental_period - 1) / fundamental_period;
  const uint64_t period = steps * fundamental_period;
  if (period > maximum_period || period >= default_period) {
    return 0;
  }
  return static_cast<uint32_t>(period);
}

/// Whether the buffer an engine granted a low-latency stream leaves room for a
/// late wake: at least kWASAPIMinimumBufferPeriods engine periods. A shorter
/// buffer would run dry on every wake, so the stream opens the classic way.
constexpr bool wasapiLowLatencyBufferHoldsMargin(uint32_t buffer_frames,
                                                 uint32_t period_frames) noexcept {
  return period_frames != 0 && static_cast<uint64_t>(buffer_frames) >=
                                   static_cast<uint64_t>(period_frames) *
                                       static_cast<uint64_t>(kWASAPIMinimumBufferPeriods);
}

/// Whether a wake that finds the endpoint queue empty means the device ran
/// out of audio. `elapsed_ns` is the time since the queue was last topped up
/// to `queued_frames`. A device playing in real time cannot have needed more
/// than that time holds, so an empty queue on an on-time wake is an engine
/// that drains ahead in pulls larger than its period (Wine empties a
/// two-period queue in one pull), not a gap. Half a period of slack keeps a
/// queue that was consumed exactly, with nothing yet missing, from counting.
/// A zero sample rate (unknown) counts the wake.
constexpr bool wasapiEmptyQueueIsStarved(uint64_t elapsed_ns, uint32_t queued_frames,
                                         uint32_t period_frames, uint32_t sample_rate) noexcept {
  if (sample_rate == 0) {
    return true;
  }
  const uint64_t needed_frames =
      static_cast<uint64_t>(queued_frames) + static_cast<uint64_t>(period_frames) / 2u;
  return elapsed_ns >= needed_frames * 1'000'000'000ULL / sample_rate;
}

/// Stream position to continue from after a starved buffer: the device clock when it has run
/// past what was written, so the next block's host time follows the device again.
constexpr uint64_t wasapiRebasedStreamPosition(uint64_t frames_written,
                                               uint64_t played_frames) noexcept {
  return played_frames > frames_written ? played_frames : frames_written;
}

/// Host time, in nanoseconds, to pair with a device-clock position reading.
///
/// IAudioClock::GetPosition stamps its reading with the performance counter in
/// 100-ns units; that stamp is when the position was true, which can be a
/// device period before the call. It is used when it is plausible: not after
/// `now_ns` (the performance counter read right after the call) and no more
/// than a second before it. Anything else, a zero or a wrapped value from a
/// clock that computes it wrongly, falls back to `now_ns`.
constexpr uint64_t wasapiClockHostTime(uint64_t clock_stamp_100ns, uint64_t now_ns) noexcept {
  constexpr uint64_t kMaximumStampAge = 1'000'000'000ULL;
  constexpr uint64_t kLargestStamp = ~uint64_t{0} / 100u;
  if (clock_stamp_100ns != 0 && clock_stamp_100ns <= kLargestStamp) {
    const uint64_t stamp_ns = clock_stamp_100ns * 100u;
    if (stamp_ns <= now_ns && now_ns - stamp_ns <= kMaximumStampAge) {
      return stamp_ns;
    }
  }
  return now_ns;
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
  Closest,   ///< Initialize with the format the device proposed, at the requested rate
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
/// The stream is opened at the endpoint's own channel count, so a device that
/// proposes a different count than its mix format is refused. The client rate
/// is always the requested one: the host's transport runs at it. A device that
/// proposes its own mix rate keeps the request and the engine converts it
/// (AUTOCONVERTPCM with the default sample-rate-conversion quality); a proposal
/// at the requested rate in another encoding is used as proposed; a proposal
/// at any other rate is refused with NotSupported.
constexpr WASAPIFormatChoice chooseWASAPIFormat(const WASAPIFormatOffer& offer) noexcept {
  switch (offer.support) {
  case WASAPIFormatSupport::Exact:
    return {SessionGraphError::OK, WASAPIFormatSource::Requested,
            wasapiRateConversionFlags(offer.requested_rate, offer.mix_rate)};
  case WASAPIFormatSupport::Closest:
    if (offer.closest_channels != offer.requested_channels) {
      return {SessionGraphError::InvalidParameter, WASAPIFormatSource::None, 0u};
    }
    if (offer.closest_rate == offer.requested_rate) {
      return {SessionGraphError::OK, WASAPIFormatSource::Closest,
              wasapiRateConversionFlags(offer.closest_rate, offer.mix_rate)};
    }
    if (offer.closest_rate == offer.mix_rate) {
      return {SessionGraphError::OK, WASAPIFormatSource::Requested,
              wasapiRateConversionFlags(offer.requested_rate, offer.mix_rate)};
    }
    return {SessionGraphError::NotSupported, WASAPIFormatSource::None, 0u};
  case WASAPIFormatSupport::Unsupported:
    return {SessionGraphError::InvalidParameter, WASAPIFormatSource::None, 0u};
  case WASAPIFormatSupport::Failed:
    break;
  }
  return {SessionGraphError::NotReady, WASAPIFormatSource::None, 0u};
}

} // namespace orpheus::detail
