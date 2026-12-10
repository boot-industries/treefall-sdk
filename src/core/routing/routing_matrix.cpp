// SPDX-License-Identifier: MIT
#include "routing_matrix.h"
#include "../common/pinned_math.h"
#include "../common/realtime_counter.h"
#include "../common/seqlock_fence.h"
#include "gain_smoother.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <type_traits>
namespace orpheus {

namespace {
static_assert(sizeof(float) == sizeof(uint32_t));
static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::radix == 2 &&
              std::numeric_limits<float>::digits == 24);

inline bool isFiniteSample(float value) noexcept {
#if defined(_MSC_VER)
  constexpr uint32_t kExponentMask = 0x7f800000u;
  return (std::bit_cast<uint32_t>(value) & kExponentMask) != kExponentMask;
#else
  return std::isfinite(value);
#endif
}

inline float sanitizeSample(float value) noexcept {
  return isFiniteSample(value) ? value : 0.0f;
}

// Materialize one block of a smoother ramp, sanitized exactly as the per-frame
// path sanitizes each next() result. A disabled or settled smoother yields the
// same value for every frame, so it becomes a constant fill; the ramp state
// ends where per-frame stepping would leave it.
void fillRamp(GainSmoother& smoother, GainSmoother::RampState& state, float* dst,
              uint32_t num_frames) noexcept {
  if (state.disabled || state.current == state.target) {
    if (state.disabled) {
      state.current = state.target;
    }
    std::fill_n(dst, num_frames, sanitizeSample(state.current));
    return;
  }
  for (uint32_t frame = 0; frame < num_frames; ++frame) {
    dst[frame] = sanitizeSample(smoother.next(state));
  }
}
} // namespace

// ============================================================================
// RoutingMatrix Implementation
// ============================================================================

RoutingMatrix::RoutingMatrix()
    : m_initialized(false), m_master_gain_smoother(nullptr), m_master_mute(false),
      m_solo_active(false), m_callback(nullptr) {}

RoutingMatrix::~RoutingMatrix() {
  // Vectors and unique_ptrs handle cleanup automatically
}

// ============================================================================
// Initialization
// ============================================================================

SessionGraphError RoutingMatrix::initialize(const RoutingConfig& config) {
  // The transport sized this matrix to its voice lanes and renders through it;
  // reconfiguring it underneath the transport is not permitted.
  if (m_channel_routes_transport_owned) {
    return SessionGraphError::NotSupported;
  }
  // Validate fixed-capacity realtime bounds.
  if (config.num_channels == 0 || config.num_channels > 256 || config.num_groups == 0 ||
      config.num_groups > 32 || config.num_outputs == 0 ||
      config.num_outputs > kRoutingMaxOutputs) {
    return SessionGraphError::InvalidParameter;
  }

  // Clean up existing state if reinitializing. Initialization is a control
  // boundary; callers must stop audio processing before entering it.
  if (m_initialized.load(std::memory_order_acquire)) {
    m_initialized.store(false, std::memory_order_release);
    m_channels.clear();
    m_groups.clear();
  }

  // Store configuration (lock-free: write to inactive buffer, then atomic swap)
  int write_idx = 1 - m_active_config_idx.load(std::memory_order_acquire);
  m_config_buffers[write_idx] = config;
  m_active_config_idx.store(write_idx, std::memory_order_release);
  m_clipping_protection.store(config.enable_clipping_protection, std::memory_order_relaxed);

  // Initialize channels
  initializeChannels();

  // Initialize groups
  initializeGroups();

  // Initialize master gain smoother
  // ORP121 Q-03: Use sample_rate from config (no hardcoded assumptions)
  m_master_gain_smoother =
      std::make_unique<GainSmoother>(config.sample_rate, config.gain_smoothing_ms);
  m_master_gain_smoother->reset(1.0f); // Unity gain

  // Preallocate every logical group at the configured output width.
  m_group_buffers.clear();
  m_group_buffers.resize(config.num_groups);
  for (auto& buffer : m_group_buffers) {
    buffer.resize(config.num_outputs, MAX_BUFFER_SIZE);
  }

  // One reusable stereo scratch buffer keeps channel meters isolated from the
  // shared group accumulators without allocating in processRouting().
  m_channel_meter_buffer.resize(2, MAX_BUFFER_SIZE);

  m_temp_buffer.clear();
  m_temp_buffer.resize(MAX_BUFFER_SIZE, 0.0f);

  // Reset metering. Clip counters reset only at initialize(), never at reset().
  m_meter_state.resetMaster();
  m_meter_state.resetOutputs();

  m_channel_route_publication_sequence.store(0, std::memory_order_release);
  m_channel_route_publication_in_progress.store(false, std::memory_order_release);

  m_channel_route_generation.store(0, std::memory_order_release);
  m_group_geometry_generation.store(0, std::memory_order_release);
  m_rendered_channel_route_generation = 0;
  m_rendered_group_geometry_generation = 0;
  m_last_published_group_geometry_generation = 0;
  m_rendered_topology_revision = 0;

  m_meter_state.resetGroupOutputPublication(config.num_groups);

  m_lane_tp_dirty.fill(0u);
  m_group_control_sequence.store(0, std::memory_order_release);
  m_initialized.store(true, std::memory_order_release);

  return SessionGraphError::OK;
}

RoutingConfig RoutingMatrix::getConfig() const {
  // Lock-free read from active config buffer
  int read_idx = m_active_config_idx.load(std::memory_order_acquire);
  return m_config_buffers[read_idx];
}

void RoutingMatrix::setCallback(IRoutingCallback* callback) {
  m_callback = callback;
}

void RoutingMatrix::beginChannelRouteWrite() noexcept {
  bool expected = false;
  while (!m_channel_route_publication_in_progress.compare_exchange_weak(
      expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
    expected = false;
  }
  m_channel_route_publication_sequence.fetch_add(1, std::memory_order_acq_rel);
}

void RoutingMatrix::endChannelRouteWrite() noexcept {
  m_channel_route_publication_sequence.fetch_add(1, std::memory_order_release);
  m_channel_route_publication_in_progress.store(false, std::memory_order_release);
}

void RoutingMatrix::publishChannelRoute(ChannelState& channel, RoutingGroupIndex group,
                                        RoutingOutputIndex lane) noexcept {
  beginChannelRouteWrite();
  channel.packed_route.store(detail::packRoutingRoute(group, lane), std::memory_order_release);
  detail::publishSaturatingIncrement(m_channel_route_generation);
  endChannelRouteWrite();
}

SessionGraphError
RoutingMatrix::setTransportChannelRoute(RoutingChannelIndex channel_index,
                                        RoutingGroupIndex group_index,
                                        RoutingOutputIndex output_index) noexcept {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (channel_index >= m_channels.size() ||
      (group_index != UNASSIGNED_GROUP && group_index >= m_groups.size())) {
    return SessionGraphError::InvalidParameter;
  }
  const auto& config = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  if (output_index >= config.num_outputs) {
    return SessionGraphError::InvalidParameter;
  }

  // Single writer: every public channel-route writer rejects a transport-owned
  // matrix, so the writer exclusion is never contended and is not taken here.
  // The odd/even sequence still brackets the store for publication readers.
  m_channel_route_publication_sequence.fetch_add(1, std::memory_order_acq_rel);
  m_channels[channel_index].packed_route.store(detail::packRoutingRoute(group_index, output_index),
                                               std::memory_order_release);
  detail::publishSaturatingIncrement(m_channel_route_generation);
  m_channel_route_publication_sequence.fetch_add(1, std::memory_order_release);
  return SessionGraphError::OK;
}

void RoutingMatrix::claimChannelRoutesForTransport() noexcept {
  m_channel_routes_transport_owned = true;
}

SessionGraphError RoutingMatrix::resizeOutputsForTransport(RoutingOutputIndex num_outputs) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (num_outputs == 0 || num_outputs > kRoutingMaxOutputs) {
    return SessionGraphError::InvalidParameter;
  }

  // Build the replacement group buffers before taking the group-control exclusion, so the
  // only work inside it is validation and pointer swaps.
  std::vector<MultichannelGroupBuffer> buffers;
  try {
    buffers.resize(m_groups.size());
    for (auto& buffer : buffers) {
      buffer.resize(num_outputs, MAX_BUFFER_SIZE);
    }
  } catch (const std::bad_alloc&) {
    return SessionGraphError::InternalError;
  }

  // The exclusion orders this against every group-geometry commit, all of which validate the
  // route against the active output count inside it (applyGroupControlSnapshot).
  beginGroupControlWrite();
  for (const auto& group : m_groups) {
    const uint32_t routeEnd =
        static_cast<uint32_t>(group.output_start.load(std::memory_order_relaxed)) +
        group.output_width.load(std::memory_order_relaxed);
    if (routeEnd > num_outputs) {
      endGroupControlWrite();
      return SessionGraphError::InvalidParameter;
    }
  }

  const int active = m_active_config_idx.load(std::memory_order_acquire);
  if (m_config_buffers[active].num_outputs != num_outputs) {
    const int next = 1 - active;
    m_config_buffers[next] = m_config_buffers[active];
    m_config_buffers[next].num_outputs = num_outputs;
    m_group_buffers.swap(buffers);
    m_active_config_idx.store(next, std::memory_order_release);
    // No render runs here, so the render copy of the group geometry is brought to the committed
    // routes now: a render whose control refresh meets a concurrent writer must not keep a route
    // that no longer fits.
    for (RoutingGroupIndex index = 0; index < m_groups.size(); ++index) {
      m_render_group_controls[index].output_start =
          m_groups[index].output_start.load(std::memory_order_relaxed);
      m_render_group_controls[index].output_width =
          m_groups[index].output_width.load(std::memory_order_relaxed);
    }
    m_previous_occupied_lane_masks.fill(0u);
    m_meter_state.resetOutputs();
    // The next block takes the topology-change path: lane true-peak histories and the
    // transport's routing meter window restart.
    detail::publishSaturatingIncrement(m_group_geometry_generation);
  }
  endGroupControlWrite();
  return SessionGraphError::OK;
}

