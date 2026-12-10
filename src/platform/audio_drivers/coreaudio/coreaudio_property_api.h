// SPDX-License-Identifier: MIT
#pragma once

#include <CoreAudio/CoreAudio.h>

#include <cstdint>

namespace orpheus {

/// An object-property address on the main element.
inline constexpr AudioObjectPropertyAddress
propertyAddress(AudioObjectPropertySelector selector,
                AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) noexcept {
  return {selector, scope, kAudioObjectPropertyElementMain};
}

/// Injectable access to the CoreAudio object-property API.
class ICoreAudioPropertyApi {
public:
  virtual ~ICoreAudioPropertyApi() = default;

  virtual OSStatus addPropertyListener(AudioObjectID, const AudioObjectPropertyAddress*,
                                       AudioObjectPropertyListenerProc, void*) noexcept = 0;
  virtual OSStatus removePropertyListener(AudioObjectID, const AudioObjectPropertyAddress*,
                                          AudioObjectPropertyListenerProc, void*) noexcept = 0;
  virtual OSStatus getPropertyData(AudioObjectID, const AudioObjectPropertyAddress*, UInt32*,
                                   void*) noexcept = 0;
  virtual OSStatus getPropertyDataSize(AudioObjectID, const AudioObjectPropertyAddress*,
                                       UInt32*) noexcept = 0;
  virtual OSStatus setPropertyData(AudioObjectID, const AudioObjectPropertyAddress*, UInt32,
                                   const void*) noexcept = 0;
  virtual OSStatus isPropertySettable(AudioObjectID, const AudioObjectPropertyAddress*,
                                      Boolean*) noexcept = 0;
};

/// Production adapter for CoreAudio's process-global object-property functions.
class CoreAudioPropertyApi final : public ICoreAudioPropertyApi {
public:
  OSStatus addPropertyListener(AudioObjectID, const AudioObjectPropertyAddress*,
                               AudioObjectPropertyListenerProc, void*) noexcept override;
  OSStatus removePropertyListener(AudioObjectID, const AudioObjectPropertyAddress*,
                                  AudioObjectPropertyListenerProc, void*) noexcept override;
  OSStatus getPropertyData(AudioObjectID, const AudioObjectPropertyAddress*, UInt32*,
                           void*) noexcept override;
  OSStatus getPropertyDataSize(AudioObjectID, const AudioObjectPropertyAddress*,
                               UInt32*) noexcept override;
  OSStatus setPropertyData(AudioObjectID, const AudioObjectPropertyAddress*, UInt32,
                           const void*) noexcept override;
  OSStatus isPropertySettable(AudioObjectID, const AudioObjectPropertyAddress*,
                              Boolean*) noexcept override;
};

/// Total channels in the object's stream configuration for `scope`.
/// kAudioHardwareBadPropertySizeError reports a configuration too short to hold
/// the buffer list or a count that does not fit 32 bits.
OSStatus readStreamChannelCount(ICoreAudioPropertyApi& api, AudioObjectID object,
                                AudioObjectPropertyScope scope, uint32_t& channels);

} // namespace orpheus
