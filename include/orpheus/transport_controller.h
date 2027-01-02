// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/channel_format.h>
#include <orpheus/clip_dsp.h>
#include <orpheus/errors.h>
#include <orpheus/export.h>
#include <orpheus/realtime_telemetry.h>
#include <orpheus/routing_matrix.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace orpheus {

// Forward declarations
namespace core {
class SessionGraph;
} // namespace core

using ClipHandle = uint64_t;

using StartRequestTag = uint64_t;

/// Fade curve types for clip fades
enum class FadeCurve : uint8_t {
  Linear = 0,     ///< f(x) = x
  EqualPower = 1, ///< f(x) = sin(x * π/2) - constant power crossfades
  Exponential = 2 ///< f(x) = x² - dramatic effect
};

/// Playback state for clips
enum class PlaybackState : uint8_t {
  Stopped = 0, ///< Clip is not playing
  Playing = 1, ///< Clip is actively playing
  Paused = 2,  ///< Clip is held by pauseClip(): silent, position retained
  Stopping = 3 ///< Clip is fading out before stop
};

/// Length of the pause and resume declick ramp, in seconds of output time.
///
/// pauseClip() and resumeClip() ramp a voice over max(1, llround(kClipPauseRampSeconds *
/// sampleRate)) output frames along a raised cosine, 0.5 - 0.5 * cos(pi * k / N), the same shape
/// in both directions. The ramp is independent of the clip's fades and playback rate.
inline constexpr double kClipPauseRampSeconds = 0.010;

/// Voice allocation policy for a clip.
///
/// Governs what happens when a clip is fired while one or more of its voices
/// are already active. Host-neutral: broadcast/soundboard hosts typically
/// select MonoWithFadeOverlap; per-track multitrack hosts typically use
/// MonoStrict; layering hosts use Polyphonic.
enum class VoiceMode : uint8_t {
  /// One primary voice per clip identity. Firing while a voice is *playing*
  /// restarts it in place. Firing while a voice is *fading out* leaves that
  /// tail to complete naturally and starts a fresh voice alongside it
  /// (voices == 2 only during the fade-overlap window). Typical for
  /// broadcast/soundboard hosts.
  MonoWithFadeOverlap = 0,

  /// Full polyphony: every fire allocates a new voice, up to the per-clip voice cap
  /// (setMaxVoicesPerClip(); default 8), with oldest-voice eviction on overflow. This is
  /// the SDK's historical behavior and the default for backward compatibility.
  Polyphonic = 1,

  /// Strict single voice. Firing while playing restarts from zero with no fade
  /// tail — the previous voice is cut and replaced sample-accurately. Typical
  /// for per-track multitrack hosts, and for stingers / hard cues.
  MonoStrict = 2
};

/// Sample-accurate transport position
/// Sample counts are authoritative; seconds and beats are derived
struct TransportPosition {
  int64_t samples; ///< Absolute position in samples (authoritative)
  double seconds;  ///< Derived: samples / sample_rate
  double beats;    ///< Derived: seconds * session tempo (SessionGraph::tempo) / 60.0
};

/// Stable schema version for TransportCallbackTelemetry.
inline constexpr uint32_t kTransportCallbackTelemetrySchemaVersion = 1;

/// Stable schema version for ActiveVoiceSnapshot.
inline constexpr uint32_t kActiveVoiceSnapshotSchemaVersion = 2;

/// Audio-thread settlement for one nonzero host start-request identity. ScheduleMissed and
/// ScheduleCancelled were appended in 0.9.7 (schema 2); they settle scheduled starts only.
enum class StartSettlementOutcome : uint8_t {
  Started = 0,
  ActiveVoiceLimitRejected = 1,
  /// A scheduled start whose moment had passed when the audio thread consumed it: the transport
  /// sample was behind the transport position, or the source voice was absent, stopping or had
  /// already ended. Nothing starts.
  ScheduleMissed = 2,
  /// A pending scheduled start removed before it fired: cancelScheduledStart(), a stop, panic or
  /// choke that selects the clip it would start, or a source voice that stopped, was replaced or
  /// was retired without reaching its end by itself. Nothing starts.
  ScheduleCancelled = 3
};

/// Retained result of one tagged start at its command-processing position.
struct StartSettlementRecord {
  uint64_t sequence = 0;
  StartRequestTag requestTag = 0;
  ClipHandle handle = 0;
  uint32_t voiceId = 0;
  TransportPosition position{};
  StartSettlementOutcome outcome = StartSettlementOutcome::Started;
};

/// Stable schema and bounded retention for tagged start settlements.
inline constexpr uint32_t kStartSettlementSnapshotSchemaVersion = 2;
inline constexpr size_t kStartSettlementSnapshotCapacity = 64;

/// Coherent value snapshot ordered by ascending sequence.
///
/// Tag-zero starts are absent. overwrittenCount reports records evicted from
/// the 64-entry window. sequenceExhausted is terminal for this controller:
/// later tagged commands cannot mutate voices and publish no record or callback.
struct StartSettlementSnapshot {
  uint32_t schemaVersion = kStartSettlementSnapshotSchemaVersion;
  uint32_t entryCount = 0;
  uint8_t sequenceExhausted = 0;
  uint8_t reserved[7]{};
  uint64_t oldestSequence = 0;
  uint64_t latestSequence = 0;
  uint64_t overwrittenCount = 0;
  std::array<StartSettlementRecord, kStartSettlementSnapshotCapacity> entries{};
};

/// How a scheduled start (startClipAfter(), startClipAt()) chokes other voices when it fires.
enum class ScheduledStartChoke : uint8_t {
  /// As startClip(): the clip's stop-others mode applies.
  ClipDefault = 0,
  /// As startClipWithGroupChoke(): voices of other clips in the clip's routing group fade out.
  RoutingGroup = 1
};

/// Scheduled starts that can be pending in one transport controller at a time.
inline constexpr size_t kMaxScheduledStarts = 32;

/// Longest ramp scheduleTransition() accepts, in seconds at the render sample rate.
inline constexpr int64_t kMaxScheduledTransitionSeconds = 60;

/// A crossfade scheduled by ITransportController::scheduleTransition().
struct ScheduledTransition {
  ClipHandle outgoingHandle = 0; ///< Clip of the voice that fades out
  uint32_t outgoingVoiceId = 0;  ///< That exact voice (onClipStarted() voiceId)
  ClipHandle incomingHandle = 0; ///< Registered clip that starts
  int64_t atTransportSample = 0; ///< TransportPosition::samples where both ramps begin
  int64_t durationSamples = 0;   ///< Ramp length in output frames
  FadeCurve curve = FadeCurve::EqualPower;
};

/// Maximum number of distinct clip handles represented in one active snapshot.
///
/// The transport admits at most 32 simultaneous voices, so the same fixed
/// capacity is sufficient even when every surviving voice has a different
/// ClipHandle.
inline constexpr size_t kActiveVoiceSnapshotCapacity = 32;

/// Cumulative delivery health for the audio-to-control callback ring.
///
/// Every attempted transport event receives the next sequence before the ring
/// capacity check. lastPostedSequence advances only when that event is retained;
/// lastDroppedSequence identifies the most recent rejected attempt. Therefore a
/// host can detect loss by polling even when no later callback is posted.
/// activeVoiceSnapshotSequence is the already-published reconciliation snapshot
/// watermark for this telemetry observation.
///
/// All counters start at zero when a controller is constructed, never reset when
/// processCallbacks() drains the ring, and remain valid until that controller is
/// destroyed. Counters saturate at UINT64_MAX rather than wrapping.
struct TransportCallbackTelemetry {
  uint32_t schemaVersion = kTransportCallbackTelemetrySchemaVersion;
  uint32_t reserved = 0;
  uint64_t lastAttemptedSequence = 0;
  uint64_t lastPostedSequence = 0;
  uint64_t cumulativeDroppedCount = 0;
  uint64_t lastDroppedSequence = 0;
  uint64_t activeVoiceSnapshotSequence = 0;
};

/// Per-ClipHandle aggregate in an ActiveVoiceSnapshot.
///
/// "Newest" is the surviving voice with the greatest transport start sample;
/// when starts share that sample, the later accepted start wins even when its
/// voice ID wrapped. newestVoiceId and newestStartRequestTag always describe
/// that same accepted start. state is Playing when any voice for the handle is
/// neither stopping nor paused, otherwise Paused when any voice that is not
/// stopping is paused, and Stopping only when all of them are stopping.
struct ActiveVoiceSnapshotEntry {
  ClipHandle handle = 0;
  uint32_t activeVoiceCount = 0;
  uint32_t newestVoiceId = 0;
  StartRequestTag newestStartRequestTag = 0;
  PlaybackState state = PlaybackState::Stopped;
  uint8_t newestVoiceStopping = 0;
  uint8_t newestVoiceLoopEnabled = 0;
  std::array<uint8_t, 5> reserved{};
  int64_t newestStartSample = 0;
  int64_t newestTrimInSamples = 0;
  int64_t newestTrimOutSamples = 0;
  TransportPosition newestPosition{};
};

/// Coherent fixed-capacity view of all currently surviving transport voices.
///
/// Entries [0, entryCount) are keyed by distinct ClipHandle values.
/// totalActiveVoiceCount includes playing voices and fading tails. The
/// publication sequence starts at zero and advances once after every completed
/// processAudio() block. A value copy is coherent: it never combines fields from
/// two audio blocks.
struct ActiveVoiceSnapshot {
  uint32_t schemaVersion = kActiveVoiceSnapshotSchemaVersion;
  uint32_t entryCount = 0;
  uint32_t totalActiveVoiceCount = 0;
  uint32_t reserved = 0;
  uint64_t publicationSequence = 0;
  std::array<ActiveVoiceSnapshotEntry, kActiveVoiceSnapshotCapacity> entries{};
};

