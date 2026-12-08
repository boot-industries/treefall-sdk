// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "asio_catalog.h"

#include "asio_apartment.h"
#include "asio_driver.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace orpheus::detail {

namespace {

constexpr int64_t kMaxBufferFrames = std::numeric_limits<uint16_t>::max();
constexpr char kDeviceIdPrefix[] = "asio:";

std::string upperAscii(std::string value) {
  for (char& character : value) {
    if (character >= 'a' && character <= 'z') {
      character = static_cast<char>(character - 'a' + 'A');
    }
  }
  return value;
}

struct ProcessState {
  /// Guards every member and serialises a probe against the claim of the open
  /// slot: a driver is never probed while another is open or being opened.
  std::mutex mutex;
  std::shared_ptr<IASIOHostBackend> backend;
  /// Probe results keyed by upper-case class id.
  std::map<std::string, ASIODriverFacts> cache;
  IASIOOpenDriver* open_driver = nullptr;
  std::string open_clsid;
};

ProcessState& processState() {
  static ProcessState state;
  return state;
}

/// Sizes a range with no arithmetic step offers: its limits, the preferred
/// size, and (granularity -1) the powers of two in between. Sorted, unique,
/// within [minimum, min(maximum, 65535)].
std::vector<uint32_t> sizesWithoutStep(const ASIOBufferRange& range, bool include_powers) {
  std::vector<uint32_t> sizes;
  const int64_t low = range.minimum;
  const int64_t high = std::min<int64_t>(range.maximum, kMaxBufferFrames);
  if (low <= 0 || high < low) {
    return sizes;
  }
  const auto add = [&](int64_t value) {
    if (value >= low && value <= high) {
      sizes.push_back(static_cast<uint32_t>(value));
    }
  };
  add(low);
  add(range.maximum);
  add(range.preferred);
  if (include_powers) {
    for (int64_t power = 1; power <= high; power *= 2) {
      add(power);
    }
  }
  std::sort(sizes.begin(), sizes.end());
  sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
  return sizes;
}

bool hasStep(const ASIOBufferRange& range) {
  return range.granularity > 0;
}

AudioEndpointAvailability availabilityOf(const ASIODriverFacts& facts) {
  switch (facts.state) {
  case ASIOProbeState::Loaded: {
    const bool usable =
        std::any_of(facts.outputs.begin(), facts.outputs.end(),
                    [](const ASIOChannelFacts& channel) { return channel.supported; });
    return usable ? AudioEndpointAvailability::Available
                  : AudioEndpointAvailability::FormatUnavailable;
  }
  case ASIOProbeState::LoadFailed:
    return AudioEndpointAvailability::Unavailable;
  case ASIOProbeState::Unprobed:
    break;
  }
  return AudioEndpointAvailability::Unknown;
}

ASIODriverFacts probeEntry(IASIOHostBackend& backend, const ASIODriverEntry& entry) {
  ASIODriverFacts facts;
  facts.state = ASIOProbeState::LoadFailed;
  try {
    ASIOApartment apartment;
    if (!apartment.ready()) {
      facts.failure = "COM could not be initialised for the ASIO probe.";
      return facts;
    }
    apartment.run([&backend, &entry, &facts] {
      IASIO* driver = nullptr;
      const HRESULT created = backend.createDriver(entry, driver);
      if (FAILED(created) || driver == nullptr) {
        facts.error = static_cast<int32_t>(created);
        facts.failure = "The driver could not be created.";
        return;
      }
      if (driver->init(backend.systemHandle()) == ASIOFalse) {
        char message[128] = {};
        driver->getErrorMessage(message);
        message[sizeof(message) - 1] = '\0';
        facts.failure = message[0] != '\0' ? message : "The driver failed to initialise.";
      } else {
        const int32_t error = probeLoadedASIODriver(*driver, facts);
        if (error != 0) {
          facts.error = error;
          facts.failure = "The driver did not answer its capability queries.";
        } else {
          facts.state = ASIOProbeState::Loaded;
        }
      }
      driver->Release();
    });
  } catch (...) {
    facts.state = ASIOProbeState::LoadFailed;
    facts.failure = "The ASIO probe could not run.";
  }
  return facts;
}

/// Facts for one entry: the live facts of the open driver, a cached probe, or a
/// new probe when no driver is open. While any driver is open nothing else is
/// loaded, so an unprobed entry stays Unprobed (and uncached) until it can be.
ASIODriverFacts factsFor(const std::shared_ptr<IASIOHostBackend>& backend,
                         const ASIODriverEntry& entry) {
  ProcessState& state = processState();
  const std::string key = upperAscii(entry.clsid);
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.open_driver != nullptr && state.open_clsid == key) {
    return state.open_driver->liveFacts();
  }
  const auto cached = state.cache.find(key);
  if (cached != state.cache.end()) {
    return cached->second;
  }
  if (state.open_driver != nullptr) {
    return {};
  }
  ASIODriverFacts facts = probeEntry(*backend, entry);
  state.cache[key] = facts;
  return facts;
}

