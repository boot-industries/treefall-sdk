// SPDX-License-Identifier: MIT
// File work on one clip never delays a control call on another, a registration opens and hashes its
// file once, and media prepared for a handle that has since changed is refused.

#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"

#include "audio_io/decoders/audio_decoder.h"
#include "audio_io/decoding_audio_file_reader.h"
#include "transport/transport_controller.h"

#include <orpheus/session_graph.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>

namespace {

using namespace orpheus;
using namespace std::chrono_literals;
using orpheus::tests::support::UniqueTempDir;
using orpheus::tests::support::WriteSinePcm16Wav;

constexpr uint32_t kRate = 48000;
constexpr size_t kBlock = 256;
constexpr auto kPromptly = 1s;
constexpr char kGateMagic[8] = {'T', 'F', 'G', 'A', 'T', 'E', 'D', '1'};

/// Holds every open of a gated file until the test lets it go.
class OpenGate {
public:
  void reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    entered_ = 0;
    released_ = false;
  }
  void block() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++entered_;
    changed_.notify_all();
    changed_.wait(lock, [this]() { return released_; });
  }
  bool waitUntilEntered() {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, 10s, [this]() { return entered_ > 0; });
  }
  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  int entered_ = 0;
  bool released_ = false;
};

OpenGate g_gate;

/// One second of stereo silence whose open() blocks on the gate.
class GatedDecoder final : public audio_io::IAudioDecoder {
public:
  Result<AudioFileMetadata> open(std::unique_ptr<audio_io::AudioFileStream>,
                                 audio_io::DecoderOpenMode) override {
    g_gate.block();
    Result<AudioFileMetadata> result;
    result.value.format = AudioFileFormat::WAV;
    result.value.sample_rate = kRate;
    result.value.num_channels = 2;
    result.value.duration_samples = kRate;
    result.value.bit_depth = 16;
    return result;
  }
  Result<size_t> readFrames(float* out, size_t frames) override {
    Result<size_t> result;
    result.value = std::min<size_t>(frames, static_cast<size_t>(kRate - position_));
    std::fill_n(out, result.value * 2, 0.0f);
    position_ += static_cast<int64_t>(result.value);
    return result;
  }
  SessionGraphError seekFrame(int64_t frame) override {
    position_ = frame;
    return SessionGraphError::OK;
  }
  void close() noexcept override {}

private:
  int64_t position_ = 0;
};

bool sniffGated(const uint8_t* head, size_t size) noexcept {
  return size >= sizeof(kGateMagic) && std::memcmp(head, kGateMagic, sizeof(kGateMagic)) == 0;
}
std::unique_ptr<audio_io::IAudioDecoder> createGated() {
  return std::make_unique<GatedDecoder>();
}
AudioDecoderAvailability gatedAvailable() noexcept {
  return AudioDecoderAvailability::Available;
}
constexpr audio_io::AudioDecoderEntry kGatedEntry{AudioFileFormat::WAV, "Gated", sniffGated,
                                                  createGated, gatedAvailable};

class UnderrunCounter final : public ITransportCallback {
public:
  void onClipStarted(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {
    ++started;
  }
  void onClipStopped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onClipLooped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onBufferUnderrun(TransportPosition) override {
    ++underruns;
  }
  int started = 0;
  int underruns = 0;
};

class ClipRegistrationIsolationTest : public ::testing::Test {
protected:
  void SetUp() override {
    g_gate.reset();
    audio_io::setAudioDecoderOverrideForTesting(&kGatedEntry);
    gatedPath_ = (dir_.path() / "gated.wav").string();
    std::ofstream(gatedPath_, std::ios::binary).write(kGateMagic, sizeof(kGateMagic));
    tonePath_ = WriteSinePcm16Wav(dir_ / "tone.wav", kRate, 2, kRate, 440.0f, 0.5f);

    TransportConfig config;
    config.sampleRate = kRate;
    config.outputChannels = 2;
    config.maxBlockFrames = kBlock;
    transport_ = std::make_unique<TransportController>(&session_, config);
    transport_->setCallback(&callback_);
  }
  void TearDown() override {
    g_gate.release();
    transport_.reset();
    audio_io::setAudioDecoderOverrideForTesting(nullptr);
  }

  // Renders one block and returns its peak.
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

