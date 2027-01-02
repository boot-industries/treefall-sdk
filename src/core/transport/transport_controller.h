// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/clip_source.h> // Prepared/streaming realtime sources

#include <orpheus/audio_file_reader.h>
#include <orpheus/routing_matrix.h>
#include <orpheus/transport_controller.h>

#include "../routing/routing_matrix.h"
#include "clip_source_registry.h"

#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_map>

namespace orpheus {

// Forward declarations
namespace core {
class SessionGraph;
} // namespace core

/// Playback context (thread-safe state transfer from UI to Audio thread)
/// Contains all immutable state required to start a clip
struct ClipPlaybackContext {
  ClipHandle handle;
  // The audio thread reads decoded PCM through an IClipSource
  // (prepared memory or streaming pages) — never through an IAudioFileReader.
  std::shared_ptr<IClipSource> source;
  // Cached on the control thread so rendering never needs RTTI to classify a
  // source. The shared_ptr above owns this pointer for the voice lifetime.
  StreamingClipSource* streamingSource{nullptr};
  // Pins the registry entry while the admitted voice remains in the audio set.
  SourceCommandLifetime* sourceLifetime{nullptr};

  // Metadata snapshot at start time
  int64_t trimInSamples;
  int64_t trimOutSamples;
  int64_t fileLengthSamples; // True file length, bounds OUT-tail reads
  double fadeInSeconds;
  double fadeOutSeconds;
  FadeCurve fadeInCurve;
  FadeCurve fadeOutCurve;
  double stopFadeOutSeconds;
  FadeCurve stopFadeOutCurve;
  float gainDb;
  float gainLinear;
  bool muted;
  float pan;
  float panLeftGain;
  float panRightGain;
  double playbackRate;
  int64_t playDelayFrames;
  bool loopEnabled;
  uint32_t segmentCount{0};
  std::array<ClipPlaybackSegment, kMaxClipPlaybackSegments> segments{};
  ClipDspProcessor dspProcessor;
  uint16_t numChannels;
  RoutingGroupIndex routingGroup{0};
  VoiceMode voiceMode; // Voice policy captured at fire time
};

/// Command for audio thread (lock-free queue)
struct TransportCommand {
  enum class Type : uint8_t {
    Start,
    Stop,
    StopAll,
    Panic, // Hard-cut all voices, no fade

    UpdateTrim,
    UpdateFade,
    UpdateGain,
    UpdateLoop,
    // UI-thread voice mutations routed onto the audio thread so no
    // ActiveClip field is written from two threads.
    Restart,              // Restart all voices for a handle from trim IN (with fade-in)
    Seek,                 // Seek all voices for a handle to an absolute position
    UpdateMetadata,       // Apply a full metadata batch to active voices
    StopOthers,           // Stop every voice except cmd.handle (choke primitive)
    StartWithGroupChoke,  // Atomically admit start, then fade registered same-group peers
    StartWithStopOthers,  // Atomically admit start, then fade every other voice
    Pause,                // Ramp every live voice of cmd.handle to silence and hold it
    Resume,               // Ramp every held voice of cmd.handle back up from its held position
    ScheduledStart,       // A start held on the audio thread until data.schedule fires it
    CancelScheduledStart, // Settle the pending scheduled start tagged requestTag as cancelled
    SetClipLevelTargets   // Replace the clips whose levels are measured
  };

  Type type;
  ClipHandle handle;
  StartRequestTag requestTag{0};

  // Context for Start command (carries reader + metadata safely)
  // This is separate from the union to ensure proper shared_ptr management
  std::shared_ptr<ClipPlaybackContext> startContext;
  // UpdateMetadata: the clip DSP prepared on the control thread. A prepared
  // processor is too large to embed in each of the MAX_COMMANDS nodes. The
  // audio thread only reads it; the control thread releases it when it
  // overwrites the node for its next command, never the audio thread.
  std::shared_ptr<const ClipDspProcessor> dspProcessor;

  // Raw source lifetimes are retained by the registry before publication and
  // released exactly once by the audio command consumer.
  SourceCommandLifetime* sourceLifetime{nullptr};
  StreamingClipSource* startSource{nullptr};
  StreamingClipSource::PrimeReservation startPrime{};
  StreamingClipSource* seekSource{nullptr};
  StreamingClipSource::PrimeReservation seekPrime{};

  StreamingClipSource* loopAnchorSource{nullptr};
  StreamingClipSource::LoopAnchorTransition loopAnchorTransition{};

  union {
    struct {
      int64_t in;
      int64_t out;
    } trim; // For UpdateTrim

    struct {
      double inSeconds;
      double outSeconds;
      FadeCurve inCurve;
      FadeCurve outCurve;
    } fade; // For UpdateFade

    struct {
      float db;
      float linear;
    } gain;            // For UpdateGain; exact conversion prepared on the control thread
    bool booleanValue; // For UpdateLoop

    int64_t seekPosition; // For Seek (absolute sample position, pre-clamped)

    // For UpdateMetadata: full metadata batch (fade sample counts precomputed
    // on the UI thread so no pow()/float-math surprises on the audio thread).
    struct {
      int64_t trimIn;
      int64_t trimOut;
      int64_t fadeInSamples;
      int64_t fadeOutSamples;
      double fadeInSeconds;
      double fadeOutSeconds;
      FadeCurve fadeInCurve;
      FadeCurve fadeOutCurve;
      int64_t stopFadeOutSamples;
      double stopFadeOutSeconds;
      FadeCurve stopFadeOutCurve;
      bool loopEnabled;
      float gainDb;
      float gainLinear;
      bool muted;
      float pan;
      float panLeftGain;
      float panRightGain;
      double playbackRate;
      int64_t playDelayFrames;
      RoutingGroupIndex routingGroup;
      uint32_t segmentCount;
      std::array<ClipPlaybackSegment, kMaxClipPlaybackSegments> segments;
    } metadata;

    // For ScheduledStart: when it fires, and the start command it then runs (Start,
    // StartWithGroupChoke or StartWithStopOthers, resolved on the control thread). A transition
    // also fades the outgoing voice and ramps the incoming one over transitionFrames.
    struct {
      bool afterVoice;                 // fire at the end of the voice tagged afterRequestTag
      StartRequestTag afterRequestTag; // afterVoice
      int64_t transportSample;         // !afterVoice: absolute transport sample
      Type startType;
      bool transition;
      ClipHandle outgoingHandle; // transition
      uint32_t outgoingVoiceId;  // transition
      int64_t transitionFrames;  // transition: ramp length in output frames
      FadeCurve transitionCurve; // transition
    } schedule;

    struct {
      std::array<ClipHandle, kClipLevelMaxTargets> handles;
      uint32_t count;
    } levelTargets; // For SetClipLevelTargets
  } data;

