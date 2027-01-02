// SPDX-License-Identifier: MIT
// Levels of selected clips: what they measure, when a target has a reading, and that measuring
// neither loses a peak nor changes the rendered audio.

#include "../support/fnv1a64.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"

#include "transport/transport_controller.h"

#include <orpheus/realtime_telemetry.h>
#include <orpheus/session_graph.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace orpheus;
using orpheus::tests::support::UniqueTempDir;
using orpheus::tests::support::WriteFloat32Wav;

constexpr uint32_t kRate = 48000;
constexpr size_t kBlock = 480;
constexpr double kHalfAmplitudeDb = 6.0206; // 20 * log10(2)
constexpr double kSineRmsBelowPeakDb = 3.0103;

double toDb(double linear) {
  return 20.0 * std::log10(linear);
}

class ClipLevelTelemetryTest : public ::testing::Test {
protected:
  void SetUp() override {
    transport_ = makeTransport();
  }

  std::unique_ptr<TransportController> makeTransport() {
    TransportConfig config;
    config.sampleRate = kRate;
    config.outputChannels = 2;
    config.maxBlockFrames = kBlock;
    return std::make_unique<TransportController>(&session_, config);
  }

  // Two seconds of a stereo 1 kHz sine: ten whole cycles per block.
  std::string tone(const std::string& name, float amplitude) {
    return WriteFloat32Wav(
        dir_ / name, kRate, 2, kRate * 2, [=](std::uint64_t frame, std::uint16_t) {
          return static_cast<float>(amplitude * std::sin(2.0 * std::numbers::pi * 1000.0 *
                                                         static_cast<double>(frame) / kRate));
        });
  }

  void load(ClipHandle handle, const std::string& path) {
    ASSERT_EQ(transport_->registerClipAudio(handle, path), SessionGraphError::OK);
    ASSERT_EQ(transport_->prepareClipAudio(handle), SessionGraphError::OK);
  }

  void select(const std::vector<ClipHandle>& handles) {
    ASSERT_EQ(transport_->setClipLevelTargets(handles.data(), handles.size()),
              SessionGraphError::OK);
  }

  // Renders one block without touching the telemetry ring and returns its output peak.
  float render() {
    std::array<float*, 2> outputs{left_.data(), right_.data()};
    transport_->processAudio(outputs.data(), outputs.size(), kBlock);
    transport_->processCallbacks();
    float peak = 0.0f;
    for (size_t frame = 0; frame < kBlock; ++frame) {
      peak = std::max({peak, std::abs(left_[frame]), std::abs(right_[frame])});
    }
    return peak;
  }

  // Drains the ring and returns the newest snapshot.
  std::unique_ptr<RealtimeTelemetrySnapshot> drain() {
    auto snapshot = std::make_unique<RealtimeTelemetrySnapshot>();
    bool read = false;
    while (transport_->getRealtimeTelemetry()->tryRead(*snapshot)) {
      read = true;
    }
    return read ? std::move(snapshot) : nullptr;
  }

  // Renders `blocks` blocks and returns the clip levels of the last one alone.
  ClipLevelTelemetry levelsAfter(int blocks) {
    for (int block = 0; block < blocks; ++block) {
      drain();
      render();
    }
    const auto snapshot = drain();
    EXPECT_NE(snapshot, nullptr);
    return snapshot != nullptr ? snapshot->clip_levels : ClipLevelTelemetry{};
  }

  static const ClipLevelReading& reading(const ClipLevelTelemetry& levels, ClipHandle handle) {
    static const ClipLevelReading none{};
    const ClipLevelReading* found = nullptr;
    EXPECT_EQ(findClipLevel(levels, handle, &found), ClipLevelStatus::Measured);
    return found != nullptr ? *found : none;
  }

  UniqueTempDir dir_{"clip_level_telemetry"};
  core::SessionGraph session_;
  std::unique_ptr<TransportController> transport_;
  std::array<float, kBlock> left_{};
  std::array<float, kBlock> right_{};
};

