// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>

#include "../../src/core/transport/transport_controller.h"
#include "../support/recording_transport_callback.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <orpheus/audio_file_reader.h>
#include <vector>

using namespace orpheus;

// Test fixture for OUT point enforcement
class OutPointEnforcementTest : public ::testing::Test {
protected:
  void SetUp() override {
    m_transport = std::make_unique<TransportController>(
        nullptr, TransportConfig{.sampleRate = static_cast<uint32_t>(48000)});
    m_testFilePath = orpheus::tests::support::UniqueTempPath("test_out_point", ".wav").string();
    createTestAudioFile();
  }

  void TearDown() override {
    m_transport.reset();
    if (!m_testFilePath.empty() && std::filesystem::exists(m_testFilePath)) {
      std::filesystem::remove(m_testFilePath);
    }
  }

  void createTestAudioFile() {
    // 1 second of silence, 48 kHz, stereo, 16-bit PCM
    orpheus::tests::support::WriteSilentPcm16Wav(m_testFilePath, 48000, 2, 48000);
  }

  std::unique_ptr<TransportController> m_transport;
  std::string m_testFilePath;
};

TEST_F(OutPointEnforcementTest, StopsAtOutPointWhenLoopDisabled) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip with audio file
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK) << "Failed to register test clip";

  // Set trim points: 0.5 second clip (24000 samples)
  m_transport->updateClipTrimPoints(handle, 0, 24000);

  // Disable loop mode
  m_transport->setClipLoopMode(handle, false);

  // Disable fade-out for immediate stop
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio to start playback
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();
  m_transport->processAudio(buffers, 2, 512);

  // Verify clip is playing
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Playing);

  // Process enough buffers to reach OUT point (24000 samples / 512 = 47 buffers)
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Clip should be stopped (OUT point enforcement triggered)
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Stopped);
}

TEST_F(OutPointEnforcementTest, OutPointWithFadeOut) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points: 0.5 second clip (24000 samples)
  m_transport->updateClipTrimPoints(handle, 0, 24000);

  // Disable loop mode
  m_transport->setClipLoopMode(handle, false);

  // Set 100ms fade-out (4800 samples @ 48kHz)
  m_transport->updateClipFades(handle, 0.0, 0.1, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // 46 blocks end at frame 23552, inside the fade-out.
  for (int i = 0; i < 46; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Playing);

  // The next block holds OUT, where the fade-out is complete.
  m_transport->processAudio(buffers, 2, 512);
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Stopped);
}

