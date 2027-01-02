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
#include <limits>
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
  void onClipStopped(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    stopped.push_back(h);
    retired.push_back({h, t, v, p.samples});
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
  std::vector<Started> retired; ///< The identity and position of each onClipStopped()
  std::vector<Dropped> dropped;
  std::vector<Dropped> limited;
  size_t underruns = 0;
};

/// Two mono groups on outputs 0 and 1; the outgoing clip plays on group 0, the incoming on 1.
class Rig {
public:
  Rig(uint32_t sampleRate, size_t sourceFrames, uint32_t maxActiveVoices = 32,
      int64_t negativeFrom = std::numeric_limits<int64_t>::max())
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
    writeDc(path, sampleRate, sourceFrames, negativeFrom);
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
  static void writeDc(const std::string& path, uint32_t sampleRate, size_t frames,
                      int64_t negativeFrom) {
    auto writer = createAudioFileWriter();
    AudioFileWriterConfig config;
    config.format = AudioFileFormat::WAV;
    config.sample_rate = sampleRate;
    config.num_channels = 1;
    config.sample_format = AudioSampleFormat::Float32;
    ASSERT_EQ(writer->open(path, config), SessionGraphError::OK);
    std::vector<float> samples(frames, kLevel);
    for (size_t n = 0; n < frames; ++n) {
      samples[n] = static_cast<int64_t>(n) < negativeFrom ? kLevel : -kLevel;
    }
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

// --- Stopping during the ramp -----------------------------------------------------------------

void setClip(Rig& rig, ClipHandle handle, double stopFadeSeconds, int64_t trimOut = 0,
             double rate = 1.0) {
  auto metadata = rig.transport->getClipMetadata(handle);
  ASSERT_TRUE(metadata.has_value());
  metadata->stopFadeOutSeconds = stopFadeSeconds;
  if (trimOut != 0) {
    metadata->trimOutSamples = trimOut;
  }
  metadata->playbackRate = rate;
  ASSERT_EQ(rig.transport->updateClipMetadata(handle, *metadata), SessionGraphError::OK);
}

/// From `from` on the channel never rises; the index of its first silent frame, or -1.
int64_t fallsToSilence(const std::vector<float>& channel, size_t from) {
  for (size_t n = from; n < channel.size(); ++n) {
    EXPECT_LE(channel[n], channel[n - 1] + 1e-6f) << "the level rises at frame " << n;
    if (channel[n] > channel[n - 1] + 1e-6f) {
      return -1;
    }
    if (channel[n] == 0.0f) {
      return static_cast<int64_t>(n);
    }
  }
  return -1;
}

class TransitionStopTest : public ::testing::TestWithParam<std::tuple<FadeCurve, bool>> {};

TEST_P(TransitionStopTest, AStopTakesTheOutgoingVoiceOverFromItsCurrentGain) {
  const auto [curve, stopAll] = GetParam();
  constexpr int64_t kAt = 1000;
  constexpr int64_t kDuration = 24000;
  constexpr int64_t kStopFade = 480;
  Rig rig(48000, 48000);
  setClip(rig, kOutgoing, 0.01);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(
      rig.transport->scheduleTransition(transitionAt(voice, kAt, kDuration, curve), kTransitionTag),
      SessionGraphError::OK);
  rig.renderTo(8000, 256);
  const size_t stopAt = rig.out[0].size();
  ASSERT_EQ(stopAll ? rig.transport->stopAllClips() : rig.transport->stopClip(kOutgoing),
            SessionGraphError::OK);
  rig.render(256);
  // A second stop during the stop fade changes nothing.
  ASSERT_EQ(stopAll ? rig.transport->stopAllClips() : rig.transport->stopClip(kOutgoing),
            SessionGraphError::OK);
  rig.renderTo(stopAt + 2048, 256);

  const auto& outgoing = rig.out[0];
  const double level = kLevel * outgoingGain(curve, static_cast<int64_t>(stopAt) - kAt, kDuration);
  ASSERT_GT(level, 0.1);
  EXPECT_NEAR(outgoing[stopAt], level, 1e-4) << "the stop fade begins at another level";
  for (int64_t k = 0; k < kStopFade; ++k) {
    const double expected = level * (1.0 - static_cast<double>(k) / static_cast<double>(kStopFade));
    ASSERT_NEAR(outgoing[stopAt + static_cast<size_t>(k)], expected, 1e-4) << "stop frame " << k;
  }
  EXPECT_EQ(fallsToSilence(outgoing, stopAt), static_cast<int64_t>(stopAt) + kStopFade);

  const auto retired = std::find_if(rig.events.retired.begin(), rig.events.retired.end(),
                                    [](const Started& e) { return e.handle == kOutgoing; });
  ASSERT_NE(retired, rig.events.retired.end());
  EXPECT_EQ(retired->tag, kOutgoingTag);
  EXPECT_EQ(retired->voiceId, voice);
  EXPECT_LE(retired->position, static_cast<int64_t>(stopAt) + kStopFade);
  EXPECT_EQ(std::count(rig.events.stopped.begin(), rig.events.stopped.end(), kOutgoing), 1);
  EXPECT_EQ(rig.transport->getClipState(kOutgoing), PlaybackState::Stopped);
  if (!stopAll) {
    // The incoming clip goes on along its ramp.
    for (size_t n = stopAt; n < rig.out[1].size(); ++n) {
      ASSERT_NEAR(rig.out[1][n],
                  kLevel * incomingGain(curve, static_cast<int64_t>(n) - kAt, kDuration),
                  kEnvelopeTolerance);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(CurvesAndStops, TransitionStopTest,
                         ::testing::Combine(::testing::Values(FadeCurve::Linear,
                                                              FadeCurve::EqualPower,
                                                              FadeCurve::Exponential),
                                            ::testing::Bool()));

TEST(TransitionStopDetailTest, AStopNearTheRampEndDoesNotOutlastTheRamp) {
  Rig rig(48000, 48000);
  setClip(rig, kOutgoing, 0.1); // 4800 frames; 400 are left of the ramp
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 16, 4480, FadeCurve::Linear),
                                              kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(4096, 255);
  const size_t stopAt = rig.out[0].size();
  ASSERT_LT(stopAt, 4496u);
  ASSERT_EQ(rig.transport->stopClip(kOutgoing), SessionGraphError::OK);
  // A metadata update during the fade does not stretch it.
  rig.render(64);
  setClip(rig, kOutgoing, 0.1);
  rig.renderTo(8192, 64);
  EXPECT_EQ(fallsToSilence(rig.out[0], stopAt), 4496);
}

TEST(TransitionStopDetailTest, TheStopFadeSetDuringTheRampIsTheOneUsed) {
  Rig rig(48000, 48000);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 1000, 24000, FadeCurve::Linear),
                                              kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(4096, 256);
  setClip(rig, kOutgoing, 0.02);
  rig.renderTo(8192, 256);
  const size_t stopAt = rig.out[0].size();
  ASSERT_EQ(rig.transport->stopClip(kOutgoing), SessionGraphError::OK);
  rig.renderTo(stopAt + 4096, 256);
  EXPECT_EQ(fallsToSilence(rig.out[0], stopAt), static_cast<int64_t>(stopAt) + 960);
}

TEST(TransitionStopDetailTest, AStopNeverRaisesTheIncomingClip) {
  // The stop fade is longer than the rest of the incoming ramp, which would go on rising.
  Rig rig(48000, 96000);
  setClip(rig, kIncoming, 1.0);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(transitionAt(voice, 1000, 24000, FadeCurve::Linear),
                                              kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(4096, 256);
  const size_t stopAt = rig.out[1].size();
  ASSERT_GT(rig.out[1].back(), 0.0f);
  ASSERT_EQ(rig.transport->stopAllClips(), SessionGraphError::OK);
  rig.renderTo(stopAt + 50000, 256);
  EXPECT_NEAR(rig.out[1][stopAt],
              kLevel * incomingGain(FadeCurve::Linear, static_cast<int64_t>(stopAt) - 1000, 24000),
              1e-5);
  EXPECT_EQ(fallsToSilence(rig.out[1], stopAt + 1), static_cast<int64_t>(stopAt) + 48000);
}

// --- The outgoing voice and its OUT point -------------------------------------------------------

/// The source is positive up to OUT and negative after it: a negative output is audio past OUT.
TEST(TransitionOutPointTest, TheOutgoingVoiceEndsAtItsOutPointWithoutAClick) {
  constexpr int64_t kOut = 9000;
  constexpr int64_t kAt = 3000;
  constexpr int64_t kDuration = 24000;
  constexpr int64_t kDeclick = 480;
  constexpr float kDeclickStep = kLevel / 480.0f;
  for (const double rate : {1.0, 0.967, 1.5}) {
    for (const size_t block : {size_t{64}, size_t{511}, size_t{1024}}) {
      for (const int64_t stopAtFrame : {int64_t{0}, int64_t{-200}}) {
        SCOPED_TRACE(::testing::Message() << "rate " << rate << ", block " << block
                                          << ", stop before OUT " << -stopAtFrame);
        Rig rig(48000, 48000, 32, kOut);
        setClip(rig, kOutgoing, 0.1, kOut, rate);
        const uint32_t voice = rig.startOutgoing();
        ASSERT_EQ(rig.transport->scheduleTransition(
                      transitionAt(voice, kAt, kDuration, FadeCurve::Linear), kTransitionTag),
                  SessionGraphError::OK);
        const auto end = static_cast<int64_t>(std::ceil(static_cast<double>(kOut) / rate));
        if (stopAtFrame != 0) {
          rig.renderTo(static_cast<size_t>(kAt), block);
          while (static_cast<int64_t>(rig.out[0].size()) < end + stopAtFrame) {
            rig.render(16);
          }
          ASSERT_EQ(rig.transport->stopClip(kOutgoing), SessionGraphError::OK);
        }
        rig.renderTo(static_cast<size_t>(end) + 4096, block);

        const auto& outgoing = rig.out[0];
        for (size_t n = 16; n < outgoing.size(); ++n) {
          ASSERT_GE(outgoing[n], -kDeclickStep) << "audio past OUT at frame " << n;
          ASSERT_LT(std::fabs(outgoing[n] - outgoing[n - 1]), 3.0f * kDeclickStep)
              << "click at frame " << n;
        }
        for (size_t n = static_cast<size_t>(end); n < outgoing.size(); ++n) {
          ASSERT_EQ(outgoing[n], 0.0f) << "frame " << n;
        }
        // The ramp keeps its law up to the de-click.
        for (int64_t n = kAt; n < end - kDeclick; ++n) {
          ASSERT_NEAR(outgoing[static_cast<size_t>(n)],
                      kLevel * outgoingGain(FadeCurve::Linear, n - kAt, kDuration), 2e-5);
        }
        const auto retired = std::find_if(rig.events.retired.begin(), rig.events.retired.end(),
                                          [](const Started& e) { return e.handle == kOutgoing; });
        ASSERT_NE(retired, rig.events.retired.end());
        EXPECT_LE(retired->position, end);
        EXPECT_EQ(rig.events.underruns, 0u);
      }
    }
  }
}

TEST(TransitionOutPointTest, ARampBegunJustBeforeOutDoesNotStep) {
  constexpr int64_t kOut = 4000;
  Rig rig(48000, 48000, 32, kOut);
  setClip(rig, kOutgoing, 0.01, kOut);
  const uint32_t voice = rig.startOutgoing();
  ASSERT_EQ(rig.transport->scheduleTransition(
                transitionAt(voice, kOut - 100, 24000, FadeCurve::Linear), kTransitionTag),
            SessionGraphError::OK);
  rig.renderTo(6000, 256);
  EXPECT_EQ(rig.out[0][kOut - 100], kLevel);
  EXPECT_EQ(fallsToSilence(rig.out[0], kOut - 100), kOut);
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
