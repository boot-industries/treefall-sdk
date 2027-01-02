// SPDX-License-Identifier: MIT
// A file read that does not return delays only its own clip: the other streams keep playing,
// control calls come back in bounded time, and so does shutdown.

#include "../support/transport_controller_test_access.hpp"
#include "../support/unique_temp_dir.hpp"
#include "../support/wav_write.hpp"

#include <orpheus/session_graph.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace {

using namespace orpheus;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kRate = 48000;
constexpr size_t kBlock = 512;
constexpr int64_t kPage = static_cast<int64_t>(StreamingClipSource::kPageFrames);
constexpr int64_t kLongClip = 64 * kPage;

/// Once armed, holds every read of one clip until released. Slowed, lets each read through late.
class ReadGate {
public:
  void slow(std::chrono::milliseconds delay) {
    std::lock_guard<std::mutex> lock(mutex_);
    delay_ = delay;
  }
  void arm() {
    std::lock_guard<std::mutex> lock(mutex_);
    armed_ = true;
  }
  void release() {
    std::lock_guard<std::mutex> lock(mutex_);
    armed_ = false;
    changed_.notify_all();
  }
  void pass() {
    std::unique_lock<std::mutex> lock(mutex_);
    blocked_ = armed_;
    changed_.notify_all();
    changed_.wait(lock, [this]() { return !armed_; });
    blocked_ = false;
    const auto delay = delay_;
    lock.unlock();
    std::this_thread::sleep_for(delay);
  }
  bool blocked() {
    std::lock_guard<std::mutex> lock(mutex_);
    return blocked_;
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool armed_ = false;
  bool blocked_ = false;
  std::chrono::milliseconds delay_{0};
};

/// A mono clip of one constant level whose reads pass the gate first.
class GatedReader final : public IAudioFileReader {
public:
  explicit GatedReader(std::shared_ptr<ReadGate> gate) : gate_(std::move(gate)) {}

  static AudioFileMetadata metadata() {
    AudioFileMetadata metadata{};
    metadata.format = AudioFileFormat::WAV;
    metadata.sample_rate = kRate;
    metadata.num_channels = 1;
    metadata.duration_samples = kLongClip;
    metadata.bit_depth = 16;
    return metadata;
  }
  Result<AudioFileMetadata> open(const std::string&) override {
    Result<AudioFileMetadata> result;
    result.value = metadata();
    return result;
  }
  Result<size_t> readSamples(float* buffer, size_t frames) override {
    gate_->pass();
    Result<size_t> result;
    result.value =
        std::min(frames, static_cast<size_t>(std::max<int64_t>(0, kLongClip - position_)));
    std::fill_n(buffer, result.value, 0.05f);
    position_ += static_cast<int64_t>(result.value);
    return result;
  }
  SessionGraphError seek(int64_t position) override {
    position_ = std::clamp<int64_t>(position, 0, kLongClip);
    return SessionGraphError::OK;
  }
  void close() override {}
  int64_t getCurrentPosition() const override {
    return position_;
  }
  bool isOpen() const override {
    return true;
  }

private:
  std::shared_ptr<ReadGate> gate_;
  int64_t position_ = 0;
};

class UnderrunLog final : public ITransportCallback {
public:
  void onClipStarted(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onClipStopped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onClipLooped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onBufferUnderrun(TransportPosition) override {}
  void onClassifiedUnderrun(const TransportUnderrun& underrun) override {
    ++counts[underrun.handle];
  }
  std::map<ClipHandle, uint64_t> counts;
};

class StreamWorkerIsolationTest : public ::testing::Test {
protected:
  void SetUp() override {
    path_ = orpheus::tests::support::WriteSilentPcm16Wav(dir_ / "clip.wav", kRate, 1, 64);
    TransportConfig config;
    config.sampleRate = kRate;
    config.outputChannels = 2;
    config.maxBlockFrames = kBlock;
    transport_ = std::make_unique<TransportController>(&session_, config);
    transport_->setPreparedSourceMaxFrames(kRate);
    transport_->setCallback(&underruns_);
  }
  void TearDown() override {
    for (auto& [handle, gate] : gates_) {
      gate->release();
    }
    transport_.reset();
  }