static_assert(std::is_trivially_copyable_v<StartSettlementRecord>);
static_assert(std::is_standard_layout_v<StartSettlementRecord>);
static_assert(std::is_trivially_copyable_v<StartSettlementSnapshot>);
static_assert(std::is_standard_layout_v<StartSettlementSnapshot>);
static_assert(std::is_trivially_copyable_v<TransportCallbackTelemetry>);
static_assert(std::is_standard_layout_v<TransportCallbackTelemetry>);
static_assert(std::is_trivially_copyable_v<ActiveVoiceSnapshotEntry>);
static_assert(std::is_standard_layout_v<ActiveVoiceSnapshotEntry>);
static_assert(std::is_trivially_copyable_v<ActiveVoiceSnapshot>);
inline constexpr uint32_t kTransportCommandIngressTelemetrySchemaVersion = 1;
inline constexpr uint32_t kTransportCommandIngressCapacity = 255;
inline constexpr uint32_t kTransportCommandIngressMaxConcurrentCalls = UINT32_MAX;

/// Cumulative bounded admission health for control-to-audio commands.
/// Counter observations are independent and need not form a coherent snapshot
/// while producers or the consumer are active.
/// All counters saturate at UINT32_MAX and never reset. After quiescence, before
/// saturation, attemptedCount equals admittedCount + slotUnavailableCount +
/// publicationContentionCount + preparationRejectedCount. Processed accounting
/// may temporarily precede admitted accounting while calls overlap. Queue drops
/// are the saturated sum of slotUnavailableCount and publicationContentionCount;
/// preparation rejection is not a queue drop. Invalid pre-admission arguments
/// are not attempts. Valid use permits up to UINT32_MAX simultaneous command
/// calls per controller, bounding widened counter compensation below overflow.
struct TransportCommandIngressTelemetry {
  uint32_t schemaVersion = kTransportCommandIngressTelemetrySchemaVersion;
  uint8_t supported = 0;
  uint8_t reserved[3]{};
  uint32_t capacity = 0;
  uint32_t maxConcurrentCalls = 0;
  uint32_t attemptedCount = 0;
  uint32_t admittedCount = 0;
  uint32_t slotUnavailableCount = 0;
  uint32_t publicationContentionCount = 0;
  uint32_t preparationRejectedCount = 0;
  uint32_t processedCount = 0;
};

static_assert(std::is_trivially_copyable_v<TransportCommandIngressTelemetry>);
static_assert(std::is_standard_layout_v<TransportCommandIngressTelemetry>);
static_assert(std::is_standard_layout_v<ActiveVoiceSnapshot>);
/// Construction contract for the transport renderer.
///
/// All capacities are validated by createTransportController(). outputChannels is
/// the initial number of writable planar buffers required by processAudio();
/// setOutputChannelCount() changes it. Every other capacity is fixed for the
/// controller lifetime. maxSourceChannels is the largest registered file width
/// accepted by the renderer.
struct TransportConfig {
  uint32_t sampleRate = 48000;
  uint32_t outputChannels = 2;
  uint32_t maxBlockFrames = 2048;
  uint32_t maxActiveVoices = 32;
  uint32_t numGroups = 4;
  uint32_t maxSourceChannels = 8;
  SourceChannelPolicy sourceChannelPolicy = SourceChannelPolicy::Discrete;
  /// Initial state of the master soft limiter (see ITransportController::setClippingProtection()).
  /// true keeps the historical always-on limiter.
  bool masterClippingProtection = true;
  /// Play a mono source on a one-lane group at the centre pan-law level (about -3.01 dB, the
  /// level the same clip has on a group two lanes or wider) instead of unity gain. Applies only
  /// when the source has one channel and is not being panned to stereo. false keeps unity.
  bool monoSingleLaneCentreGain = false;
};

struct OutputBusRoute {
  RoutingOutputIndex outputStart = 0;
  uint16_t channelCount = 2;

  bool operator==(const OutputBusRoute&) const = default;
};

inline constexpr uint32_t kMaxClipPlaybackSegments = 64;
inline constexpr uint32_t kMaxClipSegmentRepeatCount = 9999;

/// One source-range entry in a clip's bounded realtime segment program.
///
/// Segment programs are host-authored control metadata. Stable segment IDs and
/// source-identity reconciliation remain host/session concerns; the transport
/// consumes only validated sample windows and repeat counts.
struct ClipPlaybackSegment {
  int64_t startSample = 0;
  int64_t endSample = 0;
  uint32_t repeatCount = 1;

  bool operator==(const ClipPlaybackSegment&) const = default;
};

/// Clip metadata for batch updates.
///
/// `fadeOut*` defines the envelope at a natural trim-OUT boundary. It lies inside
/// the program: the voice is silent at trim OUT and retires there, so
/// onClipStopped() follows the end of the fade and not one fade length later.
/// Without a fade-out the voice retires after a 10 ms de-click tail. The
/// `stopFadeOut*` fields independently define the envelope for an operator
/// stop: stopClip(), stopAllClips(), stopOtherClips(), or group choke.
struct ClipMetadata {
  int64_t trimInSamples = 0;                  ///< Trim IN point in samples (0 = start of file)
  int64_t trimOutSamples = 0;                 ///< Trim OUT point in samples (0 = use file duration)
  double fadeInSeconds = 0.0;                 ///< Fade-in duration in seconds
  double fadeOutSeconds = 0.0;                ///< Natural-END fade duration in seconds
  FadeCurve fadeInCurve = FadeCurve::Linear;  ///< Fade-in curve type
  FadeCurve fadeOutCurve = FadeCurve::Linear; ///< Natural-END fade curve type
  double stopFadeOutSeconds = 0.01;           ///< Operator-stop fade duration in seconds
  FadeCurve stopFadeOutCurve = FadeCurve::Linear; ///< Operator-stop fade curve type
  bool loopEnabled = false;                       ///< true = loop indefinitely
  bool stopOthersOnPlay = false;                  ///< true = stop other clips on play
  float gainDb = 0.0f;                            ///< Gain in decibels (0 = unity)
  bool muted = false;            ///< Silence the clip while preserving gainDb for later unmute
  float pan = 0.0f;              ///< Normalized mono pan / stereo balance [-1, +1]
  double playbackRate = 1.0;     ///< Forward varispeed multiplier [0.25, 4.0], pitch-coupled
  double playDelaySeconds = 0.0; ///< Trigger-to-audible delay [0, 99.9] seconds
  VoiceMode voiceMode = VoiceMode::Polyphonic;             ///< Voice allocation policy
  RoutingGroupIndex routingGroup = 0;                      ///< Logical bus assignment
  ChannelLayout sourceLayout = ChannelLayout::Unspecified; ///< Explicit source channel meaning
  uint8_t speakerPatchSize = 0; ///< Number of valid entries in speakerPatch
  std::array<Speaker, 8> speakerPatch = {Speaker::None, Speaker::None, Speaker::None,
                                         Speaker::None, Speaker::None, Speaker::None,
                                         Speaker::None, Speaker::None};
  uint32_t segmentCount = 0; ///< Valid entries in segments; zero uses trim IN/OUT
  std::array<ClipPlaybackSegment, kMaxClipPlaybackSegments> segments{};
  ClipDspProgram dsp;
};
/// One off-thread preparation of a clip handle, issued by
/// ITransportController::beginClipPreparation().
struct ClipPreparationTicket {
  ClipHandle handle = 0;
  uint64_t serial = 0; ///< Never zero in an issued ticket
};

/// A file opened, fingerprinted and made ready to play for one ticket. Opaque.
/// Destroying it closes the file and frees the audio; no controller call is needed.
class PreparedClipMedia;

/// Session-level default metadata for new clips.
///
/// These values are copied when registerClipAudio() creates a registry entry;
/// later default changes do not mutate existing clips. The setter normalizes
/// pan, rate, and delay to their ClipMetadata bounds; an operator-stop default
/// longer than a new clip is clamped to that clip's duration.
struct SessionDefaults {
  double fadeInSeconds = 0.0;                     ///< Default fade-in time (0.0 = no fade)
  double fadeOutSeconds = 0.0;                    ///< Default natural-END fade time
  FadeCurve fadeInCurve = FadeCurve::Linear;      ///< Default fade-in curve
  FadeCurve fadeOutCurve = FadeCurve::Linear;     ///< Default natural-END fade curve
  double stopFadeOutSeconds = 0.01;               ///< Default operator-stop fade duration
  FadeCurve stopFadeOutCurve = FadeCurve::Linear; ///< Default operator-stop fade curve
  bool loopEnabled = false;                       ///< Default loop mode
  bool stopOthersOnPlay = false;                  ///< Default "stop others" mode
  float gainDb = 0.0f;                            ///< Default gain in dB (0.0 = unity)
  bool muted = false;                             ///< Default mute state
  float pan = 0.0f;                               ///< Default stereo balance
  double playbackRate = 1.0;                      ///< Default forward varispeed multiplier
  double playDelaySeconds = 0.0;                  ///< Default trigger-to-audible delay

  // Note: Color is not part of SDK metadata; hosts store presentation state
  // (color, labels, etc.) separately.
};

/// Cue point marker within a clip
/// Used for navigation and precise positioning within audio files
struct CuePoint {
  int64_t position; ///< Position in samples (file offset, 0-based)
  std::string name; ///< User label (e.g., "Verse 1", "Chorus")
  uint32_t color;   ///< RGBA color for UI rendering (0xRRGGBBAA format)
};

/// Cause of a transport underrun report.
enum class UnderrunCause : uint8_t {
  /// A streamed clip's render read needed a page that was not resident.
  StreamingPageMiss = 0,
};

