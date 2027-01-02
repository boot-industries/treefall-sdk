// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/export.h>
#include <orpheus/realtime_diagnostics.h>
#include <orpheus/routing_matrix.h>
#include <orpheus/time_domain.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace orpheus {

/// Stable schema version for RealtimeTelemetrySnapshot.
inline constexpr uint32_t kRealtimeTelemetrySchemaVersion = 5;

/// Schema version for the canonical routing-meter payload.
inline constexpr uint32_t kRoutingMeterTelemetrySchemaVersion = 1;

/// Schema version for the per-clip level payload.
inline constexpr uint32_t kClipLevelTelemetrySchemaVersion = 1;
/// Clips that can be measured at once (ITransportController::setClipLevelTargets()).
inline constexpr size_t kClipLevelMaxTargets = 8;
/// Lanes carried by one clip level reading.
inline constexpr size_t kClipLevelMaxLanes = 8;

/// Publish each completed audio callback by default; visual consumers must not
/// wait behind diagnostic decimation. Hosts may explicitly opt into a slower cadence.
inline constexpr uint32_t kRealtimeTelemetryDefaultDecimationBlocks = 1;
/// Maximum logical groups carried by the legacy fields in one telemetry snapshot.
inline constexpr size_t kRealtimeTelemetryMaxGroups = 16;
/// Maximum routing output lanes carried by one telemetry snapshot.
inline constexpr size_t kRealtimeTelemetryMaxOutputs = kRoutingMaxOutputs;
/// Number of snapshots retained by RealtimeTelemetry before new captures drop.
inline constexpr size_t kRealtimeTelemetryCapacity = 64;

/// Canonical routing-level metering captured at one transport publication.
///
/// After an OK routing render with RoutingConfig::enable_metering, availability
/// is Measured. Standard aggregate domains use the active routing configuration:
/// group_aggregate_meters is bounded by num_groups and
/// post_master_output_lane_meters by num_outputs, independently of the
/// optional nested logical-group-output extension. Indices beyond those counts
/// are Unconfigured. If metering is disabled or routing fails, the outer and
/// standard domains are Unmeasured and both window fields are zero. An
/// individual unsupported/unmeasured domain has ignored meter fields while
/// measured domains retain the frame windows.
///
/// peak_window_frames is the saturating sum of successful transport-callback
/// frame counts since the prior successful enqueue. rms_window_frames is the
/// final successful callback's numFrames. Canonical peak is the maximum across
/// the peak window; canonical RMS is from the final callback. A zero-frame
/// callback extends neither window. Logical-lane raw_block_frames remains the
/// independent routing-slice length.
struct RoutingMeterTelemetry {
  uint32_t schema_version{kRoutingMeterTelemetrySchemaVersion};
  MeterAvailability availability{MeterAvailability::Unsupported};
  MeterPeakDefinition aggregate_peak_definition{MeterPeakDefinition::SamplePeak};
  MeterPeakDefinition post_master_output_peak_definition{MeterPeakDefinition::TruePeak4x};
  uint8_t reserved0{0};
  uint16_t post_master_output_count{0};
  uint64_t peak_window_frames{0};
  uint32_t rms_window_frames{0};
  uint32_t reserved1{0};
  std::array<MeterAvailability, kRoutingControlMaxGroups> group_aggregate_availability{};
  std::array<AudioMeter, kRoutingControlMaxGroups> group_aggregate_meters{};
  GroupOutputMeterSnapshot group_output_meters{};
  MeterAvailability master_aggregate_availability{MeterAvailability::Unsupported};
  std::array<uint8_t, 3> reserved2{};
  AudioMeter master_aggregate_meter{};
  std::array<MeterAvailability, kRoutingMaxOutputs> post_master_output_availability{};
  std::array<AudioMeter, kRoutingMaxOutputs> post_master_output_lane_meters{};
};

static_assert(std::is_trivially_copyable_v<RoutingMeterTelemetry>);
static_assert(std::is_standard_layout_v<RoutingMeterTelemetry>);

