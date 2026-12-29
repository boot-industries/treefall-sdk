// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/errors.h>
#include <orpheus/export.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace orpheus {

// Forward declaration
class IAudioDriver;

/// Direction of a physical hardware endpoint.
enum class AudioEndpointDirection : uint8_t { Input, Output };

/// Endpoint availability on the current host.
enum class AudioEndpointAvailability : uint8_t {
  Available,
  Unavailable,
  PermissionDenied,
  FormatUnavailable,
  Unknown,
};

/// One physical endpoint channel.
struct AudioChannelDescriptor {
  uint16_t device_index = 0;
  std::string stable_id;
  std::string display_name;
};

/// Direction-specific endpoint capability facts.
///
/// `device_id` is a persistent backend identifier suitable for route
/// selection; `display_name` is presentation-only. The manager may report a
/// device that supports either or both directions.
struct AudioEndpointCapabilities {
  std::string device_id;
  std::string display_name;
  AudioEndpointAvailability availability = AudioEndpointAvailability::Unknown;
  bool is_default_input = false;
  bool is_default_output = false;
  bool supports_input = false;
  bool supports_output = false;
  std::vector<AudioChannelDescriptor> input_channels;
  std::vector<AudioChannelDescriptor> output_channels;
  std::vector<uint32_t> supported_sample_rates;
  std::vector<uint32_t> supported_buffer_sizes;
  uint32_t nominal_sample_rate = 0;
  uint32_t current_buffer_size = 0;
  bool is_running_somewhere = false;
};

/// Outcome of the platform's native endpoint query (CoreAudio on macOS, WASAPI
/// on Windows).
enum class AudioEndpointQueryStatus : uint8_t {
  Succeeded,   ///< The native query ran; zero native endpoints is a valid answer
  Unavailable, ///< No native endpoint query in this build, on this platform or in this manager
  Failed,      ///< The native query failed at runtime; native endpoints may be missing
};

/// An endpoint list together with the outcome of the native query behind it.
struct AudioEndpointEnumeration {
  /// Exactly what enumerateEndpointCapabilities() returns: the Dummy endpoint
  /// first, then the native endpoints the query delivered, then optional
  /// vendor backends.
  std::vector<AudioEndpointCapabilities> endpoints;
  /// Whether the native query ran. A Dummy-only list with Succeeded means the
  /// system has no native endpoints; with Failed it means the query failed.
  AudioEndpointQueryStatus native_status = AudioEndpointQueryStatus::Unavailable;
};

/// Audio device information
struct AudioDeviceInfo {
  std::string deviceId;                       ///< Unique device identifier
  std::string name;                           ///< Human-readable device name
  std::string driverType;                     ///< "CoreAudio", "ASIO", "WASAPI", "ALSA", "Dummy"
  uint32_t minChannels;                       ///< Minimum output channels
  uint32_t maxChannels;                       ///< Maximum output channels
  std::vector<uint32_t> supportedSampleRates; ///< e.g., {44100, 48000, 96000}
  std::vector<uint32_t> supportedBufferSizes; ///< e.g., {128, 256, 512, 1024}
  bool isDefaultDevice;                       ///< true if system default
};

/// Audio driver manager for device enumeration and selection
///
/// This interface provides runtime audio device enumeration, configuration,
/// and hot-swap capabilities for the Treefall SDK.
///
/// Thread Safety:
/// - enumerateDevices(), getDeviceInfo(): control/UI thread only
/// - setActiveDevice(): serialized control-side transitions; not realtime-safe
/// - getCurrentDevice(), getCurrentSampleRate(), getCurrentBufferSize(),
///   getActiveDriver(): thread-safe to obtain, independently sampled state
/// - setDeviceChangeCallback(): control/UI thread only
/// - Hosts must exclude external calls and borrowed-driver use during destruction.
/// Platform Support:
/// - macOS: CoreAudio device enumeration
/// - Windows: WASAPI shared-mode device enumeration and playback
/// - Linux: no released device backend; dummy/offline only
/// - All platforms: Dummy driver (for testing)
class IAudioDriverManager {
public:
  virtual ~IAudioDriverManager() = default;

  /// Enumerate all available audio devices
  ///
  /// This method queries the system for all available audio output devices,
  /// including the dummy driver (always available for testing).
  ///
  /// @return Vector of device info structures
  /// @note This may block briefly (10-100ms) while querying hardware
  /// @note Dummy driver is always included as first device
  virtual std::vector<AudioDeviceInfo> enumerateDevices() = 0;

  /// Get detailed information about specific device
  ///
  /// @param deviceId Device identifier from enumerateDevices()
  /// @return Device info, or std::nullopt if device not found
  /// @note Control thread/UI thread only; device enumeration may query hardware.
  virtual std::optional<AudioDeviceInfo> getDeviceInfo(const std::string& deviceId) = 0;

