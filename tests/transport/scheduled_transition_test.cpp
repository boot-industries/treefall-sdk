// SPDX-License-Identifier: MIT
//
// ITransportController::scheduleTransition(): a crossfade that starts one clip and fades one
// voice of another at the same transport sample. Each clip plays a constant (DC) source on its
// own routing group and output, so every output sample is the source level times the voice's
// envelope and the two ramps can be read separately.

#include "../../src/core/transport/transport_controller.h"

#include <orpheus/audio_file_writer.h>

#include "../support/rt_guard.hpp"
#include "../support/unique_temp_dir.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace orpheus;

namespace {

constexpr double kHalfPi = 1.57079632679489661923;
constexpr float kLevel = 0.5f;
constexpr float kEnvelopeTolerance = 2e-6f;
constexpr ClipHandle kOutgoing = 1;
constexpr ClipHandle kIncoming = 2;
constexpr ClipHandle kOther = 3;
constexpr StartRequestTag kOutgoingTag = 11;
constexpr StartRequestTag kTransitionTag = 22;

struct Dropped {
  ClipHandle handle;
  StartRequestTag tag;
  StartSettlementOutcome outcome;
  int64_t position;
};

struct Started {
  ClipHandle handle;
  StartRequestTag tag;
  uint32_t voiceId;
  int64_t position;
};

class Recorder final : public ITransportCallback {
public:
  void onClipStarted(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    started.push_back({h, t, v, p.samples});
  }
  void onClipStopped(ClipHandle h, StartRequestTag, uint32_t, TransportPosition) override {
    stopped.push_back(h);
  }
  void onClipLooped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onBufferUnderrun(TransportPosition) override {
    ++underruns;
  }
  void onActiveClipLimitReached(ClipHandle h, StartRequestTag t, TransportPosition p) override {
    limited.push_back({h, t, StartSettlementOutcome::ActiveVoiceLimitRejected, p.samples});
  }
  void onScheduledStartDropped(ClipHandle h, StartRequestTag t, StartSettlementOutcome o,
                               TransportPosition p) override {
    dropped.push_back({h, t, o, p.samples});
  }

  std::optional<Started> startOf(StartRequestTag tag) const {
    for (const Started& start : started) {
      if (start.tag == tag) {
        return start;
      }
    }
    return std::nullopt;
  }

  std::vector<Started> started;
  std::vector<ClipHandle> stopped;
  std::vector<Dropped> dropped;
  std::vector<Dropped> limited;
  size_t underruns = 0;
};

/// Two mono groups on outputs 0 and 1; the outgoing clip plays on group 0, the incoming on 1.
class Rig {
public:
  Rig(uint32_t sampleRate, size_t sourceFrames, uint32_t maxActiveVoices = 32)
      : m_dir("orpheus-transition"),
        transport(std::make_unique<TransportController>(
            nullptr, TransportConfig{.sampleRate = sampleRate,
                                     .outputChannels = 2,
                                     .maxActiveVoices = maxActiveVoices,
                                     .numGroups = 2,
                                     .maxSourceChannels = 1})),
        out(2) {
    EXPECT_EQ(transport->setGroupOutputBus(0, OutputBusRoute{0, 1}), SessionGraphError::OK);
    EXPECT_EQ(transport->setGroupOutputBus(1, OutputBusRoute{1, 1}), SessionGraphError::OK);
    SessionDefaults defaults;
    defaults.stopFadeOutSeconds = 0.0;
    transport->setSessionDefaults(defaults);
    const std::string path = (m_dir.path() / "dc.wav").string();
    writeDc(path, sampleRate, sourceFrames);
    for (const ClipHandle handle : {kOutgoing, kIncoming, kOther}) {
      EXPECT_EQ(transport->registerClipAudio(handle, path), SessionGraphError::OK);
      auto metadata = transport->getClipMetadata(handle);
      EXPECT_TRUE(metadata.has_value());
      metadata->routingGroup = handle == kIncoming ? 1 : 0;
      EXPECT_EQ(transport->updateClipMetadata(handle, *metadata), SessionGraphError::OK);
    }
    transport->setCallback(&events);
  }
  ~Rig() {
    transport->setCallback(nullptr);
  }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  void render(size_t frames, bool guard = false) {
    std::vector<float> left(frames), right(frames);
    float* outputs[] = {left.data(), right.data()};
    {
      std::optional<orpheus::tests::support::RtSection> section;
      if (guard) {
        section.emplace();
      }
      transport->processAudio(outputs, 2, frames);
    }
    transport->processCallbacks();
    out[0].insert(out[0].end(), left.begin(), left.end());
    out[1].insert(out[1].end(), right.begin(), right.end());
  }