/// One underrun, delivered by processCallbacks() immediately after onBufferUnderrun().
struct TransportUnderrun {
  UnderrunCause cause{UnderrunCause::StreamingPageMiss};
  ClipHandle handle{0};
  uint32_t voiceId{0};
  /// First source frame that was not resident.
  int64_t sourceFrame{0};
  /// Output frames of this voice replaced by silence in the block; zero when only an
  /// interpolation frame missed (at a loop boundary or past the block's last output frame).
  uint32_t concealedFrames{0};
  /// Page misses since construction, including this one. A step above one between
  /// consecutive deliveries means callback-ring overflow dropped reports; see
  /// getCallbackDeliveryTelemetry(). RealtimeDiagnosticsSnapshot::underrun_count counts the
  /// same misses.
  uint64_t cumulativeCount{0};
  TransportPosition position{};
  /// True when the missing voice was already in a stop fade, an operator stop or a natural-end
  /// fade, when the miss was detected. Hosts may weigh such a miss differently from one on a
  /// voice that is still playing.
  bool voiceStopping{false};
};

/// Callback interface for transport events
/// Callbacks run on the non-audio thread that calls processCallbacks().
class ITransportCallback {
public:
  virtual ~ITransportCallback() = default;

  /// Called when a clip starts playing
  /// @param handle The clip that started
  /// @param requestTag Host request identity, zero for an untagged start
  /// @param voiceId Nonzero SDK voice instance identity
  /// @param position Current transport position
  virtual void onClipStarted(ClipHandle handle, StartRequestTag requestTag, uint32_t voiceId,
                             TransportPosition position) = 0;

  /// Called when a clip stops playing
  /// @param handle The clip that stopped
  /// @param requestTag Identity copied from the exact retiring voice
  /// @param voiceId SDK identity of the retired voice
  /// @param position Current transport position
  virtual void onClipStopped(ClipHandle handle, StartRequestTag requestTag, uint32_t voiceId,
                             TransportPosition position) = 0;

  /// Called when a clip loops back to start
  /// @param handle The clip that looped
  /// @param requestTag Identity copied from the exact looping voice
  /// @param voiceId SDK identity of the looping voice
  /// @param position Current transport position
  virtual void onClipLooped(ClipHandle handle, StartRequestTag requestTag, uint32_t voiceId,
                            TransportPosition position) = 0;

  /// Called when a clip restarts playback from its IN point
  /// @param handle The clip that restarted
  /// @param position New position after restart (trim IN point)
  ///
  /// @note This fires when restartClip() is called, not on natural loop restart
  /// @see onClipLooped() for loop-triggered restarts
  virtual void onClipRestarted(ClipHandle /*handle*/, TransportPosition /*position*/) {}

  /// Called when a clip position is seeked to arbitrary position
  /// @param handle The clip that was seeked
  /// @param position New position after seek (samples)
  ///
  /// @note This fires when seekClip() is called
  /// @see onClipRestarted() for restart to IN point
  virtual void onClipSeeked(ClipHandle /*handle*/, TransportPosition /*position*/) {}

  /// Called once per voice read that missed a streamed page.
  ///
  /// The transport does not observe device overload; driver discontinuities reach
  /// RealtimeClockTelemetry::discontinuity_count. A miss never stops the voice. Resident frames
  /// render and fade out over 64 frames, the missing remainder is silent, the voice keeps its
  /// schedule, and it fades back in over 64 frames when data returns. A miss at a block's first
  /// frame cannot fade out. Every miss is reported here, through onClassifiedUnderrun(), and in
  /// RealtimeDiagnosticsSnapshot::underrun_count.
  /// @param position Position where the underrun occurred
  virtual void onBufferUnderrun(TransportPosition position) = 0;

  /// Called when the fixed global active-voice pool refuses a start.
  /// @param requestTag Identity of the refused start
  virtual void onActiveClipLimitReached(ClipHandle /*handle*/, StartRequestTag /*requestTag*/,
                                        TransportPosition /*position*/) {}

  /// Called immediately after onBufferUnderrun() for the same miss, with its cause, clip, voice
  /// and extent. Appended to the interface: rebuild consumers and subclasses with these headers.
  virtual void onClassifiedUnderrun(const TransportUnderrun& /*underrun*/) {}

  /// Called when a voice paused by ITransportController::pauseClip() reaches silence.
  ///
  /// Not posted when the pause is reversed by resumeClip() before silence, nor when a stop ends
  /// the voice during the ramp. onClipPaused() and onClipResumed() strictly alternate per voice.
  /// Appended to the interface: rebuild consumers and subclasses with these headers.
  /// @param requestTag Identity copied from the paused voice
  /// @param voiceId SDK identity of the paused voice
  /// @param position Current transport position
  /// @param clipPositionSamples Held source frame: the first frame resumeClip() plays
  virtual void onClipPaused(ClipHandle /*handle*/, StartRequestTag /*requestTag*/,
                            uint32_t /*voiceId*/, TransportPosition /*position*/,
                            int64_t /*clipPositionSamples*/) {}

  /// Called when the audio thread resumes a paused voice that had reached silence.
  ///
  /// Not posted for a reversal before silence, nor when the voice is held at or past the end of
  /// a program that does not loop: that resume ends the voice through onClipStopped().
  /// Appended to the interface: rebuild consumers and subclasses with these headers.
  /// @param clipPositionSamples Source frame the voice resumes from
  virtual void onClipResumed(ClipHandle /*handle*/, StartRequestTag /*requestTag*/,
                             uint32_t /*voiceId*/, TransportPosition /*position*/,
                             int64_t /*clipPositionSamples*/) {}

  /// Called when a scheduled start settles without starting (ScheduleMissed or
  /// ScheduleCancelled). The same outcome is retained in getStartSettlementSnapshot().
  /// Appended to the interface: rebuild consumers and subclasses with these headers.
  /// @param handle Clip the schedule would have started
  /// @param requestTag Identity of the scheduled start
  /// @param outcome ScheduleMissed or ScheduleCancelled
  /// @param position Transport position when the audio thread settled it
  virtual void onScheduledStartDropped(ClipHandle /*handle*/, StartRequestTag /*requestTag*/,
                                       StartSettlementOutcome /*outcome*/,
                                       TransportPosition /*position*/) {}
};

/// Backend clock reference for one transport render block.
///
/// Fields carry the AudioProcessBlock values of the same callback unchanged:
/// device_sample_position is the first frame of the block on the backend
/// device timeline, host_time_nanoseconds is the monotonic host-clock stamp of
/// that frame, and zero in either field means the backend cannot provide it.
/// The two clocks are independent domains: hosts must not derive one from the
/// other or treat a missing value as zero time. discontinuity marks a device
/// reset, gap, or non-contiguous stream position before this block; positions
/// and timestamps on either side of it are not comparable. The transport
/// position is a separate timeline that advances by every rendered block.
/// A backend whose first block is at device sample position zero reports the
/// device sample position unavailable for that one block, and that same block
/// carries discontinuity=true. Host time availability is independent.
/// A value-initialized reference reports every field unavailable.
struct TransportTimeReference {
  uint64_t device_sample_position{0};
  uint64_t host_time_nanoseconds{0};
  bool discontinuity{false};
};

static_assert(std::is_trivially_copyable_v<TransportTimeReference>);

/// Transport controller interface for sample-accurate clip playback
///
/// This interface provides real-time control over clip playback with
/// sample-accurate timing and thread-safe operation.
///
/// Threading contract:
///
/// - **Concurrent control producers need no external dispatcher or mutex.**
///   startClip(), startClipWithGroupChoke(), stopClip(), stopAllClips(), panic(),
///   stopOtherClips(), updateClipTrimPoints(), updateClipFades(), updateClipGain(),
///   setClipLoopMode(), updateClipMetadata(), restartClip(), seekClip(), pauseClip(),
///   resumeClip(), and the indirect seekToCuePoint() path use bounded MPSC admission.
/// - **Whole control calls are not realtime-safe.** Preparation can allocate,
///   lock, or perform file I/O. Each registered clip has its own lock, held
///   for the whole control call on that clip, file work included, so a call on
///   one clip never waits for file work on another. The registry lock is held
///   only to look a clip up or to publish one. Reclaiming a reused command
///   payload is also control-side work. Only ownership acquisition/publication
///   and audio consumption are bounded nonblocking primitives; this is not a
///   wall-clock wait-free guarantee.
/// - **255 usable nodes; at most 32 publication CAS attempts.** Admission order
///   is successful publication order, preserving each producer's ordered calls,
///   not a scheduler-independent total order for overlapping calls. Refusal
///   returns NotReady without persistent metadata changes, peer choke, or tagged
///   settlement. Preparation errors retain their separate error categories.
/// - **Exactly one nonreentrant audio consumer and one callback/message pump.**
///   processCallbacks() delivers host callbacks off the audio thread. setCallback()
///   and destruction must be externally serialized against their relevant calls.
/// - Snapshot queries are lock-free non-realtime readers; registry/metadata
///   queries may acquire a mutex. Other setters retain their individual
///   contracts. This does not extend SessionGraph, routing, or callback threading.
///
/// Audio Thread Guarantees:
/// - No allocations in audio callback
/// - Lock-free command processing
/// - POD event queue for audio→UI notifications (no std::function on the
///   audio thread)
/// - Sample-accurate timing (±1 sample tolerance)
class ITransportController {
public:
  virtual ~ITransportController() = default;

  /// Start playback of a specific clip.
  ///
  /// The calling control thread resolves registered-source preparation
  /// synchronously before publishing the next-render-boundary command. This
  /// can require work even after an earlier prepareClipAudio() call. A
  /// registered streaming source whose trim-IN page cannot be prepared returns
  /// that error; it never falls back to the source-less historical default.
  /// The audio thread consumes only prepared PCM and remains allocation-, lock-,
  /// and I/O-free.
  ///
  /// @param handle The clip to start (must be a valid handle from SessionGraph)
  /// @param requestTag Host identity retained through settlement and lifecycle
  /// @return SessionGraphError::OK on success, or preparation/queue error
  ///
  /// @note If the clip is already playing, this function follows its configured
  ///       VoiceMode. Playback honors trim points and fade-in settings.
  virtual SessionGraphError startClip(ClipHandle handle, StartRequestTag requestTag = 0) = 0;

