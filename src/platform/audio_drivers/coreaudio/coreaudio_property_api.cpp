// SPDX-License-Identifier: MIT
#include "coreaudio_property_api.h"

#include <limits>
#include <vector>

namespace orpheus {

OSStatus CoreAudioPropertyApi::addPropertyListener(AudioObjectID object_id,
                                                   const AudioObjectPropertyAddress* address,
                                                   AudioObjectPropertyListenerProc listener,
                                                   void* context) noexcept {
  return AudioObjectAddPropertyListener(object_id, address, listener, context);
}

OSStatus CoreAudioPropertyApi::removePropertyListener(AudioObjectID object_id,
                                                      const AudioObjectPropertyAddress* address,
                                                      AudioObjectPropertyListenerProc listener,
                                                      void* context) noexcept {
  return AudioObjectRemovePropertyListener(object_id, address, listener, context);
}

OSStatus CoreAudioPropertyApi::getPropertyData(AudioObjectID object_id,
                                               const AudioObjectPropertyAddress* address,
                                               UInt32* size, void* data) noexcept {
  return AudioObjectGetPropertyData(object_id, address, 0, nullptr, size, data);
}

OSStatus CoreAudioPropertyApi::getPropertyDataSize(AudioObjectID object_id,
                                                   const AudioObjectPropertyAddress* address,
                                                   UInt32* size) noexcept {
  return AudioObjectGetPropertyDataSize(object_id, address, 0, nullptr, size);
}

OSStatus CoreAudioPropertyApi::setPropertyData(AudioObjectID object_id,
                                               const AudioObjectPropertyAddress* address,
                                               UInt32 size, const void* data) noexcept {
  return AudioObjectSetPropertyData(object_id, address, 0, nullptr, size, data);
}

OSStatus CoreAudioPropertyApi::isPropertySettable(AudioObjectID object_id,
                                                  const AudioObjectPropertyAddress* address,
                                                  Boolean* settable) noexcept {
  return AudioObjectIsPropertySettable(object_id, address, settable);
}

OSStatus readStreamChannelCount(ICoreAudioPropertyApi& api, AudioObjectID object,
                                AudioObjectPropertyScope scope, uint32_t& channels) {
  channels = 0;
  const AudioObjectPropertyAddress address =
      propertyAddress(kAudioDevicePropertyStreamConfiguration, scope);
  UInt32 data_size = 0;
  OSStatus status = api.getPropertyDataSize(object, &address, &data_size);
  if (status != noErr) {
    return status;
  }
  if (data_size < sizeof(AudioBufferList)) {
    return kAudioHardwareBadPropertySizeError;
  }
  std::vector<uint8_t> storage(data_size);
  auto* buffers = reinterpret_cast<AudioBufferList*>(storage.data());
  status = api.getPropertyData(object, &address, &data_size, buffers);
  if (status != noErr) {
    return status;
  }
  uint64_t total = 0;
  for (UInt32 index = 0; index < buffers->mNumberBuffers; ++index) {
    total += buffers->mBuffers[index].mNumberChannels;
  }
  if (total > std::numeric_limits<uint32_t>::max()) {
    return kAudioHardwareBadPropertySizeError;
  }
  channels = static_cast<uint32_t>(total);
  return noErr;
}

} // namespace orpheus