  // Registers a long streaming clip whose reads pass its own gate. Returns its reader's lifetime.
  std::weak_ptr<IAudioFileReader> addStream(ClipHandle handle, double playbackRate = 1.0) {
    EXPECT_EQ(transport_->registerClipAudio(handle, path_), SessionGraphError::OK);
    gates_[handle] = std::make_shared<ReadGate>();
    std::shared_ptr<IAudioFileReader> reader = std::make_shared<GatedReader>(gates_[handle]);
    std::weak_ptr<IAudioFileReader> lifetime = reader;
    TransportControllerTestAccess::replaceUnpreparedReader(*transport_, handle, std::move(reader),
                                                           GatedReader::metadata());
    auto metadata = transport_->getClipMetadata(handle);
    metadata->playbackRate = playbackRate;
    EXPECT_EQ(transport_->updateClipMetadata(handle, *metadata), SessionGraphError::OK);
    render(); // consume the update
    return lifetime;
  }

  void render() {
    std::array<float*, 2> outputs{left_.data(), right_.data()};
    transport_->processAudio(outputs.data(), outputs.size(), kBlock);
    transport_->processCallbacks();
  }

  // Renders at the block rate for `duration` of audio.
  void play(std::chrono::milliseconds duration) {
    const auto start = Clock::now();
    const size_t blocks = static_cast<size_t>(duration.count()) * kRate / 1000 / kBlock;
    for (size_t block = 0; block < blocks; ++block) {
      render();
      std::this_thread::sleep_until(
          start + std::chrono::microseconds((block + 1) * kBlock * 1'000'000 / kRate));
    }
  }

  // Plays until the worker is stuck inside a look-ahead read of the clip.
  void playUntilStalled(ClipHandle handle) {
    gates_[handle]->arm();
    for (int attempt = 0; attempt < 200 && !gates_[handle]->blocked(); ++attempt) {
      play(50ms);
    }
    ASSERT_TRUE(gates_[handle]->blocked());
  }

  static std::chrono::milliseconds elapsedSince(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
  }