AudioDeviceInfo makeDeviceInfo(const ASIODriverEntry& entry, const ASIODriverFacts& facts) {
  AudioDeviceInfo info{};
  info.deviceId = kDeviceIdPrefix + entry.clsid;
  info.name = entry.name;
  info.driverType = "ASIO";
  info.isDefaultDevice = false;
  info.minChannels = 0;
  info.maxChannels = 0;
  if (facts.state == ASIOProbeState::Loaded) {
    const auto usable = static_cast<uint32_t>(
        std::count_if(facts.outputs.begin(), facts.outputs.end(),
                      [](const ASIOChannelFacts& channel) { return channel.supported; }));
    info.minChannels = usable > 0 ? 1 : 0;
    info.maxChannels = usable;
    if (usable > 0) {
      info.supportedSampleRates = facts.sample_rates;
      info.supportedBufferSizes = listASIOBufferSizes(facts.buffer_range);
    }
  }
  return info;
}

AudioEndpointCapabilities makeEndpoint(const ASIODriverEntry& entry, const ASIODriverFacts& facts) {
  AudioEndpointCapabilities endpoint;
  endpoint.device_id = kDeviceIdPrefix + entry.clsid;
  endpoint.display_name = entry.name;
  endpoint.availability = availabilityOf(facts);
  endpoint.supports_output = endpoint.availability == AudioEndpointAvailability::Available;
  if (endpoint.supports_output) {
    for (const ASIOChannelFacts& channel : facts.outputs) {
      if (channel.supported) {
        endpoint.output_channels.push_back(
            {channel.index, endpoint.device_id + ":output:" + std::to_string(channel.index),
             channel.name});
      }
    }
    endpoint.supported_sample_rates = facts.sample_rates;
    endpoint.supported_buffer_sizes = listASIOBufferSizes(facts.buffer_range);
    endpoint.nominal_sample_rate = facts.current_sample_rate;
    endpoint.current_buffer_size = facts.current_buffer_size;
  }
  endpoint.is_running_somewhere = facts.open_in_process;
  return endpoint;
}

std::optional<ASIODriverEntry> findEntry(IASIOHostBackend& backend, const std::string& device_id) {
  if (device_id.rfind(kDeviceIdPrefix, 0) != 0) {
    return std::nullopt;
  }
  const std::string key = upperAscii(device_id.substr(sizeof(kDeviceIdPrefix) - 1));
  for (ASIODriverEntry& entry : backend.installedDrivers()) {
    if (upperAscii(entry.clsid) == key) {
      return std::move(entry);
    }
  }
  return std::nullopt;
}

} // namespace

uint32_t resolveASIOBufferSize(const ASIOBufferRange& range, uint32_t requested) {
  const int64_t low = range.minimum;
  const int64_t high = std::min<int64_t>(range.maximum, kMaxBufferFrames);
  if (low <= 0 || high < low) {
    return 0;
  }
  const int64_t wanted = std::clamp<int64_t>(requested, low, high);
  if (hasStep(range)) {
    const int64_t step = range.granularity;
    const int64_t below = low + ((wanted - low) / step) * step;
    const int64_t above = below + step;
    if (above > high || wanted == below) {
      return static_cast<uint32_t>(below);
    }
    return static_cast<uint32_t>((wanted - below) < (above - wanted) ? below : above);
  }
  const std::vector<uint32_t> sizes = sizesWithoutStep(range, range.granularity == -1);
  if (sizes.empty()) {
    return 0;
  }
  uint32_t best = sizes.front();
  int64_t best_distance = std::abs(static_cast<int64_t>(best) - wanted);
  for (const uint32_t size : sizes) {
    const int64_t distance = std::abs(static_cast<int64_t>(size) - wanted);
    if (distance <= best_distance) {
      best = size;
      best_distance = distance;
    }
  }
  return best;
}

std::vector<uint32_t> listASIOBufferSizes(const ASIOBufferRange& range) {
  if (!hasStep(range)) {
    return sizesWithoutStep(range, range.granularity == -1);
  }
  std::vector<uint32_t> sizes = sizesWithoutStep(range, false);
  const int64_t high = std::min<int64_t>(range.maximum, kMaxBufferFrames);
  for (int64_t power = 1; power <= high; power *= 2) {
    if (power >= range.minimum && (power - range.minimum) % range.granularity == 0) {
      sizes.push_back(static_cast<uint32_t>(power));
    }
  }
  std::sort(sizes.begin(), sizes.end());
  sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
  return sizes;
}

bool claimASIODriverSlot(IASIOOpenDriver& driver, const std::string& clsid) {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.open_driver != nullptr) {
    return false;
  }
  state.open_driver = &driver;
  state.open_clsid = upperAscii(clsid);
  return true;
}

