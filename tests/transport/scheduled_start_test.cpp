// SPDX-License-Identifier: MIT
//
// Sample-accurate scheduled clip starts: ITransportController::startClipAfter(), startClipAt()
// and cancelScheduledStart() (the Fire Next acceptance list of OCC389 section 6).
//
// Every audio expectation compares a scheduled render against solo renders of the same clips:
// the scheduled output minus the source clip's solo render must equal the follower's solo render
// shifted to the expected start sample, so a start one sample early or late is a failure. The
// expected sample is computed from the source clip's trim length and rate, not read back from
// the engine, and the follower's reported start is checked against both.

#include "../../src/core/transport/transport_controller.h"

#include <orpheus/audio_file_writer.h>

#include "../support/rt_guard.hpp"
#include "../support/synth.hpp"
#include "../support/unique_temp_dir.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace orpheus;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kRate = 48000;
constexpr double kTolerance = 1e-6;

constexpr ClipHandle kA = 1;
constexpr ClipHandle kB = 2;
constexpr ClipHandle kC = 3;
constexpr ClipHandle kPeer = 4;
constexpr ClipHandle kPeerOther = 5;

constexpr StartRequestTag kTagA = 1;
constexpr StartRequestTag kTagB = 2;
constexpr StartRequestTag kTagC = 3;

// --- Sources -------------------------------------------------------------------------------

enum class Material { SineA, SineB, ProgramA, ProgramB, DcPeer, DcOther };

constexpr size_t kSourceFrames = 2 * kRate;

/// Three partials and fixed-seed noise, 0.06 each: peak <= 0.24, so +10 dB stays below the
/// master clip-protection knee.
std::vector<float> programSource(uint32_t seed, size_t frames) {
  std::vector<float> samples(frames);
  uint32_t state = seed;
  for (size_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(kRate);
    double value = 0.06 * (std::sin(2.0 * kPi * 220.0 * t) + std::sin(2.0 * kPi * 1730.0 * t) +
                           std::sin(2.0 * kPi * 5210.0 * t));
    state = state * 1664525u + 1013904223u;
    value += 0.06 * (static_cast<double>(state >> 8) / 8388608.0 - 1.0);
    samples[i] = static_cast<float>(value);
  }
  return samples;
}

std::vector<float> sourceSamples(Material material) {
  switch (material) {
  case Material::SineA:
    return orpheus::tests::support::GenerateSine(kSourceFrames, kRate, 1000, 0.2f);
  case Material::SineB:
    return orpheus::tests::support::GenerateSine(kSourceFrames, kRate, 1730, 0.2f);
  case Material::ProgramA:
    return programSource(0x1234567u, kSourceFrames);
  case Material::ProgramB:
    return programSource(0x7654321u, kSourceFrames);
  case Material::DcPeer:
    return std::vector<float>(kSourceFrames, 0.1f);
  case Material::DcOther:
    return std::vector<float>(kSourceFrames, 0.03f);
  }
  return {};
}

void writeMonoWav(const std::string& path, const std::vector<float>& samples) {
  auto writer = createAudioFileWriter();
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_rate = kRate;
  config.num_channels = 1;
  config.sample_format = AudioSampleFormat::Float32;
  ASSERT_EQ(writer->open(path, config), SessionGraphError::OK);
  const Result<size_t> written = writer->writeSamples(samples.data(), samples.size());
  ASSERT_TRUE(written.isOk()) << written.errorMessage;
  ASSERT_EQ(written.value, samples.size());
  ASSERT_EQ(writer->close(), SessionGraphError::OK);
}

// --- Harness -------------------------------------------------------------------------------

struct StartEvent {
  ClipHandle handle;
  StartRequestTag tag;
  uint32_t voiceId;
  int64_t position;
};

struct DropEvent {
  ClipHandle handle;
  StartRequestTag tag;
  StartSettlementOutcome outcome;
  int64_t position;
};

class Recorder final : public ITransportCallback {
public:
  void onClipStarted(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    started.push_back(StartEvent{h, t, v, p.samples});
  }
  void onClipStopped(ClipHandle h, StartRequestTag t, uint32_t v, TransportPosition p) override {
    stopped.push_back(StartEvent{h, t, v, p.samples});
  }
  void onClipLooped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onBufferUnderrun(TransportPosition) override {
    ++underruns;
  }
  void onScheduledStartDropped(ClipHandle h, StartRequestTag t, StartSettlementOutcome o,
                               TransportPosition p) override {
    dropped.push_back(DropEvent{h, t, o, p.samples});
  }

  std::vector<StartEvent> startsWithTag(StartRequestTag tag) const {
    std::vector<StartEvent> result;
    std::copy_if(started.begin(), started.end(), std::back_inserter(result),
                 [&](const StartEvent& e) { return e.tag == tag; });
    return result;
  }
  std::vector<DropEvent> dropsWithTag(StartRequestTag tag) const {
    std::vector<DropEvent> result;
    std::copy_if(dropped.begin(), dropped.end(), std::back_inserter(result),
                 [&](const DropEvent& e) { return e.tag == tag; });
    return result;
  }

  std::vector<StartEvent> started;
  std::vector<StartEvent> stopped;
  std::vector<DropEvent> dropped;
  size_t underruns = 0;
};

using Channels = std::vector<std::vector<float>>;

/// One controller, its callback recorder and every rendered output sample. The output keeps one
/// vector per channel ever active, so a width change leaves the earlier channels' history.
class Rig {
public:
  explicit Rig(const TransportConfig& config)
      : transport(std::make_unique<TransportController>(nullptr, config)),
        out(config.outputChannels), m_capacity(config.maxBlockFrames) {
    resizeBuffers(config.outputChannels);
    transport->setCallback(&events);
  }
  ~Rig() {
    transport->setCallback(nullptr);
  }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  void render(size_t frames) {
    for (auto& buffer : m_buffers) {
      std::fill(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(frames), 0.0f);
    }
    {
      std::optional<orpheus::tests::support::RtSection> section;
      if (guardRender) {
        section.emplace();
      }
      transport->processAudio(m_pointers.data(), m_pointers.size(), frames);
    }
    transport->processCallbacks();
    for (size_t channel = 0; channel < out.size(); ++channel) {
      if (channel < m_buffers.size()) {
        out[channel].insert(out[channel].end(), m_buffers[channel].begin(),
                            m_buffers[channel].begin() + static_cast<std::ptrdiff_t>(frames));
      } else {
        out[channel].insert(out[channel].end(), frames, 0.0f);
      }
    }
    m_rendered += static_cast<int64_t>(frames);
  }

  /// Change the output count live; channels never seen before read as silence for the past.
  SessionGraphError setOutputChannels(uint32_t channels) {
    const SessionGraphError result = transport->setOutputChannelCount(channels);
    if (result == SessionGraphError::OK) {
      resizeBuffers(channels);
      while (out.size() < channels) {
        out.emplace_back(static_cast<size_t>(m_rendered), 0.0f);
      }
    }
    return result;
  }

  void addClip(ClipHandle handle, const std::string& path,
               const std::function<void(ClipMetadata&)>& edit = {}) {
    ASSERT_EQ(transport->registerClipAudio(handle, path), SessionGraphError::OK);
    if (edit) {
      auto metadata = transport->getClipMetadata(handle);
      ASSERT_TRUE(metadata.has_value());
      edit(*metadata);
      ASSERT_EQ(transport->updateClipMetadata(handle, *metadata), SessionGraphError::OK);
    }
  }

  std::unique_ptr<TransportController> transport;
  Recorder events;
  Channels out;
  bool guardRender = false; ///< Wrap processAudio in an RtSection (allocation guard)

private:
  void resizeBuffers(size_t channels) {
    m_buffers.assign(channels, std::vector<float>(m_capacity));
    m_pointers.resize(channels);
    for (size_t channel = 0; channel < channels; ++channel) {
      m_pointers[channel] = m_buffers[channel].data();
    }
  }

  size_t m_capacity;
  int64_t m_rendered = 0;
  std::vector<std::vector<float>> m_buffers;
  std::vector<float*> m_pointers;
};

using BlockHook = std::function<void(size_t block, Rig& rig)>;

/// Render blocks [from, to) of size bs, calling hook before each block.
void renderBlocks(Rig& rig, size_t bs, size_t from, size_t to, const BlockHook& hook = {}) {
  for (size_t block = from; block < to; ++block) {
    if (hook) {
      hook(block, rig);
    }
    rig.render(bs);
  }
}

size_t roundUp(int64_t value, size_t multiple) {
  const auto m = static_cast<int64_t>(multiple);
  return static_cast<size_t>((value + m - 1) / m * m);
}

/// Everything a test chooses about one clip.
struct ClipSpec {
  Material material = Material::ProgramA;
  int64_t trimOut = 0; ///< Source frames; 0 plays the whole file
  double rate = 1.0;
  float gainDb = 0.0f;
  double fadeIn = 0.0;
  double fadeOut = 0.005; ///< Natural-END fade
  double delay = 0.0;
  RoutingGroupIndex group = 0;
  VoiceMode voiceMode = VoiceMode::Polyphonic;
  bool loop = false;
  bool stopOthers = false;
};

std::function<void(ClipMetadata&)> metadataFor(const ClipSpec& spec) {
  return [spec](ClipMetadata& m) {
    m.trimOutSamples = spec.trimOut;
    m.playbackRate = spec.rate;
    m.gainDb = spec.gainDb;
    m.fadeInSeconds = spec.fadeIn;
    m.fadeOutSeconds = spec.fadeOut;
    m.playDelaySeconds = spec.delay;
    m.routingGroup = spec.group;
    m.voiceMode = spec.voiceMode;
    m.loopEnabled = spec.loop;
    m.stopOthersOnPlay = spec.stopOthers;
  };
}

