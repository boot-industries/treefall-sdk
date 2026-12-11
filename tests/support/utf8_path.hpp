// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <string>

namespace orpheus::tests::support {

// The UTF-8 spelling of `path`, the form the SDK's file APIs take. Unlike `path.string()`, it
// never throws on Windows for characters outside the active code page.
inline std::string Utf8Path(const std::filesystem::path& path) {
  const std::u8string text = path.u8string();
  return std::string(text.begin(), text.end());
}

} // namespace orpheus::tests::support