uint16_t RoutingMatrix::groupOutputWidth(RoutingGroupIndex group_index) const noexcept {
  if (group_index >= m_groups.size()) {
    return 0;
  }
  return m_groups[group_index].output_width.load(std::memory_order_acquire);
}

void RoutingMatrix::applyChannelControls(RoutingChannelIndex channel_index,
                                         const ChannelConfig& normalized) {
  auto& channel = m_channels[channel_index];
  channel.gain_smoother->setTarget(dbToLinear(normalized.gain_db));
  updatePanLaw(channel_index, normalized.pan);
  channel.mute.store(normalized.mute, std::memory_order_release);
  channel.solo.store(normalized.solo, std::memory_order_release);
}

// ============================================================================
// Channel Configuration
// ============================================================================

SessionGraphError RoutingMatrix::setChannelGroup(RoutingChannelIndex channel_index,
                                                 RoutingGroupIndex group_index) {
  if (m_channel_routes_transport_owned) {
    return SessionGraphError::NotSupported;
  }
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (channel_index >= m_channels.size()) {
    return SessionGraphError::InvalidParameter;
  }
  if (group_index != UNASSIGNED_GROUP && group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }

  auto& channel = m_channels[channel_index];
  const RoutingOutputIndex lane =
      detail::unpackRoutingLane(channel.packed_route.load(std::memory_order_acquire));
  const auto& config = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  if (lane >= config.num_outputs) {
    return SessionGraphError::InvalidParameter;
  }

  publishChannelRoute(channel, group_index, lane);

  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setChannelRoute(RoutingChannelIndex channel_index,
                                                 RoutingGroupIndex group_index,
                                                 RoutingOutputIndex output_index) {
  if (m_channel_routes_transport_owned) {
    return SessionGraphError::NotSupported;
  }
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (channel_index >= m_channels.size()) {
    return SessionGraphError::InvalidParameter;
  }
  if (group_index != UNASSIGNED_GROUP && group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }
  const auto& config = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  if (output_index >= config.num_outputs) {
    return SessionGraphError::InvalidParameter;
  }

  auto& channel = m_channels[channel_index];
  publishChannelRoute(channel, group_index, output_index);

  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setChannelGain(RoutingChannelIndex channel_index, float gain_db) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (channel_index >= m_channels.size() || !std::isfinite(gain_db)) {
    return SessionGraphError::InvalidParameter;
  }

  gain_db = std::clamp(gain_db, -100.0f, 12.0f);
  m_channels[channel_index].gain_smoother->setTarget(dbToLinear(gain_db));
  m_channels[channel_index].config.gain_db = gain_db;

  if (m_callback) {
    m_callback->onChannelGainChanged(channel_index, gain_db);
  }
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setChannelPan(RoutingChannelIndex channel_index, float pan) {
  if (m_channel_routes_transport_owned) {
    return SessionGraphError::NotSupported;
  }
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (channel_index >= m_channels.size() || !std::isfinite(pan)) {
    return SessionGraphError::InvalidParameter;
  }

  pan = std::clamp(pan, -1.0f, 1.0f);
  updatePanLaw(channel_index, pan);
  m_channels[channel_index].config.pan = pan;
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setChannelMute(RoutingChannelIndex channel_index, bool mute) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }

  if (channel_index >= m_channels.size()) {
    return SessionGraphError::InvalidParameter;
  }

  // Atomic update (lock-free)
  m_channels[channel_index].mute.store(mute, std::memory_order_release);
  m_channels[channel_index].config.mute = mute;

  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setChannelSolo(RoutingChannelIndex channel_index, bool solo) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }

  if (channel_index >= m_channels.size()) {
    return SessionGraphError::InvalidParameter;
  }

  // Atomic update (lock-free)
  m_channels[channel_index].solo.store(solo, std::memory_order_release);
  m_channels[channel_index].config.solo = solo;

  // Update global solo state
  updateSoloState();

  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::configureChannel(RoutingChannelIndex channel_index,
                                                  const ChannelConfig& config) {
  if (m_channel_routes_transport_owned) {
    return SessionGraphError::NotSupported;
  }
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (!validateChannelConfig(channel_index, config)) {
    return SessionGraphError::InvalidParameter;
  }

  ChannelConfig normalized = config;
  normalized.gain_db = std::clamp(normalized.gain_db, -100.0f, 12.0f);
  normalized.pan = std::clamp(normalized.pan, -1.0f, 1.0f);
  auto& channel = m_channels[channel_index];
  channel.config = normalized;
  publishChannelRoute(channel, normalized.group_index, normalized.output_channel);

  applyChannelControls(channel_index, normalized);
  updateSoloState();

  if (m_callback) {
    m_callback->onChannelGainChanged(channel_index, channel.config.gain_db);
  }
  return SessionGraphError::OK;
}

// ============================================================================
// Group Configuration
// ============================================================================

SessionGraphError RoutingMatrix::setGroupGain(RoutingGroupIndex group_index, float gain_db) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }
  if (!std::isfinite(gain_db)) {
    return SessionGraphError::InvalidParameter;
  }

  gain_db = std::clamp(gain_db, -100.0f, 12.0f);
  beginGroupControlWrite();
  auto& group = m_groups[group_index];
  group.configured_gain_db.store(gain_db, std::memory_order_relaxed);
  group.config.gain_db = gain_db;
  endGroupControlWrite();

  if (m_callback) {
    m_callback->onGroupGainChanged(group_index, gain_db);
  }
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setGroupMute(RoutingGroupIndex group_index, bool mute) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }

  beginGroupControlWrite();
  m_groups[group_index].mute.store(mute, std::memory_order_relaxed);
  m_groups[group_index].config.mute = mute;
  endGroupControlWrite();
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setGroupSolo(RoutingGroupIndex group_index, bool solo) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }

  beginGroupControlWrite();
  m_groups[group_index].solo.store(solo, std::memory_order_relaxed);
  m_groups[group_index].config.solo = solo;
  updateSoloState(false);
  endGroupControlWrite();
  if (m_callback) {
    m_callback->onSoloStateChanged(m_solo_active.load(std::memory_order_acquire));
  }
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::configureGroup(RoutingGroupIndex group_index,
                                                const GroupConfig& config) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }

  auto snapshot = getRoutingControlSnapshot();
  auto& state = snapshot.groups[group_index];
  state.gain_db = config.gain_db;
  state.configured_mute = config.mute;
  state.configured_solo = config.solo;
  state.output_start = config.output_start;
  state.output_width = config.output_width;
  const auto result = applyGroupControlSnapshot(snapshot);
  if (result == SessionGraphError::OK) {
    m_groups[group_index].config.name = config.name;
    m_groups[group_index].config.color = config.color;
  }
  return result;
}

SessionGraphError RoutingMatrix::setGroupOutputRoute(RoutingGroupIndex group_index,
                                                     RoutingOutputIndex output_start,
                                                     uint16_t output_width) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (group_index >= m_groups.size()) {
    return SessionGraphError::InvalidParameter;
  }

  auto snapshot = getRoutingControlSnapshot();
  snapshot.groups[group_index].output_start = output_start;
  snapshot.groups[group_index].output_width = output_width;
  return applyGroupControlSnapshot(snapshot);
}

// ============================================================================
// Master Configuration
// ============================================================================

SessionGraphError RoutingMatrix::setMasterGain(float gain_db) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (!std::isfinite(gain_db)) {
    return SessionGraphError::InvalidParameter;
  }

  gain_db = std::clamp(gain_db, -100.0f, 12.0f);
  m_master_gain_smoother->setTarget(dbToLinear(gain_db));
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::setMasterMute(bool mute) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }

  // Atomic update (lock-free)
  m_master_mute.store(mute, std::memory_order_release);

  return SessionGraphError::OK;
}

void RoutingMatrix::setClippingProtection(bool enabled) noexcept {
  m_clipping_protection.store(enabled, std::memory_order_relaxed);
}

bool RoutingMatrix::clippingProtectionEnabled() const noexcept {
  return m_clipping_protection.load(std::memory_order_relaxed);
}

// ============================================================================
// State Queries
// ============================================================================

bool RoutingMatrix::isSoloActive() const {
  return m_solo_active.load(std::memory_order_acquire);
}

bool RoutingMatrix::isChannelMuted(RoutingChannelIndex channel_index) const {
  if (channel_index >= m_channels.size()) {
    return true;
  }

  bool is_muted = m_channels[channel_index].mute.load(std::memory_order_acquire);
  bool is_solo = m_channels[channel_index].solo.load(std::memory_order_acquire);
  bool solo_active = m_channel_solo_active.load(std::memory_order_acquire);

  // If solo is active and this channel is not solo'd, it's effectively muted
  if (solo_active && !is_solo) {
    return true;
  }

  return is_muted;
}

bool RoutingMatrix::isGroupMuted(RoutingGroupIndex group_index) const {
  const auto snapshot = getRoutingControlSnapshot();
  if (group_index >= snapshot.group_count) {
    return true;
  }
  return snapshot.groups[group_index].effective_mute;
}

