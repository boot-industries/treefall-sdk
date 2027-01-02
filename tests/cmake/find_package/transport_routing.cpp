// SPDX-License-Identifier: MIT
#include <orpheus/audio_driver_manager.h>
#include <orpheus/routing_matrix.h>
#include <orpheus/transport_controller.h>

#include "../../support/unique_temp_dir.hpp"
#include "../../support/wav_write.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <type_traits>
#include <vector>

static_assert(std::is_trivially_copyable_v<orpheus::TransportCallbackTelemetry>);
static_assert(std::is_standard_layout_v<orpheus::TransportCallbackTelemetry>);
static_assert(std::is_trivially_copyable_v<orpheus::ActiveVoiceSnapshot>);
static_assert(std::is_standard_layout_v<orpheus::ActiveVoiceSnapshot>);
static_assert(orpheus::kActiveVoiceSnapshotCapacity == 32);
static_assert(std::is_trivially_copyable_v<orpheus::RoutingGroupControlState>);
static_assert(std::is_standard_layout_v<orpheus::RoutingGroupControlState>);
static_assert(std::is_trivially_copyable_v<orpheus::RoutingControlSnapshot>);
static_assert(std::is_standard_layout_v<orpheus::RoutingControlSnapshot>);
static_assert(orpheus::kRoutingControlMaxGroups == 32);
static_assert(std::is_trivially_copyable_v<orpheus::AudioMeter>);
static_assert(std::is_standard_layout_v<orpheus::AudioMeter>);
static_assert(std::is_trivially_copyable_v<orpheus::GroupOutputMeterFrame>);
static_assert(std::is_standard_layout_v<orpheus::GroupOutputMeterFrame>);
static_assert(std::is_trivially_copyable_v<orpheus::GroupOutputMeterSnapshot>);
static_assert(std::is_standard_layout_v<orpheus::GroupOutputMeterSnapshot>);
static_assert(std::is_trivially_copyable_v<orpheus::RoutingMeterTelemetry>);
static_assert(std::is_standard_layout_v<orpheus::RoutingMeterTelemetry>);
static_assert(std::is_trivially_copyable_v<orpheus::RealtimeTelemetrySnapshot>);
static_assert(std::is_standard_layout_v<orpheus::RealtimeTelemetrySnapshot>);
static_assert(std::is_trivially_copyable_v<orpheus::ClipLevelTelemetry>);
static_assert(std::is_standard_layout_v<orpheus::ClipLevelTelemetry>);
static_assert(orpheus::kClipLevelMaxTargets == 8);
static_assert(static_cast<uint8_t>(orpheus::SessionGraphError::PreparationSuperseded) == 21);
static_assert(static_cast<uint8_t>(orpheus::SessionGraphError::CapacityExceeded) == 22);

namespace {

std::filesystem::path writeFixtureWav() {
  const auto path =
      orpheus::tests::support::UniqueTempPath("orpheus-find-package-transport", ".wav");
  orpheus::tests::support::WriteSilentPcm16Wav(path, 48000, 2, 128);
  return path;
}

// Prepares a clip off the control path, commits it, and reads its level from the telemetry.
bool preparedClipReportsItsLevel() {
  orpheus::TransportConfig config;
  config.sampleRate = 48000;
  config.outputChannels = 2;
  config.maxBlockFrames = 64;
  const auto transport = orpheus::createTransportController(nullptr, config);
  const auto wav = writeFixtureWav();
  constexpr orpheus::ClipHandle handle = 5;
  orpheus::ClipPreparationTicket ticket;
  std::shared_ptr<orpheus::PreparedClipMedia> prepared;
  const bool ready =
      transport->beginClipPreparation(handle, ticket) == orpheus::SessionGraphError::OK &&
      transport->prepareClipMedia(ticket, wav.string(), nullptr, prepared) ==
          orpheus::SessionGraphError::OK &&
      transport->commitPreparedClip(prepared) == orpheus::SessionGraphError::OK &&
      transport->setClipLevelTargets(&handle, 1) == orpheus::SessionGraphError::OK &&
      transport->startClip(handle) == orpheus::SessionGraphError::OK;
  std::error_code ignored;
  std::filesystem::remove(wav, ignored);
  if (!ready) {
    return false;
  }
  std::array<float, 64> left{};
  std::array<float, 64> right{};
  float* outputs[2] = {left.data(), right.data()};
  transport->processAudio(outputs, 2, left.size());
  const auto snapshot = std::make_unique<orpheus::RealtimeTelemetrySnapshot>();
  const orpheus::ClipLevelReading* reading = nullptr;
  return transport->getRealtimeTelemetry()->tryRead(*snapshot) &&
         orpheus::findClipLevel(snapshot->clip_levels, handle, &reading) ==
             orpheus::ClipLevelStatus::Measured &&
         reading != nullptr && reading->lane_count == 2 && reading->live_voice_count == 1;
}

} // namespace