  TransportCommand() noexcept : type(Type::Start), handle(0), data{} {}
};

/// Active clip state. Owned and accessed only by the audio thread (control
/// threads read the published voice snapshot), so every field is plain and
/// compaction moves a voice with the defaulted move assignment.
struct ActiveClip {
  ClipHandle handle;
  uint32_t voiceId; // Unique voice instance ID (for multi-voice layering)
  StartRequestTag startRequestTag{0};
  uint64_t startOrdinal; // Chronological start generation (wrap-aware)
  int64_t startSample;   // When clip started playing (transport time)
  int64_t currentSample; // Current position within clip audio
  double sourcePosition; // Fractional source cursor for varispeed interpolation

  // Trim points
  int64_t trimInSamples{0};  // Trim IN point (from metadata)
  int64_t trimOutSamples{0}; // Trim OUT point (from metadata)

  // True file length in samples (set once at start). Bounds how far
  // past trimOut the OUT-boundary stop fade may keep reading so the fade
  // renders real audio instead of a hard cut.
  int64_t fileLengthSamples{0};

  // Fade settings
  FadeCurve fadeInCurve{FadeCurve::Linear};
  FadeCurve fadeOutCurve{FadeCurve::Linear};

  // Cached fade sample counts (computed when fades are updated)
  int64_t fadeInSamples{0};
  int64_t fadeOutSamples{0};
  FadeCurve stopFadeOutCurve{FadeCurve::Linear};
  int64_t stopFadeOutSamples{0};
  int64_t stopFadeFramesElapsed{0};
  // Level and longest length of a stop fade that took over a transition ramp: it goes on from
  // the gain the ramp had reached and ends no later than the ramp would have.
  float stopFadeStartGain{1.0f};
  int64_t stopFadeLimitFrames{std::numeric_limits<int64_t>::max()};

  // A transition's outgoing fade, apart from the clip's own stop fade. Its gain is curve(1 - x)
  // instead of 1 - curve(x), so it mirrors the incoming ramp (cos against sin for EqualPower).
  bool transitionFadingOut{false};
  int64_t transitionFadeOutFrames{0};
  FadeCurve transitionFadeOutCurve{FadeCurve::Linear};
  // The outgoing voice of a transition ends at the end of its program, also in a stop fade that
  // took the ramp over. Any other stop fade reads past trim-out.
  bool fadeEndsAtProgramEnd{false};
  // A transition's incoming ramp, in output frames from the voice's first rendered frame:
  // gain curve(elapsed / frames) while elapsed < frames.
  int64_t transitionFadeInFrames{0};
  int64_t transitionFadeInElapsed{0};
  FadeCurve transitionFadeInCurve{FadeCurve::Linear};

  // Gain control
  float gainLinear{1.0f}; // Linear gain target (precomputed on the control thread)
  bool muted{false};
  float panLeftGain{1.0f};
  float panRightGain{1.0f};
  double playbackRate{1.0};
  int64_t playDelayFrames{0};
  int64_t playDelayFramesRemaining{0};

  // Per-voice gain smoothing state (audio-thread only). gainCurrent
  // ramps toward gainLinear by gainRampIncrement per sample so Set-Gain changes
  // (fader drags) apply as a short ramp instead of a step — no zipper noise.
  float gainCurrent{1.0f};       // Current smoothed linear gain
  float gainRampIncrement{0.0f}; // Linear gain change per sample (0 = snap)

  // Loop mode
  bool loopEnabled{false}; // true = loop indefinitely
  uint32_t segmentCount{0};
  uint32_t segmentIndex{0};
  uint32_t segmentRepeatsRemaining{0};
  std::array<ClipPlaybackSegment, kMaxClipPlaybackSegments> segments{};
  ClipDspProcessor dspProcessor;

  bool isStopping;      // true if fade-out in progress
  bool isNaturalEnding; // true when OUT, false for operator/choke stop
  // The voice reached the end of its program (trimmed OUT, loop off) and has not been restarted.
  // Unlike isNaturalEnding it survives an operator stop of the tail (Stop All), so a loop-on
  // update followed by that stop cannot make the finished voice wrap.
  bool endedNaturally;

  // Restart crossfade state (broadcast-safe restart mechanism)
  bool isRestarting; // true if restart crossfade in progress
  int64_t
      restartFadeFramesRemaining; // Frames remaining in restart fade-in (5ms @ 48kHz = 240 frames)

  // Track whether clip has looped to prevent fade-in/out at loop boundaries
  bool
      hasLoopedOnce; // true if clip has looped at least once (prevents re-applying start/end fades)

  uint16_t numChannels; // Number of channels in audio file
  RoutingGroupIndex routingGroup{0};
  bool routingPansMonoToStereo{false}; // Pan decision represented by this slot's routes

  // Thread-safe clip-source reference (captured from the registry
  // entry when the clip starts). shared_ptr gives reference-counted lifetime:
  // - Audio thread holds a reference until the voice is removed
  // - The source can't be destroyed while the audio thread still reads it
  // - Atomic refcount increment/decrement (lock-free, broadcast-safe)
  // Reads are position-explicit (source->read(currentSample, ...)), so
  std::shared_ptr<IClipSource> source;
  StreamingClipSource* streamingSource{nullptr};
  size_t streamingDemandIndex{0};
  // Click-free concealment of a streamed page miss (audio thread only).
  bool concealing{false};            ///< the previous read missed; fade back in on the next hit
  int64_t concealFadeInRemaining{0}; ///< frames left of the fade-in after a miss
  // Pins the registry entry while this voice remains in the active set.
  SourceCommandLifetime* sourceLifetime{nullptr};

  // Per-voice policy (copied from the clip's configured VoiceMode at
  // Start). Governs how a fresh fire interacts with this voice.
  VoiceMode voiceMode{VoiceMode::Polyphonic};

