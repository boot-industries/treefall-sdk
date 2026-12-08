// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mmdeviceapi.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace orpheus::detail {

enum class WasapiEndpointEvent : uint8_t {
  Added,
  Removed,
  /// The endpoint's device state changed; `active` tells whether it is usable.
  StateChanged,
  /// The default console render endpoint changed. `endpoint_id` is the new
  /// default and is empty when no render endpoint is left.
  DefaultRenderChanged,
  /// The endpoint's shared-mode device format changed.
  FormatChanged,
};

struct WasapiEndpointNotification {
  WasapiEndpointEvent event{WasapiEndpointEvent::Added};
  /// `wasapi:`-prefixed endpoint identifier. Added, Removed, StateChanged and
  /// FormatChanged are reported for capture endpoints as well: MMDevice does
  /// not tell the data flow apart in those notifications.
  std::string endpoint_id;
  bool active{false};
};

/// Receives MMDevice endpoint notifications for as long as it lives.
///
/// The sink runs on a system notification thread. It must return quickly and
/// must not call COM, wait on work that calls back into the notifier, or
/// destroy the notifier. Once the destructor returns, no sink call is in
/// flight and none starts.
class WasapiEndpointNotifier {
public:
  using Sink = std::function<void(const WasapiEndpointNotification&)>;

  /// Returns nullptr when the sink is empty, the device enumerator cannot be
  /// created, or the registration is refused.
  static std::unique_ptr<WasapiEndpointNotifier> create(Sink sink);

  virtual ~WasapiEndpointNotifier() = default;
  WasapiEndpointNotifier(const WasapiEndpointNotifier&) = delete;
  WasapiEndpointNotifier& operator=(const WasapiEndpointNotifier&) = delete;

protected:
  WasapiEndpointNotifier() = default;
};

/// Test seam: the notification client a notifier registers, not registered
/// with any enumerator. The caller owns the one reference it returns. Returns
/// nullptr when the sink is empty.
IMMNotificationClient* createWasapiNotificationClientForTesting(WasapiEndpointNotifier::Sink sink);

} // namespace orpheus::detail

#endif