// A host that plays a clip again when it has stopped hears the clip again at once. The natural-END
// fade lies inside the clip and is silent at OUT, so the voice has nothing left to render there.
TEST_F(OutPointEnforcementTest, RepeatOnStoppedCallbackFollowsTheFadeWithoutAGap) {
  constexpr int64_t kOut = 24000;
  const std::string path = orpheus::tests::support::UniqueTempPath("test_repeat", ".wav").string();
  orpheus::tests::support::WritePcm16Wav(path, 48000, 2, 48000,
                                         [](uint64_t, uint16_t) { return 0.5f; });

  struct RepeatHost : orpheus::tests::support::LastEventTransportCallback {
    void onClipStopped(ClipHandle handle, StartRequestTag tag, uint32_t voiceId,
                       TransportPosition position) override {
      LastEventTransportCallback::onClipStopped(handle, tag, voiceId, position);
      if (!repeated) {
        repeated = true;
        EXPECT_EQ(transport->startClip(handle), SessionGraphError::OK);
      }
    }
    TransportController* transport{nullptr};
    bool repeated{false};
  };

  for (const double fadeSeconds : {0.005, 0.1, 0.4}) {
    for (const size_t block : {size_t{64}, size_t{480}, size_t{512}}) {
      for (const FadeCurve curve :
           {FadeCurve::Linear, FadeCurve::EqualPower, FadeCurve::Exponential}) {
        for (const bool segmented : {false, true}) {
          SCOPED_TRACE(::testing::Message()
                       << "fade " << fadeSeconds << " s, block " << block << ", curve "
                       << static_cast<int>(curve) << ", segmented " << segmented);
          TransportController transport(nullptr, TransportConfig{.sampleRate = 48000});
          RepeatHost host;
          host.transport = &transport;
          transport.setCallback(&host);
          ASSERT_EQ(transport.registerClipAudio(1, path), SessionGraphError::OK);
          auto metadata = transport.getClipMetadata(1);
          ASSERT_TRUE(metadata.has_value());
          metadata->trimOutSamples = kOut;
          metadata->fadeOutSeconds = fadeSeconds;
          metadata->fadeOutCurve = curve;
          metadata->voiceMode = VoiceMode::MonoWithFadeOverlap;
          if (segmented) {
            metadata->segmentCount = 2;
            metadata->segments[0] = {0, kOut / 2, 1};
            metadata->segments[1] = {kOut / 2, kOut, 1};
          }
          ASSERT_EQ(transport.updateClipMetadata(1, *metadata), SessionGraphError::OK);
          ASSERT_EQ(transport.startClip(1), SessionGraphError::OK);

          std::vector<float> left(block);
          std::vector<float> right(block);
          float* buffers[2] = {left.data(), right.data()};
          int64_t rendered = 0;
          int64_t repeatAt = -1;
          while (repeatAt < 0 && rendered < 3 * kOut) {
            std::fill(left.begin(), left.end(), 0.0f);
            std::fill(right.begin(), right.end(), 0.0f);
            transport.processAudio(buffers, 2, block);
            for (size_t frame = 0; frame < block; ++frame) {
              if (rendered + static_cast<int64_t>(frame) >= kOut && left[frame] != 0.0f) {
                repeatAt = rendered + static_cast<int64_t>(frame);
                break;
              }
            }
            rendered += static_cast<int64_t>(block);
            transport.processCallbacks();
          }
          ASSERT_GE(repeatAt, 0) << "the clip never played again";
          // The host hears of the end after the block that holds it, and starts with the next one.
          EXPECT_LT(repeatAt - kOut, static_cast<int64_t>(block)) << "silent frames after OUT";
          transport.setCallback(nullptr);
        }
      }
    }
  }
  std::filesystem::remove(path);
}

TEST_F(OutPointEnforcementTest, OutPointWithZeroLengthFade) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points
  m_transport->updateClipTrimPoints(handle, 0, 24000);

  // Disable loop mode
  m_transport->setClipLoopMode(handle, false);

  // Set 0-length fade (immediate stop)
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process to OUT point
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Clip should be stopped immediately (no fade-out)
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Stopped);
}

TEST_F(OutPointEnforcementTest, InvalidHandleReturnsError) {
  auto result = m_transport->setClipLoopMode(0, false);
  EXPECT_EQ(result, SessionGraphError::InvalidHandle);
}

// Callback test fixture
class OutPointCallbackTest : public ::testing::Test {
protected:
  using TestCallback = orpheus::tests::support::LastEventTransportCallback;

  void SetUp() override {
    m_transport = std::make_unique<TransportController>(
        nullptr, TransportConfig{.sampleRate = static_cast<uint32_t>(48000)});
    m_callback = std::make_unique<TestCallback>();
    m_transport->setCallback(m_callback.get());
    m_testFilePath =
        orpheus::tests::support::UniqueTempPath("test_out_point_callback", ".wav").string();
    createTestAudioFile();
  }

  void TearDown() override {
    m_transport->setCallback(nullptr);
    m_callback.reset();
    m_transport.reset();
    if (!m_testFilePath.empty() && std::filesystem::exists(m_testFilePath)) {
      std::filesystem::remove(m_testFilePath);
    }
  }

  void createTestAudioFile() {
    // 1 second of silence, 48 kHz, stereo, 16-bit PCM
    orpheus::tests::support::WriteSilentPcm16Wav(m_testFilePath, 48000, 2, 48000);
  }

  std::unique_ptr<TransportController> m_transport;
  std::unique_ptr<TestCallback> m_callback;
  std::string m_testFilePath;
};