  // Pause hold (audio thread only). pauseHold is the ramp direction: true ramps to silence and
  // holds there. pauseRampIndex indexes the pause ramp table: m_pauseRampFrames is full gain and
  // 0 is silence. A voice with pauseHold and index 0 is held silent and renders nothing.
  bool pauseHold{false};
  int64_t pauseRampIndex{0};
};

/// Outcome of a voice reaching the end of its current playback window.
enum class PlaybackBoundaryAction : uint8_t { Ended, Advanced, Looped };

/// Transport event kinds posted from the audio thread.
///
/// The audio→UI callback ring used to carry std::function<void()> payloads,
/// which violates the callback rule in docs/REALTIME_AUDIT.md ("no
/// std::function ownership changes on realtime callbacks") — small-object
/// optimization may hide the allocation today, but it is not a portable
/// guarantee. The ring now carries these fixed POD events; processCallbacks()
/// translates them into the host's ITransportCallback virtuals on the UI
/// thread. Event emission points map 1:1 to the old postCallback sites, so
/// callback ordering and timing are unchanged.
enum class TransportEventType : uint8_t {
  ClipStarted = 0,
  ClipStopped,
  ClipLooped,
  ClipRestarted,
  ClipSeeked,
  BufferUnderrun,
  ActiveClipLimitReached,
  ClipPaused,
  ClipResumed,
  ScheduledStartDropped
};

/// Trivially-copyable event payload for the audio→UI SPSC ring.
struct TransportEvent {
  TransportEventType type;
  uint64_t sequence;              ///< Monotonic attempted-delivery sequence
  ClipHandle handle;              ///< Subject clip (0 for transport-wide events)
  StartRequestTag requestTag;     ///< Start identity, zero for untagged paths
  uint32_t voiceId;               ///< Voice instance when known, 0 otherwise (diagnostic)
  TransportPosition position;     ///< Position payload delivered to the callback
  int64_t sourceFrame;            ///< Underrun: first missing frame; Paused/Resumed: held frame
  uint32_t concealedFrames;       ///< BufferUnderrun: output frames silenced in the block
  uint64_t cumulativeCount;       ///< BufferUnderrun: page misses since construction
  bool voiceStopping;             ///< BufferUnderrun: the voice was in a stop fade
  StartSettlementOutcome outcome; ///< ScheduledStartDropped: missed or cancelled
};

static_assert(std::is_trivially_copyable_v<TransportEvent>,
              "TransportEvent must stay POD: it is copied through the audio->UI ring "
              "with no construction/destruction on the audio thread");

static_assert(std::atomic<uint8_t>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<int64_t>::is_always_lock_free);

/// Whole frames in `seconds` at `sampleRate`, truncated toward zero.
inline int64_t secondsToFrames(double seconds, uint32_t sampleRate) noexcept {
  return static_cast<int64_t>(seconds * static_cast<double>(sampleRate));
}

/// Transport controller implementation
class TransportController : public ITransportController {
public:
  TransportController(core::SessionGraph* sessionGraph, const TransportConfig& config);
  ~TransportController() override;

  TransportConfig getRenderConfig() const noexcept override;
  void processAudio(float* const* outputBuffers, size_t numChannels,
                    size_t numFrames) noexcept override;
  void processAudioWithTimeReference(float* const* outputs, size_t channels, size_t frames,
                                     const TransportTimeReference& reference) noexcept override;
  void processCallbacks() override;
  SessionGraphError pauseClip(ClipHandle handle) override;
  SessionGraphError resumeClip(ClipHandle handle) override;
  SessionGraphError setOutputChannelCount(uint32_t outputChannels) override;
  SessionGraphError setClippingProtection(bool enabled) override;
  bool isClippingProtectionEnabled() const noexcept override;
  SessionGraphError startClipAfter(ClipHandle handle, StartRequestTag afterRequestTag,
                                   StartRequestTag requestTag,
                                   ScheduledStartChoke choke = {}) override;
  SessionGraphError startClipAt(ClipHandle handle, int64_t transportSample,
                                StartRequestTag requestTag,
                                ScheduledStartChoke choke = {}) override;
  SessionGraphError scheduleTransition(const ScheduledTransition& transition,
                                       StartRequestTag requestTag) override;
  SessionGraphError cancelScheduledStart(StartRequestTag requestTag) override;
  SessionGraphError beginClipPreparation(ClipHandle handle, ClipPreparationTicket& ticket) override;
  SessionGraphError prepareClipMedia(const ClipPreparationTicket& ticket,
                                     const std::string& file_path, const ClipMetadata* metadata,
                                     std::shared_ptr<PreparedClipMedia>& prepared) override;
  SessionGraphError commitPreparedClip(const std::shared_ptr<PreparedClipMedia>& prepared) override;
  SessionGraphError setClipLevelTargets(const ClipHandle* handles, size_t count) override;

  // ITransportController interface
  SessionGraphError startClip(ClipHandle handle, StartRequestTag requestTag = 0) override;
  SessionGraphError stopClip(ClipHandle handle) override;
  SessionGraphError stopAllClips() override;
  SessionGraphError panic() override; // Hard-cut, no fade
  SessionGraphError stopAllInGroup(uint8_t groupIndex) override;
  SessionGraphError stopOtherClips(ClipHandle exceptHandle) override;
  SessionGraphError startClipWithGroupChoke(ClipHandle handle,
                                            StartRequestTag requestTag = 0) override;
  SessionGraphError setMaxVoicesPerClip(uint32_t maxVoices) override;
  uint32_t getMaxVoicesPerClip() const override;
  PlaybackState getClipState(ClipHandle handle) const override;
  bool isClipPlaying(ClipHandle handle) const override;
  TransportPosition getCurrentPosition() const override;
  void setCallback(ITransportCallback* callback) override;

  // Clip metadata management
  SessionGraphError updateClipTrimPoints(ClipHandle handle, int64_t trimInSamples,
                                         int64_t trimOutSamples) override;
  SessionGraphError updateClipFades(ClipHandle handle, double fadeInSeconds, double fadeOutSeconds,
                                    FadeCurve fadeInCurve, FadeCurve fadeOutCurve) override;
  SessionGraphError getClipTrimPoints(ClipHandle handle, int64_t& trimInSamples,
                                      int64_t& trimOutSamples) const override;
  SessionGraphError updateClipGain(ClipHandle handle, float gainDb) override;
  SessionGraphError setClipLoopMode(ClipHandle handle, bool shouldLoop) override;
  int64_t getClipPosition(ClipHandle handle) const override;
  SessionGraphError setClipStopOthersMode(ClipHandle handle, bool enabled) override;
  bool getClipStopOthersMode(ClipHandle handle) const override;
  SessionGraphError updateClipMetadata(ClipHandle handle, const ClipMetadata& metadata) override;
  std::optional<ClipMetadata> getClipMetadata(ClipHandle handle) const override;
  SessionGraphError setGroupOutputBus(RoutingGroupIndex group,
                                      const OutputBusRoute& route) override;
  std::optional<OutputBusRoute> getGroupOutputBus(RoutingGroupIndex group) const override;
  void setSessionDefaults(const SessionDefaults& defaults) override;
  SessionDefaults getSessionDefaults() const override;
  bool isClipLooping(ClipHandle handle) const override;
  SessionGraphError setClipVoiceMode(ClipHandle handle, VoiceMode mode) override;
  VoiceMode getClipVoiceMode(ClipHandle handle) const override;
  size_t getActiveVoiceCount(ClipHandle handle) const override;
  size_t getTotalActiveVoiceCount() const override;
  TransportCallbackTelemetry getCallbackDeliveryTelemetry() const noexcept override;
  StartSettlementSnapshot getStartSettlementSnapshot() const noexcept override;
  ActiveVoiceSnapshot getActiveVoiceSnapshot() const noexcept override;
  TransportCommandIngressTelemetry getCommandIngressTelemetry() const noexcept override;
  SessionGraphError restartClip(ClipHandle handle) override;
  SessionGraphError seekClip(ClipHandle handle, int64_t position) override;

  // Cue point management
  int addCuePoint(ClipHandle handle, int64_t position, const std::string& name,
                  uint32_t color) override;
  std::vector<CuePoint> getCuePoints(ClipHandle handle) const override;
  SessionGraphError seekToCuePoint(ClipHandle handle, uint32_t cueIndex) override;
  SessionGraphError removeCuePoint(ClipHandle handle, uint32_t cueIndex) override;

