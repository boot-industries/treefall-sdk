// SPDX-License-Identifier: MIT
#pragma once

#ifdef _WIN32

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <orpheus/audio_driver_manager.h>

namespace orpheus::detail {

/// One ASIO driver registered on the machine (`HKLM\SOFTWARE\ASIO\<name>`).
struct ASIODriverEntry {
  /// Registry key name; the display name.
  std::string name;
  /// Canonical `{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}` driver class id. The
  /// device identifier is `asio:` followed by this string.
  std::string clsid;
  /// Registry `Description` value; empty when the driver registers none.
  std::string description;
};

/// The buffer-size limits an ASIO driver reports (`getBufferSize`).
struct ASIOBufferRange {
  int32_t minimum = 0;
  int32_t maximum = 0;
  int32_t preferred = 0;
  /// Positive: sizes are `minimum + k * granularity`. -1: powers of two. 0: only
  /// the minimum, maximum and preferred sizes.
  int32_t granularity = 0;
};

/// One physical output channel of a driver.
struct ASIOChannelFacts {
  uint16_t index = 0;
  std::string name;
  /// `ASIOSampleType` the driver reports for the channel.
  int32_t sample_type = -1;
  /// True when the backend can convert float audio to `sample_type`.
  bool supported = false;
};

enum class ASIOProbeState : uint8_t {
  /// Not loaded in this process yet, or not loadable right now because another
  /// driver is open. Nothing is known about the driver.
  Unprobed,
  Loaded,
  /// The driver could not be created or initialised. It stays listed.
  LoadFailed,
};

/// Facts one driver reported while it was loaded.
struct ASIODriverFacts {
  ASIOProbeState state = ASIOProbeState::Unprobed;
  /// `HRESULT` of a failed load, or the `ASIOError` of a failed query; 0 when
  /// the failure carries no code.
  int32_t error = 0;
  std::string failure;
  /// Every physical output channel, including channels whose sample type the
  /// backend cannot convert (see `ASIOChannelFacts::supported`).
  std::vector<ASIOChannelFacts> outputs;
  std::vector<uint32_t> sample_rates;
  uint32_t current_sample_rate = 0;
  ASIOBufferRange buffer_range;
  /// Buffer size the driver prefers; the active buffer size for an open driver.
  uint32_t current_buffer_size = 0;
  /// True when these are the live facts of the driver this process has open.
  bool open_in_process = false;
};

/// A driver the process has open, as the catalogue sees it.
class IASIOOpenDriver {
public:
  virtual ~IASIOOpenDriver() = default;
  /// Facts captured when the driver was opened. Never touches the driver.
  virtual ASIODriverFacts liveFacts() const = 0;
};

/// Output buffer size the driver offers nearest to `requested`, or 0 when the
/// range offers none. Sizes above 65535 are never chosen (the SDK's
/// `AudioDriverConfig::buffer_size` is 16 bits). A tie resolves to the larger
/// size.
uint32_t resolveASIOBufferSize(const ASIOBufferRange& range, uint32_t requested);

/// Buffer sizes worth offering a host: the driver's minimum, preferred and
/// maximum plus every power of two between them that the range allows.
std::vector<uint32_t> listASIOBufferSizes(const ASIOBufferRange& range);

/// Claims the single process-wide ASIO driver slot. False when another driver
/// holds it. `clsid` names the driver being opened.
bool claimASIODriverSlot(IASIOOpenDriver& driver, const std::string& clsid);
void releaseASIODriverSlot(IASIOOpenDriver& driver) noexcept;
/// Replaces the cached probe result of one driver (a successful open knows
/// more than a failed probe did).
void rememberASIODriverFacts(const std::string& clsid, const ASIODriverFacts& facts);

/// Manager-facing views of the process catalogue. Scanning the registry is
/// cheap and runs on every call; a driver is loaded and probed once per
/// process, and never while another driver is open.
std::vector<AudioDeviceInfo> asioDeviceInfos();
std::optional<AudioDeviceInfo> asioDeviceInfo(const std::string& device_id);
std::vector<AudioEndpointCapabilities> asioEndpointCapabilities();
std::optional<AudioEndpointCapabilities> asioEndpointCapabilitiesFor(const std::string& device_id);

} // namespace orpheus::detail

#endif
