// SPDX-License-Identifier: MIT
#include "transport_controller.h"
#include "../common/pinned_math.h"
#include "../common/realtime_counter.h"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <orpheus/session_graph.h> // For SessionGraph

// MSVC and some platforms don't define M_PI_2 by default
#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923
#endif

namespace orpheus {

namespace {

/// Marks a render call in progress for the lifetime of the scope; setOutputChannelCount()
/// refuses while it is set. Sequentially consistent, paired with m_outputReconfiguring.
class RenderActiveScope {
public:
  explicit RenderActiveScope(std::atomic<bool>& active) noexcept : m_active(active) {
    m_active.store(true);
  }
  ~RenderActiveScope() {
    m_active.store(false);
  }
  RenderActiveScope(const RenderActiveScope&) = delete;
  RenderActiveScope& operator=(const RenderActiveScope&) = delete;

private:
  std::atomic<bool>& m_active;
};

uint64_t incrementSaturated(uint64_t value) noexcept {
  return value == std::numeric_limits<uint64_t>::max() ? value : value + 1;
}

bool isLaterStartOrdinal(uint64_t candidate, uint64_t reference) noexcept {
  const uint64_t delta = candidate - reference;
  return delta != 0 && delta < (uint64_t{1} << 63);
}
/// Forget a stop fade and what it took over: the voice plays at full envelope level.
void resetStopFade(ActiveClip& clip) noexcept {
  clip.isStopping = false;
  clip.isNaturalEnding = false;
  clip.stopFadeStartGain = 1.0f;
  clip.stopFadeLimitFrames = std::numeric_limits<int64_t>::max();
  clip.transitionFadingOut = false;
  clip.fadeEndsAtProgramEnd = false;
}

/// Begin a fade-out of `fadeFrames`. A voice still waiting for its play delay has nothing to fade:
/// its fade is complete at once.
void beginFadeOut(ActiveClip& clip, int64_t fadeFrames) noexcept {
  const bool wasWaitingForDelay = clip.playDelayFramesRemaining > 0;
  clip.isStopping = true;
  clip.isNaturalEnding = false;
  clip.playDelayFramesRemaining = 0;
  clip.stopFadeFramesElapsed = wasWaitingForDelay ? std::max<int64_t>(fadeFrames, 0) : 0;
}

int64_t windowStartAt(const ActiveClip& clip, uint32_t segmentIndex) noexcept {
  return clip.segmentCount == 0 ? clip.trimInSamples : clip.segments[segmentIndex].startSample;
}

int64_t windowEndAt(const ActiveClip& clip, uint32_t segmentIndex) noexcept {
  return clip.segmentCount == 0 ? clip.trimOutSamples : clip.segments[segmentIndex].endSample;
}

int64_t playbackWindowStart(const ActiveClip& clip) noexcept {
  return windowStartAt(clip, clip.segmentIndex);
}

int64_t playbackWindowEnd(const ActiveClip& clip) noexcept {
  return windowEndAt(clip, clip.segmentIndex);
}

void resetSegmentCursor(ActiveClip& clip) noexcept {
  clip.segmentIndex = 0;
  clip.segmentRepeatsRemaining = clip.segmentCount == 0 ? 0 : clip.segments[0].repeatCount;
}

/// Step a program cursor (segment index and repeats left) past its current window.
PlaybackBoundaryAction advanceProgramCursor(const ActiveClip& clip, uint32_t& segmentIndex,
                                            uint32_t& repeatsRemaining, bool loopEnabled) noexcept {
  if (clip.segmentCount != 0) {
    if (repeatsRemaining > 1) {
      --repeatsRemaining;
      return PlaybackBoundaryAction::Advanced;
    }
    if (segmentIndex + 1 < clip.segmentCount) {
      ++segmentIndex;
      repeatsRemaining = clip.segments[segmentIndex].repeatCount;
      return PlaybackBoundaryAction::Advanced;
    }
    if (!loopEnabled)
      return PlaybackBoundaryAction::Ended;
    segmentIndex = 0;
    repeatsRemaining = clip.segments[0].repeatCount;
    return PlaybackBoundaryAction::Looped;
  }
  return loopEnabled ? PlaybackBoundaryAction::Looped : PlaybackBoundaryAction::Ended;
}

PlaybackBoundaryAction advancePlaybackWindow(ActiveClip& clip, bool loopEnabled) noexcept {
  return advanceProgramCursor(clip, clip.segmentIndex, clip.segmentRepeatsRemaining, loopEnabled);
}

/// Output frames into a span of `frames` at which a playing voice's program ends by itself, or
/// -1 when it does not end in the span (or the voice is pausing, paused or stopping). Repeats
/// the cursor arithmetic of TransportController::renderSpan() step for step: the same play-delay
/// consumption, window clamps, boundary steps, segment lengths and additions. A span cut at the
/// result therefore leaves the cursor exactly at the program end, where the end-of-span voice
/// update ends the voice.
int64_t outputFramesToProgramEnd(const ActiveClip& clip, size_t frames) noexcept {
  if (clip.isStopping || clip.pauseHold) {
    return -1;
  }
  const bool loopEnabled = clip.loopEnabled;
  const double playbackRate = clip.playbackRate;
  uint32_t segmentIndex = clip.segmentIndex;
  uint32_t repeatsRemaining = clip.segmentRepeatsRemaining;
  double position = clip.sourcePosition;
  size_t outputFrame = clip.playDelayFramesRemaining > 0
                           ? static_cast<size_t>(std::min<int64_t>(clip.playDelayFramesRemaining,
                                                                   static_cast<int64_t>(frames)))
                           : 0;
  while (outputFrame < frames) {
    int64_t windowStart = windowStartAt(clip, segmentIndex);
    int64_t windowEnd = windowEndAt(clip, segmentIndex);
    if (position < static_cast<double>(windowStart)) {
      position = static_cast<double>(windowStart);
    }
    if (position >= static_cast<double>(windowEnd)) {
      if (advanceProgramCursor(clip, segmentIndex, repeatsRemaining, loopEnabled) ==
          PlaybackBoundaryAction::Ended) {
        return static_cast<int64_t>(outputFrame);
      }
      windowStart = windowStartAt(clip, segmentIndex);
      windowEnd = windowEndAt(clip, segmentIndex);
      position = static_cast<double>(windowStart);
    }
    const double sourceFramesToOut = static_cast<double>(windowEnd) - position;
    const size_t segmentFrames =
        std::min(frames - outputFrame,
                 static_cast<size_t>(std::max(1.0, std::ceil(sourceFramesToOut / playbackRate))));
    position += playbackRate * static_cast<double>(segmentFrames);
    outputFrame += segmentFrames;
  }
  if (static_cast<int64_t>(std::floor(position)) >= windowEndAt(clip, segmentIndex) &&
      advanceProgramCursor(clip, segmentIndex, repeatsRemaining, loopEnabled) ==
          PlaybackBoundaryAction::Ended) {
    return static_cast<int64_t>(frames);
  }
  return -1;
}

/// Next window start advancePlaybackWindow would select, without mutating; -1 when the
/// program ends at the current window.
int64_t nextPlaybackWindowStart(const ActiveClip& clip, bool loopEnabled) noexcept {
  if (clip.segmentCount != 0) {
    if (clip.segmentRepeatsRemaining > 1)
      return clip.segments[clip.segmentIndex].startSample;
    if (clip.segmentIndex + 1 < clip.segmentCount)
      return clip.segments[clip.segmentIndex + 1].startSample;
    return loopEnabled ? clip.segments[0].startSample : -1;
  }
  return loopEnabled ? clip.trimInSamples : -1;
}

/// True when a paused voice has reached silence: it renders nothing until it resumes.
bool voiceHeldSilent(const ActiveClip& clip) noexcept {
  return clip.pauseHold && clip.pauseRampIndex == 0;
}

/// True when the voice's program ends at its current window: no loop and no next segment.
bool programEndsAtWindowEnd(const ActiveClip& clip) noexcept {
  return nextPlaybackWindowStart(clip, clip.loopEnabled) < 0;
}

/// De-click of a fade that is cut by the end of its voice's program: a linear ramp, in output
/// frames, that is silent at the end. It is the default tail of a natural end moved inside the
/// program, and it is no longer than the fade or the window it lies in, so it begins at unity.
struct ProgramEndFade {
  double framesToEnd{0.0};
  double rampFrames{0.0}; ///< Zero: the fade ends first, or the clip's own fade-out is at work