TEST_F(ClipLevelTelemetryTest, KnownToneReadsItsPeakAndRms) {
  load(1, tone("tone.wav", 0.5f));
  select({1});
  ASSERT_EQ(transport_->startClip(1, 77), SessionGraphError::OK);
  const ClipLevelTelemetry levels = levelsAfter(3);

  EXPECT_EQ(levels.target_count, 1);
  EXPECT_EQ(levels.peak_window_frames, kBlock);
  EXPECT_EQ(levels.rms_window_frames, kBlock);
  EXPECT_EQ(levels.block_start_sample, static_cast<int64_t>(2 * kBlock));
  const ClipLevelReading& level = reading(levels, 1);
  EXPECT_EQ(level.live_voice_count, 1u);
  EXPECT_EQ(level.newest_start_request_tag, 77u);
  EXPECT_EQ(level.newest_start_sample, 0);
  EXPECT_NE(level.newest_voice_id, 0u);
  EXPECT_EQ(level.clipped_lane_mask, 0);
  ASSERT_EQ(level.lane_count, 2);
  for (size_t lane = 0; lane < 2; ++lane) {
    // A centred two-channel clip feeds each lane at unity.
    EXPECT_NEAR(level.lanes[lane].peak_db, toDb(0.5), 0.1);
    EXPECT_NEAR(level.lanes[lane].rms_db, toDb(0.5) - kSineRmsBelowPeakDb, 0.1);
  }
}

