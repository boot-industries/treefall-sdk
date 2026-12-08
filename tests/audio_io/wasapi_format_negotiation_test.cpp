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

TEST(WASAPIFormatNegotiationTest, ClosestWithADifferentRateThatIsNotTheMixRateIsUsedAsProposed) {
  auto proposed = offer(detail::WASAPIFormatSupport::Closest, 48000, 44100);
  proposed.closest_rate = 32000;
  const auto choice = detail::chooseWASAPIFormat(proposed);
  EXPECT_EQ(choice.error, SessionGraphError::OK);
  EXPECT_EQ(choice.source, detail::WASAPIFormatSource::Closest);
  EXPECT_EQ(choice.stream_flags, kBothConversionFlags);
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