  /// Stop playback of a specific clip
  ///
  /// This function is thread-safe and can be called from the UI thread.
  /// The clip will fade out over 10ms (default) before stopping.
  ///
  /// @param handle The clip to stop
  /// @return SessionGraphError::OK on success, or error code on failure
  ///
  /// @note If the clip is not playing, this function has no effect
  /// @note Fade-out duration is configurable via clip metadata
  /// @note A looping clip keeps looping through its stop fade: a fade that reaches trim-out
  ///       continues from trim-in, so it never plays audio past trim-out. The same holds for
  ///       stopAllClips(), stopOtherClips() and the group choke of startClipWithGroupChoke().
  ///       A natural-end fade never wraps.
  /// @note A voice that scheduleTransition() is fading out is taken over: it fades from the gain
  ///       the ramp has reached, over the clip's stop fade or what is left of the ramp, whichever
  ///       is shorter, and onClipStopped() reports it with its own request tag and voice id. The
  ///       incoming clip's ramp stops rising when that clip is stopped. A second stop does not
  ///       restart the fade. stopAllClips() does the same; stopOtherClips() and chokes leave an
  ///       outgoing ramp as it is.
  virtual SessionGraphError stopClip(ClipHandle handle) = 0;

  /// Stop all currently playing clips
  ///
  /// Every voice that is not already in an operator stop fade starts its stop fade (10ms by
  /// default). A voice already in one, from stopClip(), a choke or an earlier stopAllClips(),
  /// keeps the fade it is on: stopAllClips() never restarts it, so the level never steps back up.
  /// A voice in its natural-end tail is taken over by the stop fade.
  ///
  /// @return SessionGraphError::OK on success, or error code on failure
  virtual SessionGraphError stopAllClips() = 0;

  /// Immediately silence all playback — hard cut, no fade.
  ///
  /// Unlike stopAllClips(), which applies each voice's configured fade-out
  /// envelope, panic() drops every active voice at once and zeroes output on the
  /// next audio block. Intended for emergency "immediate mute" controls
  /// (feedback loop, wrong clip on air) where a fade tail — potentially seconds
  /// long — is unacceptable and the operator expects instant silence.
  ///
  /// @return SessionGraphError::OK on success, or error code on failure
  ///
  /// Thread-safe: callable from concurrent control producers through the bounded
  /// MPSC queue. RT-safe on the audio side: no
  /// allocations, no blocking — voices are evicted in place.
  virtual SessionGraphError panic() = 0;

  /// Stop all clips in a specific routing group
  ///
  /// @deprecated NOT SUPPORTED — always returns
  /// SessionGraphError::NotSupported. This legacy method was a silent no-op in
  /// earlier releases and remains unavailable for arbitrary group-only stops.
  /// Registered ClipMetadata::routingGroup is now consumed only by the atomic
  /// startClipWithGroupChoke() contract below. Hosts needing a standalone
  /// group stop must enqueue explicit stopClip() operations under their own
  /// policy. The method remains only for source compatibility.
  ///
  /// @param groupIndex Ignored
  /// @return SessionGraphError::NotSupported, always
  virtual SessionGraphError stopAllInGroup(uint8_t groupIndex) = 0;

  /// Stop every playing clip EXCEPT the given one (choke primitive)
  ///
  /// Host-neutral choke: fades out all voices whose handle differs from
  /// exceptHandle, leaving the exempt clip untouched. Hosts implement scoped
  /// choke (e.g. host-defined exclusive groupings, "stop others on play") by
  /// calling this with the firing clip's handle — the SDK has no notion of any
  /// host-side grouping.
  ///
  /// @param exceptHandle The clip whose voices are spared (0 = stop all)
  /// @return SessionGraphError::OK on success, or error code on failure
  ///
  /// Thread-safe: Can be called from the UI thread.
  virtual SessionGraphError stopOtherClips(ClipHandle exceptHandle) = 0;

  /// Set the maximum simultaneous voices per clip (resource cap)
  ///
  /// Bounds how many voices a single clip may layer in Polyphonic mode (and the
  /// fade-overlap headroom in the mono modes). A resource-protection guard so a
  /// runaway re-fire cannot exhaust the voice pool.
  ///
  /// @param maxVoices Desired cap. Clamped to [1, min(config.maxActiveVoices, 32)].
  ///        Typical host values: 2 / 4 / 8 / 16. A cap of 2 is effectively
  ///        "stop-all-on-play" (one primary + at most one fade-overlap tail). SDK
  ///        default is 8.
  /// @return SessionGraphError::OK (always succeeds after clamping)
  ///
  /// Thread-safe: Can be called from the UI thread. Takes effect on the next
  /// fire; voices already playing are unaffected.
  virtual SessionGraphError setMaxVoicesPerClip(uint32_t maxVoices) = 0;

  /// Query the current maximum voices per clip
  /// @return The active per-clip voice cap.
  virtual uint32_t getMaxVoicesPerClip() const = 0;

  /// Query the playback state of a specific clip
  ///
  /// This function is thread-safe and can be called from any thread.
  ///
  /// @param handle The clip to query
  /// @return Current playback state
  virtual PlaybackState getClipState(ClipHandle handle) const = 0;

  /// Check if a clip is currently playing or fading out
  ///
  /// Equivalent to `getClipState(handle) == PlaybackState::Playing ||
  /// getClipState(handle) == PlaybackState::Stopping`: false while Paused or Stopped.
  ///
  /// @param handle The clip to query
  /// @return true if playing or stopping, false otherwise
  virtual bool isClipPlaying(ClipHandle handle) const = 0;

  /// Get the current transport position
  ///
  /// This function is thread-safe and can be called from any thread.
  /// Position is sample-accurate (±1 sample tolerance).
  ///
  /// Beats are derived from the session tempo (SessionGraph::tempo). The
  /// tempo is sampled at construction and republished on each
  /// processCallbacks() pump, so a set_tempo() change is reflected in beats
  /// after the next pump.
  ///
  /// @return Current transport position (samples, seconds, beats)
  virtual TransportPosition getCurrentPosition() const = 0;

  /// Access the session's routing matrix (group gains/mutes/solos/meters).
  ///
  /// The transport owns an IRoutingMatrix that mixes active clip voices into
  /// output groups. Hosts that expose group faders/meters (e.g. per-playgroup
  /// level UI) reach the matrix through this accessor rather than reimplementing
  /// grouping. The returned pointer is owned by the transport and stays valid
  /// for the controller's lifetime; do not delete it.
  ///
  /// @return The routing matrix, or nullptr if none is configured.
  ///
  /// Thread-safety: the pointer itself is stable; IRoutingMatrix defines its own
  /// per-method threading contract (UI-thread config, any-thread lock-free
  /// reads). See routing_matrix.h.
  ///
  /// Ownership: the transport assigns every voice lane's channel route from its
  /// audio thread and is their only writer, so its render path never waits on
  /// a host edit; it also owns each lane's pan. On this matrix setChannelRoute(),
  /// setChannelGroup(), setChannelPan(), configureChannel() and initialize()
  /// return SessionGraphError::NotSupported, and loadSnapshot()/reset() leave
  /// channel routes and pans untouched. Route transport audio with the
  /// group-level calls (group gain/mute/solo, configureGroup(),
  /// setGroupOutputRoute(), applyGroupControlSnapshot()).
  virtual IRoutingMatrix* getRoutingMatrix() const = 0;

  /// Register a callback for transport events
  ///
  /// Only one callback can be registered at a time. Calling this function
  /// replaces any previously registered callback.
  ///
  /// @param callback Callback interface (pass nullptr to unregister)
  ///
  /// @note This function must be called from the UI thread only
  /// @note The host must pump processCallbacks() on its UI thread if its callback
  ///       implementation requires that thread. The SDK does not dispatch there.
  virtual void setCallback(ITransportCallback* callback) = 0;

  /// Register an audio file for a clip handle.
  ///
  /// Opens the file, reads metadata, applies session defaults, and stores the
  /// reader for future playback. This is a non-realtime preparation call and
  /// must not be invoked from the audio callback. An existing registration is
  /// never replaced in place: it returns SessionGraphError::NotReady until the
  /// caller stops/drains, unregisters, and performs a clean re-registration.
  ///
  /// Source width must satisfy TransportConfig::maxSourceChannels and, for
  /// SourceChannelPolicy::Discrete, the current getRenderConfig().outputChannels. This
  /// defaults-only registration does not check the group's admission width;
  /// registerClipAudioWithMetadata() and updateClipMetadata() check it when
  /// applying explicit routing-group metadata. Matrix geometry and routing
  /// snapshot recalls do not change that admission width (see setGroupOutputBus()).
  ///
  /// @param handle Clip handle
  /// @param file_path Path to an audio file
  /// @return SessionGraphError::OK on success, or error code on failure
  virtual SessionGraphError registerClipAudio(ClipHandle handle, const std::string& file_path) = 0;

  /// Prepare a registered clip's realtime source outside the audio callback.
  ///
  /// An idle clip builds its realtime source and fills the steady window from the program start.
  /// A playing or fading streamed clip pins the first render window at the program start until the
  /// next start or restart, a trim, loop or metadata update, or unregistration, so a restart or
  /// loop wrap never waits for the stream worker. Hosts should call this after
  /// registration/metadata changes and before latency-critical playback.
  ///
  /// @param handle Clip handle registered via registerClipAudio()
  /// @return SessionGraphError::OK on success; NotReady when even one page cannot be pinned;
  ///         ClipNotRegistered and InvalidHandle as before
  virtual SessionGraphError prepareClipAudio(ClipHandle handle) = 0;

  /// Release a clip previously registered via registerClipAudio().
  ///
  /// The inverse of registerClipAudio(): drops the reader and prepared/streaming
  /// source held for the handle. Active voices, unread registered-source Start
  /// or Seek commands, and pending streaming command-page primes return
  /// SessionGraphError::NotReady. The registry entry remains intact until those
  /// lifetimes have drained, so replacement registration cannot race a raw
  /// command source pointer. Calling on an unregistered handle is an idempotent
  /// SessionGraphError::OK. The call waits for a control call in progress on the
  /// same clip, never for one on another clip.
  ///
  /// This is a non-realtime call and must not be invoked from the audio callback.
  ///
  /// @param handle Clip handle to release
  /// @return SessionGraphError::OK on success (or unregistered handle),
  ///         InvalidHandle if handle == 0, NotReady while ownership remains
  virtual SessionGraphError unregisterClipAudio(ClipHandle handle) = 0;

