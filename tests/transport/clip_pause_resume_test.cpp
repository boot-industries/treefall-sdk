// SPDX-License-Identifier: MIT
//
// Click-free voice pause and resume: ITransportController::pauseClip() and resumeClip().
// Every audio expectation compares a paused render against the same scenario rendered without a
// pause: the pause ramp multiplies the reference, the hold is exact silence, and the audio after
// the resume ramp is the reference shifted by the held duration.

#include "../../src/core/transport/transport_controller.h"

#include <orpheus/audio_file_writer.h>

#include "../support/rt_guard.hpp"
#include "../support/synth.hpp"
#include "../support/unique_temp_dir.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <gtest/gtest.h>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace orpheus;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kRate = 48000;
constexpr float kRampTolerance = 2e-6f;

// --- Sources -------------------------------------------------------------------------------

std::vector<float> sineSource(uint32_t sampleRate, size_t frames) {
  return orpheus::tests::support::GenerateSine(frames, sampleRate, 1000, 0.2f);
}

/// Three partials and fixed-seed noise, 0.06 each: peak <= 0.24, so +10 dB stays below the
/// master clip-protection knee.
std::vector<float> programSource(uint32_t sampleRate, size_t frames) {
  std::vector<float> samples(frames);
  uint32_t state = 0x1234567u;
  for (size_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
    double value = 0.06 * (std::sin(2.0 * kPi * 220.0 * t) + std::sin(2.0 * kPi * 1730.0 * t) +
                           std::sin(2.0 * kPi * 5210.0 * t));
    state = state * 1664525u + 1013904223u;
    value += 0.06 * (static_cast<double>(state >> 8) / 8388608.0 - 1.0);
    samples[i] = static_cast<float>(value);
  }
  return samples;
}

void writeMonoWav(const std::string& path, const std::vector<float>& samples, uint32_t sampleRate) {
  auto writer = createAudioFileWriter();
  ASSERT_NE(writer, nullptr);
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_rate = sampleRate;
  config.num_channels = 1;
  config.sample_format = AudioSampleFormat::Float32;
  ASSERT_EQ(writer->open(path, config), SessionGraphError::OK);
  const Result<size_t> written = writer->writeSamples(samples.data(), samples.size());
  ASSERT_TRUE(written.isOk()) << written.errorMessage;
  ASSERT_EQ(written.value, samples.size());
  ASSERT_EQ(writer->close(), SessionGraphError::OK);
}

// --- Measurements --------------------------------------------------------------------------

size_t rampFrames(uint32_t sampleRate) {
  return static_cast<size_t>(std::max<long long>(
      1, std::llround(kClipPauseRampSeconds * static_cast<double>(sampleRate))));
}

std::vector<float> rampTable(size_t frames) {
  std::vector<float> ramp(frames + 1);
  for (size_t k = 0; k <= frames; ++k) {
    ramp[k] = static_cast<float>(
        0.5 - 0.5 * std::cos(kPi * static_cast<double>(k) / static_cast<double>(frames)));
  }
  return ramp;
}

float maxStep(const std::vector<float>& signal) {
  float step = 0.0f;
  for (size_t i = 1; i < signal.size(); ++i) {
    step = std::max(step, std::fabs(signal[i] - signal[i - 1]));
  }
  return step;
}

float peak(const std::vector<float>& signal) {
  float value = 0.0f;
  for (const float sample : signal) {
    value = std::max(value, std::fabs(sample));
  }
  return value;
}

/// Before the block that consumes Pause the output is the reference, bit-exact; then N frames of
/// the reference times the falling ramp; then exact silence until the block that consumes Resume.
::testing::AssertionResult pauseHalfEquivalent(const std::vector<float>& ref,
                                               const std::vector<float>& out, size_t pauseFrame,
                                               size_t resumeFrame, size_t rampLength,
                                               double* maxDeviation = nullptr) {
  const auto ramp = rampTable(rampLength);
  if (resumeFrame < pauseFrame + rampLength || out.size() < resumeFrame ||
      ref.size() < pauseFrame + rampLength) {
    return ::testing::AssertionFailure() << "scenario too short";
  }
  for (size_t i = 0; i < pauseFrame; ++i) {
    if (out[i] != ref[i]) {
      return ::testing::AssertionFailure()
             << "pre-pause frame " << i << ": " << out[i] << " != " << ref[i];
    }
  }
  double worst = 0.0;
  for (size_t k = 0; k < rampLength; ++k) {
    const double deviation =
        std::fabs(out[pauseFrame + k] - ref[pauseFrame + k] * ramp[rampLength - 1 - k]);
    worst = std::max(worst, deviation);
    if (deviation > kRampTolerance) {
      return ::testing::AssertionFailure() << "down-ramp frame " << k << " deviates " << deviation;
    }
  }
  for (size_t i = pauseFrame + rampLength; i < resumeFrame; ++i) {
    if (out[i] != 0.0f) {
      return ::testing::AssertionFailure() << "held frame " << i << " is " << out[i];
    }
  }
  if (maxDeviation != nullptr) {
    *maxDeviation = std::max(*maxDeviation, worst);
  }
  return ::testing::AssertionSuccess();
}

