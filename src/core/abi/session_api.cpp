// SPDX-License-Identifier: MIT
#include "treefall/abi.h"

#include "abi/abi_internal.h"

#include <memory>

#include <string>

using orpheus::abi_internal::GuardAbiCall;
using orpheus::abi_internal::ToTrack;
using orpheus::abi_internal::WithSession;

namespace {

orpheus_status SessionCreate(orpheus_session_handle* out_session) {
  if (out_session == nullptr) {
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  }
  return GuardAbiCall([&]() -> orpheus_status {
    auto session = std::make_unique<orpheus::core::SessionGraph>();
    orpheus_session_handle handle = nullptr;
    if (!orpheus::abi_internal::RegisterSession(session.get(), handle)) {
      return ORPHEUS_STATUS_OUT_OF_MEMORY;
    }
    session.release();
    *out_session = handle;
    return ORPHEUS_STATUS_OK;
  });
}

void SessionDestroy(orpheus_session_handle session) {
  // Unregister and delete under one lock, so a null, unknown, or
  // already-destroyed handle is an idempotent no-op.
  delete orpheus::abi_internal::UnregisterSession(session);
}

orpheus_status SessionAddTrack(orpheus_session_handle session, const orpheus_track_desc* desc,
                               orpheus_track_handle* out_track) {
  if (session == nullptr || out_track == nullptr || desc == nullptr) {
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  }
  return WithSession(session, [&](orpheus::core::SessionGraph& graph) -> orpheus_status {
    const std::string name = desc->name != nullptr ? desc->name : "";
    orpheus::core::Track* track = graph.add_track(name);
    *out_track = reinterpret_cast<orpheus_track_handle>(track);
    return ORPHEUS_STATUS_OK;
  });
}

orpheus_status SessionRemoveTrack(orpheus_session_handle session, orpheus_track_handle track) {
  if (session == nullptr || track == nullptr) {
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  }
  return WithSession(session, [&](orpheus::core::SessionGraph& graph) -> orpheus_status {
    if (!graph.remove_track(ToTrack(track))) {
      return ORPHEUS_STATUS_NOT_FOUND;
    }
    return ORPHEUS_STATUS_OK;
  });
}

orpheus_status SessionSetTempo(orpheus_session_handle session, double bpm) {
  if (session == nullptr) {
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  }
  return WithSession(session, [&](orpheus::core::SessionGraph& graph) -> orpheus_status {
    graph.set_tempo(bpm);
    return ORPHEUS_STATUS_OK;
  });
}

orpheus_status SessionGetTransportState(orpheus_session_handle session,
                                        orpheus_transport_state* out_state) {
  if (session == nullptr || out_state == nullptr) {
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  }
  return WithSession(session, [&](orpheus::core::SessionGraph& graph) -> orpheus_status {
    const auto state = graph.transport_state();
    out_state->tempo_bpm = state.tempo_bpm;
    out_state->position_beats = state.position_beats;
    out_state->is_playing = state.is_playing ? 1 : 0;
    return ORPHEUS_STATUS_OK;
  });
}

const orpheus_session_api_v1 kSessionApiV1{
    ORPHEUS_SESSION_CAP_V1_CORE, &SessionCreate,   &SessionDestroy,          &SessionAddTrack,
    &SessionRemoveTrack,         &SessionSetTempo, &SessionGetTransportState};

} // namespace

extern "C" ORPHEUS_API const orpheus_session_api_v1*
orpheus_session_abi_v1(uint32_t want_major, uint32_t* got_major, uint32_t* got_minor) {
  return orpheus::abi_internal::NegotiateAbi(kSessionApiV1, want_major, got_major, got_minor);
}

extern "C" TREEFALL_API const treefall_session_api_v1*
treefall_session_abi_v1(uint32_t want_major, uint32_t* got_major, uint32_t* got_minor) {
  return orpheus_session_abi_v1(want_major, got_major, got_minor);
}