  /// Update trim points for a registered clip
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param trimInSamples Trim IN point in samples (0 = start of file)
  /// @param trimOutSamples Trim OUT point in samples (file duration = end of file)
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from UI thread
  /// Takes effect: on command consumption for active clips (positions are clamped to the
  /// new range), and at the next start for stopped clips.
  ///
  /// Validation:
  /// - trimInSamples must be >= 0 and < file duration
  /// - trimOutSamples must be > trimInSamples and <= file duration
  /// - If invalid, returns SessionGraphError::InvalidClipTrimPoints
  virtual SessionGraphError updateClipTrimPoints(ClipHandle handle, int64_t trimInSamples,
                                                 int64_t trimOutSamples) = 0;

  /// Update fade settings for a registered clip
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param fadeInSeconds Fade-in duration in seconds (0.0 = no fade)
  /// @param fadeOutSeconds Fade-out duration in seconds (0.0 = no fade)
  /// @param fadeInCurve Fade-in curve type (Linear, EqualPower, Exponential)
  /// @param fadeOutCurve Fade-out curve type (Linear, EqualPower, Exponential)
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from UI thread.
  /// Takes effect: on command consumption for active clips and at the next
  /// start for stopped clips.
  ///
  /// Compatibility: this legacy convenience method sets both the natural-END
  /// fade-out and the operator-stop fade-out to its `fadeOut*` arguments. Use
  /// updateClipMetadata() when those envelopes must differ.
  /// Fade curve shape:
  ///   - Linear: y = x
  ///   - EqualPower: y = sin(x * π/2)  [smooth crossfades]
  ///   - Exponential: y = x²  [dramatic effect]
  ///
  /// Validation:
  /// - fadeInSeconds must be >= 0.0 and <= (trimOutSamples - trimInSamples) / sampleRate
  /// - fadeOutSeconds must be >= 0.0 and <= (trimOutSamples - trimInSamples) / sampleRate
  /// - If fades overlap, fade-out takes precedence
  virtual SessionGraphError updateClipFades(ClipHandle handle, double fadeInSeconds,
                                            double fadeOutSeconds, FadeCurve fadeInCurve,
                                            FadeCurve fadeOutCurve) = 0;

  /// Get current trim points for a clip (query only)
  ///
  /// @param handle Clip handle
  /// @param[out] trimInSamples Current trim IN point
  /// @param[out] trimOutSamples Current trim OUT point
  /// @return SessionGraphError::OK on success, error code if clip not found
  ///
  /// Thread-safe: Can be called from any thread
  virtual SessionGraphError getClipTrimPoints(ClipHandle handle, int64_t& trimInSamples,
                                              int64_t& trimOutSamples) const = 0;

  /// Update gain for a registered clip
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param gainDb Gain in decibels (-∞ to +12 dB typical, 0 dB = unity gain)
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from UI thread
  /// Takes effect: Immediately for active clips, on next start for stopped clips
  ///
  /// Gain conversion:
  /// - Linear gain = 10^(gainDb / 20)
  /// - Examples: -6 dB = 0.5, 0 dB = 1.0, +6 dB = 2.0
  ///
  /// Validation:
  /// - gainDb must be finite (not NaN or Inf)
  /// - Typical range: -60 dB to +12 dB
  virtual SessionGraphError updateClipGain(ClipHandle handle, float gainDb) = 0;

  /// Set loop mode for a registered clip
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param shouldLoop true = loop indefinitely, false = play once
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from UI thread
  /// Takes effect: on command consumption for active clips (the next audio block), and at
  /// the next start for stopped clips.
  ///
  /// Loop behavior:
  /// - When clip reaches trim OUT point, it seeks back to trim IN point
  /// - Fade-out is NOT applied on loop (fades only apply at manual stop)
  /// - Useful for music beds, ambience, and looping effects
  virtual SessionGraphError setClipLoopMode(ClipHandle handle, bool shouldLoop) = 0;

  /// Get current playback position of a clip
  ///
  /// @param handle Clip handle
  /// @return Current position in samples (relative to file start), or -1 if clip not playing.
  ///         A paused clip returns its held position; a position held at or past trim OUT
  ///         reports OUT - 1.
  ///
  /// Thread-safe: Can be called from any thread.
  /// Performance: <100 CPU cycles (atomic read).
  ///
  /// Resolution: 75 fps "ticks" for broadcast workflows (1/75 second = ~13.33ms @ 48kHz = 640
  /// samples)
  ///
  /// @code
  /// int64_t position = transport->getClipPosition(handle);
  /// if (position >= 0) {
  ///   // Clip is playing, update UI playhead
  ///   int64_t totalFrames = (position * 75) / 48000;
  ///   int frames = totalFrames % 75;
  ///   std::cout << "Position: " << frames << " frames" << std::endl;
  /// }
  /// @endcode
  virtual int64_t getClipPosition(ClipHandle handle) const = 0;

  /// Set "Stop Others On Play" mode for a clip
  ///
  /// When enabled, starting this clip will trigger fade-out of all other playing clips.
  /// This is useful for "exclusive" clips that should play alone (e.g., voiceovers, alarms).
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param enabled true = stop others when this plays, false = normal behavior
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from UI thread
  /// Takes effect: On next clip start
  ///
  /// Crossfade behavior:
  /// - Other clips fade out using their configured fade-out settings
  /// - This clip fades in using its configured fade-in settings
  /// - Creates smooth transitions for exclusive playback scenarios
  virtual SessionGraphError setClipStopOthersMode(ClipHandle handle, bool enabled) = 0;

  /// Query "Stop Others On Play" mode for a clip
  ///
  /// @param handle Clip handle
  /// @return true if enabled, false if disabled or clip not found
  ///
  /// Thread-safe: Can be called from any thread
  virtual bool getClipStopOthersMode(ClipHandle handle) const = 0;

  /// Update all clip metadata in a single operation
  ///
  /// This is more efficient than calling individual update methods when changing
  /// multiple parameters at once.
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param metadata Clip metadata to apply
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from UI thread
  /// Takes effect: Immediately for active clips (where applicable), on next start for stopped clips
  ///
  /// Validation:
  /// - All validation rules from individual update methods apply.
  /// - stopFadeOutSeconds is finite, non-negative, and no longer than the
  ///   trimmed clip duration.
  /// - pan is finite and in [-1, +1]; playbackRate is finite and in
  ///   [0.25, 4.0]; playDelaySeconds is finite and in [0, 99.9].
  /// - The file's channel count must not exceed the target group's admission
  ///   width: the width last accepted by setGroupOutputBus(), initially
  ///   TransportConfig::outputChannels. Direct matrix edits and routing snapshot
  ///   recalls do not change this limit. A clip wider than the current matrix
  ///   geometry is intentionally allowed if it satisfies this admission limit.
  /// - If any validation fails, NO changes are applied (atomic operation).
  virtual SessionGraphError updateClipMetadata(ClipHandle handle, const ClipMetadata& metadata) = 0;

  /// Get all clip metadata in a single query
  ///
  /// @param handle Clip handle
  /// @return Clip metadata if found, std::nullopt if clip not registered
  ///
  /// Thread-safe: Can be called from any thread
  virtual std::optional<ClipMetadata> getClipMetadata(ClipHandle handle) const = 0;

  /// Route one logical clip group to a contiguous physical output bus.
  ///
  /// On success, updates both the routing matrix's group geometry and the
  /// group's clip-admission width. The latter is initially
  /// TransportConfig::outputChannels and retains the width last accepted here,
  /// clamped to the output count by setOutputChannelCount(); direct matrix edits
  /// and routing snapshot recalls never change it. The route must fit the current
  /// getRenderConfig().outputChannels.
  /// Returns InvalidParameter if the group or output range is invalid, the
  /// width is zero, or any registered clip assigned to the group has more
  /// source channels than the requested width. Rejection changes neither
  /// geometry nor admission width.
  virtual SessionGraphError setGroupOutputBus(RoutingGroupIndex group,
                                              const OutputBusRoute& route) = 0;

  /// Query the current physical destination of a logical clip group.
  ///
  /// Reports the routing matrix's committed group geometry, so a route set
  /// through getRoutingMatrix() (setGroupOutputRoute(), configureGroup(),
  /// applyGroupControlSnapshot()) reads back like one set by setGroupOutputBus().
  /// Rendering follows the same geometry: a mono voice pans into two lanes only
  /// when its group is at least two lanes wide.
  /// This is not the clip-admission width: that remains the width last accepted
  /// by setGroupOutputBus(), initially TransportConfig::outputChannels. Direct
  /// matrix narrowing may therefore intentionally leave or admit clips wider
  /// than the rendered group geometry; it does not revalidate their metadata.
  virtual std::optional<OutputBusRoute> getGroupOutputBus(RoutingGroupIndex group) const = 0;

  /// Set session-level default metadata for new clips
  ///
  /// @param defaults Default metadata structure
  ///
  /// Thread-safe: Can be called from UI thread
  ///
  /// Effect: All future registerClipAudio() calls will use these defaults
  /// unless overridden by updateClipMetadata()
  virtual void setSessionDefaults(const SessionDefaults& defaults) = 0;

  /// Get current session-level default metadata
  ///
  /// @return Current defaults structure
  ///
  /// Thread-safe: Can be called from any thread
  virtual SessionDefaults getSessionDefaults() const = 0;

  /// Query if a clip is currently in loop mode and playing
  ///
  /// @param handle Clip handle
  /// @return true if clip is playing AND loop enabled, false otherwise
  ///
  /// Thread-safe: Can be called from any thread
  ///
  /// Use case: UI can query this to show loop indicator icon on clip buttons
  virtual bool isClipLooping(ClipHandle handle) const = 0;

