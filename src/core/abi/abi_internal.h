// SPDX-License-Identifier: MIT
#pragma once

#include "orpheus/abi.h"

#include <orpheus/session_graph.h>

#include "abi/abi_runtime.h"

#include <filesystem>
#include <ios>
#include <new>
#include <stdexcept>

namespace orpheus::abi_internal {

/// Resolve a session handle before any cast or dereference. A null handle is
/// INVALID_ARGUMENT; a non-null handle that is not registered process-wide is
/// NOT_FOUND.
inline orpheus_status ResolveSessionHandle(orpheus_session_handle handle,
                                           orpheus::core::SessionGraph*& out_session) {
  if (handle == nullptr) {
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  }
  out_session = ResolveSession(handle);
  return out_session != nullptr ? ORPHEUS_STATUS_OK : ORPHEUS_STATUS_NOT_FOUND;
}

inline orpheus::core::Track* ToTrack(orpheus_track_handle handle) {
  return reinterpret_cast<orpheus::core::Track*>(handle);
}

inline orpheus::core::Clip* ToClip(orpheus_clip_handle handle) {
  return reinterpret_cast<orpheus::core::Clip*>(handle);
}

inline bool SessionOwnsTrack(const orpheus::core::SessionGraph& session,
                             const orpheus::core::Track* candidate) noexcept {
  for (const auto& track : session.tracks()) {
    if (track.get() == candidate) {
      return true;
    }
  }
  return false;
}

inline bool SessionOwnsClip(const orpheus::core::SessionGraph& session,
                            const orpheus::core::Clip* candidate) noexcept {
  for (const auto& track : session.tracks()) {
    for (const auto& clip : track->clips()) {
      if (clip.get() == candidate) {
        return true;
      }
    }
  }
  return false;
}

template <typename Fn> orpheus_status GuardAbiCall(Fn&& fn) {
  try {
    return fn();
  } catch (const std::invalid_argument&) {
    orpheus::Log(ORPHEUS_LOG_LEVEL_WARN, "abi: invalid argument");
    return ORPHEUS_STATUS_INVALID_ARGUMENT;
  } catch (const std::filesystem::filesystem_error&) {
    orpheus::Log(ORPHEUS_LOG_LEVEL_ERROR, "abi: io error");
    return ORPHEUS_STATUS_IO_ERROR;
  } catch (const std::ios_base::failure&) {
    orpheus::Log(ORPHEUS_LOG_LEVEL_ERROR, "abi: io error");
    return ORPHEUS_STATUS_IO_ERROR;
  } catch (const std::bad_alloc&) {
    orpheus::Log(ORPHEUS_LOG_LEVEL_ERROR, "abi: out of memory");
    return ORPHEUS_STATUS_OUT_OF_MEMORY;
  } catch (...) {
    orpheus::Log(ORPHEUS_LOG_LEVEL_ERROR, "abi: internal error");
    return ORPHEUS_STATUS_INTERNAL_ERROR;
  }
}

/// Resolve `handle` and run `fn(SessionGraph&)` under the ABI exception guard. A null handle is
/// INVALID_ARGUMENT and an unregistered one NOT_FOUND, as in ResolveSessionHandle.
template <typename Fn> orpheus_status WithSession(orpheus_session_handle handle, Fn&& fn) {
  return GuardAbiCall([&]() -> orpheus_status {
    orpheus::core::SessionGraph* session = nullptr;
    const orpheus_status status = ResolveSessionHandle(handle, session);
    if (status != ORPHEUS_STATUS_OK) {
      return status;
    }
    return fn(*session);
  });
}

/// Shared body of the `orpheus_*_abi_v1` negotiation entry points: report the library's ABI
/// version, and return the table only when the caller asks for the same major version.
template <typename Api>
const Api* NegotiateAbi(const Api& table, uint32_t want_major, uint32_t* got_major,
                        uint32_t* got_minor) {
  if (got_major != nullptr) {
    *got_major = ORPHEUS_ABI_MAJOR;
  }
  if (got_minor != nullptr) {
    *got_minor = ORPHEUS_ABI_MINOR;
  }
  return want_major == ORPHEUS_ABI_MAJOR ? &table : nullptr;
}

} // namespace orpheus::abi_internal
