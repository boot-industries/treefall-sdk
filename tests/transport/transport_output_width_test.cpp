// SPDX-License-Identifier: MIT
//
// ITransportController::setOutputChannelCount(): a live controller changes how many planar
// buffers processAudio() requires and keeps every voice, registration and control.

#include "../../src/core/transport/transport_controller.h"

#include <orpheus/audio_file_writer.h>
#include <orpheus/realtime_telemetry.h>

#include "../support/unique_temp_dir.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

using namespace orpheus;

namespace {

constexpr uint32_t kRate = 48000;
constexpr double kPi = 3.14159265358979323846;

void writeWav(const std::string& path, uint16_t channels, size_t frames, double frequency) {
  auto writer = createAudioFileWriter();
  ASSERT_NE(writer, nullptr);
  AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_rate = kRate;
  config.num_channels = channels;
  config.sample_format = AudioSampleFormat::Float32;
  ASSERT_EQ(writer->open(path, config), SessionGraphError::OK);
  std::vector<float> samples(frames * channels);
  for (size_t frame = 0; frame < frames; ++frame) {
    const double t = static_cast<double>(frame) / kRate;
    for (uint16_t channel = 0; channel < channels; ++channel) {
      samples[frame * channels + channel] =
          static_cast<float>(0.2 * std::sin(2.0 * kPi * frequency * (channel + 1) * t));
    }
  }
  const Result<size_t> written = writer->writeSamples(samples.data(), frames);
  ASSERT_TRUE(written.isOk()) << written.errorMessage;
  ASSERT_EQ(writer->close(), SessionGraphError::OK);
}

struct Event {
  int kind;
  ClipHandle handle;
  uint32_t voiceId;
  int64_t position;
  int64_t clipPosition;
  bool operator==(const Event&) const = default;
};

class Recorder final : public ITransportCallback {
public:
  void onClipStarted(ClipHandle h, StartRequestTag, uint32_t v, TransportPosition p) override {
    events.push_back({0, h, v, p.samples, -1});
  }
  void onClipStopped(ClipHandle h, StartRequestTag, uint32_t v, TransportPosition p) override {
    events.push_back({1, h, v, p.samples, -1});
  }
  void onClipLooped(ClipHandle h, StartRequestTag, uint32_t v, TransportPosition p) override {
    events.push_back({2, h, v, p.samples, -1});
  }
  void onBufferUnderrun(TransportPosition p) override {
    events.push_back({3, 0, 0, p.samples, -1});
  }
  void onClipPaused(ClipHandle h, StartRequestTag, uint32_t v, TransportPosition p,
                    int64_t clip) override {
    events.push_back({4, h, v, p.samples, clip});
  }
  void onClipResumed(ClipHandle h, StartRequestTag, uint32_t v, TransportPosition p,
                     int64_t clip) override {
    events.push_back({5, h, v, p.samples, clip});
  }
  std::vector<Event> events;
};

/// A controller plus planar buffers sized for the widest output count used here.
class Rig {
public:
  explicit Rig(const TransportConfig& config)
      : transport(std::make_unique<TransportController>(nullptr, config)),
        m_buffers(kRoutingMaxOutputs, std::vector<float>(512)), m_pointers(kRoutingMaxOutputs) {
    for (size_t channel = 0; channel < m_buffers.size(); ++channel) {
      m_pointers[channel] = m_buffers[channel].data();
    }
    transport->setCallback(&recorder);
  }
  ~Rig() {
    transport->setCallback(nullptr);
  }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  /// Render one block of 512 into `channels` buffers and return them.
  const std::vector<std::vector<float>>& render(size_t channels) {
    for (auto& buffer : m_buffers) {
      std::fill(buffer.begin(), buffer.end(), 0.0f);
    }
    transport->processAudio(m_pointers.data(), channels, 512);
    transport->processCallbacks();
    return m_buffers;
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

  std::unique_ptr<TransportController> transport;
  Recorder recorder;

private:
  std::vector<std::vector<float>> m_buffers;
  std::vector<float*> m_pointers;
};

bool allZero(const std::vector<float>& buffer) {
  return std::all_of(buffer.begin(), buffer.end(), [](float sample) { return sample == 0.0f; });
}

class TransportOutputWidthTest : public ::testing::Test {
protected:
  std::string file(const std::string& stem, uint16_t channels, double frequency = 440.0) {
    const std::string path = (m_dir.path() / (stem + ".wav")).string();
    writeWav(path, channels, 4 * kRate, frequency);
    return path;
  }