/// Output frames a clip programs: source frames over the playback rate.
int64_t programmedFrames(const ClipSpec& spec) {
  return static_cast<int64_t>(std::llround(static_cast<double>(spec.trimOut) / spec.rate));
}

// --- Measurements --------------------------------------------------------------------------

double sampleOf(const std::vector<float>& v, int64_t i) {
  return i >= 0 && i < static_cast<int64_t>(v.size())
             ? static_cast<double>(v[static_cast<size_t>(i)])
             : 0.0;
}

/// dst += scale * src, with src delayed by shift frames (frames beyond dst are dropped).
void accumulate(Channels& dst, const Channels& src, int64_t shift, float scale = 1.0f) {
  for (size_t c = 0; c < dst.size() && c < src.size(); ++c) {
    for (size_t i = 0; i < src[c].size(); ++i) {
      const int64_t j = static_cast<int64_t>(i) + shift;
      if (j >= 0 && j < static_cast<int64_t>(dst[c].size())) {
        dst[c][static_cast<size_t>(j)] += scale * src[c][i];
      }
    }
  }
}

Channels minus(const Channels& a, const Channels& b, int64_t shiftB = 0) {
  Channels result = a;
  accumulate(result, b, shiftB, -1.0f);
  return result;
}

Channels silence(size_t channels, size_t frames) {
  return Channels(channels, std::vector<float>(frames, 0.0f));
}

/// Largest absolute value over frames [from, to) of the first two channels.
double maxAbs(const Channels& a, int64_t from = 0,
              int64_t to = std::numeric_limits<int64_t>::max()) {
  double worst = 0.0;
  for (size_t c = 0; c < a.size() && c < 2; ++c) {
    const int64_t end = std::min<int64_t>(to, static_cast<int64_t>(a[c].size()));
    for (int64_t i = std::max<int64_t>(from, 0); i < end; ++i) {
      worst = std::max(worst, std::fabs(sampleOf(a[c], i)));
    }
  }
  return worst;
}

double maxDiff(const Channels& a, const Channels& b, int64_t from = 0,
               int64_t to = std::numeric_limits<int64_t>::max()) {
  double worst = 0.0;
  for (size_t c = 0; c < 2 && c < a.size() && c < b.size(); ++c) {
    const int64_t end =
        std::min<int64_t>(to, static_cast<int64_t>(std::max(a[c].size(), b[c].size())));
    for (int64_t i = std::max<int64_t>(from, 0); i < end; ++i) {
      worst = std::max(worst, std::fabs(sampleOf(a[c], i) - sampleOf(b[c], i)));
    }
  }
  return worst;
}

/// Index of the last frame that is not exactly zero on any of the first two channels, or -1.
int64_t lastNonZero(const Channels& a) {
  int64_t last = -1;
  for (size_t c = 0; c < a.size() && c < 2; ++c) {
    for (int64_t i = static_cast<int64_t>(a[c].size()) - 1; i > last; --i) {
      if (a[c][static_cast<size_t>(i)] != 0.0f) {
        last = i;
        break;
      }
    }
  }
  return last;
}

struct Alignment {
  int64_t start = -1;
  double deviation = std::numeric_limits<double>::infinity();
  double early = 0.0; ///< Largest residual magnitude before the start
};

/// Where does `ref` start inside `residual`? Tries every start within radius of `expected` and
/// keeps the one whose copy of `ref` matches the residual best.
Alignment alignStart(const Channels& residual, const Channels& ref, int64_t expected,
                     int64_t radius = 4) {
  Alignment best;
  for (int64_t d = std::max<int64_t>(0, expected - radius); d <= expected + radius; ++d) {
    double deviation = 0.0;
    for (size_t c = 0; c < 2 && c < residual.size() && c < ref.size(); ++c) {
      for (size_t i = 0; i < ref[c].size(); ++i) {
        const int64_t j = d + static_cast<int64_t>(i);
        if (j >= static_cast<int64_t>(residual[c].size())) {
          break;
        }
        deviation = std::max(deviation,
                             std::fabs(sampleOf(residual[c], j) - static_cast<double>(ref[c][i])));
      }
    }
    if (deviation < best.deviation) {
      best.start = d;
      best.deviation = deviation;
    }
  }
  best.early = maxAbs(residual, 0, best.start);
  return best;
}

std::optional<StartSettlementRecord> settlementFor(const Rig& rig, StartRequestTag tag) {
  const StartSettlementSnapshot snapshot = rig.transport->getStartSettlementSnapshot();
  for (uint32_t i = 0; i < snapshot.entryCount; ++i) {
    if (snapshot.entries[i].requestTag == tag) {
      return snapshot.entries[i];
    }
  }
  return std::nullopt;
}

/// The scheduled start `tag` of `handle` settled exactly once as `outcome`, by callback and by
/// settlement record, and never started.
void expectDropped(const Rig& rig, ClipHandle handle, StartRequestTag tag,
                   StartSettlementOutcome outcome) {
  const auto drops = rig.events.dropsWithTag(tag);
  ASSERT_EQ(drops.size(), 1u) << "tag " << tag;
  EXPECT_EQ(drops[0].handle, handle);
  EXPECT_EQ(drops[0].outcome, outcome);
  EXPECT_TRUE(rig.events.startsWithTag(tag).empty()) << "tag " << tag << " started";
  const auto record = settlementFor(rig, tag);
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->handle, handle);
  EXPECT_EQ(record->outcome, outcome);
}

/// The scheduled start `tag` of `handle` started once at `sample` by callback and by record.
void expectStartedAt(const Rig& rig, ClipHandle handle, StartRequestTag tag, int64_t sample) {
  const auto starts = rig.events.startsWithTag(tag);
  ASSERT_EQ(starts.size(), 1u) << "tag " << tag;
  EXPECT_EQ(starts[0].handle, handle);
  EXPECT_EQ(starts[0].position, sample);
  const auto record = settlementFor(rig, tag);
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->handle, handle);
  EXPECT_EQ(record->outcome, StartSettlementOutcome::Started);
  EXPECT_EQ(record->position.samples, sample);
  EXPECT_EQ(starts[0].voiceId, record->voiceId);
  EXPECT_TRUE(rig.events.dropsWithTag(tag).empty());
}

/// Worst start error seen across a matrix of cases, in samples.
struct WorstError {
  int64_t samples = 0;
  double deviation = 0.0;
  size_t cases = 0;

  void note(int64_t expected, int64_t reported, int64_t settled, int64_t measured, double dev) {
    samples = std::max({samples, std::abs(reported - expected), std::abs(settled - expected),
                        std::abs(measured - expected)});
    deviation = std::max(deviation, dev);
    ++cases;
  }
};

class ScheduledStartTest : public ::testing::Test {
protected:
  static TransportConfig config(uint32_t channels = 2) {
    TransportConfig c{.sampleRate = kRate};
    c.outputChannels = channels;
    c.masterClippingProtection = false; // sums of overlapping clips stay linear
    return c;
  }

  const std::string& path(Material material) {
    auto& entry = m_paths[material];
    if (entry.empty()) {
      entry = (m_dir.path() / ("material_" + std::to_string(static_cast<int>(material)) + ".wav"))
                  .string();
      writeMonoWav(entry, sourceSamples(material));
    }
    return entry;
  }

  void addClip(Rig& rig, ClipHandle handle, const ClipSpec& spec) {
    rig.addClip(handle, path(spec.material), metadataFor(spec));
  }

  /// A fresh rig with the given clips registered under their handles.
  std::unique_ptr<Rig> makeRig(const std::map<ClipHandle, ClipSpec>& clips, uint32_t channels = 2) {
    auto rig = std::make_unique<Rig>(config(channels));
    for (const auto& [handle, spec] : clips) {
      addClip(*rig, handle, spec);
    }
    return rig;
  }

  /// One clip played alone: startClip before block startBlock, rendered for `frames` frames.
  Channels solo(ClipHandle handle, const ClipSpec& spec, size_t bs, size_t frames,
                size_t startBlock = 0, const BlockHook& hook = {}) {
    auto rig = makeRig({{handle, spec}});
    const size_t blocks = frames / bs;
    renderBlocks(*rig, bs, 0, startBlock, hook);
    EXPECT_EQ(rig->transport->startClip(handle, handle), SessionGraphError::OK);
    renderBlocks(*rig, bs, startBlock, blocks, hook);
    return rig->out;
  }

private:
  orpheus::tests::support::UniqueTempDir m_dir{"orpheus_scheduled_start"};
  std::map<Material, std::string> m_paths;
};

// --- R1: abut ------------------------------------------------------------------------------

struct AbutCase {
  Material a = Material::ProgramA;
  Material b = Material::ProgramB;
  int64_t aTrimOut = 12000;
  double rate = 1.0;
  float gainDb = 0.0f;
  double aFadeOut = 0.005;
  double bFadeIn = 0.0;
  double bDelay = 0.0;
  size_t blockSize = 256;
  size_t startBlock = 0; ///< Blocks rendered before A starts
};

struct AbutResult {
  int64_t expectedEnd = 0;
  int64_t reported = -1;
  int64_t settled = -1;
  int64_t measured = -1;
  double deviation = 0.0;
};

constexpr int64_t kBTrimOut = 6000;