  /// Set the voice allocation policy for a clip
  ///
  /// Governs what happens when the clip is fired while one or more of its
  /// voices are already active. See VoiceMode for the three policies.
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param mode Voice policy (MonoWithFadeOverlap, Polyphonic, MonoStrict)
  /// @return SessionGraphError::OK on success, error code on failure
  ///
  /// Thread-safe: Can be called from the UI thread.
  /// Takes effect: on the next fire (startClip) for this clip. Any voices
  /// already playing keep the policy they were started under.
  ///
  /// Host-neutral: broadcast/soundboard hosts typically select
  /// MonoWithFadeOverlap; per-track multitrack hosts typically use MonoStrict.
  /// The SDK default is Polyphonic for backward compatibility.
  virtual SessionGraphError setClipVoiceMode(ClipHandle handle, VoiceMode mode) = 0;

  /// Query the voice allocation policy for a clip
  ///
  /// @param handle Clip handle
  /// @return The clip's VoiceMode, or VoiceMode::Polyphonic if not registered
  ///
  /// Thread-safe: Can be called from any thread.
  virtual VoiceMode getClipVoiceMode(ClipHandle handle) const = 0;

  /// Count the currently active voices for a clip
  ///
  /// Includes voices that are still fading out. Useful for UI voice-count
  /// indicators and for hosts implementing their own voice policies.
  ///
  /// @param handle Clip handle
  /// @return Number of active voice instances (0 if none)
  ///
  /// Thread-safe: Can be called from any thread (reads a published snapshot).
  virtual size_t getActiveVoiceCount(ClipHandle handle) const = 0;

  /// Total active voices, including fading tails, from the published snapshot.
  virtual size_t getTotalActiveVoiceCount() const = 0;

  /// Restart clip playback from current IN point (seamless, no gap)
  ///
  /// Unlike startClip(), this method ALWAYS restarts playback even if already playing.
  /// The restart is sample-accurate and gap-free, using audio thread-level position reset.
  ///
  /// @param handle Clip handle
  /// @return SessionGraphError::OK if restart succeeded, error code otherwise
  ///
  /// @note Thread-safe: Can be called from UI thread
  /// @note Real-time safe: Restart happens in audio thread (no allocations, no blocking)
  /// @note Sample accuracy: Position reset is sample-accurate (±0 samples)
  /// @note Fade-in: Applies fade-in from clip metadata (if configured)
  ///
  /// @code
  /// // Example: a trim-IN nudge control in a clip editor.
  /// void onTrimInNudge() {
  ///   // Update trim IN point
  ///   transport->updateClipTrimPoints(handle, newTrimIn, trimOut);
  ///
  ///   // Restart preview from new IN point (seamless, no gap)
  ///   auto result = transport->restartClip(handle);
  ///   if (result != SessionGraphError::OK) {
  ///     showError("Failed to restart playback");
  ///   }
  /// }
  /// @endcode
  ///
  /// @see startClip(), stopClip(), getClipPosition()
  virtual SessionGraphError restartClip(ClipHandle handle) = 0;

  /// Seek every active voice for a clip to an arbitrary file position.
  ///
  /// This is a one-control-thread operation. The position is clamped to
  /// [0, fileLength], and one FIFO command applies it to every active voice at
  /// the next valid render boundary. For a registered streaming source the
  /// control thread synchronously validates and pins the complete first-render
  /// working set before publishing that command; page copies, command
  /// application, callbacks, and genuine unexpected-miss underrun reporting
  /// remain bounded and real-time safe on the render thread.
  ///
  /// Failure is atomic: NotReady can mean no active voice, unavailable
  /// command-prime capacity, or queue capacity/publication-contention refusal.
  /// Ingress telemetry distinguishes queue refusal from preparation rejection.
  /// Reader/cache errors propagate. In every failure case no command, cursor
  /// change, ClipSeeked callback, or synthetic BufferUnderrun is produced.
  ///
  /// @param handle Clip handle
  /// @param position Target position in samples (0-based file offset)
  /// @return SessionGraphError::OK on acceptance, error code otherwise
  ///
  /// @see restartClip(), startClip(), getClipPosition()
  virtual SessionGraphError seekClip(ClipHandle handle, int64_t position) = 0;

  /// Add cue point to clip
  ///
  /// Cue points are markers within a clip for precise navigation (e.g., "Verse 1", "Chorus").
  /// Cue points are stored sorted by position for efficient seeking.
  ///
  /// @param handle Clip handle (must be registered via registerClipAudio)
  /// @param position Position in samples (0-based file offset)
  /// @param name User label (e.g., "Verse 1", "Intro", "Vocal Entry")
  /// @param color RGBA color for UI rendering (0xRRGGBBAA format)
  /// @return Index of added cue point (0-based), or -1 on error
  ///
  /// @note Thread-safe: Can be called from UI thread
  /// @note Cue points persist across stop/start cycles
  /// @note Position is validated against file duration (clamped to [0, fileDuration])
  /// @note Duplicate positions are allowed (multiple markers at same position)
  ///
  /// @code
  /// // Add cue point at 5 seconds with blue color
  /// int64_t position = 5 * sampleRate;
  /// int cueIndex = transport->addCuePoint(handle, position, "Verse 1", 0x0000FFFF);
  /// @endcode
  ///
  /// @see getCuePoints(), seekToCuePoint(), removeCuePoint()
  virtual int addCuePoint(ClipHandle handle, int64_t position, const std::string& name,
                          uint32_t color) = 0;

  /// Get all cue points for clip
  ///
  /// Returns cue points sorted by position (ascending order).
  ///
  /// @param handle Clip handle
  /// @return Vector of cue points (ordered by position), or empty vector if clip not found
  ///
  /// @note Thread-safe: Can be called from any thread
  /// @note Returns copy of cue points (not references)
  ///
  /// @code
  /// auto cuePoints = transport->getCuePoints(handle);
  /// for (const auto& cue : cuePoints) {
  ///   std::cout << cue.name << " at " << cue.position << " samples" << std::endl;
  /// }
  /// @endcode
  ///
  /// @see addCuePoint(), seekToCuePoint()
  virtual std::vector<CuePoint> getCuePoints(ClipHandle handle) const = 0;

  /// Seek to specific cue point
  ///
  /// Seeks clip to the position of the specified cue point (by index).
  /// Uses seekClip() internally for sample-accurate seeking.
  ///
  /// @param handle Clip handle
  /// @param cueIndex Index in cue points array (0-based)
  /// @return SessionGraphError::OK on success, error code otherwise
  ///
  /// @note Thread-safe: Can be called from UI thread
  /// @note Clip must be playing to seek (returns NotReady if stopped)
  /// @note Returns InvalidParameter if cueIndex is out of range
  ///
  /// @code
  /// // Seek to first cue point (e.g., keyboard shortcut Cmd+1)
  /// auto result = transport->seekToCuePoint(handle, 0);
  /// if (result != SessionGraphError::OK) {
  ///   showError("Cue point not found");
  /// }
  /// @endcode
  ///
  /// @see seekClip(), getCuePoints(), addCuePoint()
  virtual SessionGraphError seekToCuePoint(ClipHandle handle, uint32_t cueIndex) = 0;

  /// Remove cue point
  ///
  /// Removes cue point at specified index. Subsequent indices are shifted down.
  ///
  /// @param handle Clip handle
  /// @param cueIndex Index to remove (0-based)
  /// @return SessionGraphError::OK on success, error code otherwise
  ///
  /// @note Thread-safe: Can be called from UI thread
  /// @note Returns InvalidParameter if cueIndex is out of range
  /// @note Indices shift: removing cue 1 makes cue 2 become cue 1
  ///
  /// @code
  /// // Remove second cue point (index 1)
  /// auto result = transport->removeCuePoint(handle, 1);
  /// @endcode
  ///
  /// @see addCuePoint(), getCuePoints()
  virtual SessionGraphError removeCuePoint(ClipHandle handle, uint32_t cueIndex) = 0;

  /// Access the fixed-capacity realtime telemetry bridge.
  ///
  /// The transport owns the returned object for its lifetime. Exactly one
  /// message-thread consumer may configure its decimation and drain snapshots
  /// with RealtimeTelemetry::tryRead(). The audio callback is the sole producer.
  /// Hosts must not retain the pointer after destroying the controller.
  virtual RealtimeTelemetry* getRealtimeTelemetry() noexcept = 0;

  /// Query the audio-render contract.
  ///
  /// Control-thread query. The returned value is a copy; no SDK-owned storage
  /// escapes. outputChannels reports the current buffer count, which
  /// setOutputChannelCount() changes; every other capacity and the routing
  /// topology are fixed after construction: hosts must not reinitialize the
  /// routing matrix while this controller is in use.
  virtual TransportConfig getRenderConfig() const noexcept = 0;

  /// Render one transport block into planar output buffers.
  ///
  /// This is the audio-thread entry point and the sole consumer of the
  /// control-to-audio MPSC command pool. It is non-reentrant and must be called
  /// by exactly one audio thread. The host must supply exactly
  /// getRenderConfig().outputChannels writable buffers and no more than
  /// getRenderConfig().maxBlockFrames frames per call. A call with any other
  /// shape returns without touching its buffers or any transport state.
  ///
  /// Real-time contract: no allocation, locks, blocking, I/O, or host callbacks.
  /// This entry point carries no backend clock reference: telemetry reports the
  /// device position and host time unavailable. Hosts bridging an
  /// IAudioCallback should call processAudioWithTimeReference() instead.
  virtual void processAudio(float* const* outputBuffers, size_t numChannels,
                            size_t numFrames) noexcept = 0;