RoutingControlSnapshot RoutingMatrix::getRoutingControlSnapshot() const noexcept {
  RoutingControlSnapshot snapshot;
  if (!m_initialized.load(std::memory_order_acquire)) {
    return snapshot;
  }

  for (;;) {
    const uint64_t before = m_group_control_sequence.load(std::memory_order_acquire);
    if ((before & 1u) != 0u) {
      continue;
    }

    snapshot.group_count =
        static_cast<RoutingGroupIndex>(std::min<size_t>(m_groups.size(), kRoutingControlMaxGroups));
    const bool groupSoloActive = m_group_solo_active.load(std::memory_order_relaxed);
    for (RoutingGroupIndex index = 0; index < snapshot.group_count; ++index) {
      const auto& group = m_groups[index];
      auto& state = snapshot.groups[index];
      state.gain_db = group.configured_gain_db.load(std::memory_order_relaxed);
      state.output_start = group.output_start.load(std::memory_order_relaxed);
      state.output_width = group.output_width.load(std::memory_order_relaxed);
      state.configured_mute = group.mute.load(std::memory_order_relaxed);
      state.configured_solo = group.solo.load(std::memory_order_relaxed);
      state.effective_mute = state.configured_mute || (groupSoloActive && !state.configured_solo);
    }

    seqlockAcquireFence();
    const uint64_t after = m_group_control_sequence.load(std::memory_order_relaxed);
    if (before == after) {
      snapshot.revision = after / 2u;
      return snapshot;
    }
  }
}

bool RoutingMatrix::validateGroupControlSnapshot(
    const RoutingControlSnapshot& snapshot) const noexcept {
  if (snapshot.schema_version != kRoutingControlSnapshotSchemaVersion ||
      snapshot.group_count != m_groups.size()) {
    return false;
  }
  const auto& config = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  for (RoutingGroupIndex index = 0; index < snapshot.group_count; ++index) {
    const auto& state = snapshot.groups[index];
    if (!std::isfinite(state.gain_db) || state.gain_db < -100.0f || state.gain_db > 12.0f ||
        state.output_width == 0 ||
        static_cast<uint32_t>(state.output_start) + state.output_width > config.num_outputs) {
      return false;
    }
  }
  return true;
}

bool RoutingMatrix::validateChannelConfig(RoutingChannelIndex channel_index,
                                          const ChannelConfig& config) const noexcept {
  if (channel_index >= m_channels.size() || !std::isfinite(config.gain_db) ||
      !std::isfinite(config.pan)) {
    return false;
  }
  const auto& routingConfig = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  if (config.output_channel >= routingConfig.num_outputs) {
    return false;
  }
  if (config.group_index != UNASSIGNED_GROUP) {
    if (config.group_index >= m_groups.size()) {
      return false;
    }
    const uint16_t width =
        m_groups[config.group_index].output_width.load(std::memory_order_acquire);
    if (config.output_channel >= width) {
      return false;
    }
  }
  return true;
}

bool RoutingMatrix::validateRoutingSnapshot(const RoutingSnapshot& snapshot) const noexcept {
  if (snapshot.channels.size() != m_channels.size() || snapshot.groups.size() != m_groups.size() ||
      !std::isfinite(snapshot.master_gain_db)) {
    return false;
  }

  const auto& routingConfig = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  for (const auto& group : snapshot.groups) {
    if (!std::isfinite(group.gain_db) || group.output_width == 0 ||
        static_cast<uint32_t>(group.output_start) + group.output_width >
            routingConfig.num_outputs) {
      return false;
    }
  }
  for (const auto& channel : snapshot.channels) {
    if (!std::isfinite(channel.gain_db) || !std::isfinite(channel.pan)) {
      return false;
    }
    // A transport-owned matrix ignores snapshot channel routes, so they need
    // not fit its current group geometry.
    if (m_channel_routes_transport_owned) {
      continue;
    }
    if (channel.output_channel >= routingConfig.num_outputs) {
      return false;
    }
    if (channel.group_index != UNASSIGNED_GROUP &&
        (channel.group_index >= snapshot.groups.size() ||
         channel.output_channel >= snapshot.groups[channel.group_index].output_width)) {
      return false;
    }
  }
  return true;
}

SessionGraphError RoutingMatrix::applyGroupControlSnapshot(const RoutingControlSnapshot& snapshot) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (!validateGroupControlSnapshot(snapshot)) {
    return SessionGraphError::InvalidParameter;
  }

  const auto prior = getRoutingControlSnapshot();
  bool geometryChanged = false;
  for (RoutingGroupIndex index = 0; index < snapshot.group_count; ++index) {
    geometryChanged = geometryChanged ||
                      prior.groups[index].output_start != snapshot.groups[index].output_start ||
                      prior.groups[index].output_width != snapshot.groups[index].output_width;
  }

  beginGroupControlWrite();
  // Validated again inside the exclusion: resizeOutputsForTransport() may have narrowed the
  // outputs since the check above, and the mix loop indexes outputs by these routes.
  if (!validateGroupControlSnapshot(snapshot)) {
    endGroupControlWrite();
    return SessionGraphError::InvalidParameter;
  }
  for (RoutingGroupIndex index = 0; index < snapshot.group_count; ++index) {
    const auto& state = snapshot.groups[index];
    auto& group = m_groups[index];
    group.configured_gain_db.store(state.gain_db, std::memory_order_relaxed);
    group.mute.store(state.configured_mute, std::memory_order_relaxed);
    group.solo.store(state.configured_solo, std::memory_order_relaxed);
    group.output_start.store(state.output_start, std::memory_order_relaxed);
    group.output_width.store(state.output_width, std::memory_order_relaxed);
    group.config.gain_db = state.gain_db;
    group.config.mute = state.configured_mute;
    group.config.solo = state.configured_solo;
    group.config.output_start = state.output_start;
    group.config.output_width = state.output_width;
  }
  updateSoloState(false);
  if (geometryChanged) {
    detail::publishSaturatingIncrement(m_group_geometry_generation);
  }
  endGroupControlWrite();

  if (m_callback) {
    for (RoutingGroupIndex index = 0; index < snapshot.group_count; ++index) {
      m_callback->onGroupGainChanged(index, snapshot.groups[index].gain_db);
    }
    m_callback->onSoloStateChanged(m_solo_active.load(std::memory_order_acquire));
  }
  return SessionGraphError::OK;
}

void RoutingMatrix::beginGroupControlWrite() noexcept {
  // Writer-to-writer exclusion only; the audio thread never holds this flag.
  bool expected = false;
  while (!m_group_control_publication_in_progress.compare_exchange_weak(
      expected, true, std::memory_order_acquire, std::memory_order_relaxed)) {
    expected = false;
  }
  // Seqlock writer: the odd value must be visible before any field store, so
  // a reader that observes a new field also observes the odd sequence.
  m_group_control_sequence.fetch_add(1, std::memory_order_relaxed);
  seqlockReleaseFence();
}

void RoutingMatrix::endGroupControlWrite() noexcept {
  m_group_control_sequence.fetch_add(1, std::memory_order_release);
  m_group_control_publication_in_progress.store(false, std::memory_order_release);
}

void RoutingMatrix::refreshRenderGroupControls() noexcept {
  // Non-waiting seqlock read: on an odd or changed sequence the audio thread
  // keeps rendering the prior complete controls and retries next block.
  const uint64_t before = m_group_control_sequence.load(std::memory_order_acquire);
  if ((before & 1u) != 0u) {
    return;
  }

  std::array<RoutingGroupControlState, kRoutingControlMaxGroups> controls{};
  for (RoutingGroupIndex index = 0; index < m_groups.size(); ++index) {
    const auto& group = m_groups[index];
    auto& state = controls[index];
    state.gain_db = group.configured_gain_db.load(std::memory_order_relaxed);
    state.output_start = group.output_start.load(std::memory_order_relaxed);
    state.output_width = group.output_width.load(std::memory_order_relaxed);
    state.configured_mute = group.mute.load(std::memory_order_relaxed);
    state.configured_solo = group.solo.load(std::memory_order_relaxed);
  }
  const uint64_t geometryGeneration = m_group_geometry_generation.load(std::memory_order_relaxed);

  seqlockAcquireFence();
  if (m_group_control_sequence.load(std::memory_order_relaxed) != before) {
    return;
  }

  bool groupSoloActive = false;
  for (RoutingGroupIndex index = 0; index < m_groups.size(); ++index) {
    groupSoloActive = groupSoloActive || controls[index].configured_solo;
  }
  for (RoutingGroupIndex index = 0; index < m_groups.size(); ++index) {
    auto& state = m_render_group_controls[index];
    const auto& next = controls[index];
    if (next.gain_db != state.gain_db) {
      m_groups[index].gain_smoother->setTarget(dbToLinear(next.gain_db));
    }
    state.gain_db = next.gain_db;
    state.output_start = next.output_start;
    state.output_width = next.output_width;
    state.configured_mute = next.configured_mute;
    state.configured_solo = next.configured_solo;
    state.effective_mute = next.configured_mute || (groupSoloActive && !next.configured_solo);
  }
  m_rendered_group_geometry_generation = geometryGeneration;
}

AudioMeter RoutingMatrix::getChannelMeter(RoutingChannelIndex channel_index) const {
  AudioMeter meter;

  if (channel_index >= m_channels.size()) {
    return meter;
  }

  float peak = m_channels[channel_index].peak_level.load(std::memory_order_acquire);
  float rms = m_channels[channel_index].rms_level.load(std::memory_order_acquire);
  uint32_t clip_count = m_channels[channel_index].clip_count.load(std::memory_order_acquire);

  meter.peak_db = linearToDb(peak);
  meter.rms_db = linearToDb(rms);
  meter.clipping = (clip_count > 0);
  meter.clip_count = clip_count;

  return meter;
}