void releaseASIODriverSlot(IASIOOpenDriver& driver) noexcept {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.open_driver == &driver) {
    state.open_driver = nullptr;
    state.open_clsid.clear();
  }
}

void rememberASIODriverFacts(const std::string& clsid, const ASIODriverFacts& facts) {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  ASIODriverFacts stored = facts;
  stored.open_in_process = false;
  state.cache[upperAscii(clsid)] = std::move(stored);
}

std::shared_ptr<IASIOHostBackend> asioProcessBackend() {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.backend) {
    state.backend = createSystemASIOBackend();
  }
  return state.backend;
}

void setASIOBackendForTesting(std::shared_ptr<IASIOHostBackend> backend) {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.backend = std::move(backend);
  state.cache.clear();
}

int32_t probeLoadedASIODriver(IASIO& driver, ASIODriverFacts& facts) {
  long inputs = 0;
  long outputs = 0;
  const ASIOError channel_error = driver.getChannels(&inputs, &outputs);
  if (channel_error != ASE_OK) {
    return static_cast<int32_t>(channel_error);
  }
  const long output_count = std::clamp<long>(outputs, 0, std::numeric_limits<uint16_t>::max());
  facts.outputs.clear();
  facts.outputs.reserve(static_cast<size_t>(output_count));
  for (long channel = 0; channel < output_count; ++channel) {
    ASIOChannelInfo info = {};
    info.channel = channel;
    info.isInput = ASIOFalse;
    ASIOChannelFacts channel_facts;
    channel_facts.index = static_cast<uint16_t>(channel);
    if (driver.getChannelInfo(&info) == ASE_OK) {
      info.name[sizeof(info.name) - 1] = '\0';
      channel_facts.name = info.name;
      channel_facts.sample_type = static_cast<int32_t>(info.type);
      channel_facts.supported = asioOutputFormatFor(channel_facts.sample_type).has_value();
    }
    if (channel_facts.name.empty()) {
      channel_facts.name = "Output " + std::to_string(channel + 1);
    }
    facts.outputs.push_back(std::move(channel_facts));
  }

  facts.sample_rates.clear();
  for (const uint32_t rate : kASIOProbeSampleRates) {
    if (driver.canSampleRate(static_cast<ASIOSampleRate>(rate)) == ASE_OK) {
      facts.sample_rates.push_back(rate);
    }
  }
  ASIOSampleRate current = 0;
  facts.current_sample_rate = 0;
  if (driver.getSampleRate(&current) == ASE_OK && current >= 1.0 && current < 4.0e9) {
    facts.current_sample_rate = static_cast<uint32_t>(std::llround(current));
    if (std::find(facts.sample_rates.begin(), facts.sample_rates.end(),
                  facts.current_sample_rate) == facts.sample_rates.end()) {
      facts.sample_rates.push_back(facts.current_sample_rate);
      std::sort(facts.sample_rates.begin(), facts.sample_rates.end());
    }
  }

  long minimum = 0;
  long maximum = 0;
  long preferred = 0;
  long granularity = 0;
  const ASIOError size_error = driver.getBufferSize(&minimum, &maximum, &preferred, &granularity);
  if (size_error != ASE_OK) {
    return static_cast<int32_t>(size_error);
  }
  facts.buffer_range = {static_cast<int32_t>(minimum), static_cast<int32_t>(maximum),
                        static_cast<int32_t>(preferred), static_cast<int32_t>(granularity)};
  facts.current_buffer_size = preferred > 0 ? static_cast<uint32_t>(preferred) : 0;
  return 0;
}

std::vector<AudioDeviceInfo> asioDeviceInfos() {
  const auto backend = asioProcessBackend();
  std::vector<AudioDeviceInfo> devices;
  for (const ASIODriverEntry& entry : backend->installedDrivers()) {
    devices.push_back(makeDeviceInfo(entry, factsFor(backend, entry)));
  }
  return devices;
}

std::optional<AudioDeviceInfo> asioDeviceInfo(const std::string& device_id) {
  const auto backend = asioProcessBackend();
  const auto entry = findEntry(*backend, device_id);
  if (!entry) {
    return std::nullopt;
  }
  return makeDeviceInfo(*entry, factsFor(backend, *entry));
}

std::vector<AudioEndpointCapabilities> asioEndpointCapabilities() {
  const auto backend = asioProcessBackend();
  std::vector<AudioEndpointCapabilities> endpoints;
  for (const ASIODriverEntry& entry : backend->installedDrivers()) {
    endpoints.push_back(makeEndpoint(entry, factsFor(backend, entry)));
  }
  return endpoints;
}

std::optional<AudioEndpointCapabilities> asioEndpointCapabilitiesFor(const std::string& device_id) {
  const auto backend = asioProcessBackend();
  const auto entry = findEntry(*backend, device_id);
  if (!entry) {
    return std::nullopt;
  }
  return makeEndpoint(*entry, factsFor(backend, *entry));
}

} // namespace orpheus::detail

#endif
