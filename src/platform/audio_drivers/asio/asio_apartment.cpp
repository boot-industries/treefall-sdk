// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "asio_apartment.h"

#include <objbase.h>

#include <system_error>
#include <utility>

namespace orpheus::detail {

ASIOApartment::ASIOApartment() {
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (wake_ == nullptr) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
  }
  try {
    thread_ = std::thread([this] { threadMain(); });
  } catch (...) {
    CloseHandle(wake_);
    wake_ = nullptr;
    throw;
  }
  thread_id_ = thread_.get_id();
  std::unique_lock<std::mutex> lock(mutex_);
  started_cv_.wait(lock, [this] { return started_; });
}

ASIOApartment::~ASIOApartment() {
  mutex_.lock();
  quit_ = true;
  mutex_.unlock();
  SetEvent(wake_);
  thread_.join();
  CloseHandle(wake_);
}

bool ASIOApartment::onApartmentThread() const noexcept {
  return std::this_thread::get_id() == thread_id_;
}

void ASIOApartment::run(const std::function<void()>& task) {
  if (onApartmentThread()) {
    task();
    return;
  }
  Pending pending;
  pending.task = &task;
  std::unique_lock<std::mutex> lock(mutex_);
  queue_.push_back(&pending);
  SetEvent(wake_);
  done_cv_.wait(lock, [&pending] { return pending.done; });
  lock.unlock();
  if (pending.error) {
    std::rethrow_exception(pending.error);
  }
}

void ASIOApartment::pumpMessages() noexcept {
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
}

bool ASIOApartment::drainPending() {
  for (;;) {
    Pending* pending = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (queue_.empty()) {
        return quit_;
      }
      pending = queue_.front();
      queue_.pop_front();
    }
    try {
      (*pending->task)();
    } catch (...) {
      pending->error = std::current_exception();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pending->done = true;
    done_cv_.notify_all();
  }
}

void ASIOApartment::threadMain() {
  const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ready_ = SUCCEEDED(com_result);
    started_ = true;
  }
  started_cv_.notify_all();
  if (FAILED(com_result)) {
    return;
  }

  for (;;) {
    pumpMessages();
    if (drainPending()) {
      break;
    }
    // MWMO_INPUTAVAILABLE: a message a driver already peeked at during a task
    // is still "available" and must not leave the thread asleep.
    MsgWaitForMultipleObjectsEx(1, &wake_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
  }
  CoUninitialize();
}

} // namespace orpheus::detail

#endif