  void setGroup(Rig& rig, ClipHandle handle, RoutingGroupIndex group) {
    auto metadata = rig.transport->getClipMetadata(handle);
    ASSERT_TRUE(metadata.has_value());
    metadata->routingGroup = group;
    ASSERT_EQ(rig.transport->updateClipMetadata(handle, *metadata), SessionGraphError::OK);
  }

private:
  orpheus::tests::support::UniqueTempDir m_dir{"orpheus_output_width"};
};

TEST_F(TransportOutputWidthTest, WidthChangeKeepsVoicesPositionsAndControls) {
  constexpr ClipHandle kA = 1;
  constexpr ClipHandle kB = 2;
  const std::string a = file("a", 1, 440.0);
  const std::string b = file("b", 1, 1000.0);
  const TransportConfig config{.sampleRate = kRate, .outputChannels = 2, .numGroups = 2};
  Rig subject(config);
  Rig reference(config);
  for (Rig* rig : {&subject, &reference}) {
    ASSERT_EQ(rig->transport->registerClipAudio(kA, a), SessionGraphError::OK);
    ASSERT_EQ(rig->transport->registerClipAudio(kB, b), SessionGraphError::OK);
    setGroup(*rig, kB, 1);
    ASSERT_EQ(rig->transport->getRoutingMatrix()->setGroupGain(1, -6.0f), SessionGraphError::OK);
    ASSERT_EQ(rig->transport->startClip(kA), SessionGraphError::OK);
    ASSERT_EQ(rig->transport->startClip(kB), SessionGraphError::OK);
  }
  RealtimeTelemetry* telemetry = subject.transport->getRealtimeTelemetry();
  telemetry->setDecimationBlocks(1);
  RealtimeTelemetrySnapshot snapshot;

  const auto renderBoth = [&](size_t subjectChannels, size_t blocks, auto&& check) {
    for (size_t block = 0; block < blocks; ++block) {
      const auto& out = subject.render(subjectChannels);
      const auto& ref = reference.render(2);
      check(out, ref);
    }
  };
  const auto sameOnFirstPair = [](const auto& out, const auto& ref) {
    ASSERT_EQ(out[0], ref[0]);
    ASSERT_EQ(out[1], ref[1]);
  };

  renderBoth(2, 8, sameOnFirstPair);
  for (Rig* rig : {&subject, &reference}) {
    ASSERT_EQ(rig->transport->pauseClip(kB), SessionGraphError::OK);
  }
  renderBoth(2, 2, sameOnFirstPair);
  const uint32_t voiceB = subject.newestVoiceId(kB);
  const int64_t heldB = subject.transport->getClipPosition(kB);
  ASSERT_EQ(subject.transport->getClipState(kB), PlaybackState::Paused);
  while (telemetry->tryRead(snapshot)) {
  }

  // Widen: same voices, routes and controls; the new outputs are silent.
  ASSERT_EQ(subject.transport->setOutputChannelCount(8), SessionGraphError::OK);
  EXPECT_EQ(subject.transport->getRenderConfig().outputChannels, 8u);
  EXPECT_EQ(subject.transport->getRoutingMatrix()->getConfig().num_outputs, 8u);
  EXPECT_EQ(subject.transport->getGroupOutputBus(0), (OutputBusRoute{0, 2}));
  EXPECT_EQ(subject.transport->getRoutingMatrix()->getRoutingControlSnapshot().groups[1].gain_db,
            -6.0f);
  renderBoth(8, 8, [](const auto& out, const auto& ref) {
    ASSERT_EQ(out[0], ref[0]);
    ASSERT_EQ(out[1], ref[1]);
    for (size_t channel = 2; channel < 8; ++channel) {
      ASSERT_TRUE(allZero(out[channel])) << channel;
    }
  });
  ASSERT_TRUE(telemetry->tryRead(snapshot));
  EXPECT_EQ(snapshot.output_count, 8u);
  EXPECT_EQ(subject.transport->getClipState(kB), PlaybackState::Paused);
  EXPECT_EQ(subject.newestVoiceId(kB), voiceB);
  EXPECT_EQ(subject.transport->getClipPosition(kB), heldB);

  // Re-route the playing clip onto the new outputs.
  ASSERT_EQ(subject.transport->setGroupOutputBus(0, OutputBusRoute{6, 2}), SessionGraphError::OK);
  renderBoth(8, 4, [](const auto& out, const auto& ref) {
    ASSERT_EQ(out[6], ref[0]);
    ASSERT_EQ(out[7], ref[1]);
    ASSERT_TRUE(allZero(out[0]));
    ASSERT_TRUE(allZero(out[1]));
  });

  while (telemetry->tryRead(snapshot)) {
    EXPECT_EQ(snapshot.output_count, 8u);
  }

  // Back to two outputs.
  ASSERT_EQ(subject.transport->setGroupOutputBus(0, OutputBusRoute{0, 2}), SessionGraphError::OK);
  ASSERT_EQ(subject.transport->setOutputChannelCount(2), SessionGraphError::OK);
  EXPECT_EQ(subject.transport->getRenderConfig().outputChannels, 2u);
  renderBoth(2, 4, sameOnFirstPair);
  while (telemetry->tryRead(snapshot)) {
    EXPECT_EQ(snapshot.output_count, 2u);
  }

  for (Rig* rig : {&subject, &reference}) {
    ASSERT_EQ(rig->transport->resumeClip(kB), SessionGraphError::OK);
  }
  renderBoth(2, 8, sameOnFirstPair);
  EXPECT_EQ(subject.transport->getClipState(kB), PlaybackState::Playing);
  EXPECT_EQ(subject.recorder.events, reference.recorder.events);
  EXPECT_EQ(subject.transport->getTotalActiveVoiceCount(), 2u);
}

TEST_F(TransportOutputWidthTest, NarrowingIsRefusedUntilRoutesAndClipsFit) {
  {
    Rig rig(TransportConfig{.sampleRate = kRate, .outputChannels = 8, .numGroups = 2});
    ASSERT_EQ(rig.transport->setGroupOutputBus(1, OutputBusRoute{6, 2}), SessionGraphError::OK);
    EXPECT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::InvalidParameter);
    EXPECT_EQ(rig.transport->getRenderConfig().outputChannels, 8u);
    EXPECT_EQ(rig.transport->getRoutingMatrix()->getConfig().num_outputs, 8u);
    rig.render(8);
    EXPECT_EQ(rig.transport->getCurrentPosition().samples, 512);

    // Group 0 still spans its initial route over all eight outputs.
    ASSERT_EQ(rig.transport->setGroupOutputBus(1, OutputBusRoute{0, 2}), SessionGraphError::OK);
    EXPECT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::InvalidParameter);
    ASSERT_EQ(rig.transport->setGroupOutputBus(0, OutputBusRoute{0, 2}), SessionGraphError::OK);
    EXPECT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::OK);
    EXPECT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::OK);
    rig.render(2);
    EXPECT_EQ(rig.transport->getCurrentPosition().samples, 1024);

    EXPECT_EQ(rig.transport->setOutputChannelCount(0), SessionGraphError::InvalidParameter);
    EXPECT_EQ(rig.transport->setOutputChannelCount(kRoutingMaxOutputs + 1),
              SessionGraphError::InvalidParameter);
    EXPECT_EQ(rig.transport->getRenderConfig().outputChannels, 2u);
  }
  {
    // Discrete sources must fit the outputs, as at registration.
    Rig rig(TransportConfig{.sampleRate = kRate, .outputChannels = 8, .numGroups = 2});
    ASSERT_EQ(rig.transport->registerClipAudio(1, file("quad", 4)), SessionGraphError::OK);
    IRoutingMatrix* routing = rig.transport->getRoutingMatrix();
    ASSERT_EQ(routing->setGroupOutputRoute(0, 0, 2), SessionGraphError::OK);
    ASSERT_EQ(routing->setGroupOutputRoute(1, 0, 2), SessionGraphError::OK);
    EXPECT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::InvalidParameter);
    EXPECT_EQ(rig.transport->getRenderConfig().outputChannels, 8u);
    ASSERT_EQ(rig.transport->unregisterClipAudio(1), SessionGraphError::OK);
    EXPECT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::OK);
  }
}