  /// Register audio file for a clip (UI thread)
  /// @param handle Clip handle
  /// @param file_path Path to audio file
  /// @return Error code
  SessionGraphError registerClipAudio(ClipHandle handle, const std::string& file_path) override;
  SessionGraphError registerClipAudioWithMetadata(ClipHandle handle, const std::string& file_path,
                                                  const ClipMetadata& metadata) override;

  /// Build the clip's realtime playback source outside the audio
  /// callback — whole-file PCM in memory for short clips, a worker-fed page
  /// ring for long ones. Hosts should call this after registration/metadata
  /// changes and before latency-critical playback; startClip() prepares
  /// lazily (on the control thread) when it wasn't called. A playing or fading
  /// streamed clip pins its first-render window instead of prefilling.
  SessionGraphError prepareClipAudio(ClipHandle handle) override;

  /// Release a registered clip's reader + prepared source.
  /// No-op (returns NotReady) while any voice for the handle is still active.
  SessionGraphError unregisterClipAudio(ClipHandle handle) override;

  /// Expose the transport's routing matrix through the public API
  /// so hosts no longer reach into this header with `#define private public`.
  IRoutingMatrix* getRoutingMatrix() const override {
    return m_routingMatrix.get();
  }

  RealtimeTelemetry* getRealtimeTelemetry() noexcept override {
    return &m_realtimeTelemetry;
  }

  /// Test hook: clips whose engine-rate length exceeds this many
  /// frames stream from a page ring instead of being fully decoded to memory.
  /// Control thread only; affects sources prepared after the call.
  void setPreparedSourceMaxFrames(int64_t maxFrames) {
    m_sourceRegistry.setPreparedSourceMaxFrames(maxFrames);
  }

  /// Test-only control of the next RT voice-ID candidate.
  void setNextVoiceIdForTesting(uint32_t nextVoiceId) noexcept {
    m_nextVoiceId = nextVoiceId;
  }

  /// Test-only control of the next chronological start ordinal.
  void setNextVoiceStartOrdinalForTesting(uint64_t nextOrdinal) noexcept {
    m_nextVoiceStartOrdinal = nextOrdinal;
  }

  /// Test-only control while the audio callback is stopped.
  void setStartSettlementSequenceForTesting(uint64_t latestSequence,
                                            bool exhausted = false) noexcept {
    m_startSettlementSequence = latestSequence;
    m_startSettlementSequenceExhausted = exhausted;
  }

  /// Test-only mutation while the audio callback is stopped.
  bool setVoiceSnapshotFieldsForTesting(uint32_t voiceId, bool stopping, bool looping,
                                        int64_t trimIn, int64_t trimOut,
                                        int64_t currentSample) noexcept;

private:
  friend class TransportControllerTestAccess;
  /// Derive seconds/beats from the sample-canonical coordinate and current
  /// block-boundary tempo snapshot.
  TransportPosition positionAtSamples(int64_t samples) const;

  /// Resolve and prepare immutable start state on the control thread. `registered` is the clip's
  /// registry entry with its lock held by the caller, or null for a handle with no registration.
  ///
  /// Group-choke starts require a registered, available source so every
  /// pre-admission failure is reported before the atomic command is posted.
  SessionGraphError makeStartContextLocked(ClipSourceRegistry::Entry* registered, ClipHandle handle,
                                           bool requireRegisteredSource,
                                           std::shared_ptr<ClipPlaybackContext>& context,
                                           SourceCommandLifetime*& sourceLifetime,
                                           StreamingClipSource*& startSource,
                                           StreamingClipSource::PrimeReservation& startPrime,
                                           bool& stopOthersOnPlay);

  /// When a scheduled start fires. Null for an immediate start.
  struct StartSchedule {
    bool afterVoice{false};
    StartRequestTag afterRequestTag{0};
    int64_t transportSample{0};
    const ScheduledTransition* transition{nullptr};
  };

  /// Post a Start (or, with `groupChoke`, StartWithGroupChoke) command: validate the registered
  /// source layout, prepare the start context and publish. With `schedule`, post it as a
  /// ScheduledStart holding one of the kMaxScheduledStarts slots. Control thread only.
  SessionGraphError postStartCommand(ClipHandle handle, StartRequestTag requestTag, bool groupChoke,
                                     const StartSchedule* schedule = nullptr);

  /// Prepare the loop-anchor transition a streaming source needs for a trim or loop change and
  /// attach it to `cmd`. Non-streaming sources need none. Control thread only.
  SessionGraphError attachLoopAnchor(ClipSourceRegistry::Entry& entry, TransportCommand& cmd,
                                     int64_t programStart, bool loopEnabled);

  /// Process one detached FIFO batch from concurrent control producers.
  void processCommands();

  /// Render `numFrames` output frames into `outputBuffers` (already offset to the span) and
  /// advance the transport by them: voices, routing, end-of-span voice updates. processAudio()
  /// cuts its block into spans at the samples where scheduled starts fire. Audio thread only.
  void renderSpan(float* const* outputBuffers, size_t numFrames) noexcept;

  /// Settle a primed streaming start: keep the prime pinned until its voice has read past the
  /// page (retain) or release it now. Audio thread only.
  void settleStartPrime(const TransportCommand& command, bool retain, int64_t primedStart) noexcept;

  /// Admit the start `command` carries as a `startType` start (Start, StartWithGroupChoke or
  /// StartWithStopOthers) at the current transport position: voice, settlement, ClipStarted
  /// and the choke. Returns the voice identity, zero when refused. Audio thread only.
  uint32_t admitStart(const TransportCommand& command, TransportCommand::Type startType) noexcept;

  /// Begin the operator stop fade of every voice the predicate selects. Audio thread only.
  template <typename Predicate> void stopVoicesWhere(const Predicate& shouldStop) noexcept;

  /// Release a consumed command node: commit or drop what it still owns and return it to the
  /// producers. Audio thread only.
  void releaseCommandNode(uint32_t nodeIndex) noexcept;

  /// Consume a ScheduledStart command: hold its node as a pending schedule, or settle it as
  /// missed. Returns true when the node is held. Audio thread only.
  bool acceptScheduledStart(uint32_t nodeIndex) noexcept;

  /// Fire pending scheduled start `index`: admit its start at the current position, then
  /// release its node. Audio thread only.
  void fireScheduledStart(size_t index) noexcept;

  /// Settle pending scheduled start `index` as missed or cancelled, then release its node.
  void dropScheduledStart(size_t index, StartSettlementOutcome outcome) noexcept;

  /// Cancel every pending scheduled start the predicate selects. Audio thread only.
  template <typename Predicate> void cancelScheduledStartsWhere(const Predicate& select) noexcept;

  /// Fire the scheduled starts due at the current position (an absolute sample reached, or a
  /// source voice that ended by itself in the span just rendered) and cancel those whose source
  /// voice stopped or left without reaching its end. Audio thread only.
  void resolveScheduledStarts() noexcept;

