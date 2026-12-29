// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace orpheus::detail {

/// PKEY_AudioEngine_DeviceFormat: the shared-mode device format an endpoint
/// stores as a WAVEFORMATEX blob. Spelled out so users of it do not depend on
/// which translation unit instantiates the SDK's property-key definitions.
inline constexpr PROPERTYKEY kWasapiDeviceFormatKey = {
    {0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0};

} // namespace orpheus::detail

#endif