TEST_F(TransportOutputWidthTest, RegistrationAndRoutingFollowTheNewWidth) {
  Rig rig(TransportConfig{.sampleRate = kRate, .outputChannels = 2, .numGroups = 2});
  const std::string quad = file("quad", 4);
  EXPECT_EQ(rig.transport->registerClipAudio(1, quad), SessionGraphError::InvalidParameter);
  EXPECT_EQ(rig.transport->setGroupOutputBus(1, OutputBusRoute{4, 2}),
            SessionGraphError::InvalidParameter);
  ASSERT_EQ(rig.transport->setOutputChannelCount(8), SessionGraphError::OK);
  EXPECT_EQ(rig.transport->setGroupOutputBus(1, OutputBusRoute{4, 2}), SessionGraphError::OK);
  EXPECT_EQ(rig.transport->registerClipAudio(1, quad), SessionGraphError::OK);
}

TEST_F(TransportOutputWidthTest, AdmissionWidthClampsOnNarrow) {
  Rig rig(TransportConfig{.sampleRate = kRate,
                          .outputChannels = 8,
                          .numGroups = 2,
                          .sourceChannelPolicy = SourceChannelPolicy::StereoPairs});
  ASSERT_EQ(rig.transport->registerClipAudio(1, file("six", 6)), SessionGraphError::OK);
  // Direct matrix routes leave the clip-admission width at 8.
  IRoutingMatrix* routing = rig.transport->getRoutingMatrix();
  ASSERT_EQ(routing->setGroupOutputRoute(0, 0, 2), SessionGraphError::OK);
  ASSERT_EQ(routing->setGroupOutputRoute(1, 0, 2), SessionGraphError::OK);
  auto metadata = rig.transport->getClipMetadata(1);
  ASSERT_TRUE(metadata.has_value());
  ASSERT_EQ(rig.transport->updateClipMetadata(1, *metadata), SessionGraphError::OK);

  ASSERT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::OK);
  EXPECT_EQ(rig.transport->updateClipMetadata(1, *metadata), SessionGraphError::InvalidParameter);
  // Widening never raises an admission width; setGroupOutputBus() does.
  ASSERT_EQ(rig.transport->setOutputChannelCount(8), SessionGraphError::OK);
  EXPECT_EQ(rig.transport->updateClipMetadata(1, *metadata), SessionGraphError::InvalidParameter);
  ASSERT_EQ(rig.transport->setGroupOutputBus(0, OutputBusRoute{0, 6}), SessionGraphError::OK);
  EXPECT_EQ(rig.transport->updateClipMetadata(1, *metadata), SessionGraphError::OK);
}

