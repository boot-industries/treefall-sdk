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
  /// Nothing is known about the driver: it was listed from the registry only,
  /// or it cannot be loaded right now because another ASIO driver is open.
  Unprobed,
  Loaded,
  /// The driver could not be created or initialised, did not answer within the
  /// probe timeout, or is still stuck in an earlier probe. The driver stays
  /// listed, and the failure is never remembered: the next query probes again.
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

/// What happens to the holder of the slot when another driver asks for it.
enum class ASIOSurrender : uint8_t {
  /// The holder was not running. It released its driver and slot, and now
  /// reports a terminal `OutputRouteUnavailable` outcome until it is
  /// initialised again.
  Surrendered,
  /// The holder is running. It is never torn down by another object.
  Running,
  /// The holder is inside one of its own control calls.
  Busy,
};

/// A driver the process has open, as the catalogue sees it.
class IASIOOpenDriver {
public:
  virtual ~IASIOOpenDriver() = default;
  /// Facts captured when the driver was opened. Never touches the driver.
  virtual ASIODriverFacts liveFacts() const = 0;
  /// Called by a claimant, from its own thread, while the catalogue lock is
  /// held. Must not call back into the catalogue and must not block on the
  /// holder's own control calls.
  virtual ASIOSurrender surrenderSlot() noexcept = 0;
};

/// Output buffer size the driver offers nearest to `requested`, or 0 when the
/// range offers none. Sizes above 65535 are never chosen (the SDK's
/// `AudioDriverConfig::buffer_size` is 16 bits). A tie resolves to the larger
/// size.
uint32_t resolveASIOBufferSize(const ASIOBufferRange& range, uint32_t requested);

/// Buffer sizes worth offering a host: the driver's minimum, preferred and
/// maximum plus every power of two between them that the range allows.
std::vector<uint32_t> listASIOBufferSizes(const ASIOBufferRange& range);

/// Result of `claimASIODriverSlot`.
enum class ASIOClaim : uint8_t {
  Claimed,
  /// The current holder is running.
  HolderRunning,
  /// The current holder is inside a control call of its own.
  HolderBusy,
  /// An earlier probe of this very driver never returned; loading it again
  /// could hang the caller.
  DriverStuck,
};

/// Claims the single process-wide ASIO driver slot for the driver `clsid`.
///
/// Rule: a holder that is not running surrenders the slot to the claimant (so a
/// host can switch drivers, or change rate or buffer size, with a second
/// driver object while the first is stopped); a running holder is never torn
/// down by another object and the claim is refused. The call waits for probes
/// that are still within their timeout, so a driver is never probed while
/// another is being opened.
ASIOClaim claimASIODriverSlot(IASIOOpenDriver& driver, const std::string& clsid);
void releaseASIODriverSlot(IASIOOpenDriver& driver) noexcept;

/// Converts a string in the system ANSI code page (driver channel names and
/// error messages) to UTF-8. Text with no conversion is returned as ASCII with
/// the unconvertible bytes replaced by '?'.
std::string ansiToUtf8(const char* text);

/// One driver as the manager sees it: the device info (empty for an
/// unregistered id) and the probe state its facts came from.
struct ASIODeviceLookup {
  std::optional<AudioDeviceInfo> info;
  ASIOProbeState state = ASIOProbeState::Unprobed;
};

/// Manager-facing views of the process catalogue.
///
/// Listing (`asioDeviceInfos`, `asioEndpointCapabilities`) reads the registry
/// only and never loads driver code; every driver that is not open is listed
/// with unknown capabilities. Asking for one driver (`lookupASIODevice`,
/// `asioDeviceInfo`, `asioEndpointCapabilitiesFor`) probes it on demand when it
/// is not open: the driver is loaded on a worker thread, bounded by a timeout,
/// without holding the catalogue lock, and never while another ASIO driver is
/// open. The result is not cached: a failed or timed-out probe reports the
/// driver unavailable and the next query probes again. An open driver reports
/// its live facts and is never probed.
std::vector<AudioDeviceInfo> asioDeviceInfos();
ASIODeviceLookup lookupASIODevice(const std::string& device_id);
std::optional<AudioDeviceInfo> asioDeviceInfo(const std::string& device_id);
std::vector<AudioEndpointCapabilities> asioEndpointCapabilities();
std::optional<AudioEndpointCapabilities> asioEndpointCapabilitiesFor(const std::string& device_id);

} // namespace orpheus::detail

#endif
