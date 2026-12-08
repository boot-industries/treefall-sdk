// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <audioclient.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <orpheus/audio_driver.h>
#include <orpheus/realtime_diagnostics.h>

#include "../../../core/common/realtime_borrowed_target.h"
#include "wasapi_format_validation.h"

namespace orpheus {

class IPerformanceMonitor;

namespace detail {

enum class WASAPIRenderStatus : uint8_t {
  Ready,
  NoFrames,
  Timeout,
  DeviceInvalidated,
  BackendFailure,
};

struct WASAPIResolvedFormat {
  uint32_t sample_rate{0};
  uint16_t buffer_size{0};
  uint16_t num_outputs{0};
  bool float32{false};
  WASAPIFormatShape format_shape{};
  /// Shared-mode mix rate of the endpoint; zero when unknown.
  uint32_t device_sample_rate{0};
  /// Rate-conversion stream flags the runtime initialized the stream with.
  uint32_t stream_flags{0};
  /// `wasapi:`-prefixed identifier of the endpoint the runtime opened; empty
  /// when the runtime cannot tell.
  std::string endpoint_id;
};

/// The output shape a native request descriptor is built for.
struct WASAPIRequestLayout {
  uint16_t num_outputs{0};
  uint32_t sample_rate{0};
};

/// Testable boundary around COM/audio-client state and the worker wait path.
class IWASAPIRenderRuntime {
public:
  virtual ~IWASAPIRenderRuntime() = default;

  virtual SessionGraphError initialize(const AudioDriverConfig& requested,
                                       WASAPIResolvedFormat& resolved) = 0;
  virtual WASAPIRenderStatus start() noexcept = 0;
  virtual void signalStop() noexcept = 0;
  virtual WASAPIRenderStatus wait() noexcept = 0;
  virtual WASAPIRenderStatus getPadding(uint32_t& padding) noexcept = 0;
  virtual WASAPIRenderStatus acquire(uint32_t frames, BYTE*& device_buffer) noexcept = 0;
  virtual WASAPIRenderStatus release(uint32_t frames) noexcept = 0;
  virtual WASAPIRenderStatus stop() noexcept = 0;
  virtual void cleanup() noexcept = 0;
  virtual uint32_t bufferFrames() const noexcept = 0;
  virtual bool float32() const noexcept = 0;
  virtual uint32_t latencySamples(uint32_t sample_rate) const noexcept = 0;
  /// Called on the render thread before its first wait. The Windows runtime
  /// registers the thread with MMCSS as "Pro Audio"; returns false when that
  /// registration fails (the thread then renders at its default priority).
  virtual bool enterRenderThread() noexcept = 0;
  /// Called on the render thread after its last block, on every exit path.
  virtual void leaveRenderThread() noexcept = 0;
};

using WASAPIWorkerLauncher = std::function<std::thread(std::function<void()>)>;

std::unique_ptr<IWASAPIRenderRuntime> createWASAPIRenderRuntime();

/// Validates a byte-bounded native descriptor; failure clears shape.
bool validateWASAPINativeFormat(const void* descriptor, size_t descriptor_bytes,
                                uint16_t requested_outputs, WASAPIFormatShape& shape) noexcept;

/// Builds the self-authored request descriptor from a device mix format.
///
/// Copies the mix descriptor, rewrites the channel count and block layout for
/// the requested output count, and reconciles the inherited speaker mask with
/// that count so the request stays self-consistent. A mix format that
/// describes more channels than the request must not leave the request
/// carrying the device's speaker mask: the request would then be rejected by
/// its own validation before the device is ever asked whether it supports the
/// format. Returns false when the mix descriptor cannot describe the request.
bool buildWASAPIRequestDescriptor(const void* mix_descriptor, size_t mix_bytes,
                                  const WASAPIRequestLayout& requested,
                                  std::vector<std::byte>& request_bytes) noexcept;

} // namespace detail

class WASAPIAudioDriver final : public IAudioDriver {
public:
  WASAPIAudioDriver();
  explicit WASAPIAudioDriver(std::unique_ptr<detail::IWASAPIRenderRuntime> runtime,
                             detail::WASAPIWorkerLauncher worker_launcher = {});
  ~WASAPIAudioDriver() override;

  SessionGraphError initialize(const AudioDriverConfig& requested) override;
  SessionGraphError start(IAudioCallback* callback) override;
  SessionGraphError stop() override;
  bool isRunning() const override;
  const AudioDriverConfig& getConfig() const override;
  std::string getDriverName() const override;
  uint32_t getLatencySamples() const override;
  AudioIoTelemetry getTelemetry() const noexcept override;
  AudioDriverCapabilities getCapabilities() const override;
  SessionGraphError initializeAudioOutput(const AudioOutputRouteRequest& request) override;
  AudioIoRouteState getAudioIoRouteState() const override;
  void setPerformanceMonitor(IPerformanceMonitor* monitor) override;

private:
  void audioLoop() noexcept;
  void markTerminalFailure() noexcept;
  void recordOutputDiscontinuity() noexcept;
  void clearCallback() noexcept;
  void cleanup() noexcept;
  bool hasResources() const noexcept;

  AudioDriverConfig config_{};
  std::unique_ptr<detail::IWASAPIRenderRuntime> runtime_;
  detail::WASAPIWorkerLauncher worker_launcher_;
  std::thread thread_;
  std::vector<float> planar_storage_;
  std::vector<float*> planar_pointers_;
  detail::RealtimeBorrowedTarget<IAudioCallback> callback_target_;
  detail::RealtimeBorrowedTarget<IPerformanceMonitor> performance_monitor_target_;
  std::atomic<bool> running_{false};
  std::atomic<bool> initialized_{false};
  std::atomic<bool> reinitialize_required_{false};
  std::atomic<AudioRouteRuntimeOutcome> route_outcome_{AudioRouteRuntimeOutcome::Healthy};
  /// Cumulative for the driver instance; initialize() does not reset it.
  std::atomic<uint64_t> output_discontinuities_{0};
  uint32_t requested_sample_rate_{0};
  uint32_t requested_buffer_size_{0};
  detail::WASAPIResolvedFormat resolved_{};
};

} // namespace orpheus

#endif