/// From the block that consumes Resume: N frames of the reference continuing at
/// referenceResume, times the rising ramp, then the reference itself (bit-exact when scale is 1).
::testing::AssertionResult resumeHalfEquivalent(const std::vector<float>& ref,
                                                size_t referenceResume,
                                                const std::vector<float>& out, size_t resumeFrame,
                                                size_t rampLength, float scale = 1.0f,
                                                double* maxDeviation = nullptr) {
  const auto ramp = rampTable(rampLength);
  if (out.size() < resumeFrame + rampLength || ref.size() < referenceResume + rampLength) {
    return ::testing::AssertionFailure() << "scenario too short";
  }
  double worst = 0.0;
  for (size_t k = 0; k < rampLength; ++k) {
    const double deviation =
        std::fabs(out[resumeFrame + k] - ref[referenceResume + k] * scale * ramp[k + 1]);
    worst = std::max(worst, deviation);
    if (deviation > kRampTolerance) {
      return ::testing::AssertionFailure() << "up-ramp frame " << k << " deviates " << deviation;
    }
  }
  for (size_t j = 0;
       resumeFrame + rampLength + j < out.size() && referenceResume + rampLength + j < ref.size();
       ++j) {
    const float actual = out[resumeFrame + rampLength + j];
    const float expected = ref[referenceResume + rampLength + j];
    const bool equal =
        scale == 1.0f ? actual == expected : std::fabs(actual - expected * scale) <= kRampTolerance;
    if (!equal) {
      return ::testing::AssertionFailure()
             << "resumed frame " << j << ": " << actual << " != " << expected << " x " << scale;
    }
  }
  if (maxDeviation != nullptr) {
    *maxDeviation = std::max(*maxDeviation, worst);
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult pauseEquivalent(const std::vector<float>& ref,
                                           const std::vector<float>& out, size_t pauseFrame,
                                           size_t resumeFrame, size_t rampLength,
                                           float resumeScale = 1.0f,
                                           double* maxDeviation = nullptr) {
  auto down = pauseHalfEquivalent(ref, out, pauseFrame, resumeFrame, rampLength, maxDeviation);
  if (!down) {
    return down;
  }
  return resumeHalfEquivalent(ref, pauseFrame + rampLength, out, resumeFrame, rampLength,
                              resumeScale, maxDeviation);
}

/// Each ramp sample's step is at most the aligned reference step plus the largest ramp slope
/// (pi / 2N) times the previous reference sample: g[n]r[n] - g[n-1]r[n-1] =
/// g[n](r[n] - r[n-1]) + (g[n] - g[n-1])r[n-1].
::testing::AssertionResult rampStepsBounded(const std::vector<float>& ref,
                                            const std::vector<float>& out, size_t pauseFrame,
                                            size_t resumeFrame, size_t rampLength) {
  const double slope = kPi / (2.0 * static_cast<double>(rampLength));
  const auto check = [&](size_t n, size_t aligned) -> bool {
    const double step = std::fabs(out[n] - out[n - 1]);
    const double bound = std::fabs(ref[aligned] - ref[aligned - 1]) +
                         std::fabs(ref[aligned - 1]) * slope + kRampTolerance;
    return step <= bound;
  };
  for (size_t n = pauseFrame; n <= pauseFrame + rampLength; ++n) {
    if (!check(n, n)) {
      return ::testing::AssertionFailure() << "down-ramp step at frame " << n;
    }
  }
  for (size_t n = resumeFrame; n <= resumeFrame + rampLength; ++n) {
    if (!check(n, n - resumeFrame + pauseFrame + rampLength)) {
      return ::testing::AssertionFailure() << "up-ramp step at frame " << n;
    }
  }
  return ::testing::AssertionSuccess();
}

// --- Harness -------------------------------------------------------------------------------

enum class Kind { Started, Stopped, Looped, Restarted, Seeked, Underrun, Paused, Resumed };

struct Event {
  Kind kind;
  ClipHandle handle;
  StartRequestTag tag;
  uint32_t voiceId;
  int64_t position;
  int64_t clipPosition;
};

class Recorder final : public ITransportCallback {
public:
  void onClipStarted(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    add(Kind::Started, h, t, v, p.samples, -1);
  }
  void onClipStopped(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    add(Kind::Stopped, h, t, v, p.samples, -1);
  }
  void onClipLooped(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    add(Kind::Looped, h, t, v, p.samples, -1);
  }
  void onClipRestarted(ClipHandle h, TransportPosition p) override {
    add(Kind::Restarted, h, 0, 0, p.samples, -1);
  }
  void onClipSeeked(ClipHandle h, TransportPosition p) override {
    add(Kind::Seeked, h, 0, 0, p.samples, -1);
  }
  void onBufferUnderrun(TransportPosition p) override {
    add(Kind::Underrun, 0, 0, 0, p.samples, -1);
  }
  void onClipPaused(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p,
                    int64_t clipPosition) override {
    add(Kind::Paused, h, t, v, p.samples, clipPosition);
  }
  void onClipResumed(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p,
                     int64_t clipPosition) override {
    add(Kind::Resumed, h, t, v, p.samples, clipPosition);
  }

  size_t count(Kind kind, ClipHandle handle = 0) const {
    return static_cast<size_t>(std::count_if(events.begin(), events.end(), [&](const Event& e) {
      return e.kind == kind && (handle == 0 || e.handle == handle);
    }));
  }
  std::vector<Event> of(Kind kind) const {
    std::vector<Event> result;
    std::copy_if(events.begin(), events.end(), std::back_inserter(result),
                 [&](const Event& e) { return e.kind == kind; });
    return result;
  }
  /// Pause and resume events in delivery order.
  std::vector<Kind> holdSequence() const {
    std::vector<Kind> result;
    for (const Event& e : events) {
      if (e.kind == Kind::Paused || e.kind == Kind::Resumed) {
        result.push_back(e.kind);
      }
    }
    return result;
  }

  std::vector<Event> events;

private:
  void add(Kind kind, ClipHandle h, StartRequestTag t, uint32_t v, int64_t p, int64_t clip) {
    events.push_back(Event{kind, h, t, v, p, clip});
  }
};

/// One controller, its callback recorder and every rendered output sample.
class Rig {
public:
  explicit Rig(const TransportConfig& config)
      : transport(std::make_unique<TransportController>(nullptr, config)),
        out(config.outputChannels),
        m_buffers(config.outputChannels, std::vector<float>(config.maxBlockFrames)),
        m_pointers(config.outputChannels) {
    for (size_t channel = 0; channel < m_buffers.size(); ++channel) {
      m_pointers[channel] = m_buffers[channel].data();
    }
    transport->setCallback(&events);
  }
  ~Rig() {
    transport->setCallback(nullptr);
  }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  void render(size_t frames, size_t blocks = 1) {
    for (size_t block = 0; block < blocks; ++block) {
      renderBlock(frames, std::nullopt);
    }
  }

  /// Render one block through processAudioWithTimeReference().
  void renderWithReference(size_t frames, bool discontinuity) {
    TransportTimeReference reference{};
    reference.discontinuity = discontinuity;
    renderBlock(frames, reference);
  }

  size_t frames() const {
    return out.front().size();
  }

  void addClip(ClipHandle handle, const std::string& path,
               const std::function<void(ClipMetadata&)>& edit = {}) {
    ASSERT_EQ(transport->registerClipAudio(handle, path), SessionGraphError::OK);
    if (edit) {
      updateMetadata(handle, edit);
    }
  }

  void updateMetadata(ClipHandle handle, const std::function<void(ClipMetadata&)>& edit) {
    auto metadata = transport->getClipMetadata(handle);
    ASSERT_TRUE(metadata.has_value());
    edit(*metadata);
    ASSERT_EQ(transport->updateClipMetadata(handle, *metadata), SessionGraphError::OK);
  }

  uint32_t newestVoiceId(ClipHandle handle) const {
    const ActiveVoiceSnapshot snapshot = transport->getActiveVoiceSnapshot();
    for (uint32_t index = 0; index < snapshot.entryCount; ++index) {
      if (snapshot.entries[index].handle == handle) {
        return snapshot.entries[index].newestVoiceId;
      }
    }
    return 0;
  }

  bool lastBlockSilent(size_t frames) const {
    for (const auto& channel : out) {
      for (size_t i = channel.size() - frames; i < channel.size(); ++i) {
        if (channel[i] != 0.0f) {
          return false;
        }
      }
    }
    return true;
  }

  std::unique_ptr<TransportController> transport;
  Recorder events;
  std::vector<std::vector<float>> out;
  bool guardRender = false; ///< Wrap processAudio in an RtSection (allocation guard)

private:
  void renderBlock(size_t frames, std::optional<TransportTimeReference> reference) {
    for (auto& buffer : m_buffers) {
      std::fill(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(frames), 0.0f);
    }
    {
      std::optional<orpheus::tests::support::RtSection> section;
      if (guardRender) {
        section.emplace();
      }
      if (reference) {
        transport->processAudioWithTimeReference(m_pointers.data(), m_pointers.size(), frames,
                                                 *reference);
      } else {
        transport->processAudio(m_pointers.data(), m_pointers.size(), frames);
      }
    }
    transport->processCallbacks();
    for (size_t channel = 0; channel < m_buffers.size(); ++channel) {
      out[channel].insert(out[channel].end(), m_buffers[channel].begin(),
                          m_buffers[channel].begin() + static_cast<std::ptrdiff_t>(frames));
    }
  }

  std::vector<std::vector<float>> m_buffers;
  std::vector<float*> m_pointers;
};

using BlockHook = std::function<void(size_t block, Rig& rig)>;
using MetadataEdit = std::function<void(ClipMetadata&)>;

std::vector<size_t> uniformSchedule(size_t frames, size_t blocks) {
  return std::vector<size_t>(blocks, frames);
}

constexpr ClipHandle kClip = 1;

/// Start clip 1 before the first block and render the schedule, calling hook before each block.
std::unique_ptr<Rig> renderClip(const std::string& path, uint32_t sampleRate,
                                const std::vector<size_t>& schedule, const MetadataEdit& edit,
                                const BlockHook& hook = {}, StartRequestTag tag = 0) {
  auto rig = std::make_unique<Rig>(TransportConfig{.sampleRate = sampleRate});
  rig->addClip(kClip, path, edit);
  EXPECT_EQ(rig->transport->startClip(kClip, tag), SessionGraphError::OK);
  for (size_t block = 0; block < schedule.size(); ++block) {
    if (hook) {
      hook(block, *rig);
    }
    rig->render(schedule[block]);
  }
  return rig;
}

/// Hook that pauses before pauseBlock and resumes before resumeBlock.
BlockHook pauseThenResume(size_t pauseBlock, size_t resumeBlock) {
  return [=](size_t block, Rig& rig) {
    if (block == pauseBlock) {
      EXPECT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
    }
    if (block == resumeBlock) {
      EXPECT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
    }
  };
}

class ClipPauseResumeTest : public ::testing::Test {
protected:
  std::string wav(const std::string& stem, const std::vector<float>& samples,
                  uint32_t sampleRate = kRate) {
    const std::string path = (m_dir.path() / (stem + ".wav")).string();
    writeMonoWav(path, samples, sampleRate);
    return path;
  }

  const std::string& sinePath(uint32_t sampleRate = kRate) {
    auto& path = m_sine[sampleRate];
    if (path.empty()) {
      path = wav("sine_" + std::to_string(sampleRate), sineSource(sampleRate, 5 * sampleRate),
                 sampleRate);
    }
    return path;
  }

  const std::string& programPath() {
    if (m_program.empty()) {
      m_program = wav("program", programSource(kRate, 5 * kRate));
    }
    return m_program;
  }

  const std::string& silentPath() {
    if (m_silent.empty()) {
      m_silent = wav("silent", std::vector<float>(kRate, 0.0f));
    }
    return m_silent;
  }

  /// A rig with clip 1 playing for two blocks of 512 and then held silent by pauseClip().
  std::unique_ptr<Rig> pausedRig(const MetadataEdit& edit = {}) {
    auto rig = std::make_unique<Rig>(TransportConfig{.sampleRate = kRate});
    rig->addClip(kClip, programPath(), edit);
    EXPECT_EQ(rig->transport->startClip(kClip, 5), SessionGraphError::OK);
    rig->render(512, 2);
    EXPECT_EQ(rig->transport->pauseClip(kClip), SessionGraphError::OK);
    rig->render(512, 2);
    EXPECT_EQ(rig->events.count(Kind::Paused), 1u);
    return rig;
  }

private:
  orpheus::tests::support::UniqueTempDir m_dir{"orpheus_clip_pause_resume"};
  std::map<uint32_t, std::string> m_sine;
  std::string m_program;
  std::string m_silent;
};

// --- R1, R2, R3: audio -----------------------------------------------------------------------

TEST_F(ClipPauseResumeTest, RampMatrixIsClickFreeAndSampleExact) {
  constexpr size_t kBlock = 512;
  constexpr size_t kPauseBlock = 8;
  constexpr size_t kResumeBlock = kPauseBlock + 40;
  const auto schedule = uniformSchedule(kBlock, kResumeBlock + 20);
  const size_t pauseFrame = kPauseBlock * kBlock;
  const size_t resumeFrame = kResumeBlock * kBlock;
  const size_t ramp = rampFrames(kRate);
  ASSERT_EQ(ramp, 480u);

  double worstDeviation = 0.0;
  for (const bool program : {false, true}) {
    const std::string& path = program ? programPath() : sinePath();
    for (const double rate : {0.5, 1.0, 2.0}) {
      for (const float gainDb : {-30.0f, 0.0f, 10.0f}) {
        SCOPED_TRACE(::testing::Message()
                     << (program ? "program" : "sine") << " rate " << rate << " gain " << gainDb);
        const MetadataEdit edit = [&](ClipMetadata& m) {
          m.playbackRate = rate;
          m.gainDb = gainDb;
        };
        const auto ref = renderClip(path, kRate, schedule, edit);
        const auto out =
            renderClip(path, kRate, schedule, edit, pauseThenResume(kPauseBlock, kResumeBlock));
        const auto& r = ref->out[0];
        const auto& o = out->out[0];
        EXPECT_TRUE(pauseEquivalent(r, o, pauseFrame, resumeFrame, ramp, 1.0f, &worstDeviation));
        EXPECT_TRUE(pauseEquivalent(ref->out[1], out->out[1], pauseFrame, resumeFrame, ramp));
        const double ratio = static_cast<double>(maxStep(o)) / static_cast<double>(maxStep(r));
        if (program) {
          EXPECT_LE(maxStep(o), maxStep(r) + peak(r) * static_cast<float>(kPi / (2.0 * ramp)));
          EXPECT_TRUE(rampStepsBounded(r, o, pauseFrame, resumeFrame, ramp));
        } else {
          EXPECT_LE(ratio, 1.0001);
        }
        char key[64];
        std::snprintf(key, sizeof(key), "step_ratio_%s_rate%.1f_gain%+.0f",
                      program ? "program" : "sine", rate, static_cast<double>(gainDb));
        RecordProperty(key, std::to_string(ratio));
        std::printf("[pause-matrix] %s maxStep(out)/maxStep(ref) = %.6f\n", key, ratio);
      }
    }
  }
  RecordProperty("max_ramp_deviation", std::to_string(worstDeviation));
  std::printf("[pause-matrix] max ramp deviation = %.3g\n", worstDeviation);
}

TEST_F(ClipPauseResumeTest, RampLengthFollowsSampleRate) {
  for (const uint32_t sampleRate : {44100u, 96000u}) {
    SCOPED_TRACE(sampleRate);
    const size_t ramp = rampFrames(sampleRate);
    EXPECT_EQ(ramp, sampleRate == 44100u ? 441u : 960u);
    const auto schedule = uniformSchedule(512, 70);
    const auto ref = renderClip(sinePath(sampleRate), sampleRate, schedule, {});
    const auto out =
        renderClip(sinePath(sampleRate), sampleRate, schedule, {}, pauseThenResume(8, 48));
    EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 8 * 512, 48 * 512, ramp));
    EXPECT_LE(maxStep(out->out[0]), maxStep(ref->out[0]) * 1.0001f);
  }
}

