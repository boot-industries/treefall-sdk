// SPDX-License-Identifier: MIT
#include <common/device_service_log.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace orpheus {
namespace {

// 480 frames at 48 kHz: a 10 ms device period.
constexpr uint32_t kPeriodFrames = 480;
constexpr uint32_t kSampleRate = 48000;
constexpr uint64_t kMs = 1'000'000ULL;
constexpr uint64_t kPeriodNs = 10 * kMs;

/// One wake at `wake_ns` that writes `written` frames and hands them over 1 ms later.
void wake(detail::DeviceServiceLog& log, uint64_t wake_ns, uint32_t written = kPeriodFrames) {
  log.beginWake(wake_ns);
  log.observeClock(false, 0, 0);
  log.endWake(wake_ns + kMs, 0, written, false);
}

AudioDeviceWakeRecord readOne(detail::DeviceServiceLog& log) {
  AudioDeviceWakeRecord record;
  EXPECT_EQ(log.read(&record, 1), 1u);
  return record;
}

TEST(DeviceServiceLogTest, LatenessIsTheTimePastOnePeriodAndCountsFromHalfAPeriod) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);

  // The first wake has nothing to be late against; an early or exact one is on time.
  uint64_t now = 100 * kMs;
  wake(log, now);
  EXPECT_EQ(readOne(log).lateness_ns, 0u);
  now += kPeriodNs - kMs;
  wake(log, now);
  EXPECT_EQ(readOne(log).lateness_ns, 0u);
  now += kPeriodNs;
  wake(log, now);
  EXPECT_EQ(readOne(log).lateness_ns, 0u);

  // One nanosecond below half a period is reported as lateness but not as late.
  now += kPeriodNs + kPeriodNs / 2 - 1;
  wake(log, now);
  AudioDeviceWakeRecord record = readOne(log);
  EXPECT_EQ(record.lateness_ns, kPeriodNs / 2 - 1);
  EXPECT_FALSE(record.late);
  now += kPeriodNs + kPeriodNs / 2;
  wake(log, now);
  record = readOne(log);
  EXPECT_EQ(record.lateness_ns, kPeriodNs / 2);
  EXPECT_TRUE(record.late);

  const AudioDeviceStreamState state = log.state();
  EXPECT_TRUE(state.supported);
  EXPECT_EQ(state.wake_count, 5u);
  EXPECT_EQ(state.late_wake_count, 1u);
  EXPECT_EQ(state.observed_time_ns, now);
  EXPECT_EQ(state.device_period_frames, kPeriodFrames);
}

TEST(DeviceServiceLogTest, AWakeWithoutATimeIsNotTimedAndDoesNotMoveTheReference) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  wake(log, 100 * kMs);
  log.beginWake(0);
  log.endWake(105 * kMs, 0, kPeriodFrames, false);
  wake(log, 130 * kMs);

  std::array<AudioDeviceWakeRecord, 3> records{};
  ASSERT_EQ(log.read(records.data(), records.size()), 3u);
  EXPECT_EQ(records[1].lateness_ns, 0u);
  EXPECT_FALSE(records[1].late);
  EXPECT_EQ(records[1].wake_to_release_ns, 0u);
  // Measured from the last timed wake: 30 ms after it, 20 ms past one period.
  EXPECT_EQ(records[2].lateness_ns, 20 * kMs);
  EXPECT_TRUE(records[2].late);
}

TEST(DeviceServiceLogTest, AnUnknownPeriodNeverMakesAWakeLate) {
  constexpr std::array<std::array<uint32_t, 2>, 2> kUnknown{
      {{{0u, kSampleRate}}, {{kPeriodFrames, 0u}}}};
  for (const auto& unknown : kUnknown) {
    detail::DeviceServiceLog log;
    log.reset(unknown[0], unknown[1]);
    wake(log, 100 * kMs);
    wake(log, 900 * kMs);
    EXPECT_EQ(log.state().wake_count, 2u);
    EXPECT_EQ(log.state().late_wake_count, 0u);
  }
}

TEST(DeviceServiceLogTest, ARecordCarriesWhatTheWakeFoundAndDid) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  log.beginWake(100 * kMs);
  log.endWake(103 * kMs, 480, 240, true);
  // A wake that writes nothing hands nothing over, so it has no release time.
  log.beginWake(110 * kMs);
  log.endWake(112 * kMs, 960, 0, false);

  AudioDeviceWakeRecord record = readOne(log);
  EXPECT_EQ(record.sequence, 1u);
  EXPECT_EQ(record.wake_time_ns, 100 * kMs);
  EXPECT_EQ(record.wake_to_release_ns, 3 * kMs);
  EXPECT_EQ(record.queued_frames, 480u);
  EXPECT_EQ(record.written_frames, 240u);
  EXPECT_TRUE(record.discontinuity);
  record = readOne(log);
  EXPECT_EQ(record.sequence, 2u);
  EXPECT_EQ(record.wake_to_release_ns, 0u);
  EXPECT_EQ(record.queued_frames, 960u);
  EXPECT_EQ(record.written_frames, 0u);
  EXPECT_FALSE(record.discontinuity);
  EXPECT_EQ(log.state().rendered_frames, 240u);
}