class AbutTest : public ScheduledStartTest {
protected:
  /// A then B through startClipAfter. B's first rendered sample must be A's end sample.
  void abut(const AbutCase& c, AbutResult& result) {
    const size_t bs = c.blockSize;
    ClipSpec a{.material = c.a,
               .trimOut = c.aTrimOut,
               .rate = c.rate,
               .gainDb = c.gainDb,
               .fadeOut = c.aFadeOut};
    ClipSpec b{.material = c.b,
               .trimOut = kBTrimOut,
               .rate = c.rate,
               .gainDb = c.gainDb,
               .fadeIn = c.bFadeIn,
               .fadeOut = 0.0,
               .delay = c.bDelay};
    const int64_t aFrames = programmedFrames(a);
    const int64_t bFrames = programmedFrames(b) + std::llround(c.bDelay * kRate);
    const size_t refBFrames = roundUp(bFrames + 1024, bs);
    const size_t total = roundUp(static_cast<int64_t>(c.startBlock * bs) + aFrames +
                                     static_cast<int64_t>(refBFrames),
                                 bs) +
                         bs;
    const size_t blocks = total / bs;

    const Channels refA = solo(kA, a, bs, total, c.startBlock);
    const Channels refB = solo(kB, b, bs, refBFrames);

    auto rig = makeRig({{kA, a}, {kB, b}});
    renderBlocks(*rig, bs, 0, c.startBlock);
    ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    ASSERT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
    renderBlocks(*rig, bs, c.startBlock, blocks);

    // A's end, computed from its trim length and rate.
    const int64_t aStart = static_cast<int64_t>(c.startBlock * bs);
    ASSERT_EQ(rig->events.startsWithTag(kTagA).size(), 1u);
    EXPECT_EQ(rig->events.startsWithTag(kTagA)[0].position, aStart);
    const int64_t end = aStart + aFrames;
    result.expectedEnd = end;

    // The render of A alone agrees with that arithmetic.
    if (c.aFadeOut > 0.0) {
      const int64_t last = lastNonZero(refA);
      EXPECT_GE(last, end - 4) << "A's natural-END fade ends before the computed end";
      EXPECT_LE(last, end - 1) << "A is audible at or after the computed end";
    } else {
      EXPECT_GT(maxAbs(refA, end, end + 480), 0.0) << "A has no de-click tail past its end";
    }

    // The reported start and the settlement are the end sample.
    const auto starts = rig->events.startsWithTag(kTagB);
    ASSERT_EQ(starts.size(), 1u);
    result.reported = starts[0].position;
    const auto record = settlementFor(*rig, kTagB);
    ASSERT_TRUE(record.has_value());
    result.settled = record->position.samples;
    expectStartedAt(*rig, kB, kTagB, end);
    EXPECT_TRUE(rig->events.dropped.empty());

    // The rendered start is the end sample: no gap, no overlap, nothing earlier.
    const Alignment alignment = alignStart(minus(rig->out, refA), refB, end);
    result.measured = alignment.start;
    result.deviation = std::max(alignment.deviation, alignment.early);
    EXPECT_EQ(alignment.start, end);
    EXPECT_LE(alignment.deviation, kTolerance);
    EXPECT_LE(alignment.early, kTolerance);
  }

  void run(const AbutCase& c, WorstError& worst) {
    AbutResult r;
    ASSERT_NO_FATAL_FAILURE(abut(c, r));
    worst.note(r.expectedEnd, r.reported, r.settled, r.measured, r.deviation);
  }

  void report(const char* name, const WorstError& worst) {
    RecordProperty("cases", static_cast<int>(worst.cases));
    RecordProperty("max_start_error_samples", static_cast<int>(worst.samples));
    std::printf(
        "[ MEASURED ] %s: %zu cases, worst start error %lld samples, worst deviation %.3g\n", name,
        worst.cases, static_cast<long long>(worst.samples), worst.deviation);
    EXPECT_EQ(worst.samples, 0);
  }
};

TEST_F(AbutTest, BStartsExactlyAtAsEndAcrossRateGainFadeAndMaterial) {
  WorstError worst;
  for (const bool program : {false, true}) {
    for (const double rate : {0.5, 1.0, 2.0}) {
      for (const float gainDb : {-30.0f, 0.0f, 10.0f}) {
        for (const double bFadeIn : {0.0, 0.01}) {
          for (const double aFadeOut : {0.005, 0.0}) {
            SCOPED_TRACE(::testing::Message()
                         << (program ? "program" : "sine") << " rate " << rate << " gain " << gainDb
                         << " B fade-in " << bFadeIn << " A fade-out " << aFadeOut);
            AbutCase c;
            c.a = program ? Material::ProgramA : Material::SineA;
            c.b = program ? Material::ProgramB : Material::SineB;
            c.rate = rate;
            c.gainDb = gainDb;
            c.bFadeIn = bFadeIn;
            c.aFadeOut = aFadeOut;
            ASSERT_NO_FATAL_FAILURE(run(c, worst));
          }
        }
      }
    }
  }
  report("abut matrix", worst);
}

TEST_F(AbutTest, TheFollowersPlayDelayCountsFromTheEndSample) {
  WorstError worst;
  for (const double rate : {0.5, 1.0, 2.0}) {
    SCOPED_TRACE(::testing::Message() << "rate " << rate);
    AbutCase c;
    c.rate = rate;
    c.bDelay = 0.005;
    AbutResult r;
    ASSERT_NO_FATAL_FAILURE(abut(c, r));
    worst.note(r.expectedEnd, r.reported, r.settled, r.measured, r.deviation);
  }
  report("abut with play delay", worst);
}

TEST_F(AbutTest, EndsOnTheFirstAndLastFramesOfBlocksAtEveryBlockSize) {
  WorstError worst;
  for (const size_t bs : {size_t{64}, size_t{256}, size_t{1024}}) {
    // A starts at frame 0 (startBlock 0) and after three blocks; offsets are A's end sample
    // modulo the block size: 0 is the first frame of a block (A's last frame is the previous
    // block's last), 1 puts A's last frame on a block's first frame, bs - 1 puts the end on a
    // block's last frame.
    for (const size_t startBlock : {size_t{0}, size_t{3}}) {
      for (const int64_t offset :
           {int64_t{0}, int64_t{1}, static_cast<int64_t>(bs / 2), static_cast<int64_t>(bs) - 1}) {
        SCOPED_TRACE(::testing::Message()
                     << "block " << bs << " start block " << startBlock << " offset " << offset);
        AbutCase c;
        c.blockSize = bs;
        c.startBlock = startBlock;
        c.aTrimOut = 4096 + offset;
        c.rate = 1.0;
        AbutResult r;
        ASSERT_NO_FATAL_FAILURE(abut(c, r));
        EXPECT_EQ(r.expectedEnd % static_cast<int64_t>(bs), offset);
        worst.note(r.expectedEnd, r.reported, r.settled, r.measured, r.deviation);
      }
    }
  }
  report("abut block edges", worst);
}

TEST_F(AbutTest, TheStartSampleDoesNotDependOnTheBlockSize) {
  AbutCase c;
  c.aTrimOut = 9037;
  c.rate = 0.5;
  std::optional<int64_t> expected;
  for (const size_t bs : {size_t{64}, size_t{256}, size_t{1024}}) {
    c.blockSize = bs;
    AbutResult r;
    ASSERT_NO_FATAL_FAILURE(abut(c, r));
    if (!expected) {
      expected = r.measured;
    }
    EXPECT_EQ(r.measured, *expected) << "block " << bs;
    EXPECT_EQ(r.measured, 18074);
  }
}

// --- R1: chain -----------------------------------------------------------------------------

TEST_F(ScheduledStartTest, ChainOfTenClipsHasNoGapOrOverlapAndNoDrift) {
  constexpr size_t kClips = 10;
  constexpr double kRates[] = {1.0, 0.5, 2.0};
  for (const size_t bs : {size_t{64}, size_t{256}, size_t{1024}}) {
    SCOPED_TRACE(::testing::Message() << "block " << bs);
    std::map<ClipHandle, ClipSpec> clips;
    std::vector<ClipSpec> specs;
    int64_t length = 0;
    for (size_t k = 0; k < kClips; ++k) {
      ClipSpec spec{.material = k % 2 == 0 ? Material::ProgramA : Material::SineB,
                    .trimOut = 2000 + 346 * static_cast<int64_t>(k),
                    .rate = kRates[k % 3],
                    .gainDb = -3.0f * static_cast<float>(k),
                    .fadeOut = 0.003};
      specs.push_back(spec);
      clips[static_cast<ClipHandle>(10 + k)] = spec;
      length += programmedFrames(spec);
    }
    const size_t startBlock = 2;
    const size_t total = roundUp(static_cast<int64_t>(startBlock * bs) + length + 2048, bs);

    auto rig = makeRig(clips);
    renderBlocks(*rig, bs, 0, startBlock);
    ASSERT_EQ(rig->transport->startClip(10, 100), SessionGraphError::OK);
    // A host schedules each link once the previous clip has started (its voice exists then),
    // well before that clip ends.
    size_t scheduled = 1;
    renderBlocks(*rig, bs, startBlock, total / bs, [&](size_t, Rig& r) {
      while (scheduled < kClips &&
             !r.events.startsWithTag(static_cast<StartRequestTag>(100 + scheduled - 1)).empty()) {
        EXPECT_EQ(r.transport->startClipAfter(static_cast<ClipHandle>(10 + scheduled),
                                              static_cast<StartRequestTag>(100 + scheduled - 1),
                                              static_cast<StartRequestTag>(100 + scheduled)),
                  SessionGraphError::OK);
        ++scheduled;
      }
    });
    ASSERT_EQ(scheduled, kClips);
    // Each clip starts at the previous start plus the previous clip's programmed length, and
    // the output is the sum of the ten solo renders at those starts.
    Channels expected = silence(2, total);
    int64_t previousEnd = static_cast<int64_t>(startBlock * bs);
    int64_t gapSum = 0;
    for (size_t k = 0; k < kClips; ++k) {
      const auto handle = static_cast<ClipHandle>(10 + k);
      const auto tag = static_cast<StartRequestTag>(100 + k);
      SCOPED_TRACE(::testing::Message() << "clip " << k);
      ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, handle, tag, previousEnd));
      const Channels one =
          solo(handle, specs[k], bs, roundUp(programmedFrames(specs[k]) + 1024, bs));
      EXPECT_LE(lastNonZero(one), programmedFrames(specs[k]) - 1);
      EXPECT_GE(lastNonZero(one), programmedFrames(specs[k]) - 4);
      accumulate(expected, one, previousEnd);
      const auto starts = rig->events.startsWithTag(tag);
      if (!starts.empty()) {
        gapSum += starts[0].position - previousEnd;
      }
      previousEnd += programmedFrames(specs[k]);
    }
    EXPECT_EQ(gapSum, 0);
    EXPECT_LE(maxDiff(rig->out, expected), kTolerance);
    EXPECT_TRUE(rig->events.dropped.empty());
  }
}