AudioMeter RoutingMatrix::getGroupMeter(RoutingGroupIndex group_index) const {
  AudioMeter meter;

  if (group_index >= m_groups.size()) {
    return meter;
  }

  float peak = m_groups[group_index].peak_level.load(std::memory_order_acquire);
  float rms = m_groups[group_index].rms_level.load(std::memory_order_acquire);
  uint32_t clip_count = m_groups[group_index].clip_count.load(std::memory_order_acquire);

  meter.peak_db = linearToDb(peak);
  meter.rms_db = linearToDb(rms);
  meter.clipping = (clip_count > 0);
  meter.clip_count = clip_count;

  return meter;
}

AudioMeter RoutingMatrix::getOutputMeter(RoutingOutputIndex output_index) const {
  AudioMeter meter;
  const auto config = getConfig();
  if (output_index >= config.num_outputs || output_index >= kRoutingMaxOutputs)
    return meter;

  return m_meter_state.outputMeter(output_index);
}

AudioMeter RoutingMatrix::getMasterMeter() const {
  return m_meter_state.masterMeter();
}

void RoutingMatrix::copyGroupOutputMeterSnapshot(
    GroupOutputMeterSnapshot& destination) const noexcept {
  const uint64_t before = m_meter_state.groupOutputReadBegin();
  destination = {};
  destination.schema_version = kGroupOutputMeterSnapshotSchemaVersion;
  destination.availability = m_meter_state.groupOutputAvailability();
  destination.group_count = m_meter_state.groupOutputGroupCount();
  destination.render_sequence = before / 2u;
  destination.routing_topology_revision = m_meter_state.groupOutputTopologyRevision();

  // The read window copies raw linear levels only; the decibel conversion
  // runs after the window closes so it does not widen the race window.
  const RoutingGroupIndex groupCount =
      std::min<RoutingGroupIndex>(destination.group_count, kRoutingControlMaxGroups);
  for (RoutingGroupIndex groupIndex = 0; groupIndex < groupCount; ++groupIndex) {
    const auto& source = m_groups[groupIndex];
    auto& frame = destination.groups[groupIndex];
    frame.routing_output_start = source.meter_output_start.load(std::memory_order_relaxed);
    frame.logical_lane_count = source.meter_output_width.load(std::memory_order_relaxed);
    frame.availability =
        static_cast<MeterAvailability>(source.meter_availability.load(std::memory_order_relaxed));
    frame.peak_definition = static_cast<MeterPeakDefinition>(
        source.meter_peak_definition.load(std::memory_order_relaxed));
    frame.raw_block_frames = source.meter_raw_block_frames.load(std::memory_order_relaxed);
    const uint16_t laneCount = std::min<uint16_t>(frame.logical_lane_count, kRoutingMaxOutputs);
    for (uint16_t lane = 0; lane < laneCount; ++lane) {
      auto& meter = frame.lane_meters[lane];
      meter.peak_db = source.lane_peak_level[lane].load(std::memory_order_relaxed);
      meter.rms_db = source.lane_rms_level[lane].load(std::memory_order_relaxed);
      meter.clip_count = source.lane_clip_count[lane].load(std::memory_order_relaxed);
    }
  }
  const bool publishedCoherent = m_meter_state.groupOutputCoherent();

  const uint64_t after = m_meter_state.groupOutputReadEnd();
  destination.coherent =
      static_cast<uint8_t>(before == after && (after & 1u) == 0u && publishedCoherent);

  for (RoutingGroupIndex groupIndex = 0; groupIndex < groupCount; ++groupIndex) {
    auto& frame = destination.groups[groupIndex];
    const uint16_t laneCount = std::min<uint16_t>(frame.logical_lane_count, kRoutingMaxOutputs);
    for (uint16_t lane = 0; lane < laneCount; ++lane) {
      auto& meter = frame.lane_meters[lane];
      meter.peak_db = linearToDb(meter.peak_db);
      meter.rms_db = linearToDb(meter.rms_db);
      meter.clipping = meter.clip_count > 0;
    }
  }
}

// ============================================================================
// Snapshots
// ============================================================================

RoutingSnapshot RoutingMatrix::saveSnapshot(const std::string& name,
                                            RoutingSnapshotContext context) {
  RoutingSnapshot snapshot;
  snapshot.name = name;
  snapshot.captureRevision = m_snapshot_revision.fetch_add(1, std::memory_order_relaxed) + 1;
  snapshot.controlTimeMs = context.controlTimeMs;
  snapshot.audioPosition = context.audioPosition;

  // Save channel states
  for (const auto& channel : m_channels) {
    auto config = channel.config;
    const uint32_t route = channel.packed_route.load(std::memory_order_acquire);
    config.group_index = detail::unpackRoutingGroup(route);
    config.output_channel = detail::unpackRoutingLane(route);
    snapshot.channels.push_back(std::move(config));
  }

  // Save group controls from one coherent transaction boundary.
  const auto controls = getRoutingControlSnapshot();
  for (RoutingGroupIndex index = 0; index < controls.group_count; ++index) {
    auto config = m_groups[index].config;
    const auto& state = controls.groups[index];
    config.gain_db = state.gain_db;
    config.mute = state.configured_mute;
    config.solo = state.configured_solo;
    config.output_start = state.output_start;
    config.output_width = state.output_width;
    snapshot.groups.push_back(std::move(config));
  }

  // Save master state
  snapshot.master_gain_db = linearToDb(m_master_gain_smoother->getCurrent());
  snapshot.master_mute = m_master_mute.load(std::memory_order_acquire);

  return snapshot;
}

SessionGraphError RoutingMatrix::loadSnapshot(const RoutingSnapshot& snapshot) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }
  if (!validateRoutingSnapshot(snapshot)) {
    return SessionGraphError::InvalidParameter;
  }

  auto controls = getRoutingControlSnapshot();
  for (RoutingGroupIndex index = 0; index < controls.group_count; ++index) {
    const auto& group = snapshot.groups[index];
    auto& state = controls.groups[index];
    state.gain_db = std::clamp(group.gain_db, -100.0f, 12.0f);
    state.configured_mute = group.mute;
    state.configured_solo = group.solo;
    state.output_start = group.output_start;
    state.output_width = group.output_width;
  }
  const auto groupResult = applyGroupControlSnapshot(controls);
  if (groupResult != SessionGraphError::OK) {
    return groupResult;
  }
  for (RoutingGroupIndex index = 0; index < controls.group_count; ++index) {
    GroupConfig normalizedGroup = snapshot.groups[index];
    normalizedGroup.gain_db = controls.groups[index].gain_db;
    m_groups[index].config = std::move(normalizedGroup);
  }

  // The transport is the only writer of its matrix's channel routes and lane
  // pans; a transport-owned matrix restores every other channel control.
  const bool restoreRoutes = !m_channel_routes_transport_owned;
  if (restoreRoutes) {
    beginChannelRouteWrite();
  }
  for (size_t i = 0; i < snapshot.channels.size(); ++i) {
    ChannelConfig normalizedChannel = snapshot.channels[i];
    normalizedChannel.gain_db = std::clamp(normalizedChannel.gain_db, -100.0f, 12.0f);
    normalizedChannel.pan = std::clamp(normalizedChannel.pan, -1.0f, 1.0f);
    auto& channel = m_channels[i];
    if (!restoreRoutes) {
      normalizedChannel.pan = channel.config.pan;
    }
    channel.config = normalizedChannel;
    if (restoreRoutes) {
      channel.packed_route.store(
          detail::packRoutingRoute(normalizedChannel.group_index, normalizedChannel.output_channel),
          std::memory_order_release);
    }
    applyChannelControls(static_cast<RoutingChannelIndex>(i), normalizedChannel);
  }
  if (restoreRoutes) {
    detail::publishSaturatingIncrement(m_channel_route_generation);
    endChannelRouteWrite();
  }

  updateSoloState();
  m_master_gain_smoother->setTarget(
      dbToLinear(std::clamp(snapshot.master_gain_db, -100.0f, 12.0f)));
  m_master_mute.store(snapshot.master_mute, std::memory_order_release);
  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::reset() {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }

  // Reset all channels to default. A transport-owned matrix keeps the routes
  // and lane pans its transport installed and resets the other controls.
  for (size_t i = 0; i < m_channels.size(); ++i) {
    const auto index = static_cast<RoutingChannelIndex>(i);
    ChannelConfig default_config;
    if (!m_channel_routes_transport_owned) {
      configureChannel(index, default_config);
      continue;
    }
    default_config.pan = m_channels[i].config.pan;
    m_channels[i].config = default_config;
    applyChannelControls(index, default_config);
    if (m_callback) {
      m_callback->onChannelGainChanged(index, default_config.gain_db);
    }
  }
  if (m_channel_routes_transport_owned) {
    updateSoloState();
  }

  // Reset all groups in one validated transaction.
  auto controls = getRoutingControlSnapshot();
  const auto& routingConfig = m_config_buffers[m_active_config_idx.load(std::memory_order_acquire)];
  for (RoutingGroupIndex index = 0; index < controls.group_count; ++index) {
    auto& state = controls.groups[index];
    state.gain_db = 0.0f;
    state.configured_mute = false;
    state.configured_solo = false;
    state.output_start = 0;
    state.output_width = routingConfig.num_outputs;
  }
  const auto groupResult = applyGroupControlSnapshot(controls);
  if (groupResult != SessionGraphError::OK) {
    return groupResult;
  }

  // Reset master
  setMasterGain(0.0f); // Unity gain
  setMasterMute(false);

  return SessionGraphError::OK;
}

// ============================================================================
// Audio Processing
// ============================================================================