  /// Frames of the next span: `frames`, or fewer so that the span ends exactly where a pending
  /// scheduled start fires. Audio thread only.
  size_t nextScheduledSplit(size_t frames) const noexcept;

  /// Count active voices for a given clip handle
  /// @return Number of instances currently playing (0 up to the per-clip voice cap)
  size_t countActiveVoices(ClipHandle handle) const;

  /// Count active voices for a handle from the published snapshot.
  /// Safe to call from the UI thread (does not touch the live voice array).
  size_t countActiveVoicesSnapshot(ClipHandle handle) const;

  /// Find oldest active voice for a given clip handle
  /// @return Pointer to oldest voice, or nullptr if none found
  ActiveClip* findOldestVoice(ClipHandle handle);

  /// Allocate the chronological start ordinal, rebasing the bounded live set
  /// before serial-number comparisons could become ambiguous.
  uint64_t allocateVoiceStartOrdinal() noexcept;

  /// Add a clip to the active list. Returns false when the global voice pool
  /// cannot accept the start.
  bool addActiveClip(const std::shared_ptr<ClipPlaybackContext>& context,
                     StartRequestTag requestTag);

  /// Allocate a nonzero ID distinct from every active voice. Audio-thread only;
  /// bounded by the fixed active-voice capacity. ignoredVoiceId is reserved
  /// for same-handle replacement preflight.
  uint32_t allocateVoiceId(uint32_t ignoredVoiceId = 0) noexcept;
  bool shouldPanMonoToStereo(RoutingGroupIndex group, uint16_t numChannels) const noexcept;
  void configureVoiceRouting(size_t voiceIndex, RoutingGroupIndex group, uint16_t numChannels,
                             bool panMonoToStereo) noexcept;

  /// Fire a voice honoring the context's VoiceMode (audio thread).
  /// Returns the accepted nonzero voice identity, including for an in-place
  /// restart, or zero when the start is rejected.
  /// - Polyphonic: always allocate a new voice (historical behavior).
  /// - MonoWithFadeOverlap: restart a live (non-stopping) voice in place; if
  ///   only fading tails exist, add a fresh voice alongside them.
  /// - MonoStrict: restart in place with no fade tail; if a voice is fading,
  ///   cut it and start fresh (single voice, sample-accurate replace).
  uint32_t startVoiceWithMode(const std::shared_ptr<ClipPlaybackContext>& context,
                              StartRequestTag requestTag);

  /// Reset an existing voice back to its first programmed source
  /// window for an in-place restart (Restart commands and the mono voice
  /// modes). With `crossfade` it applies the broadcast-safe restart crossfade so
  /// the reset does not click. Returns the restart position. Audio thread only.
  int64_t restartVoiceInPlace(ActiveClip& clip, bool crossfade);

  /// Restart `voice` in place as the newest start of its handle (mono voice
  /// modes): restart, new request tag, ordinal and start sample, and `mode`.
  /// Returns the voice identity. Audio thread only.
  uint32_t retriggerVoice(ActiveClip& voice, VoiceMode mode, StartRequestTag tag, bool crossfade);

  /// Length in frames of the stop fade a stopping voice follows; zero for a natural end whose
  /// fade-out is already complete. Audio thread only.
  int64_t stopFadeSamples(const ActiveClip& clip) const noexcept;

  /// Gain of a transition's outgoing ramp `frame` output frames after its onset.
  float transitionFadeOutGain(const ActiveClip& clip, int64_t frame) const noexcept;

  /// Consume an operator stop for one voice. A transition ramp, outgoing or incoming, is taken over
  /// at the gain it has reached. Audio thread only.
  void stopVoice(ActiveClip& clip) noexcept;

  /// Retire a voice: remove it and post its ClipStopped event. Audio thread only.
  void retireVoice(const ActiveClip& voice);

  /// Remove a specific voice instance from active list (audio thread only)
  /// @param voiceId Specific voice instance to remove
  void removeActiveVoice(uint32_t voiceId);

  /// Advance a voice past the end of its playback window: enter the next
  /// segment or loop pass (posting ClipLooped for a loop), or begin the natural
  /// ending fade. Audio thread only.
  PlaybackBoundaryAction handlePlaybackBoundary(ActiveClip& clip, bool loopEnabled) noexcept;

  /// Begin a voice's natural end: its program finished by itself (at a window end, or at a
  /// resume held at or past the end of a program that does not loop). Starts the natural-end
  /// fade and records the end, so a scheduled start that follows the voice fires there. Every
  /// natural end goes through here. Audio thread only.
  void beginNaturalEnd(ActiveClip& clip) noexcept;

  /// Post a POD transport event to the control-thread ring (audio thread only).
  /// Every attempt advances cumulative telemetry before the capacity check.
  void postTransportEvent(const TransportEvent& event) noexcept;

  /// Build and post one voice- or handle-scoped transport event (audio thread
  /// only). Zero requestTag/voiceId mark events that carry no start identity.
  void postVoiceEvent(TransportEventType type, ClipHandle handle, StartRequestTag requestTag,
                      uint32_t voiceId, TransportPosition position) noexcept;

  /// Post a ClipPaused or ClipResumed event carrying the voice's held source frame (audio thread
  /// only).
  void postHoldEvent(TransportEventType type, const ActiveClip& clip) noexcept;

  /// Advance a voice's pause ramp by the output frames it rendered, posting ClipPaused when a
  /// non-stopping voice reaches silence (audio thread only).
  void advancePauseRamp(ActiveClip& clip, size_t frames) noexcept;

  /// Consume Resume for one held, non-stopping voice: end it as a natural end when it is held at
  /// or past the end of a program that does not loop, otherwise ramp it back up, posting
  /// ClipResumed when it was silent (audio thread only).
  void resumeVoice(ActiveClip& clip) noexcept;

  /// Queue a Pause or Resume command after the published-snapshot admission checks.
  SessionGraphError postHoldCommand(ClipHandle handle, TransportCommand::Type type);

  /// Report one streamed-page miss: legacy underrun event carrying the classified payload, plus
  /// the cumulative realtime telemetry counter. Audio thread only.
  void reportPageMiss(const ActiveClip& clip, int64_t sourceFrame,
                      uint32_t concealedFrames) noexcept;

  /// Publish callback delivery counters through a coherent atomic seqlock.
  void publishCallbackTelemetry() noexcept;

  /// Publish the block's realtime telemetry snapshot at transport position `newSample`.
  void publishRealtimeTelemetry(int64_t newSample) noexcept;

  // Clip levels (see ClipLevelTelemetry). Audio thread only. Callers of everything but
  // applyClipLevelTargets() first check that a selection exists, so a callback with levels off
  // runs none of it.