TEST_F(TransportOutputWidthTest, OldShapeRenderAfterWidthChangeIsNoTouch) {
  Rig rig(TransportConfig{.sampleRate = kRate, .outputChannels = 2});
  ASSERT_EQ(rig.transport->registerClipAudio(1, file("mono", 1)), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->startClip(1), SessionGraphError::OK);
  rig.render(2);
  ASSERT_EQ(rig.transport->setOutputChannelCount(4), SessionGraphError::OK);
  const int64_t position = rig.transport->getCurrentPosition().samples;
  const int64_t clipPosition = rig.transport->getClipPosition(1);

  constexpr float kSentinel = 7.0f;
  std::vector<float> left(512, kSentinel);
  std::vector<float> right(512, kSentinel);
  float* buffers[] = {left.data(), right.data()};
  rig.transport->processAudio(buffers, 2, 512);
  EXPECT_TRUE(std::all_of(left.begin(), left.end(), [](float s) { return s == kSentinel; }));
  EXPECT_TRUE(std::all_of(right.begin(), right.end(), [](float s) { return s == kSentinel; }));
  EXPECT_EQ(rig.transport->getCurrentPosition().samples, position);
  EXPECT_EQ(rig.transport->getClipPosition(1), clipPosition);

  rig.render(4);
  EXPECT_EQ(rig.transport->getCurrentPosition().samples, position + 512);
}

