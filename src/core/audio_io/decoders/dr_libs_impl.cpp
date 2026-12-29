// SPDX-License-Identifier: MIT
// Implementation unit for the vendored dr_libs. Built as its own object
// library without the SDK's warning flags (the vendored code is not ours to
// reformat or rewrite); sanitizers stay on.

#define DR_WAV_IMPLEMENTATION
#define DR_FLAC_IMPLEMENTATION
#define DR_MP3_IMPLEMENTATION
#include "dr_libs_config.h"

#include <cstring>
#include <new>

namespace orpheus::audio_io {
namespace {
// Keeps the block that follows suitably aligned for any scalar type.
constexpr size_t kHeaderBytes = alignof(std::max_align_t) > sizeof(size_t)
                                    ? alignof(std::max_align_t)
                                    : sizeof(size_t);
} // namespace

void* drLibsMalloc(size_t bytes) noexcept {
  auto* raw = static_cast<unsigned char*>(::operator new(kHeaderBytes + bytes, std::nothrow));
  if (raw == nullptr) {
    return nullptr;
  }
  std::memcpy(raw, &bytes, sizeof(bytes));
  return raw + kHeaderBytes;
}

void drLibsFree(void* block) noexcept {
  if (block != nullptr) {
    ::operator delete(static_cast<unsigned char*>(block) - kHeaderBytes);
  }
}

void* drLibsRealloc(void* block, size_t bytes) noexcept {
  if (block == nullptr) {
    return drLibsMalloc(bytes);
  }
  if (bytes == 0) {
    drLibsFree(block);
    return nullptr;
  }
  size_t old_bytes = 0;
  std::memcpy(&old_bytes, static_cast<unsigned char*>(block) - kHeaderBytes, sizeof(old_bytes));
  void* resized = drLibsMalloc(bytes);
  if (resized == nullptr) {
    return nullptr;
  }
  std::memcpy(resized, block, old_bytes < bytes ? old_bytes : bytes);
  drLibsFree(block);
  return resized;
}

} // namespace orpheus::audio_io