  /// Replace the selection and start a fresh window.
  void applyClipLevelTargets(const TransportCommand& command) noexcept;
  /// Start the callback's RMS window.
  void beginClipLevelBlock() noexcept;
  /// Accumulate one rendered span from the voice lanes, which are read and never written.
  void measureClipLevels(size_t numFrames) noexcept;
  /// Extend the peak window by the callback's frames.
  void finishClipLevelBlock(size_t numFrames) noexcept;
  /// Write the pending snapshot's clip levels; `newSample` is the callback's end position.
  void writeClipLevelTelemetry(int64_t newSample) noexcept;
  /// Start a fresh peak window after a successful enqueue.
  void rearmClipLevelWindow() noexcept;

  /// The live voice with this identity and start ordinal (a retrigger in place changes the
  /// ordinal), or null. Audio thread only.
  const ActiveClip* findVoice(uint32_t voiceId, uint64_t startOrdinal) const noexcept;

  /// Retain one tagged start outcome and publish a coherent fixed snapshot.
  void publishStartSettlement(StartRequestTag requestTag, ClipHandle handle, uint32_t voiceId,
                              TransportPosition position, StartSettlementOutcome outcome) noexcept;

  /// Calculate fade gain based on curve type
  /// @param normalizedPosition Position in fade (0.0 to 1.0)
  /// @param curve Fade curve type
  /// @return Gain value (0.0 to 1.0)
  float calculateFadeGain(float normalizedPosition, FadeCurve curve) const;

  /// Publish a coherent per-handle aggregate of all surviving voices.
  /// Audio-thread only; fixed work bounded by the configured 32-voice ceiling.
  void publishVoiceSnapshot() noexcept;

  /// Capture canonical routing metering from the completed routing render.
  void collectRoutingMeters(uint32_t numFrames) noexcept;
  void markRoutingMetersUnmeasured() noexcept;
  void rearmRoutingMeterWindow() noexcept;
  void markLogicalGroupOutputUnmeasured() noexcept;
  static void mergeAudioMeter(AudioMeter& accumulated, const AudioMeter& current) noexcept;
  /// Copy the populated region of a group-output snapshot into the pending
  /// canonical frame, merging lanes that both windows measured when asked.
  void copyGroupOutputMeterRegion(const GroupOutputMeterSnapshot& source,
                                  bool mergeMeasuredLanes) noexcept;

  uint32_t acquireCommandNode() noexcept;
  SessionGraphError publishCommandNode(uint32_t index) noexcept;
  void cancelCommandNode(uint32_t index) noexcept;
  void detachPendingCommands() noexcept;
  SessionGraphError postCommand(const TransportCommand& command);
  static void incrementIngressCounter(std::atomic<uint64_t>& counter) noexcept;
  class CommandReservation {
  public:
    CommandReservation(TransportController& owner, uint32_t index) noexcept
        : m_owner(owner), m_index(index) {}
    ~CommandReservation() {
      if (m_armed) {
        if (m_preparing)
          incrementIngressCounter(m_owner.m_ingressPreparationRejected);
        m_owner.cancelCommandNode(m_index);
      }
    }
    CommandReservation(const CommandReservation&) = delete;
    CommandReservation& operator=(const CommandReservation&) = delete;
    SessionGraphError publish() noexcept {
      const auto result = m_owner.publishCommandNode(m_index);
      // Publication may already have been consumed and recycled. Only local
      // guard state may be touched after the successful CAS.
      m_preparing = false;
      if (result == SessionGraphError::OK)
        m_armed = false;
      return result;
    }

  private:
    TransportController& m_owner;
    uint32_t m_index;
    bool m_armed{true};
    bool m_preparing{true};
  };

  // Configuration
  core::SessionGraph* m_sessionGraph;
  TransportConfig m_config; // construction config; outputChannels is the initial count only
  uint32_t m_sampleRate;
  // Planar buffers processAudio() requires; changed by setOutputChannelCount().
  std::atomic<uint32_t> m_outputChannels;
  // Render and setOutputChannelCount() exclude each other without waiting: each raises its own
  // flag, then backs off if it sees the other's. Sequentially consistent on both sides.
  std::atomic<bool> m_renderActive{false};
  std::atomic<bool> m_outputReconfiguring{false};
  ITransportCallback* m_callback; // User-provided callback

  // Lock-free command queue (UI → Audio thread)
  static constexpr size_t MAX_COMMANDS = 255;
  struct CommandNode {
    TransportCommand command{};
    std::atomic<uint8_t> ownership{0}; // 0 Free, 1 Owned
    uint32_t next{UINT32_MAX};
  };
  std::array<CommandNode, MAX_COMMANDS> m_commandNodes;
  std::atomic<uint32_t> m_pendingCommandHead{UINT32_MAX};
  std::array<uint32_t, MAX_COMMANDS> m_commandScratch{};
  size_t m_detachedCommandCount{0};
  std::atomic<uint64_t> m_ingressAttempted{0};
  std::atomic<uint64_t> m_ingressAdmitted{0};
  std::atomic<uint64_t> m_ingressSlotUnavailable{0};
  std::atomic<uint64_t> m_ingressPublicationContention{0};
  std::atomic<uint64_t> m_ingressPreparationRejected{0};
  std::atomic<uint64_t> m_ingressProcessed{0};
  // Private deterministic interleaving seam, configured only by the test
  // friend before producer threads start. Never called by the audio consumer.
  using CommandPublicationTestHook = void (*)(void*, uint32_t, uint32_t, bool) noexcept;
  CommandPublicationTestHook m_commandPublicationTestHook{nullptr};
  void* m_commandPublicationTestState{nullptr};

  // Active clips (audio thread only, no locks needed).
  static constexpr size_t MAX_ACTIVE_CLIPS = 32;
  std::array<ActiveClip, MAX_ACTIVE_CLIPS> m_activeClips;
  size_t m_activeClipCount{0};

  struct PendingStartReservation {
    StreamingClipSource* source{nullptr};
    StreamingClipSource::PrimeReservation prime{};
    int64_t primedStart{0}; // first primed page start (consumption marker)
  };
  std::array<PendingStartReservation, MAX_ACTIVE_CLIPS> m_pendingStartReservations{};
  size_t m_pendingStartReservationCount{0};

  struct PendingSeekReservation {
    ClipHandle handle{0};
    StreamingClipSource* source{nullptr};
    StreamingClipSource::PrimeReservation prime{};
    int64_t primedStart{0}; // first primed page start (consumption marker)
  };
  std::array<PendingSeekReservation, MAX_ACTIVE_CLIPS> m_pendingSeekReservations{};
  size_t m_pendingSeekReservationCount{0};