TEST_F(ClipPauseResumeTest, PauseInsideFadeInAuthoredFadeOutAndRestartFade) {
  const size_t ramp = rampFrames(kRate);
  {
    SCOPED_TRACE("fade-in");
    const MetadataEdit edit = [](ClipMetadata& m) { m.fadeInSeconds = 0.05; };
    const auto schedule = uniformSchedule(512, 40);
    const auto ref = renderClip(programPath(), kRate, schedule, edit);
    const auto out = renderClip(programPath(), kRate, schedule, edit, pauseThenResume(1, 20));
    EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 512, 20 * 512, ramp));
  }
  {
    SCOPED_TRACE("authored fade-out");
    // Pause consumed 3072 frames before OUT, inside the 4800-frame authored fade-out.
    const MetadataEdit edit = [](ClipMetadata& m) {
      m.fadeOutSeconds = 0.1;
      m.trimOutSamples = 30 * 512 + 3072;
    };
    const auto schedule = uniformSchedule(512, 60);
    const auto ref = renderClip(programPath(), kRate, schedule, edit);
    const auto out = renderClip(programPath(), kRate, schedule, edit, pauseThenResume(30, 40));
    EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 30 * 512, 40 * 512, ramp));
    EXPECT_EQ(out->events.count(Kind::Stopped), 1u);
  }
  {
    SCOPED_TRACE("restart fade");
    // The 240-frame restart fade-in is still running when the pause is consumed.
    const auto schedule = uniformSchedule(128, 80);
    const BlockHook restart = [](size_t block, Rig& rig) {
      if (block == 10) {
        EXPECT_EQ(rig.transport->restartClip(kClip), SessionGraphError::OK);
      }
    };
    const auto pause = pauseThenResume(11, 40);
    const auto ref = renderClip(programPath(), kRate, schedule, {}, restart);
    const auto out = renderClip(programPath(), kRate, schedule, {}, [&](size_t block, Rig& rig) {
      restart(block, rig);
      pause(block, rig);
    });
    EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 11 * 128, 40 * 128, ramp));
  }
}

