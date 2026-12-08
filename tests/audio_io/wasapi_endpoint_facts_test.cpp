// SPDX-License-Identifier: MIT
#include "wasapi/wasapi_endpoint_catalog.h"

#include <gtest/gtest.h>

#include <vector>

namespace orpheus {
namespace {

using detail::makeWasapiEndpointCapabilities;
using detail::makeWasapiEndpointFacts;
using detail::WasapiEndpointFacts;
using detail::WasapiEndpointReadings;
using detail::WasapiFormatSource;

WasapiEndpointReadings readings() {
  WasapiEndpointReadings result;
  result.endpoint_id = "{0.0.0.00000000}.{abc}";
  result.friendly_name = "Speakers (Test Audio)";
  return result;
}

TEST(WasapiEndpointFactsTest, MixFormatSuppliesChannelsAndRate) {
  auto input = readings();
  input.is_default = true;
  input.mix_format = {2, 48000};
  input.default_period_frames = 480;

  const WasapiEndpointFacts facts = makeWasapiEndpointFacts(input);
  EXPECT_EQ(facts.format_source, WasapiFormatSource::MixFormat);
  EXPECT_EQ(facts.info.deviceId, "wasapi:{0.0.0.00000000}.{abc}");
  EXPECT_EQ(facts.info.name, "Speakers (Test Audio)");
  EXPECT_EQ(facts.info.driverType, "WASAPI");
  EXPECT_TRUE(facts.info.isDefaultDevice);
  EXPECT_EQ(facts.info.minChannels, 2u);
  EXPECT_EQ(facts.info.maxChannels, 2u);
  EXPECT_EQ(facts.mix_sample_rate, 48000u);
  EXPECT_EQ(facts.default_period_frames, 480u);
  // The engine converts the rate, so the session rates are listed with it.
  EXPECT_EQ(facts.info.supportedSampleRates, (std::vector<uint32_t>{44100, 48000, 88200, 96000}));
  EXPECT_EQ(facts.info.supportedBufferSizes, (std::vector<uint32_t>{512, 1024, 2048}));
}

TEST(WasapiEndpointFactsTest, BufferSizesReachDownToTheShortestEnginePeriod) {
  auto input = readings();
  input.mix_format = {2, 48000};
  input.default_period_frames = 480;

  // No shorter period reported: nothing below the default period is offered.
  EXPECT_EQ(makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input)).supported_buffer_sizes,
            (std::vector<uint32_t>{512, 1024, 2048}));

  // The engine offers 128-frame periods: a low-latency stream can open there.
  input.minimum_period_frames = 128;
  EXPECT_EQ(makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input)).supported_buffer_sizes,
            (std::vector<uint32_t>{128, 256, 512, 1024, 2048}));
  input.minimum_period_frames = 144;
  EXPECT_EQ(makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input)).supported_buffer_sizes,
            (std::vector<uint32_t>{256, 512, 1024, 2048}));

  // A minimum that is not below the default changes nothing.
  input.minimum_period_frames = 480;
  EXPECT_EQ(makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input)).supported_buffer_sizes,
            (std::vector<uint32_t>{512, 1024, 2048}));
  input.minimum_period_frames = 960;
  EXPECT_EQ(makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input)).supported_buffer_sizes,
            (std::vector<uint32_t>{512, 1024, 2048}));
}

TEST(WasapiEndpointFactsTest, MixFormatWinsOverTheDeviceFormatProperty) {
  auto input = readings();
  input.mix_format = {6, 44100};
  input.device_format = {2, 48000};

  const WasapiEndpointFacts facts = makeWasapiEndpointFacts(input);
  EXPECT_EQ(facts.format_source, WasapiFormatSource::MixFormat);
  EXPECT_EQ(facts.info.maxChannels, 6u);
  EXPECT_EQ(facts.mix_sample_rate, 44100u);
}

TEST(WasapiEndpointFactsTest, DeviceFormatPropertySuppliesFactsWhenTheMixFormatIsUnread) {
  // The endpoint refused activation, so there is no mix format; the property
  // store still names a format.
  auto input = readings();
  input.device_format = {8, 96000};

  const WasapiEndpointFacts facts = makeWasapiEndpointFacts(input);
  EXPECT_EQ(facts.format_source, WasapiFormatSource::DeviceFormatProperty);
  EXPECT_EQ(facts.info.minChannels, 8u);
  EXPECT_EQ(facts.info.maxChannels, 8u);
  EXPECT_EQ(facts.mix_sample_rate, 96000u);
  EXPECT_EQ(facts.info.supportedSampleRates, (std::vector<uint32_t>{44100, 48000, 88200, 96000}));
  // Without an audio client there is no engine period to limit the sizes.
  EXPECT_EQ(facts.default_period_frames, 0u);
  EXPECT_EQ(facts.info.supportedBufferSizes, (std::vector<uint32_t>{128, 256, 512, 1024, 2048}));
}

TEST(WasapiEndpointFactsTest, AHalfReadFormatIsNotUsed) {
  // A format with a channel count and no rate (or the reverse) is not a
  // reading: the other source takes over rather than mixing the two.
  auto input = readings();
  input.mix_format = {2, 0};
  input.device_format = {0, 48000};
  WasapiEndpointFacts facts = makeWasapiEndpointFacts(input);
  EXPECT_EQ(facts.format_source, WasapiFormatSource::Unknown);

  input.device_format = {4, 44100};
  facts = makeWasapiEndpointFacts(input);
  EXPECT_EQ(facts.format_source, WasapiFormatSource::DeviceFormatProperty);
  EXPECT_EQ(facts.info.maxChannels, 4u);
  EXPECT_EQ(facts.mix_sample_rate, 44100u);
}