uint32_t RoutingMatrix::maxBlockFrames() const {
  return static_cast<uint32_t>(MAX_BUFFER_SIZE);
}

SessionGraphError RoutingMatrix::processRouting(const float* const* channel_inputs,
                                                float* const* master_output, uint32_t num_frames) {
  if (!m_initialized.load(std::memory_order_acquire)) {
    return SessionGraphError::NotInitialized;
  }

  // Validate every caller-owned output lane before any control refresh,
  // metering publication, or scratch-buffer mutation. Null input lanes remain
  // valid and represent silence as documented by the public contract.
  const int cfg_idx = m_active_config_idx.load(std::memory_order_acquire);
  const RoutingConfig& cfg = m_config_buffers[cfg_idx];
  if (master_output == nullptr) {
    return SessionGraphError::InvalidParameter;
  }
  for (RoutingOutputIndex out = 0; out < cfg.num_outputs; ++out) {
    if (master_output[out] == nullptr) {
      return SessionGraphError::InvalidParameter;
    }
  }

  // FTR028: Accept arbitrarily large blocks by chunking over slices of at most
  // MAX_BUFFER_SIZE frames. This is allocation-free and lock-free — we only
  // offset into the caller-supplied planar buffers and reuse the pre-allocated
  // scratch inside processRoutingBlock. Offline hosts (bounce/export) can pass
  // any block size and it "just works"; the previous private ceiling no longer
  // silently rejects large blocks.
  refreshRenderGroupControls();
  {
    // Fixed stack scratch at the validated realtime maxima.
    const float* input_slice_ptrs[256];
    float* output_slice_ptrs[kRoutingMaxOutputs];

    uint32_t offset = 0;
    while (offset < num_frames) {
      const uint32_t slice =
          std::min<uint32_t>(num_frames - offset, static_cast<uint32_t>(MAX_BUFFER_SIZE));

      for (RoutingChannelIndex ch = 0; ch < cfg.num_channels; ++ch) {
        const float* in = channel_inputs ? channel_inputs[ch] : nullptr;
        input_slice_ptrs[ch] = in ? (in + offset) : nullptr;
      }
      for (RoutingOutputIndex out = 0; out < cfg.num_outputs; ++out) {
        output_slice_ptrs[out] = master_output[out] + offset;
      }

      SessionGraphError err = processRoutingBlock(input_slice_ptrs, output_slice_ptrs, slice);
      if (err != SessionGraphError::OK) {
        return err;
      }

      offset += slice;
    }
  }

  return SessionGraphError::OK;
}