TEST_F(ClipPauseResumeTest, RampAcrossLoopWrap) {
  const MetadataEdit edit = [](ClipMetadata& m) {
    m.loopEnabled = true;
    m.trimOutSamples = 4800;
  };
  const size_t ramp = rampFrames(kRate);
  // The ramp starts at 4608 and straddles the wrap at 4800.
  const auto schedule = uniformSchedule(512, 40);
  const auto ref = renderClip(programPath(), kRate, schedule, edit);
  const auto out = renderClip(programPath(), kRate, schedule, edit, pauseThenResume(9, 13));
  EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 9 * 512, 13 * 512, ramp));
  EXPECT_TRUE(rampStepsBounded(ref->out[0], out->out[0], 9 * 512, 13 * 512, ramp));

  // The same consumed source frames produce the same wraps as the reference.
  const size_t held = 13 * 512 - (9 * 512 + ramp);
  const size_t consumed = 40 * 512 - held;
  auto shortSchedule = uniformSchedule(512, consumed / 512);
  shortSchedule.push_back(consumed % 512);
  const auto shortRef = renderClip(programPath(), kRate, shortSchedule, edit);
  EXPECT_EQ(out->events.count(Kind::Looped), shortRef->events.count(Kind::Looped));
  EXPECT_EQ(out->events.count(Kind::Looped), consumed / 4800);
}

TEST_F(ClipPauseResumeTest, PauseLandingOnLoopEndWrapsOnResume) {
  const MetadataEdit edit = [](ClipMetadata& m) {
    m.loopEnabled = true;
    m.trimOutSamples = 4800;
  };
  const size_t ramp = rampFrames(kRate);
  const auto schedule = uniformSchedule(480, 30);
  size_t loopsBeforeResume = 0;
  const auto pause = pauseThenResume(9, 15);
  const auto ref = renderClip(programPath(), kRate, schedule, edit);
  const auto out = renderClip(programPath(), kRate, schedule, edit, [&](size_t block, Rig& rig) {
    if (block == 15) {
      loopsBeforeResume = rig.events.count(Kind::Looped);
    }
    pause(block, rig);
  });
  const auto paused = out->events.of(Kind::Paused);
  ASSERT_EQ(paused.size(), 1u);
  EXPECT_EQ(paused[0].clipPosition, 4800);
  EXPECT_EQ(loopsBeforeResume, 0u);
  EXPECT_EQ(out->events.of(Kind::Resumed).at(0).clipPosition, 4800);
  EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 9 * 480, 15 * 480, ramp));
  // The wrap happens on resume, once.
  const size_t consumed = 30 * 480 - (15 * 480 - (9 * 480 + ramp));
  EXPECT_EQ(out->events.count(Kind::Looped), consumed / 4800);
}

TEST_F(ClipPauseResumeTest, RepeatedCyclesHaveZeroDrift) {
  constexpr int64_t kTrimIn = 1000;
  constexpr size_t kBlock = 512;
  const auto ramp = static_cast<int64_t>(rampFrames(kRate));
  for (const double rate : {0.5, 1.0, 2.0}) {
    SCOPED_TRACE(rate);
    Rig rig(TransportConfig{.sampleRate = kRate});
    rig.addClip(kClip, programPath(), [&](ClipMetadata& m) {
      m.trimInSamples = kTrimIn;
      m.playbackRate = rate;
    });
    ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
    rig.render(kBlock, 4);
    int64_t running = 4 * kBlock;
    const auto expectedPosition = [&](int64_t frames) {
      return kTrimIn + static_cast<int64_t>(std::floor(rate * static_cast<double>(frames)));
    };
    for (int cycle = 0; cycle < 64; ++cycle) {
      ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
      rig.render(kBlock, 2);
      running += ramp;
      const auto paused = rig.events.of(Kind::Paused);
      ASSERT_EQ(paused.size(), static_cast<size_t>(cycle + 1));
      EXPECT_EQ(paused.back().clipPosition, expectedPosition(running));
      ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
      rig.render(kBlock, 2);
      running += 2 * kBlock;
      const auto resumed = rig.events.of(Kind::Resumed);
      ASSERT_EQ(resumed.size(), static_cast<size_t>(cycle + 1));
      EXPECT_EQ(resumed.back().clipPosition, paused.back().clipPosition);
    }
    EXPECT_EQ(rig.transport->getClipPosition(kClip), expectedPosition(running));
    RecordProperty(
        "drift_frames_rate" + std::to_string(rate),
        std::to_string(rig.transport->getClipPosition(kClip) - expectedPosition(running)));
  }
}

// --- R4, R5, R6: identity and state --------------------------------------------------------------

TEST_F(ClipPauseResumeTest, PauseKeepsVoiceIdentityAndReportsPaused) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath());
  ASSERT_EQ(rig.transport->startClip(kClip, 77), SessionGraphError::OK);
  rig.render(512, 4);
  const uint32_t voiceId = rig.newestVoiceId(kClip);
  ASSERT_NE(voiceId, 0u);

  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(512);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Paused);
  EXPECT_FALSE(rig.transport->isClipPlaying(kClip));
  EXPECT_EQ(rig.transport->getActiveVoiceCount(kClip), 1u);
  EXPECT_EQ(rig.transport->getTotalActiveVoiceCount(), 1u);
  EXPECT_EQ(rig.newestVoiceId(kClip), voiceId);
  const ActiveVoiceSnapshot snapshot = rig.transport->getActiveVoiceSnapshot();
  ASSERT_EQ(snapshot.entryCount, 1u);
  EXPECT_EQ(snapshot.entries[0].newestStartRequestTag, 77u);
  EXPECT_EQ(snapshot.entries[0].state, PlaybackState::Paused);
  EXPECT_EQ(rig.transport->getStartSettlementSnapshot().entryCount, 1u);

  const auto paused = rig.events.of(Kind::Paused);
  ASSERT_EQ(paused.size(), 1u);
  EXPECT_EQ(paused[0].handle, kClip);
  EXPECT_EQ(paused[0].tag, 77u);
  EXPECT_EQ(paused[0].voiceId, voiceId);
  EXPECT_EQ(paused[0].clipPosition, 4 * 512 + 480);
  EXPECT_EQ(rig.transport->getClipPosition(kClip), 4 * 512 + 480);

  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(512);
  const auto resumed = rig.events.of(Kind::Resumed);
  ASSERT_EQ(resumed.size(), 1u);
  EXPECT_EQ(resumed[0].tag, 77u);
  EXPECT_EQ(resumed[0].voiceId, voiceId);
  EXPECT_EQ(resumed[0].clipPosition, paused[0].clipPosition);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Playing);
  EXPECT_TRUE(rig.transport->isClipPlaying(kClip));
  EXPECT_EQ(rig.newestVoiceId(kClip), voiceId);
  EXPECT_EQ(rig.events.count(Kind::Started), 1u);
  EXPECT_EQ(rig.events.count(Kind::Stopped), 0u);
}