TEST(WasapiEndpointFactsTest, NoReadableFormatIsUnknownNotGuessed) {
  const WasapiEndpointFacts facts = makeWasapiEndpointFacts(readings());
  EXPECT_EQ(facts.format_source, WasapiFormatSource::Unknown);
  EXPECT_EQ(facts.info.deviceId, "wasapi:{0.0.0.00000000}.{abc}");
  EXPECT_EQ(facts.info.minChannels, 0u);
  EXPECT_EQ(facts.info.maxChannels, 0u);
  EXPECT_EQ(facts.mix_sample_rate, 0u);
  EXPECT_TRUE(facts.info.supportedSampleRates.empty());
  EXPECT_TRUE(facts.info.supportedBufferSizes.empty());
}

TEST(WasapiEndpointFactsTest, UnknownEndpointStaysListedAsAnUnavailableOutput) {
  auto input = readings();
  input.is_default = true;
  const auto endpoint = makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input));

  EXPECT_EQ(endpoint.device_id, "wasapi:{0.0.0.00000000}.{abc}");
  EXPECT_EQ(endpoint.display_name, "Speakers (Test Audio)");
  EXPECT_EQ(endpoint.availability, AudioEndpointAvailability::FormatUnavailable);
  EXPECT_TRUE(endpoint.is_default_output);
  EXPECT_FALSE(endpoint.is_default_input);
  EXPECT_TRUE(endpoint.supports_output);
  EXPECT_FALSE(endpoint.supports_input);
  EXPECT_TRUE(endpoint.output_channels.empty());
  EXPECT_TRUE(endpoint.supported_sample_rates.empty());
  EXPECT_TRUE(endpoint.supported_buffer_sizes.empty());
  EXPECT_EQ(endpoint.nominal_sample_rate, 0u);
  EXPECT_EQ(endpoint.current_buffer_size, 0u);
}

TEST(WasapiEndpointFactsTest, DeviceFormatEndpointIsAvailableWithItsOwnRate) {
  auto input = readings();
  input.device_format = {2, 44100};
  const auto endpoint = makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(input));

  EXPECT_EQ(endpoint.availability, AudioEndpointAvailability::Available);
  EXPECT_EQ(endpoint.output_channels.size(), 2u);
  EXPECT_EQ(endpoint.nominal_sample_rate, 44100u);
  EXPECT_EQ(endpoint.supported_sample_rates, (std::vector<uint32_t>{44100, 48000, 88200, 96000}));
  // The engine period is unknown, which does not constrain the sizes.
  EXPECT_EQ(endpoint.supported_buffer_sizes, (std::vector<uint32_t>{128, 256, 512, 1024, 2048}));
}

TEST(WasapiEndpointFactsTest, UnknownEndpointKeepsADefaultFlagOnlyWhenItIsTheDefault) {
  EXPECT_FALSE(
      makeWasapiEndpointCapabilities(makeWasapiEndpointFacts(readings())).is_default_output);
}

TEST(WasapiEndpointFactsTest, MissingNameFallsBackToTheEndpointId) {
  auto input = readings();
  input.friendly_name.clear();
  input.mix_format = {2, 48000};
  const WasapiEndpointFacts facts = makeWasapiEndpointFacts(input);
  EXPECT_EQ(facts.info.name, "{0.0.0.00000000}.{abc}");
  EXPECT_EQ(makeWasapiEndpointCapabilities(facts).display_name, "{0.0.0.00000000}.{abc}");
}

TEST(WasapiEndpointFactsTest, TheDeviceRecordOffersWhatTheCapabilityRecordOffers) {
  // setActiveDevice checks a request against the device record, and hosts
  // choose from the capability record: a size or rate one lists and the other
  // lacks would be offered and then refused.
  auto input = readings();
  input.mix_format = {2, 192000};
  input.default_period_frames = 1920;
  input.minimum_period_frames = 512;
  const WasapiEndpointFacts facts = makeWasapiEndpointFacts(input);
  const AudioEndpointCapabilities endpoint = makeWasapiEndpointCapabilities(facts);
  EXPECT_EQ(facts.info.supportedSampleRates,
            (std::vector<uint32_t>{44100, 48000, 88200, 96000, 192000}));
  EXPECT_EQ(facts.info.supportedBufferSizes, (std::vector<uint32_t>{512, 1024, 2048}));
  EXPECT_EQ(facts.info.supportedSampleRates, endpoint.supported_sample_rates);
  EXPECT_EQ(facts.info.supportedBufferSizes, endpoint.supported_buffer_sizes);

  // Without an engine period every session size is offered by both.
  input.default_period_frames = 0;
  input.minimum_period_frames = 0;
  const WasapiEndpointFacts unconstrained = makeWasapiEndpointFacts(input);
  EXPECT_EQ(unconstrained.info.supportedBufferSizes,
            (std::vector<uint32_t>{128, 256, 512, 1024, 2048}));
  EXPECT_EQ(unconstrained.info.supportedBufferSizes,
            makeWasapiEndpointCapabilities(unconstrained).supported_buffer_sizes);
}

} // namespace
} // namespace orpheus