TEST_F(OutPointCallbackTest, CallbackFiredOnOutPoint) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points
  m_transport->updateClipTrimPoints(handle, 0, 24000);
  m_transport->setClipLoopMode(handle, false);
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process first buffer to trigger start callback
  m_transport->processAudio(buffers, 2, 512);
  m_transport->processCallbacks();

  EXPECT_EQ(m_callback->startedCount, 1);
  EXPECT_EQ(m_callback->startedHandle, handle);

  // Process to OUT point
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Process callbacks
  m_transport->processCallbacks();

  // Stopped callback should have been fired
  EXPECT_EQ(m_callback->stoppedCount, 1);
  EXPECT_EQ(m_callback->stoppedHandle, handle);
}

TEST_F(OutPointCallbackTest, MultipleClipsDifferentOutPoints) {
  auto handle1 = static_cast<ClipHandle>(1);
  auto handle2 = static_cast<ClipHandle>(2);

  // Register both clips
  m_transport->registerClipAudio(handle1, m_testFilePath.c_str());
  m_transport->registerClipAudio(handle2, m_testFilePath.c_str());

  // Set different trim points
  m_transport->updateClipTrimPoints(handle1, 0, 24000); // 0.5 sec
  m_transport->updateClipTrimPoints(handle2, 0, 48000); // 1.0 sec

  // Disable loop for both
  m_transport->setClipLoopMode(handle1, false);
  m_transport->setClipLoopMode(handle2, false);

  // No fade-out
  m_transport->updateClipFades(handle1, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);
  m_transport->updateClipFades(handle2, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start both clips
  m_transport->startClip(handle1);
  m_transport->startClip(handle2);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process to first OUT point (24000 samples / 512 = 47 buffers)
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Clip 1 should be stopped, clip 2 still playing
  EXPECT_EQ(m_transport->getClipState(handle1), PlaybackState::Stopped);
  EXPECT_EQ(m_transport->getClipState(handle2), PlaybackState::Playing);

  // Process to second OUT point (another 47 buffers)
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Both clips should be stopped
  EXPECT_EQ(m_transport->getClipState(handle1), PlaybackState::Stopped);
  EXPECT_EQ(m_transport->getClipState(handle2), PlaybackState::Stopped);
}

// Loop mode OUT point tests
TEST_F(OutPointEnforcementTest, LoopModeRestartsAtInPoint) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip with audio file
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK) << "Failed to register test clip";

  // Set trim points: 0.5 second clip (24000 samples)
  m_transport->updateClipTrimPoints(handle, 0, 24000);

  // ENABLE loop mode
  m_transport->setClipLoopMode(handle, true);

  // Disable fade for clear position tracking
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio to start playback
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();
  m_transport->processAudio(buffers, 2, 512);

  // Verify clip is playing
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Playing);

  // Process enough buffers to reach OUT point (24000 samples / 512 = 47 buffers)
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Clip should STILL be playing (loop mode, not stopped)
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Playing);

  // Position should have looped back to near IN point (0)
  int64_t position = m_transport->getClipPosition(handle);
  EXPECT_GE(position, 0);
  EXPECT_LT(position, 5000); // Should be near beginning after loop
}

TEST_F(OutPointEnforcementTest, LoopModeWithNonZeroInPoint) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points: Start at 0.1 sec (4800 samples), end at 0.5 sec (24000 samples)
  int64_t trimIn = 4800;
  int64_t trimOut = 24000;
  m_transport->updateClipTrimPoints(handle, trimIn, trimOut);

  // Enable loop mode
  m_transport->setClipLoopMode(handle, true);

  // Disable fade
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process enough to reach OUT point
  // Duration = trimOut - trimIn = 19200 samples / 512 = 38 buffers
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Clip should still be playing
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Playing);

  // Position should have looped back to trimIn (4800), not 0
  int64_t position = m_transport->getClipPosition(handle);
  EXPECT_GE(position, trimIn);
  EXPECT_LT(position, trimIn + 10000); // Should be within ~10K samples of trimIn after loop (allow
                                       // for buffer granularity)
}

