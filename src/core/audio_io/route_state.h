// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver.h>

namespace orpheus::detail {

/// The route state a backend reports for its runtime outcome. A healthy route
/// is Running or Inactive; each failure outcome maps to the state a host acts
/// on, and any outcome without a dedicated state is a terminal Failed.
inline AudioRouteState routeStateForOutcome(AudioRouteRuntimeOutcome outcome,
                                            bool running) noexcept {
  switch (outcome) {
  case AudioRouteRuntimeOutcome::Healthy:
    return running ? AudioRouteState::Running : AudioRouteState::Inactive;
  case AudioRouteRuntimeOutcome::InputRouteUnavailable:
    return AudioRouteState::InputUnavailable;
  case AudioRouteRuntimeOutcome::OutputRouteUnavailable:
    return AudioRouteState::OutputUnavailable;
  case AudioRouteRuntimeOutcome::PermissionDenied:
    return AudioRouteState::PermissionDenied;
  case AudioRouteRuntimeOutcome::SampleRateChanged:
  case AudioRouteRuntimeOutcome::BufferSizeChanged:
  case AudioRouteRuntimeOutcome::FormatChanged:
    return AudioRouteState::ReconfigurationRequired;
  default:
    return AudioRouteState::Failed;
  }
}

} // namespace orpheus::detail
