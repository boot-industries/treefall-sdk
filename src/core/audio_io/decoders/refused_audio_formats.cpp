// SPDX-License-Identifier: MIT
// Containers the SDK recognises by content and refuses (NotSupported): they are
// not decoded, so a file of one of these kinds is never read with a wrong
// length or opened as something else.
#include "lossless_decoders.h"

#include <cstring>

namespace orpheus::audio_io {
namespace {

bool startsWith(const uint8_t* head, size_t size, const char* magic, size_t length) noexcept {
  return size >= length && std::memcmp(head, magic, length) == 0;
}

} // namespace

bool sniffRifx(const uint8_t* head, size_t size) noexcept {
  return size >= 12 && startsWith(head, size, "RIFX", 4) && std::memcmp(head + 8, "WAVE", 4) == 0;
}

bool sniffWave64(const uint8_t* head, size_t size) noexcept {
  // "riff" followed by the first four bytes of the Wave64 RIFF GUID.
  static constexpr uint8_t kGuid[4] = {0x2E, 0x91, 0xCF, 0x11};
  return size >= 8 && startsWith(head, size, "riff", 4) && std::memcmp(head + 4, kGuid, 4) == 0;
}

bool sniffSunAu(const uint8_t* head, size_t size) noexcept {
  return startsWith(head, size, ".snd", 4);
}

bool sniffCaf(const uint8_t* head, size_t size) noexcept {
  return startsWith(head, size, "caff", 4);
}

bool sniffOgg(const uint8_t* head, size_t size) noexcept {
  return startsWith(head, size, "OggS", 4);
}

} // namespace orpheus::audio_io
