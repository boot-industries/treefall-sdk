// SPDX-License-Identifier: MIT
#pragma once

#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>

namespace orpheus::detail {

/// One long-lived thread that runs a driver instance's control work.
///
/// call() runs work on the owner thread and returns once it has finished, so
/// the caller sees a synchronous call whatever thread it is on. Calls from
/// different threads are served one at a time, in arrival order. The owner
/// thread waits on nothing but its own queue: a call never depends on the
/// caller's thread (a message loop, for instance) making progress.
///
/// Until start() succeeds there is no owner thread and call() runs the work on
/// the calling thread. The thread ends when the object is destroyed, which
/// must not happen on the owner thread itself.
class WASAPIOwnerThread final {
public:
  WASAPIOwnerThread() = default;
  WASAPIOwnerThread(const WASAPIOwnerThread&) = delete;
  WASAPIOwnerThread& operator=(const WASAPIOwnerThread&) = delete;

  ~WASAPIOwnerThread() {
    if (!thread_.joinable()) {
      return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    exit_ = true;
    lock.unlock();
    wake_.notify_all();
    thread_.join();
  }

  /// Starts the owner thread unless it is running. False when the thread
  /// cannot be created.
  bool start() noexcept {
    if (thread_.joinable()) {
      return true;
    }
    try {
      thread_ = std::thread([this] { serve(); });
    } catch (...) {
      return false;
    }
    return true;
  }

  /// Runs `work` on the owner thread and returns its result. `work` must not
  /// throw and must not call back into this object.
  template <typename Work> std::invoke_result_t<Work&> call(Work&& work) noexcept {
    using Result = std::invoke_result_t<Work&>;
    if constexpr (std::is_void_v<Result>) {
      dispatch(work);
    } else {
      Result result{};
      auto task = [&result, &work]() noexcept { result = work(); };
      dispatch(task);
      return result;
    }
  }

private:
  using Invoker = void (*)(void*) noexcept;

  template <typename Task> static void invoke(void* task) noexcept {
    (*static_cast<Task*>(task))();
  }

  template <typename Task> void dispatch(Task& task) noexcept {
    if (!thread_.joinable()) {
      task();
      return;
    }
    run(&invoke<Task>, &task);
  }

  void run(Invoker invoker, void* task) noexcept {
    std::lock_guard<std::mutex> turn(call_mutex_);
    std::unique_lock<std::mutex> lock(mutex_);
    pending_ = invoker;
    pending_task_ = task;
    done_ = false;
    lock.unlock();
    wake_.notify_all();
    lock.lock();
    finished_.wait(lock, [this] { return done_; });
  }

  void serve() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
      wake_.wait(lock, [this] { return pending_ != nullptr || exit_; });
      if (pending_ == nullptr) {
        return;
      }
      const Invoker invoker = pending_;
      void* const task = pending_task_;
      pending_ = nullptr;
      pending_task_ = nullptr;
      lock.unlock();
      invoker(task);
      lock.lock();
      done_ = true;
      finished_.notify_all();
    }
  }

  /// Held by a caller for its whole call, so one call is in flight at a time.
  std::mutex call_mutex_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable finished_;
  Invoker pending_{nullptr};
  void* pending_task_{nullptr};
  bool done_{false};
  bool exit_{false};
  std::thread thread_;
};

} // namespace orpheus::detail