SessionGraphError RoutingMatrix::processRoutingBlock(const float* const* channel_inputs,
                                                     float* const* master_output,
                                                     uint32_t num_frames) {
  if (num_frames > MAX_BUFFER_SIZE) {
    return SessionGraphError::InvalidParameter;
  }

  const int config_idx = m_active_config_idx.load(std::memory_order_acquire);
  const RoutingConfig& config = m_config_buffers[config_idx];
  const auto sanitize = [](float value) noexcept { return sanitizeSample(value); };
  // Route occupancy is stable for this callback's observed route snapshot. It
  // lets the hot group/output loops skip lanes that cannot contain a routed
  // signal while preserving zero publication and true-peak resets for them.
  std::array<uint64_t, kRoutingControlMaxGroups> occupied_lane_masks{};
  uint64_t occupied_output_mask = 0;
  std::array<uint32_t, 256> route_snapshots{};

  const uint64_t routePublicationSequence =
      m_channel_route_publication_sequence.load(std::memory_order_acquire);
  const bool routePublicationInProgress = (routePublicationSequence & 1u) != 0u;
  const uint64_t routeGeneration = m_channel_route_generation.load(std::memory_order_acquire);
  const uint64_t geometryGeneration = m_rendered_group_geometry_generation;
  const bool topologyChanged = routePublicationInProgress ||
                               routeGeneration != m_rendered_channel_route_generation ||
                               geometryGeneration != m_last_published_group_geometry_generation;

  if (topologyChanged) {
    resetLogicalGroupTruePeakHistories();
  }
  // ORP273 F-08: the headroom compensation needs the active channel counts.
  // Accumulate them here, once per block, instead of rescanning every channel
  // for every group.
  m_active_channel_counts.fill(0u);
  m_total_active_channels = 0u;
  for (RoutingChannelIndex channel_index = 0; channel_index < config.num_channels;
       ++channel_index) {
    const uint32_t packedRoute =
        m_channels[channel_index].packed_route.load(std::memory_order_acquire);
    route_snapshots[channel_index] = packedRoute;
    const RoutingGroupIndex group_index = detail::unpackRoutingGroup(packedRoute);
    const RoutingOutputIndex logicalLane = detail::unpackRoutingLane(packedRoute);
    // The total count excludes only the unassigned group, and the per-group
    // count covers valid groups only — the predicates the per-group rescan
    // used.
    if (group_index != UNASSIGNED_GROUP &&
        !m_channels[channel_index].mute.load(std::memory_order_acquire)) {
      ++m_total_active_channels;
      if (group_index < config.num_groups) {
        ++m_active_channel_counts[group_index];
      }
    }
    if (group_index == UNASSIGNED_GROUP || group_index >= config.num_groups) {
      continue;
    }
    switch (config.source_channel_policy) {
    case SourceChannelPolicy::Discrete:
      if (logicalLane < config.num_outputs && logicalLane < kRoutingMaxOutputs) {
        occupied_lane_masks[group_index] |= (uint64_t{1} << logicalLane);
      }
      break;
    case SourceChannelPolicy::StereoPairs:
      occupied_lane_masks[group_index] |= uint64_t{1};
      if (config.num_outputs > 1) {
        occupied_lane_masks[group_index] |= uint64_t{1} << 1;
      }
      break;
    case SourceChannelPolicy::MonoFoldDown:
      occupied_lane_masks[group_index] |= uint64_t{1};
      break;
    }
  }

  // One matrix-wide publication covers all groups and all logical lanes.
  const MeterAvailability group_output_availability =
      config.enable_metering ? MeterAvailability::Measured : MeterAvailability::Unmeasured;
  m_meter_state.beginGroupOutputPublication();
  m_meter_state.publishGroupOutputHeader(config.num_groups, m_rendered_topology_revision,
                                         group_output_availability);

  for (RoutingGroupIndex group = 0; group < config.num_groups; ++group) {
    auto& state = m_groups[group];
    const auto& controls = m_render_group_controls[group];
    state.meter_output_start.store(controls.output_start, std::memory_order_relaxed);
    state.meter_output_width.store(controls.output_width, std::memory_order_relaxed);
    state.meter_availability.store(static_cast<uint8_t>(config.enable_metering
                                                            ? MeterAvailability::Measured
                                                            : MeterAvailability::Unmeasured),
                                   std::memory_order_relaxed);
    state.meter_peak_definition.store(
        static_cast<uint8_t>(config.metering_mode == MeteringMode::TruePeak
                                 ? MeterPeakDefinition::TruePeak4x
                                 : MeterPeakDefinition::SamplePeak),
        std::memory_order_relaxed);
    state.meter_raw_block_frames.store(num_frames, std::memory_order_relaxed);
  }

  for (RoutingGroupIndex group = 0; group < config.num_groups; ++group) {
    const uint64_t lanes_to_clear =
        m_previous_occupied_lane_masks[group] | occupied_lane_masks[group];
    auto& channels = m_group_buffers[group].channels;
    for (RoutingOutputIndex lane = 0; lane < kRoutingMaxOutputs; ++lane) {
      if ((lanes_to_clear & (uint64_t{1} << lane)) != 0 && lane < channels.size()) {
        std::fill_n(channels[lane].begin(), num_frames, 0.0f);
      }
    }
  }

  for (RoutingChannelIndex channel_index = 0; channel_index < config.num_channels;
       ++channel_index) {
    auto& channel = m_channels[channel_index];
    const uint32_t packedRoute = route_snapshots[channel_index];
    const RoutingGroupIndex group_index = detail::unpackRoutingGroup(packedRoute);
    const RoutingOutputIndex logicalLane = detail::unpackRoutingLane(packedRoute);

    if (group_index == UNASSIGNED_GROUP || group_index >= config.num_groups) {
      if (config.enable_metering) {
        publishChannelMeterSilence(channel);
      }
      continue;
    }

    const float* input = channel_inputs ? channel_inputs[channel_index] : nullptr;
    const bool muted = isChannelMuted(channel_index) || input == nullptr;
    auto& group_buffer = m_group_buffers[group_index];
    auto& meter_left = m_channel_meter_buffer.channels[0];
    auto& meter_right = m_channel_meter_buffer.channels[1];

    // The ramp state is acquired once per block and materialized once per
    // slice, so the smoothers neither perform an atomic load per sample nor
    // step inside the mix loops. A settled ramp is a constant fill.
    auto gain_state = channel.gain_smoother->beginBlock();
    auto pan_left_state = channel.pan_left->beginBlock();
    auto pan_right_state = channel.pan_right->beginBlock();
    const float* const gainRamp = m_ramp_gain.data();
    const float* const panLeftRamp = m_ramp_pan_l.data();
    const float* const panRightRamp = m_ramp_pan_r.data();
    fillRamp(*channel.gain_smoother, gain_state, m_ramp_gain.data(), num_frames);
    fillRamp(*channel.pan_left, pan_left_state, m_ramp_pan_l.data(), num_frames);
    fillRamp(*channel.pan_right, pan_right_state, m_ramp_pan_r.data(), num_frames);

    if (!muted) {
      // Each per-sample expression and its evaluation order match the
      // frame-major form exactly, so the mix is bit-identical to it. The
      // policy, bounds and metering tests are hoisted out of the frame loops;
      // channel-meter scratch is written only when metering is enabled.
      float* const meterLeft = meter_left.data();
      float* const meterRight = meter_right.data();
      const auto mix = [&](auto meteringTag) noexcept {
        constexpr bool kMetering = decltype(meteringTag)::value;
        switch (config.source_channel_policy) {
        case SourceChannelPolicy::Discrete:
        case SourceChannelPolicy::MonoFoldDown: {
          const size_t lane =
              config.source_channel_policy == SourceChannelPolicy::Discrete ? logicalLane : 0u;
          if (lane < group_buffer.channels.size()) {
            float* const sum = group_buffer.channels[lane].data();
            for (uint32_t frame = 0; frame < num_frames; ++frame) {
              const float gained = sanitize(sanitize(input[frame]) * gainRamp[frame]);
              sum[frame] = sanitize(sum[frame] + gained);
              if constexpr (kMetering) {
                meterLeft[frame] = gained;
              }
            }
          } else if constexpr (kMetering) {
            for (uint32_t frame = 0; frame < num_frames; ++frame) {
              meterLeft[frame] = sanitize(sanitize(input[frame]) * gainRamp[frame]);
            }
          }
          if constexpr (kMetering) {
            std::fill_n(meterRight, num_frames, 0.0f);
          }
          break;
        }
        case SourceChannelPolicy::StereoPairs: {
          float* const sumLeft = group_buffer.channels[0].data();
          if (config.num_outputs > 1) {
            float* const sumRight = group_buffer.channels[1].data();
            for (uint32_t frame = 0; frame < num_frames; ++frame) {
              const float gained = sanitize(sanitize(input[frame]) * gainRamp[frame]);
              const float left = sanitize(gained * panLeftRamp[frame]);
              sumLeft[frame] = sanitize(sumLeft[frame] + left);
              const float right = sanitize(gained * panRightRamp[frame]);
              sumRight[frame] = sanitize(sumRight[frame] + right);
              if constexpr (kMetering) {
                meterLeft[frame] = left;
                meterRight[frame] = right;
              }
            }
          } else {
            for (uint32_t frame = 0; frame < num_frames; ++frame) {
              const float gained = sanitize(sanitize(input[frame]) * gainRamp[frame]);
              const float left = sanitize(gained * panLeftRamp[frame]);
              sumLeft[frame] = sanitize(sumLeft[frame] + left);
              if constexpr (kMetering) {
                meterLeft[frame] = left;
              }
            }
            if constexpr (kMetering) {
              std::fill_n(meterRight, num_frames, 0.0f);
            }
          }
          break;
        }
        }
      };
      if (config.enable_metering) {
        mix(std::true_type{});
      } else {
        mix(std::false_type{});
      }
    }

    channel.gain_smoother->endBlock(gain_state);
    channel.pan_left->endBlock(pan_left_state);
    channel.pan_right->endBlock(pan_right_state);

    if (config.enable_metering) {
      if (muted) {
        publishChannelMeterSilence(channel);
        continue;
      }

      const bool stereo = config.source_channel_policy == SourceChannelPolicy::StereoPairs &&
                          config.num_outputs > 1;
      const float* right = stereo ? meter_right.data() : nullptr;
      float channel_peak = 0.0f;
      float channel_rms = 0.0f;
      processStereoMetering(meter_left.data(), right, num_frames, channel.true_peak_meters,
                            channel_peak, channel_rms, &channel.clip_count);
      channel.peak_level.store(channel_peak, std::memory_order_release);
      channel.rms_level.store(channel_rms, std::memory_order_release);
    }
  }

  for (RoutingOutputIndex output = 0; output < config.num_outputs; ++output) {
    std::memset(master_output[output], 0, num_frames * sizeof(float));
  }

  for (RoutingGroupIndex group_index = 0; group_index < config.num_groups; ++group_index) {
    auto& group = m_groups[group_index];
    auto& group_buffer = m_group_buffers[group_index];
    const auto& controls = m_render_group_controls[group_index];
    const bool muted = controls.effective_mute;
    const float headroom = sanitize(getHeadroomCompensation(group_index));
    const RoutingOutputIndex outputStart = controls.output_start;
    const uint16_t outputWidth = controls.output_width;
    const uint64_t occupiedLanes = occupied_lane_masks[group_index];
    for (RoutingOutputIndex lane = 0;
         lane < config.num_outputs && lane < outputWidth && lane < kRoutingMaxOutputs; ++lane) {
      if ((occupiedLanes & (uint64_t{1} << lane)) != 0) {
        const RoutingOutputIndex output = outputStart + lane;
        if (output < config.num_outputs && output < kRoutingMaxOutputs) {
          occupied_output_mask |= (uint64_t{1} << output);
        }
      }
    }

    if (config.enable_metering) {
      const float* right = config.num_outputs > 1 ? group_buffer.channels[1].data() : nullptr;
      float group_peak = 0.0f;
      float group_rms = 0.0f;
      processStereoMetering(group_buffer.channels[0].data(), right, num_frames,
                            group.true_peak_meters, group_peak, group_rms, nullptr);
      group.peak_level.store(group_peak, std::memory_order_release);
      group.rms_level.store(group_rms, std::memory_order_release);
      for (RoutingOutputIndex output = 0; output < config.num_outputs; ++output) {
        if ((occupiedLanes & (uint64_t{1} << output)) != 0 &&
            detectClipping(group_buffer.channels[output].data(), num_frames)) {
          group.clip_count.fetch_add(1, std::memory_order_relaxed);
          break;
        }
      }
    }

    // Lane-major mix over occupied lanes only. Distinct lanes feed distinct
    // outputs, so every output sample still receives this group's
    // contribution in group order with the same expression: bit-identical.
    auto group_gain_state = group.gain_smoother->beginBlock();
    float* const groupGainRamp = m_temp_buffer.data();
    fillRamp(*group.gain_smoother, group_gain_state, groupGainRamp, num_frames);
    group.gain_smoother->endBlock(group_gain_state);
    uint64_t lanesToMix = occupiedLanes;
    if (config.num_outputs < 64u) {
      lanesToMix &= (uint64_t{1} << config.num_outputs) - 1u;
    }
    while (lanesToMix != 0u) {
      const auto lane = static_cast<RoutingOutputIndex>(std::countr_zero(lanesToMix));
      lanesToMix &= lanesToMix - 1u;
      float* const sum = group_buffer.channels[lane].data();
      if (!muted && lane < outputWidth) {
        float* const out = master_output[outputStart + lane];
        for (uint32_t frame = 0; frame < num_frames; ++frame) {
          const float sample = sanitize(sum[frame] * groupGainRamp[frame] * headroom);
          out[frame] = sanitize(out[frame] + sample);
          sum[frame] = sample;
        }
      } else {
        std::fill_n(sum, num_frames, 0.0f);
      }
    }

    // A lane's true-peak history is non-zero only after process() ran on it,
    // so resets are skipped for lanes whose dirty bit is clear.
    uint64_t& laneTruePeakDirty = m_lane_tp_dirty[group_index];
    const auto resetLaneTruePeak = [&](RoutingOutputIndex lane) noexcept {
      const uint64_t bit = uint64_t{1} << lane;
      if ((laneTruePeakDirty & bit) != 0u) {
        group.lane_true_peak_meters[lane].reset();
        laneTruePeakDirty &= ~bit;
      }
    };

    if (config.enable_metering) {
      for (RoutingOutputIndex lane = 0; lane < kRoutingMaxOutputs; ++lane) {
        auto& lanePeak = group.lane_peak_level[lane];
        auto& laneRms = group.lane_rms_level[lane];
        const bool laneConfigured = lane < outputWidth && lane < config.num_outputs;
        if (!laneConfigured) {
          lanePeak.store(0.0f, std::memory_order_relaxed);
          laneRms.store(0.0f, std::memory_order_relaxed);
          continue;
        }
        if ((occupiedLanes & (uint64_t{1} << lane)) == 0) {
          lanePeak.store(0.0f, std::memory_order_relaxed);
          laneRms.store(0.0f, std::memory_order_relaxed);
          resetLaneTruePeak(lane);
          continue;
        }

        float peak = 0.0f;
        double sumSquares = 0.0;
        bool anyNonZero = false;
        bool clipped = false;
        const bool truePeakMode = (config.metering_mode == MeteringMode::TruePeak);
        if (truePeakMode && num_frames > 0u) {
          laneTruePeakDirty |= uint64_t{1} << lane;
        }
        for (uint32_t frame = 0; frame < num_frames; ++frame) {
          const float sample = sanitize(group_buffer.channels[lane][frame]);
          group_buffer.channels[lane][frame] = sample;
          const float magnitude = std::abs(sample);
          clipped = clipped || magnitude >= 1.0f;
          anyNonZero = anyNonZero || sample != 0.0f;
          sumSquares += static_cast<double>(sample) * sample;
          if (truePeakMode) {
            peak = std::max(peak, group.lane_true_peak_meters[lane].process(sample));
          } else {
            peak = std::max(peak, magnitude);
          }
        }

        if (!anyNonZero || muted) {
          resetLaneTruePeak(lane);
          peak = 0.0f;
        } else if (!truePeakMode) {
          resetLaneTruePeak(lane);
        }

        lanePeak.store(sanitize(peak), std::memory_order_relaxed);
        laneRms.store(
            sanitize(static_cast<float>(std::sqrt(sumSquares / static_cast<double>(num_frames)))),
            std::memory_order_relaxed);
        if (clipped) {
          group.lane_clip_count[lane].fetch_add(1, std::memory_order_relaxed);
        }
      }
    } else {
      for (RoutingOutputIndex lane = 0; lane < kRoutingMaxOutputs; ++lane) {
        group.lane_peak_level[lane].store(0.0f, std::memory_order_relaxed);
        group.lane_rms_level[lane].store(0.0f, std::memory_order_relaxed);
      }
      for (uint64_t dirty = laneTruePeakDirty; dirty != 0u; dirty &= dirty - 1u) {
        group.lane_true_peak_meters[static_cast<size_t>(std::countr_zero(dirty))].reset();
      }
      laneTruePeakDirty = 0u;
    }
  }

  // The master ramp advances while muted, exactly as per-frame stepping did.
  const bool master_muted = m_master_mute.load(std::memory_order_acquire);
  const bool clipping_protection = m_clipping_protection.load(std::memory_order_relaxed);
  auto master_gain_state = m_master_gain_smoother->beginBlock();
  float* const masterGainRamp = m_temp_buffer.data();
  fillRamp(*m_master_gain_smoother, master_gain_state, masterGainRamp, num_frames);
  m_master_gain_smoother->endBlock(master_gain_state);
  if (master_muted) {
    std::fill_n(masterGainRamp, num_frames, 0.0f);
  }
  for (RoutingOutputIndex output = 0; output < config.num_outputs; ++output) {
    float* const out = master_output[output];
    for (uint32_t frame = 0; frame < num_frames; ++frame) {
      out[frame] = sanitize(out[frame] * masterGainRamp[frame]);
    }
  }

  if (config.enable_metering) {
    float master_peak = 0.0f;
    float master_rms = 0.0f;
    processStereoMetering(master_output[0], config.num_outputs > 1 ? master_output[1] : nullptr,
                          num_frames, m_meter_state.masterTruePeakMeters(), master_peak, master_rms,
                          nullptr);
    m_meter_state.publishMasterPeak(master_peak);
    m_meter_state.publishMasterRms(master_rms);
    for (RoutingOutputIndex output = 0; output < config.num_outputs; ++output) {
      if ((occupied_output_mask & (uint64_t{1} << output)) != 0 &&
          detectClipping(master_output[output], num_frames)) {
        m_meter_state.incrementMasterClip();
        break;
      }
    }
  }

  if (clipping_protection) {
    static constexpr float threshold = 0.794f;
    static constexpr float knee_width = 0.3f;
    static constexpr float ceiling = 0.9999f;

    for (RoutingOutputIndex output = 0; output < config.num_outputs; ++output) {
      for (uint32_t frame = 0; frame < num_frames; ++frame) {
        float sample = sanitize(master_output[output][frame]);
        const float magnitude = std::abs(sample);
        if (magnitude > threshold) {
          const float compressed =
              threshold +
              pinned::tanhPositiveKnee((magnitude - threshold) / knee_width) * knee_width;
          sample = std::copysign(std::min(compressed, ceiling), sample);
        }
        master_output[output][frame] = sanitize(sample);
      }
    }
  }

  auto& output_true_peak_meters = m_meter_state.outputTruePeakMeters();
  for (RoutingOutputIndex output = 0; output < kRoutingMaxOutputs; ++output) {
    if (!config.enable_metering || output >= config.num_outputs) {
      m_meter_state.publishOutputPeak(output, 0.0f);
      m_meter_state.publishOutputRms(output, 0.0f);
      output_true_peak_meters[output].reset();
      continue;
    }
    if ((occupied_output_mask & (uint64_t{1} << output)) == 0) {
      m_meter_state.publishOutputPeak(output, 0.0f);
      m_meter_state.publishOutputRms(output, 0.0f);
      output_true_peak_meters[output].reset();
      continue;
    }

    float peak = 0.0f;
    double sumSquares = 0.0;
    bool anyNonZero = false;
    bool clipped = false;
    for (uint32_t frame = 0; frame < num_frames; ++frame) {
      const float sample = sanitize(master_output[output][frame]);
      master_output[output][frame] = sample;
      const float magnitude = std::abs(sample);
      clipped = clipped || magnitude >= 1.0f;
      anyNonZero = anyNonZero || sample != 0.0f;
      sumSquares += static_cast<double>(sample) * sample;
    }
    if (!anyNonZero) {
      output_true_peak_meters[output].reset();
    } else {
      for (uint32_t frame = 0; frame < num_frames; ++frame) {
        peak =
            std::max(peak, output_true_peak_meters[output].process(master_output[output][frame]));
      }
    }
    const float rms =
        sanitize(static_cast<float>(std::sqrt(sumSquares / static_cast<double>(num_frames))));
    m_meter_state.publishOutputPeak(output, sanitize(peak));
    m_meter_state.publishOutputRms(output, rms);
    if (clipped) {
      m_meter_state.incrementOutputClip(output);
    }
  }

  m_previous_occupied_lane_masks = occupied_lane_masks;

  const uint64_t routePublicationSequenceAfter =
      m_channel_route_publication_sequence.load(std::memory_order_acquire);
  const bool routeStable =
      (routePublicationSequence & 1u) == 0u &&
      routePublicationSequence == routePublicationSequenceAfter &&
      routeGeneration == m_channel_route_generation.load(std::memory_order_acquire);

  if (routeStable) {
    if (topologyChanged) {
      m_rendered_channel_route_generation = routeGeneration;
      m_last_published_group_geometry_generation = geometryGeneration;
      m_rendered_topology_revision = detail::saturatingIncrement(m_rendered_topology_revision);
    }
    // The topology revision observed at the end of the block is published with
    // the group count and availability of the open publication. Both are
    // unchanged, so only the revision carries new information.
    m_meter_state.publishGroupOutputHeader(config.num_groups, m_rendered_topology_revision,
                                           group_output_availability);
  } else {
    m_meter_state.markGroupOutputUnmeasured();
    for (RoutingGroupIndex group = 0; group < config.num_groups; ++group) {
      m_groups[group].meter_availability.store(static_cast<uint8_t>(MeterAvailability::Unmeasured),
                                               std::memory_order_relaxed);
    }
  }
  m_meter_state.endGroupOutputPublication(routeStable);
  return SessionGraphError::OK;
}