int main() {
  auto routing = orpheus::createRoutingMatrix();
  orpheus::RoutingConfig config;
  config.num_channels = 1;
  config.num_groups = 1;
  config.num_outputs = 2;
  config.enable_metering = true;
  config.enable_clipping_protection = false;
  if (routing->initialize(config) != orpheus::SessionGraphError::OK) {
    return 1;
  }

  constexpr uint32_t frames = 4096;
  std::vector<float> input(frames, 0.5f);
  const float* inputs[1] = {input.data()};
  std::vector<float> left(frames, -999.0f);
  std::vector<float> right(frames, -999.0f);
  float* outputs[2] = {left.data(), right.data()};
  if (routing->processRouting(inputs, outputs, frames) != orpheus::SessionGraphError::OK ||
      left[2048] < 0.3f || right.back() < 0.3f) {
    return 2;
  }
  orpheus::GroupOutputMeterSnapshot groupMeters;
  routing->copyGroupOutputMeterSnapshot(groupMeters);
  if (groupMeters.schema_version != orpheus::kGroupOutputMeterSnapshotSchemaVersion ||
      groupMeters.availability != orpheus::MeterAvailability::Measured ||
      groupMeters.coherent == 0 || groupMeters.group_count != 1 ||
      groupMeters.groups[0].logical_lane_count != 2 ||
      groupMeters.groups[0].raw_block_frames != orpheus::kRoutingSliceFrames ||
      groupMeters.groups[0].lane_meters[0].peak_db <= orpheus::kAudioMeterSilenceDb) {
    return 11;
  }

  // A malformed output shape is a no-touch return: the measured publication
  // established above must survive both rejection paths unchanged.
  const orpheus::GroupOutputMeterSnapshot measuredMeters = groupMeters;
  std::vector<float> leftAgain(frames, -999.0f);
  std::vector<float> rightAgain(frames, -999.0f);
  if (routing->processRouting(inputs, nullptr, frames) !=
      orpheus::SessionGraphError::InvalidParameter) {
    return 12;
  }
  orpheus::GroupOutputMeterSnapshot afterNullMaster;
  routing->copyGroupOutputMeterSnapshot(afterNullMaster);
  if (afterNullMaster.coherent != measuredMeters.coherent ||
      afterNullMaster.availability != measuredMeters.availability ||
      afterNullMaster.render_sequence != measuredMeters.render_sequence ||
      afterNullMaster.routing_topology_revision != measuredMeters.routing_topology_revision ||
      afterNullMaster.groups[0].availability != measuredMeters.groups[0].availability ||
      afterNullMaster.groups[0].lane_meters[0].peak_db !=
          measuredMeters.groups[0].lane_meters[0].peak_db) {
    return 12;
  }
  float* nullLane[2] = {leftAgain.data(), nullptr};
  if (routing->processRouting(inputs, nullLane, frames) !=
      orpheus::SessionGraphError::InvalidParameter) {
    return 13;
  }
  orpheus::GroupOutputMeterSnapshot afterNullLane;
  routing->copyGroupOutputMeterSnapshot(afterNullLane);
  if (afterNullLane.coherent != measuredMeters.coherent ||
      afterNullLane.availability != measuredMeters.availability ||
      afterNullLane.render_sequence != measuredMeters.render_sequence ||
      afterNullLane.routing_topology_revision != measuredMeters.routing_topology_revision ||
      afterNullLane.groups[0].availability != measuredMeters.groups[0].availability ||
      afterNullLane.groups[0].lane_meters[0].peak_db !=
          measuredMeters.groups[0].lane_meters[0].peak_db) {
    return 13;
  }

  const auto initialRouting = routing->getRoutingControlSnapshot();
  if (initialRouting.schema_version != orpheus::kRoutingControlSnapshotSchemaVersion ||
      initialRouting.group_count != 1) {
    return 7;
  }
  auto desiredRouting = initialRouting;
  desiredRouting.groups[0].gain_db = -6.0f;
  desiredRouting.groups[0].configured_mute = true;
  if (routing->applyGroupControlSnapshot(desiredRouting) != orpheus::SessionGraphError::OK) {
    return 8;
  }
  const auto appliedRouting = routing->getRoutingControlSnapshot();
  if (appliedRouting.revision != initialRouting.revision + 1 ||
      appliedRouting.groups[0].gain_db != -6.0f || !appliedRouting.groups[0].configured_mute ||
      !appliedRouting.groups[0].effective_mute) {
    return 9;
  }
  auto invalidRouting = appliedRouting;
  invalidRouting.groups[0].output_width = 3;
  if (routing->applyGroupControlSnapshot(invalidRouting) !=
          orpheus::SessionGraphError::InvalidParameter ||
      routing->getRoutingControlSnapshot().revision != appliedRouting.revision) {
    return 10;
  }

  orpheus::TransportConfig transportConfig;
  transportConfig.sampleRate = 48000;
  transportConfig.outputChannels = 2;
  transportConfig.maxBlockFrames = 64;
  transportConfig.maxActiveVoices = 1;
  auto transport = orpheus::createTransportController(nullptr, transportConfig);
  if (transport == nullptr) {
    return 3;
  }
  if (transport->startClipWithGroupChoke(0) != orpheus::SessionGraphError::InvalidHandle ||
      transport->startClipWithGroupChoke(42) != orpheus::SessionGraphError::ClipNotRegistered) {
    return 4;
  }

  // A standalone matrix stays fully writable; a transport's matrix rejects
  // channel-route edits (the transport owns its voice lanes) and accepts
  // group-level routing.
  if (routing->setChannelRoute(0, 0, 1) != orpheus::SessionGraphError::OK) {
    return 14;
  }
  orpheus::IRoutingMatrix* transportRouting = transport->getRoutingMatrix();
  if (transportRouting == nullptr ||
      transportRouting->setChannelRoute(0, 0, 1) != orpheus::SessionGraphError::NotSupported ||
      transportRouting->setChannelGroup(0, 0) != orpheus::SessionGraphError::NotSupported ||
      transportRouting->setChannelPan(0, 0.0f) != orpheus::SessionGraphError::NotSupported ||
      transportRouting->configureChannel(0, orpheus::ChannelConfig{}) !=
          orpheus::SessionGraphError::NotSupported) {
    return 15;
  }
  if (transportRouting->setGroupGain(0, -3.0f) != orpheus::SessionGraphError::OK ||
      transportRouting->setGroupOutputRoute(0, 0, 2) != orpheus::SessionGraphError::OK ||
      transportRouting->getRoutingControlSnapshot().groups[0].gain_db != -3.0f) {
    return 16;
  }
  // getGroupOutputBus() reports the matrix's geometry, whichever path set it.
  if (transportRouting->setGroupOutputRoute(0, 1, 1) != orpheus::SessionGraphError::OK) {
    return 17;
  }
  const auto matrixBus = transport->getGroupOutputBus(0);
  if (!matrixBus || matrixBus->outputStart != 1 || matrixBus->channelCount != 1 ||
      transport->setGroupOutputBus(0, orpheus::OutputBusRoute{0, 2}) !=
          orpheus::SessionGraphError::OK) {
    return 17;
  }
  const auto restoredBus = transport->getGroupOutputBus(0);
  if (!restoredBus || restoredBus->outputStart != 0 || restoredBus->channelCount != 2 ||
      transportRouting->getRoutingControlSnapshot().groups[0].output_width != 2) {
    return 17;
  }

  const auto wav = writeFixtureWav();
  orpheus::ClipMetadata initialMetadata;
  initialMetadata.trimInSamples = 8;
  initialMetadata.trimOutSamples = 120;
  initialMetadata.fadeInSeconds = 0.0001;
  initialMetadata.fadeOutSeconds = 0.0002;
  initialMetadata.stopFadeOutSeconds = 0.0001;
  initialMetadata.sourceLayout = orpheus::ChannelLayout::Stereo;
  initialMetadata.speakerPatchSize = 2;
  initialMetadata.speakerPatch[0] = orpheus::Speaker::L;
  initialMetadata.speakerPatch[1] = orpheus::Speaker::R;
  initialMetadata.segmentCount = 1;
  initialMetadata.segments[0] = {8, 120, 2};
  if (transport->registerClipAudioWithMetadata(78, wav.string(), initialMetadata) !=
      orpheus::SessionGraphError::OK) {
    return 14;
  }
  const auto restoredMetadata = transport->getClipMetadata(78);
  const auto registrationTelemetry = transport->getCommandIngressTelemetry();
  if (!restoredMetadata || restoredMetadata->trimInSamples != 8 ||
      restoredMetadata->trimOutSamples != 120 || restoredMetadata->segmentCount != 1 ||
      restoredMetadata->segments[0] != initialMetadata.segments[0] ||
      registrationTelemetry.attemptedCount != 0) {
    return 15;
  }

  if (transport->registerClipAudio(77, wav.string()) != orpheus::SessionGraphError::OK ||
      transport->startClip(77) != orpheus::SessionGraphError::OK) {
    return 5;
  }
  std::array<float, 64> transportLeft{};
  std::array<float, 64> transportRight{};
  float* transportOutputs[2] = {transportLeft.data(), transportRight.data()};
  transport->processAudio(transportOutputs, 2, transportLeft.size());

  const orpheus::TransportCallbackTelemetry callbackTelemetry =
      transport->getCallbackDeliveryTelemetry();
  const orpheus::ActiveVoiceSnapshot activeVoices = transport->getActiveVoiceSnapshot();
  std::error_code ignored;
  std::filesystem::remove(wav, ignored);
  if (callbackTelemetry.schemaVersion != orpheus::kTransportCallbackTelemetrySchemaVersion ||
      callbackTelemetry.lastAttemptedSequence != 1 || callbackTelemetry.lastPostedSequence != 1 ||
      callbackTelemetry.cumulativeDroppedCount != 0 ||
      callbackTelemetry.activeVoiceSnapshotSequence != 1 ||
      activeVoices.schemaVersion != orpheus::kActiveVoiceSnapshotSchemaVersion ||
      activeVoices.publicationSequence != 1 || activeVoices.entryCount != 1 ||
      activeVoices.totalActiveVoiceCount != 1 || activeVoices.entries[0].handle != 77 ||
      activeVoices.entries[0].activeVoiceCount != 1 ||
      activeVoices.entries[0].state != orpheus::PlaybackState::Playing) {
    return 6;
  }

  // Pause and resume through the installed package. The 128-frame fixture loops so the voice is
  // still playing after the 10 ms ramps.
  if (transport->setClipLoopMode(77, true) != orpheus::SessionGraphError::OK ||
      transport->pauseClip(77) != orpheus::SessionGraphError::OK) {
    return 18;
  }
  for (int block = 0; block < 16; ++block) {
    transport->processAudio(transportOutputs, 2, transportLeft.size());
  }
  bool heldSilent = transport->getClipState(77) == orpheus::PlaybackState::Paused;
  for (size_t frame = 0; frame < transportLeft.size(); ++frame) {
    heldSilent = heldSilent && transportLeft[frame] == 0.0f && transportRight[frame] == 0.0f;
  }
  if (!heldSilent || transport->resumeClip(77) != orpheus::SessionGraphError::OK) {
    return 18;
  }
  transport->processAudio(transportOutputs, 2, transportLeft.size());
  if (transport->getClipState(77) != orpheus::PlaybackState::Playing) {
    return 19;
  }

  // Widen the live transport; the voice keeps playing.
  std::array<std::array<float, 64>, 4> wideBuffers{};
  float* wideOutputs[4] = {wideBuffers[0].data(), wideBuffers[1].data(), wideBuffers[2].data(),
                           wideBuffers[3].data()};
  if (transport->setOutputChannelCount(4) != orpheus::SessionGraphError::OK) {
    return 20;
  }
  transport->processAudio(wideOutputs, 4, wideBuffers[0].size());
  if (transport->getRenderConfig().outputChannels != 4 ||
      transport->getClipState(77) != orpheus::PlaybackState::Playing) {
    return 20;
  }

  // Master limiter switch: on by default, switchable at runtime, kept across a width change.
  const orpheus::TransportConfig defaultConfig;
  if (!defaultConfig.masterClippingProtection || defaultConfig.monoSingleLaneCentreGain ||
      !transport->isClippingProtectionEnabled() ||
      transport->setClippingProtection(false) != orpheus::SessionGraphError::OK ||
      transport->isClippingProtectionEnabled() ||
      transport->setOutputChannelCount(2) != orpheus::SessionGraphError::OK ||
      transport->isClippingProtectionEnabled() ||
      transport->setClippingProtection(true) != orpheus::SessionGraphError::OK ||
      !transport->isClippingProtectionEnabled()) {
    return 21;
  }

  if (!preparedClipReportsItsLevel()) {
    return 23;
  }

  auto manager = orpheus::createAudioDriverManager();
  if (manager == nullptr) {
    return 1;
  }
  // Whatever the native query's outcome, the list starts with Dummy, and a
  // query that did not succeed contributes no native endpoint.
  const orpheus::AudioEndpointEnumeration endpoints =
      manager->enumerateEndpointCapabilitiesWithStatus();
  size_t nonVendorEndpoints = 0;
  for (const auto& endpoint : endpoints.endpoints) {
    nonVendorEndpoints += endpoint.device_id.rfind("asio:", 0) == 0 ? 0 : 1;
  }
  if (endpoints.endpoints.empty() || endpoints.endpoints.front().device_id != "dummy" ||
      (endpoints.native_status != orpheus::AudioEndpointQueryStatus::Succeeded &&
       nonVendorEndpoints != 1)) {
    return 22;
  }
  return routing->maxBlockFrames() >= 1 ? 0 : 1;
}