  /// Render whole blocks until at least `frames` frames have been rendered.
  void renderTo(size_t frames, size_t block) {
    while (out[0].size() < frames) {
      render(block);
    }
  }

  uint32_t startOutgoing() {
    EXPECT_EQ(transport->startClip(kOutgoing, kOutgoingTag), SessionGraphError::OK);
    render(16);
    const auto start = events.startOf(kOutgoingTag);
    EXPECT_TRUE(start.has_value());
    return start ? start->voiceId : 0;
  }

  StartSettlementOutcome settlementOf(StartRequestTag tag) const {
    const StartSettlementSnapshot snapshot = transport->getStartSettlementSnapshot();
    for (uint32_t index = snapshot.entryCount; index > 0; --index) {
      if (snapshot.entries[index - 1].requestTag == tag) {
        return snapshot.entries[index - 1].outcome;
      }
    }
    ADD_FAILURE() << "no settlement for tag " << tag;
    return StartSettlementOutcome::Started;
  }

  orpheus::tests::support::UniqueTempDir m_dir;
  std::unique_ptr<TransportController> transport;
  Recorder events;
  std::vector<std::vector<float>> out;

private:
  static void writeDc(const std::string& path, uint32_t sampleRate, size_t frames) {
    auto writer = createAudioFileWriter();
    AudioFileWriterConfig config;
    config.format = AudioFileFormat::WAV;
    config.sample_rate = sampleRate;
    config.num_channels = 1;
    config.sample_format = AudioSampleFormat::Float32;
    ASSERT_EQ(writer->open(path, config), SessionGraphError::OK);
    const std::vector<float> samples(frames, kLevel);
    const Result<size_t> written = writer->writeSamples(samples.data(), samples.size());
    ASSERT_TRUE(written.isOk()) << written.errorMessage;
    ASSERT_EQ(writer->close(), SessionGraphError::OK);
  }
};

ScheduledTransition transitionAt(uint32_t outgoingVoice, int64_t at, int64_t duration,
                                 FadeCurve curve = FadeCurve::EqualPower) {
  ScheduledTransition transition;
  transition.outgoingHandle = kOutgoing;
  transition.outgoingVoiceId = outgoingVoice;
  transition.incomingHandle = kIncoming;
  transition.atTransportSample = at;
  transition.durationSamples = duration;
  transition.curve = curve;
  return transition;
}

/// Outgoing gain at ramp frame k is curve(1 - k / D), incoming curve(k / D).
double incomingGain(FadeCurve curve, int64_t k, int64_t duration) {
  const double x = static_cast<double>(k) / static_cast<double>(duration);
  switch (curve) {
  case FadeCurve::EqualPower:
    return std::sin(x * kHalfPi);
  case FadeCurve::Exponential:
    return x * x;
  case FadeCurve::Linear:
  default:
    return x;
  }
}

double outgoingGain(FadeCurve curve, int64_t k, int64_t duration) {
  return incomingGain(curve, duration - k, duration);
}

/// Before `at` the outgoing voice plays at full level and the incoming one is silent; over the
/// ramp both follow their curves; from at + duration the outgoing output is silent.
::testing::AssertionResult crossfadeMatches(const Rig& rig, int64_t at, int64_t duration,
                                            FadeCurve curve) {
  const auto& outgoing = rig.out[0];
  const auto& incoming = rig.out[1];
  const auto end = static_cast<size_t>(at + duration);
  if (outgoing.size() < end + 1) {
    return ::testing::AssertionFailure() << "render too short";
  }
  for (size_t n = 16; n < static_cast<size_t>(at); ++n) {
    if (outgoing[n] != kLevel || incoming[n] != 0.0f) {
      return ::testing::AssertionFailure() << "before the transition at frame " << n << ": "
                                           << outgoing[n] << ", " << incoming[n];
    }
  }
  for (int64_t k = 0; k < duration; ++k) {
    const size_t n = static_cast<size_t>(at + k);
    const double expectedOut = kLevel * outgoingGain(curve, k, duration);
    const double expectedIn = kLevel * incomingGain(curve, k, duration);
    if (std::fabs(outgoing[n] - expectedOut) > kEnvelopeTolerance ||
        std::fabs(incoming[n] - expectedIn) > kEnvelopeTolerance) {
      return ::testing::AssertionFailure()
             << "ramp frame " << k << ": outgoing " << outgoing[n] << " (expected " << expectedOut
             << "), incoming " << incoming[n] << " (expected " << expectedIn << ")";
    }
  }
  for (size_t n = end; n < outgoing.size(); ++n) {
    if (outgoing[n] != 0.0f || incoming[n] != kLevel) {
      return ::testing::AssertionFailure()
             << "after the transition at frame " << n << ": " << outgoing[n] << ", " << incoming[n];
    }
  }
  return ::testing::AssertionSuccess();
}

// --- Exact onset across rates and block sizes -------------------------------------------

class TransitionOnsetTest : public ::testing::TestWithParam<std::tuple<uint32_t, size_t>> {};

TEST_P(TransitionOnsetTest, BothRampsBeginAtTheRequestedSample) {
  const auto [rate, block] = GetParam();
  // Not aligned to a block: the transport cuts the containing block at the sample.
  const int64_t at = static_cast<int64_t>(3 * block + 37);
  const int64_t duration = static_cast<int64_t>(rate / 100); // 10 ms
  const size_t total = static_cast<size_t>(at + duration) + 3 * block;
  Rig rig(rate, total + 1024);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, at, duration), kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(total, block);