TEST_F(ClipPauseResumeTest, StateIsPausedFromTheCommandBlock) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath());
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(128, 4);
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(128);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Paused);
  EXPECT_EQ(rig.events.count(Kind::Paused), 0u);
  rig.render(128, 3);
  EXPECT_EQ(rig.events.count(Kind::Paused), 1u);
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(128);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Playing);
  EXPECT_EQ(rig.events.count(Kind::Resumed), 1u);
}

// --- R1, Q7: double presses ----------------------------------------------------------------------

TEST_F(ClipPauseResumeTest, MidRampReversalIsContinuousAndSilentOnCallbacks) {
  const size_t ramp = rampFrames(kRate);
  const auto schedule = uniformSchedule(128, 30);
  const auto ref = renderClip(sinePath(), kRate, schedule, {});
  const auto out = renderClip(sinePath(), kRate, schedule, {}, pauseThenResume(10, 11));
  EXPECT_EQ(out->events.count(Kind::Paused), 0u);
  EXPECT_EQ(out->events.count(Kind::Resumed), 0u);
  const auto& r = ref->out[0];
  const auto& o = out->out[0];
  const size_t begin = 10 * 128;
  const size_t end = begin + 2 * 128 + ramp;
  for (size_t i = 0; i < o.size(); ++i) {
    if (i < begin || i >= end) {
      ASSERT_EQ(o[i], r[i]) << "frame " << i;
    } else {
      ASSERT_LE(std::fabs(o[i]), std::fabs(r[i]) + kRampTolerance) << "frame " << i;
    }
  }
  EXPECT_LE(maxStep(o), maxStep(r) * 1.0001f);
}

TEST_F(ClipPauseResumeTest, PauseDuringResumeRampAlternatesCallbacks) {
  const auto schedule = uniformSchedule(128, 23);
  const auto ref = renderClip(sinePath(), kRate, schedule, {});
  const auto out = renderClip(sinePath(), kRate, schedule, {}, [](size_t block, Rig& rig) {
    if (block == 10 || block == 17) {
      EXPECT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
    }
    if (block == 16) {
      EXPECT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
    }
  });
  EXPECT_EQ(out->events.holdSequence(),
            (std::vector<Kind>{Kind::Paused, Kind::Resumed, Kind::Paused}));
  EXPECT_LE(maxStep(out->out[0]), maxStep(ref->out[0]) * 1.0001f);
  EXPECT_EQ(out->transport->getClipState(kClip), PlaybackState::Paused);
}

TEST_F(ClipPauseResumeTest, RepeatedRequestsAreIdempotent) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath());
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(128, 4);
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(128);
  EXPECT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(128, 6);
  EXPECT_EQ(rig.events.count(Kind::Paused), 1u);
  EXPECT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(128);
  EXPECT_EQ(rig.events.count(Kind::Paused), 1u);

  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(128);
  EXPECT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(128, 6);
  EXPECT_EQ(rig.events.count(Kind::Resumed), 1u);
  EXPECT_EQ(rig.events.count(Kind::Paused), 1u);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Playing);
}

// --- R10: defined errors -------------------------------------------------------------------------

TEST_F(ClipPauseResumeTest, IdleStoppedAndStoppingReturnNotReady) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(1, programPath());
  rig.addClip(2, programPath());
  rig.addClip(3, programPath(), [](ClipMetadata& m) { m.stopFadeOutSeconds = 0.5; });

  EXPECT_EQ(rig.transport->pauseClip(0), SessionGraphError::InvalidHandle);
  EXPECT_EQ(rig.transport->resumeClip(0), SessionGraphError::InvalidHandle);

  // Registered and idle; never registered.
  for (const ClipHandle handle : {ClipHandle{1}, ClipHandle{999}}) {
    EXPECT_EQ(rig.transport->pauseClip(handle), SessionGraphError::NotReady);
    EXPECT_EQ(rig.transport->resumeClip(handle), SessionGraphError::NotReady);
  }

  // Clip 2 after its stop completed; clip 3 inside a 0.5 s operator-stop fade.
  ASSERT_EQ(rig.transport->startClip(2), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->startClip(3), SessionGraphError::OK);
  rig.render(512, 2);
  ASSERT_EQ(rig.transport->stopClip(2), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->stopClip(3), SessionGraphError::OK);
  rig.render(512, 3);
  ASSERT_EQ(rig.transport->getClipState(2), PlaybackState::Stopped);
  ASSERT_EQ(rig.transport->getClipState(3), PlaybackState::Stopping);
  const size_t eventsBefore = rig.events.events.size();
  for (const ClipHandle handle : {ClipHandle{2}, ClipHandle{3}}) {
    EXPECT_EQ(rig.transport->pauseClip(handle), SessionGraphError::NotReady);
    EXPECT_EQ(rig.transport->resumeClip(handle), SessionGraphError::NotReady);
  }
  rig.render(512);
  EXPECT_EQ(rig.events.events.size(), eventsBefore);
  EXPECT_EQ(rig.transport->getTotalActiveVoiceCount(), 1u);
  EXPECT_EQ(rig.transport->getClipState(3), PlaybackState::Stopping);
}

// --- R8: stop family -----------------------------------------------------------------------------

TEST_F(ClipPauseResumeTest, StopFamilyRetiresPausedVoiceInOneBlock) {
  constexpr ClipHandle kPeer = 2;
  struct Variant {
    const char* name;
    std::function<void(Rig&)> act;
  };
  const std::vector<Variant> variants = {
      {"stopClip",
       [](Rig& rig) { EXPECT_EQ(rig.transport->stopClip(kClip), SessionGraphError::OK); }},
      {"stopAllClips",
       [](Rig& rig) { EXPECT_EQ(rig.transport->stopAllClips(), SessionGraphError::OK); }},
      {"stopOtherClips",
       [](Rig& rig) { EXPECT_EQ(rig.transport->stopOtherClips(kPeer), SessionGraphError::OK); }},
      {"groupChoke",
       [](Rig& rig) {
         EXPECT_EQ(rig.transport->startClipWithGroupChoke(kPeer), SessionGraphError::OK);
       }},
      {"stopOthersOnPlay",
       [](Rig& rig) {
         rig.updateMetadata(kPeer, [](ClipMetadata& m) { m.stopOthersOnPlay = true; });
         EXPECT_EQ(rig.transport->startClip(kPeer), SessionGraphError::OK);
       }},
      {"panic", [](Rig& rig) { EXPECT_EQ(rig.transport->panic(), SessionGraphError::OK); }},
  };
  for (const Variant& variant : variants) {
    SCOPED_TRACE(variant.name);
    auto rig = pausedRig([](ClipMetadata& m) { m.stopFadeOutSeconds = 1.0; });
    // The peer is silent, so any audio in the stop block would be the paused voice's.
    rig->addClip(kPeer, silentPath());
    variant.act(*rig);
    rig->render(512);
    EXPECT_EQ(rig->events.count(Kind::Stopped, kClip), 1u);
    EXPECT_EQ(rig->transport->getClipState(kClip), PlaybackState::Stopped);
    EXPECT_TRUE(rig->lastBlockSilent(512));
    rig->render(512, 4);
    EXPECT_EQ(rig->events.count(Kind::Paused), 1u);
    EXPECT_EQ(rig->events.count(Kind::Resumed), 0u);
    EXPECT_EQ(rig->events.count(Kind::Stopped, kClip), 1u);
  }
}