// --- R2, R3: startClipAt -------------------------------------------------------------------

struct AtCase {
  size_t blockSize;
  int64_t sample;
  size_t preBlocks; ///< Blocks rendered before the schedule is made
};

TEST_F(ScheduledStartTest, StartClipAtFiresOnTheRequestedSample) {
  const AtCase cases[] = {
      {256, 0, 0},               // current position, before any block
      {256, 4 * 256, 0},         // block boundary
      {256, 4 * 256 + 1, 0},     // second frame of a block
      {256, 4 * 256 + 128, 0},   // inside a block
      {256, 5 * 256 - 1, 0},     // last frame of a block
      {64, 100 * 64, 0},         // boundary at a small block
      {64, 100 * 64 + 63, 0},    // last frame of a small block
      {1024, 3 * 1024, 0},       // boundary at a large block
      {1024, 3 * 1024 + 517, 0}, // inside a large block
      {256, 3 * 256, 3},         // exactly the current position
      {256, 3 * 256 + 1, 3},     // one frame past the current position
      {256, 9 * 256 + 255, 3},   // scheduled while playing
  };
  WorstError worst;
  for (const double fadeIn : {0.0, 0.01}) {
    for (const AtCase& c : cases) {
      SCOPED_TRACE(::testing::Message() << "block " << c.blockSize << " sample " << c.sample
                                        << " pre " << c.preBlocks << " fade-in " << fadeIn);
      ClipSpec b{.material = Material::ProgramB, .trimOut = 6000, .fadeIn = fadeIn};
      const size_t refFrames = roundUp(programmedFrames(b) + 1024, c.blockSize);
      const Channels refB = solo(kB, b, c.blockSize, refFrames);
      auto rig = makeRig({{kB, b}});
      renderBlocks(*rig, c.blockSize, 0, c.preBlocks);
      ASSERT_EQ(rig->transport->startClipAt(kB, c.sample, kTagB), SessionGraphError::OK);
      const size_t blocks =
          roundUp(c.sample + static_cast<int64_t>(refFrames), c.blockSize) / c.blockSize + 1;
      renderBlocks(*rig, c.blockSize, c.preBlocks, blocks);
      ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, c.sample));
      const Alignment alignment = alignStart(rig->out, refB, c.sample);
      EXPECT_EQ(alignment.start, c.sample);
      EXPECT_LE(alignment.deviation, kTolerance);
      EXPECT_LE(alignment.early, kTolerance);
      worst.note(c.sample, rig->events.startsWithTag(kTagB)[0].position,
                 settlementFor(*rig, kTagB)->position.samples, alignment.start,
                 alignment.deviation);
    }
  }
  RecordProperty("max_start_error_samples", static_cast<int>(worst.samples));
  std::printf("[ MEASURED ] startClipAt: %zu cases, worst start error %lld samples\n", worst.cases,
              static_cast<long long>(worst.samples));
  EXPECT_EQ(worst.samples, 0);
}

TEST_F(ScheduledStartTest, APastSampleIsRefusedAndStartsNothing) {
  ClipSpec b{.material = Material::ProgramB, .trimOut = 6000};
  for (const int64_t behind : {int64_t{500}, int64_t{0}, int64_t{1023}}) {
    SCOPED_TRACE(::testing::Message() << "sample " << behind);
    auto rig = makeRig({{kB, b}});
    renderBlocks(*rig, 256, 0, 4); // transport position is now 1024
    // The call sees that the sample is behind the position; it never starts late.
    EXPECT_EQ(rig->transport->startClipAt(kB, behind, kTagB), SessionGraphError::InvalidParameter);
    renderBlocks(*rig, 256, 4, 12);
    EXPECT_EQ(maxAbs(rig->out), 0.0);
    EXPECT_FALSE(rig->transport->isClipPlaying(kB));
    EXPECT_TRUE(rig->events.started.empty());
    EXPECT_TRUE(rig->events.dropped.empty());
    EXPECT_FALSE(settlementFor(*rig, kTagB).has_value());
  }
}

TEST_F(ScheduledStartTest, TheCurrentPositionAtConsumptionStillFires) {
  ClipSpec b{.material = Material::ProgramB, .trimOut = 6000};
  auto rig = makeRig({{kB, b}});
  renderBlocks(*rig, 256, 0, 4);
  ASSERT_EQ(rig->transport->startClipAt(kB, 1024, kTagB), SessionGraphError::OK);
  renderBlocks(*rig, 256, 4, 6);
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, 1024));
}

// --- R5-R8: states -------------------------------------------------------------------------

constexpr int64_t kAFrames = 6000;
constexpr size_t kStateBlock = 256;

struct StateSpecs {
  ClipSpec a{.material = Material::ProgramA, .trimOut = kAFrames, .fadeOut = 0.005};
  ClipSpec b{.material = Material::ProgramB, .trimOut = 3000, .fadeOut = 0.0};
  ClipSpec c{.material = Material::SineB, .trimOut = 3000, .fadeOut = 0.0};
};

class StateTest : public ScheduledStartTest {
protected:
  /// A playing from block 0, B scheduled after it (when `schedule`), C registered and idle.
  /// Rendered for `blocks` blocks of 256, calling hook before each.
  std::unique_ptr<Rig> run(const StateSpecs& specs, bool schedule, size_t blocks,
                           const BlockHook& hook = {}) {
    auto rig = makeRig({{kA, specs.a}, {kB, specs.b}, {kC, specs.c}});
    EXPECT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    if (schedule) {
      EXPECT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
    }
    renderBlocks(*rig, kStateBlock, 0, blocks, hook);
    return rig;
  }

  /// The follower's solo render, long enough to cover its program and tail.
  Channels followerSolo(const StateSpecs& specs) {
    return solo(kB, specs.b, kStateBlock, roundUp(programmedFrames(specs.b) + 1024, kStateBlock));
  }

  /// B started at `end` through the schedule: the scheduled output minus the schedule-free
  /// reference is B's solo render there, and the reported start is `end`.
  void expectFollowerAt(const StateSpecs& specs, const Rig& rig, const Rig& reference,
                        int64_t end) {
    ASSERT_NO_FATAL_FAILURE(expectStartedAt(rig, kB, kTagB, end));
    const Alignment alignment = alignStart(minus(rig.out, reference.out), followerSolo(specs), end);
    EXPECT_EQ(alignment.start, end);
    EXPECT_LE(alignment.deviation, kTolerance);
    EXPECT_LE(alignment.early, kTolerance);
  }

  /// The schedule never fired and left no audible trace: the output is the reference's.
  void expectCancelled(const Rig& rig, const Rig& reference, int64_t cancelledBefore) {
    ASSERT_NO_FATAL_FAILURE(
        expectDropped(rig, kB, kTagB, StartSettlementOutcome::ScheduleCancelled));
    EXPECT_LT(rig.events.dropsWithTag(kTagB)[0].position, cancelledBefore);
    EXPECT_LE(maxDiff(rig.out, reference.out), kTolerance);
  }
};

constexpr size_t kLongRun = 40; // 10240 frames: past A's end and B's program

TEST_F(StateTest, AStoppedSourceNeverFiresItsFollower) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->stopClip(kA), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
}

TEST_F(StateTest, APanickedSourceNeverFiresItsFollower) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->panic(), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
}

TEST_F(StateTest, ASourceChokedByAGroupStartNeverFiresItsFollower) {
  StateSpecs specs;
  specs.a.group = 0;
  specs.b.group = 1; // B is outside the choked group: only its source is choked
  specs.c.group = 0;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->startClipWithGroupChoke(kC, 9), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
}

TEST_F(StateTest, ASourceChokedByAStopOthersStartNeverFiresItsFollower) {
  StateSpecs specs;
  specs.c.stopOthers = true;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->startClip(kC, 9), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
}

TEST_F(StateTest, ASourceRetriggeredInAMonoVoiceModeNeverFiresItsFollower) {
  for (const VoiceMode mode : {VoiceMode::MonoStrict, VoiceMode::MonoWithFadeOverlap}) {
    SCOPED_TRACE(::testing::Message() << "voice mode " << static_cast<int>(mode));
    StateSpecs specs;
    specs.a.voiceMode = mode;
    const BlockHook hook = [](size_t block, Rig& rig) {
      if (block == 2) {
        EXPECT_EQ(rig.transport->startClip(kA, 11), SessionGraphError::OK);
      }
    };
    const auto reference = run(specs, false, kLongRun, hook);
    const auto rig = run(specs, true, kLongRun, hook);
    expectCancelled(*rig, *reference, kAFrames);
  }
}

TEST_F(StateTest, ASourceReplacedByTheVoiceCapNeverFiresItsFollower) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 0) {
      rig.transport->setMaxVoicesPerClip(2);
    }
    if (block == 1) {
      EXPECT_EQ(rig.transport->startClip(kA, 11), SessionGraphError::OK);
    }
    if (block == 2) {
      EXPECT_EQ(rig.transport->startClip(kA, 12), SessionGraphError::OK); // evicts the oldest
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
}