  EXPECT_TRUE(crossfadeMatches(rig, at, duration, FadeCurve::EqualPower));
  const auto start = rig.events.startOf(kTransitionTag);
  ASSERT_TRUE(start.has_value());
  EXPECT_EQ(start->handle, kIncoming);
  EXPECT_EQ(start->position, at);
  EXPECT_EQ(rig.settlementOf(kTransitionTag), StartSettlementOutcome::Started);
  // The outgoing voice was retired at its ramp end; only the incoming one plays.
  EXPECT_EQ(rig.transport->getActiveVoiceCount(kOutgoing), 0u);
  EXPECT_EQ(rig.transport->getActiveVoiceCount(kIncoming), 1u);
  EXPECT_EQ(std::count(rig.events.stopped.begin(), rig.events.stopped.end(), kOutgoing), 1);
  EXPECT_TRUE(rig.events.dropped.empty());
  EXPECT_EQ(rig.events.underruns, 0u);
}

INSTANTIATE_TEST_SUITE_P(RatesAndBlocks, TransitionOnsetTest,
                         ::testing::Combine(::testing::Values(44100u, 48000u, 96000u, 192000u),
                                            ::testing::Values(size_t{64}, size_t{127}, size_t{512},
                                                              size_t{1024})));

// --- Gain law -----------------------------------------------------------------------------

TEST(TransitionGainTest, EqualPowerGainsAreSinAndCosOfOneAngle) {
  Rig rig(48000, 8192);
  const uint32_t voice = rig.startOutgoing();
  const int64_t at = 1000;
  const int64_t duration = 2400;
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, at, duration), kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(static_cast<size_t>(at + duration) + 512, 256);
  for (int64_t k = 0; k < duration; ++k) {
    const size_t n = static_cast<size_t>(at + k);
    const double out = rig.out[0][n] / kLevel;
    const double in = rig.out[1][n] / kLevel;
    ASSERT_NEAR(out * out + in * in, 1.0, 1e-5) << "ramp frame " << k;
  }
  // Endpoints: full outgoing and silent incoming at the first frame (the SDK's pinned sin(0)
  // leaves a residue near 1e-16), the reverse at the end.
  EXPECT_EQ(rig.out[0][at], kLevel);
  EXPECT_NEAR(rig.out[1][at], 0.0f, 1e-15f);
  EXPECT_EQ(rig.out[0][at + duration], 0.0f);
  EXPECT_EQ(rig.out[1][at + duration], kLevel);
}

TEST(TransitionGainTest, LinearAndExponentialCurvesMirrorEachOther) {
  for (const FadeCurve curve : {FadeCurve::Linear, FadeCurve::Exponential}) {
    SCOPED_TRACE(static_cast<int>(curve));
    Rig rig(48000, 8192);
    const uint32_t voice = rig.startOutgoing();
    ASSERT_EQ(
        rig.transport->scheduleTransition(transitionAt(voice, 777, 1000, curve), kTransitionTag),
        SessionGraphError::OK);
    rig.renderTo(3000, 512);
    EXPECT_TRUE(crossfadeMatches(rig, 777, 1000, curve));
  }
}

// --- Outgoing voice identity ------------------------------------------------------------------

