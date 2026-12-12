// SPDX-License-Identifier: MIT
// Installed scheduled starts: startClipAfter, startClipAt, scheduleTransition and
// cancelScheduledStart through the public headers and targets.
#include <treefall/audio_file_writer.h>
#include <treefall/transport_controller.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <vector>

namespace {

constexpr uint32_t kRate = 48000;
constexpr size_t kBlock = 256;

struct Recorder final : treefall::ITransportCallback {
  void onClipStarted(treefall::ClipHandle, treefall::StartRequestTag tag, uint32_t voiceId,
                     treefall::TransportPosition position) override {
    starts[tag] = position.samples;
    voices[tag] = voiceId;
  }
  void onClipStopped(treefall::ClipHandle, treefall::StartRequestTag, uint32_t,
                     treefall::TransportPosition) override {}
  void onClipLooped(treefall::ClipHandle, treefall::StartRequestTag, uint32_t,
                    treefall::TransportPosition) override {}
  void onBufferUnderrun(treefall::TransportPosition) override {}
  void onScheduledStartDropped(treefall::ClipHandle, treefall::StartRequestTag tag,
                               treefall::StartSettlementOutcome outcome,
                               treefall::TransportPosition) override {
    dropped[tag] = outcome;
  }
  std::map<treefall::StartRequestTag, int64_t> starts;
  std::map<treefall::StartRequestTag, uint32_t> voices;
  std::map<treefall::StartRequestTag, treefall::StartSettlementOutcome> dropped;
};

bool writeSource(const std::string& path, size_t frames) {
  auto writer = treefall::createAudioFileWriter();
  treefall::AudioFileWriterConfig config;
  config.format = treefall::AudioFileFormat::WAV;
  config.sample_rate = kRate;
  config.num_channels = 1;
  config.sample_format = treefall::AudioSampleFormat::Float32;
  if (!writer || writer->open(path, config) != treefall::SessionGraphError::OK)
    return false;
  const std::vector<float> samples(frames, 0.25f);
  const auto written = writer->writeSamples(samples.data(), frames);
  return written.isOk() && written.value == frames &&
         writer->close() == treefall::SessionGraphError::OK;
}

} // namespace

int main() {
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("treefall-scheduled-start-" +
       std::to_string(std::filesystem::file_time_type::clock::now().time_since_epoch().count()));
  std::error_code ignored;
  std::filesystem::create_directories(directory, ignored);
  const std::string first = (directory / "first.wav").string();
  const std::string second = (directory / "second.wav").string();
  if (!writeSource(first, 1000) || !writeSource(second, 20000))
    return 1;

  auto transport = treefall::createTransportController(nullptr, treefall::TransportConfig{});
  if (!transport)
    return 2;
  Recorder recorder;
  transport->setCallback(&recorder);
  if (transport->registerClipAudio(1, first) != treefall::SessionGraphError::OK ||
      transport->registerClipAudio(2, second) != treefall::SessionGraphError::OK)
    return 3;

  std::array<float, kBlock> left{}, right{};
  float* outputs[]{left.data(), right.data()};
  const auto render = [&](size_t blocks) {
    for (size_t block = 0; block < blocks; ++block) {
      transport->processAudio(outputs, 2, kBlock);
      transport->processCallbacks();
    }
  };

  // Clip 2 follows clip 1 at the sample where clip 1's 1000 frames end, inside a block.
  if (transport->startClip(1, 1) != treefall::SessionGraphError::OK ||
      transport->startClipAfter(2, 1, 2) != treefall::SessionGraphError::OK)
    return 4;
  render(8);
  if (recorder.starts.count(1) == 0 || recorder.starts[1] != 0 || recorder.starts.count(2) == 0 ||
      recorder.starts[2] != 1000)
    return 5;

  // A start at an absolute sample, then a crossfade from it into clip 1.
  if (transport->startClipAt(1, 3000, 3) != treefall::SessionGraphError::OK)
    return 6;
  render(8);
  if (recorder.starts[3] != 3000)
    return 7;
  treefall::ScheduledTransition transition;
  transition.outgoingHandle = 2;
  transition.outgoingVoiceId = recorder.voices[2];
  transition.incomingHandle = 1;
  transition.atTransportSample = 4200;
  transition.durationSamples = 480;
  if (transport->scheduleTransition(transition, 4) != treefall::SessionGraphError::OK)
    return 8;
  render(4);
  if (recorder.starts[4] != 4200)
    return 9;

  // Cancellation settles, and a settled tag is no longer pending.
  if (transport->startClipAt(2, 100000, 5) != treefall::SessionGraphError::OK ||
      transport->cancelScheduledStart(5) != treefall::SessionGraphError::OK)
    return 10;
  render(1);
  if (recorder.dropped[5] != treefall::StartSettlementOutcome::ScheduleCancelled ||
      transport->cancelScheduledStart(5) != treefall::SessionGraphError::InvalidParameter)
    return 11;
  const auto settlements = transport->getStartSettlementSnapshot();
  if (settlements.schemaVersion != treefall::kStartSettlementSnapshotSchemaVersion ||
      settlements.entries[settlements.entryCount - 1].requestTag != 5 ||
      settlements.entries[settlements.entryCount - 1].outcome !=
          treefall::StartSettlementOutcome::ScheduleCancelled)
    return 12;

  transport->setCallback(nullptr);
  transport.reset();
  std::filesystem::remove_all(directory, ignored);
  return 0;
}