TEST_F(ClipPauseResumeTest, StopMidRampEndsAtSilenceWithoutPausedCallback) {
  const size_t ramp = rampFrames(kRate);
  const auto ramps = rampTable(ramp);
  const MetadataEdit edit = [](ClipMetadata& m) { m.stopFadeOutSeconds = 1.0; };
  const auto schedule = uniformSchedule(128, 16);
  const size_t pauseFrame = 10 * 128;
  const auto ref = renderClip(sinePath(), kRate, schedule, edit);

  std::vector<PlaybackState> states;
  const auto out = renderClip(sinePath(), kRate, schedule, edit, [&](size_t block, Rig& rig) {
    if (block == 10) {
      EXPECT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
    }
    if (block == 11) {
      states.push_back(rig.transport->getClipState(kClip));
      EXPECT_EQ(rig.transport->stopClip(kClip), SessionGraphError::OK);
    }
    if (block > 11) {
      states.push_back(rig.transport->getClipState(kClip));
    }
  });
  // Retired at the end of the block in which the pause ramp reaches silence (frame P + 480).
  ASSERT_GE(states.size(), 4u);
  EXPECT_EQ(states[0], PlaybackState::Paused);
  EXPECT_EQ(states[1], PlaybackState::Stopping);
  EXPECT_EQ(states[2], PlaybackState::Stopping);
  EXPECT_EQ(states[3], PlaybackState::Stopped);
  EXPECT_EQ(out->events.count(Kind::Stopped), 1u);
  EXPECT_EQ(out->events.count(Kind::Paused), 0u);
  const auto& r = ref->out[0];
  const auto& o = out->out[0];
  for (size_t i = 0; i < o.size(); ++i) {
    if (i < pauseFrame) {
      ASSERT_EQ(o[i], r[i]);
    } else if (i < pauseFrame + ramp) {
      ASSERT_LE(std::fabs(o[i]),
                std::fabs(r[i]) * ramps[ramp - 1 - (i - pauseFrame)] + kRampTolerance)
          << "frame " << i;
    } else {
      ASSERT_EQ(o[i], 0.0f) << "frame " << i;
    }
  }

  // Panic during the ramp evicts at once.
  const auto panicked = renderClip(sinePath(), kRate, schedule, edit, [](size_t block, Rig& rig) {
    if (block == 10) {
      EXPECT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
    }
    if (block == 11) {
      EXPECT_EQ(rig.transport->panic(), SessionGraphError::OK);
    }
  });
  EXPECT_EQ(panicked->events.count(Kind::Stopped), 1u);
  EXPECT_EQ(panicked->events.count(Kind::Paused), 0u);
  for (size_t i = 11 * 128; i < panicked->frames(); ++i) {
    ASSERT_EQ(panicked->out[0][i], 0.0f);
  }
}

// --- R7: no natural end while held ---------------------------------------------------------------

TEST_F(ClipPauseResumeTest, HeldVoiceNeverEndsOrLoops) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath(), [](ClipMetadata& m) { m.trimOutSamples = 48000; });
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(512, 89);
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(512);
  const int64_t held = rig.transport->getClipPosition(kClip);
  EXPECT_EQ(held, 89 * 512 + 480);
  EXPECT_LT(held, 48000 - 1900);
  rig.render(512, 1000);
  EXPECT_EQ(rig.events.count(Kind::Stopped), 0u);
  EXPECT_EQ(rig.events.count(Kind::Looped), 0u);
  EXPECT_EQ(rig.transport->getClipPosition(kClip), held);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Paused);

  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(512, 10);
  EXPECT_EQ(rig.events.count(Kind::Stopped), 1u);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Stopped);
}

TEST_F(ClipPauseResumeTest, PauseWinsAtProgramEnd) {
  const std::string path = wav("program_end", programSource(kRate, 49000));
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, path, [](ClipMetadata& m) {
    m.trimOutSamples = 48000;
    m.fadeOutSeconds = 0.0;
  });
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(512, 93);
  // Consumed 384 frames before OUT: the ramp reads through OUT and the voice holds.
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(512);
  const auto paused = rig.events.of(Kind::Paused);
  ASSERT_EQ(paused.size(), 1u);
  EXPECT_EQ(paused[0].clipPosition, 48096);
  rig.render(512, 200);
  EXPECT_EQ(rig.events.count(Kind::Stopped), 0u);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Paused);
  EXPECT_EQ(rig.transport->getClipPosition(kClip), 47999);

  // Resuming at the end of a program that does not loop is its natural end.
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(512);
  EXPECT_TRUE(rig.lastBlockSilent(512));
  EXPECT_EQ(rig.events.count(Kind::Stopped), 1u);
  EXPECT_EQ(rig.events.count(Kind::Resumed), 0u);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Stopped);
}

// --- Q6: edits while paused ----------------------------------------------------------------------

TEST_F(ClipPauseResumeTest, RestartAndRefireClearPause) {
  {
    SCOPED_TRACE("restartClip");
    auto rig = pausedRig();
    ASSERT_EQ(rig->transport->restartClip(kClip), SessionGraphError::OK);
    rig->render(512);
    EXPECT_EQ(rig->events.count(Kind::Restarted), 1u);
    EXPECT_EQ(rig->transport->getClipState(kClip), PlaybackState::Playing);
    EXPECT_EQ(rig->transport->getClipPosition(kClip), 512);
    EXPECT_FALSE(rig->lastBlockSilent(512));
    EXPECT_EQ(rig->events.count(Kind::Resumed), 0u);
  }
  for (const VoiceMode mode : {VoiceMode::MonoWithFadeOverlap, VoiceMode::MonoStrict}) {
    SCOPED_TRACE(static_cast<int>(mode));
    auto rig = pausedRig([mode](ClipMetadata& m) { m.voiceMode = mode; });
    const uint32_t voiceId = rig->newestVoiceId(kClip);
    ASSERT_EQ(rig->transport->startClip(kClip, 9), SessionGraphError::OK);
    rig->render(512);
    const auto started = rig->events.of(Kind::Started);
    ASSERT_EQ(started.size(), 2u);
    EXPECT_EQ(started[1].voiceId, voiceId);
    EXPECT_EQ(rig->transport->getActiveVoiceCount(kClip), 1u);
    EXPECT_EQ(rig->transport->getClipState(kClip), PlaybackState::Playing);
    EXPECT_EQ(rig->transport->getClipPosition(kClip), 512);
    EXPECT_FALSE(rig->lastBlockSilent(512));
    EXPECT_EQ(rig->events.count(Kind::Resumed), 0u);
  }
}

TEST_F(ClipPauseResumeTest, PauseDuringPlayDelayFreezesCountdown) {
  const MetadataEdit edit = [](ClipMetadata& m) { m.playDelaySeconds = 0.1; };
  const auto ref = renderClip(programPath(), kRate, uniformSchedule(512, 20), edit);
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath(), edit);
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(512, 2);
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(512);
  EXPECT_EQ(rig.events.count(Kind::Paused), 1u);
  rig.render(512, 20);
  const size_t resumeFrame = rig.frames();
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(512, 12);
  EXPECT_EQ(rig.events.count(Kind::Resumed), 1u);
  const auto& o = rig.out[0];
  const auto& r = ref->out[0];
  constexpr size_t kRemainingDelay = 4800 - 2 * 512;
  for (size_t i = 0; i < resumeFrame + kRemainingDelay; ++i) {
    ASSERT_EQ(o[i], 0.0f) << "frame " << i;
  }
  ASSERT_NE(r[4800], 0.0f);
  for (size_t j = 0; resumeFrame + kRemainingDelay + j < o.size() && 4800 + j < r.size(); ++j) {
    ASSERT_EQ(o[resumeFrame + kRemainingDelay + j], r[4800 + j]) << "frame " << j;
  }
}