  // Atomic seqlock publication. Every payload field is atomic, so a reader that
  // overlaps publication can retry without a C++ data race; the RT writer never
  // waits, locks, or allocates.
  struct AtomicActiveVoiceSnapshotEntry {
    std::atomic<ClipHandle> handle{0};
    std::atomic<uint32_t> activeVoiceCount{0};
    std::atomic<uint32_t> newestVoiceId{0};
    std::atomic<StartRequestTag> newestStartRequestTag{0};
    std::atomic<uint8_t> state{static_cast<uint8_t>(PlaybackState::Stopped)};
    std::atomic<uint8_t> newestVoiceStopping{0};
    std::atomic<uint8_t> newestVoiceLoopEnabled{0};
    std::atomic<int64_t> newestStartSample{0};
    std::atomic<int64_t> newestTrimInSamples{0};
    std::atomic<int64_t> newestTrimOutSamples{0};
    std::atomic<int64_t> newestPositionSamples{0};
    std::atomic<uint64_t> newestPositionSecondsBits{0};
    std::atomic<uint64_t> newestPositionBeatsBits{0};
  };
  struct AtomicActiveVoiceSnapshot {
    std::atomic<uint64_t> revision{0};
    std::atomic<uint64_t> publicationSequence{0};
    std::atomic<uint32_t> entryCount{0};
    std::atomic<uint32_t> totalActiveVoiceCount{0};
    std::array<AtomicActiveVoiceSnapshotEntry, kActiveVoiceSnapshotCapacity> entries{};
  };
  AtomicActiveVoiceSnapshot m_publishedVoiceSnapshot{};
  ActiveVoiceSnapshot m_voiceSnapshotScratch{};
  std::array<bool, kActiveVoiceSnapshotCapacity> m_voiceSnapshotHasNewest{};
  std::array<uint64_t, kActiveVoiceSnapshotCapacity> m_voiceSnapshotNewestStartOrdinal{};
  uint64_t m_voiceSnapshotRevision{0};
  uint64_t m_voiceSnapshotSequence{0};

  struct AtomicStartSettlementRecord {
    std::atomic<uint64_t> sequence{0};
    std::atomic<StartRequestTag> requestTag{0};
    std::atomic<ClipHandle> handle{0};
    std::atomic<uint32_t> voiceId{0};
    std::atomic<int64_t> positionSamples{0};
    std::atomic<uint64_t> positionSecondsBits{0};
    std::atomic<uint64_t> positionBeatsBits{0};
    std::atomic<uint8_t> outcome{static_cast<uint8_t>(StartSettlementOutcome::Started)};
  };
  struct AtomicStartSettlementSnapshot {
    std::atomic<uint64_t> revision{0};
    std::atomic<uint32_t> schemaVersion{kStartSettlementSnapshotSchemaVersion};
    std::atomic<uint32_t> entryCount{0};
    std::atomic<uint8_t> sequenceExhausted{0};
    std::array<std::atomic<uint8_t>, 7> reserved{};
    std::atomic<uint64_t> oldestSequence{0};
    std::atomic<uint64_t> latestSequence{0};
    std::atomic<uint64_t> overwrittenCount{0};
    std::array<AtomicStartSettlementRecord, kStartSettlementSnapshotCapacity> entries{};
  };
  AtomicStartSettlementSnapshot m_publishedStartSettlements{};
  StartSettlementSnapshot m_startSettlementScratch{};
  uint64_t m_startSettlementRevision{0};
  uint64_t m_startSettlementSequence{0};
  bool m_startSettlementSequenceExhausted{false};

  // Scheduled starts. Each pending entry holds its ScheduledStart command node (owned, so no
  // producer reuses it) with the prepared start context, source lifetime and streaming prime,
  // until it fires or is dropped. Audio thread only; ordered by consumption.
  struct PendingScheduledStart {
    uint32_t nodeIndex{UINT32_MAX};
    StartRequestTag requestTag{0};
    ClipHandle handle{0};
    RoutingGroupIndex routingGroup{0};
    bool afterVoice{false};
    uint32_t sourceVoiceId{0};      // afterVoice: the source voice, bound at consumption
    uint64_t sourceStartOrdinal{0}; // afterVoice: its start ordinal (a retrigger changes it)
    int64_t transportSample{0};     // !afterVoice
    bool transition{false};
    uint32_t outgoingVoiceId{0};      // transition: the voice to fade
    uint64_t outgoingStartOrdinal{0}; // transition: its start ordinal (a retrigger changes it)
  };
  std::array<PendingScheduledStart, kMaxScheduledStarts> m_scheduledStarts{};
  size_t m_scheduledStartCount{0};
  // Tags of published and pending ScheduledStart commands, zero for a free slot: the control
  // thread claims a slot before publishing (refusing a full table or a tag already pending) and
  // the audio thread frees it when the schedule fires or settles. cancelScheduledStart() reads it.
  std::array<std::atomic<StartRequestTag>, kMaxScheduledStarts> m_scheduledStartTags{};
  // Control threads only: makes the pending-tag check and the slot claim one step. Innermost lock.
  std::mutex m_scheduledStartTagMutex;
  /// Remove pending entry `index`, keeping the order of the rest.
  PendingScheduledStart takeScheduledStart(size_t index) noexcept;
  /// Free the tag slot of a schedule that fired or settled.
  void releaseScheduledStartTag(StartRequestTag requestTag) noexcept;
  /// Settle a scheduled start that does not fire: release its prime and tag, publish the
  /// settlement and post onScheduledStartDropped (onActiveClipLimitReached for a full pool).
  void reportScheduledStartDropped(const TransportCommand& command,
                                   StartSettlementOutcome outcome) noexcept;
  // Voices whose program ended by itself since the last resolveScheduledStarts(): a voice can
  // be retired in the same span, so the end is recorded where it is decided. Audio thread only.
  struct NaturalEnd {
    uint32_t voiceId{0};
    uint64_t startOrdinal{0};
  };
  std::array<NaturalEnd, MAX_ACTIVE_CLIPS> m_naturalEnds{};
  size_t m_naturalEndCount{0};
  // Multi-voice management (configurable voice cap for resource
  // protection). Default 8, hard ceiling 32; hosts typically set 2/4/8/16.
  static constexpr uint32_t VOICE_CAP_HARD_MAX = 32;
  static constexpr uint32_t DEFAULT_MAX_VOICES_PER_CLIP = 8;
  std::atomic<uint32_t> m_maxVoicesPerClip{DEFAULT_MAX_VOICES_PER_CLIP};
  uint32_t m_nextVoiceId{1}; // Incrementing voice ID counter (0 = invalid)
  // Chronological serial-number arithmetic. Unsigned wrap is intentional.
  // The bounded live set is rebased before any pair can be separated by 2^63,
  // keeping comparisons unambiguous for the controller lifetime.
  uint64_t m_nextVoiceStartOrdinal{0};
  std::array<uint64_t, MAX_ACTIVE_CLIPS> m_voiceStartOrdinalScratch{};

  // Transport position (audio thread writes, UI thread reads)
  std::atomic<int64_t> m_currentSample{0};

  // Session tempo cache. SessionGraph::tempo() is a plain double
  // mutated on the control thread, but getCurrentPosition() derives beats on
  // the audio thread (event position stamps) and on arbitrary query threads —
  // so the live value is published through this atomic instead of read from
  // the graph directly. Seeded in the constructor, refreshed on every
  // processCallbacks() pump (control thread).
  std::atomic<double> m_tempoBpm{120.0};