TEST_F(OutPointCallbackTest, LoopCallbackFired) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points
  m_transport->updateClipTrimPoints(handle, 0, 24000);

  // Enable loop mode
  m_transport->setClipLoopMode(handle, true);

  // Disable fade
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process first buffer to trigger start callback
  m_transport->processAudio(buffers, 2, 512);
  m_transport->processCallbacks();

  EXPECT_EQ(m_callback->startedCount, 1);
  EXPECT_EQ(m_callback->startedHandle, handle);

  // Process to OUT point (should trigger loop)
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Process callbacks
  m_transport->processCallbacks();

  // Loop callback should have been fired (NOT stopped callback)
  EXPECT_GE(m_callback->loopedCount, 1); // At least 1 loop
  EXPECT_EQ(m_callback->loopedHandle, handle);
  EXPECT_EQ(m_callback->stoppedCount, 0); // Should NOT stop in loop mode
}

// Regression test: Non-loop clips must never have position below IN point
TEST_F(OutPointEnforcementTest, NonLoopNeverGoesbelowInPoint) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points with non-zero IN point (IN=444836)
  int64_t trimIn = 10000;  // Start at 10000 samples
  int64_t trimOut = 24000; // End at 24000 samples (14000 sample duration)
  m_transport->updateClipTrimPoints(handle, trimIn, trimOut);

  // DISABLE loop mode (critical: non-loop behavior)
  m_transport->setClipLoopMode(handle, false);

  // Set fade-out to verify position during fade-out period
  m_transport->updateClipFades(handle, 0.0, 0.1, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process to OUT point and beyond (enough to complete fade-out)
  // 14000 samples / 512 = ~28 buffers to reach OUT
  // + 4800 samples fade-out / 512 = ~10 buffers
  // Total: 50 buffers to be safe
  for (int i = 0; i < 50; ++i) {
    m_transport->processAudio(buffers, 2, 512);

    // CRITICAL TEST: Position must NEVER go below trimIn
    // This is Edit Law #1: "IN ≤ Playhead"
    // Regression: position was dropping to 0 (violating this law)
    int64_t position = m_transport->getClipPosition(handle);
    if (position >= 0) { // -1 means stopped (valid)
      EXPECT_GE(position, trimIn) << "Clip position " << position << " dropped below trimIn "
                                  << trimIn << " at buffer " << i
                                  << " (regression - illegal loop to zero)";
    }
  }

  // Final state: clip should be stopped or stopping (fade-out may still be active)
  auto finalState = m_transport->getClipState(handle);
  EXPECT_TRUE(finalState == PlaybackState::Stopped || finalState == PlaybackState::Stopping)
      << "Clip should be stopped or stopping after reaching OUT point in non-loop mode, got "
      << static_cast<int>(finalState);
}

// Regression test #1: Position never escapes OUT point during playback
TEST_F(OutPointEnforcementTest, PositionNeverEscapesOutDuringPlayback) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points: 0.5 second clip (24000 samples)
  int64_t trimIn = 0;
  int64_t trimOut = 24000;
  m_transport->updateClipTrimPoints(handle, trimIn, trimOut);

  // Disable loop mode
  m_transport->setClipLoopMode(handle, false);

  // No fade-out for immediate position tracking
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process to OUT point and beyond
  for (int i = 0; i < 60; ++i) {
    m_transport->processAudio(buffers, 2, 512);

    // CRITICAL TEST: Position must NEVER exceed trimOut
    // This is Edit Law #2: "Playhead < OUT"
    // Regression: position was exceeding OUT (e.g., 52000 when OUT=50000)
    int64_t position = m_transport->getClipPosition(handle);
    if (position >= 0) { // -1 means stopped (valid)
      EXPECT_LT(position, trimOut)
          << "Clip position " << position << " exceeded trimOut " << trimOut << " at buffer " << i
          << " (regression - position escape bug)";
    }
  }

  // Clip should be stopped
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Stopped);
}