TEST(TransitionIdentityTest, AStaleOutgoingVoiceIsMissedAndNothingStarts) {
  Rig rig(48000, 8192);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice + 100, 1000, 480), kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(2048, 256);
  ASSERT_EQ(rig.events.dropped.size(), 1u);
  EXPECT_EQ(rig.events.dropped[0].tag, kTransitionTag);
  EXPECT_EQ(rig.events.dropped[0].outcome, StartSettlementOutcome::ScheduleMissed);
  EXPECT_EQ(rig.settlementOf(kTransitionTag), StartSettlementOutcome::ScheduleMissed);
  EXPECT_FALSE(rig.events.startOf(kTransitionTag).has_value());
  EXPECT_TRUE(std::all_of(rig.out[1].begin(), rig.out[1].end(), [](float s) { return s == 0.0f; }));
  EXPECT_TRUE(
      std::all_of(rig.out[0].begin() + 16, rig.out[0].end(), [](float s) { return s == kLevel; }));
  // The tag is free again.
  EXPECT_EQ(rig.transport->cancelScheduledStart(kTransitionTag),
            SessionGraphError::InvalidParameter);
}

TEST(TransitionIdentityTest, AnOutgoingVoiceThatEndedFirstStillLetsTheIncomingStart) {
  Rig rig(48000, 600); // the outgoing clip ends at frame 16 + 600
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 2000, 480), kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(4096, 256);
  const auto start = rig.events.startOf(kTransitionTag);
  ASSERT_TRUE(start.has_value());
  EXPECT_EQ(start->position, 2000);
  EXPECT_EQ(std::count(rig.events.stopped.begin(), rig.events.stopped.end(), kOutgoing), 1);
  // The incoming ramp still runs over its own first frames.
  EXPECT_NEAR(rig.out[1][2000], 0.0f, 1e-15f);
  EXPECT_NEAR(rig.out[1][2000 + 240], kLevel * std::sin(0.5 * kHalfPi), kEnvelopeTolerance);
}

TEST(TransitionIdentityTest, AVoiceRetriggeredInPlaceIsNotFaded) {
  Rig rig(48000, 16384);
  auto metadata = rig.transport->getClipMetadata(kOutgoing);
  ASSERT_TRUE(metadata.has_value());
  metadata->voiceMode = VoiceMode::MonoStrict;
  ASSERT_EQ(rig.transport->updateClipMetadata(kOutgoing, *metadata), SessionGraphError::OK);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 2000, 480), kTransitionTag),
            SessionGraphError::OK);
  rig.render(256);
  // A new start of the outgoing clip restarts the same voice in place: a newer start.
  ASSERT_EQ(rig.transport->startClip(kOutgoing, 99), SessionGraphError::OK);
  rig.renderTo(4096, 256);
  ASSERT_TRUE(rig.events.startOf(kTransitionTag).has_value());
  EXPECT_EQ(rig.transport->getActiveVoiceCount(kOutgoing), 1u);
  for (size_t n = 2000; n < 2000 + 480; ++n) {
    ASSERT_EQ(rig.out[0][n], kLevel) << "frame " << n;
  }
}

// --- Cancellation and reservation -------------------------------------------------------------

TEST(TransitionLifecycleTest, CancelBeforeOnsetLeavesTheOutgoingVoicePlaying) {
  Rig rig(48000, 8192);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 3000, 480), kTransitionTag),
            SessionGraphError::OK);
  rig.render(256);
  ASSERT_EQ(rig.transport->cancelScheduledStart(kTransitionTag), SessionGraphError::OK);
  rig.renderTo(4096, 256);
  ASSERT_EQ(rig.events.dropped.size(), 1u);
  EXPECT_EQ(rig.events.dropped[0].outcome, StartSettlementOutcome::ScheduleCancelled);
  EXPECT_EQ(rig.events.dropped[0].position, 16 + 256);
  EXPECT_EQ(rig.settlementOf(kTransitionTag), StartSettlementOutcome::ScheduleCancelled);
  EXPECT_FALSE(rig.events.startOf(kTransitionTag).has_value());
  EXPECT_TRUE(
      std::all_of(rig.out[0].begin() + 16, rig.out[0].end(), [](float s) { return s == kLevel; }));
  EXPECT_EQ(rig.transport->cancelScheduledStart(kTransitionTag),
            SessionGraphError::InvalidParameter);
}

TEST(TransitionLifecycleTest, StopAllAndPanicCancelThePendingTransition) {
  for (const bool panic : {false, true}) {
    SCOPED_TRACE(panic ? "panic" : "stop all");
    Rig rig(48000, 8192);
    const uint32_t voice = rig.startOutgoing();
    ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 3000, 480), kTransitionTag),
              SessionGraphError::OK);
    rig.render(256);
    ASSERT_EQ(panic ? rig.transport->panic() : rig.transport->stopAllClips(),
              SessionGraphError::OK);
    rig.renderTo(4096, 256);
    ASSERT_EQ(rig.events.dropped.size(), 1u);
    EXPECT_EQ(rig.events.dropped[0].outcome, StartSettlementOutcome::ScheduleCancelled);
    EXPECT_FALSE(rig.events.startOf(kTransitionTag).has_value());
    EXPECT_EQ(rig.transport->getTotalActiveVoiceCount(), 0u);
  }
}