  float gainAt(size_t frame) const noexcept {
    if (rampFrames <= 0.0) {
      return 1.0f;
    }
    const double framesLeft = framesToEnd - static_cast<double>(frame);
    return static_cast<float>(std::clamp(framesLeft / rampFrames, 0.0, 1.0));
  }
};

ProgramEndFade programEndFade(const ActiveClip& clip, int64_t fadeFrames,
                              size_t declickFrames) noexcept {
  if (!clip.fadeEndsAtProgramEnd || clip.fadeOutSamples > 0 || !programEndsAtWindowEnd(clip)) {
    return {};
  }
  const auto windowEnd = static_cast<double>(playbackWindowEnd(clip));
  const double framesToEnd = (windowEnd - clip.sourcePosition) / clip.playbackRate;
  const double fadeToEnd = static_cast<double>(clip.stopFadeFramesElapsed) + framesToEnd;
  if (fadeToEnd >= static_cast<double>(fadeFrames)) {
    return {};
  }
  const double windowFrames =
      (windowEnd - static_cast<double>(playbackWindowStart(clip))) / clip.playbackRate;
  return {framesToEnd, std::min({static_cast<double>(declickFrames), fadeToEnd, windowFrames})};
}

struct VoiceProgram {
  int64_t windowEnd;
  int64_t jumpTarget;
};

/// True when the voice's program continues at its window end: a looping clip returns to its loop
/// start and a segment program advances to its next window. A stop fade does not change that, so
/// a looping voice keeps wrapping while it fades out and the fade stays inside the loop. A voice
/// that has reached the end of its program never continues: its tail is silent past trim-out,
/// even if looping is switched on while it plays or Stop All restarts its fade.
bool voiceWrapsAtWindowEnd(const ActiveClip& clip, bool loopEnabled) noexcept {
  return (loopEnabled || clip.segmentCount != 0) && !clip.endedNaturally;
}

/// True when the voice's render loop must stop at its window end and hand over to
/// handlePlaybackBoundary. A playing voice always does, also for the end of a program that does
/// not loop. A stopping or pausing voice only does when its program has a next window: the last
/// window of a program without looping has nothing to wrap to, so the fade or the pause ramp
/// reads through it, and a pause near the end of the program holds instead of ending.
bool voiceReadsToWindowEnd(const ActiveClip& clip, bool loopEnabled) noexcept {
  return !(clip.isStopping || clip.pauseHold) || clip.fadeEndsAtProgramEnd ||
         (voiceWrapsAtWindowEnd(clip, loopEnabled) &&
          nextPlaybackWindowStart(clip, loopEnabled) >= 0);
}

/// What a voice will read after its cursor. A voice whose program wraps reads up to its window
/// end and then from its jump target, whether it plays or fades out. Every other voice reads
/// linearly: the last window of a program that ends, an operator stop without looping, and the
/// default tail of a program without a fade-out, which reads past trim-out.
VoiceProgram voiceProgram(const ActiveClip& clip) noexcept {
  if (!voiceWrapsAtWindowEnd(clip, clip.loopEnabled))
    return {clip.fileLengthSamples, -1};
  const int64_t jumpTarget = nextPlaybackWindowStart(clip, clip.loopEnabled);
  if (jumpTarget < 0)
    return {clip.fileLengthSamples, -1};
  return {playbackWindowEnd(clip), jumpTarget};
}

/// Consumes the leading play-delay frames of a block, returning how many output frames the delay
/// covered.
size_t consumePlayDelay(ActiveClip& clip, size_t numFrames) noexcept {
  if (clip.playDelayFramesRemaining <= 0) {
    return 0;
  }
  const size_t delayedFrames = static_cast<size_t>(
      std::min<int64_t>(clip.playDelayFramesRemaining, static_cast<int64_t>(numFrames)));
  clip.playDelayFramesRemaining -= static_cast<int64_t>(delayedFrames);
  return delayedFrames;
}

/// Lanes a voice renders into its slot: one per file channel under the discrete policy (two for a
/// mono clip panned across its group), otherwise the stereo pair.
size_t voiceLaneCount(const ActiveClip& clip, const TransportConfig& config) noexcept {
  if (config.sourceChannelPolicy == SourceChannelPolicy::Discrete) {
    return clip.routingPansMonoToStereo ? 2 : clip.numChannels;
  }
  return std::min<size_t>(2, config.maxSourceChannels);
}

/// A linear level in the decibel scale the routing meters publish.
float clipLevelDb(float linear) noexcept {
  if (!std::isfinite(linear) || linear <= 0.0f) {
    return kAudioMeterSilenceDb;
  }
  const float db = 20.0f * std::log10(linear);
  return std::isfinite(db) ? db : kAudioMeterSilenceDb;
}

} // namespace

TransportPosition TransportController::positionAtSamples(int64_t samples) const {
  TransportPosition position{};
  position.samples = samples;
  position.seconds = static_cast<double>(samples) / static_cast<double>(m_sampleRate);
  const double tempo = m_tempoBpm.load(std::memory_order_relaxed);
  position.beats = position.seconds * tempo / 60.0;
  return position;
}

TransportPosition TransportController::getCurrentPosition() const {
  return positionAtSamples(m_currentSample.load(std::memory_order_relaxed));
}

void TransportController::processAudioWithTimeReference(
    float* const* outputs, size_t channels, size_t frames,
    const TransportTimeReference& reference) noexcept {
  m_pendingTimeReference = reference;
  processAudio(outputs, channels, frames);
}

void TransportController::consumeTimeReference(size_t numFrames) noexcept {
  const TransportTimeReference reference = m_pendingTimeReference;
  m_pendingTimeReference = TransportTimeReference{};
  // The pending snapshot carries the clock state between publications, so a
  // decimated or dropped publication cannot lose a discontinuity.
  RealtimeClockTelemetry& clock = m_realtimeTelemetrySnapshot.clock;
  clock.device_sample_position = reference.device_sample_position;
  clock.host_time_nanoseconds = reference.host_time_nanoseconds;
  clock.device_sample_position_valid = reference.device_sample_position != 0;
  clock.host_time_valid = reference.host_time_nanoseconds != 0;
  clock.block_frames =
      static_cast<uint32_t>(std::min<size_t>(numFrames, std::numeric_limits<uint32_t>::max()));
  if (reference.discontinuity) {
    clock.discontinuity_count = detail::saturatingIncrement(clock.discontinuity_count);
    clock.discontinuity_in_window = true;
  }
}

void TransportController::processAudio(float* const* outputBuffers, size_t numChannels,
                                       size_t numFrames) noexcept {
  // First, before any transport state is read or written: an output-count change in progress
  // makes this call no-touch, like a malformed shape below.
  const RenderActiveScope renderActive(m_renderActive);
  if (m_outputReconfiguring.load()) {
    m_pendingTimeReference = TransportTimeReference{};
    return;
  }
  consumeTimeReference(numFrames);
  const uint32_t outputChannels = m_outputChannels.load();
  if (outputBuffers == nullptr || numChannels != outputChannels ||
      numFrames > m_config.maxBlockFrames || outputChannels > kRoutingMaxOutputs) {
    return;
  }
  for (size_t channel = 0; channel < outputChannels; ++channel) {
    if (outputBuffers[channel] == nullptr) {
      return;
    }
  }

  // Commands apply at the block start. The block then renders as one span, or as several when a
  // scheduled start fires inside it: each span ends exactly on such a sample, and the start is
  // admitted between spans, after the earlier span has been mixed and its voices updated.
  m_naturalEndCount = 0;
  processCommands();
  resolveScheduledStarts();
  const bool publishTelemetry =
      m_realtimeTelemetry.beginRealtimeBlock(static_cast<uint32_t>(numFrames), m_sampleRate);
  if (m_clipLevelTargetCount != 0) {
    beginClipLevelBlock();
  }
  // A zero-frame block still renders its one (empty) span: it publishes an empty meter window.
  std::array<float*, kRoutingMaxOutputs> spanOutputs{};
  size_t renderedFrames = 0;
  do {
    const size_t spanFrames = nextScheduledSplit(numFrames - renderedFrames);
    for (size_t channel = 0; channel < outputChannels; ++channel) {
      spanOutputs[channel] = outputBuffers[channel] + renderedFrames;
    }
    renderSpan(spanOutputs.data(), spanFrames);
    resolveScheduledStarts();
    renderedFrames += spanFrames;
  } while (renderedFrames < numFrames);
  const int64_t newSample = m_currentSample.load(std::memory_order_relaxed);
  if (m_clipLevelTargetCount != 0) {
    finishClipLevelBlock(numFrames);
  }

  // Publish the post-render voice state for lock-free UI queries.
  publishVoiceSnapshot();
  // Callback loss becomes visible only after the voice state caused by every
  // attempted event in this block is published for reconciliation.
  publishCallbackTelemetry();
  if (publishTelemetry) {
    publishRealtimeTelemetry(newSample);
  }
}

void TransportController::renderSpan(float* const* outputBuffers, size_t numFrames) noexcept {
  static_assert(MAX_ACTIVE_CLIPS <= StreamingClipSource::kMaxVoiceDemands);
  std::array<StreamingClipSource*, MAX_ACTIVE_CLIPS> streamingSources{};
  size_t streamingSourceCount = 0;
  // Publish every active cursor before any read can retire a sibling's
  // current/look-ahead pages. Source snapshots are bounded and nonblocking.
  for (size_t index = 0; index < m_activeClipCount; ++index) {
    ActiveClip& clip = m_activeClips[index];
    StreamingClipSource* source = clip.streamingSource;
    if (source == nullptr) {
      continue;
    }
    if (std::find(streamingSources.begin(), streamingSources.begin() + streamingSourceCount,
                  source) == streamingSources.begin() + streamingSourceCount) {
      streamingSources[streamingSourceCount++] = source;
      source->beginVoiceDemands();
    }
    const VoiceProgram program = voiceProgram(clip);
    clip.streamingDemandIndex =
        source->addVoiceDemand(static_cast<int64_t>(std::floor(clip.sourcePosition)),
                               program.windowEnd, program.jumpTarget);
  }
  for (size_t index = 0; index < streamingSourceCount; ++index) {
    streamingSources[index]->publishVoiceDemands();
  }

  // addActiveClip() points every lane of an active voice slot at its sample
  // storage, including lanes beyond the voice's channel count, and the routing
  // matrix reads whichever of them carry a route. Clear all of them each block
  // so a reused slot never replays the last block a wider voice rendered.
  for (size_t voiceIndex = 0; voiceIndex < m_activeClipCount; ++voiceIndex) {
    const size_t laneBase = voiceIndex * m_config.maxSourceChannels;
    for (size_t lane = 0; lane < m_config.maxSourceChannels; ++lane) {
      std::memset(m_clipChannelBuffers[laneBase + lane].data(), 0, numFrames * sizeof(float));
    }
  }

  // Render each active voice into its preallocated routing lanes. Playback
  // delay is measured in output frames; playback rate advances the fractional
  // source cursor and uses linear interpolation without allocating or blocking.
  for (size_t voiceIndex = 0; voiceIndex < m_activeClipCount; ++voiceIndex) {
    ActiveClip& clip = m_activeClips[voiceIndex];
    if (!clip.source) {
      continue;
    }

    const int64_t fadeInSampleCount = clip.fadeInSamples;
    const int64_t fadeOutSampleCount = clip.fadeOutSamples;
    const FadeCurve fadeInCurveType = clip.fadeInCurve;
    const FadeCurve fadeOutCurveType = clip.fadeOutCurve;
    const FadeCurve operatorStopFadeCurve = clip.stopFadeOutCurve;
    const bool loopEnabled = clip.loopEnabled;
    const double playbackRate = clip.playbackRate;
    const bool muted = clip.muted;
    const float panLeft = clip.panLeftGain;
    const float panRight = clip.panRightGain;
    const float clipGainTarget = muted ? 0.0f : clip.gainLinear;
    const size_t numFileChannels = clip.numChannels;
    const bool dspActive = clip.dspProcessor.active();
    const size_t laneBase = voiceIndex * m_config.maxSourceChannels;
    // Keep rendering and lane routes on the same width decision for this block.
    // Stable voices do not republish their routes.
    const bool panMonoToStereo = shouldPanMonoToStereo(clip.routingGroup, clip.numChannels);
    // A mono source on a one-lane group does not pan; optionally it keeps the centre pan-law
    // level a wider group gives it, so widening or narrowing the group never steps its level.
    const bool monoLaneUsesCentreGain =
        m_config.monoSingleLaneCentreGain && numFileChannels == 1 && !panMonoToStereo;
    const float monoLaneGain = monoLaneUsesCentreGain ? m_monoSingleLaneGain : 1.0f;
    if (panMonoToStereo != clip.routingPansMonoToStereo) {
      configureVoiceRouting(voiceIndex, clip.routingGroup, clip.numChannels, panMonoToStereo);
    }
    // A held voice renders nothing: its lanes keep the block's zero fill and its cursor, delay
    // countdown and per-frame envelopes freeze. The routing reconcile above still runs, so a
    // re-route made while paused applies on resume.
    if (voiceHeldSilent(clip)) {
      continue;
    }
    float* const clipReadBuffer = m_clipReadBuffers[voiceIndex].data();
    const size_t clipReadBufferSize = m_clipReadBuffers[voiceIndex].size();

    size_t outputFrame = consumePlayDelay(clip, numFrames);

    while (outputFrame < numFrames) {
      int64_t activeWindowStart = playbackWindowStart(clip);
      int64_t activeWindowEnd = playbackWindowEnd(clip);
      if (clip.sourcePosition < static_cast<double>(activeWindowStart)) {
        clip.sourcePosition = static_cast<double>(activeWindowStart);
        clip.currentSample = activeWindowStart;
        clip.source->setDemand(activeWindowStart);
      }

      if (voiceReadsToWindowEnd(clip, loopEnabled) &&
          clip.sourcePosition >= static_cast<double>(activeWindowEnd)) {
        if (handlePlaybackBoundary(clip, loopEnabled) != PlaybackBoundaryAction::Ended) {
          activeWindowStart = playbackWindowStart(clip);
          activeWindowEnd = playbackWindowEnd(clip);
        }
      }

      const bool atProgramStart =
          clip.segmentCount == 0 ||
          (clip.segmentIndex == 0 && clip.segmentRepeatsRemaining == clip.segments[0].repeatCount);
      const bool atProgramEnd =
          clip.segmentCount == 0 ||
          (clip.segmentIndex + 1 == clip.segmentCount && clip.segmentRepeatsRemaining == 1);

      int64_t activeStopFadeSamples = 0;
      FadeCurve activeStopFadeCurve = operatorStopFadeCurve;
      if (clip.isStopping) {
        activeStopFadeSamples = stopFadeSamples(clip);
        if (clip.isNaturalEnding) {
          activeStopFadeCurve = fadeOutCurveType;
        }

        if (activeStopFadeSamples <= 0 || clip.stopFadeFramesElapsed >= activeStopFadeSamples) {
          clip.stopFadeFramesElapsed = std::max<int64_t>(activeStopFadeSamples, 0);
          break;
        }
      }

      size_t segmentFrames = numFrames - outputFrame;
      if (clip.isStopping) {
        segmentFrames = std::min(
            segmentFrames, static_cast<size_t>(activeStopFadeSamples - clip.stopFadeFramesElapsed));
      }
      if (voiceReadsToWindowEnd(clip, loopEnabled)) {
        const double sourceFramesToOut = static_cast<double>(activeWindowEnd) - clip.sourcePosition;
        const size_t outputFramesToOut =
            static_cast<size_t>(std::max(1.0, std::ceil(sourceFramesToOut / playbackRate)));
        segmentFrames = std::min(segmentFrames, outputFramesToOut);
      }
      if (clip.pauseHold) {
        // A pausing voice renders up to silence in this segment, then holds.
        segmentFrames = std::min(segmentFrames, static_cast<size_t>(clip.pauseRampIndex));
      }

      const int64_t readStart = static_cast<int64_t>(std::floor(clip.sourcePosition));
      const double lastSourcePosition =
          clip.sourcePosition + playbackRate * static_cast<double>(segmentFrames - 1);
      const size_t requestedInputFrames =
          static_cast<size_t>(std::floor(lastSourcePosition - static_cast<double>(readStart))) + 2;
      const size_t samplesNeeded = requestedInputFrames * numFileChannels;

      size_t framesRead = 0;
      bool readSucceeded = true;
      const VoiceProgram program = voiceProgram(clip);
      if (readStart < clip.fileLengthSamples && samplesNeeded <= clipReadBufferSize) {
        readSucceeded =
            clip.streamingSource
                ? clip.streamingSource->readForVoice(
                      clip.streamingDemandIndex, readStart, program.windowEnd, program.jumpTarget,
                      clipReadBuffer, requestedInputFrames, framesRead)
                : clip.source->read(readStart, clipReadBuffer, requestedInputFrames, framesRead);
      }

      const bool wasConcealing = clip.concealing;
      size_t renderableFrames = segmentFrames;
      if (!readSucceeded) {
        if (clip.streamingSource == nullptr) {
          framesRead = 0; // IClipSource contract: a miss reports no frames
        }
        // Output frames whose interpolation pair is resident still render, faded out below.
        const double residentFrames = static_cast<double>(framesRead) - 1.0 -
                                      (clip.sourcePosition - static_cast<double>(readStart));
        renderableFrames =
            framesRead < 2 || residentFrames <= 0.0
                ? 0
                : std::min(segmentFrames,
                           static_cast<size_t>(std::ceil(residentFrames / playbackRate)));
        const int64_t firstMissing = readStart + static_cast<int64_t>(framesRead);
        reportPageMiss(clip, firstMissing, static_cast<uint32_t>(segmentFrames - renderableFrames));
        clip.source->setDemand(firstMissing);
      }
      // The first resident frame after a gap fades in from silence, also in a block that
      // misses again later. A block that ends in a gap leaves the voice concealing.
      if (wasConcealing && renderableFrames > 0) {
        clip.concealFadeInRemaining = static_cast<int64_t>(kConcealmentFadeFrames);
      }
      clip.concealing = renderableFrames < segmentFrames;
      // Whether the frames across window end come from the voice's next window, for a playing
      // and for a fading voice alike.
      const bool wrapsAtWindowEnd =
          voiceWrapsAtWindowEnd(clip, loopEnabled) && voiceReadsToWindowEnd(clip, loopEnabled);
      std::array<float, 8> loopStartFrame{};
      bool hasLoopStartFrame = false;
      if (clip.segmentCount == 0 && wrapsAtWindowEnd &&
          readStart + static_cast<int64_t>(requestedInputFrames) > activeWindowEnd) {
        size_t loopStartFramesRead = 0;
        bool loopStartRead = false;
        if (clip.streamingSource) {
          // A one-frame auxiliary read: it moves neither this voice's demand nor the page
          // retirement that follows the real cursor.
          loopStartRead =
              clip.streamingSource->readResidentFrame(activeWindowStart, loopStartFrame.data());
          loopStartFramesRead = loopStartRead ? 1 : 0;
        } else {
          loopStartRead =
              clip.source->read(activeWindowStart, loopStartFrame.data(), 1, loopStartFramesRead);
        }
        hasLoopStartFrame = loopStartRead && loopStartFramesRead == 1;
        if (!hasLoopStartFrame) {
          if (!loopStartRead) {
            // Only the interpolation frame at the loop boundary missed; nothing is concealed.
            reportPageMiss(clip, activeWindowStart, 0);
          }
          clip.source->setDemand(activeWindowStart);
        }
      }
      const bool pauseRamping = clip.pauseHold || clip.pauseRampIndex < m_pauseRampFrames;
      const ProgramEndFade endFade = programEndFade(clip, activeStopFadeSamples, m_fadeOutSamples);

      for (size_t frame = 0; frame < segmentFrames; ++frame) {
        if (clip.gainCurrent < clipGainTarget) {
          clip.gainCurrent = std::min(clipGainTarget, clip.gainCurrent + clip.gainRampIncrement);
        } else if (clip.gainCurrent > clipGainTarget) {
          clip.gainCurrent = std::max(clipGainTarget, clip.gainCurrent - clip.gainRampIncrement);
        }

        float gain = clip.gainCurrent;
        if (clip.isRestarting && clip.restartFadeFramesRemaining > 0) {
          const int64_t fadeProgress =
              static_cast<int64_t>(m_restartCrossfadeSamples) - clip.restartFadeFramesRemaining;
          gain *= static_cast<float>(fadeProgress) / static_cast<float>(m_restartCrossfadeSamples);
          --clip.restartFadeFramesRemaining;
          if (clip.restartFadeFramesRemaining == 0) {
            clip.isRestarting = false;
          }
        }

        if (clip.isStopping) {
          const int64_t fadeFrame = clip.stopFadeFramesElapsed + static_cast<int64_t>(frame);
          if (clip.transitionFadingOut) {
            gain *= transitionFadeOutGain(clip, fadeFrame);
          } else {
            const float stopFadePosition = std::clamp(static_cast<float>(fadeFrame) /
                                                          static_cast<float>(activeStopFadeSamples),
                                                      0.0f, 1.0f);
            gain *= clip.stopFadeStartGain *
                    std::max(0.0f, 1.0f - calculateFadeGain(stopFadePosition, activeStopFadeCurve));
          }
          gain *= endFade.gainAt(frame);
        }
        if (clip.transitionFadeInElapsed < clip.transitionFadeInFrames) {
          // A scheduled transition's incoming ramp, one step per output frame.
          gain *= calculateFadeGain(
              static_cast<float>(static_cast<double>(clip.transitionFadeInElapsed) /
                                 static_cast<double>(clip.transitionFadeInFrames)),
              clip.transitionFadeInCurve);
          ++clip.transitionFadeInElapsed;
        }
        if (pauseRamping) {
          // Down-ramp gains run table[index - 1] .. table[0], up-ramp table[index + 1] ..
          // table[N], so a reversal continues from the current gain without a step.
          const int64_t rampFrame = static_cast<int64_t>(frame) + 1;
          const int64_t rampIndex =
              clip.pauseHold ? clip.pauseRampIndex - rampFrame
                             : std::min(m_pauseRampFrames, clip.pauseRampIndex + rampFrame);
          gain *= m_pauseRamp[static_cast<size_t>(rampIndex)];
        }

        const double frameSourcePosition =
            clip.sourcePosition + playbackRate * static_cast<double>(frame);
        const double localPosition = frameSourcePosition - static_cast<double>(readStart);
        const size_t firstInputFrame = static_cast<size_t>(std::floor(localPosition));
        if (firstInputFrame >= framesRead || frame >= renderableFrames) {
          continue;
        }
        // Concealment envelopes advance over rendered frames only. The fade-in after a gap
        // is never restarted by a fresh miss; the fade-out runs ahead of a gap in this block.
        if (clip.concealFadeInRemaining > 0) {
          gain *= m_concealmentFade[kConcealmentFadeFrames -
                                    static_cast<size_t>(clip.concealFadeInRemaining)];
          --clip.concealFadeInRemaining;
        }
        if (renderableFrames < segmentFrames) {
          const int64_t fade =
              static_cast<int64_t>(std::min(kConcealmentFadeFrames, renderableFrames));
          const int64_t toEdge =
              static_cast<int64_t>(renderableFrames) - static_cast<int64_t>(frame);
          if (toEdge > 0 && toEdge <= fade) {
            gain *= m_concealmentFade[static_cast<size_t>(
                toEdge * static_cast<int64_t>(kConcealmentFadeFrames) / (fade + 1))];
          }
        }

        const size_t secondInputFrame = std::min(firstInputFrame + 1, framesRead - 1);
        const float fraction =
            static_cast<float>(localPosition - static_cast<double>(firstInputFrame));

        const int64_t relativePosition =
            static_cast<int64_t>(std::floor(frameSourcePosition)) - activeWindowStart;
        // Looping bypasses boundary fades, not the initial start envelope.
        // Explicit starts/refires reset hasLoopedOnce; automatic wraps set it.
        if (atProgramStart && (!loopEnabled || !clip.hasLoopedOnce) && fadeInSampleCount > 0 &&
            relativePosition >= 0 && relativePosition < fadeInSampleCount) {
          const float fadePosition =
              static_cast<float>(relativePosition) / static_cast<float>(fadeInSampleCount);
          gain *= calculateFadeGain(fadePosition, fadeInCurveType);
        }

        if (!loopEnabled || clip.endedNaturally) {
          const int64_t activeWindowDuration = activeWindowEnd - activeWindowStart;
          if (atProgramEnd && fadeOutSampleCount > 0 &&
              relativePosition >= activeWindowDuration - fadeOutSampleCount) {
            const float fadePosition = std::clamp(
                static_cast<float>(relativePosition - (activeWindowDuration - fadeOutSampleCount)) /
                    static_cast<float>(fadeOutSampleCount),
                0.0f, 1.0f);
            gain *= 1.0f - calculateFadeGain(fadePosition, fadeOutCurveType);
          }
        }

        std::array<float, 8> sourceFrame{};
        for (size_t channel = 0; channel < numFileChannels; ++channel) {
          const float first = clipReadBuffer[firstInputFrame * numFileChannels + channel];
          const bool secondFrameCrossesWindow =
              readStart + static_cast<int64_t>(secondInputFrame) >= activeWindowEnd;
          const float second =
              secondFrameCrossesWindow && wrapsAtWindowEnd
                  ? (clip.segmentCount != 0 ? first
                                            : (hasLoopStartFrame ? loopStartFrame[channel] : first))
                  : clipReadBuffer[secondInputFrame * numFileChannels + channel];
          sourceFrame[channel] = first + (second - first) * fraction;
        }
        if (dspActive) {
          clip.dspProcessor.processFrame(sourceFrame.data(), numFileChannels);
        }

        const size_t destinationFrame = outputFrame + frame;
        if (m_config.sourceChannelPolicy == SourceChannelPolicy::Discrete) {
          if (panMonoToStereo) {
            m_clipChannelBuffers[laneBase][destinationFrame] = sourceFrame[0] * gain * panLeft;
            m_clipChannelBuffers[laneBase + 1][destinationFrame] = sourceFrame[0] * gain * panRight;
          } else {
            for (size_t channel = 0; channel < numFileChannels; ++channel) {
              const float panGain = channel == 0 && numFileChannels > 1
                                        ? panLeft
                                        : (channel == 1 ? panRight : monoLaneGain);
              m_clipChannelBuffers[laneBase + channel][destinationFrame] =
                  sourceFrame[channel] * gain * panGain;
            }
          }
        } else {
          float left = 0.0f;
          float right = 0.0f;
          if (numFileChannels == 1) {
            left = sourceFrame[0];
            right = left;
          } else if (numFileChannels == 2) {
            left = sourceFrame[0];
            right = sourceFrame[1];
          } else {
            left = applyDownmixLeft(sourceFrame.data(), 0, numFileChannels);
            right = applyDownmixRight(sourceFrame.data(), 0, numFileChannels);
          }
          m_clipChannelBuffers[laneBase][destinationFrame] =
              left * gain * (monoLaneUsesCentreGain ? monoLaneGain : panLeft);
          if (m_config.maxSourceChannels > 1) {
            m_clipChannelBuffers[laneBase + 1][destinationFrame] = right * gain * panRight;
          }
        }
      }

      clip.sourcePosition += playbackRate * static_cast<double>(segmentFrames);
      clip.currentSample = static_cast<int64_t>(std::floor(clip.sourcePosition));
      if (clip.isStopping) {
        clip.stopFadeFramesElapsed += static_cast<int64_t>(segmentFrames);
      }
      outputFrame += segmentFrames;
      advancePauseRamp(clip, segmentFrames);
      if (voiceHeldSilent(clip)) {
        break;
      }
    }
  }

  // Source-less voices exist only in transport tests. Keep their clocks and
  // stop envelopes moving without introducing a fake render source.
  for (size_t voiceIndex = 0; voiceIndex < m_activeClipCount; ++voiceIndex) {
    ActiveClip& clip = m_activeClips[voiceIndex];
    if (clip.source || voiceHeldSilent(clip)) {
      continue;
    }
    size_t activeFrames = numFrames - consumePlayDelay(clip, numFrames);
    if (clip.pauseHold) {
      activeFrames = std::min(activeFrames, static_cast<size_t>(clip.pauseRampIndex));
    }
    const double playbackRate = clip.playbackRate;
    clip.sourcePosition += playbackRate * static_cast<double>(activeFrames);
    clip.currentSample = static_cast<int64_t>(std::floor(clip.sourcePosition));
    if (clip.isStopping) {
      clip.stopFadeFramesElapsed += static_cast<int64_t>(activeFrames);
    }
    advancePauseRamp(clip, activeFrames);
  }

  // The lanes now hold exactly what the clips feed into routing.
  if (m_clipLevelTargetCount != 0) {
    measureClipLevels(numFrames);
  }

  // Process routing matrix: clips → groups → master output.
  const SessionGraphError routingResult =
      m_routingMatrix->processRouting(const_cast<const float**>(m_clipChannelPointers.data()),
                                      outputBuffers, static_cast<uint32_t>(numFrames));
  const RoutingConfig routingConfig = m_routingMatrix->getConfig();
  if (routingResult != SessionGraphError::OK || !routingConfig.enable_metering) {
    markRoutingMetersUnmeasured();
  } else {
    collectRoutingMeters(static_cast<uint32_t>(numFrames));
  }
  // Update clips
  size_t i = 0;
  while (i < m_activeClipCount) {
    ActiveClip& clip = m_activeClips[i];

    // A paused voice never reaches natural-end or loop handling while it is held.
    // The outgoing voice of a transition ends its fade here when its program ends first.
    const bool reachesEnd = clip.isStopping
                                ? clip.fadeEndsAtProgramEnd && programEndsAtWindowEnd(clip)
                                : !clip.pauseHold;
    if (reachesEnd && clip.currentSample >= playbackWindowEnd(clip)) {
      (void)handlePlaybackBoundary(clip, clip.loopEnabled);
    }
    if (clip.isStopping) {
      // A held voice is already silent: a stop retires it in the block that consumes it.
      if (voiceHeldSilent(clip) || clip.stopFadeFramesElapsed >= stopFadeSamples(clip)) {
        retireVoice(clip);
        continue;
      }
    }
    ++i;
  }

  // Start and seek command primes remain pinned through every source read in
  // this callback, including loop interpolation and stopping overlap tails.
  releasePendingStartReservations();
  releasePendingSeekReservations();

  // Update transport position
  m_currentSample.store(m_currentSample.load(std::memory_order_relaxed) +
                            static_cast<int64_t>(numFrames),
                        std::memory_order_relaxed);
}

void TransportController::publishRealtimeTelemetry(int64_t newSample) noexcept {
  const RoutingConfig routingConfig = m_routingMatrix->getConfig();
  // The snapshot owns the pending routing window (routing_meters), so only
  // the per-block fields are written here; tails a larger earlier count left
  // behind are reset instead of value-initializing the whole snapshot.
  RealtimeTelemetrySnapshot& snapshot = m_realtimeTelemetrySnapshot;
  snapshot.position = TimePoint::fromSamples(newSample);
  snapshot.active_voice_count = static_cast<uint32_t>(m_activeClipCount);

  const auto groupCount =
      static_cast<uint8_t>(std::min<size_t>(routingConfig.num_groups, kRealtimeTelemetryMaxGroups));
  snapshot.group_count = groupCount;
  for (uint8_t group = 0; group < groupCount; ++group) {
    snapshot.group_meters[group] = m_routingMatrix->getGroupMeter(group);
  }
  for (uint8_t group = groupCount; group < m_snapshotGroupHigh; ++group) {
    snapshot.group_meters[group] = AudioMeter{};
  }
  m_snapshotGroupHigh = groupCount;

  const auto outputCount = static_cast<uint8_t>(
      std::min<size_t>(routingConfig.num_outputs, kRealtimeTelemetryMaxOutputs));
  snapshot.output_count = outputCount;
  for (uint8_t output = 0; output < outputCount; ++output) {
    snapshot.output_meters[output] = m_routingMatrix->getOutputMeter(output);
  }
  for (uint8_t output = outputCount; output < m_snapshotOutputHigh; ++output) {
    snapshot.output_meters[output] = AudioMeter{};
  }
  m_snapshotOutputHigh = outputCount;
  snapshot.master_meter = m_routingMatrix->getMasterMeter();

  if (m_clipLevelTargetCount != 0) {
    writeClipLevelTelemetry(newSample);
  }

  if (m_realtimeTelemetry.publishFromRealtime(snapshot)) {
    // A successful enqueue transfers the pending canonical window to the
    // ring; the next successful render starts a fresh window.
    rearmRoutingMeterWindow();
    if (m_clipLevelTargetCount != 0) {
      rearmClipLevelWindow();
    }
    m_realtimeTelemetrySnapshot.clock.discontinuity_in_window = false;
  }
}

void TransportController::applyClipLevelTargets(const TransportCommand& command) noexcept {
  const auto& selection = command.data.levelTargets;
  m_clipLevelTargets = selection.handles;
  m_clipLevelTargetCount = selection.count;
  m_clipLevelAccumulators = {};
  m_clipLevelBlockFrames = 0;
  m_clipLevelPeakWindowFrames = 0;
  ClipLevelTelemetry& levels = m_realtimeTelemetrySnapshot.clip_levels;
  levels = ClipLevelTelemetry{};
  levels.target_count = static_cast<uint8_t>(m_clipLevelTargetCount);
  for (size_t slot = 0; slot < m_clipLevelTargetCount; ++slot) {
    levels.targets[slot].handle = m_clipLevelTargets[slot];
  }
}

void TransportController::beginClipLevelBlock() noexcept {
  for (size_t slot = 0; slot < m_clipLevelTargetCount; ++slot) {
    m_clipLevelAccumulators[slot].blockSumSquares.fill(0.0);
  }
  m_clipLevelBlockFrames = 0;
}

void TransportController::measureClipLevels(size_t numFrames) noexcept {
  for (size_t slot = 0; slot < m_clipLevelTargetCount; ++slot) {
    std::array<size_t, MAX_ACTIVE_CLIPS> voices{};
    size_t voiceCount = 0;
    size_t laneCount = 0;
    for (size_t voice = 0; voice < m_activeClipCount; ++voice) {
      if (m_activeClips[voice].handle == m_clipLevelTargets[slot]) {
        voices[voiceCount++] = voice;
        laneCount = std::max(laneCount, voiceLaneCount(m_activeClips[voice], m_config));
      }
    }
    if (voiceCount == 0) {
      continue;
    }

    ClipLevelAccumulator& level = m_clipLevelAccumulators[slot];
    level.activeInWindow = true;
    level.laneCount = std::max(level.laneCount, static_cast<uint8_t>(laneCount));
    for (size_t lane = 0; lane < laneCount; ++lane) {
      // A voice with fewer lanes leaves the rest of its slot at the block's zero fill.
      std::array<const float*, MAX_ACTIVE_CLIPS> samples{};
      for (size_t voice = 0; voice < voiceCount; ++voice) {
        samples[voice] =
            m_clipChannelBuffers[voices[voice] * m_config.maxSourceChannels + lane].data();
      }
      float peak = level.windowPeak[lane];
      double sumSquares = 0.0;
      for (size_t frame = 0; frame < numFrames; ++frame) {
        float sum = samples[0][frame];
        for (size_t voice = 1; voice < voiceCount; ++voice) {
          sum += samples[voice][frame];
        }
        if (!std::isfinite(sum)) {
          continue;
        }
        const float magnitude = std::abs(sum);
        peak = std::max(peak, magnitude);
        sumSquares += static_cast<double>(sum) * static_cast<double>(sum);
      }
      level.windowPeak[lane] = peak;
      level.blockSumSquares[lane] += sumSquares;
      if (peak >= 1.0f) {
        level.clippedLaneMask = static_cast<uint8_t>(level.clippedLaneMask | (1u << lane));
      }
    }
  }
  m_clipLevelBlockFrames += static_cast<uint32_t>(numFrames);
}

void TransportController::finishClipLevelBlock(size_t numFrames) noexcept {
  const uint64_t room = std::numeric_limits<uint64_t>::max() - m_clipLevelPeakWindowFrames;
  m_clipLevelPeakWindowFrames += std::min<uint64_t>(room, numFrames);
}

void TransportController::writeClipLevelTelemetry(int64_t newSample) noexcept {
  ClipLevelTelemetry& levels = m_realtimeTelemetrySnapshot.clip_levels;
  levels.peak_window_frames = m_clipLevelPeakWindowFrames;
  levels.rms_window_frames = m_clipLevelBlockFrames;
  levels.block_start_sample = newSample - static_cast<int64_t>(m_clipLevelBlockFrames);
  for (size_t slot = 0; slot < m_clipLevelTargetCount; ++slot) {
    const ClipLevelAccumulator& level = m_clipLevelAccumulators[slot];
    ClipLevelReading reading{};
    reading.handle = m_clipLevelTargets[slot];
    reading.status = ClipLevelStatus::NoLiveVoice;
    if (level.activeInWindow) {
      reading.status = ClipLevelStatus::Measured;
      reading.lane_count = level.laneCount;
      reading.clipped_lane_mask = level.clippedLaneMask;
      const ActiveClip* newest = nullptr;
      for (size_t voice = 0; voice < m_activeClipCount; ++voice) {
        const ActiveClip& clip = m_activeClips[voice];
        if (clip.handle != reading.handle) {
          continue;
        }
        ++reading.live_voice_count;
        if (newest == nullptr || clip.startSample > newest->startSample ||
            (clip.startSample == newest->startSample &&
             isLaterStartOrdinal(clip.startOrdinal, newest->startOrdinal))) {
          newest = &clip;
        }
      }
      if (newest != nullptr) {
        reading.newest_start_request_tag = newest->startRequestTag;
        reading.newest_start_sample = newest->startSample;
        reading.newest_voice_id = newest->voiceId;
      }
      for (size_t lane = 0; lane < level.laneCount; ++lane) {
        reading.lanes[lane].peak_db = clipLevelDb(level.windowPeak[lane]);
        if (m_clipLevelBlockFrames != 0) {
          reading.lanes[lane].rms_db = clipLevelDb(static_cast<float>(std::sqrt(
              level.blockSumSquares[lane] / static_cast<double>(m_clipLevelBlockFrames))));
        }
      }
    }
    levels.targets[slot] = reading;
  }
}

void TransportController::rearmClipLevelWindow() noexcept {
  for (size_t slot = 0; slot < m_clipLevelTargetCount; ++slot) {
    ClipLevelAccumulator& level = m_clipLevelAccumulators[slot];
    level.windowPeak.fill(0.0f);
    level.clippedLaneMask = 0;
    level.laneCount = 0;
    level.activeInWindow = false;
  }
  m_clipLevelPeakWindowFrames = 0;
}

void TransportController::retireVoice(const ActiveClip& voice) {
  const ClipHandle handle = voice.handle;
  const StartRequestTag requestTag = voice.startRequestTag;
  const uint32_t voiceId = voice.voiceId;
  removeActiveVoice(voiceId);

  // Publish every retired voice. Hosts that present handle-level state can
  // reconcile against getClipState(); durable consumers need the voice identity
  // even when a freshly fired sibling remains live.
  postVoiceEvent(TransportEventType::ClipStopped, handle, requestTag, voiceId,
                 getCurrentPosition());
}

int64_t TransportController::stopFadeSamples(const ActiveClip& clip) const noexcept {
  if (clip.isNaturalEnding) {
    // A configured fade-out lies inside the program and is silent at its end: nothing is left to
    // render. Without one, the default tail de-clicks the end.
    return clip.fadeOutSamples != 0 ? 0 : static_cast<int64_t>(m_fadeOutSamples);
  }
  if (clip.transitionFadingOut) {
    return clip.transitionFadeOutFrames;
  }
  return std::min(clip.stopFadeOutSamples, clip.stopFadeLimitFrames);
}

float TransportController::transitionFadeOutGain(const ActiveClip& clip,
                                                 int64_t frame) const noexcept {
  const float position = std::clamp(
      static_cast<float>(frame) / static_cast<float>(clip.transitionFadeOutFrames), 0.0f, 1.0f);
  return calculateFadeGain(1.0f - position, clip.transitionFadeOutCurve);
}

void TransportController::stopVoice(ActiveClip& clip) noexcept {
  float startGain = 1.0f;
  int64_t limitFrames = std::numeric_limits<int64_t>::max();
  if (clip.transitionFadingOut) {
    startGain = transitionFadeOutGain(clip, clip.stopFadeFramesElapsed) *
                programEndFade(clip, clip.transitionFadeOutFrames, m_fadeOutSamples).gainAt(0);
    limitFrames = clip.transitionFadeOutFrames - clip.stopFadeFramesElapsed;
    clip.transitionFadingOut = false;
  }
  if (clip.transitionFadeInElapsed < clip.transitionFadeInFrames) {
    startGain *=
        calculateFadeGain(static_cast<float>(static_cast<double>(clip.transitionFadeInElapsed) /
                                             static_cast<double>(clip.transitionFadeInFrames)),
                          clip.transitionFadeInCurve);
    clip.transitionFadeInElapsed = clip.transitionFadeInFrames;
  }
  clip.stopFadeStartGain = startGain;
  clip.stopFadeLimitFrames = limitFrames;
  beginFadeOut(clip, stopFadeSamples(clip));
}

PlaybackBoundaryAction TransportController::handlePlaybackBoundary(ActiveClip& clip,
                                                                   bool loopEnabled) noexcept {
  const auto boundary = advancePlaybackWindow(clip, loopEnabled);
  if (boundary == PlaybackBoundaryAction::Ended) {
    if (clip.isStopping) {
      // A transition's outgoing voice: silent at the end of its program, and a stop, not an end.
      clip.stopFadeFramesElapsed = stopFadeSamples(clip);
      return boundary;
    }
    beginNaturalEnd(clip);
    return boundary;
  }

  const int64_t nextStart = playbackWindowStart(clip);
  clip.sourcePosition = static_cast<double>(nextStart);
  clip.currentSample = nextStart;
  if (clip.source) {
    clip.source->setDemand(nextStart);
  }
  clip.hasLoopedOnce = true;
  if (boundary == PlaybackBoundaryAction::Looped) {
    postVoiceEvent(TransportEventType::ClipLooped, clip.handle, clip.startRequestTag, clip.voiceId,
                   getCurrentPosition());
  }
  return boundary;
}

void TransportController::beginNaturalEnd(ActiveClip& clip) noexcept {
  clip.isStopping = true;
  clip.isNaturalEnding = true;
  clip.endedNaturally = true;
  clip.stopFadeFramesElapsed = 0;
  // A scheduled start that follows this voice fires where its program ended.
  if (m_naturalEndCount < m_naturalEnds.size()) {
    m_naturalEnds[m_naturalEndCount++] = {clip.voiceId, clip.startOrdinal};
  }
}

void TransportController::postVoiceEvent(TransportEventType type, ClipHandle handle,
                                         StartRequestTag requestTag, uint32_t voiceId,
                                         TransportPosition position) noexcept {
  TransportEvent event{};
  event.type = type;
  event.handle = handle;
  event.requestTag = requestTag;
  event.voiceId = voiceId;
  event.position = position;
  postTransportEvent(event);
}

void TransportController::postHoldEvent(TransportEventType type, const ActiveClip& clip) noexcept {
  TransportEvent event{};
  event.type = type;
  event.handle = clip.handle;
  event.requestTag = clip.startRequestTag;
  event.voiceId = clip.voiceId;
  event.position = getCurrentPosition();
  event.sourceFrame = static_cast<int64_t>(std::floor(clip.sourcePosition));
  postTransportEvent(event);
}

void TransportController::advancePauseRamp(ActiveClip& clip, size_t frames) noexcept {
  const auto rendered = static_cast<int64_t>(frames);
  if (!clip.pauseHold) {
    clip.pauseRampIndex = std::min(m_pauseRampFrames, clip.pauseRampIndex + rendered);
    return;
  }
  const bool wasAudible = clip.pauseRampIndex > 0;
  clip.pauseRampIndex = std::max<int64_t>(0, clip.pauseRampIndex - rendered);
  // A stop that ends the voice during the ramp reports the stop, not a pause.
  if (wasAudible && clip.pauseRampIndex == 0 && !clip.isStopping) {
    postHoldEvent(TransportEventType::ClipPaused, clip);
  }
}

void TransportController::resumeVoice(ActiveClip& clip) noexcept {
  if (programEndsAtWindowEnd(clip) &&
      clip.sourcePosition >= static_cast<double>(playbackWindowEnd(clip))) {
    // Held at or past the end of a program that does not loop: this is its natural end. A held
    // voice retires in this block; one still ramping down finishes the ramp as its tail.
    beginNaturalEnd(clip);
    return;
  }
  clip.pauseHold = false;
  if (clip.pauseRampIndex != 0) {
    return; // reversed before silence: no pause was reported, so no resume is
  }
  // A gain or mute change made in silence takes effect without a glide.
  clip.gainCurrent = clip.muted ? 0.0f : clip.gainLinear;
  if (clip.playDelayFramesRemaining > 0) {
    // Paused during its play delay: nothing was audible, and the clip's own start follows the
    // remaining delay.
    clip.pauseRampIndex = m_pauseRampFrames;
  }
  postHoldEvent(TransportEventType::ClipResumed, clip);
}

void TransportController::reportPageMiss(const ActiveClip& clip, int64_t sourceFrame,
                                         uint32_t concealedFrames) noexcept {
  m_pageMissCount = detail::saturatingIncrement(m_pageMissCount);
  TransportEvent event{};
  event.type = TransportEventType::BufferUnderrun;
  event.handle = clip.handle;
  event.voiceId = clip.voiceId;
  event.position = getCurrentPosition();
  event.sourceFrame = sourceFrame;
  event.concealedFrames = concealedFrames;
  event.cumulativeCount = m_pageMissCount;
  event.voiceStopping = clip.isStopping;
  postTransportEvent(event);
  m_realtimeTelemetry.reportUnderrunFromRealtime();
}

void TransportController::mergeAudioMeter(AudioMeter& accumulated,
                                          const AudioMeter& current) noexcept {
  if (std::isfinite(current.peak_db)) {
    if (!std::isfinite(accumulated.peak_db) || current.peak_db > accumulated.peak_db) {
      accumulated.peak_db = current.peak_db;
    }
  }
  accumulated.rms_db = std::isfinite(current.rms_db) ? current.rms_db : kAudioMeterSilenceDb;
  accumulated.clip_count = std::max(accumulated.clip_count, current.clip_count);
  accumulated.clipping = accumulated.clipping || current.clipping || accumulated.clip_count != 0;
}

void TransportController::markRoutingMetersUnmeasured() noexcept {
  RoutingMeterTelemetry& accumulator = m_realtimeTelemetrySnapshot.routing_meters;
  accumulator = {};
  accumulator.schema_version = kRoutingMeterTelemetrySchemaVersion;
  accumulator.availability = MeterAvailability::Unmeasured;
  accumulator.peak_window_frames = 0;
  accumulator.rms_window_frames = 0;
  accumulator.group_aggregate_availability.fill(MeterAvailability::Unmeasured);
  accumulator.master_aggregate_availability = MeterAvailability::Unmeasured;
  accumulator.post_master_output_availability.fill(MeterAvailability::Unmeasured);
  accumulator.group_output_meters.schema_version = kGroupOutputMeterSnapshotSchemaVersion;
  accumulator.group_output_meters.availability = MeterAvailability::Unmeasured;
  accumulator.group_output_meters.coherent = 0;
  m_routingMeterAccumulatorValid = false;
  m_meterGroupHigh = 0;
  m_meterLaneHigh.fill(0);
}

void TransportController::rearmRoutingMeterWindow() noexcept {
  // Every payload field is rewritten by the next collectRoutingMeters() that
  // finds the window invalid, so only the window and availability marks are
  // reset here. A zero-frame block, which collects nothing, completes the
  // reset there before anything could publish the retained payload.
  RoutingMeterTelemetry& accumulator = m_realtimeTelemetrySnapshot.routing_meters;
  accumulator.availability = MeterAvailability::Unmeasured;
  accumulator.peak_window_frames = 0;
  accumulator.rms_window_frames = 0;
  accumulator.group_aggregate_availability.fill(MeterAvailability::Unmeasured);
  accumulator.master_aggregate_availability = MeterAvailability::Unmeasured;
  accumulator.post_master_output_availability.fill(MeterAvailability::Unmeasured);
  accumulator.group_output_meters.availability = MeterAvailability::Unmeasured;
  accumulator.group_output_meters.coherent = 0;
  m_routingMeterAccumulatorValid = false;
}

void TransportController::markLogicalGroupOutputUnmeasured() noexcept {
  GroupOutputMeterSnapshot& groupOutputs =
      m_realtimeTelemetrySnapshot.routing_meters.group_output_meters;
  groupOutputs.availability = MeterAvailability::Unmeasured;
  groupOutputs.coherent = 0;
  const RoutingGroupIndex groupCount =
      std::min<RoutingGroupIndex>(groupOutputs.group_count, kRoutingControlMaxGroups);
  for (RoutingGroupIndex group = 0; group < groupCount; ++group) {
    groupOutputs.groups[group].availability = MeterAvailability::Unmeasured;
  }
}

void TransportController::copyGroupOutputMeterRegion(const GroupOutputMeterSnapshot& source,
                                                     bool mergeMeasuredLanes) noexcept {
  GroupOutputMeterSnapshot& destination =
      m_realtimeTelemetrySnapshot.routing_meters.group_output_meters;
  if (source.availability == MeterAvailability::Unsupported ||
      source.schema_version != destination.schema_version) {
    // No region contract to rely on: take the whole value and assume every
    // frame may now be populated.
    destination = source;
    m_meterGroupHigh = kRoutingControlMaxGroups;
    m_meterLaneHigh.fill(static_cast<uint16_t>(kRoutingMaxOutputs));
    return;
  }

  // A routing snapshot leaves every frame beyond group_count and every lane
  // beyond logical_lane_count default-initialized, so copying the populated
  // region and resetting only what a larger earlier region left behind yields
  // the same value as copying the whole snapshot.
  destination.schema_version = source.schema_version;
  destination.coherent = source.coherent;
  destination.availability = source.availability;
  destination.group_count = source.group_count;
  destination.render_sequence = source.render_sequence;
  destination.routing_topology_revision = source.routing_topology_revision;

  const RoutingGroupIndex groupCount =
      std::min<RoutingGroupIndex>(source.group_count, kRoutingControlMaxGroups);
  for (RoutingGroupIndex group = 0; group < groupCount; ++group) {
    GroupOutputMeterFrame& frame = destination.groups[group];
    const GroupOutputMeterFrame& current = source.groups[group];
    const bool mergeFrame = mergeMeasuredLanes &&
                            frame.availability == MeterAvailability::Measured &&
                            current.availability == MeterAvailability::Measured;
    frame.routing_output_start = current.routing_output_start;
    frame.logical_lane_count = current.logical_lane_count;
    frame.availability = current.availability;
    frame.peak_definition = current.peak_definition;
    frame.raw_block_frames = current.raw_block_frames;
    const uint16_t laneCount = std::min<uint16_t>(current.logical_lane_count, kRoutingMaxOutputs);
    if (mergeFrame) {
      for (uint16_t lane = 0; lane < laneCount; ++lane) {
        mergeAudioMeter(frame.lane_meters[lane], current.lane_meters[lane]);
      }
    } else {
      std::copy_n(current.lane_meters.begin(), laneCount, frame.lane_meters.begin());
    }
    for (uint16_t lane = laneCount; lane < m_meterLaneHigh[group]; ++lane) {
      frame.lane_meters[lane] = AudioMeter{};
    }
    m_meterLaneHigh[group] = laneCount;
  }
  for (RoutingGroupIndex group = groupCount; group < m_meterGroupHigh; ++group) {
    GroupOutputMeterFrame& frame = destination.groups[group];
    const uint16_t laneHigh = m_meterLaneHigh[group];
    frame.routing_output_start = 0;
    frame.logical_lane_count = 0;
    frame.availability = MeterAvailability::Unconfigured;
    frame.peak_definition = MeterPeakDefinition::SamplePeak;
    frame.raw_block_frames = 0;
    for (uint16_t lane = 0; lane < laneHigh; ++lane) {
      frame.lane_meters[lane] = AudioMeter{};
    }
    m_meterLaneHigh[group] = 0;
  }
  m_meterGroupHigh = groupCount;
}

void TransportController::collectRoutingMeters(uint32_t numFrames) noexcept {
  if (numFrames == 0) {
    // A zero-frame block extends no window. After a publish only the window
    // marks were re-armed, so finish the reset before the retained payload of
    // the published window could be captured again.
    if (!m_routingMeterAccumulatorValid) {
      markRoutingMetersUnmeasured();
    }
    return;
  }

  const RoutingConfig routingConfig = m_routingMatrix->getConfig();
  if (!routingConfig.enable_metering) {
    markRoutingMetersUnmeasured();
    return;
  }

  // The block's readings are collected into a small local that
  // carries only what the block measures. The published payload lives in
  // m_realtimeTelemetrySnapshot.routing_meters and is written field by field,
  // so no 17,936-byte value is constructed and copied on the audio thread.
  struct BlockReadings {
    std::array<AudioMeter, kRoutingControlMaxGroups> group_meters{};
    std::array<MeterAvailability, kRoutingControlMaxGroups> group_availability{};
    std::array<AudioMeter, kRoutingMaxOutputs> output_meters{};
    std::array<MeterAvailability, kRoutingMaxOutputs> output_availability{};
    AudioMeter master_meter{};
    MeterAvailability master_availability{MeterAvailability::Unmeasured};
    MeterPeakDefinition aggregate_peak_definition{MeterPeakDefinition::SamplePeak};
    uint16_t output_count{0};
  };
  BlockReadings readings;

  readings.group_availability.fill(MeterAvailability::Unconfigured);
  readings.output_availability.fill(MeterAvailability::Unconfigured);
  readings.aggregate_peak_definition = routingConfig.metering_mode == MeteringMode::TruePeak
                                           ? MeterPeakDefinition::TruePeak4x
                                           : (routingConfig.metering_mode == MeteringMode::LUFS
                                                  ? MeterPeakDefinition::LegacyLufsProxy
                                                  : MeterPeakDefinition::SamplePeak);
  readings.output_count = routingConfig.num_outputs;
  for (RoutingGroupIndex group = 0; group < routingConfig.num_groups; ++group) {
    readings.group_availability[group] = MeterAvailability::Measured;
    readings.group_meters[group] = m_routingMatrix->getGroupMeter(group);
  }
  readings.master_availability = MeterAvailability::Measured;
  readings.master_meter = m_routingMatrix->getMasterMeter();
  for (RoutingOutputIndex output = 0; output < routingConfig.num_outputs; ++output) {
    readings.output_availability[output] = MeterAvailability::Measured;
    readings.output_meters[output] = m_routingMatrix->getOutputMeter(output);
  }
  bool logicalExtensionImplemented = false;
  for (uint32_t attempt = 0; attempt < 3; ++attempt) {
    m_routingMatrix->copyGroupOutputMeterSnapshot(m_groupOutputMeterScratch);
    logicalExtensionImplemented =
        m_groupOutputMeterScratch.availability != MeterAvailability::Unsupported;
    if (!logicalExtensionImplemented || m_groupOutputMeterScratch.coherent != 0) {
      break;
    }
  }

  // The group-output payload has a single holder: the scratch buffer.
  m_groupOutputMeterScratch.schema_version = kGroupOutputMeterSnapshotSchemaVersion;
  const bool logicalMeasured =
      logicalExtensionImplemented && m_groupOutputMeterScratch.coherent != 0 &&
      m_groupOutputMeterScratch.availability == MeterAvailability::Measured;
  const bool logicalRetryFailed = logicalExtensionImplemented && !logicalMeasured;
  if (logicalRetryFailed) {
    m_groupOutputMeterScratch.availability = MeterAvailability::Unmeasured;
    m_groupOutputMeterScratch.coherent = 0;
    const RoutingGroupIndex groupCount = std::min<RoutingGroupIndex>(
        m_groupOutputMeterScratch.group_count, kRoutingControlMaxGroups);
    for (RoutingGroupIndex group = 0; group < groupCount; ++group) {
      m_groupOutputMeterScratch.groups[group].availability = MeterAvailability::Unmeasured;
    }
  }

  RoutingMeterTelemetry& accumulator = m_realtimeTelemetrySnapshot.routing_meters;
  const bool topologyChanged = m_routingMeterAccumulatorValid && logicalExtensionImplemented &&
                               accumulator.group_output_meters.routing_topology_revision !=
                                   m_groupOutputMeterScratch.routing_topology_revision;
  if (!m_routingMeterAccumulatorValid || topologyChanged) {
    accumulator.group_aggregate_availability = readings.group_availability;
    accumulator.group_aggregate_meters = readings.group_meters;
    accumulator.master_aggregate_availability = readings.master_availability;
    accumulator.master_aggregate_meter = readings.master_meter;
    accumulator.post_master_output_availability = readings.output_availability;
    accumulator.post_master_output_lane_meters = readings.output_meters;
    copyGroupOutputMeterRegion(m_groupOutputMeterScratch, false);
    m_routingMeterAccumulatorValid = true;
    accumulator.peak_window_frames = 0;
    accumulator.rms_window_frames = 0;
  } else {
    for (RoutingGroupIndex group = 0; group < kRoutingControlMaxGroups; ++group) {
      if (readings.group_availability[group] == MeterAvailability::Measured) {
        if (accumulator.group_aggregate_availability[group] != MeterAvailability::Measured) {
          accumulator.group_aggregate_meters[group] = readings.group_meters[group];
        } else {
          mergeAudioMeter(accumulator.group_aggregate_meters[group], readings.group_meters[group]);
        }
        accumulator.group_aggregate_availability[group] = MeterAvailability::Measured;
      } else {
        accumulator.group_aggregate_availability[group] = readings.group_availability[group];
      }
    }
    if (readings.master_availability == MeterAvailability::Measured) {
      if (accumulator.master_aggregate_availability != MeterAvailability::Measured) {
        accumulator.master_aggregate_meter = readings.master_meter;
      } else {
        mergeAudioMeter(accumulator.master_aggregate_meter, readings.master_meter);
      }
      accumulator.master_aggregate_availability = MeterAvailability::Measured;
    }
    for (RoutingOutputIndex output = 0; output < kRoutingMaxOutputs; ++output) {
      if (readings.output_availability[output] == MeterAvailability::Measured) {
        if (accumulator.post_master_output_availability[output] != MeterAvailability::Measured) {
          accumulator.post_master_output_lane_meters[output] = readings.output_meters[output];
        } else {
          mergeAudioMeter(accumulator.post_master_output_lane_meters[output],
                          readings.output_meters[output]);
        }
        accumulator.post_master_output_availability[output] = MeterAvailability::Measured;
      } else {
        accumulator.post_master_output_availability[output] = readings.output_availability[output];
      }
    }

    // Lanes measured in both the pending window and this block merge in place;
    // every other populated lane takes this block's reading.
    const GroupOutputMeterSnapshot& pending = accumulator.group_output_meters;
    const bool mergeMeasuredLanes =
        logicalMeasured && pending.availability == MeterAvailability::Measured &&
        pending.routing_topology_revision == m_groupOutputMeterScratch.routing_topology_revision;
    copyGroupOutputMeterRegion(m_groupOutputMeterScratch, mergeMeasuredLanes);
  }

  accumulator.schema_version = kRoutingMeterTelemetrySchemaVersion;
  accumulator.availability = MeterAvailability::Measured;
  accumulator.aggregate_peak_definition = readings.aggregate_peak_definition;
  accumulator.post_master_output_peak_definition = MeterPeakDefinition::TruePeak4x;
  accumulator.post_master_output_count = readings.output_count;
  accumulator.peak_window_frames = detail::saturatingAdd(accumulator.peak_window_frames, numFrames);
  accumulator.rms_window_frames = numFrames;
  if (logicalRetryFailed) {
    markLogicalGroupOutputUnmeasured();
  }
}

void TransportController::settleStartPrime(const TransportCommand& command, bool retain,
                                           int64_t primedStart) noexcept {
  if (command.startSource == nullptr || command.startPrime.pageMask == 0) {
    return;
  }
  if (!retain || m_pendingStartReservationCount >= MAX_ACTIVE_CLIPS) {
    command.startSource->releaseCommandPrime(command.startPrime);
    return;
  }
  m_pendingStartReservations[m_pendingStartReservationCount++] = {command.startSource,
                                                                  command.startPrime, primedStart};
}

// Every operator-stop command applies the same stop fade to the voices its
// predicate selects. None of them restarts an operator stop fade already in
// progress: restarting begins the envelope again at full gain, so a second
// stop on a fading voice would play the level back up before taking it down.
// Stop and StopAll take over the ramp of a transition's outgoing voice, from the
// gain it has reached; StopAll alone also the default tail of a natural end.
template <typename Predicate>
void TransportController::stopVoicesWhere(const Predicate& shouldStop) noexcept {
  for (size_t i = 0; i < m_activeClipCount; ++i) {
    ActiveClip& voice = m_activeClips[i];
    if (shouldStop(voice)) {
      stopVoice(voice);
    }
  }
}

TransportController::PendingScheduledStart
TransportController::takeScheduledStart(size_t index) noexcept {
  const PendingScheduledStart pending = m_scheduledStarts[index];
  std::copy(m_scheduledStarts.begin() + static_cast<std::ptrdiff_t>(index) + 1,
            m_scheduledStarts.begin() + static_cast<std::ptrdiff_t>(m_scheduledStartCount),
            m_scheduledStarts.begin() + static_cast<std::ptrdiff_t>(index));
  --m_scheduledStartCount;
  return pending;
}

void TransportController::releaseScheduledStartTag(StartRequestTag requestTag) noexcept {
  for (auto& slot : m_scheduledStartTags) {
    if (slot.load(std::memory_order_relaxed) == requestTag) {
      slot.store(0, std::memory_order_release);
      return;
    }
  }
}

void TransportController::reportScheduledStartDropped(const TransportCommand& command,
                                                      StartSettlementOutcome outcome) noexcept {
  settleStartPrime(command, false, 0);
  releaseScheduledStartTag(command.requestTag);
  if (m_startSettlementSequenceExhausted) {
    return;
  }
  const TransportPosition position = getCurrentPosition();
  publishStartSettlement(command.requestTag, command.handle, 0, position, outcome);
  TransportEvent event{};
  event.type = outcome == StartSettlementOutcome::ActiveVoiceLimitRejected
                   ? TransportEventType::ActiveClipLimitReached
                   : TransportEventType::ScheduledStartDropped;
  event.handle = command.handle;
  event.requestTag = command.requestTag;
  event.position = position;
  event.outcome = outcome;
  postTransportEvent(event);
}

const ActiveClip* TransportController::findVoice(uint32_t voiceId,
                                                 uint64_t startOrdinal) const noexcept {
  for (size_t index = 0; index < m_activeClipCount; ++index) {
    const ActiveClip& voice = m_activeClips[index];
    if (voice.voiceId == voiceId && voice.startOrdinal == startOrdinal) {
      return &voice;
    }
  }
  return nullptr;
}

bool TransportController::acceptScheduledStart(uint32_t nodeIndex) noexcept {
  const TransportCommand& command = m_commandNodes[nodeIndex].command;
  const auto& schedule = command.data.schedule;
  const auto refuse = [&](StartSettlementOutcome outcome) noexcept {
    reportScheduledStartDropped(command, outcome);
    return false;
  };
  if (m_startSettlementSequenceExhausted || command.startContext == nullptr) {
    return refuse(StartSettlementOutcome::ScheduleMissed);
  }

  PendingScheduledStart pending{};
  pending.nodeIndex = nodeIndex;
  pending.requestTag = command.requestTag;
  pending.handle = command.handle;
  pending.routingGroup = command.startContext->routingGroup;
  if (schedule.afterVoice) {
    // The source is the newest voice started with the tag; it must still be playing.
    const ActiveClip* source = nullptr;
    for (size_t index = 0; index < m_activeClipCount; ++index) {
      const ActiveClip& voice = m_activeClips[index];
      if (voice.startRequestTag == schedule.afterRequestTag &&
          (source == nullptr || isLaterStartOrdinal(voice.startOrdinal, source->startOrdinal))) {
        source = &voice;
      }
    }
    if (source == nullptr || source->isStopping || source->endedNaturally) {
      return refuse(StartSettlementOutcome::ScheduleMissed);
    }
    pending.afterVoice = true;
    pending.sourceVoiceId = source->voiceId;
    pending.sourceStartOrdinal = source->startOrdinal;
  } else {
    if (schedule.transportSample < m_currentSample.load(std::memory_order_relaxed)) {
      return refuse(StartSettlementOutcome::ScheduleMissed);
    }
    pending.transportSample = schedule.transportSample;
  }
  if (schedule.transition) {
    const ActiveClip* outgoing = nullptr;
    for (size_t index = 0; index < m_activeClipCount; ++index) {
      const ActiveClip& voice = m_activeClips[index];
      if (voice.voiceId == schedule.outgoingVoiceId && voice.handle == schedule.outgoingHandle) {
        outgoing = &voice;
      }
    }
    if (outgoing == nullptr || outgoing->isStopping) {
      return refuse(StartSettlementOutcome::ScheduleMissed);
    }
    pending.transition = true;
    pending.outgoingVoiceId = outgoing->voiceId;
    pending.outgoingStartOrdinal = outgoing->startOrdinal;
  }
  // A pending schedule reserves one voice of the pool until it fires.
  if (m_activeClipCount + m_scheduledStartCount >= m_config.maxActiveVoices ||
      m_scheduledStartCount >= m_scheduledStarts.size()) {
    return refuse(StartSettlementOutcome::ActiveVoiceLimitRejected);
  }
  m_scheduledStarts[m_scheduledStartCount++] = pending;
  return true;
}

void TransportController::fireScheduledStart(size_t index) noexcept {
  const PendingScheduledStart pending = takeScheduledStart(index);
  const TransportCommand& command = m_commandNodes[pending.nodeIndex].command;
  const auto& schedule = command.data.schedule;
  releaseScheduledStartTag(command.requestTag);
  const uint32_t voiceId = admitStart(command, schedule.startType);
  if (voiceId != 0 && pending.transition) {
    for (size_t voiceIndex = 0; voiceIndex < m_activeClipCount; ++voiceIndex) {
      ActiveClip& voice = m_activeClips[voiceIndex];
      if (voice.voiceId == voiceId) {
        voice.transitionFadeInFrames = schedule.transitionFrames;
        voice.transitionFadeInElapsed = 0;
        voice.transitionFadeInCurve = schedule.transitionCurve;
      } else if (voice.voiceId == pending.outgoingVoiceId &&
                 voice.startOrdinal == pending.outgoingStartOrdinal &&
                 voice.handle == schedule.outgoingHandle && !voice.isStopping) {
        // The outgoing voice fades with the mirrored curve over the same frames, then retires.
        voice.transitionFadeOutFrames = schedule.transitionFrames;
        voice.transitionFadeOutCurve = schedule.transitionCurve;
        voice.transitionFadingOut = true;
        voice.fadeEndsAtProgramEnd = true;
        beginFadeOut(voice, schedule.transitionFrames);
      }
    }
  }
  releaseCommandNode(pending.nodeIndex);
}

void TransportController::dropScheduledStart(size_t index,
                                             StartSettlementOutcome outcome) noexcept {
  const PendingScheduledStart pending = takeScheduledStart(index);
  reportScheduledStartDropped(m_commandNodes[pending.nodeIndex].command, outcome);
  releaseCommandNode(pending.nodeIndex);
}

template <typename Predicate>
void TransportController::cancelScheduledStartsWhere(const Predicate& select) noexcept {
  size_t index = 0;
  while (index < m_scheduledStartCount) {
    if (select(m_scheduledStarts[index])) {
      dropScheduledStart(index, StartSettlementOutcome::ScheduleCancelled);
    } else {
      ++index;
    }
  }
}

void TransportController::resolveScheduledStarts() noexcept {
  const auto endedNaturally = [this](const PendingScheduledStart& pending) noexcept {
    for (size_t index = 0; index < m_naturalEndCount; ++index) {
      if (m_naturalEnds[index].voiceId == pending.sourceVoiceId &&
          m_naturalEnds[index].startOrdinal == pending.sourceStartOrdinal) {
        return true;
      }
    }
    return false;
  };
  // A firing start can cancel others through its choke, so each firing rescans from the start;
  // every pass removes at least one entry.
  size_t index = 0;
  while (index < m_scheduledStartCount) {
    const PendingScheduledStart& pending = m_scheduledStarts[index];
    if (!pending.afterVoice) {
      const int64_t now = m_currentSample.load(std::memory_order_relaxed);
      if (pending.transportSample == now) {
        fireScheduledStart(index);
        index = 0;
      } else if (pending.transportSample < now) {
        dropScheduledStart(index, StartSettlementOutcome::ScheduleMissed);
      } else {
        ++index;
      }
      continue;
    }
    if (endedNaturally(pending)) {
      fireScheduledStart(index);
      index = 0;
      continue;
    }
    // A source that left, was retriggered or began a stop never reaches its end by itself.
    const ActiveClip* source = findVoice(pending.sourceVoiceId, pending.sourceStartOrdinal);
    if (source == nullptr || source->isStopping) {
      dropScheduledStart(index, StartSettlementOutcome::ScheduleCancelled);
    } else {
      ++index;
    }
  }
  m_naturalEndCount = 0;
}

size_t TransportController::nextScheduledSplit(size_t frames) const noexcept {
  size_t split = frames;
  const int64_t now = m_currentSample.load(std::memory_order_relaxed);
  for (size_t index = 0; index < m_scheduledStartCount; ++index) {
    const PendingScheduledStart& pending = m_scheduledStarts[index];
    int64_t offset = -1;
    if (!pending.afterVoice) {
      offset = pending.transportSample - now;
    } else if (const ActiveClip* source =
                   findVoice(pending.sourceVoiceId, pending.sourceStartOrdinal)) {
      offset = outputFramesToProgramEnd(*source, split);
    }
    if (offset > 0 && offset < static_cast<int64_t>(split)) {
      split = static_cast<size_t>(offset);
    }
  }
  return split;
}

uint32_t TransportController::admitStart(const TransportCommand& command,
                                         TransportCommand::Type startType) noexcept {
  if (command.requestTag != 0 && m_startSettlementSequenceExhausted) {
    settleStartPrime(command, false, 0);
    return 0;
  }

  const TransportPosition position = getCurrentPosition();
  const uint32_t voiceId =
      command.startContext ? startVoiceWithMode(command.startContext, command.requestTag) : 0;
  settleStartPrime(command, voiceId != 0,
                   command.startContext ? programStartSample(command.startContext->trimInSamples,
                                                             command.startContext->segmentCount,
                                                             command.startContext->segments)
                                        : 0);

  if (command.requestTag != 0) {
    publishStartSettlement(command.requestTag, command.handle, voiceId, position,
                           voiceId != 0 ? StartSettlementOutcome::Started
                                        : StartSettlementOutcome::ActiveVoiceLimitRejected);
  }
  if (voiceId == 0) {
    return 0;
  }
  postVoiceEvent(TransportEventType::ClipStarted, command.handle, command.requestTag, voiceId,
                 position);

  // Admission is deliberately first. A voice-pool refusal may publish the existing typed
  // rejection event, but it cannot mutate any peer. A choke shares the start's queue slot, so a
  // full queue cannot partially mutate peers either. A choke also cancels the pending scheduled
  // starts of the clips it stops.
  const ClipHandle handle = command.handle;
  if (startType == TransportCommand::Type::StartWithGroupChoke) {
    // Only after the firing voice is live do same-group peers enter their normal configured
    // stop fades. The firing handle is always spared so MonoWithFadeOverlap and other
    // per-handle policies remain authoritative.
    const RoutingGroupIndex group = command.startContext->routingGroup;
    stopVoicesWhere([&](const ActiveClip& peer) {
      return peer.handle != handle && peer.routingGroup == group && !peer.isStopping;
    });
    cancelScheduledStartsWhere([&](const PendingScheduledStart& pending) {
      return pending.handle != handle && pending.routingGroup == group;
    });
  } else if (startType == TransportCommand::Type::StartWithStopOthers) {
    stopVoicesWhere(
        [&](const ActiveClip& peer) { return peer.handle != handle && !peer.isStopping; });
    cancelScheduledStartsWhere(
        [&](const PendingScheduledStart& pending) { return pending.handle != handle; });
  }
  return voiceId;
}

void TransportController::processCommands() {
  detachPendingCommands();
  size_t commandPosition = m_detachedCommandCount;

  const auto forEachVoiceOf = [this](ClipHandle handle, auto&& visit) {
    for (size_t i = 0; i < m_activeClipCount; ++i) {
      if (m_activeClips[i].handle == handle) {
        visit(m_activeClips[i]);
      }
    }
  };

  while (commandPosition != 0) {
    const uint32_t nodeIndex = m_commandScratch[--commandPosition];
    CommandNode& node = m_commandNodes[nodeIndex];
    TransportCommand& cmd = node.command;

    switch (cmd.type) {
    case TransportCommand::Type::Start:
    case TransportCommand::Type::StartWithGroupChoke:
    case TransportCommand::Type::StartWithStopOthers:
      (void)admitStart(cmd, cmd.type);
      break;

    case TransportCommand::Type::Stop:
      // Multi-voice: Stop ALL voice instances for this handle
      stopVoicesWhere([&](const ActiveClip& voice) {
        return voice.handle == cmd.handle && (!voice.isStopping || voice.transitionFadingOut);
      });
      cancelScheduledStartsWhere(
          [&](const PendingScheduledStart& pending) { return pending.handle == cmd.handle; });
      break;

    case TransportCommand::Type::StopAll:
      stopVoicesWhere([](const ActiveClip& voice) {
        return !voice.isStopping || voice.isNaturalEnding || voice.transitionFadingOut;
      });
      cancelScheduledStartsWhere([](const PendingScheduledStart&) { return true; });
      break;

    case TransportCommand::Type::Panic:
      // Panic evicts each voice through the same compaction/lifetime path used
      // by natural completion, operator stops, and same-handle replacement.
      while (m_activeClipCount != 0) {
        retireVoice(m_activeClips[0]);
      }
      cancelScheduledStartsWhere([](const PendingScheduledStart&) { return true; });
      break;

    case TransportCommand::Type::StopOthers:
      // Choke primitive — stop every voice except cmd.handle.
      stopVoicesWhere(
          [&](const ActiveClip& voice) { return voice.handle != cmd.handle && !voice.isStopping; });
      cancelScheduledStartsWhere(
          [&](const PendingScheduledStart& pending) { return pending.handle != cmd.handle; });
      break;

    case TransportCommand::Type::UpdateTrim:
      forEachVoiceOf(cmd.handle, [&](ActiveClip& voice) {
        // Update trim points
        int64_t trimIn = cmd.data.trim.in;
        int64_t trimOut = cmd.data.trim.out;

        voice.trimInSamples = trimIn;
        voice.trimOutSamples = trimOut;

        // Clamp position to new trim range immediately
        // This prevents fade calculation overflow in processAudio()
        if (voice.currentSample < trimIn) {
          voice.currentSample = trimIn;
          voice.sourcePosition = static_cast<double>(trimIn);
          if (voice.source) {
            voice.source->setDemand(trimIn);
          }
        } else if (voice.currentSample >= trimOut) {
          voice.currentSample = trimOut;
          voice.sourcePosition = static_cast<double>(trimOut);
          // Position clamps to OUT; playback stops naturally in processAudio.
        }
      });
      break;

    case TransportCommand::Type::UpdateFade:
      forEachVoiceOf(cmd.handle, [&](ActiveClip& voice) {
        voice.fadeInCurve = cmd.data.fade.inCurve;
        voice.fadeOutCurve = cmd.data.fade.outCurve;

        // Recalculate sample counts (safe to do in audio thread)
        int64_t inSamples = secondsToFrames(cmd.data.fade.inSeconds, m_sampleRate);
        int64_t outSamples = secondsToFrames(cmd.data.fade.outSeconds, m_sampleRate);

        voice.fadeInSamples = inSamples;
        voice.fadeOutSamples = outSamples;
        // Preserve updateClipFades()'s historical meaning for callers that
        // predate the independently configurable operator-stop fields.
        voice.stopFadeOutCurve = cmd.data.fade.outCurve;
        voice.stopFadeOutSamples = outSamples;
      });
      break;

    case TransportCommand::Type::UpdateGain:
      forEachVoiceOf(cmd.handle,
                     [&](ActiveClip& voice) { voice.gainLinear = cmd.data.gain.linear; });
      break;

    case TransportCommand::Type::UpdateLoop:
      forEachVoiceOf(cmd.handle,
                     [&](ActiveClip& voice) { voice.loopEnabled = cmd.data.booleanValue; });
      break;

    case TransportCommand::Type::Restart: {
      // Restart moved onto the audio thread (was a UI-thread mutation
      // of currentSample/reader/isStopping/hasLoopedOnce). Restart ALL voices
      // for the handle back to trim IN, applying the broadcast-safe crossfade.
      int64_t startPosition = 0;
      bool foundAnyVoice = false;
      forEachVoiceOf(cmd.handle, [&](ActiveClip& voice) {
        foundAnyVoice = true;
        // Manual restart re-applies the clip fade-in (user action), unlike
        // auto-loop which suppresses it.
        startPosition = restartVoiceInPlace(voice, true);
      });
      settleStartPrime(cmd, foundAnyVoice, startPosition);

      if (foundAnyVoice) {
        postVoiceEvent(TransportEventType::ClipRestarted, cmd.handle, 0, 0,
                       positionAtSamples(startPosition));
      }
    } break;

    case TransportCommand::Type::Seek: {
      // Position was clamped and the source's first-render pages were pinned
      // on the control thread. Seek every live voice for this handle.
      const int64_t position = cmd.data.seekPosition;
      bool foundAnyVoice = false;
      forEachVoiceOf(cmd.handle, [&](ActiveClip& voice) {
        foundAnyVoice = true;
        voice.currentSample = position;
        voice.sourcePosition = static_cast<double>(position);
        if (voice.source) {
          voice.source->setDemand(position);
        }
      });

      if (!foundAnyVoice) {
        if (cmd.seekSource && cmd.seekPrime.pageMask != 0) {
          cmd.seekSource->releaseCommandPrime(cmd.seekPrime);
        }
        break;
      }

      if (cmd.seekSource && cmd.seekPrime.pageMask != 0) {
        bool replaced = false;
        for (size_t index = 0; index < m_pendingSeekReservationCount; ++index) {
          PendingSeekReservation& pending = m_pendingSeekReservations[index];
          if (pending.source == cmd.seekSource) {
            pending.source->releaseCommandPrime(pending.prime);
            pending = {cmd.handle, cmd.seekSource, cmd.seekPrime, cmd.data.seekPosition};
            replaced = true;
            break;
          }
        }
        if (!replaced) {
          assert(m_pendingSeekReservationCount < MAX_ACTIVE_CLIPS);
          if (m_pendingSeekReservationCount < MAX_ACTIVE_CLIPS) {
            m_pendingSeekReservations[m_pendingSeekReservationCount++] = {
                cmd.handle, cmd.seekSource, cmd.seekPrime, cmd.data.seekPosition};
          } else {
            // The bound is implied by the active-voice ceiling. Retain
            // failure-atomic lifetime behavior even in a corrupted state.
            cmd.seekSource->releaseCommandPrime(cmd.seekPrime);
          }
        }
      }

      postVoiceEvent(TransportEventType::ClipSeeked, cmd.handle, 0, 0, positionAtSamples(position));
    } break;

    case TransportCommand::Type::UpdateMetadata:
      // Full metadata batch applied on the audio thread. Fade sample
      // counts and linear gain were precomputed on the UI thread.
      forEachVoiceOf(cmd.handle, [&](ActiveClip& clip) {
        const bool segmentProgramChanged =
            clip.segmentCount != cmd.data.metadata.segmentCount ||
            !std::equal(clip.segments.begin(),
                        clip.segments.begin() +
                            std::min(clip.segmentCount, cmd.data.metadata.segmentCount),
                        cmd.data.metadata.segments.begin());
        if (segmentProgramChanged) {
          clip.segmentCount = cmd.data.metadata.segmentCount;
          clip.segments = cmd.data.metadata.segments;
          resetSegmentCursor(clip);
          const int64_t startPosition =
              clip.segmentCount == 0 ? cmd.data.metadata.trimIn : clip.segments[0].startSample;
          clip.currentSample = startPosition;
          clip.sourcePosition = static_cast<double>(startPosition);
          resetStopFade(clip);
          clip.endedNaturally = false;
          if (clip.source) {
            clip.source->setDemand(startPosition);
          }
        }
        clip.trimInSamples = cmd.data.metadata.trimIn;
        clip.trimOutSamples = cmd.data.metadata.trimOut;
        clip.fadeInCurve = cmd.data.metadata.fadeInCurve;
        clip.fadeOutCurve = cmd.data.metadata.fadeOutCurve;
        clip.fadeInSamples = cmd.data.metadata.fadeInSamples;
        clip.fadeOutSamples = cmd.data.metadata.fadeOutSamples;
        clip.stopFadeOutSamples = cmd.data.metadata.stopFadeOutSamples;
        clip.stopFadeOutCurve = cmd.data.metadata.stopFadeOutCurve;
        clip.loopEnabled = cmd.data.metadata.loopEnabled;
        clip.gainLinear = cmd.data.metadata.gainLinear;
        clip.muted = cmd.data.metadata.muted;
        clip.panLeftGain = cmd.data.metadata.panLeftGain;
        clip.panRightGain = cmd.data.metadata.panRightGain;
        clip.playbackRate = cmd.data.metadata.playbackRate;
        clip.playDelayFrames = cmd.data.metadata.playDelayFrames;
        if (clip.playDelayFramesRemaining > 0) {
          clip.playDelayFramesRemaining = cmd.data.metadata.playDelayFrames;
        }
        clip.routingGroup = cmd.data.metadata.routingGroup;
        // Keep the voice's filter and dynamics state: EQ and width glide to
        // the new program instead of restarting from silence.
        clip.dspProcessor.transitionTo(*cmd.dspProcessor);
        configureVoiceRouting(static_cast<size_t>(&clip - m_activeClips.data()), clip.routingGroup,
                              clip.numChannels,
                              shouldPanMonoToStereo(clip.routingGroup, clip.numChannels));
      });
      break;

    case TransportCommand::Type::Pause:
      forEachVoiceOf(cmd.handle, [&](ActiveClip& voice) {
        if (voice.isStopping || voice.pauseHold) {
          return;
        }
        voice.pauseHold = true;
        if (voice.playDelayFramesRemaining > 0) {
          // Nothing is audible yet: hold at once; the delay countdown freezes with the voice.
          voice.pauseRampIndex = 0;
        }
        if (voice.pauseRampIndex == 0) {
          postHoldEvent(TransportEventType::ClipPaused, voice);
        }
      });
      break;

    case TransportCommand::Type::Resume:
      forEachVoiceOf(cmd.handle, [&](ActiveClip& voice) {
        if (voice.pauseHold && !voice.isStopping) {
          resumeVoice(voice);
        }
      });
      break;

    case TransportCommand::Type::ScheduledStart:
      // A held node stays owned until the schedule fires or is dropped.
      if (acceptScheduledStart(nodeIndex)) {
        incrementIngressCounter(m_ingressProcessed);
        continue;
      }
      break;

    case TransportCommand::Type::CancelScheduledStart:
      cancelScheduledStartsWhere([&](const PendingScheduledStart& pending) {
        return pending.requestTag == cmd.requestTag;
      });
      break;
    case TransportCommand::Type::SetClipLevelTargets:
      applyClipLevelTargets(cmd);
      break;

    default:
      break;
    }

    incrementIngressCounter(m_ingressProcessed);
    releaseCommandNode(nodeIndex);
  }
}

void TransportController::releaseCommandNode(uint32_t nodeIndex) noexcept {
  CommandNode& node = m_commandNodes[nodeIndex];
  TransportCommand& cmd = node.command;
  if (cmd.loopAnchorSource != nullptr) {
    cmd.loopAnchorSource->commitLoopAnchorTransition(cmd.loopAnchorTransition);
    cmd.loopAnchorSource = nullptr;
  }
  if (cmd.sourceLifetime) {
    m_sourceRegistry.releaseSourceCommand(cmd.sourceLifetime);
    cmd.sourceLifetime = nullptr;
  }
  // Detach the link before making this slot available.  The retained
  // shared_ptr payload is intentionally left for the next producer to
  // destroy, never on the audio thread.
  node.next = UINT32_MAX;
  node.ownership.store(0, std::memory_order_release);
}

void TransportController::releasePendingStartReservations() noexcept {
  // A Start prime must stay pinned until the consuming voice has
  // actually read past the primed page. Releasing one block too early lets a
  // competing command (seek/restart) retire the page before the first render
  // consumed it, producing a silent-buffer underrun on the restart.
  size_t kept = 0;
  for (size_t index = 0; index < m_pendingStartReservationCount; ++index) {
    PendingStartReservation& pending = m_pendingStartReservations[index];
    if (pending.source == nullptr || pending.prime.pageMask == 0) {
      continue;
    }
    const int64_t primeEnd =
        pending.primedStart + static_cast<int64_t>(StreamingClipSource::kPageFrames);
    bool consumed = true;
    for (size_t voice = 0; voice < m_activeClipCount; ++voice) {
      const ActiveClip& clip = m_activeClips[voice];
      if (clip.handle == 0 || clip.source.get() != pending.source) {
        continue;
      }
      // The primed page is consumed once every voice on this source has read
      // past its end (sourcePosition is the fractional source cursor).
      if (clip.sourcePosition < static_cast<double>(primeEnd)) {
        consumed = false;
        break;
      }
    }
    if (consumed) {
      pending.source->releaseCommandPrime(pending.prime);
      pending = {};
    } else {
      m_pendingStartReservations[kept++] = pending;
    }
  }
  m_pendingStartReservationCount = kept;
}

void TransportController::releasePendingSeekReservations() noexcept {
  // Same consumption rule for accepted seeks — the seek prime pins the
  // first-render page and must survive until the sought voice reads past it.
  size_t kept = 0;
  for (size_t index = 0; index < m_pendingSeekReservationCount; ++index) {
    PendingSeekReservation& pending = m_pendingSeekReservations[index];
    if (pending.source == nullptr || pending.prime.pageMask == 0) {
      continue;
    }
    const int64_t primeEnd =
        pending.primedStart + static_cast<int64_t>(StreamingClipSource::kPageFrames);
    bool consumed = true;
    for (size_t voice = 0; voice < m_activeClipCount; ++voice) {
      const ActiveClip& clip = m_activeClips[voice];
      if (clip.source.get() != pending.source || clip.handle != pending.handle ||
          clip.sourcePosition >= static_cast<double>(primeEnd)) {
        continue;
      }
      consumed = false;
      break;
    }
    if (consumed) {
      pending.source->releaseCommandPrime(pending.prime);
      pending = {};
    } else {
      m_pendingSeekReservations[kept++] = pending;
    }
  }
  m_pendingSeekReservationCount = kept;
}

size_t TransportController::countActiveVoices(ClipHandle handle) const {
  size_t count = 0;
  for (size_t i = 0; i < m_activeClipCount; ++i) {
    if (m_activeClips[i].handle == handle) {
      ++count;
    }
  }
  return count;
}

ActiveClip* TransportController::findOldestVoice(ClipHandle handle) {
  ActiveClip* oldest = nullptr;
  for (size_t i = 0; i < m_activeClipCount; ++i) {
    ActiveClip& candidate = m_activeClips[i];
    if (candidate.handle != handle) {
      continue;
    }
    if (oldest == nullptr || candidate.startSample < oldest->startSample ||
        (candidate.startSample == oldest->startSample &&
         isLaterStartOrdinal(oldest->startOrdinal, candidate.startOrdinal))) {
      oldest = &candidate;
    }
  }
  return oldest;
}

uint64_t TransportController::allocateVoiceStartOrdinal() noexcept {
  constexpr uint64_t kSerialHalfRange = uint64_t{1} << 63;
  if (m_activeClipCount != 0) {
    uint64_t oldestOrdinal = m_activeClips[0].startOrdinal;
    for (size_t index = 1; index < m_activeClipCount; ++index) {
      const uint64_t candidate = m_activeClips[index].startOrdinal;
      if (isLaterStartOrdinal(oldestOrdinal, candidate)) {
        oldestOrdinal = candidate;
      }
    }

    if (m_nextVoiceStartOrdinal - oldestOrdinal >= kSerialHalfRange) {
      for (size_t index = 0; index < m_activeClipCount; ++index) {
        m_voiceStartOrdinalScratch[index] = m_activeClips[index].startOrdinal;
      }
      for (size_t index = 0; index < m_activeClipCount; ++index) {
        uint64_t rank = 0;
        for (size_t other = 0; other < m_activeClipCount; ++other) {
          if (isLaterStartOrdinal(m_voiceStartOrdinalScratch[index],
                                  m_voiceStartOrdinalScratch[other])) {
            ++rank;
          }
        }
        m_activeClips[index].startOrdinal = rank;
      }
      m_nextVoiceStartOrdinal = static_cast<uint64_t>(m_activeClipCount);
    }
  }

  const uint64_t ordinal = m_nextVoiceStartOrdinal;
  ++m_nextVoiceStartOrdinal;
  return ordinal;
}

int64_t TransportController::restartVoiceInPlace(ActiveClip& clip, bool crossfade) {
  // Reset a live voice to its first programmed source window and
  // cancel any fade-out in progress.
  resetSegmentCursor(clip);
  const int64_t startPosition = playbackWindowStart(clip);
  clip.currentSample = startPosition;
  clip.sourcePosition = static_cast<double>(startPosition);
  clip.playDelayFramesRemaining = clip.playDelayFrames;
  clip.endedNaturally = false;
  if (clip.source) {
    clip.source->setDemand(startPosition);
  }
  resetStopFade(clip);
  clip.hasLoopedOnce = false;
  clip.concealing = false;
  clip.concealFadeInRemaining = 0;
  clip.transitionFadeInFrames = 0;
  clip.transitionFadeInElapsed = 0;
  // Broadcast-safe restart crossfade to avoid a click at the reset point.
  clip.isRestarting = crossfade;
  clip.restartFadeFramesRemaining = crossfade ? static_cast<int64_t>(m_restartCrossfadeSamples) : 0;
  clip.pauseHold = false;
  clip.pauseRampIndex = m_pauseRampFrames;
  return startPosition;
}

uint32_t TransportController::retriggerVoice(ActiveClip& voice, VoiceMode mode, StartRequestTag tag,
                                             bool crossfade) {
  restartVoiceInPlace(voice, crossfade);
  voice.startRequestTag = tag;
  voice.startOrdinal = allocateVoiceStartOrdinal();
  voice.startSample = m_currentSample.load(std::memory_order_relaxed);
  voice.voiceMode = mode;
  return voice.voiceId;
}

uint32_t
TransportController::startVoiceWithMode(const std::shared_ptr<ClipPlaybackContext>& context,
                                        StartRequestTag requestTag) {
  if (!context)
    return 0;

  const auto addVoice = [this, &context, requestTag]() -> uint32_t {
    if (!addActiveClip(context, requestTag))
      return 0;
    return m_activeClips[m_activeClipCount - 1].voiceId;
  };

  const ClipHandle handle = context->handle;
  const VoiceMode mode = context->voiceMode;

  switch (mode) {
  case VoiceMode::Polyphonic:
    return addVoice();

  case VoiceMode::MonoStrict: {
    ActiveClip* primary = nullptr;
    for (size_t i = 0; i < m_activeClipCount; ++i) {
      if (m_activeClips[i].handle == handle) {
        primary = &m_activeClips[i];
        break;
      }
    }
    if (!primary)
      return addVoice();

    // removeActiveVoice() moves only higher slots into the freed one, so the first voice of the
    // handle never moves while every later one is removed.
    for (size_t i = m_activeClipCount; i-- > 0;) {
      if (m_activeClips[i].handle == handle && &m_activeClips[i] != primary) {
        removeActiveVoice(m_activeClips[i].voiceId);
      }
    }
    return retriggerVoice(*primary, mode, requestTag, false);
  }

  case VoiceMode::MonoWithFadeOverlap: {
    ActiveClip* live = nullptr;
    for (size_t i = 0; i < m_activeClipCount; ++i) {
      if (m_activeClips[i].handle == handle && !m_activeClips[i].isStopping) {
        live = &m_activeClips[i];
        break;
      }
    }
    if (!live)
      return addVoice();

    return retriggerVoice(*live, mode, requestTag, true);
  }
  }

  return addVoice();
}

bool TransportController::shouldPanMonoToStereo(RoutingGroupIndex group,
                                                uint16_t numChannels) const noexcept {
  return numChannels == 1 && m_config.maxSourceChannels > 1 && group < m_config.numGroups &&
         m_routingMatrix->groupOutputWidth(group) >= 2;
}

void TransportController::configureVoiceRouting(size_t voiceIndex, RoutingGroupIndex group,
                                                uint16_t numChannels,
                                                bool panMonoToStereo) noexcept {
  m_activeClips[voiceIndex].routingPansMonoToStereo = panMonoToStereo;
  const size_t laneBase = voiceIndex * m_config.maxSourceChannels;
  const uint16_t renderedChannels = panMonoToStereo ? 2 : numChannels;
  for (uint32_t lane = 0; lane < m_config.maxSourceChannels; ++lane) {
    const bool activeLane = lane < renderedChannels;
    const auto routeGroup = activeLane ? group : UNASSIGNED_GROUP;
    const auto output =
        activeLane ? static_cast<RoutingOutputIndex>(lane) : static_cast<RoutingOutputIndex>(0);
    (void)m_routingMatrix->setTransportChannelRoute(
        static_cast<RoutingChannelIndex>(laneBase + lane), routeGroup, output);
  }
}

uint32_t TransportController::allocateVoiceId(uint32_t ignoredVoiceId) noexcept {
  uint32_t nextVoiceId = m_nextVoiceId;
  for (size_t attempt = 0; attempt <= MAX_ACTIVE_CLIPS; ++attempt) {
    uint32_t candidate = nextVoiceId;
    if (candidate == 0) {
      candidate = 1;
    }
    nextVoiceId = candidate == std::numeric_limits<uint32_t>::max() ? 1 : candidate + 1;

    bool inUse = ignoredVoiceId != 0 && candidate == ignoredVoiceId;
    for (size_t active = 0; !inUse && active < m_activeClipCount; ++active) {
      inUse = m_activeClips[active].voiceId == candidate;
    }
    if (!inUse) {
      m_nextVoiceId = nextVoiceId;
      return candidate;
    }
  }
  return 0;
}
bool TransportController::addActiveClip(const std::shared_ptr<ClipPlaybackContext>& context,
                                        StartRequestTag requestTag) {
  if (!context) {
    return false;
  }

  const ClipHandle handle = context->handle;
  const size_t currentVoiceCount = countActiveVoices(handle);
  const size_t maxVoices = m_maxVoicesPerClip.load(std::memory_order_relaxed);
  uint32_t replacementVoiceId = 0;
  if (currentVoiceCount >= maxVoices) {
    ActiveClip* oldest = findOldestVoice(handle);
    if (oldest == nullptr) {
      return false;
    }
    replacementVoiceId = oldest->voiceId;
  }

  // Pending scheduled starts each hold one voice of the pool (the firing one has released its
  // own reservation before it is admitted).
  if (m_activeClipCount + m_scheduledStartCount >= m_config.maxActiveVoices &&
      replacementVoiceId == 0) {
    postVoiceEvent(TransportEventType::ActiveClipLimitReached, handle, requestTag, 0,
                   getCurrentPosition());
    return false;
  }

  // Preflight every refusal condition before changing the live voice set.
  const uint32_t voiceId = allocateVoiceId(replacementVoiceId);
  if (voiceId == 0) {
    return false;
  }

  // The incoming source pin is acquired before same-handle replacement drops
  // the old pin, so unregister cannot observe a transient zero.
  m_sourceRegistry.retainActiveSource(context->sourceLifetime);
  if (replacementVoiceId != 0) {
    removeActiveVoice(replacementVoiceId);
  }

  const uint64_t startOrdinal = allocateVoiceStartOrdinal();

  // Initialize clip with immutable context - NO MUTEX NEEDED HERE
  const size_t voiceIndex = m_activeClipCount++;
  ActiveClip& clip = m_activeClips[voiceIndex];
  const size_t laneBase = voiceIndex * m_config.maxSourceChannels;
  for (size_t lane = 0; lane < m_config.maxSourceChannels; ++lane) {
    m_clipChannelPointers[laneBase + lane] = m_clipChannelBuffers[laneBase + lane].data();
  }
  clip.segmentCount = context->segmentCount;
  clip.segments = context->segments;
  resetSegmentCursor(clip);
  const int64_t startPosition =
      clip.segmentCount == 0 ? context->trimInSamples : clip.segments[0].startSample;
  clip.sourcePosition = static_cast<double>(startPosition);
  clip.handle = handle;
  clip.voiceId = voiceId;
  clip.startRequestTag = requestTag;
  clip.startOrdinal = startOrdinal;
  clip.startSample = m_currentSample.load(std::memory_order_relaxed);
  clip.currentSample = startPosition;

  // Initialize trim points
  clip.trimInSamples = context->trimInSamples;
  clip.trimOutSamples = context->trimOutSamples;

  // Initialize fade settings
  clip.fadeInCurve = context->fadeInCurve;
  clip.fadeOutCurve = context->fadeOutCurve;

  // Calculate and store fade sample counts.
  const int64_t fadeInSampleCount = secondsToFrames(context->fadeInSeconds, m_sampleRate);
  const int64_t fadeOutSampleCount = secondsToFrames(context->fadeOutSeconds, m_sampleRate);
  const int64_t stopFadeOutSampleCount = secondsToFrames(context->stopFadeOutSeconds, m_sampleRate);
  clip.fadeInSamples = fadeInSampleCount;
  clip.fadeOutSamples = fadeOutSampleCount;
  clip.stopFadeOutCurve = context->stopFadeOutCurve;
  clip.stopFadeOutSamples = stopFadeOutSampleCount;

  // A muted start must remain silent from its first frame. Unmuting later
  // ramps from zero through the normal gain-smoothing path.
  clip.gainLinear = context->gainLinear;
  clip.gainCurrent = context->muted ? 0.0f : context->gainLinear;
  clip.gainRampIncrement = m_clipGainRampIncrement;

  // Initialize loop mode
  clip.muted = context->muted;
  clip.panLeftGain = context->panLeftGain;
  clip.panRightGain = context->panRightGain;
  clip.playbackRate = context->playbackRate;
  clip.playDelayFrames = context->playDelayFrames;
  clip.playDelayFramesRemaining = context->playDelayFrames;
  clip.loopEnabled = context->loopEnabled;

  clip.source = context->source; // Store shared_ptr (maintains reference count)
  clip.streamingSource = context->streamingSource;
  clip.streamingDemandIndex = 0;
  clip.sourceLifetime = context->sourceLifetime;
  clip.numChannels = context->numChannels;
  clip.fileLengthSamples = context->fileLengthSamples;
  clip.voiceMode = context->voiceMode;
  clip.routingGroup = context->routingGroup;
  clip.dspProcessor = context->dspProcessor;
  configureVoiceRouting(voiceIndex, clip.routingGroup, clip.numChannels,
                        shouldPanMonoToStereo(clip.routingGroup, clip.numChannels));
  resetStopFade(clip);

  // Initialize restart crossfade state
  clip.isRestarting = false;
  clip.endedNaturally = false;
  clip.restartFadeFramesRemaining = 0;
  clip.pauseHold = false;
  clip.pauseRampIndex = m_pauseRampFrames;

  // Initialize loop state
  clip.hasLoopedOnce = false;
  clip.concealing = false;
  clip.concealFadeInRemaining = 0;
  clip.transitionFadeInFrames = 0;
  clip.transitionFadeInElapsed = 0;

  // Prime the streaming prefetcher at the first programmed source window
  // (no-op for prepared sources; reads remain position-explicit).
  if (clip.source) {
    clip.source->setDemand(startPosition);
  }
  return true;
}

void TransportController::removeActiveVoice(uint32_t voiceId) {
  for (size_t i = 0; i < m_activeClipCount; ++i) {
    if (m_activeClips[i].voiceId == voiceId) {
      SourceCommandLifetime* removedLifetime = m_activeClips[i].sourceLifetime;
      StreamingClipSource* removedSource = m_activeClips[i].streamingSource;
      if (removedSource != nullptr) {
        bool stillActive = false;
        for (size_t other = 0; other < m_activeClipCount; ++other) {
          if (other != i && m_activeClips[other].streamingSource == removedSource) {
            stillActive = true;
            break;
          }
        }
        if (!stillActive) {
          removedSource->beginVoiceDemands();
          removedSource->publishVoiceDemands();
        }
      }
      // Remove by moving the last voice into this slot. Every ActiveClip field
      // is audio-thread-only plain state, so the defaulted move carries the
      // whole voice, including its gain ramp and source references.
      if (i < m_activeClipCount - 1) {
        ActiveClip& dest = m_activeClips[i];
        dest = std::move(m_activeClips[m_activeClipCount - 1]);
        configureVoiceRouting(i, dest.routingGroup, dest.numChannels, dest.routingPansMonoToStereo);
      }
      const size_t vacatedLaneBase = (m_activeClipCount - 1) * m_config.maxSourceChannels;
      for (size_t lane = 0; lane < m_config.maxSourceChannels; ++lane) {
        m_clipChannelPointers[vacatedLaneBase + lane] = nullptr;
      }
      configureVoiceRouting(m_activeClipCount - 1, UNASSIGNED_GROUP, 0, false);
      m_activeClips[m_activeClipCount - 1].source.reset();
      m_activeClips[m_activeClipCount - 1].streamingSource = nullptr;
      m_activeClips[m_activeClipCount - 1].streamingDemandIndex = 0;
      m_activeClips[m_activeClipCount - 1].sourceLifetime = nullptr;
      --m_activeClipCount;
      m_sourceRegistry.releaseActiveSource(removedLifetime);
      return;
    }
  }
}

void TransportController::incrementIngressCounter(std::atomic<uint64_t>& counter) noexcept {
  const uint64_t previous = counter.fetch_add(1, std::memory_order_relaxed);
  if (previous >= UINT32_MAX)
    counter.fetch_sub(1, std::memory_order_relaxed);
}

void TransportController::detachPendingCommands() noexcept {
  const uint32_t head = m_pendingCommandHead.exchange(UINT32_MAX, std::memory_order_acquire);
  size_t count = 0;
  for (uint32_t index = head; index != UINT32_MAX && count < MAX_COMMANDS;
       index = m_commandNodes[index].next)
    m_commandScratch[count++] = index;
  m_detachedCommandCount = count;
}

void TransportController::publishVoiceSnapshot() noexcept {
  ActiveVoiceSnapshot& snapshot = m_voiceSnapshotScratch;
  snapshot.entryCount = 0;
  snapshot.totalActiveVoiceCount = static_cast<uint32_t>(m_activeClipCount);
  snapshot.publicationSequence = incrementSaturated(m_voiceSnapshotSequence);
  m_voiceSnapshotSequence = snapshot.publicationSequence;

  for (size_t voiceIndex = 0; voiceIndex < m_activeClipCount; ++voiceIndex) {
    const ActiveClip& voice = m_activeClips[voiceIndex];
    uint32_t entryIndex = 0;
    while (entryIndex < snapshot.entryCount &&
           snapshot.entries[entryIndex].handle != voice.handle) {
      ++entryIndex;
    }

    if (entryIndex == snapshot.entryCount) {
      if (snapshot.entryCount >= kActiveVoiceSnapshotCapacity) {
        break;
      }
      ++snapshot.entryCount;
      ActiveVoiceSnapshotEntry& entry = snapshot.entries[entryIndex];
      entry = {};
      entry.handle = voice.handle;
      entry.state = PlaybackState::Stopping;
      m_voiceSnapshotHasNewest[entryIndex] = false;
      m_voiceSnapshotNewestStartOrdinal[entryIndex] = 0;
    }

    ActiveVoiceSnapshotEntry& entry = snapshot.entries[entryIndex];
    ++entry.activeVoiceCount;
    if (!voice.isStopping && !voice.pauseHold) {
      entry.state = PlaybackState::Playing;
    } else if (!voice.isStopping && entry.state != PlaybackState::Playing) {
      entry.state = PlaybackState::Paused;
    }

    if (!m_voiceSnapshotHasNewest[entryIndex] || voice.startSample > entry.newestStartSample ||
        (voice.startSample == entry.newestStartSample &&
         isLaterStartOrdinal(voice.startOrdinal, m_voiceSnapshotNewestStartOrdinal[entryIndex]))) {
      entry.newestVoiceId = voice.voiceId;
      entry.newestStartRequestTag = voice.startRequestTag;
      entry.newestVoiceStopping = voice.isStopping ? 1 : 0;
      entry.newestVoiceLoopEnabled = voice.loopEnabled ? 1 : 0;
      entry.newestStartSample = voice.startSample;
      entry.newestTrimInSamples = voice.trimInSamples;
      entry.newestTrimOutSamples = voice.trimOutSamples;
      entry.newestPosition = positionAtSamples(voice.currentSample);
      m_voiceSnapshotHasNewest[entryIndex] = true;
      m_voiceSnapshotNewestStartOrdinal[entryIndex] = voice.startOrdinal;
    }
  }

  const uint64_t oddRevision = m_voiceSnapshotRevision + 1;
  m_voiceSnapshotRevision = oddRevision;
  m_publishedVoiceSnapshot.revision.store(oddRevision, std::memory_order_release);
  m_publishedVoiceSnapshot.publicationSequence.store(snapshot.publicationSequence,
                                                     std::memory_order_release);
  m_publishedVoiceSnapshot.entryCount.store(snapshot.entryCount, std::memory_order_release);
  m_publishedVoiceSnapshot.totalActiveVoiceCount.store(snapshot.totalActiveVoiceCount,
                                                       std::memory_order_release);

  for (uint32_t index = 0; index < snapshot.entryCount; ++index) {
    const ActiveVoiceSnapshotEntry& source = snapshot.entries[index];
    AtomicActiveVoiceSnapshotEntry& destination = m_publishedVoiceSnapshot.entries[index];
    destination.handle.store(source.handle, std::memory_order_release);
    destination.activeVoiceCount.store(source.activeVoiceCount, std::memory_order_release);
    destination.newestVoiceId.store(source.newestVoiceId, std::memory_order_release);
    destination.newestStartRequestTag.store(source.newestStartRequestTag,
                                            std::memory_order_release);
    destination.state.store(static_cast<uint8_t>(source.state), std::memory_order_release);
    destination.newestVoiceStopping.store(source.newestVoiceStopping, std::memory_order_release);
    destination.newestVoiceLoopEnabled.store(source.newestVoiceLoopEnabled,
                                             std::memory_order_release);
    destination.newestStartSample.store(source.newestStartSample, std::memory_order_release);
    destination.newestTrimInSamples.store(source.newestTrimInSamples, std::memory_order_release);
    destination.newestTrimOutSamples.store(source.newestTrimOutSamples, std::memory_order_release);
    destination.newestPositionSamples.store(source.newestPosition.samples,
                                            std::memory_order_release);
    destination.newestPositionSecondsBits.store(
        std::bit_cast<uint64_t>(source.newestPosition.seconds), std::memory_order_release);
    destination.newestPositionBeatsBits.store(std::bit_cast<uint64_t>(source.newestPosition.beats),
                                              std::memory_order_release);
  }

  const uint64_t evenRevision = m_voiceSnapshotRevision + 1;
  m_voiceSnapshotRevision = evenRevision;
  m_publishedVoiceSnapshot.revision.store(evenRevision, std::memory_order_release);
}

void TransportController::publishStartSettlement(StartRequestTag requestTag, ClipHandle handle,
                                                 uint32_t voiceId, TransportPosition position,
                                                 StartSettlementOutcome outcome) noexcept {
  if (requestTag == 0 || m_startSettlementSequenceExhausted) {
    return;
  }

  StartSettlementSnapshot& snapshot = m_startSettlementScratch;
  const uint64_t sequence = m_startSettlementSequence + 1;
  m_startSettlementSequence = sequence;

  uint32_t destinationIndex = snapshot.entryCount;
  if (snapshot.entryCount == kStartSettlementSnapshotCapacity) {
    for (size_t index = 1; index < kStartSettlementSnapshotCapacity; ++index) {
      snapshot.entries[index - 1] = snapshot.entries[index];
    }
    destinationIndex = static_cast<uint32_t>(kStartSettlementSnapshotCapacity - 1);
    snapshot.overwrittenCount = incrementSaturated(snapshot.overwrittenCount);
  } else {
    ++snapshot.entryCount;
  }

  StartSettlementRecord& record = snapshot.entries[destinationIndex];
  record = {};
  record.sequence = sequence;
  record.requestTag = requestTag;
  record.handle = handle;
  record.voiceId = voiceId;
  record.position = position;
  record.outcome = outcome;
  snapshot.oldestSequence = snapshot.entries[0].sequence;
  snapshot.latestSequence = sequence;
  if (sequence == std::numeric_limits<uint64_t>::max()) {
    snapshot.sequenceExhausted = 1;
    m_startSettlementSequenceExhausted = true;
  }

  const uint64_t oddRevision = m_startSettlementRevision + 1;
  m_startSettlementRevision = oddRevision;
  m_publishedStartSettlements.revision.store(oddRevision, std::memory_order_release);
  m_publishedStartSettlements.schemaVersion.store(snapshot.schemaVersion,
                                                  std::memory_order_release);
  m_publishedStartSettlements.entryCount.store(snapshot.entryCount, std::memory_order_release);
  m_publishedStartSettlements.sequenceExhausted.store(snapshot.sequenceExhausted,
                                                      std::memory_order_release);
  for (size_t index = 0; index < std::size(snapshot.reserved); ++index) {
    m_publishedStartSettlements.reserved[index].store(snapshot.reserved[index],
                                                      std::memory_order_release);
  }
  m_publishedStartSettlements.oldestSequence.store(snapshot.oldestSequence,
                                                   std::memory_order_release);
  m_publishedStartSettlements.latestSequence.store(snapshot.latestSequence,
                                                   std::memory_order_release);
  m_publishedStartSettlements.overwrittenCount.store(snapshot.overwrittenCount,
                                                     std::memory_order_release);

  for (size_t index = 0; index < kStartSettlementSnapshotCapacity; ++index) {
    const StartSettlementRecord& source = snapshot.entries[index];
    AtomicStartSettlementRecord& destination = m_publishedStartSettlements.entries[index];
    destination.sequence.store(source.sequence, std::memory_order_release);
    destination.requestTag.store(source.requestTag, std::memory_order_release);
    destination.handle.store(source.handle, std::memory_order_release);
    destination.voiceId.store(source.voiceId, std::memory_order_release);
    destination.positionSamples.store(source.position.samples, std::memory_order_release);
    destination.positionSecondsBits.store(std::bit_cast<uint64_t>(source.position.seconds),
                                          std::memory_order_release);
    destination.positionBeatsBits.store(std::bit_cast<uint64_t>(source.position.beats),
                                        std::memory_order_release);
    destination.outcome.store(static_cast<uint8_t>(source.outcome), std::memory_order_release);
  }

  const uint64_t evenRevision = m_startSettlementRevision + 1;
  m_startSettlementRevision = evenRevision;
  m_publishedStartSettlements.revision.store(evenRevision, std::memory_order_release);
}

void TransportController::postTransportEvent(const TransportEvent& sourceEvent) noexcept {
  TransportEvent event = sourceEvent;
  m_callbackAttemptedSequence = incrementSaturated(m_callbackAttemptedSequence);
  event.sequence = m_callbackAttemptedSequence;

  const size_t writeIdx = m_callbackWriteIndex.load(std::memory_order_relaxed);
  const size_t nextIdx = (writeIdx + 1) & (CALLBACK_QUEUE_SIZE - 1);

  if (nextIdx == m_callbackReadIndex.load(std::memory_order_acquire)) {
    m_callbackDroppedCount = incrementSaturated(m_callbackDroppedCount);
    m_callbackLastDroppedSequence = event.sequence;
    return;
  }

  m_eventRing[writeIdx] = event;
  m_callbackWriteIndex.store(nextIdx, std::memory_order_release);
  m_callbackPostedSequence = event.sequence;
}

void TransportController::publishCallbackTelemetry() noexcept {
  const uint64_t oddRevision = m_callbackTelemetryRevision + 1;
  m_callbackTelemetryRevision = oddRevision;
  m_publishedCallbackTelemetry.revision.store(oddRevision, std::memory_order_release);
  m_publishedCallbackTelemetry.lastAttemptedSequence.store(m_callbackAttemptedSequence,
                                                           std::memory_order_release);
  m_publishedCallbackTelemetry.lastPostedSequence.store(m_callbackPostedSequence,
                                                        std::memory_order_release);
  m_publishedCallbackTelemetry.cumulativeDroppedCount.store(m_callbackDroppedCount,
                                                            std::memory_order_release);
  m_publishedCallbackTelemetry.lastDroppedSequence.store(m_callbackLastDroppedSequence,
                                                         std::memory_order_release);
  m_publishedCallbackTelemetry.activeVoiceSnapshotSequence.store(m_voiceSnapshotSequence,
                                                                 std::memory_order_release);
  const uint64_t evenRevision = m_callbackTelemetryRevision + 1;
  m_callbackTelemetryRevision = evenRevision;
  m_publishedCallbackTelemetry.revision.store(evenRevision, std::memory_order_release);
}

float TransportController::calculateFadeGain(float normalizedPosition, FadeCurve curve) const {
  switch (curve) {
  case FadeCurve::Linear:
    return normalizedPosition; // y = x

  case FadeCurve::EqualPower: {
    const float argument = normalizedPosition * static_cast<float>(M_PI_2);
    return static_cast<float>(orpheus::pinned::sin(static_cast<double>(argument)));
  }

  case FadeCurve::Exponential:
    return normalizedPosition * normalizedPosition; // y = x²

  default:
    return normalizedPosition; // Fallback to linear
  }
}

// ============================================================================
// ITU-R BS.775-3 Downmix Helper Functions
// Standard coefficients for multi-channel to stereo conversion
// ============================================================================

/// ITU-R BS.775-3 standard downmix coefficients
/// These values ensure energy-preserving downmix from surround to stereo
static constexpr float DOWNMIX_CENTER = 0.7071067811865476f;   // 1/sqrt(2) = -3dB
static constexpr float DOWNMIX_SURROUND = 0.7071067811865476f; // 1/sqrt(2) = -3dB

float TransportController::applyDownmixLeft(const float* src, size_t frame, size_t numCh) const {
  // ITU-R BS.775-3 downmix to left channel
  // Standard 5.1 layout: L=0, R=1, C=2, LFE=3, Ls=4, Rs=5
  // Formula: L_out = L + 0.707*C + 0.707*Ls

  if (numCh < 3) {
    // Mono or stereo - just return left channel (or mono)
    return src[frame * numCh];
  }

  if (numCh < 6) {
    // 3-5 channels (unusual layouts) - simple left-weighted average
    float sum = 0.0f;
    for (size_t ch = 0; ch < numCh; ch += 2) {
      sum += src[frame * numCh + ch];
    }
    return sum / static_cast<float>((numCh + 1) / 2);
  }

  // 5.1 or higher: Full ITU-R BS.775-3 downmix
  float L = src[frame * numCh + 0];  // Left
  float C = src[frame * numCh + 2];  // Center
  float Ls = src[frame * numCh + 4]; // Left Surround

  // Note: LFE (channel 3) typically excluded from stereo downmix per spec
  return L + DOWNMIX_CENTER * C + DOWNMIX_SURROUND * Ls;
}

float TransportController::applyDownmixRight(const float* src, size_t frame, size_t numCh) const {
  // ITU-R BS.775-3 downmix to right channel
  // Standard 5.1 layout: L=0, R=1, C=2, LFE=3, Ls=4, Rs=5
  // Formula: R_out = R + 0.707*C + 0.707*Rs

  if (numCh < 2) {
    // Mono - return the single channel
    return src[frame * numCh];
  }

  if (numCh < 3) {
    // Stereo - return right channel
    return src[frame * numCh + 1];
  }

  if (numCh < 6) {
    // 3-5 channels (unusual layouts) - simple right-weighted average
    float sum = 0.0f;
    for (size_t ch = 1; ch < numCh; ch += 2) {
      sum += src[frame * numCh + ch];
    }
    return sum / static_cast<float>(numCh / 2);
  }

  // 5.1 or higher: Full ITU-R BS.775-3 downmix
  float R = src[frame * numCh + 1];  // Right
  float C = src[frame * numCh + 2];  // Center
  float Rs = src[frame * numCh + 5]; // Right Surround

  // Note: LFE (channel 3) typically excluded from stereo downmix per spec
  return R + DOWNMIX_CENTER * C + DOWNMIX_SURROUND * Rs;
}

} // namespace orpheus
