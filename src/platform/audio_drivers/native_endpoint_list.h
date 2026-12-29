// SPDX-License-Identifier: MIT
#pragma once

// Host-neutral reading of a platform's native device list (the CoreAudio device
// list, the WASAPI active render endpoint collection). The platform code
// implements NativeEndpointList; whether the list is complete is decided here,
// once, for every platform. Private; not installed.

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace orpheus::detail {

/// Outcome of reading one entry of a native device list.
enum class NativeEndpointRead : uint8_t {
  Read,       ///< The entry's facts were read
  Unreadable, ///< The entry exists but cannot be described (it went away); it is left out
  Failed,     ///< The list could not deliver the entry; the list is incomplete
};

/// A platform's native device list.
template <typename Facts> class NativeEndpointList {
public:
  virtual ~NativeEndpointList() = default;

  /// Reads the list and returns its length, or nullopt when the list cannot be read.
  virtual std::optional<uint32_t> open() = 0;

  /// Reads entry `index` (below the length open() returned) into `facts`.
  virtual NativeEndpointRead read(uint32_t index, Facts& facts) = 0;
};

/// What a native device list delivered.
template <typename Facts> struct NativeEndpointListing {
  std::vector<Facts> facts; ///< Every entry that was read, in list order
  bool complete = false;    ///< The list was read and no entry failed
};

/// Reads every entry of `list`. A list that cannot be read delivers nothing; an
/// entry that fails leaves the others and marks the listing incomplete; an
/// unreadable entry is left out without making it incomplete.
template <typename Facts>
NativeEndpointListing<Facts> readNativeEndpointList(NativeEndpointList<Facts>& list) {
  NativeEndpointListing<Facts> listing;
  const std::optional<uint32_t> count = list.open();
  if (!count) {
    return listing;
  }
  listing.complete = true;
  listing.facts.reserve(*count);
  for (uint32_t index = 0; index < *count; ++index) {
    Facts facts{};
    switch (list.read(index, facts)) {
    case NativeEndpointRead::Read:
      listing.facts.push_back(std::move(facts));
      break;
    case NativeEndpointRead::Unreadable:
      break;
    case NativeEndpointRead::Failed:
      listing.complete = false;
      break;
    }
  }
  return listing;
}

} // namespace orpheus::detail
