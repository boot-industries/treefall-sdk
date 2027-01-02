// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_driver.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace orpheus::detail {

/// Unread wake records a backend keeps before new ones are dropped.
inline constexpr size_t kDeviceWakeRecordCapacity = 256;

/// Longest a stream may stand still across wakes before it is reported as not advancing.
inline constexpr uint64_t kDeviceStreamProgressGraceNs = 1'000'000'000ULL;

/// Device service timing of one output stream: what each wake of the render thread found and
/// did, and the stream's state after it.
///
/// Threads: reset() runs on the control thread while no render thread exists. The render
/// thread calls setScheduling() once and then, for each wake, beginWake(), observeClock() and
/// endWake() in that order; none of them allocates, locks or waits. One consumer calls read(),
/// never concurrently with reset(). state() may be called from any thread at any time.
class DeviceServiceLog {
public:
  DeviceServiceLog()
      : records_(std::make_unique<AudioDeviceWakeRecord[]>(kDeviceWakeRecordCapacity)) {}

  DeviceServiceLog(const DeviceServiceLog&) = delete;
  DeviceServiceLog& operator=(const DeviceServiceLog&) = delete;

  /// Starts a new stream: every count, the scheduling and the unread records are cleared. A
  /// zero period or rate means the device period is unknown, and then no wake is late.
  void reset(uint32_t period_frames, uint32_t sample_rate) noexcept {
    period_ns_ = sample_rate != 0
                     ? static_cast<uint64_t>(period_frames) * 1'000'000'000ULL / sample_rate
                     : 0;
    previous_wake_ns_ = 0;
    has_marker_ = false;
    wake_ = {};
    current_ = {};
    current_.device_period_frames = period_frames;
    read_index_.store(0, std::memory_order_relaxed);
    write_index_.store(0, std::memory_order_relaxed);
    publishState();
  }

  /// Whether the render thread obtained its realtime scheduling.
  void setScheduling(bool realtime) noexcept {
    current_.scheduling =
        realtime ? AudioRenderThreadScheduling::Realtime : AudioRenderThreadScheduling::Normal;
    publishState();
  }

  /// A wake at `wake_ns`; zero when the backend has no monotonic time. Such a wake is not
  /// timed, and the next one is measured from the last wake that was.
  void beginWake(uint64_t wake_ns) noexcept {
    wake_ = {};
    wake_.wake_time_ns = wake_ns;
    if (wake_ns == 0) {
      return;
    }
    if (previous_wake_ns_ != 0 && period_ns_ != 0 && wake_ns > previous_wake_ns_ + period_ns_) {
      wake_.lateness_ns = wake_ns - previous_wake_ns_ - period_ns_;
    }
    wake_.late = period_ns_ != 0 && wake_.lateness_ns >= period_ns_ / 2;
    previous_wake_ns_ = wake_ns;
  }

  /// The device clock reading of this wake, and with it whether the stream has moved since an
  /// earlier one: by the device clock, or by the frames handed over when it gave no reading.
  /// A wake without a time cannot be judged and leaves the progress as it was.
  void observeClock(bool valid, uint64_t clock_frames, uint64_t clock_time_ns) noexcept {
    current_.device_clock_valid = valid;
    current_.device_clock_frames = clock_frames;
    current_.device_clock_time_ns = clock_time_ns;
    const uint64_t now_ns = wake_.wake_time_ns;
    if (now_ns == 0) {
      return;
    }
    const uint64_t marker = valid ? clock_frames : current_.rendered_frames;
    if (!has_marker_ || marker_is_clock_ != valid) {
      // The two markers do not compare, so a change of source is no movement.
      if (!has_marker_) {
        last_advance_ns_ = now_ns;
      }
      has_marker_ = true;
      marker_is_clock_ = valid;
      marker_ = marker;
    } else if (marker != marker_) {
      marker_ = marker;
      last_advance_ns_ = now_ns;
      current_.progress = AudioStreamProgress::Advancing;
    } else if (now_ns - last_advance_ns_ >= kDeviceStreamProgressGraceNs &&
               current_.progress != AudioStreamProgress::NotAdvancing) {
      current_.progress = AudioStreamProgress::NotAdvancing;
      ++current_.not_advancing_count;
    }
  }

  /// Ends the wake: records it and publishes the stream state. `end_ns` is when the written
  /// frames were handed to the device.
  void endWake(uint64_t end_ns, uint32_t queued_frames, uint32_t written_frames,
               bool discontinuity) noexcept {
    wake_.sequence = ++current_.wake_count;
    if (written_frames != 0 && wake_.wake_time_ns != 0 && end_ns > wake_.wake_time_ns) {
      wake_.wake_to_release_ns = end_ns - wake_.wake_time_ns;
    }
    wake_.queued_frames = queued_frames;
    wake_.written_frames = written_frames;
    wake_.discontinuity = discontinuity;
    if (wake_.late) {
      ++current_.late_wake_count;
    }
    current_.rendered_frames += written_frames;
    current_.observed_time_ns = wake_.wake_time_ns;
    pushRecord();
    publishState();
  }

  /// Copies the oldest unread records, at most `capacity`, and returns their count.
  size_t read(AudioDeviceWakeRecord* records, size_t capacity) noexcept {
    const uint64_t read_index = read_index_.load(std::memory_order_relaxed);
    const uint64_t write_index = write_index_.load(std::memory_order_acquire);
    const size_t count = std::min(static_cast<size_t>(write_index - read_index), capacity);
    for (size_t index = 0; index < count; ++index) {
      records[index] = records_[(read_index + index) % kDeviceWakeRecordCapacity];
    }
    read_index_.store(read_index + count, std::memory_order_release);
    return count;
  }

