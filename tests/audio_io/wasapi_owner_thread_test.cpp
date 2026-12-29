// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <vector>

#include "../../src/platform/audio_drivers/wasapi/wasapi_owner_thread.h"

namespace orpheus {
namespace {

// The thread on which the Windows driver acquires and releases its stream
// services. The class is host-neutral, so its ordering and thread identity are
// verified on every platform and under ThreadSanitizer; the driver's use of it
// is covered by the Windows driver test.

TEST(WASAPIOwnerThreadTest, RunsOnTheCallerUntilStarted) {
  detail::WASAPIOwnerThread owner;
  const std::thread::id ran_on = owner.call([] { return std::this_thread::get_id(); });
  EXPECT_EQ(ran_on, std::this_thread::get_id());
}

TEST(WASAPIOwnerThreadTest, CallsFromDifferentThreadsRunOnOneOtherThread) {
  detail::WASAPIOwnerThread owner;
  ASSERT_TRUE(owner.start());
  ASSERT_TRUE(owner.start()) << "a second start keeps the running thread";

  const std::thread::id first = owner.call([] { return std::this_thread::get_id(); });
  EXPECT_NE(first, std::this_thread::get_id());

  std::array<std::thread::id, 3> ran_on{};
  std::array<std::thread::id, 3> callers{};
  for (size_t index = 0; index < ran_on.size(); ++index) {
    std::thread caller([&owner, &ran_on, &callers, index] {
      callers[index] = std::this_thread::get_id();
      ran_on[index] = owner.call([] { return std::this_thread::get_id(); });
    });
    caller.join();
  }
  for (size_t index = 0; index < ran_on.size(); ++index) {
    EXPECT_EQ(ran_on[index], first);
    EXPECT_NE(ran_on[index], callers[index]);
  }
}

TEST(WASAPIOwnerThreadTest, CallReturnsOnlyAfterItsWorkHasFinished) {
  detail::WASAPIOwnerThread owner;
  ASSERT_TRUE(owner.start());

  // Not atomic: call() itself must order the owner's write before the caller's
  // read. ThreadSanitizer reports the race if it does not.
  int value = 0;
  for (int round = 1; round <= 1000; ++round) {
    owner.call([&value, round] { value = round; });
    ASSERT_EQ(value, round);
  }
}

TEST(WASAPIOwnerThreadTest, ConcurrentCallersAreServedOneAtATime) {
  constexpr int kCallers = 6;
  constexpr int kCallsEach = 500;

  detail::WASAPIOwnerThread owner;
  ASSERT_TRUE(owner.start());

  // Touched only inside work, so it is safe exactly when work never overlaps.
  int in_flight = 0;
  int overlaps = 0;
  int total = 0;
  std::atomic<bool> go{false};
  std::vector<std::thread> callers;
  callers.reserve(kCallers);
  for (int caller = 0; caller < kCallers; ++caller) {
    callers.emplace_back([&] {
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int call = 0; call < kCallsEach; ++call) {
        owner.call([&] {
          ++in_flight;
          overlaps += in_flight != 1 ? 1 : 0;
          ++total;
          --in_flight;
        });
      }
    });
  }
  go.store(true, std::memory_order_release);
  for (std::thread& caller : callers) {
    caller.join();
  }

  const int counted = owner.call([&total] { return total; });
  EXPECT_EQ(counted, kCallers * kCallsEach);
  EXPECT_EQ(owner.call([&overlaps] { return overlaps; }), 0);
}

TEST(WASAPIOwnerThreadTest, DestructionOnAnotherThreadEndsTheOwner) {
  auto owner = std::make_unique<detail::WASAPIOwnerThread>();
  ASSERT_TRUE(owner->start());
  bool released = false;
  owner->call([&released] { released = true; });

  // Created and used here, destroyed elsewhere: the destructor joins the owner
  // thread and needs nothing from the thread that created it.
  std::thread destroyer([moved = std::move(owner)]() mutable { moved.reset(); });
  destroyer.join();
  EXPECT_TRUE(released);
}

} // namespace
} // namespace orpheus
