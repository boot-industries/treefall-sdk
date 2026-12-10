// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/transport_controller.h>

#include <atomic>
#include <cstdint>

namespace orpheus::tests::support {

/// Records the most recent event of each kind. Plain fields: read them on the thread that calls
/// processCallbacks().
class LastEventTransportCallback : public orpheus::ITransportCallback {
public:
  void onClipStarted(orpheus::ClipHandle handle, orpheus::StartRequestTag, uint32_t,
                     orpheus::TransportPosition position) override {
    startedHandle = handle;
    startedPosition = position;
    lastHandle = handle;
    ++startedCount;
  }

  void onClipStopped(orpheus::ClipHandle handle, orpheus::StartRequestTag, uint32_t,
                     orpheus::TransportPosition position) override {
    stoppedHandle = handle;
    stoppedPosition = position;
    lastHandle = handle;
    ++stoppedCount;
  }

  void onClipLooped(orpheus::ClipHandle handle, orpheus::StartRequestTag, uint32_t,
                    orpheus::TransportPosition position) override {
    loopedHandle = handle;
    loopedPosition = position;
    lastHandle = handle;
    ++loopedCount;
  }

  void onClipRestarted(orpheus::ClipHandle handle, orpheus::TransportPosition position) override {
    restartedHandle = handle;
    restartedPosition = position;
    lastHandle = handle;
    ++restartedCount;
  }

  void onClipSeeked(orpheus::ClipHandle handle, orpheus::TransportPosition position) override {
    seekedHandle = handle;
    seekedPosition = position;
    lastHandle = handle;
    ++seekedCount;
  }

  void onBufferUnderrun(orpheus::TransportPosition) override {
    ++underrunCount;
  }

  orpheus::ClipHandle startedHandle{0}, stoppedHandle{0}, loopedHandle{0}, restartedHandle{0},
      seekedHandle{0}, lastHandle{0};
  orpheus::TransportPosition startedPosition{0, 0.0, 0.0}, stoppedPosition{0, 0.0, 0.0},
      loopedPosition{0, 0.0, 0.0}, restartedPosition{0, 0.0, 0.0}, seekedPosition{0, 0.0, 0.0};
  int startedCount{0}, stoppedCount{0}, loopedCount{0}, restartedCount{0}, seekedCount{0},
      underrunCount{0};
};

/// Counts every event kind with relaxed atomics, so it may be read while another thread drains
/// the callback queue.
class AtomicCountingTransportCallback : public orpheus::ITransportCallback {
public:
  void onClipStarted(orpheus::ClipHandle handle, orpheus::StartRequestTag, uint32_t,
                     orpheus::TransportPosition) override {
    lastStartedHandle.store(handle, std::memory_order_relaxed);
    startCount.fetch_add(1, std::memory_order_relaxed);
  }

  void onClipStopped(orpheus::ClipHandle handle, orpheus::StartRequestTag, uint32_t,
                     orpheus::TransportPosition) override {
    lastStoppedHandle.store(handle, std::memory_order_relaxed);
    stopCount.fetch_add(1, std::memory_order_relaxed);
  }

  void onClipLooped(orpheus::ClipHandle, orpheus::StartRequestTag, uint32_t,
                    orpheus::TransportPosition) override {
    loopCount.fetch_add(1, std::memory_order_relaxed);
  }

  void onClipRestarted(orpheus::ClipHandle, orpheus::TransportPosition) override {
    restartCount.fetch_add(1, std::memory_order_relaxed);
  }

  void onClipSeeked(orpheus::ClipHandle, orpheus::TransportPosition) override {
    seekCount.fetch_add(1, std::memory_order_relaxed);
  }

  void onBufferUnderrun(orpheus::TransportPosition) override {
    underrunCount.fetch_add(1, std::memory_order_relaxed);
  }

  int totalCallbacks() const {
    return startCount.load() + stopCount.load() + loopCount.load() + restartCount.load() +
           seekCount.load() + underrunCount.load();
  }

  void reset() {
    startCount.store(0, std::memory_order_relaxed);
    stopCount.store(0, std::memory_order_relaxed);
    loopCount.store(0, std::memory_order_relaxed);
    restartCount.store(0, std::memory_order_relaxed);
    seekCount.store(0, std::memory_order_relaxed);
    underrunCount.store(0, std::memory_order_relaxed);
    lastStartedHandle.store(0, std::memory_order_relaxed);
    lastStoppedHandle.store(0, std::memory_order_relaxed);
  }

  std::atomic<int> startCount{0};
  std::atomic<int> stopCount{0};
  std::atomic<int> loopCount{0};
  std::atomic<int> restartCount{0};
  std::atomic<int> seekCount{0};
  std::atomic<int> underrunCount{0};
  std::atomic<orpheus::ClipHandle> lastStartedHandle{0};
  std::atomic<orpheus::ClipHandle> lastStoppedHandle{0};
};

/// Counts starts by request tag (1 = first fire, 2 = refire) and buffer underruns.
class StartTagCountingCallback final : public orpheus::ITransportCallback {
public:
  void onClipStarted(orpheus::ClipHandle, orpheus::StartRequestTag requestTag, uint32_t,
                     orpheus::TransportPosition) override {
    if (requestTag == 1) {
      firstStarts.fetch_add(1, std::memory_order_relaxed);
    } else if (requestTag == 2) {
      refireStarts.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void onClipStopped(orpheus::ClipHandle, orpheus::StartRequestTag, uint32_t,
                     orpheus::TransportPosition) override {}

  void onClipLooped(orpheus::ClipHandle, orpheus::StartRequestTag, uint32_t,
                    orpheus::TransportPosition) override {}

  void onBufferUnderrun(orpheus::TransportPosition) override {
    underruns.fetch_add(1, std::memory_order_relaxed);
  }

  std::atomic<int> firstStarts{0};
  std::atomic<int> refireStarts{0};
  std::atomic<int> underruns{0};
};

} // namespace orpheus::tests::support