TEST_F(ClipLevelTelemetryTest, TwoClipsInOneGroupReadSeparately) {
  load(1, tone("loud.wav", 0.5f));
  load(2, tone("quiet.wav", 0.25f));
  select({2, 1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(2), SessionGraphError::OK);
  const ClipLevelTelemetry levels = levelsAfter(3);
  const float loud = reading(levels, 1).lanes[0].peak_db;
  const float quiet = reading(levels, 2).lanes[0].peak_db;
  EXPECT_NEAR(loud, toDb(0.5), 0.1);
  EXPECT_NEAR(loud - quiet, kHalfAmplitudeDb, 0.01);
}

TEST_F(ClipLevelTelemetryTest, MutedGroupStillReadsTheClip) {
  load(1, tone("tone.wav", 0.5f));
  select({1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  const float before = reading(levelsAfter(3), 1).lanes[0].peak_db;
  ASSERT_EQ(transport_->getRoutingMatrix()->setGroupMute(0, true), SessionGraphError::OK);
  levelsAfter(5);
  EXPECT_EQ(render(), 0.0f);
  const auto snapshot = drain();
  ASSERT_NE(snapshot, nullptr);
  EXPECT_NEAR(reading(snapshot->clip_levels, 1).lanes[0].peak_db, before, 0.01);
}

TEST_F(ClipLevelTelemetryTest, ClipGainAndOverloadAreInTheReading) {
  load(1, tone("tone.wav", 0.5f));
  ASSERT_EQ(transport_->updateClipGain(1, 12.0f), SessionGraphError::OK);
  select({1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  const ClipLevelReading level = reading(levelsAfter(3), 1);
  EXPECT_NEAR(level.lanes[0].peak_db, toDb(0.5) + 12.0, 0.1);
  EXPECT_EQ(level.clipped_lane_mask, 0b11);
}

TEST_F(ClipLevelTelemetryTest, OneSamplePeakBetweenReadsIsKept) {
  constexpr std::uint64_t kPeakFrame = 17 * kBlock + 101;
  load(1, WriteFloat32Wav(dir_ / "click.wav", kRate, 2, kRate * 2,
                          [](std::uint64_t frame, std::uint16_t) {
                            return frame == kPeakFrame ? 0.9f : 0.0f;
                          }));
  select({1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  for (int block = 0; block < 40; ++block) {
    render();
  }
  float peak = kAudioMeterSilenceDb;
  const auto snapshot = std::make_unique<RealtimeTelemetrySnapshot>();
  while (transport_->getRealtimeTelemetry()->tryRead(*snapshot)) {
    peak = std::max(peak, reading(snapshot->clip_levels, 1).lanes[0].peak_db);
  }
  EXPECT_NEAR(peak, toDb(0.9), 0.01);
}

TEST_F(ClipLevelTelemetryTest, PeakSurvivesAFullTelemetryRing) {
  constexpr int kDroppedBlock = static_cast<int>(kRealtimeTelemetryCapacity) + 5;
  constexpr std::uint64_t kPeakFrame = kDroppedBlock * kBlock + 101;
  load(1, WriteFloat32Wav(dir_ / "click.wav", kRate, 2, kRate * 2,
                          [](std::uint64_t frame, std::uint16_t) {
                            return frame == kPeakFrame ? 0.9f : 0.0f;
                          }));
  select({1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  for (int block = 0; block < kDroppedBlock + 5; ++block) {
    render();
  }
  ASSERT_GT(transport_->getRealtimeTelemetry()->droppedSnapshotCount(), 0u);
  const auto retained = drain();
  ASSERT_NE(retained, nullptr);
  EXPECT_EQ(reading(retained->clip_levels, 1).lanes[0].peak_db, kAudioMeterSilenceDb);

  render();
  const auto next = drain();
  ASSERT_NE(next, nullptr);
  const ClipLevelReading& level = reading(next->clip_levels, 1);
  EXPECT_NEAR(level.lanes[0].peak_db, toDb(0.9), 0.01);
  EXPECT_EQ(level.lanes[0].rms_db, kAudioMeterSilenceDb) << "RMS covers the last block only";
  EXPECT_EQ(next->clip_levels.peak_window_frames, 11 * kBlock);
  // The window starts again once the peak has been delivered.
  EXPECT_EQ(reading(levelsAfter(1), 1).lanes[0].peak_db, kAudioMeterSilenceDb);
}

TEST_F(ClipLevelTelemetryTest, StoppedClipHasNoReading) {
  load(1, tone("tone.wav", 0.5f));
  select({1});
  const ClipLevelTelemetry idle = levelsAfter(1);
  EXPECT_EQ(findClipLevel(idle, 1), ClipLevelStatus::NoLiveVoice);

  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  EXPECT_EQ(findClipLevel(levelsAfter(2), 1), ClipLevelStatus::Measured);
  ASSERT_EQ(transport_->stopClip(1), SessionGraphError::OK);
  for (int block = 0; block < 10 && transport_->isClipPlaying(1); ++block) {
    render();
  }
  ASSERT_FALSE(transport_->isClipPlaying(1));
  const ClipLevelTelemetry stopped = levelsAfter(1);
  const ClipLevelReading* found = &stopped.targets[0];
  EXPECT_EQ(findClipLevel(stopped, 1, &found), ClipLevelStatus::NoLiveVoice);
  EXPECT_EQ(found, nullptr);
  const ClipLevelReading& target = stopped.targets[0];
  EXPECT_EQ(target.handle, 1u);
  EXPECT_EQ(target.live_voice_count, 0u);
  EXPECT_EQ(target.newest_voice_id, 0u);
  EXPECT_EQ(target.lane_count, 0);
  EXPECT_EQ(target.clipped_lane_mask, 0);
  for (const ClipLaneLevel& lane : target.lanes) {
    EXPECT_EQ(lane.peak_db, kAudioMeterSilenceDb);
    EXPECT_EQ(lane.rms_db, kAudioMeterSilenceDb);
  }
}

TEST_F(ClipLevelTelemetryTest, PausedClipReadsSilence) {
  load(1, tone("tone.wav", 0.5f));
  select({1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  levelsAfter(2);
  ASSERT_EQ(transport_->pauseClip(1), SessionGraphError::OK);
  const ClipLevelReading level = reading(levelsAfter(5), 1);
  ASSERT_EQ(transport_->getClipState(1), PlaybackState::Paused);
  EXPECT_EQ(level.live_voice_count, 1u);
  EXPECT_EQ(level.lanes[0].peak_db, kAudioMeterSilenceDb);
  EXPECT_EQ(level.lanes[0].rms_db, kAudioMeterSilenceDb);
}

TEST_F(ClipLevelTelemetryTest, TwoVoicesOfOneClipReadAsTheirSum) {
  load(1, tone("tone.wav", 0.25f));
  select({1});
  ASSERT_EQ(transport_->startClip(1, 10), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(1, 11), SessionGraphError::OK);
  const ClipLevelReading level = reading(levelsAfter(3), 1);
  EXPECT_EQ(level.live_voice_count, 2u);
  EXPECT_EQ(level.newest_start_request_tag, 11u);
  EXPECT_NEAR(level.lanes[0].peak_db, toDb(0.25) + kHalfAmplitudeDb, 0.1);
  EXPECT_NEAR(level.lanes[0].rms_db, toDb(0.25) + kHalfAmplitudeDb - kSineRmsBelowPeakDb, 0.1);
}

TEST_F(ClipLevelTelemetryTest, RenderedAudioIsIdenticalWithLevelsOnAndOff) {
  const std::string loud = tone("loud.wav", 0.5f);
  const std::string quiet = tone("quiet.wav", 0.25f);
  const auto scenario = [&](bool levels) {
    transport_ = makeTransport();
    load(1, loud);
    load(2, quiet);
    if (levels) {
      select({1, 2});
    }
    EXPECT_EQ(transport_->startClip(1), SessionGraphError::OK);
    std::uint64_t hash = orpheus::tests::support::kFnv1a64Offset;
    for (int block = 0; block < 60; ++block) {
      if (block == 7) {
        EXPECT_EQ(transport_->startClip(2), SessionGraphError::OK);
        EXPECT_EQ(transport_->updateClipGain(1, -4.0f), SessionGraphError::OK);
      }
      if (block == 20) {
        EXPECT_EQ(transport_->startClip(1), SessionGraphError::OK);
      }
      if (block == 30) {
        EXPECT_EQ(transport_->stopClip(1), SessionGraphError::OK);
      }
      render();
      hash = orpheus::tests::support::Fnv1a64(left_, hash);
      hash = orpheus::tests::support::Fnv1a64(right_, hash);
    }
    return hash;
  };
  EXPECT_EQ(scenario(true), scenario(false));
}

TEST_F(ClipLevelTelemetryTest, MoreTargetsThanCapacityAreRefused) {
  load(1, tone("tone.wav", 0.5f));
  load(50, tone("other.wav", 0.5f));
  select({1});
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(50), SessionGraphError::OK);

  std::array<ClipHandle, kClipLevelMaxTargets + 1> tooMany{};
  for (size_t index = 0; index < tooMany.size(); ++index) {
    tooMany[index] = 50 + index;
  }
  EXPECT_EQ(transport_->setClipLevelTargets(tooMany.data(), tooMany.size()),
            SessionGraphError::CapacityExceeded);
  const ClipLevelTelemetry kept = levelsAfter(2);
  EXPECT_EQ(findClipLevel(kept, 1), ClipLevelStatus::Measured);
  EXPECT_EQ(findClipLevel(kept, 50), ClipLevelStatus::NotMeasured);

  EXPECT_EQ(transport_->setClipLevelTargets(nullptr, 1), SessionGraphError::InvalidParameter);
  const std::array<ClipHandle, 2> repeated{3, 3};
  EXPECT_EQ(transport_->setClipLevelTargets(repeated.data(), repeated.size()),
            SessionGraphError::InvalidParameter);
  const std::array<ClipHandle, 2> zero{3, 0};
  EXPECT_EQ(transport_->setClipLevelTargets(zero.data(), zero.size()),
            SessionGraphError::InvalidHandle);
  EXPECT_EQ(findClipLevel(levelsAfter(1), 1), ClipLevelStatus::Measured);

  // A full selection is accepted and replaces the old one; an empty one turns levels off.
  ASSERT_EQ(transport_->setClipLevelTargets(tooMany.data(), kClipLevelMaxTargets),
            SessionGraphError::OK);
  const ClipLevelTelemetry replaced = levelsAfter(1);
  EXPECT_EQ(replaced.target_count, kClipLevelMaxTargets);
  EXPECT_EQ(findClipLevel(replaced, 1), ClipLevelStatus::NotMeasured);
  EXPECT_EQ(findClipLevel(replaced, 50), ClipLevelStatus::Measured);
  ASSERT_EQ(transport_->setClipLevelTargets(nullptr, 0), SessionGraphError::OK);
  const ClipLevelTelemetry off = levelsAfter(1);
  EXPECT_EQ(off.target_count, 0);
  EXPECT_EQ(findClipLevel(off, 50), ClipLevelStatus::NotMeasured);
}

} // namespace