  /// Set active audio device (transactional hot-swap)
  ///
  /// A candidate is created and initialized before the current driver is
  /// stopped. Candidate failure leaves the current driver and metadata unchanged.
  /// Stop failure retains the old pointer and metadata, but does not guarantee
  /// that the backend is still usable. On success ownership and metadata are
  /// published together, then the change callback runs outside both manager locks.
  ///
  /// Device transitions and destruction are serialized separately from state
  /// getters. Enumeration, factory creation, initialization, backend configuration
  /// queries and stop do not hold the state mutex, so getters can observe the
  /// previous publication while those operations are in progress. Backend calls
  /// and OS scheduling have no universal latency bound. Recursive device changes
  /// from a factory or backend operation are not supported; reentrant getters are.
  ///
  /// @param deviceId Device identifier
  /// @param sampleRate Desired sample rate (must be in supportedSampleRates)
  /// @param bufferSize Desired buffer size (must be in supportedBufferSizes)
  /// @return SessionGraphError::OK on success
  /// @warning A successful switch stops the old driver; hosts restart playback
  ///          explicitly using the newly borrowed driver.
  virtual SessionGraphError setActiveDevice(const std::string& deviceId, uint32_t sampleRate,
                                            uint32_t bufferSize) = 0;

  /// Get currently active device

  ///
  /// @return Device ID, or std::nullopt if no device active
  /// @note Thread-safe, can be called from any thread
  virtual std::optional<std::string> getCurrentDevice() const = 0;

  /// Get current sample rate
  ///
  /// @return Current sample rate in Hz (e.g., 48000)
  /// @note Thread-safe, can be called from any thread
  virtual uint32_t getCurrentSampleRate() const = 0;

  /// Get current buffer size
  ///
  /// @return Current buffer size in frames (e.g., 512)
  /// @note Thread-safe, can be called from any thread
  virtual uint32_t getCurrentBufferSize() const = 0;

  /// Register a callback invoked after a successful setActiveDevice().
  ///
  /// The callback runs on the thread that called setActiveDevice(), after the
  /// transition completes. It is not a hot-plug notification: use
  /// setEndpointChangeCallback() to learn that devices were added or removed.
  ///
  /// @param callback Function called after each successful device change
  /// @note Only one callback can be registered at a time
  /// @note Pass nullptr to unregister callback
  virtual void setDeviceChangeCallback(std::function<void()> callback) = 0;

  /// Get the currently active audio driver instance
  ///
  /// @return Borrowed pointer to the active driver, or nullptr if no device active
  /// @note The pointer is thread-safe to obtain but is not a lifetime lease.
  ///       Synchronize its use with setActiveDevice() and destruction, and do not
  ///       retain it across a possible replacement. A retained pointer after stop
  ///       failure is not evidence of a usable backend.
  virtual IAudioDriver* getActiveDriver() = 0;
  /// Enumerate direction-specific endpoint capabilities. Control thread only.
  virtual std::vector<AudioEndpointCapabilities> enumerateEndpointCapabilities() {
    return {};
  }

  /// Find one endpoint by stable backend device ID.
  virtual std::optional<AudioEndpointCapabilities>
  getEndpointCapabilities(const std::string& deviceId) {
    (void)deviceId;
    return std::nullopt;
  }

  /// Notify the host that endpoint discovery may have changed. The callback is
  /// notification-only; hosts re-enumerate on their control/message thread.
  ///
  /// On CoreAudio and WASAPI the callback executes on an internal control
  /// worker, never the CoreAudio property-listener thread, the MMDevice
  /// notification thread or an audio callback. It may replace or unregister
  /// itself, or destroy the manager.
  ///
  /// On Windows a burst of device notifications (unplugging one device raises
  /// several) is coalesced into one callback after a short quiet period.
  /// Plugging, unplugging, a device state change, a default render device
  /// change and a device format change all notify; capture-only changes may
  /// notify too. Replacing the callback waits for one in flight, and clearing
  /// it joins the worker, so neither returns while the previous callback runs
  /// (unless called from that callback). When the system refuses the
  /// notification registration no notification is delivered; the next call to
  /// this method retries the registration.
  virtual void setEndpointChangeCallback(std::function<void()> callback) {
    (void)callback;
  }

  /// Enumerate endpoint capabilities and report whether the native query
  /// succeeded. Control thread only.
  ///
  /// `endpoints` equals what enumerateEndpointCapabilities() returns at the
  /// same moment; `native_status` tells success with zero native endpoints
  /// apart from a failed native query. Optional vendor backends never change
  /// the status. The default body reports Unavailable for managers implemented
  /// outside the SDK.
  virtual AudioEndpointEnumeration enumerateEndpointCapabilitiesWithStatus() {
    AudioEndpointEnumeration enumeration;
    enumeration.endpoints = enumerateEndpointCapabilities();
    return enumeration;
  }
};

/// Create driver manager instance
///
/// This factory function creates a platform-specific audio driver manager
/// that enumerates and manages audio devices on the current platform.
///
/// @return Unique pointer to driver manager instance
ORPHEUS_API std::unique_ptr<IAudioDriverManager> createAudioDriverManager();

} // namespace orpheus