TEST(DeviceServiceLogTest, AFullQueueDropsNewRecordsAndCountsThem) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  constexpr uint64_t kDropped = 10;
  uint64_t now = kPeriodNs;
  for (uint64_t index = 0; index < detail::kDeviceWakeRecordCapacity + kDropped; ++index) {
    wake(log, now);
    now += kPeriodNs;
  }
  EXPECT_EQ(log.state().dropped_wake_records, kDropped);

  // The oldest records survive, in order, across reads of any size.
  std::vector<AudioDeviceWakeRecord> records(detail::kDeviceWakeRecordCapacity + 1);
  ASSERT_EQ(log.read(records.data(), 7), 7u);
  ASSERT_EQ(log.read(records.data() + 7, records.size() - 7),
            detail::kDeviceWakeRecordCapacity - 7);
  for (size_t index = 0; index < detail::kDeviceWakeRecordCapacity; ++index) {
    ASSERT_EQ(records[index].sequence, index + 1);
  }
  EXPECT_EQ(log.read(records.data(), records.size()), 0u);

  // The next record shows the loss as a gap in the sequence.
  wake(log, now);
  EXPECT_EQ(readOne(log).sequence, detail::kDeviceWakeRecordCapacity + kDropped + 1);
  EXPECT_EQ(log.state().dropped_wake_records, kDropped);
}

TEST(DeviceServiceLogTest, AResetStartsANewStream) {
  detail::DeviceServiceLog log;
  EXPECT_EQ(log.state().scheduling, AudioRenderThreadScheduling::Unknown);
  log.reset(kPeriodFrames, kSampleRate);
  log.setScheduling(true);
  EXPECT_EQ(log.state().scheduling, AudioRenderThreadScheduling::Realtime);
  wake(log, 100 * kMs);
  wake(log, 200 * kMs);
  EXPECT_EQ(log.state().late_wake_count, 1u);

  log.reset(128, kSampleRate);
  const AudioDeviceStreamState state = log.state();
  EXPECT_EQ(state.scheduling, AudioRenderThreadScheduling::Unknown);
  EXPECT_EQ(state.wake_count, 0u);
  EXPECT_EQ(state.late_wake_count, 0u);
  EXPECT_EQ(state.rendered_frames, 0u);
  EXPECT_EQ(state.observed_time_ns, 0u);
  EXPECT_EQ(state.device_period_frames, 128u);
  AudioDeviceWakeRecord record;
  EXPECT_EQ(log.read(&record, 1), 0u);

  log.setScheduling(false);
  EXPECT_EQ(log.state().scheduling, AudioRenderThreadScheduling::Normal);
  // The time the stream was stopped is not lateness.
  wake(log, 900 * kMs);
  record = readOne(log);
  EXPECT_EQ(record.sequence, 1u);
  EXPECT_EQ(record.lateness_ns, 0u);
}

/// One wake at `wake_ns` with a device clock reading, writing one period.
void clockedWake(detail::DeviceServiceLog& log, uint64_t wake_ns, uint64_t clock_frames) {
  log.beginWake(wake_ns);
  log.observeClock(true, clock_frames, wake_ns);
  log.endWake(wake_ns, 0, kPeriodFrames, false);
}

TEST(DeviceServiceLogTest, AStillDeviceClockIsReportedOnceTheGraceTimeHasPassed) {
  constexpr uint64_t kGrace = detail::kDeviceStreamProgressGraceNs;
  constexpr uint64_t kStart = 100 * kMs;
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  clockedWake(log, kStart, 0);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Unknown);
  const uint64_t moved = kStart + kPeriodNs;
  clockedWake(log, moved, 480);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Advancing);

  // Frames are still written on every wake: the device clock decides.
  clockedWake(log, moved + kGrace - 1, 480);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Advancing);
  EXPECT_EQ(log.state().not_advancing_count, 0u);
  clockedWake(log, moved + kGrace, 480);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
  clockedWake(log, moved + 3 * kGrace, 480);
  AudioDeviceStreamState state = log.state();
  EXPECT_EQ(state.progress, AudioStreamProgress::NotAdvancing);
  EXPECT_EQ(state.not_advancing_count, 1u);
  EXPECT_EQ(state.progress_grace_ns, kGrace);
  EXPECT_TRUE(state.device_clock_valid);
  EXPECT_EQ(state.device_clock_frames, 480u);
  EXPECT_EQ(state.device_clock_time_ns, moved + 3 * kGrace);

  // Movement ends it, and the grace time runs again from there.
  const uint64_t resumed = moved + 3 * kGrace + kPeriodNs;
  clockedWake(log, resumed, 481);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Advancing);
  EXPECT_EQ(log.state().not_advancing_count, 1u);
  clockedWake(log, resumed + kGrace, 481);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
  EXPECT_EQ(log.state().not_advancing_count, 2u);

  log.reset(kPeriodFrames, kSampleRate);
  state = log.state();
  EXPECT_EQ(state.progress, AudioStreamProgress::Unknown);
  EXPECT_EQ(state.not_advancing_count, 0u);
  EXPECT_FALSE(state.device_clock_valid);
}