// ============================================================================
// Internal Helpers
// ============================================================================

void RoutingMatrix::initializeChannels() {
  // ORP121 Q-03: Get sample rate from config (no hardcoded assumptions)
  // Get active config (lock-free read)
  int config_idx = m_active_config_idx.load(std::memory_order_acquire);
  const RoutingConfig& config = m_config_buffers[config_idx];
  uint32_t sample_rate = config.sample_rate;

  m_channels.clear();
  m_channels.reserve(config.num_channels);

  for (RoutingChannelIndex i = 0; i < config.num_channels; ++i) {
    ChannelState channel;
    const RoutingOutputIndex lane = static_cast<RoutingOutputIndex>(i % config.num_outputs);
    channel.packed_route.store(detail::packRoutingRoute(0, lane), std::memory_order_relaxed);
    channel.gain_smoother = std::make_unique<GainSmoother>(sample_rate, config.gain_smoothing_ms);
    channel.gain_smoother->reset(1.0f); // Unity gain

    channel.pan_left = std::make_unique<GainSmoother>(sample_rate, config.gain_smoothing_ms);
    channel.pan_left->reset(0.707f); // -3 dB (constant-power center)

    channel.pan_right = std::make_unique<GainSmoother>(sample_rate, config.gain_smoothing_ms);
    channel.pan_right->reset(0.707f); // -3 dB

    channel.mute.store(false, std::memory_order_release);
    channel.solo.store(false, std::memory_order_release);
    channel.peak_level.store(0.0f, std::memory_order_release);
    channel.rms_level.store(0.0f, std::memory_order_release);
    channel.clip_count.store(0, std::memory_order_release);
    for (auto& meter : channel.true_peak_meters) {
      meter.reset();
    }

    channel.config.name = "Channel " + std::to_string(i + 1);
    channel.config.group_index = 0;
    channel.config.output_channel = lane;
    channel.config.gain_db = 0.0f;
    channel.config.pan = 0.0f;
    channel.config.mute = false;
    channel.config.solo = false;
    channel.config.color = 0xFFFFFFFF;

    m_channels.push_back(std::move(channel));
  }
}

void RoutingMatrix::initializeGroups() {
  // ORP121 Q-03: Get sample rate from config (no hardcoded assumptions)
  // Get active config (lock-free read)
  int config_idx = m_active_config_idx.load(std::memory_order_acquire);
  const RoutingConfig& config = m_config_buffers[config_idx];
  uint32_t sample_rate = config.sample_rate;

  for (RoutingGroupIndex i = 0; i < config.num_groups; ++i) {
    GroupState group;
    group.gain_smoother = std::make_unique<GainSmoother>(sample_rate, config.gain_smoothing_ms);
    group.gain_smoother->reset(1.0f); // Unity gain

    group.mute.store(false, std::memory_order_release);
    group.solo.store(false, std::memory_order_release);
    group.configured_gain_db.store(0.0f, std::memory_order_release);
    group.peak_level.store(0.0f, std::memory_order_release);
    group.rms_level.store(0.0f, std::memory_order_release);
    group.clip_count.store(0, std::memory_order_release);
    for (size_t lane = 0; lane < kRoutingMaxOutputs; ++lane) {
      group.lane_peak_level[lane].store(0.0f, std::memory_order_release);
      group.lane_rms_level[lane].store(0.0f, std::memory_order_release);
      group.lane_clip_count[lane].store(0, std::memory_order_release);
      group.lane_true_peak_meters[lane].reset();
    }

    group.config.name = "Group " + std::to_string(i + 1);
    group.config.gain_db = 0.0f;
    group.config.mute = false;
    group.config.solo = false;
    group.output_start.store(0, std::memory_order_release);
    group.output_width.store(config.num_outputs, std::memory_order_release);
    group.config.output_start = 0;
    group.config.output_width = config.num_outputs;
    group.config.color = 0xFFFFFFFF;
    group.meter_output_start.store(0, std::memory_order_release);
    group.meter_output_width.store(config.num_outputs, std::memory_order_release);
    group.meter_availability.store(static_cast<uint8_t>(MeterAvailability::Unmeasured),
                                   std::memory_order_release);
    group.meter_peak_definition.store(
        static_cast<uint8_t>(config.metering_mode == MeteringMode::TruePeak
                                 ? MeterPeakDefinition::TruePeak4x
                                 : MeterPeakDefinition::SamplePeak),
        std::memory_order_release);
    group.meter_raw_block_frames.store(0, std::memory_order_release);

    auto& renderState = m_render_group_controls[i];
    renderState.gain_db = 0.0f;
    renderState.output_start = 0;
    renderState.output_width = config.num_outputs;
    renderState.configured_mute = false;
    renderState.configured_solo = false;
    renderState.effective_mute = false;

    m_groups.push_back(std::move(group));
  }
}