TEST_F(ClipPauseResumeTest, SeekWhilePausedResumesAtNewPosition) {
  const size_t ramp = rampFrames(kRate);
  Rig ref(TransportConfig{.sampleRate = kRate});
  ref.addClip(kClip, programPath());
  ASSERT_EQ(ref.transport->startClip(kClip), SessionGraphError::OK);
  ref.render(512, 4);
  const size_t seekFrame = ref.frames();
  ASSERT_EQ(ref.transport->seekClip(kClip, 24000), SessionGraphError::OK);
  ref.render(512, 4);

  auto rig = pausedRig();
  ASSERT_EQ(rig->transport->seekClip(kClip, 24000), SessionGraphError::OK);
  rig->render(512);
  EXPECT_EQ(rig->events.count(Kind::Seeked), 1u);
  EXPECT_EQ(rig->transport->getClipState(kClip), PlaybackState::Paused);
  EXPECT_TRUE(rig->lastBlockSilent(512));
  const size_t resumeFrame = rig->frames();
  ASSERT_EQ(rig->transport->resumeClip(kClip), SessionGraphError::OK);
  rig->render(512, 4);
  const auto resumed = rig->events.of(Kind::Resumed);
  ASSERT_EQ(resumed.size(), 1u);
  EXPECT_EQ(resumed[0].clipPosition, 24000);
  EXPECT_TRUE(resumeHalfEquivalent(ref.out[0], seekFrame, rig->out[0], resumeFrame, ramp)
              << "seek target");
}

TEST_F(ClipPauseResumeTest, GainAndMuteChangedWhilePausedApplyOnResume) {
  const size_t ramp = rampFrames(kRate);
  const auto schedule = uniformSchedule(512, 40);
  const auto pause = pauseThenResume(8, 16);
  const auto ref = renderClip(programPath(), kRate, schedule, {});
  const auto out = renderClip(programPath(), kRate, schedule, {}, [&](size_t block, Rig& rig) {
    if (block == 12) {
      EXPECT_EQ(rig.transport->updateClipGain(kClip, -12.0f), SessionGraphError::OK);
    }
    pause(block, rig);
  });
  const float scale = std::pow(10.0f, -12.0f / 20.0f);
  EXPECT_TRUE(pauseEquivalent(ref->out[0], out->out[0], 8 * 512, 16 * 512, ramp, scale));

  auto muted = pausedRig();
  muted->updateMetadata(kClip, [](ClipMetadata& m) { m.muted = true; });
  muted->render(512);
  const size_t resumeFrame = muted->frames();
  ASSERT_EQ(muted->transport->resumeClip(kClip), SessionGraphError::OK);
  muted->render(512, 8);
  EXPECT_EQ(muted->transport->getClipState(kClip), PlaybackState::Playing);
  for (size_t i = resumeFrame; i < muted->frames(); ++i) {
    ASSERT_EQ(muted->out[0][i], 0.0f) << "frame " << i;
  }
}

TEST_F(ClipPauseResumeTest, TrimOutMovedBeforeHeldPositionEndsOnResume) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath());
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(512, 58);
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(512, 2);
  ASSERT_EQ(rig.transport->getClipPosition(kClip), 58 * 512 + 480);
  ASSERT_EQ(rig.transport->updateClipTrimPoints(kClip, 0, 20000), SessionGraphError::OK);
  rig.render(512, 50);
  EXPECT_EQ(rig.events.count(Kind::Stopped), 0u);
  EXPECT_EQ(rig.transport->getClipState(kClip), PlaybackState::Paused);
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(512);
  EXPECT_TRUE(rig.lastBlockSilent(512));
  EXPECT_EQ(rig.events.count(Kind::Stopped), 1u);
  EXPECT_EQ(rig.events.count(Kind::Resumed), 0u);
}

TEST_F(ClipPauseResumeTest, StreamedVoiceResumesWithoutUnderrun) {
  const std::string path = wav("streamed", programSource(kRate, 10 * kRate));
  const size_t ramp = rampFrames(kRate);
  constexpr size_t kBlock = 512;
  const auto pace = [] { std::this_thread::sleep_for(std::chrono::milliseconds(2)); };

  Rig ref(TransportConfig{.sampleRate = kRate});
  ref.addClip(kClip, path);
  ASSERT_EQ(ref.transport->startClip(kClip), SessionGraphError::OK);
  ref.render(kBlock, 60);

  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.transport->setPreparedSourceMaxFrames(4096);
  rig.addClip(kClip, path);
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  for (int block = 0; block < 8; ++block) {
    rig.render(kBlock);
    pace();
  }
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(kBlock, 200);
  const size_t resumeFrame = rig.frames();
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  while (rig.frames() < resumeFrame + (60 - 8) * kBlock) {
    rig.render(kBlock);
    pace();
  }
  EXPECT_EQ(rig.events.count(Kind::Underrun), 0u);
  EXPECT_TRUE(pauseHalfEquivalent(ref.out[0], rig.out[0], 8 * kBlock, resumeFrame, ramp));
  EXPECT_TRUE(resumeHalfEquivalent(ref.out[0], 8 * kBlock + ramp, rig.out[0], resumeFrame, ramp));

  // Seeks while paused prime their pages; resume from the last one plays without a miss.
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(kBlock, 2);
  for (const int64_t position : {300000, 12000, 250000, 96000, 470000, 4000, 180000, 333333}) {
    ASSERT_EQ(rig.transport->seekClip(kClip, position), SessionGraphError::OK) << position;
    rig.render(kBlock);
  }
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  for (int block = 0; block < 40; ++block) {
    rig.render(kBlock);
    pace();
  }
  EXPECT_EQ(rig.events.count(Kind::Underrun), 0u);
  EXPECT_EQ(rig.events.of(Kind::Resumed).back().clipPosition, 333333);
}

// --- R11, R12: hot swap, routing and rebuild -----------------------------------------------------