/// Backend clock reference observed by the transport, carried unchanged from
/// ITransportController::processAudioWithTimeReference().
///
/// device_sample_position and host_time_nanoseconds identify the first frame
/// of the final rendered callback before this publication; block_frames is
/// that callback's frame count, so the snapshot position corresponds to
/// device_sample_position + block_frames on the same device segment. Each
/// value is meaningful only when its *_valid flag is set: zero from the
/// backend, and every processAudio() block, reports unavailable. The device
/// and host clocks are independent domains; consumers must not infer one from
/// the other.
/// A backend whose first block is at device sample position zero reports the
/// device sample position unavailable for that one block, and that same block
/// carries discontinuity=true. Host time availability is independent.
///
/// discontinuity_count is the saturating cumulative number of rendered or
/// rejected blocks that reported a discontinuity since construction. It is a
/// clock epoch: values from snapshots with different counts are not
/// comparable. Because it is cumulative, decimated callbacks and dropped
/// snapshots never hide a clock break; compare against the last count read.
/// discontinuity_in_window is set when at least one discontinuity occurred
/// since the previous successfully enqueued snapshot.
struct RealtimeClockTelemetry {
  uint64_t device_sample_position{0};
  uint64_t host_time_nanoseconds{0};
  uint64_t discontinuity_count{0};
  uint32_t block_frames{0};
  bool device_sample_position_valid{false};
  bool host_time_valid{false};
  bool discontinuity_in_window{false};
  uint8_t reserved0{0};
};

static_assert(std::is_trivially_copyable_v<RealtimeClockTelemetry>);
static_assert(std::is_standard_layout_v<RealtimeClockTelemetry>);

enum class ClipLevelStatus : uint8_t {
  NotMeasured = 0, ///< The handle is not a level target
  NoLiveVoice = 1, ///< A target with no voice in the peak window: it has no reading
  Measured = 2,
};

struct ClipLaneLevel {
  float peak_db{kAudioMeterSilenceDb};
  float rms_db{kAudioMeterSilenceDb};
};

/// Level of one selected clip. The level fields hold a reading only when status is Measured.
struct ClipLevelReading {
  uint64_t handle{0};                   ///< ClipHandle of the target
  uint64_t newest_start_request_tag{0}; ///< Newest live voice, as ActiveVoiceSnapshotEntry
  int64_t newest_start_sample{0};
  uint32_t newest_voice_id{0};
  uint32_t live_voice_count{0}; ///< Voices alive after the final callback
  ClipLevelStatus status{ClipLevelStatus::NotMeasured};
  uint8_t lane_count{0};
  uint8_t clipped_lane_mask{0}; ///< Bit n: lane n reached |x| >= 1.0 in the peak window
  uint8_t reserved0{0};
  uint32_t reserved1{0};
  std::array<ClipLaneLevel, kClipLevelMaxLanes> lanes{};
};

/// Levels of the clips selected with ITransportController::setClipLevelTargets().
///
/// Measuring point: each voice's lanes after clip DSP, gain, fades and pan, before the routing
/// matrix. Routing gain, mute and solo do not change a reading; clip mute does. Levels are sample
/// peak and RMS, not true peak.
///
/// Voices of one clip that overlap read as the level of their sum, lane by lane and sample by
/// sample: that is what the clip feeds into routing. The larger of the two voices would under-read
/// an overlap.
///
/// Peak and the clipped mask cover the window since the previous successfully enqueued snapshot,
/// so a full ring or a decimated publication never loses a peak. RMS covers the final callback.
///
/// A target is Measured when a voice of its handle existed at any time in the peak window. A
/// paused voice is live and reads silence. Once a whole window had no voice the target is
/// NoLiveVoice and its voice and level fields are at their defaults.
struct ClipLevelTelemetry {
  uint32_t schema_version{kClipLevelTelemetrySchemaVersion};
  uint8_t target_count{0}; ///< Zero: clip levels are off
  std::array<uint8_t, 3> reserved0{};
  uint64_t peak_window_frames{0}; ///< Same rule as RoutingMeterTelemetry
  uint32_t rms_window_frames{0};  ///< Frames of the final callback
  uint32_t reserved1{0};
  int64_t block_start_sample{0}; ///< Transport sample of the final callback's first frame
  std::array<ClipLevelReading, kClipLevelMaxTargets> targets{};
};

static_assert(std::is_trivially_copyable_v<ClipLevelTelemetry>);
static_assert(std::is_standard_layout_v<ClipLevelTelemetry>);

/// Status of one handle in `levels`. `reading`, when given, is set to the handle's reading for
/// Measured and to null otherwise.
inline ClipLevelStatus findClipLevel(const ClipLevelTelemetry& levels, uint64_t handle,
                                     const ClipLevelReading** reading = nullptr) noexcept {
  if (reading != nullptr) {
    *reading = nullptr;
  }
  for (size_t index = 0; index < levels.target_count && index < levels.targets.size(); ++index) {
    const ClipLevelReading& target = levels.targets[index];
    if (target.handle != handle) {
      continue;
    }
    if (reading != nullptr && target.status == ClipLevelStatus::Measured) {
      *reading = &target;
    }
    return target.status;
  }
  return ClipLevelStatus::NotMeasured;
}