  /// Drain pending transport events on the control/message thread.
  ///
  /// This is the sole consumer of the audio-to-control SPSC event ring. Call
  /// from exactly one control thread, never concurrently with setCallback().
  /// The pump also republishes SessionGraph tempo changes for lock-free
  /// TransportPosition::beats queries, so hosts must call it even when no
  /// callback object is installed.
  virtual void processCallbacks() = 0;

  /// Atomically start a clip and choke active peers in its registered group.
  ///
  /// The firing clip's registered source is fully prepared before peer mutation
  /// or command publication. A preparation failure is returned directly; it
  /// never falls back to a source-less default. The firing clip and peer choke
  /// are then admitted as one bounded MPSC command. If the command pool is
  /// full, the clip is unregistered/unavailable, or the realtime voice pool
  /// later refuses the start, no peer voice is changed.
  ///
  /// After successful voice admission, every active voice with a different
  /// handle and the same ClipMetadata::routingGroup begins its normal configured
  /// stop fade. Other groups and the firing handle are untouched.
  ///
  /// Non-realtime control calls may be concurrent; registered-source preparation
  /// is internally serialized as in startClip(). The default preserves
  /// source compatibility for external interface implementations; concrete
  /// controllers that do not override it report an unavailable capability.
  virtual SessionGraphError startClipWithGroupChoke(ClipHandle /*handle*/,
                                                    StartRequestTag /*requestTag*/ = 0) {
    return SessionGraphError::NotSupported;
  }

  /// Poll cumulative audio-to-control callback delivery health.
  ///
  /// Lock-free any-thread query. Draining callbacks does not reset counters.
  /// The default preserves source compatibility for recompiled custom
  /// implementations; it is not a C++ binary-compatibility guarantee.
  virtual TransportCallbackTelemetry getCallbackDeliveryTelemetry() const noexcept {
    return {};
  }

  /// Poll the retained outcomes for tagged start requests.
  ///
  /// Lock-free any-thread query. Tag-zero starts are deliberately absent.
  virtual StartSettlementSnapshot getStartSettlementSnapshot() const noexcept {
    return {};
  }

  /// Poll a coherent fixed-capacity aggregate of all active voices.
  ///
  /// Lock-free non-realtime query. The default preserves source compatibility
  /// for recompiled custom implementations; it is not a C++ ABI guarantee.
  virtual ActiveVoiceSnapshot getActiveVoiceSnapshot() const noexcept {
    return {};
  }

  /// Poll bounded control-to-audio command admission health.
  /// Independent atomic observations, not a coherent multi-counter snapshot.
  /// The default reports unsupported for recompiled custom implementations.
  /// Adding this virtual requires a C++ rebuild; an old prebuilt subclass must
  /// not receive this call. The stable C ABI tables are unchanged.
  virtual TransportCommandIngressTelemetry getCommandIngressTelemetry() const noexcept {
    return {};
  }

  /// Register a clip and install its complete initial playback metadata as one
  /// control-thread operation. The metadata is available immediately and no
  /// render command is queued, which is intended for configuring an unpublished
  /// transport before its audio callback starts. Invalid metadata leaves the
  /// handle unregistered. Custom implementations that do not support atomic
  /// initial metadata registration return NotSupported.
  /// The source-width limits documented by registerClipAudio() apply. The
  /// file's channel count must also fit metadata.routingGroup's admission width:
  /// the width last accepted by setGroupOutputBus(), initially
  /// TransportConfig::outputChannels. Direct matrix edits and routing snapshot
  /// recalls do not change that limit; a clip wider than the current matrix
  /// geometry is intentionally allowed if it fits the admission width.
  ///
  /// This additive interface extension requires consumers to rebuild.
  virtual SessionGraphError registerClipAudioWithMetadata(ClipHandle /*handle*/,
                                                          const std::string& /*file_path*/,
                                                          const ClipMetadata& /*metadata*/) {
    return SessionGraphError::NotSupported;
  }

  /// Render one transport block with the backend clock reference of the
  /// AudioProcessBlock that supplied its buffers.
  ///
  /// Same audio-thread entry point, buffer contract and realtime contract as
  /// processAudio(): call it instead of, never in addition to, processAudio()
  /// for a block. Rendered audio is identical to processAudio(); the reference
  /// only feeds RealtimeTelemetrySnapshot::clock. The reference is copied
  /// during the call and never retained. processAudio() itself reports the
  /// reference as unavailable.
  ///
  /// The default forwards to processAudio() and discards the reference, so
  /// recompiled custom implementations keep their behavior. Adding this
  /// virtual requires a C++ rebuild; an old prebuilt subclass must not receive
  /// this call. The stable C ABI tables are unchanged.
  virtual void processAudioWithTimeReference(float* const* outputs, size_t channels, size_t frames,
                                             const TransportTimeReference&) noexcept {
    processAudio(outputs, channels, frames);
  }

  /// Pause every voice of a clip with a click-free ramp and hold its position.
  ///
  /// Each voice that is not stopping ramps to silence over kClipPauseRampSeconds of output
  /// time, starting on the first frame of the block that consumes the command, and then holds:
  /// it keeps its voice ID, ClipHandle, start tag and voice slot, renders exact silence, does no
  /// decode work, never reaches natural-end or loop handling, and never posts a start or stop.
  /// The ramp reads through trim OUT of a program that does not loop, so a pause near the end
  /// always holds. getClipState() reports Paused from the block that consumes the command.
  /// onClipPaused() is posted when the voice reaches silence.
  ///
  /// Returns InvalidHandle for handle 0; NotReady when the handle has no voice or only
  /// stopping voices, or when the command pool refuses admission (ingress telemetry tells the
  /// two apart); OK otherwise, which means queued. Pausing a paused clip is an idempotent OK.
  ///
  /// While paused: stopClip(), stopAllClips(), stopOtherClips(), group choke and
  /// stop-others-on-play retire the silent voice in the block that consumes them, with
  /// onClipStopped(); during the ramp the stop fade multiplies the pause ramp. panic() is
  /// unchanged. seekClip() moves the held position. Trim, fade, gain, mute, pan, rate, loop and
  /// routing updates apply to the held voice; a gain or mute change takes effect on resume
  /// without a glide. restartClip() and an in-place re-fire (MonoWithFadeOverlap, MonoStrict)
  /// clear the pause and play from the program start. A controller rebuild carries no voices:
  /// call stopAllClips() or panic() and pump one block for a reported stop beforehand.
  ///
  /// Thread-safe control call (bounded MPSC admission). The default returns NotSupported.
  /// Adding this virtual requires a C++ rebuild; an old prebuilt subclass must not receive this
  /// call. The stable C ABI tables are unchanged.
  virtual SessionGraphError pauseClip(ClipHandle /*handle*/) {
    return SessionGraphError::NotSupported;
  }

  /// Resume every paused voice of a clip from its held position with a click-free ramp.
  ///
  /// The voice plays on from the exact source position where its output reached silence, so
  /// neither ramp replays nor skips audio and repeated cycles do not drift. A request during
  /// the pause ramp reverses it from the current gain without a callback. A voice held at or
  /// past the end of a program that does not loop ends as a natural end (onClipStopped(), no
  /// onClipResumed()). getClipState() reports Playing from the block that consumes the command.
  ///
  /// Same return values as pauseClip(); resuming a playing clip is an idempotent OK. The default
  /// returns NotSupported. Adding this virtual requires a C++ rebuild.
  virtual SessionGraphError resumeClip(ClipHandle /*handle*/) {
    return SessionGraphError::NotSupported;
  }