TEST_F(StateTest, ASecondPolyphonicStartOfTheSourceDoesNotFireTheFollowerAgain) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->startClip(kA, 11), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  // B follows the voice that carries tag 1, the first one: it ends at 6000, the second at 6512.
  expectFollowerAt(specs, *rig, *reference, kAFrames);
  EXPECT_EQ(rig->events.startsWithTag(kTagB).size(), 1u);
}

TEST_F(StateTest, ALoopingSourceNeverFiresUntilLoopingIsSwitchedOff) {
  StateSpecs specs;
  specs.a.loop = true;
  constexpr size_t kLoopOff = 60; // transport sample 15360, mid-pass: A is 3360 frames in
  constexpr int64_t kEnd = 3 * kAFrames;
  constexpr size_t kBlocks = 90;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == kLoopOff) {
      EXPECT_EQ(rig.transport->setClipLoopMode(kA, false), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kBlocks, hook);
  const auto rig = run(specs, true, kBlocks, hook);
  const int64_t last = lastNonZero(reference->out);
  EXPECT_GE(last, kEnd - 4);
  EXPECT_LE(last, kEnd - 1);
  // Two full passes and a part of a third went by with the schedule pending and silent.
  EXPECT_TRUE(rig->events.dropped.empty());
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, kEnd));
  EXPECT_LE(maxDiff(rig->out, reference->out, 0, kEnd), kTolerance);
}

TEST_F(StateTest, ALoopingSourceHoldsTheScheduleWithoutSettling) {
  StateSpecs specs;
  specs.a.loop = true;
  const auto rig = run(specs, true, 50);
  EXPECT_TRUE(rig->events.startsWithTag(kTagB).empty());
  EXPECT_TRUE(rig->events.dropped.empty());
  EXPECT_FALSE(settlementFor(*rig, kTagB).has_value());
}

TEST_F(StateTest, APausedSourceHoldsTheScheduleUntilItEndsAfterTheResume) {
  const StateSpecs specs;
  constexpr size_t kPause = 2;
  constexpr size_t kResume = 30; // transport sample 7680, past A's unpaused end
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == kPause) {
      EXPECT_EQ(rig.transport->pauseClip(kA), SessionGraphError::OK);
    }
    if (block == kResume) {
      // Nothing fired while A was held, though its unpaused end passed.
      EXPECT_TRUE(rig.events.startsWithTag(kTagB).empty());
      EXPECT_TRUE(rig.events.dropped.empty());
      EXPECT_EQ(rig.transport->resumeClip(kA), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, 70, hook);
  const auto rig = run(specs, true, 70, hook);
  // The pause ramp consumes kClipPauseRampSeconds of A, the hold consumes nothing, and the rest
  // of A plays from the resume sample.
  const int64_t ramp = std::llround(kClipPauseRampSeconds * kRate);
  const int64_t end = kAFrames + static_cast<int64_t>((kResume - kPause) * kStateBlock) - ramp;
  EXPECT_EQ(end, 12688);
  const int64_t last = lastNonZero(reference->out);
  EXPECT_GE(last, end - 4);
  EXPECT_LE(last, end - 1);
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, end));
}

// A pause this close to OUT ramps down through OUT (kClipPauseRampSeconds is 480 frames at 48
// kHz; A's last 112 frames remain at block 23), so the voice is held past its end and the resume
// is its natural end: the follower starts at the resume sample.
constexpr size_t kPauseNearEnd = 23; // transport sample 5888, 112 frames before A's OUT

TEST_F(StateTest, ASourcePausedThroughItsEndFiresTheFollowerAtTheResume) {
  const StateSpecs specs;
  constexpr size_t kResume = 30; // transport sample 7680: the ramp has long reached silence
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == kPauseNearEnd) {
      EXPECT_EQ(rig.transport->pauseClip(kA), SessionGraphError::OK);
    }
    if (block == kResume) {
      // A is held past OUT, so its natural end has not happened yet and nothing settled.
      EXPECT_TRUE(rig.events.startsWithTag(kTagB).empty());
      EXPECT_TRUE(rig.events.dropped.empty());
      EXPECT_EQ(rig.transport->resumeClip(kA), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun + 10, hook);
  const auto rig = run(specs, true, kLongRun + 10, hook);
  const int64_t resume = static_cast<int64_t>(kResume * kStateBlock);
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, resume));
  // The resume ended A without playing it again: A stops once, in the resume block.
  const auto stopsOfA = std::count_if(rig->events.stopped.begin(), rig->events.stopped.end(),
                                      [](const StartEvent& e) { return e.handle == kA; });
  EXPECT_EQ(stopsOfA, 1);
  for (const StartEvent& stop : rig->events.stopped) {
    if (stop.handle == kA) {
      EXPECT_EQ(stop.position, resume);
    }
  }
}

TEST_F(StateTest, ASourceResumedDuringAPauseRampThroughItsEndFiresTheFollowerAtTheResume) {
  const StateSpecs specs;
  constexpr size_t kResume = kPauseNearEnd + 1; // transport sample 6144: 224 ramp frames left
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == kPauseNearEnd) {
      EXPECT_EQ(rig.transport->pauseClip(kA), SessionGraphError::OK);
    }
    if (block == kResume) {
      EXPECT_TRUE(rig.events.startsWithTag(kTagB).empty());
      EXPECT_TRUE(rig.events.dropped.empty());
      EXPECT_EQ(rig.transport->resumeClip(kA), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun + 10, hook);
  const auto rig = run(specs, true, kLongRun + 10, hook);
  ASSERT_NO_FATAL_FAILURE(
      expectFollowerAt(specs, *rig, *reference, static_cast<int64_t>(kResume * kStateBlock)));
}

TEST_F(StateTest, CancelByTagSettlesAsCancelledAndStartsNothing) {
  const StateSpecs specs;
  SessionGraphError cancelResult = SessionGraphError::InternalError;
  const BlockHook hook = [&](size_t block, Rig& rig) {
    if (block == 2) {
      cancelResult = rig.transport->cancelScheduledStart(kTagB);
    }
  };
  const auto reference = run(specs, false, kLongRun);
  const auto rig = run(specs, true, kLongRun, hook);
  EXPECT_EQ(cancelResult, SessionGraphError::OK);
  expectCancelled(*rig, *reference, kAFrames);
  // The source is untouched by cancelling its follower.
  EXPECT_EQ(rig->events.stopped.size(), reference->events.stopped.size());
}

TEST_F(StateTest, CancellingByAnUnknownTagOrTagZeroIsInvalid) {
  const StateSpecs specs;
  const auto rig = run(specs, true, 1);
  EXPECT_EQ(rig->transport->cancelScheduledStart(0), SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig->transport->cancelScheduledStart(999), SessionGraphError::InvalidParameter);
  renderBlocks(*rig, kStateBlock, 1, kLongRun);
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, kAFrames)); // still pending, fired
}

TEST_F(StateTest, StopAllClipsClearsEverythingPending) {
  const StateSpecs specs;
  const auto runWith = [&](bool schedule) {
    auto rig = makeRig({{kA, specs.a}, {kB, specs.b}, {kC, specs.c}});
    EXPECT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    if (schedule) {
      EXPECT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
      EXPECT_EQ(rig->transport->startClipAt(kC, 20000, kTagC), SessionGraphError::OK);
    }
    renderBlocks(*rig, kStateBlock, 0, kLongRun, [](size_t block, Rig& r) {
      if (block == 2) {
        EXPECT_EQ(r.transport->stopAllClips(), SessionGraphError::OK);
      }
    });
    return rig;
  };
  const auto reference = runWith(false);
  const auto rig = runWith(true);
  ASSERT_NO_FATAL_FAILURE(
      expectDropped(*rig, kB, kTagB, StartSettlementOutcome::ScheduleCancelled));
  ASSERT_NO_FATAL_FAILURE(
      expectDropped(*rig, kC, kTagC, StartSettlementOutcome::ScheduleCancelled));
  EXPECT_LE(maxDiff(rig->out, reference->out), kTolerance);
  // Nothing is left pending: render well past the cancelled sample.
  renderBlocks(*rig, kStateBlock, kLongRun, 100);
  EXPECT_EQ(rig->events.dropped.size(), 2u);
  EXPECT_TRUE(rig->events.startsWithTag(kTagC).empty());
}

TEST_F(StateTest, PanicClearsAPendingStartAtASample) {
  const StateSpecs specs;
  auto rig = makeRig({{kB, specs.b}});
  ASSERT_EQ(rig->transport->startClipAt(kB, 4096, kTagB), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 0, 4);
  ASSERT_EQ(rig->transport->panic(), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 4, 40);
  ASSERT_NO_FATAL_FAILURE(
      expectDropped(*rig, kB, kTagB, StartSettlementOutcome::ScheduleCancelled));
  EXPECT_EQ(maxAbs(rig->out), 0.0);
}

TEST_F(StateTest, StoppingTheFollowerClipCancelsItsSchedule) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 1) {
      EXPECT_EQ(rig.transport->stopClip(kB), SessionGraphError::OK); // B is not playing yet
    }
  };
  const auto reference = run(specs, false, kLongRun);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
  // A kept playing to its natural end.
  EXPECT_LE(lastNonZero(rig->out), kAFrames - 1);
  EXPECT_GE(lastNonZero(rig->out), kAFrames - 4);
}

TEST_F(StateTest, StopOtherClipsCancelsOnlyTheSchedulesOfOtherClips) {
  const StateSpecs specs;
  auto rig = makeRig({{kB, specs.b}, {kC, specs.c}});
  ASSERT_EQ(rig->transport->startClipAt(kB, 4096, kTagB), SessionGraphError::OK);
  ASSERT_EQ(rig->transport->startClipAt(kC, 4096, kTagC), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 0, 2);
  ASSERT_EQ(rig->transport->stopOtherClips(kB), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 2, 40);
  ASSERT_NO_FATAL_FAILURE(
      expectDropped(*rig, kC, kTagC, StartSettlementOutcome::ScheduleCancelled));
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, 4096));
}

