// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>

namespace orpheus::detail {

/// One thread that owns a COM single-threaded apartment and pumps its window
/// messages.
///
/// Many ASIO drivers keep thread affinity (their COM object lives in the
/// apartment that created it) and some need a message loop to finish
/// initialisation or to deliver control-panel notifications. Every call that
/// creates, drives or releases a driver therefore runs here, whichever thread
/// asked for it.
class ASIOApartment {
public:
  ASIOApartment();
  ~ASIOApartment();
  ASIOApartment(const ASIOApartment&) = delete;
  ASIOApartment& operator=(const ASIOApartment&) = delete;

  /// False when the thread could not initialise COM; run() must not be used.
  bool ready() const noexcept {
    return ready_;
  }

  /// Runs `task` on the apartment thread and blocks until it returns. An
  /// exception thrown by the task is rethrown here. Called from the apartment
  /// thread itself, the task runs inline.
  void run(const std::function<void()>& task);

  bool onApartmentThread() const noexcept;

private:
  struct Pending {
    const std::function<void()>* task = nullptr;
    bool done = false;
    std::exception_ptr error;
  };

  void threadMain();
  void pumpMessages() noexcept;
  bool drainPending();

  std::mutex mutex_;
  std::condition_variable started_cv_;
  std::condition_variable done_cv_;
  std::deque<Pending*> queue_;
  std::thread thread_;
  std::thread::id thread_id_;
  HANDLE wake_{nullptr};
  bool started_{false};
  bool ready_{false};
  bool quit_{false};
};

} // namespace orpheus::detail

#endif