TEST(TransitionLifecycleTest, APendingTransitionReservesItsIncomingVoice) {
  Rig rig(48000, 8192, /*maxActiveVoices=*/2);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 3000, 480), kTransitionTag),
            SessionGraphError::OK);
  rig.render(256);
  // One voice plays and one is reserved: an ordinary start finds the pool full.
  ASSERT_EQ(rig.transport->startClip(kOther, 33), SessionGraphError::OK);
  rig.render(256);
  EXPECT_EQ(rig.settlementOf(33), StartSettlementOutcome::ActiveVoiceLimitRejected);
  ASSERT_EQ(rig.events.limited.size(), 1u);
  EXPECT_EQ(rig.events.limited[0].handle, kOther);
  rig.renderTo(4096, 256);
  ASSERT_TRUE(rig.events.startOf(kTransitionTag).has_value());
  EXPECT_TRUE(crossfadeMatches(rig, 3000, 480, FadeCurve::EqualPower));
}

TEST(TransitionLifecycleTest, InvalidRequestsAreRefusedWithoutSideEffects) {
  Rig rig(48000, 8192);
  const uint32_t voice = rig.startOutgoing();
  const int64_t now = rig.transport->getCurrentPosition().samples;
  auto request = transitionAt(voice, now + 1000, 480);

  auto sameHandles = request;
  sameHandles.incomingHandle = kOutgoing;
  EXPECT_EQ(rig.transport->scheduleTransition(sameHandles, kTransitionTag),
            SessionGraphError::InvalidParameter);
  auto noVoice = request;
  noVoice.outgoingVoiceId = 0;
  EXPECT_EQ(rig.transport->scheduleTransition(noVoice, kTransitionTag),
            SessionGraphError::InvalidParameter);
  for (const int64_t duration : {int64_t{0}, int64_t{-5}, int64_t{60 * 48000 + 1}}) {
    auto badDuration = request;
    badDuration.durationSamples = duration;
    EXPECT_EQ(rig.transport->scheduleTransition(badDuration, kTransitionTag),
              SessionGraphError::InvalidParameter);
  }
  auto past = request;
  past.atTransportSample = now - 1;
  EXPECT_EQ(rig.transport->scheduleTransition(past, kTransitionTag),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig.transport->scheduleTransition(request, 0), SessionGraphError::InvalidParameter);
  auto unregistered = request;
  unregistered.incomingHandle = 77;
  EXPECT_EQ(rig.transport->scheduleTransition(unregistered, kTransitionTag),
            SessionGraphError::ClipNotRegistered);
  auto noIncoming = request;
  noIncoming.incomingHandle = 0;
  EXPECT_EQ(rig.transport->scheduleTransition(noIncoming, kTransitionTag),
            SessionGraphError::InvalidHandle);

  // Nothing was published: no settlement, no callback, no tag held.
  rig.renderTo(2048, 256);
  EXPECT_TRUE(rig.events.dropped.empty());
  EXPECT_EQ(rig.transport->cancelScheduledStart(kTransitionTag),
            SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig.transport->getStartSettlementSnapshot().entryCount, 1u); // the outgoing start

  // A tag that is already pending is refused for a second schedule.
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, now + 5000, 480), kTransitionTag),
            SessionGraphError::OK);
  EXPECT_EQ(rig.transport->startClipAt(kOther, now + 6000, kTransitionTag),
            SessionGraphError::InvalidParameter);
}

// --- Realtime --------------------------------------------------------------------------------

TEST(TransitionRealtimeTest, FiringAllocatesNothingOnTheAudioThread) {
  Rig rig(48000, 8192);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 1000, 480), kTransitionTag),
            SessionGraphError::OK);
  rig.render(256); // consumes the command
  orpheus::tests::support::RtGuardState::reset();
  rig.render(1024, /*guard=*/true); // fires inside the block and runs the ramps
  EXPECT_EQ(orpheus::tests::support::RtGuardState::allocViolations(), 0u);
  EXPECT_EQ(orpheus::tests::support::RtGuardState::deallocViolations(), 0u);
  ASSERT_TRUE(rig.events.startOf(kTransitionTag).has_value());
}

} // namespace