TEST_F(StateTest, StoppingAnUnrelatedClipKeepsTheSchedule) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->stopClip(kC), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, kAFrames));
}

TEST_F(StateTest, AGroupChokeStartOfAnotherClipCancelsASchedulesInThatGroup) {
  StateSpecs specs;
  specs.a.group = 1; // the source survives; only B's group is choked
  specs.b.group = 0;
  specs.c.group = 0;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->startClipWithGroupChoke(kC, 9), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  expectCancelled(*rig, *reference, kAFrames);
}

TEST_F(StateTest, RestartingTheSourceKeepsTheScheduleAtTheRestartedEnd) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->restartClip(kA), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  const int64_t end = 2 * static_cast<int64_t>(kStateBlock) + kAFrames;
  const int64_t last = lastNonZero(reference->out);
  EXPECT_GE(last, end - 4);
  EXPECT_LE(last, end - 1);
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, end));
  EXPECT_TRUE(rig->events.dropped.empty());
}

TEST_F(StateTest, SeekingTheSourceKeepsTheScheduleAtTheMovedEnd) {
  const StateSpecs specs;
  const BlockHook hook = [](size_t block, Rig& rig) {
    if (block == 2) {
      EXPECT_EQ(rig.transport->seekClip(kA, 3000), SessionGraphError::OK);
    }
  };
  const auto reference = run(specs, false, kLongRun, hook);
  const auto rig = run(specs, true, kLongRun, hook);
  const int64_t end = 2 * static_cast<int64_t>(kStateBlock) + (kAFrames - 3000);
  const int64_t last = lastNonZero(reference->out);
  EXPECT_GE(last, end - 4);
  EXPECT_LE(last, end - 1);
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, end));
}

TEST_F(StateTest, ACancelAfterTheStartFiredIsRefusedAndChangesNothing) {
  const StateSpecs specs;
  SessionGraphError late = SessionGraphError::OK;
  const BlockHook hook = [&](size_t block, Rig& rig) {
    if (block == 30) { // A ended at 6000 and B started
      late = rig.transport->cancelScheduledStart(kTagB);
    }
  };
  const auto reference = run(specs, false, kLongRun);
  const auto rig = run(specs, true, kLongRun, hook);
  EXPECT_EQ(late, SessionGraphError::InvalidParameter); // no pending start carries the tag
  ASSERT_NO_FATAL_FAILURE(expectFollowerAt(specs, *rig, *reference, kAFrames));
}

// --- Missed and refused schedules ---------------------------------------------------------

TEST_F(StateTest, AnAfterTagWithoutAVoiceSettlesAsMissed) {
  const StateSpecs specs;
  auto rig = makeRig({{kB, specs.b}});
  ASSERT_EQ(rig->transport->startClipAfter(kB, 99, kTagB), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 0, 8);
  ASSERT_NO_FATAL_FAILURE(expectDropped(*rig, kB, kTagB, StartSettlementOutcome::ScheduleMissed));
  EXPECT_EQ(maxAbs(rig->out), 0.0);
}

TEST_F(StateTest, AnAfterTagOfAStoppingVoiceSettlesAsMissed) {
  const StateSpecs specs;
  auto rig = makeRig({{kA, specs.a}, {kB, specs.b}});
  ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 0, 2);
  ASSERT_EQ(rig->transport->stopClip(kA), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 2, 3); // 256 frames into the 480-frame stop fade
  ASSERT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 3, 30);
  ASSERT_NO_FATAL_FAILURE(expectDropped(*rig, kB, kTagB, StartSettlementOutcome::ScheduleMissed));
}

TEST_F(StateTest, AnAfterTagOfAnEndedVoiceSettlesAsMissed) {
  const StateSpecs specs;
  auto rig = makeRig({{kA, specs.a}, {kB, specs.b}});
  ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 0, 40); // A ended at 6000 and its tail is long gone
  ASSERT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 40, 48);
  ASSERT_NO_FATAL_FAILURE(expectDropped(*rig, kB, kTagB, StartSettlementOutcome::ScheduleMissed));
}

TEST_F(StateTest, CallsThatCannotBeScheduledReturnDefinedErrors) {
  const StateSpecs specs;
  auto rig = makeRig({{kA, specs.a}, {kB, specs.b}});
  ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
  constexpr ClipHandle kUnregistered = 77;
  EXPECT_EQ(rig->transport->startClipAfter(kUnregistered, kTagA, kTagB),
            SessionGraphError::ClipNotRegistered);
  EXPECT_EQ(rig->transport->startClipAt(kUnregistered, 4096, kTagB),
            SessionGraphError::ClipNotRegistered);
  EXPECT_EQ(rig->transport->startClipAfter(0, kTagA, kTagB), SessionGraphError::InvalidHandle);
  EXPECT_EQ(rig->transport->startClipAt(0, 4096, kTagB), SessionGraphError::InvalidHandle);
  EXPECT_EQ(rig->transport->startClipAfter(kB, 0, kTagB), SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig->transport->startClipAfter(kB, kTagA, 0), SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagA), SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig->transport->startClipAt(kB, 4096, 0), SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig->transport->startClipAt(kB, -1, kTagB), SessionGraphError::InvalidParameter);
  // None of the refused calls left a schedule behind.
  renderBlocks(*rig, kStateBlock, 0, kLongRun);
  EXPECT_TRUE(rig->events.dropped.empty());
  EXPECT_TRUE(rig->events.startsWithTag(kTagB).empty());
  EXPECT_FALSE(settlementFor(*rig, kTagB).has_value());
}

TEST_F(StateTest, ThePendingScheduleLimitIsRefusedAndFreedByFiringOrCancelling) {
  constexpr ClipHandle kFirst = 10;
  const ClipSpec spec{.material = Material::ProgramB, .trimOut = 1000};
  std::map<ClipHandle, ClipSpec> clips;
  for (size_t i = 0; i <= kMaxScheduledStarts + 1; ++i) {
    clips[static_cast<ClipHandle>(kFirst + i)] = spec;
  }
  auto rig = makeRig(clips);
  const auto handleAt = [&](size_t i) { return static_cast<ClipHandle>(kFirst + i); };
  const auto tagAt = [](size_t i) { return static_cast<StartRequestTag>(100 + i); };
  // The first fires in block 2; the others are far in the future.
  ASSERT_EQ(rig->transport->startClipAt(handleAt(0), 600, tagAt(0)), SessionGraphError::OK);
  for (size_t i = 1; i < kMaxScheduledStarts; ++i) {
    ASSERT_EQ(rig->transport->startClipAt(handleAt(i), 100000 + static_cast<int64_t>(i), tagAt(i)),
              SessionGraphError::OK)
        << i;
  }
  EXPECT_EQ(rig->transport->startClipAt(handleAt(32), 200000, tagAt(32)),
            SessionGraphError::NotReady);
  renderBlocks(*rig, kStateBlock, 0, 1); // consumed, none fired
  EXPECT_EQ(rig->transport->startClipAt(handleAt(32), 200000, tagAt(32)),
            SessionGraphError::NotReady);
  EXPECT_TRUE(rig->events.startsWithTag(tagAt(32)).empty());
  EXPECT_FALSE(settlementFor(*rig, tagAt(32)).has_value());

  renderBlocks(*rig, kStateBlock, 1, 12); // the first fires, plays out and frees its slot
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, handleAt(0), tagAt(0), 600));
  ASSERT_EQ(rig->transport->startClipAt(handleAt(32), 200000, tagAt(32)), SessionGraphError::OK);
  EXPECT_EQ(rig->transport->startClipAt(handleAt(33), 200001, tagAt(33)),
            SessionGraphError::NotReady);

  ASSERT_EQ(rig->transport->cancelScheduledStart(tagAt(5)), SessionGraphError::OK);
  renderBlocks(*rig, kStateBlock, 12, 13);
  ASSERT_NO_FATAL_FAILURE(
      expectDropped(*rig, handleAt(5), tagAt(5), StartSettlementOutcome::ScheduleCancelled));
  EXPECT_EQ(rig->transport->startClipAt(handleAt(33), 200001, tagAt(33)), SessionGraphError::OK);
}

TEST_F(StateTest, APendingScheduleReservesAVoiceOfThePool) {
  const StateSpecs specs;
  TransportConfig tight = config();
  tight.maxActiveVoices = 2;
  Rig rig(tight);
  addClip(rig, kA, specs.a);
  addClip(rig, kB, specs.b);
  addClip(rig, kC, specs.c);
  ASSERT_EQ(rig.transport->startClip(kA, kTagA), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
  renderBlocks(rig, kStateBlock, 0, 2);
  // One voice plays and one is reserved for B: the pool of two is spoken for.
  ASSERT_EQ(rig.transport->startClip(kC, 9), SessionGraphError::OK);
  renderBlocks(rig, kStateBlock, 2, 3);
  const auto refused = settlementFor(rig, 9);
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->outcome, StartSettlementOutcome::ActiveVoiceLimitRejected);
  EXPECT_TRUE(rig.events.startsWithTag(9).empty());
  // The reservation is B's: it still fires at A's end.
  renderBlocks(rig, kStateBlock, 3, kLongRun);
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(rig, kB, kTagB, kAFrames));
  // Once it has played out the pool is free again.
  renderBlocks(rig, kStateBlock, kLongRun, 60);
  ASSERT_EQ(rig.transport->startClip(kC, 10), SessionGraphError::OK);
  renderBlocks(rig, kStateBlock, 60, 61);
  const auto accepted = settlementFor(rig, 10);
  ASSERT_TRUE(accepted.has_value());
  EXPECT_EQ(accepted->outcome, StartSettlementOutcome::Started);
}