TEST(TransportClippingProtectionTest, SwitchFollowsConfigAndSurvivesOutputWidthChanges) {
  orpheus::tests::support::UniqueTempDir dir{"orpheus_clipping_protection"};
  const std::string path = (dir.path() / "loud.wav").string();
  {
    auto writer = createAudioFileWriter();
    ASSERT_NE(writer, nullptr);
    AudioFileWriterConfig writerConfig;
    writerConfig.format = AudioFileFormat::WAV;
    writerConfig.sample_rate = kRate;
    writerConfig.num_channels = 2;
    writerConfig.sample_format = AudioSampleFormat::Float32;
    ASSERT_EQ(writer->open(path, writerConfig), SessionGraphError::OK);
    const std::vector<float> samples(2 * kRate, 1.0f);
    ASSERT_TRUE(writer->writeSamples(samples.data(), kRate).isOk());
    ASSERT_EQ(writer->close(), SessionGraphError::OK);
  }

  const auto peakOfLeft = [](const std::vector<std::vector<float>>& buffers) {
    float peak = 0.0f;
    for (const float sample : buffers[0]) {
      peak = std::max(peak, std::abs(sample));
    }
    return peak;
  };

  // The default keeps the historical always-on limiter.
  Rig limited(TransportConfig{.sampleRate = kRate, .outputChannels = 2});
  EXPECT_TRUE(limited.transport->isClippingProtectionEnabled());

  Rig rig(
      TransportConfig{.sampleRate = kRate, .outputChannels = 2, .masterClippingProtection = false});
  ASSERT_FALSE(rig.transport->isClippingProtectionEnabled());
  ASSERT_EQ(rig.transport->registerClipAudio(1, path), SessionGraphError::OK);
  // +6 dB on a full-scale stereo file: about 2.0 at the master before any limiter.
  ASSERT_EQ(rig.transport->getRoutingMatrix()->setGroupGain(0, 6.0f), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->startClip(1), SessionGraphError::OK);
  rig.render(2);
  EXPECT_GT(peakOfLeft(rig.render(2)), 1.5f);

  ASSERT_EQ(rig.transport->setClippingProtection(true), SessionGraphError::OK);
  EXPECT_TRUE(rig.transport->isClippingProtectionEnabled());
  EXPECT_LE(peakOfLeft(rig.render(2)), 0.9999f);

  // A width change keeps the switch in either state.
  ASSERT_EQ(rig.transport->setOutputChannelCount(4), SessionGraphError::OK);
  EXPECT_TRUE(rig.transport->isClippingProtectionEnabled());
  EXPECT_LE(peakOfLeft(rig.render(4)), 0.9999f);

  ASSERT_EQ(rig.transport->setClippingProtection(false), SessionGraphError::OK);
  ASSERT_EQ(rig.transport->setOutputChannelCount(2), SessionGraphError::OK);
  EXPECT_FALSE(rig.transport->isClippingProtectionEnabled());
  EXPECT_GT(peakOfLeft(rig.render(2)), 1.5f);
}

} // namespace