TEST_F(ClipPauseResumeTest, ControllerSurvivesDriverSwapAndRerouteWhilePaused) {
  constexpr ClipHandle kA = 1;
  constexpr ClipHandle kB = 2;
  const size_t ramp = rampFrames(kRate);
  const TransportConfig config{.sampleRate = kRate, .outputChannels = 4};
  // Driver 1: blocks of 512 through processAudio(); driver 2: blocks of 128 with a time
  // reference whose first block is a discontinuity.
  const auto driveSchedule = [](Rig& rig, const std::function<void(size_t block)>& hook) {
    for (size_t block = 0; block < 12; ++block) {
      hook(block);
      rig.render(512);
    }
    for (size_t block = 12; block < 12 + 48; ++block) {
      hook(block);
      rig.renderWithReference(128, block == 12);
    }
  };
  const size_t pauseFrame = 8 * 512;
  const size_t resumeFrame = 12 * 512 + 16 * 128;

  Rig refA(config);
  refA.addClip(kA, sinePath());
  ASSERT_EQ(refA.transport->setGroupOutputBus(0, OutputBusRoute{0, 2}), SessionGraphError::OK);
  ASSERT_EQ(refA.transport->startClip(kA), SessionGraphError::OK);
  driveSchedule(refA, [](size_t) {});

  Rig refB(config);
  refB.addClip(kB, programPath(), [](ClipMetadata& m) { m.routingGroup = 1; });
  ASSERT_EQ(refB.transport->setGroupOutputBus(1, OutputBusRoute{0, 2}), SessionGraphError::OK);
  ASSERT_EQ(refB.transport->startClip(kB), SessionGraphError::OK);
  driveSchedule(refB, [](size_t) {});

  Rig rig(config);
  rig.addClip(kA, sinePath());
  rig.addClip(kB, programPath(), [](ClipMetadata& m) { m.routingGroup = 1; });
  ASSERT_EQ(rig.transport->setGroupOutputBus(0, OutputBusRoute{0, 2}), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->setGroupOutputBus(1, OutputBusRoute{0, 2}), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->startClip(kA), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->startClip(kB), SessionGraphError::OK);
  uint32_t voiceA = 0;
  int64_t heldPosition = -1;
  driveSchedule(rig, [&](size_t block) {
    if (block == 8) {
      voiceA = rig.newestVoiceId(kA);
      EXPECT_EQ(rig.transport->pauseClip(kA), SessionGraphError::OK);
    }
    if (block == 12) {
      // The swap: no render call; re-route the paused clip's group and toggle its mute.
      heldPosition = rig.transport->getClipPosition(kA);
      EXPECT_EQ(rig.transport->setGroupOutputBus(0, OutputBusRoute{2, 2}), SessionGraphError::OK);
      EXPECT_EQ(rig.transport->getRoutingMatrix()->setGroupMute(0, true), SessionGraphError::OK);
      EXPECT_EQ(rig.transport->getRoutingMatrix()->setGroupMute(0, false), SessionGraphError::OK);
    }
    if (block == 28) {
      EXPECT_EQ(rig.transport->getClipState(kA), PlaybackState::Paused);
      EXPECT_EQ(rig.newestVoiceId(kA), voiceA);
      EXPECT_EQ(rig.transport->getClipPosition(kA), heldPosition);
      EXPECT_EQ(rig.transport->resumeClip(kA), SessionGraphError::OK);
    }
  });

  // B alone on outputs 0-1 from the hold on, bit-exact across the swap.
  for (size_t channel = 0; channel < 2; ++channel) {
    for (size_t i = pauseFrame + ramp; i < rig.frames(); ++i) {
      ASSERT_EQ(rig.out[channel][i], refB.out[channel][i]) << "channel " << channel << " " << i;
    }
  }
  // A contributes nothing to outputs 2-3 until it resumes there.
  for (size_t channel = 2; channel < 4; ++channel) {
    for (size_t i = 0; i < resumeFrame; ++i) {
      ASSERT_EQ(rig.out[channel][i], 0.0f) << "channel " << channel << " " << i;
    }
  }
  EXPECT_TRUE(resumeHalfEquivalent(refA.out[0], pauseFrame + ramp, rig.out[2], resumeFrame, ramp));
  EXPECT_TRUE(resumeHalfEquivalent(refA.out[1], pauseFrame + ramp, rig.out[3], resumeFrame, ramp));
  EXPECT_EQ(rig.events.count(Kind::Paused, kA), 1u);
  EXPECT_EQ(rig.events.count(Kind::Resumed, kA), 1u);
  EXPECT_EQ(rig.events.count(Kind::Started), 2u);
  EXPECT_EQ(rig.events.count(Kind::Stopped), 0u);

  // Variant: move the paused clip to another group through its metadata.
  Rig moved(config);
  moved.addClip(kA, sinePath());
  ASSERT_EQ(moved.transport->setGroupOutputBus(0, OutputBusRoute{0, 2}), SessionGraphError::OK);
  ASSERT_EQ(moved.transport->setGroupOutputBus(1, OutputBusRoute{2, 2}), SessionGraphError::OK);
  ASSERT_EQ(moved.transport->startClip(kA), SessionGraphError::OK);
  driveSchedule(moved, [&](size_t block) {
    if (block == 8) {
      EXPECT_EQ(moved.transport->pauseClip(kA), SessionGraphError::OK);
    }
    if (block == 12) {
      moved.updateMetadata(kA, [](ClipMetadata& m) { m.routingGroup = 1; });
    }
    if (block == 28) {
      EXPECT_EQ(moved.transport->resumeClip(kA), SessionGraphError::OK);
    }
  });
  EXPECT_TRUE(pauseHalfEquivalent(refA.out[0], moved.out[0], pauseFrame, resumeFrame, ramp)
              << "left");
  for (size_t i = pauseFrame + ramp; i < moved.frames(); ++i) {
    ASSERT_EQ(moved.out[0][i], 0.0f);
    ASSERT_EQ(moved.out[1][i], 0.0f);
  }
  EXPECT_TRUE(
      resumeHalfEquivalent(refA.out[0], pauseFrame + ramp, moved.out[2], resumeFrame, ramp));
  EXPECT_TRUE(
      resumeHalfEquivalent(refA.out[1], pauseFrame + ramp, moved.out[3], resumeFrame, ramp));
}

TEST_F(ClipPauseResumeTest, RebuildEndsPausedVoiceAsReportedStop) {
  auto rig = pausedRig();
  const uint32_t voiceId = rig->newestVoiceId(kClip);
  ASSERT_EQ(rig->transport->stopAllClips(), SessionGraphError::OK);
  rig->render(512);
  const auto stopped = rig->events.of(Kind::Stopped);
  ASSERT_EQ(stopped.size(), 1u);
  EXPECT_EQ(stopped[0].handle, kClip);
  EXPECT_EQ(stopped[0].tag, 5u);
  EXPECT_EQ(stopped[0].voiceId, voiceId);
  EXPECT_EQ(rig->transport->getTotalActiveVoiceCount(), 0u);
  EXPECT_EQ(rig->transport->getClipState(kClip), PlaybackState::Stopped);
  EXPECT_EQ(rig->transport->unregisterClipAudio(kClip), SessionGraphError::OK);
  rig.reset();

  Rig rebuilt(TransportConfig{.sampleRate = kRate});
  rebuilt.addClip(kClip, programPath());
  EXPECT_EQ(rebuilt.transport->getClipState(kClip), PlaybackState::Stopped);
  EXPECT_EQ(rebuilt.transport->pauseClip(kClip), SessionGraphError::NotReady);
  EXPECT_EQ(rebuilt.transport->resumeClip(kClip), SessionGraphError::NotReady);
  rebuilt.render(512, 2);
  EXPECT_TRUE(rebuilt.events.events.empty());
}

TEST_F(ClipPauseResumeTest, PausedVoiceRefusesUnregister) {
  auto rig = pausedRig();
  EXPECT_EQ(rig->transport->unregisterClipAudio(kClip), SessionGraphError::NotReady);
  EXPECT_EQ(rig->transport->prepareClipAudio(kClip), SessionGraphError::OK);
}

// --- R9: realtime --------------------------------------------------------------------------------

TEST_F(ClipPauseResumeTest, PauseAndResumeRenderIsAllocationFree) {
  Rig rig(TransportConfig{.sampleRate = kRate});
  rig.addClip(kClip, programPath());
  ASSERT_EQ(rig.transport->startClip(kClip), SessionGraphError::OK);
  rig.render(512, 2);
  rig.out[0].reserve(64 * 512);
  rig.out[1].reserve(64 * 512);
  rig.events.events.reserve(64);

  orpheus::tests::support::RtGuardState::reset();
  rig.guardRender = true;
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(128, 6);
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(128, 6);
  ASSERT_EQ(rig.transport->pauseClip(kClip), SessionGraphError::OK);
  rig.render(128);
  ASSERT_EQ(rig.transport->resumeClip(kClip), SessionGraphError::OK);
  rig.render(128, 6);
  rig.guardRender = false;

  EXPECT_EQ(rig.events.count(Kind::Paused), 1u);
  EXPECT_EQ(rig.events.count(Kind::Resumed), 1u);
  EXPECT_EQ(orpheus::tests::support::RtGuardState::allocViolations(), 0u);
  EXPECT_EQ(orpheus::tests::support::RtGuardState::deallocViolations(), 0u);
}

} // namespace