// --- R8: voice mode and choke at the start sample ------------------------------------------

constexpr int64_t kChokeNominal = 4096;

class ChokeTest : public ScheduledStartTest {
protected:
  struct Scenario {
    ClipSpec a{
        .material = Material::ProgramA, .trimOut = kChokeNominal, .fadeOut = 0.005, .group = 1};
    ClipSpec b{.material = Material::ProgramB, .trimOut = 3000, .fadeOut = 0.0, .group = 0};
    ClipSpec peer{.material = Material::DcPeer, .fadeOut = 0.0, .group = 0};
    ClipSpec other{.material = Material::DcOther, .fadeOut = 0.0, .group = 2};
    ScheduledStartChoke choke = ScheduledStartChoke::RoutingGroup;
  };

  static constexpr size_t kBs = 256;
  static constexpr size_t kBlocks = 40;

  /// A, the peers and B registered; the peers play from block 0. `aTrim` is A's length.
  std::unique_ptr<Rig> scheduled(Scenario s, int64_t aTrim, bool withOther) {
    s.a.trimOut = aTrim;
    std::map<ClipHandle, ClipSpec> clips{{kA, s.a}, {kB, s.b}, {kPeer, s.peer}};
    if (withOther) {
      clips[kPeerOther] = s.other;
    }
    auto rig = makeRig(clips);
    EXPECT_EQ(rig->transport->startClip(kPeer, 50), SessionGraphError::OK);
    if (withOther) {
      EXPECT_EQ(rig->transport->startClip(kPeerOther, 51), SessionGraphError::OK);
    }
    EXPECT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    EXPECT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB, s.choke), SessionGraphError::OK);
    renderBlocks(*rig, kBs, 0, kBlocks);
    return rig;
  }

  /// The same peers with B started by plain control calls at a block boundary: the choke ramp
  /// as the engine renders it without any scheduling.
  std::unique_ptr<Rig> immediate(const Scenario& s, int64_t sample, bool withOther) {
    std::map<ClipHandle, ClipSpec> clips{{kB, s.b}, {kPeer, s.peer}};
    if (withOther) {
      clips[kPeerOther] = s.other;
    }
    auto rig = makeRig(clips);
    EXPECT_EQ(rig->transport->startClip(kPeer, 50), SessionGraphError::OK);
    if (withOther) {
      EXPECT_EQ(rig->transport->startClip(kPeerOther, 51), SessionGraphError::OK);
    }
    const auto block = static_cast<size_t>(sample / static_cast<int64_t>(kBs));
    renderBlocks(*rig, kBs, 0, kBlocks, [&](size_t b, Rig& r) {
      if (b == block) {
        const SessionGraphError result = s.choke == ScheduledStartChoke::RoutingGroup
                                             ? r.transport->startClipWithGroupChoke(kB, kTagB)
                                             : r.transport->startClip(kB, kTagB);
        EXPECT_EQ(result, SessionGraphError::OK);
      }
    });
    return rig;
  }

  /// The peer's gain over the start sample: the output minus everything but the peer, over the
  /// peer's constant level.
  std::vector<double> peerGain(const Rig& rig, const Channels& aRef, const Channels& bRef,
                               int64_t end, const Channels* otherRef) {
    Channels rest = minus(rig.out, bRef, end);
    if (!aRef.empty()) {
      rest = minus(rest, aRef);
    }
    if (otherRef != nullptr) {
      rest = minus(rest, *otherRef);
    }
    const Channels peerAlone = solo(kPeer, Scenario{}.peer, kBs, kBlocks * kBs);
    std::vector<double> gain;
    for (int64_t i = end - 1; i < end + 600; ++i) {
      gain.push_back(sampleOf(rest[0], i) / sampleOf(peerAlone[0], i));
    }
    return gain; // gain[0] is the frame before the start sample, gain[1 + j] is frame end + j
  }
};

TEST_F(ChokeTest, ARoutingGroupChokeBeginsTheSamePeerFadeAtTheStartSample) {
  const Scenario s;
  const Channels bRef = solo(kB, s.b, kBs, 16 * kBs);
  const Channels otherRef = solo(kPeerOther, s.other, kBs, kBlocks * kBs);
  const auto baseline = immediate(s, kChokeNominal, true);
  const std::vector<double> reference = peerGain(*baseline, {}, bRef, kChokeNominal, &otherRef);
  ASSERT_EQ(reference.size(), 601u);
  // The comparison ramp is a real fade: whole before the start, gone after 10 ms.
  EXPECT_NEAR(reference[0], 1.0, 1e-6);
  EXPECT_NEAR(reference[1 + 480 + 4], 0.0, 1e-6);
  EXPECT_GT(reference[1 + 240], 0.3);
  EXPECT_LT(reference[1 + 240], 0.7);

  for (const int64_t offset : {int64_t{0}, int64_t{1}, int64_t{37}, int64_t{255}}) {
    SCOPED_TRACE(::testing::Message() << "end at block offset " << offset);
    const int64_t end = kChokeNominal + offset;
    const auto rig = scheduled(s, end, true);
    ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, end));
    const Channels aRef = solo(
        kA,
        [&] {
          auto a = s.a;
          a.trimOut = end;
          return a;
        }(),
        kBs, kBlocks * kBs);
    const std::vector<double> gain = peerGain(*rig, aRef, bRef, end, &otherRef);
    // Same-group peer: whole up to the start sample, the engine's fade ramp from it.
    EXPECT_NEAR(gain[0], 1.0, 1e-6);
    for (size_t j = 0; j < gain.size(); ++j) {
      EXPECT_NEAR(gain[j], reference[j], 1e-5) << "frame " << static_cast<int64_t>(j) - 1;
    }
    // Another group's peer was never touched: its renders match solo across the whole run.
    const Channels peerAlone = solo(kPeer, s.peer, kBs, kBlocks * kBs);
    const Channels untouched = minus(minus(minus(rig->out, aRef), bRef, end), otherRef);
    EXPECT_LE(maxDiff(untouched, peerAlone, 0, end), kTolerance);
    EXPECT_LE(maxAbs(untouched, end + 480 + 4), kTolerance) << "choked peer still sounding";
  }
}

TEST_F(ChokeTest, APeerInAnotherGroupIsNotChokedByARoutingGroupStart) {
  Scenario s;
  s.peer.group = 2;
  const Channels bRef = solo(kB, s.b, kBs, 16 * kBs);
  const int64_t end = kChokeNominal + 37;
  const auto rig = scheduled(s, end, false);
  const Channels aRef = solo(
      kA,
      [&] {
        auto a = s.a;
        a.trimOut = end;
        return a;
      }(),
      kBs, kBlocks * kBs);
  const Channels peerAlone = solo(kPeer, s.peer, kBs, kBlocks * kBs);
  Channels expected = peerAlone;
  accumulate(expected, aRef, 0);
  accumulate(expected, bRef, end);
  EXPECT_LE(maxDiff(rig->out, expected), kTolerance);
}

TEST_F(ChokeTest, TheClipDefaultChokeAppliesTheClipsStopOthersModeAtTheStartSample) {
  Scenario s;
  s.choke = ScheduledStartChoke::ClipDefault;
  s.b.stopOthers = true;
  s.peer.group = 3; // every other clip fades, whatever its group
  const Channels bRef = solo(kB, s.b, kBs, 16 * kBs);
  const auto baseline = immediate(s, kChokeNominal, false);
  const std::vector<double> reference = peerGain(*baseline, {}, bRef, kChokeNominal, nullptr);
  EXPECT_NEAR(reference[0], 1.0, 1e-6);
  EXPECT_NEAR(reference[1 + 480 + 4], 0.0, 1e-6);
  for (const int64_t offset : {int64_t{0}, int64_t{37}}) {
    SCOPED_TRACE(::testing::Message() << "end at block offset " << offset);
    const int64_t end = kChokeNominal + offset;
    const auto rig = scheduled(s, end, false);
    ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, end));
    const Channels aRef = solo(
        kA,
        [&] {
          auto a = s.a;
          a.trimOut = end;
          return a;
        }(),
        kBs, kBlocks * kBs);
    const std::vector<double> gain = peerGain(*rig, aRef, bRef, end, nullptr);
    EXPECT_NEAR(gain[0], 1.0, 1e-6);
    for (size_t j = 0; j < gain.size(); ++j) {
      EXPECT_NEAR(gain[j], reference[j], 1e-5) << "frame " << static_cast<int64_t>(j) - 1;
    }
  }
}

TEST_F(ChokeTest, TheClipDefaultChokeWithoutStopOthersLeavesAGroupPeerAlone) {
  Scenario s;
  s.choke = ScheduledStartChoke::ClipDefault;
  const Channels bRef = solo(kB, s.b, kBs, 16 * kBs);
  const int64_t end = kChokeNominal + 37;
  const auto rig = scheduled(s, end, false);
  const Channels aRef = solo(
      kA,
      [&] {
        auto a = s.a;
        a.trimOut = end;
        return a;
      }(),
      kBs, kBlocks * kBs);
  Channels expected = solo(kPeer, s.peer, kBs, kBlocks * kBs);
  accumulate(expected, aRef, 0);
  accumulate(expected, bRef, end);
  EXPECT_LE(maxDiff(rig->out, expected), kTolerance);
}