  // Lock-free event queue (Audio → UI thread)
  // SPSC ring buffer: Audio thread writes, UI thread reads - no contention
  // Power of 2 size for efficient modulo via bitwise AND. Payload is the POD
  // TransportEvent (no std::function on the audio thread).
  static constexpr size_t CALLBACK_QUEUE_SIZE = 256;
  std::array<TransportEvent, CALLBACK_QUEUE_SIZE> m_eventRing{};
  std::atomic<size_t> m_callbackWriteIndex{0};
  std::atomic<size_t> m_callbackReadIndex{0};

  // Lifetime-cumulative callback-delivery telemetry. The audio thread is the
  // only writer; arbitrary non-RT readers obtain a coherent value copy through
  // the atomic revision.
  struct AtomicCallbackTelemetry {
    std::atomic<uint64_t> revision{0};
    std::atomic<uint64_t> lastAttemptedSequence{0};
    std::atomic<uint64_t> lastPostedSequence{0};
    std::atomic<uint64_t> cumulativeDroppedCount{0};
    std::atomic<uint64_t> lastDroppedSequence{0};
    std::atomic<uint64_t> activeVoiceSnapshotSequence{0};
  };
  AtomicCallbackTelemetry m_publishedCallbackTelemetry{};
  uint64_t m_callbackTelemetryRevision{0};
  uint64_t m_callbackAttemptedSequence{0};
  uint64_t m_callbackPostedSequence{0};
  uint64_t m_callbackDroppedCount{0};
  uint64_t m_callbackLastDroppedSequence{0};

  // Default clip-gain smoothing time. 5ms is a broadcast-console
  // norm (fader smoothing is often ~10ms); short enough to feel
  // immediate, long enough to kill zipper noise on drags.
  static constexpr float CLIP_GAIN_SMOOTHING_MS = 5.0f;
  float m_clipGainRampIncrement{0.0f}; // Per-sample linear ramp step (from the above)
  // Centre pan-law gain of a mono source, from panGains(0, 1); applied to a mono source on a
  // one-lane group when TransportConfig::monoSingleLaneCentreGain is set.
  float m_monoSingleLaneGain{1.0f};

  // Fade parameters
  static constexpr float FADE_OUT_DURATION_MS = 10.0f;
  static constexpr float RESTART_CROSSFADE_DURATION_MS =
      5.0f;                         // Broadcast-safe restart crossfade (5ms)
  size_t m_fadeOutSamples;          // Calculated from sample rate
  size_t m_restartCrossfadeSamples; // Calculated from sample rate

  // Click-free concealment of a streamed page miss: resident frames fade out, and the voice fades
  // back in, over this many frames along an equal-power curve (table built once at construction).
  static constexpr size_t kConcealmentFadeFrames = 64;
  std::array<float, kConcealmentFadeFrames + 1> m_concealmentFade{};
  uint64_t m_pageMissCount{0}; // streamed-page misses since construction; audio thread only
  // Pause and resume declick: a raised-cosine table of m_pauseRampFrames + 1 entries built once
  // at construction (entry 0 silent, last entry unity).
  int64_t m_pauseRampFrames{1};
  std::vector<float> m_pauseRamp;

  void releasePendingStartReservations() noexcept;
  void releasePendingSeekReservations() noexcept;

  // Routing matrix for final mix (audio thread processes, UI thread configures)

  // Audio-thread-owned routing-meter scratch. The pending canonical frame is
  // m_realtimeTelemetrySnapshot.routing_meters itself.
  GroupOutputMeterSnapshot m_groupOutputMeterScratch{};
  bool m_routingMeterAccumulatorValid{false};
  // Bounds of the accumulator's group-output region that may hold non-default
  // frames; everything beyond them is default-initialized. Audio thread only.
  RoutingGroupIndex m_meterGroupHigh{0};
  std::array<uint16_t, kRoutingControlMaxGroups> m_meterLaneHigh{};
  RealtimeTelemetrySnapshot m_realtimeTelemetrySnapshot{};
  // Group and output meter counts last written into the snapshot, so a
  // shrink resets exactly the entries it leaves behind. Audio thread only.
  uint8_t m_snapshotGroupHigh{0};
  uint8_t m_snapshotOutputHigh{0};
  // Clip level selection and its accumulators. Audio thread only.
  static_assert(kClipLevelMaxLanes >= ClipSourceRegistry::Entry::MAX_FILE_CHANNELS,
                "a reading must hold every lane a voice can have");
  struct ClipLevelAccumulator {
    std::array<float, kClipLevelMaxLanes> windowPeak{};       // linear, since the last enqueue
    std::array<double, kClipLevelMaxLanes> blockSumSquares{}; // this callback
    uint8_t clippedLaneMask{0};
    uint8_t laneCount{0};
    bool activeInWindow{false};
  };
  std::array<ClipHandle, kClipLevelMaxTargets> m_clipLevelTargets{};
  uint32_t m_clipLevelTargetCount{0};
  std::array<ClipLevelAccumulator, kClipLevelMaxTargets> m_clipLevelAccumulators{};
  uint32_t m_clipLevelBlockFrames{0};
  uint64_t m_clipLevelPeakWindowFrames{0};
  // Clock reference handed from processAudioWithTimeReference() to the next
  // processAudio() body; consumed (reset to unavailable) by every render call
  // so the reference-less entry point always reports unavailable. Audio thread only.
  TransportTimeReference m_pendingTimeReference{};
  void consumeTimeReference(size_t numFrames) noexcept;
  // Concrete type: the transport publishes its voice lanes through the internal
  // RoutingMatrix::setTransportChannelRoute(), which is not on IRoutingMatrix.
  std::unique_ptr<RoutingMatrix> m_routingMatrix;
  static constexpr size_t MAX_LOGICAL_GROUPS = 32;
  // Group widths last accepted by setGroupOutputBus(). They gate clip
  // admission (a clip may not be wider than its group's bus) and nothing else:
  // rendering and getGroupOutputBus() read the routing matrix's own group
  // geometry, which hosts may also change through getRoutingMatrix().
  std::array<std::atomic<uint16_t>, MAX_LOGICAL_GROUPS> m_groupOutputWidths{};

  // Fixed-capacity audio-thread → message-thread telemetry bridge.
  RealtimeTelemetry m_realtimeTelemetry{};

  // Control-side clip-source registry and its streaming-worker lifetime.
  ClipSourceRegistry m_sourceRegistry;

  // Per-voice interleaved decode buffers.
  std::vector<std::vector<float>> m_clipReadBuffers;

  // Preallocated planar routing lanes:
  // [voice slot * maxSourceChannels + source channel][frame].
  std::vector<std::vector<float>> m_clipChannelBuffers;
  std::vector<float*> m_clipChannelPointers;

  // StereoPairs compatibility downmix.
  float applyDownmixLeft(const float* src, size_t frame, size_t numCh) const;
  float applyDownmixRight(const float* src, size_t frame, size_t numCh) const;
};

} // namespace orpheus