  // Runs one control call on its own thread and requires it to return promptly. A call that waits
  // for the gate is released and joined, so a failure does not hang the suite.
  template <typename Call> SessionGraphError promptly(Call&& call) {
    auto result = std::async(std::launch::async, std::forward<Call>(call));
    const bool returned = result.wait_for(kPromptly) == std::future_status::ready;
    EXPECT_TRUE(returned) << "the call waited for file work on another clip";
    if (!returned) {
      g_gate.release();
    }
    return result.get();
  }

  UniqueTempDir dir_{"clip_registration_isolation"};
  std::string gatedPath_;
  std::string tonePath_;
  core::SessionGraph session_;
  UnderrunCounter callback_;
  std::unique_ptr<TransportController> transport_;
  std::array<float, kBlock> left_{};
  std::array<float, kBlock> right_{};
};

TEST_F(ClipRegistrationIsolationTest, ReadyClipStartsWhileAnotherOpenIsBlocked) {
  ASSERT_EQ(transport_->registerClipAudio(1, tonePath_), SessionGraphError::OK);
  ASSERT_EQ(transport_->prepareClipAudio(1), SessionGraphError::OK);

  auto blocked = std::async(std::launch::async,
                            [&]() { return transport_->registerClipAudio(2, gatedPath_); });
  ASSERT_TRUE(g_gate.waitUntilEntered());
  EXPECT_EQ(promptly([&]() { return transport_->startClip(1); }), SessionGraphError::OK);
  EXPECT_GT(render(), 0.01f);
  EXPECT_EQ(blocked.wait_for(0s), std::future_status::timeout);
  g_gate.release();
  EXPECT_EQ(blocked.get(), SessionGraphError::OK);
}

TEST_F(ClipRegistrationIsolationTest, ReadyClipStartsWhileAnotherPreparationIsBlocked) {
  ASSERT_EQ(transport_->registerClipAudio(1, tonePath_), SessionGraphError::OK);
  ASSERT_EQ(transport_->prepareClipAudio(1), SessionGraphError::OK);
  ClipPreparationTicket ticket;
  ASSERT_EQ(transport_->beginClipPreparation(2, ticket), SessionGraphError::OK);

  std::shared_ptr<PreparedClipMedia> prepared;
  auto blocked = std::async(std::launch::async, [&]() {
    return transport_->prepareClipMedia(ticket, gatedPath_, nullptr, prepared);
  });
  ASSERT_TRUE(g_gate.waitUntilEntered());
  EXPECT_EQ(promptly([&]() { return transport_->startClip(1); }), SessionGraphError::OK);
  EXPECT_GT(render(), 0.01f);
  EXPECT_EQ(blocked.wait_for(0s), std::future_status::timeout);
  g_gate.release();
  ASSERT_EQ(blocked.get(), SessionGraphError::OK);
  EXPECT_EQ(transport_->commitPreparedClip(prepared), SessionGraphError::OK);
}

TEST_F(ClipRegistrationIsolationTest, SecondRegistrationProceedsWhileAnOpenIsBlocked) {
  auto blocked = std::async(std::launch::async,
                            [&]() { return transport_->registerClipAudio(1, gatedPath_); });
  ASSERT_TRUE(g_gate.waitUntilEntered());
  EXPECT_EQ(promptly([&]() { return transport_->registerClipAudio(2, tonePath_); }),
            SessionGraphError::OK);
  // The handle whose open is in progress is not registered yet.
  EXPECT_FALSE(transport_->getClipMetadata(1).has_value());
  g_gate.release();
  EXPECT_EQ(blocked.get(), SessionGraphError::OK);
  EXPECT_TRUE(transport_->getClipMetadata(1).has_value());
}

TEST_F(ClipRegistrationIsolationTest, TwoOpensOfOneHandleRegisterItOnce) {
  auto blocked = std::async(std::launch::async,
                            [&]() { return transport_->registerClipAudio(1, gatedPath_); });
  ASSERT_TRUE(g_gate.waitUntilEntered());
  ClipMetadata metadata;
  metadata.gainDb = -3.0f;
  metadata.sourceLayout = ChannelLayout::Stereo;
  metadata.speakerPatchSize = 2;
  metadata.speakerPatch[0] = Speaker::L;
  metadata.speakerPatch[1] = Speaker::R;
  EXPECT_EQ(
      promptly([&]() { return transport_->registerClipAudioWithMetadata(1, tonePath_, metadata); }),
      SessionGraphError::OK);
  g_gate.release();
  EXPECT_EQ(blocked.get(), SessionGraphError::NotReady);
  ASSERT_TRUE(transport_->getClipMetadata(1).has_value());
  EXPECT_EQ(transport_->getClipMetadata(1)->gainDb, -3.0f);
}

TEST_F(ClipRegistrationIsolationTest, RegistrationOpensAndHashesOnce) {
  const std::string converted = WriteSinePcm16Wav(dir_ / "44k.wav", 44100, 2, 44100, 440.0f, 0.5f);
  ClipHandle handle = 1;
  for (const std::string& path : {tonePath_, converted}) {
    const auto before = audio_io::readerOpenCountsForTesting();
    ASSERT_EQ(transport_->registerClipAudio(handle, path), SessionGraphError::OK);
    const auto after = audio_io::readerOpenCountsForTesting();
    EXPECT_EQ(after.opens - before.opens, 1u) << path;
    EXPECT_EQ(after.hashes - before.hashes, 1u) << path;
    // The converted file is still presented at the engine rate.
    EXPECT_EQ(transport_->getClipMetadata(handle)->trimOutSamples, kRate) << path;
    ++handle;
  }
}

TEST_F(ClipRegistrationIsolationTest, PreparedMediaOpensAndHashesOnce) {
  const std::string converted = WriteSinePcm16Wav(dir_ / "44k.wav", 44100, 2, 44100, 440.0f, 0.5f);
  ClipPreparationTicket ticket;
  ASSERT_EQ(transport_->beginClipPreparation(1, ticket), SessionGraphError::OK);
  const auto before = audio_io::readerOpenCountsForTesting();
  std::shared_ptr<PreparedClipMedia> prepared;
  ASSERT_EQ(transport_->prepareClipMedia(ticket, converted, nullptr, prepared),
            SessionGraphError::OK);
  const auto opened = audio_io::readerOpenCountsForTesting();
  EXPECT_EQ(opened.opens - before.opens, 1u);
  EXPECT_EQ(opened.hashes - before.hashes, 1u);

  // Commit and start do no file work: the file can be gone.
  std::filesystem::remove(converted);
  ASSERT_EQ(transport_->commitPreparedClip(prepared), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  EXPECT_EQ(audio_io::readerOpenCountsForTesting().opens, opened.opens);
  EXPECT_GT(render(), 0.01f);
}

TEST_F(ClipRegistrationIsolationTest, PreparedStreamingClipStartsWithoutAnUnderrun) {
  transport_->setPreparedSourceMaxFrames(kRate);
  const std::string bed = WriteSinePcm16Wav(dir_ / "bed.wav", kRate, 2, kRate * 8, 440.0f, 0.5f);
  ClipMetadata metadata;
  metadata.trimInSamples = kRate * 3;
  metadata.loopEnabled = true;
  metadata.sourceLayout = ChannelLayout::Stereo;
  metadata.speakerPatchSize = 2;
  metadata.speakerPatch[0] = Speaker::L;
  metadata.speakerPatch[1] = Speaker::R;
  ClipPreparationTicket ticket;
  ASSERT_EQ(transport_->beginClipPreparation(1, ticket), SessionGraphError::OK);
  std::shared_ptr<PreparedClipMedia> prepared;
  ASSERT_EQ(transport_->prepareClipMedia(ticket, bed, &metadata, prepared), SessionGraphError::OK);
  ASSERT_EQ(transport_->commitPreparedClip(prepared), SessionGraphError::OK);
  EXPECT_EQ(transport_->getClipMetadata(1)->trimInSamples, metadata.trimInSamples);
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  EXPECT_GT(render(), 0.01f);
  EXPECT_EQ(callback_.started, 1);
  EXPECT_EQ(callback_.underruns, 0);
}

TEST_F(ClipRegistrationIsolationTest, CommitAfterTheHandleChangedIsRefused) {
  const auto prepare = [&](const ClipPreparationTicket& ticket) {
    std::shared_ptr<PreparedClipMedia> prepared;
    EXPECT_EQ(transport_->prepareClipMedia(ticket, tonePath_, nullptr, prepared),
              SessionGraphError::OK);
    return prepared;
  };

  // Unregistering makes the ticket stale even when the handle was never registered.
  ClipPreparationTicket unregistered;
  ASSERT_EQ(transport_->beginClipPreparation(1, unregistered), SessionGraphError::OK);
  const auto afterUnregister = prepare(unregistered);
  ASSERT_EQ(transport_->unregisterClipAudio(1), SessionGraphError::OK);
  EXPECT_EQ(transport_->commitPreparedClip(afterUnregister),
            SessionGraphError::PreparationSuperseded);
  EXPECT_FALSE(transport_->getClipMetadata(1).has_value());

  // A newer ticket is the only valid one.
  ClipPreparationTicket older;
  ClipPreparationTicket newer;
  ASSERT_EQ(transport_->beginClipPreparation(1, older), SessionGraphError::OK);
  const auto replaced = prepare(older);
  ASSERT_EQ(transport_->beginClipPreparation(1, newer), SessionGraphError::OK);
  const auto current = prepare(newer);
  EXPECT_EQ(transport_->commitPreparedClip(replaced), SessionGraphError::PreparationSuperseded);
  EXPECT_FALSE(transport_->getClipMetadata(1).has_value());
  const auto before = audio_io::readerOpenCountsForTesting();
  std::shared_ptr<PreparedClipMedia> late;
  EXPECT_EQ(transport_->prepareClipMedia(older, tonePath_, nullptr, late),
            SessionGraphError::PreparationSuperseded);
  EXPECT_EQ(audio_io::readerOpenCountsForTesting().opens, before.opens);

  // A direct registration wins over a preparation in progress and keeps its own settings.
  ASSERT_EQ(transport_->registerClipAudio(1, tonePath_), SessionGraphError::OK);
  ASSERT_EQ(transport_->updateClipGain(1, -6.0f), SessionGraphError::OK);
  EXPECT_EQ(transport_->commitPreparedClip(current), SessionGraphError::PreparationSuperseded);
  EXPECT_EQ(transport_->getClipMetadata(1)->gainDb, -6.0f);
  ClipPreparationTicket refused;
  EXPECT_EQ(transport_->beginClipPreparation(1, refused), SessionGraphError::NotReady);

  // A current ticket commits once and the clip starts.
  render(); // consume the gain update
  ASSERT_EQ(transport_->unregisterClipAudio(1), SessionGraphError::OK);
  ClipPreparationTicket ticket;
  ASSERT_EQ(transport_->beginClipPreparation(1, ticket), SessionGraphError::OK);
  const auto prepared = prepare(ticket);
  EXPECT_EQ(transport_->commitPreparedClip(prepared), SessionGraphError::OK);
  EXPECT_EQ(transport_->commitPreparedClip(prepared), SessionGraphError::InvalidParameter);
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  EXPECT_GT(render(), 0.01f);
  EXPECT_EQ(callback_.underruns, 0);
}

TEST_F(ClipRegistrationIsolationTest, PreparationRefusesBadArguments) {
  ClipPreparationTicket ticket;
  EXPECT_EQ(transport_->beginClipPreparation(0, ticket), SessionGraphError::InvalidHandle);
  std::shared_ptr<PreparedClipMedia> prepared;
  EXPECT_EQ(transport_->prepareClipMedia(ticket, tonePath_, nullptr, prepared),
            SessionGraphError::InvalidHandle);
  ASSERT_EQ(transport_->beginClipPreparation(1, ticket), SessionGraphError::OK);
  EXPECT_EQ(transport_->prepareClipMedia(ticket, "", nullptr, prepared),
            SessionGraphError::InvalidParameter);
  ClipMetadata outside;
  outside.trimInSamples = kRate * 2;
  EXPECT_EQ(transport_->prepareClipMedia(ticket, tonePath_, &outside, prepared),
            SessionGraphError::InvalidClipTrimPoints);
  EXPECT_EQ(prepared, nullptr);
  EXPECT_EQ(transport_->commitPreparedClip(nullptr), SessionGraphError::InvalidParameter);

  // Media belongs to the controller that prepared it.
  ASSERT_EQ(transport_->prepareClipMedia(ticket, tonePath_, nullptr, prepared),
            SessionGraphError::OK);
  TransportController other(&session_, TransportConfig{});
  ClipPreparationTicket otherTicket;
  ASSERT_EQ(other.beginClipPreparation(1, otherTicket), SessionGraphError::OK);
  EXPECT_EQ(other.commitPreparedClip(prepared), SessionGraphError::InvalidParameter);
  EXPECT_EQ(transport_->commitPreparedClip(prepared), SessionGraphError::OK);
}

} // namespace
