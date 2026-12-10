// SPDX-License-Identifier: MIT
#pragma once

#include "../../src/core/routing/routing_matrix.h"
#include "../../src/core/transport/transport_controller.h"

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace orpheus {

// The one friend of TransportController that tests use to reach private state. Every test binary
// that needs a hook includes this header instead of declaring its own friend definition.
class TransportControllerTestAccess {
public:
  using Hook = void (*)(void*, uint32_t, uint32_t, bool) noexcept;

  static void hook(TransportController& t, Hook callback, void* state) {
    t.m_commandPublicationTestHook = callback;
    t.m_commandPublicationTestState = state;
  }

  static std::shared_ptr<StreamingClipSource> source(TransportController& t, ClipHandle handle) {
    std::lock_guard lock(t.m_sourceRegistry.mutex());
    return std::dynamic_pointer_cast<StreamingClipSource>(
        t.m_sourceRegistry.entries().at(handle).source);
  }

  static std::shared_ptr<IClipSource> playbackSource(TransportController& t, ClipHandle handle) {
    std::lock_guard lock(t.m_sourceRegistry.mutex());
    return t.m_sourceRegistry.entries().at(handle).source;
  }

  // Called before Start captures the registered source into its command context and before any
  // test thread runs. No public source-injection API.
  static void replaceSource(TransportController& t, ClipHandle handle,
                            std::shared_ptr<IClipSource> source) {
    std::lock_guard lock(t.m_sourceRegistry.mutex());
    t.m_sourceRegistry.entries().at(handle).source = std::move(source);
  }

  static void replaceUnpreparedReader(TransportController& t, ClipHandle handle,
                                      std::shared_ptr<IAudioFileReader> reader,
                                      const AudioFileMetadata& metadata) {
    std::lock_guard lock(t.m_sourceRegistry.mutex());
    auto& entry = t.m_sourceRegistry.entries().at(handle);
    assert(!entry.source);
    entry.reader = std::move(reader);
    entry.metadata = metadata;
    entry.trimOutSamples = metadata.duration_samples;
  }

  static void consumeCommands(TransportController& t) {
    t.processCommands();
  }

  static SessionGraphError rejectPreparedLoopTransition(TransportController& t, ClipHandle handle,
                                                        int64_t trimIn, size_t& replacementIndex) {
    std::lock_guard lock(t.m_sourceRegistry.mutex());
    const uint32_t index = t.acquireCommandNode();
    if (index == UINT32_MAX) {
      return SessionGraphError::NotReady;
    }
    TransportController::CommandReservation reservation(t, index);
    auto& entry = t.m_sourceRegistry.entries().at(handle);
    auto* streaming = dynamic_cast<StreamingClipSource*>(entry.source.get());
    if (streaming == nullptr || !entry.commandLifetime) {
      return SessionGraphError::NotReady;
    }
    auto& command = t.m_commandNodes[index].command;
    command = TransportCommand{};
    command.type = TransportCommand::Type::UpdateTrim;
    command.handle = handle;
    command.data.trim = {trimIn, entry.trimOutSamples};
    command.sourceLifetime = entry.commandLifetime.get();
    t.m_sourceRegistry.retainSourceCommand(command.sourceLifetime);
    const auto result =
        streaming->prepareLoopAnchorTransition(trimIn, 1, true, command.loopAnchorTransition);
    if (result != SessionGraphError::OK) {
      return result;
    }
    command.loopAnchorSource = streaming;
    replacementIndex =
        static_cast<size_t>(std::countr_zero(command.loopAnchorTransition.replacementPageMask));
    // Deliberately do not publish: production reservation cleanup owns rollback.
    return SessionGraphError::OK;
  }

  static void seed(TransportController& t, uint64_t count) {
    t.m_ingressAttempted.store(count);
  }

  static uint64_t raw(TransportController& t) {
    return t.m_ingressAttempted.load();
  }

  static void increment(TransportController& t) {
    t.incrementIngressCounter(t.m_ingressAttempted);
  }

  static void excess(TransportController& t) {
    t.m_ingressAttempted.fetch_add(1);
  }

  static void compensate(TransportController& t) {
    t.m_ingressAttempted.fetch_sub(1);
  }

  static void preparationException(TransportController& t) {
    const auto index = t.acquireCommandNode();
    if (index == UINT32_MAX)
      throw std::logic_error("test needs a free node");
    TransportController::CommandReservation reservation(t, index);
    throw std::runtime_error("interrupted preparation");
  }

  static void retainPayload(TransportController& t, std::shared_ptr<ClipPlaybackContext> context) {
    const auto index = t.acquireCommandNode();
    if (index == UINT32_MAX)
      throw std::logic_error("test needs a free node");
    TransportController::CommandReservation reservation(t, index);
    auto& command = t.m_commandNodes[index].command;
    command.type = TransportCommand::Type::Stop;
    command.handle = 999;
    command.startContext = std::move(context);
    if (reservation.publish() != SessionGraphError::OK)
      throw std::logic_error("test publication failed");
  }

  static void replaceRoutingMatrix(TransportController& controller,
                                   std::unique_ptr<RoutingMatrix> replacement) {
    replacement->claimChannelRoutesForTransport();
    controller.m_routingMatrix = std::move(replacement);
  }

  // Publishes a route through the transport's internal writer. Tests call it between blocks on the
  // thread that drives processAudio().
  static SessionGraphError routeLane(TransportController& controller, RoutingChannelIndex lane,
                                     RoutingGroupIndex group, RoutingOutputIndex output) {
    return controller.m_routingMatrix->setTransportChannelRoute(lane, group, output);
  }
};

} // namespace orpheus
