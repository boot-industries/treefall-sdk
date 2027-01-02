// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <cstdint>

#include "../../src/platform/audio_drivers/wasapi/wasapi_format_negotiation.h"

namespace orpheus {
namespace {

// The shared-mode format decision the Windows runtime applies to the answer of
// IAudioClient::IsFormatSupported. It is host-neutral, so it is verified on
// every platform; the COM calls around it are covered by the Windows driver
// test and the hardware acceptance record.

constexpr uint32_t kBothConversionFlags =
    detail::kWASAPIStreamFlagAutoConvertPcm | detail::kWASAPIStreamFlagSrcDefaultQuality;

detail::WASAPIFormatOffer offer(detail::WASAPIFormatSupport support, uint32_t requested_rate,
                                uint32_t mix_rate) {
  detail::WASAPIFormatOffer result;
  result.support = support;
  result.mix_rate = mix_rate;
  result.requested_rate = requested_rate;
  result.requested_channels = 2;
  result.closest_rate = mix_rate;
  result.closest_channels = 2;
  return result;
}

TEST(WASAPIFormatNegotiationTest, StreamFlagValuesAreThePlatformConstants) {
  EXPECT_EQ(detail::kWASAPIStreamFlagAutoConvertPcm, 0x80000000u);
  EXPECT_EQ(detail::kWASAPIStreamFlagSrcDefaultQuality, 0x08000000u);
}

TEST(WASAPIFormatNegotiationTest, RateConversionFlagsNeedADifferingKnownRate) {
  EXPECT_EQ(detail::wasapiRateConversionFlags(48000, 44100), kBothConversionFlags);
  EXPECT_EQ(detail::wasapiRateConversionFlags(48000, 48000), 0u);
  EXPECT_EQ(detail::wasapiRateConversionFlags(48000, 0), 0u);
  EXPECT_EQ(detail::wasapiRateConversionFlags(0, 48000), 0u);
}

TEST(WASAPIFormatNegotiationTest, SharedBufferHoldsAtLeastTwoDevicePeriods) {
  // 512 frames at 48 kHz is 10.67 ms, barely more than a 10 ms device period.
  EXPECT_EQ(detail::wasapiSharedBufferDuration(512, 48000, 100'000), 200'000);
  // A host buffer already longer than two periods is kept.
  EXPECT_EQ(detail::wasapiSharedBufferDuration(2048, 48000, 100'000), 426'666);
  // An unknown device period leaves the host's size; an unknown rate gives zero.
  EXPECT_EQ(detail::wasapiSharedBufferDuration(512, 48000, 0), 106'666);
  EXPECT_EQ(detail::wasapiSharedBufferDuration(512, 0, 100'000), 0);
}

TEST(WASAPIFormatNegotiationTest, LowLatencyPeriodIsTheSmallestAllowedOneThatHoldsTheRequest) {
  // A 48 kHz engine: 480-frame default period, 32-frame steps, 128 to 480.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(128, 480, 32, 128, 480), 128u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(256, 480, 32, 128, 480), 256u);
  // A request between two steps takes the next one up.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(300, 480, 32, 128, 480), 320u);
  // A request below the engine's minimum is raised to it.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(64, 480, 32, 128, 480), 128u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(100, 480, 48, 144, 480), 144u);
}

TEST(WASAPIFormatNegotiationTest, LowLatencyIsDeclinedWhenItWouldNotShortenThePeriod) {
  // A host buffer at or above the default period keeps the two-period buffer.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(480, 480, 32, 128, 480), 0u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(512, 480, 32, 128, 480), 0u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(2048, 480, 32, 128, 480), 0u);
  // So does a request whose next step up is the default period itself.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(470, 480, 32, 128, 480), 0u);
  // An engine with no period shorter than its default has nothing to offer.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(128, 480, 480, 480, 480), 0u);
  // A step above the engine's maximum cannot be opened.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(200, 480, 32, 128, 160), 0u);
  // Unknown or inconsistent engine figures never select a period.
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(0, 480, 32, 128, 480), 0u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(128, 0, 32, 128, 480), 0u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(128, 480, 0, 128, 480), 0u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(128, 480, 32, 0, 480), 0u);
  EXPECT_EQ(detail::wasapiLowLatencyEnginePeriod(128, 480, 32, 256, 128), 0u);
}

TEST(WASAPIFormatNegotiationTest, ClockHostTimeUsesThePositionStampOnlyWhenItIsPlausible) {
  constexpr uint64_t kNow = 500'000'000'000ULL;
  // A stamp a few milliseconds old is when the position was true.
  EXPECT_EQ(detail::wasapiClockHostTime(4'999'900'000ULL, kNow), 499'990'000'000ULL);
  EXPECT_EQ(detail::wasapiClockHostTime(5'000'000'000ULL, kNow), kNow);
  // Exactly one second old is still accepted; older is not.
  EXPECT_EQ(detail::wasapiClockHostTime(4'990'000'000ULL, kNow), 499'000'000'000ULL);
  EXPECT_EQ(detail::wasapiClockHostTime(4'989'999'999ULL, kNow), kNow);
  // A stamp from the future, a zero, and a wrapped value fall back to now.
  EXPECT_EQ(detail::wasapiClockHostTime(5'000'000'001ULL, kNow), kNow);
  EXPECT_EQ(detail::wasapiClockHostTime(0, kNow), kNow);
  EXPECT_EQ(detail::wasapiClockHostTime(18'446'652'336'353'632'616ULL, kNow), kNow);
  EXPECT_EQ(detail::wasapiClockHostTime(~uint64_t{0} / 100u + 1u, kNow), kNow);
}

TEST(WASAPIFormatNegotiationTest, ALowLatencyBufferMustHoldTwoPeriods) {
  EXPECT_TRUE(detail::wasapiLowLatencyBufferHoldsMargin(256, 128));
  EXPECT_TRUE(detail::wasapiLowLatencyBufferHoldsMargin(1056, 128));
  // One period queued leaves nothing for a late wake.
  EXPECT_FALSE(detail::wasapiLowLatencyBufferHoldsMargin(128, 128));
  EXPECT_FALSE(detail::wasapiLowLatencyBufferHoldsMargin(255, 128));
  EXPECT_FALSE(detail::wasapiLowLatencyBufferHoldsMargin(0, 128));
  EXPECT_FALSE(detail::wasapiLowLatencyBufferHoldsMargin(512, 0));
}

TEST(WASAPIFormatNegotiationTest, AnEmptyQueueIsStarvedOnlyWhenTheWakeIsLate) {
  constexpr uint64_t kMs = 1'000'000ULL;
  // Classic stream: 960 frames queued (20 ms), 480-frame period. A wake at
  // 20 ms found the queue consumed exactly; at 30 ms a pull went short.
  EXPECT_FALSE(detail::wasapiEmptyQueueIsStarved(10 * kMs, 960, 480, 48000));
  EXPECT_FALSE(detail::wasapiEmptyQueueIsStarved(20 * kMs, 960, 480, 48000));
  EXPECT_TRUE(detail::wasapiEmptyQueueIsStarved(25 * kMs, 960, 480, 48000));
  EXPECT_TRUE(detail::wasapiEmptyQueueIsStarved(30 * kMs, 960, 480, 48000));
  // Low-latency stream: 256 queued, 128-frame period (2.67 ms ticks).
  EXPECT_FALSE(detail::wasapiEmptyQueueIsStarved(5'333'333ULL, 256, 128, 48000));
  EXPECT_TRUE(detail::wasapiEmptyQueueIsStarved(8 * kMs, 256, 128, 48000));
  // Wine drains a 512-frame queue in one pull every 10.67 ms: on-time wakes
  // are not gaps, a wake two pulls late is.
  EXPECT_FALSE(detail::wasapiEmptyQueueIsStarved(11 * kMs, 512, 256, 48000));
  EXPECT_TRUE(detail::wasapiEmptyQueueIsStarved(22 * kMs, 512, 256, 48000));
  // An unknown period leaves no slack; an unknown rate counts the wake.
  EXPECT_FALSE(detail::wasapiEmptyQueueIsStarved(19 * kMs, 960, 0, 48000));
  EXPECT_TRUE(detail::wasapiEmptyQueueIsStarved(20 * kMs, 960, 0, 48000));
  EXPECT_TRUE(detail::wasapiEmptyQueueIsStarved(0, 960, 480, 0));
}

TEST(WASAPIFormatNegotiationTest, AStarvedStreamContinuesFromTheDeviceClockOnlyWhenItIsAhead) {
  // The device ran 960 frames past the last one written: the gap is skipped.
  EXPECT_EQ(detail::wasapiRebasedStreamPosition(1920, 2880), 2880u);
  // A clock that stopped with the queue, or lags it, leaves the position alone.
  EXPECT_EQ(detail::wasapiRebasedStreamPosition(1920, 1920), 1920u);
  EXPECT_EQ(detail::wasapiRebasedStreamPosition(1920, 1440), 1920u);
}

TEST(WASAPIFormatNegotiationTest, MatchingRateInitializesWithoutConversion) {
  const auto choice =
      detail::chooseWASAPIFormat(offer(detail::WASAPIFormatSupport::Exact, 48000, 48000));
  EXPECT_EQ(choice.error, SessionGraphError::OK);
  EXPECT_EQ(choice.source, detail::WASAPIFormatSource::Requested);
  EXPECT_EQ(choice.stream_flags, 0u);
}

TEST(WASAPIFormatNegotiationTest, RateOnlyDifferenceKeepsTheRequestAndSetsBothConversionFlags) {
  // The device proposes its own mix rate: the request is kept and converted.
  const auto choice =
      detail::chooseWASAPIFormat(offer(detail::WASAPIFormatSupport::Closest, 48000, 44100));
  EXPECT_EQ(choice.error, SessionGraphError::OK);
  EXPECT_EQ(choice.source, detail::WASAPIFormatSource::Requested);
  EXPECT_EQ(choice.stream_flags, kBothConversionFlags);

  // An exact answer for a different rate is flagged the same way.
  const auto exact =
      detail::chooseWASAPIFormat(offer(detail::WASAPIFormatSupport::Exact, 96000, 48000));
  EXPECT_EQ(exact.source, detail::WASAPIFormatSource::Requested);
  EXPECT_EQ(exact.stream_flags, kBothConversionFlags);
}

TEST(WASAPIFormatNegotiationTest, ChannelCountStaysExact) {
  auto mismatch = offer(detail::WASAPIFormatSupport::Closest, 48000, 44100);
  mismatch.closest_channels = 8;
  auto choice = detail::chooseWASAPIFormat(mismatch);
  EXPECT_EQ(choice.error, SessionGraphError::InvalidParameter);
  EXPECT_EQ(choice.source, detail::WASAPIFormatSource::None);
  EXPECT_EQ(choice.stream_flags, 0u);

  // A different channel count is refused even when the rates agree.
  auto same_rate = offer(detail::WASAPIFormatSupport::Closest, 48000, 48000);
  same_rate.closest_channels = 6;
  EXPECT_EQ(detail::chooseWASAPIFormat(same_rate).error, SessionGraphError::InvalidParameter);
}

TEST(WASAPIFormatNegotiationTest, ClosestWithARateThatIsNeitherTheRequestNorTheMixIsRefused) {
  // A 32 kHz client stream would consume the host's 48 kHz transport at two
  // thirds speed; converting it to the mix rate does not repair that.
  auto proposed = offer(detail::WASAPIFormatSupport::Closest, 48000, 44100);
  proposed.closest_rate = 32000;
  const auto choice = detail::chooseWASAPIFormat(proposed);
  EXPECT_EQ(choice.error, SessionGraphError::NotSupported);
  EXPECT_EQ(choice.source, detail::WASAPIFormatSource::None);
  EXPECT_EQ(choice.stream_flags, 0u);

  // The same refusal when the request is the mix rate and the proposal is not.
  auto at_mix = offer(detail::WASAPIFormatSupport::Closest, 48000, 48000);
  at_mix.closest_rate = 44100;
  EXPECT_EQ(detail::chooseWASAPIFormat(at_mix).error, SessionGraphError::NotSupported);
}

TEST(WASAPIFormatNegotiationTest, ClosestAtTheRequestedRateIsUsedAsProposed) {
  // Another encoding at the requested rate: the device's descriptor is used,
  // converted to a differing mix rate like the request would be.
  auto converted = offer(detail::WASAPIFormatSupport::Closest, 48000, 44100);
  converted.closest_rate = 48000;
  const auto choice = detail::chooseWASAPIFormat(converted);
  EXPECT_EQ(choice.error, SessionGraphError::OK);
  EXPECT_EQ(choice.source, detail::WASAPIFormatSource::Closest);
  EXPECT_EQ(choice.stream_flags, kBothConversionFlags);

  const auto native =
      detail::chooseWASAPIFormat(offer(detail::WASAPIFormatSupport::Closest, 48000, 48000));
  EXPECT_EQ(native.error, SessionGraphError::OK);
  EXPECT_EQ(native.source, detail::WASAPIFormatSource::Closest);
  EXPECT_EQ(native.stream_flags, 0u);
}

TEST(WASAPIFormatNegotiationTest, UnsupportedAndFailedAnswersAreDistinguished) {
  const auto unsupported =
      detail::chooseWASAPIFormat(offer(detail::WASAPIFormatSupport::Unsupported, 48000, 48000));
  EXPECT_EQ(unsupported.error, SessionGraphError::InvalidParameter);
  EXPECT_EQ(unsupported.source, detail::WASAPIFormatSource::None);

  const auto failed =
      detail::chooseWASAPIFormat(offer(detail::WASAPIFormatSupport::Failed, 48000, 48000));
  EXPECT_EQ(failed.error, SessionGraphError::NotReady);
  EXPECT_EQ(failed.source, detail::WASAPIFormatSource::None);
}

} // namespace
} // namespace orpheus