// Regression test #2: Position never escapes below IN point
TEST_F(OutPointEnforcementTest, PositionNeverEscapesBelowInPoint) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set trim points with non-zero IN point
  int64_t trimIn = 10000;
  int64_t trimOut = 30000;
  m_transport->updateClipTrimPoints(handle, trimIn, trimOut);

  // Enable loop mode (tests loop restart boundary enforcement)
  m_transport->setClipLoopMode(handle, true);

  // No fade for clear position tracking
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process multiple loops (enough to reach OUT and loop several times)
  for (int i = 0; i < 100; ++i) {
    m_transport->processAudio(buffers, 2, 512);

    // CRITICAL TEST: Position must NEVER go below trimIn
    // This is Edit Law #1: "IN ≤ Playhead"
    // Ensures position clamping before rendering
    int64_t position = m_transport->getClipPosition(handle);
    if (position >= 0) { // -1 means stopped (valid)
      EXPECT_GE(position, trimIn) << "Clip position " << position << " dropped below trimIn "
                                  << trimIn << " at buffer " << i
                                  << " (regression - IN point escape)";

      // Also verify position doesn't exceed OUT
      EXPECT_LT(position, trimOut)
          << "Clip position " << position << " exceeded trimOut " << trimOut << " at buffer " << i
          << " (regression - OUT point escape)";
    }
  }

  // Clip should still be playing (loop mode)
  EXPECT_EQ(m_transport->getClipState(handle), PlaybackState::Playing);
}

// Regression test #3: Metadata update clamps position to new boundaries
TEST_F(OutPointEnforcementTest, MetadataUpdateClampsPosition) {
  auto handle = static_cast<ClipHandle>(1);

  // Register clip
  auto regResult = m_transport->registerClipAudio(handle, m_testFilePath.c_str());
  ASSERT_EQ(regResult, SessionGraphError::OK);

  // Set initial trim points: large range
  int64_t initialTrimIn = 0;
  int64_t initialTrimOut = 48000;
  m_transport->updateClipTrimPoints(handle, initialTrimIn, initialTrimOut);

  // Disable loop mode
  m_transport->setClipLoopMode(handle, false);

  // No fade
  m_transport->updateClipFades(handle, 0.0, 0.0, FadeCurve::Linear, FadeCurve::Linear);

  // Start clip
  m_transport->startClip(handle);

  // Process audio buffers
  float* buffers[2] = {nullptr, nullptr};
  std::vector<float> leftBuffer(512, 0.0f);
  std::vector<float> rightBuffer(512, 0.0f);
  buffers[0] = leftBuffer.data();
  buffers[1] = rightBuffer.data();

  // Process to mid-point (around 15000 samples)
  for (int i = 0; i < 30; ++i) {
    m_transport->processAudio(buffers, 2, 512);
  }

  // Verify position is somewhere in the middle
  int64_t positionBeforeUpdate = m_transport->getClipPosition(handle);
  EXPECT_GT(positionBeforeUpdate, 10000);
  EXPECT_LT(positionBeforeUpdate, 20000);

  // Now shrink trim range to be BEFORE current position
  // This simulates user moving OUT point to left of playhead
  int64_t newTrimIn = 0;
  int64_t newTrimOut = 5000; // OUT is now BEFORE current position!
  m_transport->updateClipTrimPoints(handle, newTrimIn, newTrimOut);

  // Process one more buffer (position should be clamped)
  m_transport->processAudio(buffers, 2, 512);

  // CRITICAL TEST: Position must be clamped to new OUT point
  // Position clamping happens BEFORE rendering
  int64_t positionAfterUpdate = m_transport->getClipPosition(handle);
  if (positionAfterUpdate >= 0) { // -1 means stopped (valid behavior)
    EXPECT_LT(positionAfterUpdate, newTrimOut)
        << "Clip position " << positionAfterUpdate << " exceeded new trimOut " << newTrimOut
        << " after metadata update (regression - metadata update doesn't clamp position)";
  }

  // Clip should be stopped or stopping (position exceeded new OUT point)
  auto finalState = m_transport->getClipState(handle);
  EXPECT_TRUE(finalState == PlaybackState::Stopped || finalState == PlaybackState::Stopping)
      << "Clip should stop when metadata update moves OUT point before playhead, got "
      << static_cast<int>(finalState);
}