void RoutingMatrix::updateSoloState(bool notifyCallback) {
  bool any_channel_solo = false;
  for (const auto& channel : m_channels) {
    if (channel.solo.load(std::memory_order_acquire)) {
      any_channel_solo = true;
      break;
    }
  }

  bool any_group_solo = false;
  for (const auto& group : m_groups) {
    if (group.solo.load(std::memory_order_acquire)) {
      any_group_solo = true;
      break;
    }
  }

  m_channel_solo_active.store(any_channel_solo, std::memory_order_release);
  m_group_solo_active.store(any_group_solo, std::memory_order_release);
  const bool any_solo = any_channel_solo || any_group_solo;
  m_solo_active.store(any_solo, std::memory_order_release);

  // Notify callback after state publication unless a surrounding transaction
  // owns the notification boundary.
  if (notifyCallback && m_callback) {
    m_callback->onSoloStateChanged(any_solo);
  }
}

void RoutingMatrix::updatePanLaw(RoutingChannelIndex channel_index, float pan) {
  // Constant-power pan law: L^2 + R^2 = 1
  // Center: -3 dB (0.707) on both channels
  // Hard left: 1.0 L, 0.0 R
  // Hard right: 0.0 L, 1.0 R

  // Map [-1, 1] to [0, pi/2]; callers clamp pan, which keeps the angle inside pinned::cos/sin.
  const double angle = (static_cast<double>(pan) + 1.0) * pinned::kPiOver4;

  // The far channel at a hard pan is exactly silent, as the law above states; the series
  // evaluation would leave a residue near 6e-17 there.
  const float gain_left = pan >= 1.0f ? 0.0f : static_cast<float>(pinned::cos(angle));
  const float gain_right = pan <= -1.0f ? 0.0f : static_cast<float>(pinned::sin(angle));

  m_channels[channel_index].pan_left->setTarget(gain_left);
  m_channels[channel_index].pan_right->setTarget(gain_right);
}

void RoutingMatrix::resetLogicalGroupTruePeakHistories() noexcept {
  for (auto& channel : m_channels) {
    for (auto& meter : channel.true_peak_meters) {
      meter.reset();
    }
  }
  for (auto& group : m_groups) {
    for (auto& meter : group.true_peak_meters) {
      meter.reset();
    }
    for (auto& meter : group.lane_true_peak_meters) {
      meter.reset();
    }
  }
  m_lane_tp_dirty.fill(0u);
  for (auto& meter : m_meter_state.masterTruePeakMeters()) {
    meter.reset();
  }
  for (auto& meter : m_meter_state.outputTruePeakMeters()) {
    meter.reset();
  }
}

void RoutingMatrix::processStereoMetering(const float* left, const float* right, size_t num_frames,
                                          std::array<TruePeakMeter, 2>& true_peak_meters,
                                          float& peak, float& rms,
                                          std::atomic<uint32_t>* clip_count) {
  if (num_frames == 0 || (left == nullptr && right == nullptr)) {
    for (auto& meter : true_peak_meters) {
      meter.reset();
    }
    peak = 0.0f;
    rms = 0.0f;
    return;
  }

  const int config_idx = m_active_config_idx.load(std::memory_order_acquire);
  const MeteringMode mode = m_config_buffers[config_idx].metering_mode;
  const bool true_peak_mode = (mode == MeteringMode::TruePeak);
  float peak_value = 0.0f;
  float true_peak_value = 0.0f;
  double sum_squares = 0.0;
  bool any_nonzero = false;
  bool clipped = false;

  for (size_t i = 0; i < num_frames; ++i) {
    const float left_sample = left != nullptr ? sanitizeSample(left[i]) : 0.0f;
    const float right_sample = right != nullptr ? sanitizeSample(right[i]) : 0.0f;
    const float magnitude = std::max(std::abs(left_sample), std::abs(right_sample));
    peak_value = std::max(peak_value, magnitude);
    clipped = clipped || magnitude >= 1.0f;
    any_nonzero = any_nonzero || left_sample != 0.0f || right_sample != 0.0f;
    sum_squares += static_cast<double>(left_sample) * left_sample +
                   static_cast<double>(right_sample) * right_sample;
    if (true_peak_mode) {
      if (left != nullptr) {
        true_peak_value = std::max(true_peak_value, true_peak_meters[0].process(left_sample));
      }
      if (right != nullptr) {
        true_peak_value = std::max(true_peak_value, true_peak_meters[1].process(right_sample));
      }
    }
  }
  if (clipped && clip_count != nullptr) {
    clip_count->fetch_add(1, std::memory_order_relaxed);
  }

  if (!any_nonzero) {
    for (auto& meter : true_peak_meters) {
      meter.reset();
    }
    peak_value = 0.0f;
  } else if (true_peak_mode) {
    if (left == nullptr) {
      true_peak_meters[0].reset();
    }
    if (right == nullptr) {
      true_peak_meters[1].reset();
    }
    // With a left channel the published TruePeak value is the estimator's
    // maximum. Without one the sample-peak maximum is retained, which is the
    // pre-existing behaviour of this path.
    peak_value = (left != nullptr) ? true_peak_value : std::max(peak_value, true_peak_value);
  } else {
    for (auto& meter : true_peak_meters) {
      meter.reset();
    }
  }

  if (mode == MeteringMode::LUFS && any_nonzero) {
    const double mean_square = sum_squares / static_cast<double>(num_frames * 2);
    const double lufs = mean_square > 0.0 ? -0.691 + 10.0 * std::log10(mean_square) : -100.0;
    peak_value = static_cast<float>(std::pow(10.0, lufs / 20.0));
  }

  const float rms_value =
      static_cast<float>(std::sqrt(sum_squares / static_cast<double>(num_frames * 2)));
  peak = std::isfinite(peak_value) ? peak_value : 0.0f;
  rms = std::isfinite(rms_value) ? rms_value : 0.0f;
}

void RoutingMatrix::publishChannelMeterSilence(ChannelState& channel) {
  channel.peak_level.store(0.0f, std::memory_order_release);
  channel.rms_level.store(0.0f, std::memory_order_release);
  for (auto& meter : channel.true_peak_meters) {
    meter.reset();
  }
}

bool RoutingMatrix::detectClipping(const float* buffer, size_t num_frames) const {
  constexpr float CLIPPING_THRESHOLD = 1.0f;
  for (size_t i = 0; i < num_frames; ++i) {
    const float sample = buffer[i];
    if (isFiniteSample(sample) && std::abs(sample) >= CLIPPING_THRESHOLD) {
      return true;
    }
  }
  return false;
}

float RoutingMatrix::dbToLinear(float db) const {
  if (!std::isfinite(db) || db <= -100.0f) {
    return 0.0f;
  }
  const float linear = pinned::pow10(db / 20.0f);
  return std::isfinite(linear) ? linear : 0.0f;
}

float RoutingMatrix::linearToDb(float linear) const {
  return RoutingMeterState::linearToDb(linear);
}

// ============================================================================
// ORP121 Q-05: Headroom Management
// ============================================================================

uint32_t RoutingMatrix::activeChannelCount(RoutingGroupIndex group_index) const noexcept {
  if (group_index >= kRoutingControlMaxGroups) {
    return 0u;
  }
  return m_active_channel_counts[group_index];
}

float RoutingMatrix::getHeadroomCompensation(RoutingGroupIndex group_index) const {
  // Get active config (lock-free read)
  int config_idx = m_active_config_idx.load(std::memory_order_acquire);
  const RoutingConfig& config = m_config_buffers[config_idx];

  switch (config.headroom_mode) {
  case HeadroomMode::None:
    return 1.0f;

  case HeadroomMode::PerGroup: {
    const uint32_t active = activeChannelCount(group_index);
    return active > 0 ? 1.0f / static_cast<float>(active) : 1.0f;
  }

  case HeadroomMode::Global: {
    const uint32_t active = m_total_active_channels;
    return active > 0 ? 1.0f / static_cast<float>(active) : 1.0f;
  }

  case HeadroomMode::Logarithmic: {
    // -3 dB per doubling of channels: 1/sqrt(n)
    const uint32_t active = activeChannelCount(group_index);
    return active > 0 ? 1.0f / std::sqrt(static_cast<float>(active)) : 1.0f;
  }

  default:
    return 1.0f;
  }
}

// ============================================================================
// Factory Function
// ============================================================================

std::unique_ptr<IRoutingMatrix> createRoutingMatrix() {
  return std::make_unique<RoutingMatrix>();
}

} // namespace orpheus