/// Fixed-size transport, routing, and callback-health observation.
///
/// This is deliberately presentation-neutral. Hosts may build meter histories,
/// FFT analyzers, view models, and smoothing on the message thread after
/// tryRead(); none of that application state belongs in the realtime bridge.
struct RealtimeTelemetrySnapshot {
  uint32_t schema_version{kRealtimeTelemetrySchemaVersion};
  uint64_t sequence{0}; ///< Monotonic capture attempt; gaps identify dropped snapshots.
  TimePoint position{}; ///< Canonical post-block transport position.
  /// Independently aggregated counters. Normal transport publication does not
  /// measure callback duration: zero budget-exceedance counts are not evidence
  /// of callback health, a percentile, voice onset, or acoustic latency.
  RealtimeDiagnosticsSnapshot diagnostics{};
  uint32_t active_voice_count{0};
  uint8_t group_count{0};
  std::array<AudioMeter, kRealtimeTelemetryMaxGroups> group_meters{};
  uint8_t output_count{0};
  std::array<AudioMeter, kRealtimeTelemetryMaxOutputs> output_meters{};
  AudioMeter master_meter{};
  RoutingMeterTelemetry routing_meters{};
  RealtimeClockTelemetry clock{};   ///< Backend clock reference; see RealtimeClockTelemetry.
  ClipLevelTelemetry clip_levels{}; ///< Levels of the selected clips; see ClipLevelTelemetry.
};

static_assert(std::is_trivially_copyable_v<RealtimeTelemetrySnapshot>);
static_assert(std::is_standard_layout_v<RealtimeTelemetrySnapshot>);

/// Fixed-capacity single-producer/single-consumer realtime telemetry bridge.
///
/// Thread and lifetime contract:
/// - Exactly one realtime producer calls beginRealtimeBlock(),
///   reportUnderrunFromRealtime(), and publishFromRealtime().
/// - Exactly one message-thread consumer calls tryRead().
/// - setDecimationBlocks() and the const queries may be called from any thread.
/// - The bridge must outlive both producer and consumer; callers must stop both
///   threads before destroying it.
///
/// The producer never allocates, locks, blocks, performs I/O, or overwrites an
/// unread slot. The fixed-capacity ring is allocated during construction; the
/// realtime methods only copy into preallocated slots. A full ring drops the
/// new snapshot and increments the drop count. The consumer owns all work
/// performed after tryRead().
class ORPHEUS_API RealtimeTelemetry {
public:
  explicit RealtimeTelemetry(
      uint32_t decimationBlocks = kRealtimeTelemetryDefaultDecimationBlocks) noexcept;
  ~RealtimeTelemetry() noexcept;

  RealtimeTelemetry(const RealtimeTelemetry&) = delete;
  RealtimeTelemetry& operator=(const RealtimeTelemetry&) = delete;

  /// Record one callback and return true when this block should be captured.
  /// Call once per realtime callback, before publishFromRealtime().
  /// No callback duration is measured here. Backend opt-in timing under
  /// ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING feeds the performance monitor only,
  /// not this bridge's diagnostic threshold counters.
  [[nodiscard]] bool beginRealtimeBlock(uint32_t bufferFrames, uint32_t sampleRate) noexcept;

  /// Add one streamed-page miss to the next diagnostics snapshot, including a miss that was
  /// concealed and one that only affected a loop-boundary interpolation frame.
  void reportUnderrunFromRealtime() noexcept;

  /// Publish a due snapshot by copying into the fixed ring slot. Returns false
  /// when full; attempt sequence advances before that capacity check. The
  /// bridge stamps schema_version, sequence, diagnostics, and nested schemas.
  [[nodiscard]] bool publishFromRealtime(const RealtimeTelemetrySnapshot& snapshot) noexcept;
  [[nodiscard]] bool tryRead(RealtimeTelemetrySnapshot& snapshot) noexcept;

  /// Capture one snapshot after each N callbacks. Zero is clamped to one.
  void setDecimationBlocks(uint32_t blocks) noexcept;
  [[nodiscard]] uint32_t decimationBlocks() const noexcept;

  [[nodiscard]] uint64_t droppedSnapshotCount() const noexcept;
  [[nodiscard]] size_t pendingSnapshotCount() const noexcept;

private:
  // The payload is intentionally heap-backed so stack construction of this
  // bridge remains bounded after the multichannel meter schema expansion.
  std::unique_ptr<RealtimeTelemetrySnapshot[]> snapshots_;
  std::atomic<uint64_t> write_index_{0};
  std::atomic<uint64_t> read_index_{0};
  std::atomic<uint64_t> dropped_snapshot_count_{0};
  std::atomic<uint32_t> decimation_blocks_{kRealtimeTelemetryDefaultDecimationBlocks};

  RealtimeDiagnostics diagnostics_{};
  uint32_t blocks_since_snapshot_{0}; // Producer thread only.
  uint64_t next_sequence_{1};         // Producer thread only.
};

} // namespace orpheus