TEST_F(ChokeTest, AMonoStrictFollowerReplacesItsOwnPlayingVoiceAtTheStartSample) {
  for (const VoiceMode mode : {VoiceMode::MonoStrict, VoiceMode::MonoWithFadeOverlap}) {
    SCOPED_TRACE(::testing::Message() << "voice mode " << static_cast<int>(mode));
    const int64_t end = 3000 + 37;
    ClipSpec a{.material = Material::ProgramA, .trimOut = end, .fadeOut = 0.005, .group = 1};
    ClipSpec b{.material = Material::ProgramB, .trimOut = 6000, .fadeOut = 0.0, .voiceMode = mode};
    auto rig = makeRig({{kA, a}, {kB, b}});
    ASSERT_EQ(rig->transport->startClip(kB, 20), SessionGraphError::OK);
    ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    ASSERT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
    renderBlocks(*rig, kBs, 0, 40);
    ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, end));

    const Channels aRef = solo(kA, a, kBs, 40 * kBs);
    const Channels bRef = solo(kB, b, kBs, 40 * kBs);
    const Channels rest = minus(rig->out, aRef);
    // The old voice is untouched up to the start sample.
    EXPECT_LE(maxDiff(rest, bRef, 0, end), kTolerance);
    // A strict retrigger cuts it there; the fade-overlap mode lets it finish its stop fade.
    // Either way the new voice plays from its beginning at the start sample.
    Channels expected = silence(2, 40 * kBs);
    accumulate(expected, bRef, end);
    const int64_t settle = mode == VoiceMode::MonoStrict ? end : end + 480 + 2;
    EXPECT_LE(maxDiff(rest, expected, settle, 6000 + end), kTolerance);
    if (mode == VoiceMode::MonoStrict) {
      EXPECT_LE(maxDiff(rest, expected, end, 6000 + end), kTolerance);
    }
  }
}

// --- R4: determinism and hot swap ----------------------------------------------------------

class HotSwapTest : public ScheduledStartTest {
protected:
  static constexpr size_t kBs = 256;
  static constexpr int64_t kEnd = 9037; // block 35, frame 77
  static constexpr size_t kBlocks = 70;

  std::unique_ptr<Rig> scenario(const BlockHook& hook, uint32_t channels = 2) {
    ClipSpec a{.material = Material::ProgramA, .trimOut = kEnd, .fadeOut = 0.005};
    ClipSpec b{.material = Material::ProgramB, .trimOut = 6000, .fadeOut = 0.0};
    auto rig = makeRig({{kA, a}, {kB, b}}, channels);
    EXPECT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    EXPECT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB), SessionGraphError::OK);
    renderBlocks(*rig, kBs, 0, kBlocks, hook);
    return rig;
  }
};

TEST_F(HotSwapTest, TheSameScenarioRendersIdenticallyTwice) {
  const auto first = scenario({});
  const auto second = scenario({});
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*first, kB, kTagB, kEnd));
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*second, kB, kTagB, kEnd));
  ASSERT_EQ(first->out.size(), second->out.size());
  for (size_t c = 0; c < first->out.size(); ++c) {
    EXPECT_EQ(first->out[c], second->out[c]) << "channel " << c; // bit-identical
  }
  EXPECT_EQ(first->events.started.size(), second->events.started.size());
}

TEST_F(HotSwapTest, AnOutputWidthChangeAndRoutingSwapKeepThePendingStartExact) {
  const auto reference = scenario({});
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*reference, kB, kTagB, kEnd));
  const size_t fireBlock = static_cast<size_t>(kEnd) / kBs;
  // Swap early, one block before the fire block, and in the block that fires.
  for (const size_t swap : {size_t{3}, fireBlock - 1, fireBlock}) {
    SCOPED_TRACE(::testing::Message() << "swap at block " << swap);
    const BlockHook hook = [swap](size_t block, Rig& rig) {
      if (block == swap) {
        ASSERT_EQ(rig.setOutputChannels(8), SessionGraphError::OK);
      }
      if (block == swap + 1) {
        ASSERT_EQ(rig.transport->setGroupOutputBus(0, OutputBusRoute{6, 2}), SessionGraphError::OK);
      }
      if (block == swap + 3) {
        ASSERT_EQ(rig.transport->setGroupOutputBus(0, OutputBusRoute{0, 2}), SessionGraphError::OK);
      }
      if (block == swap + 4) {
        ASSERT_EQ(rig.setOutputChannels(2), SessionGraphError::OK);
      }
    };
    const auto rig = scenario(hook);
    ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, kEnd));
    ASSERT_EQ(rig->out.size(), 8u);
    const auto routedFrom = static_cast<int64_t>((swap + 1) * kBs);
    const auto routedTo = static_cast<int64_t>((swap + 3) * kBs);
    for (size_t channel = 0; channel < 2; ++channel) {
      // Home outputs: the reference, except while the group is routed to outputs 6 and 7.
      for (int64_t i = 0; i < static_cast<int64_t>(reference->out[channel].size()); ++i) {
        const bool away = i >= routedFrom && i < routedTo;
        const double expected = away ? 0.0 : sampleOf(reference->out[channel], i);
        ASSERT_EQ(sampleOf(rig->out[channel], i), expected)
            << "channel " << channel << " frame " << i;
      }
      for (int64_t i = 0; i < static_cast<int64_t>(reference->out[channel].size()); ++i) {
        const bool away = i >= routedFrom && i < routedTo;
        const double expected = away ? sampleOf(reference->out[channel], i) : 0.0;
        ASSERT_EQ(sampleOf(rig->out[6 + channel], i), expected)
            << "channel " << 6 + channel << " frame " << i;
      }
    }
    for (size_t channel = 2; channel < 6; ++channel) {
      EXPECT_EQ(maxAbs({rig->out[channel]}), 0.0) << "channel " << channel;
    }
  }
}

// --- R9: realtime --------------------------------------------------------------------------

class RealtimeTest : public ScheduledStartTest {
protected:
  void expectNoAllocation(const std::string& what) {
    EXPECT_EQ(orpheus::tests::support::RtGuardState::allocViolations(), 0u) << what;
    EXPECT_EQ(orpheus::tests::support::RtGuardState::deallocViolations(), 0u) << what;
  }
};

TEST_F(RealtimeTest, FiringAScheduledStartInsideABlockAllocatesNothing) {
  for (const bool after : {true, false}) {
    SCOPED_TRACE(after ? "startClipAfter" : "startClipAt");
    const int64_t end = 3000 + 77; // inside a 256 block
    ClipSpec a{.material = Material::ProgramA, .trimOut = 3000 + 77, .fadeOut = 0.005};
    ClipSpec b{.material = Material::ProgramB, .trimOut = 6000, .fadeIn = 0.01, .fadeOut = 0.0};
    auto rig = makeRig({{kA, a}, {kB, b}});
    ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
    ASSERT_EQ(after ? rig->transport->startClipAfter(kB, kTagA, kTagB)
                    : rig->transport->startClipAt(kB, end, kTagB),
              SessionGraphError::OK);
    orpheus::tests::support::RtGuardState::reset();
    rig->guardRender = true;
    renderBlocks(*rig, 256, 0, 40);
    rig->guardRender = false;
    expectNoAllocation("render that fires a scheduled start");
    ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, end));
  }
}

TEST_F(RealtimeTest, FiringWithAGroupChokeAndSettlingDropsAllocateNothing) {
  ClipSpec a{.material = Material::ProgramA, .trimOut = 3077, .fadeOut = 0.005, .group = 1};
  ClipSpec b{.material = Material::ProgramB,
             .trimOut = 6000,
             .fadeOut = 0.0,
             .voiceMode = VoiceMode::MonoStrict};
  ClipSpec peer{.material = Material::DcPeer, .fadeOut = 0.0, .group = 0};
  ClipSpec distant{.material = Material::ProgramB, .trimOut = 1000, .group = 3};
  auto rig = makeRig({{kA, a}, {kB, b}, {kPeer, peer}, {kC, distant}, {6, distant}, {7, distant}});
  ASSERT_EQ(rig->transport->startClip(kB, 20), SessionGraphError::OK);
  ASSERT_EQ(rig->transport->startClip(kPeer, 21), SessionGraphError::OK);
  ASSERT_EQ(rig->transport->startClip(kA, kTagA), SessionGraphError::OK);
  ASSERT_EQ(rig->transport->startClipAfter(kB, kTagA, kTagB, ScheduledStartChoke::RoutingGroup),
            SessionGraphError::OK);
  ASSERT_EQ(rig->transport->startClipAt(kC, 100000, kTagC), SessionGraphError::OK);
  ASSERT_EQ(rig->transport->startClipAt(6, 120000, 60), SessionGraphError::OK);
  orpheus::tests::support::RtGuardState::reset();
  rig->guardRender = true;
  const BlockHook hook = [](size_t block, Rig& r) {
    if (block == 3) {
      EXPECT_EQ(r.transport->startClipAfter(7, 999, 70), SessionGraphError::OK); // no voice: missed
      EXPECT_EQ(r.transport->cancelScheduledStart(60), SessionGraphError::OK);
    }
    if (block == 20) {
      EXPECT_EQ(r.transport->stopClip(kC), SessionGraphError::OK); // cancels a pending start
    }
  };
  renderBlocks(*rig, 256, 0, 40, hook);
  rig->guardRender = false;
  expectNoAllocation("render with fire, choke, retrigger, miss and cancel");
  ASSERT_NO_FATAL_FAILURE(expectStartedAt(*rig, kB, kTagB, 3077));
  ASSERT_NO_FATAL_FAILURE(expectDropped(*rig, 7, 70, StartSettlementOutcome::ScheduleMissed));
  ASSERT_NO_FATAL_FAILURE(expectDropped(*rig, 6, 60, StartSettlementOutcome::ScheduleCancelled));
  ASSERT_NO_FATAL_FAILURE(
      expectDropped(*rig, kC, kTagC, StartSettlementOutcome::ScheduleCancelled));
}

} // namespace
