// SPDX-License-Identifier: MIT
// A lossy file (MP3) registered with registerClipAudio renders identically through the prepared
// source and the streaming source, and at every block size (R14).

#include "../support/audio_fixtures.hpp"
#include "../support/transport_controller_test_access.hpp"
#include "../support/unique_temp_dir.hpp"

#include "transport/transport_controller.h"

#include <orpheus/audio_file_reader.h>
#include <orpheus/clip_source.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

namespace orpheus {

class StreamingClipSourceTestAccess {
public:
  static bool pageResident(StreamingClipSource& source, int64_t start) {
    for (size_t index = 0; index < StreamingClipSource::kNumPages; ++index) {
      if (source.m_pages[index].start.load(std::memory_order_acquire) == start) {
        return true;
      }
    }
    return false;
  }
};

} // namespace orpheus

namespace {

using namespace orpheus;

constexpr uint32_t kRate = 44100;
constexpr uint16_t kChannels = 2;

class UnderrunCounter final : public ITransportCallback {
public:
  std::atomic<int> underruns{0};
  void onClipStarted(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onClipStopped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onClipLooped(ClipHandle, StartRequestTag, uint32_t, TransportPosition) override {}
  void onBufferUnderrun(TransportPosition) override {
    underruns.fetch_add(1, std::memory_order_relaxed);
  }
  void onClassifiedUnderrun(const TransportUnderrun&) override {}
  void onClipSeeked(ClipHandle, TransportPosition) override {}
};

class StreamingLossyTest : public ::testing::Test {
protected:
  void SetUp() override {
    // Six copies of the 128 kbps fixture's audio frames, with its Xing/Info frame dropped: about
    // 6.3 seconds, so four to five 65 536-frame streaming pages.
    const auto fixture = orpheus::tests::support::MaterializeAudioFixture(
        "mp3_cbr128_stereo_44100.mp3", dir_.path());
    const auto bytes = orpheus::tests::support::ReadFileBytes(fixture);
    // The tag frame of a 128 kbps 44.1 kHz stream is 417 or 418 bytes; the audio frames follow.
    const size_t tag_bytes = (bytes[2] & 0x02) != 0 ? 418 : 417;
    std::vector<std::uint8_t> longer;
    for (int copy = 0; copy < 6; ++copy) {
      longer.insert(longer.end(), bytes.begin() + static_cast<std::ptrdiff_t>(tag_bytes),
                    bytes.end());
    }
    path_ = (dir_.path() / "longer.mp3").string();
    orpheus::tests::support::WriteFileBytes(path_, longer);

    // The reference: the SDK reader's own sequential decode.
    auto reader = createAudioFileReader();
    const auto opened = reader->open(path_);
    ASSERT_TRUE(opened.isOk()) << opened.errorMessage;
    ASSERT_EQ(opened.value.num_channels, kChannels);
    frames_ = opened.value.duration_samples;
    reference_.assign(static_cast<size_t>(frames_) * kChannels, 0.0f);
    size_t done = 0;
    while (done < static_cast<size_t>(frames_)) {
      const auto read = reader->readSamples(reference_.data() + done * kChannels, 4096);
      ASSERT_TRUE(read.isOk());
      ASSERT_GT(read.value, 0u);
      done += read.value;
    }
  }

  // Renders the whole clip through the transport and returns the interleaved output.
  // `preparedMaxFrames` below the clip length selects the streaming source.
  std::vector<float> render(uint32_t block, int64_t preparedMaxFrames, bool& streaming) {
    TransportConfig config{.sampleRate = kRate,
                           .outputChannels = kChannels,
                           .maxBlockFrames = block,
                           .maxActiveVoices = 8,
                           .numGroups = 1,
                           .maxSourceChannels = kChannels,
                           .sourceChannelPolicy = SourceChannelPolicy::Discrete};
    TransportController transport(nullptr, config);
    UnderrunCounter callback;
    transport.setCallback(&callback);
    transport.setPreparedSourceMaxFrames(preparedMaxFrames);
    EXPECT_EQ(transport.registerClipAudio(1, path_), SessionGraphError::OK);
    EXPECT_EQ(transport.prepareClipAudio(1), SessionGraphError::OK);
    const auto source = TransportControllerTestAccess::source(transport, 1);
    streaming = source != nullptr;
    EXPECT_EQ(transport.startClip(1), SessionGraphError::OK);

    std::vector<float> output(static_cast<size_t>(frames_) * kChannels, 0.0f);
    std::vector<float> left(block);
    std::vector<float> right(block);
    float* buffers[] = {left.data(), right.data()};
    for (int64_t position = 0; position < frames_; position += block) {
      if (source != nullptr) {
        // Offline render: hold the block until the pages it reads are resident.
        const int64_t last = std::min<int64_t>(position + block, frames_) - 1;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        const int64_t page = static_cast<int64_t>(StreamingClipSource::kPageFrames);
        while ((!StreamingClipSourceTestAccess::pageResident(*source, position / page * page) ||
                !StreamingClipSourceTestAccess::pageResident(*source, last / page * page)) &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      std::fill(left.begin(), left.end(), 0.0f);
      std::fill(right.begin(), right.end(), 0.0f);
      transport.processAudio(buffers, kChannels, block);
      transport.processCallbacks();
      const size_t count = static_cast<size_t>(std::min<int64_t>(block, frames_ - position));
      for (size_t i = 0; i < count; ++i) {
        output[(static_cast<size_t>(position) + i) * kChannels] = left[i];
        output[(static_cast<size_t>(position) + i) * kChannels + 1] = right[i];
      }
    }
    EXPECT_EQ(callback.underruns.load(), 0);
    return output;
  }

  orpheus::tests::support::UniqueTempDir dir_{"streaming_lossy"};
  std::string path_;
  int64_t frames_ = 0;
  std::vector<float> reference_;
};

TEST_F(StreamingLossyTest, PreparedAndStreamingRenderTheSameAtEveryBlockSize) {
  ASSERT_GT(frames_, 2 * static_cast<int64_t>(StreamingClipSource::kPageFrames));
  for (const uint32_t block : {256u, 512u, 1024u, 2048u}) {
    SCOPED_TRACE("block " + std::to_string(block));
    bool prepared_streams = true;
    bool streaming_streams = false;
    const auto prepared = render(block, frames_ + 1, prepared_streams);
    const auto streamed = render(block, 1, streaming_streams);
    EXPECT_FALSE(prepared_streams);
    EXPECT_TRUE(streaming_streams);
    ASSERT_EQ(prepared.size(), reference_.size());
    ASSERT_EQ(streamed.size(), reference_.size());
    EXPECT_EQ(std::memcmp(prepared.data(), reference_.data(), reference_.size() * sizeof(float)),
              0);
    EXPECT_EQ(std::memcmp(streamed.data(), reference_.data(), reference_.size() * sizeof(float)),
              0);
  }
}

} // namespace