TEST(DeviceServiceLogTest, AClockThatNeverMovesIsReportedFromTheFirstWake) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  clockedWake(log, 100 * kMs, 0);
  clockedWake(log, 100 * kMs + detail::kDeviceStreamProgressGraceNs - 1, 0);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Unknown);
  clockedWake(log, 100 * kMs + detail::kDeviceStreamProgressGraceNs, 0);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
  EXPECT_EQ(log.state().not_advancing_count, 1u);
}

TEST(DeviceServiceLogTest, WithoutAClockTheRenderedFramesShowWhetherTheStreamAdvances) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  // The frames of one wake are seen by the next.
  uint64_t now = 100 * kMs;
  wake(log, now);
  now += kPeriodNs;
  wake(log, now);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Advancing);
  EXPECT_FALSE(log.state().device_clock_valid);
  now += kPeriodNs;
  wake(log, now, 0);
  const uint64_t moved = now;
  wake(log, moved + detail::kDeviceStreamProgressGraceNs - 1, 0);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Advancing);
  wake(log, moved + detail::kDeviceStreamProgressGraceNs, 0);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
}

TEST(DeviceServiceLogTest, LosingOrGainingTheClockIsNotMovement) {
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  clockedWake(log, 100 * kMs, 7);
  clockedWake(log, 100 * kMs + detail::kDeviceStreamProgressGraceNs, 7);
  ASSERT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
  // The rendered frames differ from the clock position, and so does the
  // position the clock comes back with.
  wake(log, 1200 * kMs, 0);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
  clockedWake(log, 1210 * kMs, 7);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::NotAdvancing);
  clockedWake(log, 1220 * kMs, 8);
  EXPECT_EQ(log.state().progress, AudioStreamProgress::Advancing);
  EXPECT_EQ(log.state().not_advancing_count, 1u);
}

TEST(DeviceServiceLogTest, AReaderAndTheRenderThreadRunConcurrently) {
  constexpr uint64_t kWakes = 4000;
  detail::DeviceServiceLog log;
  log.reset(kPeriodFrames, kSampleRate);
  std::atomic<bool> finished{false};
  std::thread writer([&log, &finished] {
    log.setScheduling(true);
    for (uint64_t index = 1; index <= kWakes; ++index) {
      wake(log, index * kPeriodNs, static_cast<uint32_t>(index));
      if (index % 64 == 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
    }
    finished.store(true, std::memory_order_release);
  });

  uint64_t records_read = 0;
  uint64_t last_sequence = 0;
  uint64_t last_wake_count = 0;
  bool records_intact = true;
  bool state_moves_forward = true;
  std::array<AudioDeviceWakeRecord, 32> records{};
  const auto drain = [&] {
    while (const size_t count = log.read(records.data(), records.size())) {
      for (size_t index = 0; index < count; ++index) {
        const AudioDeviceWakeRecord& record = records[index];
        records_intact = records_intact && record.sequence > last_sequence &&
                         record.wake_time_ns == record.sequence * kPeriodNs &&
                         record.written_frames == record.sequence &&
                         record.wake_to_release_ns == kMs;
        last_sequence = record.sequence;
      }
      records_read += count;
    }
  };
  while (!finished.load(std::memory_order_acquire)) {
    const AudioDeviceStreamState state = log.state();
    state_moves_forward = state_moves_forward && state.wake_count >= last_wake_count;
    last_wake_count = state.wake_count;
    drain();
  }
  writer.join();
  drain();

  EXPECT_TRUE(records_intact);
  EXPECT_TRUE(state_moves_forward);
  // Every wake is either read or counted as dropped.
  const AudioDeviceStreamState state = log.state();
  EXPECT_EQ(state.wake_count, kWakes);
  EXPECT_EQ(records_read + state.dropped_wake_records, kWakes);
  EXPECT_EQ(state.rendered_frames, kWakes * (kWakes + 1) / 2);
  EXPECT_EQ(state.observed_time_ns, kWakes * kPeriodNs);
  EXPECT_EQ(state.scheduling, AudioRenderThreadScheduling::Realtime);
}

} // namespace
} // namespace orpheus
