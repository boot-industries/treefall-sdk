// SPDX-License-Identifier: MIT
#include "wasapi/wasapi_endpoint_catalog.h"

#include <gtest/gtest.h>

#include <vector>

namespace orpheus {
namespace {

using detail::makeWasapiEndpointCapabilities;

AudioDeviceInfo speakers(uint32_t channels = 2) {
  AudioDeviceInfo info;
  info.deviceId = "wasapi:{0.0.0.00000000}.{abc}";
  info.name = "Speakers (Test Audio)";
  info.driverType = "WASAPI";
  info.minChannels = channels;
  info.maxChannels = channels;
  info.isDefaultDevice = true;
  return info;
}

TEST(WasapiEndpointCatalogTest, ProjectsIdentityNamesAndOutputChannels) {
  const auto endpoint = makeWasapiEndpointCapabilities(speakers(2), 48000, 480);

  EXPECT_EQ(endpoint.device_id, "wasapi:{0.0.0.00000000}.{abc}");
  EXPECT_EQ(endpoint.display_name, "Speakers (Test Audio)");
  EXPECT_EQ(endpoint.availability, AudioEndpointAvailability::Available);
  EXPECT_TRUE(endpoint.is_default_output);
  EXPECT_FALSE(endpoint.is_default_input);
  EXPECT_TRUE(endpoint.supports_output);
  EXPECT_FALSE(endpoint.supports_input);
  EXPECT_TRUE(endpoint.input_channels.empty());
  ASSERT_EQ(endpoint.output_channels.size(), 2u);
  EXPECT_EQ(endpoint.output_channels[0].device_index, 0u);
  EXPECT_EQ(endpoint.output_channels[0].stable_id, "wasapi:{0.0.0.00000000}.{abc}:output:0");
  EXPECT_EQ(endpoint.output_channels[0].display_name, "Speakers (Test Audio) Output 1");
  EXPECT_EQ(endpoint.output_channels[1].device_index, 1u);
  EXPECT_EQ(endpoint.output_channels[1].stable_id, "wasapi:{0.0.0.00000000}.{abc}:output:1");
  EXPECT_EQ(endpoint.output_channels[1].display_name, "Speakers (Test Audio) Output 2");
  EXPECT_EQ(endpoint.current_buffer_size, 0u);
  EXPECT_FALSE(endpoint.is_running_somewhere);
}

TEST(WasapiEndpointCatalogTest, NonDefaultDeviceIsNotMarkedDefault) {
  auto info = speakers();
  info.isDefaultDevice = false;
  EXPECT_FALSE(makeWasapiEndpointCapabilities(info, 48000, 480).is_default_output);
}

TEST(WasapiEndpointCatalogTest, OffersCommonSessionRatesAndTheMixRateSorted) {
  // The shared-mode engine converts the rate, so the session rates are offered
  // even though the device only mixes at 44100.
  auto endpoint = makeWasapiEndpointCapabilities(speakers(), 44100, 441);
  EXPECT_EQ(endpoint.supported_sample_rates, (std::vector<uint32_t>{44100, 48000, 88200, 96000}));
  EXPECT_EQ(endpoint.nominal_sample_rate, 44100u);

  // A mix rate outside the common set is added in sorted position.
  endpoint = makeWasapiEndpointCapabilities(speakers(), 192000, 1920);
  EXPECT_EQ(endpoint.supported_sample_rates,
            (std::vector<uint32_t>{44100, 48000, 88200, 96000, 192000}));
  endpoint = makeWasapiEndpointCapabilities(speakers(), 32000, 320);
  EXPECT_EQ(endpoint.supported_sample_rates,
            (std::vector<uint32_t>{32000, 44100, 48000, 88200, 96000}));
  EXPECT_EQ(endpoint.nominal_sample_rate, 32000u);
}

TEST(WasapiEndpointCatalogTest, BufferSizesBelowTheEnginePeriodAreNotOffered) {
  EXPECT_EQ(makeWasapiEndpointCapabilities(speakers(), 48000, 480).supported_buffer_sizes,
            (std::vector<uint32_t>{512, 1024, 2048}));
  // A size equal to the period is allowed.
  EXPECT_EQ(makeWasapiEndpointCapabilities(speakers(), 48000, 128).supported_buffer_sizes,
            (std::vector<uint32_t>{128, 256, 512, 1024, 2048}));
  EXPECT_EQ(makeWasapiEndpointCapabilities(speakers(), 48000, 1025).supported_buffer_sizes,
            (std::vector<uint32_t>{2048}));
  // An unknown period does not constrain the list.
  EXPECT_EQ(makeWasapiEndpointCapabilities(speakers(), 48000, 0).supported_buffer_sizes,
            (std::vector<uint32_t>{128, 256, 512, 1024, 2048}));
}

TEST(WasapiEndpointCatalogTest, ListIsEmptyWhenEveryStandardSizeIsBelowThePeriod) {
  EXPECT_TRUE(
      makeWasapiEndpointCapabilities(speakers(), 48000, 2049).supported_buffer_sizes.empty());
}

TEST(WasapiEndpointCatalogTest, MultichannelMixFormatListsEveryChannel) {
  const auto endpoint = makeWasapiEndpointCapabilities(speakers(6), 48000, 480);
  ASSERT_EQ(endpoint.output_channels.size(), 6u);
  EXPECT_EQ(endpoint.output_channels[5].device_index, 5u);
  EXPECT_EQ(endpoint.output_channels[5].stable_id, "wasapi:{0.0.0.00000000}.{abc}:output:5");
  EXPECT_EQ(endpoint.output_channels[5].display_name, "Speakers (Test Audio) Output 6");
}

} // namespace
} // namespace orpheus