  /// Change how many planar output buffers processAudio() requires, keeping every voice.
  ///
  /// For a driver swap at an unchanged sample rate: call it between stopping one driver and
  /// starting the next. Every voice (playing, paused, stopping) keeps its identity and position;
  /// registrations, clip metadata, group gain, mute and solo and every group's output route are
  /// untouched. sampleRate and maxBlockFrames never change; a sample-rate change needs a new
  /// controller.
  ///
  /// Control-thread call that never waits for the audio thread. It returns NotReady and changes
  /// nothing while a render call is in progress; a render call that begins while the change is
  /// applied returns without touching its buffers or any transport state.
  ///
  /// Returns InvalidParameter for 0 or more than kRoutingMaxOutputs, when any group's committed
  /// output route does not fit (output_start + output_width > outputChannels, including groups
  /// never routed, whose initial route spans every output), and under
  /// SourceChannelPolicy::Discrete when a registered clip has more channels than outputChannels;
  /// NotReady as above; InternalError on allocation failure; OK otherwise, also for an unchanged
  /// count. Failure is atomic. On success getRenderConfig().outputChannels and the routing
  /// matrix's num_outputs report the new count, each group's clip-admission width becomes the
  /// smaller of its previous width and the new count, output meters and output clip counts
  /// restart, and render calls that still pass the old buffer count are no-touch.
  ///
  /// Narrowing: re-route every group into the new range first, then narrow. Widening: widen
  /// first, then re-route.
  ///
  /// The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  /// prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError setOutputChannelCount(uint32_t /*outputChannels*/) {
    return SessionGraphError::NotSupported;
  }

  /// Switch the master soft limiter on or off while the controller runs.
  ///
  /// The limiter is the master-output soft clip that begins at about -2 dBFS and holds the
  /// output below 0 dBFS. TransportConfig::masterClippingProtection sets the initial state.
  /// Lock-free, callable from any control thread, and applied from the next rendered block; it
  /// survives setOutputChannelCount() and every routing change. Metering is taken before the
  /// limiter, so a master clip count still reports peaks the limiter then holds.
  ///
  /// The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  /// prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError setClippingProtection(bool /*enabled*/) {
    return SessionGraphError::NotSupported;
  }

  /// True while the master soft limiter is enabled. The default returns true, the state of a
  /// controller that does not implement setClippingProtection().
  virtual bool isClippingProtectionEnabled() const noexcept {
    return true;
  }

  /// Start a clip at the output sample where another voice's program ends by itself.
  ///
  /// `afterRequestTag` names the source voice: the newest voice started with that tag when the
  /// audio thread consumes this command. The start fires at the first output sample after the
  /// source voice's last programmed frame (its trim OUT, or the end of the last segment pass),
  /// in the render block that produces that frame, at any playback rate, gain or fade. The
  /// firing start is the start of `handle` exactly as startClip() makes it at that sample:
  /// voice mode, the clip's stop-others mode and, with ScheduledStartChoke::RoutingGroup, the
  /// group choke of startClipWithGroupChoke() apply there, not when the call is made. Its
  /// onClipStarted() and Started settlement carry `requestTag` and that sample as their
  /// position; the clip's own play delay counts from it. A natural-END fade inside the source's
  /// trim makes the join exact; a source without one keeps its 10 ms de-click tail, which plays
  /// past its end under the first frames of `handle`.
  ///
  /// Pending until it fires or settles as dropped (onScheduledStartDropped()):
  /// - a paused source holds it, and a looping source never reaches its end;
  /// - restartClip() and seekClip() on the source keep it; a stop, panic, choke, voice-mode
  ///   retrigger or voice-cap replacement of the source cancels it;
  /// - stopClip(handle), stopAllClips(), panic(), stopOtherClips() of another clip and a group
  ///   choke in the clip's routing group cancel it as they would stop the clip;
  /// - a source voice that is absent, stopping or already ended when the command is consumed
  ///   settles it as ScheduleMissed.
  /// The schedule lives in this controller: it survives output-count, routing and device
  /// changes that keep the controller, and is discarded with it. While pending it reserves one
  /// voice of the pool (TransportConfig::maxActiveVoices): other starts are refused
  /// (ActiveVoiceLimitRejected) once active voices plus pending schedules fill it, and a schedule
  /// that finds the pool full when the command is consumed settles as ActiveVoiceLimitRejected.
  ///
  /// The registered source is prepared on the calling thread before the command is published,
  /// so firing does no decode work (a streaming clip pins its first pages until it fires).
  /// @param handle Registered clip to start
  /// @param afterRequestTag Nonzero start tag of the source voice, different from `requestTag`
  /// @param requestTag Nonzero identity for settlement, callbacks and cancelScheduledStart(),
  ///        not already used by a pending scheduled start
  /// @return OK when published; InvalidHandle; InvalidParameter for a zero, equal or pending tag
  ///         or an unstartable source layout; ClipNotRegistered; a preparation error; NotReady
  ///         when kMaxScheduledStarts are pending or the command pool is full.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  ///         prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError startClipAfter(ClipHandle /*handle*/,
                                           StartRequestTag /*afterRequestTag*/,
                                           StartRequestTag /*requestTag*/,
                                           ScheduledStartChoke /*choke*/ = {}) {
    return SessionGraphError::NotSupported;
  }

  /// Start a clip at an absolute transport sample (TransportPosition::samples).
  ///
  /// Fires at `transportSample` exactly, also inside a render block, with the same start,
  /// choke, reporting and cancellation rules as startClipAfter() apart from the source voice.
  /// A sample behind the transport position is refused: InvalidParameter when the call sees it,
  /// ScheduleMissed when the audio thread consumes the command after it; it never starts late.
  /// @return As startClipAfter(); InvalidParameter for a sample behind the transport position.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild.
  virtual SessionGraphError startClipAt(ClipHandle /*handle*/, int64_t /*transportSample*/,
                                        StartRequestTag /*requestTag*/,
                                        ScheduledStartChoke /*choke*/ = {}) {
    return SessionGraphError::NotSupported;
  }

  /// Start one clip and fade out one voice of another at the same transport sample: a
  /// crossfade. At `atTransportSample` the incoming clip starts as startClip() starts it, with
  /// no choke, and its output is multiplied by curve(k / durationSamples) over its first
  /// `durationSamples` output frames k (its own fade-in still applies); the outgoing voice fades
  /// by curve(1 - k / durationSamples) over the same frames and is retired at the ramp end. For
  /// FadeCurve::EqualPower the two gains are sin and cos of the same angle. The outgoing voice
  /// is the exact voice `outgoingVoiceId` of `outgoingHandle`: a voice that has since been
  /// retriggered in place is not faded, and one that ended or began stopping before the sample
  /// keeps its own ending while the incoming clip still starts. During the ramp the outgoing
  /// voice reads as a stopClip() fade does, but never past the end of its program: when that
  /// comes before the ramp end, the voice is faded to silence over the 10 ms before it and
  /// retired there. stopClip() and stopAllClips() take the ramp over.
  ///
  /// Scheduling, reservation, reporting and cancellation are those of startClipAt() with
  /// `requestTag` naming the incoming start. Consumption settles it as ScheduleMissed when the
  /// outgoing voice is no longer playing or the sample has passed.
  /// @return As startClipAt(); InvalidParameter for equal handles, a zero voice id or a
  ///         duration outside [1, kMaxScheduledTransitionSeconds x sample rate] frames.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild.
  virtual SessionGraphError scheduleTransition(const ScheduledTransition& /*transition*/,
                                               StartRequestTag /*requestTag*/) {
    return SessionGraphError::NotSupported;
  }

  /// Cancel a pending scheduled start or transition by its tag at the next render boundary. It
  /// settles as ScheduleCancelled; a start that fires first is unaffected.
  /// @return OK when published; InvalidParameter for tag zero or a tag no pending scheduled
  ///         start carries (unknown, fired or settled); NotReady when the command pool is full.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild.
  virtual SessionGraphError cancelScheduledStart(StartRequestTag /*requestTag*/) {
    return SessionGraphError::NotSupported;
  }

  /// Begin preparing media for an unregistered handle away from the control thread.
  ///
  /// The three calls split registration so that no control call does file work:
  /// beginClipPreparation() on the control thread issues a ticket, prepareClipMedia() on any
  /// thread does all the file work, and commitPreparedClip() on the control thread registers the
  /// result, ready to start. The new ticket is the handle's only valid one. A ticket goes stale
  /// when a newer one is issued for the handle, when any call registers the handle, and when
  /// unregisterClipAudio() returns OK for it, whether or not it was registered. To cancel a
  /// preparation, let its ticket go stale or drop the prepared media.
  ///
  /// Control thread; no file work.
  /// @param ticket Receives the ticket on OK; cleared otherwise
  /// @return OK; InvalidHandle for handle 0; NotReady while the handle is registered.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  ///         prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError beginClipPreparation(ClipHandle /*handle*/,
                                                 ClipPreparationTicket& /*ticket*/) {
    return SessionGraphError::NotSupported;
  }

  /// Open, fingerprint and decode or prime a file for one ticket.
  ///
  /// Any thread, never the audio thread. Blocks on file work and holds no registry or clip lock
  /// while it opens, hashes, decodes or primes, so other control calls are not delayed. On OK the
  /// file was opened and hashed once and its playback source is ready: fully decoded up to the
  /// controller's whole-file limit, else streamed with the program start already cached. Nothing
  /// is registered. Independent calls may run at the same time. The controller must outlive every
  /// call in progress.
  ///
  /// @param metadata Complete initial metadata installed at commit, or null for session defaults
  /// @param prepared Cleared first; receives the prepared media on OK
  /// @return OK; InvalidHandle for a ticket with handle 0; InvalidParameter for serial 0 or an
  ///         empty path; PreparationSuperseded, before any file work, for a stale ticket; open
  ///         and source-width errors as registerClipAudio(); with `metadata`, its validation
  ///         errors as registerClipAudioWithMetadata(); NotReady or InternalError when the audio
  ///         cannot be read.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  ///         prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError prepareClipMedia(const ClipPreparationTicket& /*ticket*/,
                                             const std::string& /*file_path*/,
                                             const ClipMetadata* /*metadata*/,
                                             std::shared_ptr<PreparedClipMedia>& /*prepared*/) {
    return SessionGraphError::NotSupported;
  }

  /// Register prepared media under its ticket's handle, ready to start.
  ///
  /// Control thread; no file work. Publishes as registerClipAudioWithMetadata() does, admitting
  /// the file against the current output count and group width, and consumes `prepared`. Every
  /// refusal changes nothing and leaves `prepared` as it was.
  ///
  /// @return OK; InvalidParameter for null media, media already committed or prepared by another
  ///         controller, or a refused width; PreparationSuperseded for a stale ticket; metadata
  ///         validation errors as registerClipAudioWithMetadata().
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  ///         prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError
  commitPreparedClip(const std::shared_ptr<PreparedClipMedia>& /*prepared*/) {
    return SessionGraphError::NotSupported;
  }

  /// Select the clips whose levels RealtimeTelemetrySnapshot::clip_levels reports.
  ///
  /// The selection replaces the previous one at the next render callback and starts a fresh peak
  /// window. `count` 0 turns clip levels off; with them off a callback does no metering work for
  /// clips. The handles need not be registered. See ClipLevelTelemetry for what is measured.
  /// Published like stopClip(): callable from concurrent control producers; takes no lock.
  ///
  /// @param handles `count` distinct nonzero clip handles; may be null when `count` is 0
  /// @param count At most kClipLevelMaxTargets
  /// @return OK when published; otherwise the current selection stays: CapacityExceeded for too
  ///         many handles, InvalidParameter for null `handles` or a repeated handle,
  ///         InvalidHandle for handle 0, NotReady when the command pool is full.
  ///         The default returns NotSupported. Adding this virtual requires a C++ rebuild; an old
  ///         prebuilt subclass must not receive this call. The stable C ABI tables are unchanged.
  virtual SessionGraphError setClipLevelTargets(const ClipHandle* /*handles*/, size_t /*count*/) {
    return SessionGraphError::NotSupported;
  }
};

/// Create a transport controller with an immutable render contract.
///
/// @param sessionGraph The session graph containing clip metadata
/// @param config Validated renderer capacities and output shape
/// @return Controller, or nullptr when any capacity is unsupported
ORPHEUS_API std::unique_ptr<ITransportController>
createTransportController(core::SessionGraph* sessionGraph, const TransportConfig& config);

} // namespace orpheus
