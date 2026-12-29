// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_endpoint_notifier.h"

#include <gtest/gtest.h>

#include <vector>

namespace orpheus {
namespace {

using detail::WasapiEndpointEvent;
using detail::WasapiEndpointNotification;

// PKEY_AudioEngine_DeviceFormat and an unrelated key (PKEY_Device_FriendlyName).
constexpr PROPERTYKEY kDeviceFormatKey = {
    {0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0};
constexpr PROPERTYKEY kFriendlyNameKey = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

struct ClientUnderTest {
  ClientUnderTest()
      : client(detail::createWasapiNotificationClientForTesting(
            [this](const WasapiEndpointNotification& notification) {
              received.push_back(notification);
            })) {}
  ~ClientUnderTest() {
    if (client != nullptr) {
      client->Release();
    }
  }

  std::vector<WasapiEndpointNotification> received;
  IMMNotificationClient* client;
};

TEST(WASAPIEndpointNotifierTest, DeviceEventsCarryThePrefixedEndpointAndItsUsability) {
  ClientUnderTest test;
  ASSERT_NE(test.client, nullptr);

  EXPECT_EQ(test.client->OnDeviceAdded(L"{0.0.0.00000000}.{a}"), S_OK);
  EXPECT_EQ(test.client->OnDeviceRemoved(L"{0.0.0.00000000}.{a}"), S_OK);
  EXPECT_EQ(test.client->OnDeviceStateChanged(L"{0.0.0.00000000}.{b}", DEVICE_STATE_UNPLUGGED),
            S_OK);
  EXPECT_EQ(test.client->OnDeviceStateChanged(L"{0.0.0.00000000}.{b}", DEVICE_STATE_ACTIVE), S_OK);

  ASSERT_EQ(test.received.size(), 4u);
  EXPECT_EQ(test.received[0].event, WasapiEndpointEvent::Added);
  EXPECT_EQ(test.received[0].endpoint_id, "wasapi:{0.0.0.00000000}.{a}");
  EXPECT_EQ(test.received[1].event, WasapiEndpointEvent::Removed);
  EXPECT_FALSE(test.received[1].active);
  EXPECT_EQ(test.received[2].event, WasapiEndpointEvent::StateChanged);
  EXPECT_EQ(test.received[2].endpoint_id, "wasapi:{0.0.0.00000000}.{b}");
  EXPECT_FALSE(test.received[2].active);
  EXPECT_EQ(test.received[3].event, WasapiEndpointEvent::StateChanged);
  EXPECT_TRUE(test.received[3].active);
}

TEST(WASAPIEndpointNotifierTest, OnlyTheConsoleRenderDefaultIsReported) {
  ClientUnderTest test;
  ASSERT_NE(test.client, nullptr);

  // One default change arrives once per role and per flow.
  EXPECT_EQ(test.client->OnDefaultDeviceChanged(eCapture, eConsole, L"capture"), S_OK);
  EXPECT_EQ(test.client->OnDefaultDeviceChanged(eRender, eMultimedia, L"render"), S_OK);
  EXPECT_EQ(test.client->OnDefaultDeviceChanged(eRender, eCommunications, L"render"), S_OK);
  EXPECT_TRUE(test.received.empty());

  EXPECT_EQ(test.client->OnDefaultDeviceChanged(eRender, eConsole, L"render"), S_OK);
  ASSERT_EQ(test.received.size(), 1u);
  EXPECT_EQ(test.received[0].event, WasapiEndpointEvent::DefaultRenderChanged);
  EXPECT_EQ(test.received[0].endpoint_id, "wasapi:render");
  EXPECT_TRUE(test.received[0].active);

  // The last render endpoint went away: a default change with no endpoint.
  EXPECT_EQ(test.client->OnDefaultDeviceChanged(eRender, eConsole, nullptr), S_OK);
  ASSERT_EQ(test.received.size(), 2u);
  EXPECT_TRUE(test.received[1].endpoint_id.empty());
  EXPECT_FALSE(test.received[1].active);
}

TEST(WASAPIEndpointNotifierTest, OnlyADeviceFormatPropertyChangeIsReported) {
  ClientUnderTest test;
  ASSERT_NE(test.client, nullptr);

  EXPECT_EQ(test.client->OnPropertyValueChanged(L"endpoint", kFriendlyNameKey), S_OK);
  EXPECT_TRUE(test.received.empty());
  EXPECT_EQ(test.client->OnPropertyValueChanged(L"endpoint", kDeviceFormatKey), S_OK);
  ASSERT_EQ(test.received.size(), 1u);
  EXPECT_EQ(test.received[0].event, WasapiEndpointEvent::FormatChanged);
  EXPECT_EQ(test.received[0].endpoint_id, "wasapi:endpoint");
}

TEST(WASAPIEndpointNotifierTest, ClientAnswersOnlyItsOwnInterfaces) {
  ClientUnderTest test;
  ASSERT_NE(test.client, nullptr);

  IUnknown* unknown = nullptr;
  ASSERT_EQ(test.client->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unknown)),
            S_OK);
  ASSERT_NE(unknown, nullptr);
  unknown->Release();

  void* other = &test;
  EXPECT_EQ(test.client->QueryInterface(__uuidof(IMMDeviceEnumerator), &other), E_NOINTERFACE);
  EXPECT_EQ(other, nullptr);
  EXPECT_EQ(test.client->QueryInterface(__uuidof(IUnknown), nullptr), E_POINTER);
}

TEST(WASAPIEndpointNotifierTest, RegistersWithTheSystemAndUnregistersOnDestruction) {
  // A machine with no audio service has no device enumerator to register with.
  auto notifier = detail::WasapiEndpointNotifier::create([](const WasapiEndpointNotification&) {});
  if (!notifier) {
    GTEST_SKIP() << "no MMDevice enumerator on this machine";
  }
  notifier.reset();
  EXPECT_EQ(detail::WasapiEndpointNotifier::create({}), nullptr);
}

} // namespace
} // namespace orpheus

#endif