  /// The state after the latest wake. A copy that overlaps a publication is retried. After
  /// kStateReadAttempts copies the last one is returned as it is: its fields may then come
  /// from neighbouring wakes, but each is a value the render thread published.
  AudioDeviceStreamState state() const noexcept {
    AudioDeviceStreamState copy;
    copy.supported = true;
    copy.progress_grace_ns = kDeviceStreamProgressGraceNs;
    for (uint32_t attempt = 0; attempt < kStateReadAttempts; ++attempt) {
      const uint64_t revision = published_.revision.load(std::memory_order_acquire);
      copy.scheduling = published_.scheduling.load(std::memory_order_acquire);
      copy.wake_count = published_.wake_count.load(std::memory_order_acquire);
      copy.late_wake_count = published_.late_wake_count.load(std::memory_order_acquire);
      copy.rendered_frames = published_.rendered_frames.load(std::memory_order_acquire);
      copy.dropped_wake_records = published_.dropped_wake_records.load(std::memory_order_acquire);
      copy.observed_time_ns = published_.observed_time_ns.load(std::memory_order_acquire);
      copy.device_period_frames = published_.device_period_frames.load(std::memory_order_acquire);
      copy.progress = published_.progress.load(std::memory_order_acquire);
      copy.device_clock_valid = published_.device_clock_valid.load(std::memory_order_acquire);
      copy.device_clock_frames = published_.device_clock_frames.load(std::memory_order_acquire);
      copy.device_clock_time_ns = published_.device_clock_time_ns.load(std::memory_order_acquire);
      copy.not_advancing_count = published_.not_advancing_count.load(std::memory_order_acquire);
      if ((revision & 1u) == 0 && published_.revision.load(std::memory_order_acquire) == revision) {
        break;
      }
    }
    return copy;
  }

private:
  static_assert(std::atomic<uint64_t>::is_always_lock_free,
                "device service timing requires lock-free uint64_t atomics");

  static constexpr uint32_t kStateReadAttempts = 8;

  /// An odd revision marks a publication in progress. Every field is atomic, and each is
  /// stored with release and loaded with acquire, so a reader that sees a new field also sees
  /// the revision that announced it.
  struct PublishedState {
    std::atomic<uint64_t> revision{0};
    std::atomic<AudioRenderThreadScheduling> scheduling{AudioRenderThreadScheduling::Unknown};
    std::atomic<uint64_t> wake_count{0};
    std::atomic<uint64_t> late_wake_count{0};
    std::atomic<uint64_t> rendered_frames{0};
    std::atomic<uint64_t> dropped_wake_records{0};
    std::atomic<uint64_t> observed_time_ns{0};
    std::atomic<uint32_t> device_period_frames{0};
    std::atomic<AudioStreamProgress> progress{AudioStreamProgress::Unknown};
    std::atomic<bool> device_clock_valid{false};
    std::atomic<uint64_t> device_clock_frames{0};
    std::atomic<uint64_t> device_clock_time_ns{0};
    std::atomic<uint64_t> not_advancing_count{0};
  };

  void pushRecord() noexcept {
    const uint64_t write_index = write_index_.load(std::memory_order_relaxed);
    const uint64_t read_index = read_index_.load(std::memory_order_acquire);
    if (write_index - read_index >= kDeviceWakeRecordCapacity) {
      ++current_.dropped_wake_records;
      return;
    }
    records_[write_index % kDeviceWakeRecordCapacity] = wake_;
    write_index_.store(write_index + 1, std::memory_order_release);
  }

  void publishState() noexcept {
    const uint64_t revision = published_.revision.load(std::memory_order_relaxed);
    published_.revision.store(revision + 1, std::memory_order_release);
    published_.scheduling.store(current_.scheduling, std::memory_order_release);
    published_.wake_count.store(current_.wake_count, std::memory_order_release);
    published_.late_wake_count.store(current_.late_wake_count, std::memory_order_release);
    published_.rendered_frames.store(current_.rendered_frames, std::memory_order_release);
    published_.dropped_wake_records.store(current_.dropped_wake_records, std::memory_order_release);
    published_.observed_time_ns.store(current_.observed_time_ns, std::memory_order_release);
    published_.device_period_frames.store(current_.device_period_frames, std::memory_order_release);
    published_.progress.store(current_.progress, std::memory_order_release);
    published_.device_clock_valid.store(current_.device_clock_valid, std::memory_order_release);
    published_.device_clock_frames.store(current_.device_clock_frames, std::memory_order_release);
    published_.device_clock_time_ns.store(current_.device_clock_time_ns, std::memory_order_release);
    published_.not_advancing_count.store(current_.not_advancing_count, std::memory_order_release);
    published_.revision.store(revision + 2, std::memory_order_release);
  }

  // Render thread only, except in reset().
  uint64_t period_ns_{0};
  uint64_t previous_wake_ns_{0};
  /// Where the stream stood when it last moved, and when that was.
  bool has_marker_{false};
  bool marker_is_clock_{false};
  uint64_t marker_{0};
  uint64_t last_advance_ns_{0};
  AudioDeviceWakeRecord wake_{};
  AudioDeviceStreamState current_{};

  std::unique_ptr<AudioDeviceWakeRecord[]> records_;
  std::atomic<uint64_t> write_index_{0};
  std::atomic<uint64_t> read_index_{0};
  PublishedState published_;
};

} // namespace orpheus::detail