  orpheus::tests::support::UniqueTempDir dir_{"stream_worker_isolation"};
  std::string path_;
  core::SessionGraph session_;
  UnderrunLog underruns_;
  std::map<ClipHandle, std::shared_ptr<ReadGate>> gates_;
  std::unique_ptr<TransportController> transport_;
  std::array<float, kBlock> left_{};
  std::array<float, kBlock> right_{};
};

TEST_F(StreamWorkerIsolationTest, StalledReadDoesNotStarveOtherStreams) {
  constexpr ClipHandle kStalled = 9;
  // At twice the speed the healthy clips outrun everything cached when the stall begins, so they
  // depend on the worker during the run.
  for (ClipHandle handle = 1; handle < kStalled; ++handle) {
    addStream(handle, 2.0);
  }
  addStream(kStalled, 4.0);
  for (ClipHandle handle = 1; handle <= kStalled; ++handle) {
    ASSERT_EQ(transport_->prepareClipAudio(handle), SessionGraphError::OK);
    ASSERT_EQ(transport_->startClip(handle), SessionGraphError::OK);
  }
  render();
  gates_[kStalled]->arm();
  play(5s);

  EXPECT_TRUE(gates_[kStalled]->blocked());
  for (ClipHandle handle = 1; handle < kStalled; ++handle) {
    EXPECT_EQ(underruns_.counts[handle], 0u) << "clip " << handle;
  }
  EXPECT_GE(underruns_.counts[kStalled], 1u);
  auto snapshot = std::make_unique<RealtimeTelemetrySnapshot>();
  while (transport_->getRealtimeTelemetry()->tryRead(*snapshot)) {
  }
  render();
  ASSERT_TRUE(transport_->getRealtimeTelemetry()->tryRead(*snapshot));
  EXPECT_EQ(snapshot->diagnostics.underrun_count, underruns_.counts[kStalled]);
}

TEST_F(StreamWorkerIsolationTest, ThreeStalledReadsAreSetAside) {
  for (ClipHandle handle = 1; handle <= 3; ++handle) {
    addStream(handle, 4.0);
    ASSERT_EQ(transport_->startClip(handle), SessionGraphError::OK);
  }
  for (ClipHandle handle = 1; handle <= 3; ++handle) {
    playUntilStalled(handle);
  }
  addStream(4);
  // Not prepared: the start needs the worker to read the clip's first page.
  const auto start = Clock::now();
  EXPECT_EQ(transport_->startClip(4), SessionGraphError::OK);
  EXPECT_LT(elapsedSince(start), 1s);
}

TEST_F(StreamWorkerIsolationTest, ControlCallOnAStalledClipReturnsInBoundedTime) {
  // The read that stalls is the seek's own first page, or a look-ahead page already in progress.
  for (const bool lookAhead : {false, true}) {
    SCOPED_TRACE(lookAhead);
    const ClipHandle stalled = lookAhead ? 3 : 1;
    const ClipHandle other = stalled + 1;
    addStream(stalled, 4.0);
    addStream(other);
    ASSERT_EQ(transport_->prepareClipAudio(stalled), SessionGraphError::OK);
    ASSERT_EQ(transport_->startClip(stalled), SessionGraphError::OK);
    render();
    if (lookAhead) {
      playUntilStalled(stalled);
    } else {
      gates_[stalled]->arm();
    }

    const auto seekStart = Clock::now();
    auto seek =
        std::async(std::launch::async, [&]() { return transport_->seekClip(stalled, 40 * kPage); });
    while (!gates_[stalled]->blocked() && elapsedSince(seekStart) < 1s) {
      std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(gates_[stalled]->blocked());
    const auto startStart = Clock::now();
    EXPECT_EQ(transport_->startClip(other), SessionGraphError::OK);
    EXPECT_LT(elapsedSince(startStart), 1s);
    EXPECT_EQ(seek.wait_for(0s), std::future_status::timeout) << "the start did not overlap";
    EXPECT_EQ(seek.get(), SessionGraphError::NotReady);
    EXPECT_LT(elapsedSince(seekStart), 3s);

    // Until the read returns, further calls on the clip are refused at once.
    const auto repeatStart = Clock::now();
    EXPECT_EQ(transport_->seekClip(stalled, 40 * kPage), SessionGraphError::NotReady);
    EXPECT_LT(elapsedSince(repeatStart), 500ms);

    // A clip can be stopped and released while its read is still stalled.
    ASSERT_EQ(transport_->stopClip(stalled), SessionGraphError::OK);
    for (int block = 0; block < 20 && transport_->isClipPlaying(stalled); ++block) {
      render();
    }
    ASSERT_FALSE(transport_->isClipPlaying(stalled));
    const auto releaseStart = Clock::now();
    EXPECT_EQ(transport_->unregisterClipAudio(stalled), SessionGraphError::OK);
    EXPECT_LT(elapsedSince(releaseStart), 3s);
  }
}

TEST_F(StreamWorkerIsolationTest, SlowReadsThatReturnAreWaitedFor) {
  addStream(1);
  ASSERT_EQ(transport_->prepareClipAudio(1), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  render();
  gates_[1]->slow(1300ms);
  // The first render window spans two pages, so the seek needs two reads: longer together than the
  // bound on one stuck read.
  const auto start = Clock::now();
  EXPECT_EQ(transport_->seekClip(1, 40 * kPage - 100), SessionGraphError::OK);
  EXPECT_GT(elapsedSince(start), 2500ms);
  gates_[1]->slow(0ms);
  underruns_.counts.clear();
  render();
  EXPECT_EQ(underruns_.counts[1], 0u);
}

TEST_F(StreamWorkerIsolationTest, ClipRecoversWhenTheStalledReadReturns) {
  addStream(1, 4.0);
  ASSERT_EQ(transport_->prepareClipAudio(1), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  render();
  gates_[1]->arm();
  ASSERT_EQ(transport_->seekClip(1, 40 * kPage), SessionGraphError::NotReady);
  gates_[1]->release();

  SessionGraphError result = SessionGraphError::NotReady;
  const auto start = Clock::now();
  while (result != SessionGraphError::OK && elapsedSince(start) < 5s) {
    result = transport_->seekClip(1, 40 * kPage);
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_EQ(result, SessionGraphError::OK);
  underruns_.counts.clear();
  play(500ms);
  EXPECT_EQ(underruns_.counts[1], 0u);
  EXPECT_GE(transport_->getClipPosition(1), 40 * kPage);
}

TEST_F(StreamWorkerIsolationTest, ShutdownIsBoundedWhileAReadIsStalled) {
  const auto reader = addStream(1, 4.0);
  ASSERT_EQ(transport_->prepareClipAudio(1), SessionGraphError::OK);
  ASSERT_EQ(transport_->startClip(1), SessionGraphError::OK);
  playUntilStalled(1);

  const auto shutdownStart = Clock::now();
  transport_.reset();
  EXPECT_LT(elapsedSince(shutdownStart), 2s);
  EXPECT_FALSE(reader.expired()) << "the read in progress keeps its reader alive";

  gates_[1]->release();
  const auto releaseStart = Clock::now();
  while (!reader.expired() && elapsedSince(releaseStart) < 5s) {
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_TRUE(reader.expired());
}

} // namespace
