// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "asio_catalog.h"

#include "asio_apartment.h"
#include "asio_driver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

constexpr std::chrono::milliseconds kDefaultProbeTimeout{5000};

/// One probe of one driver, running on a worker thread.
struct ProbeJob {
  bool done = false;
  /// The query that started the probe gave up waiting. The worker keeps
  /// running; see `factsFor`.
  bool abandoned = false;
  ASIODriverFacts facts;
};

struct ProcessState {
  /// Guards every member. It is never held while a driver is loaded or
  /// released: probes run on worker threads, and the only driver code reached
  /// under it is a stopped holder's teardown during a surrender.
  std::mutex mutex;
  /// Signalled when a probe finishes or is abandoned.
  std::condition_variable changed;
  std::shared_ptr<IASIOHostBackend> backend;
  /// Probes in progress, keyed by upper-case class id. Results are not kept.
  std::map<std::string, std::shared_ptr<ProbeJob>> probes;
  std::chrono::milliseconds probe_timeout = kDefaultProbeTimeout;
  IASIOOpenDriver* open_driver = nullptr;
  std::string open_clsid;
};

ProcessState& processState() {
  // Never destroyed: a probe thread that is stuck in a driver (see `factsFor`)
  // may outlive `main`, and must find its state intact.
  static ProcessState* const state = new ProcessState;
  return *state;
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

ASIODriverFacts failedProbe(std::string text) {
  ASIODriverFacts facts;
  facts.state = ASIOProbeState::LoadFailed;
  facts.failure = std::move(text);
  return facts;
}

/// Loads one driver on a private apartment, reads its facts and releases it.
/// Runs on a probe worker thread.
ASIODriverFacts probeEntry(IASIOHostBackend& backend, const ASIODriverEntry& entry) {
  ASIODriverFacts facts = failedProbe({});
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
        facts.failure =
            message[0] != '\0' ? ansiToUtf8(message) : "The driver failed to initialise.";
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

void runProbe(std::shared_ptr<IASIOHostBackend> backend, ASIODriverEntry entry, std::string key,
              std::shared_ptr<ProbeJob> job) {
  ASIODriverFacts facts = probeEntry(*backend, entry);
  ProcessState& state = processState();
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    job->facts = std::move(facts);
    job->done = true;
    const auto running = state.probes.find(key);
    if (running != state.probes.end() && running->second == job) {
      state.probes.erase(running);
    }
  }
  state.changed.notify_all();
}

enum class ProbeMode {
  /// Registry listing: nothing is loaded.
  Never,
  /// A host asked about this driver: probe it unless it is open.
  OnDemand,
};

/// Facts for one entry: the live facts of the open driver, otherwise (when
/// asked to) a fresh probe, otherwise nothing. Nothing is cached, so a driver
/// that failed once, or that changed since the last query, reports what it is
/// now. While any driver is open no other is loaded, and the entry stays
/// `Unprobed`.
///
/// A probe loads the driver on a worker thread and waits for it at most
/// `probe_timeout`, without holding the catalogue lock. A driver that has not
/// answered by then is reported `LoadFailed`, and its worker is abandoned: it
/// keeps running inside the driver, and holds that driver's COM object, the
/// private apartment thread, the backend and the probe job until the driver
/// returns (never, for a driver that hangs). While it is abandoned the same
/// driver is not loaded a second time (queries report it unavailable at once,
/// and opening it is refused); when the worker does return it releases the
/// driver and the next query probes afresh.
ASIODriverFacts factsFor(const std::shared_ptr<IASIOHostBackend>& backend,
                         const ASIODriverEntry& entry, ProbeMode mode) {
  ProcessState& state = processState();
  const std::string key = upperAscii(entry.clsid);
  std::unique_lock<std::mutex> lock(state.mutex);
  if (state.open_driver != nullptr && state.open_clsid == key) {
    return state.open_driver->liveFacts();
  }
  if (mode == ProbeMode::Never || state.open_driver != nullptr) {
    return {};
  }

  std::shared_ptr<ProbeJob> job;
  const auto running = state.probes.find(key);
  if (running != state.probes.end()) {
    job = running->second;
    if (job->abandoned) {
      return failedProbe("The driver is still not answering an earlier probe.");
    }
  } else {
    job = std::make_shared<ProbeJob>();
    state.probes.emplace(key, job);
    try {
      std::thread(runProbe, backend, entry, key, job).detach();
    } catch (...) {
      state.probes.erase(key);
      return failedProbe("The ASIO probe thread could not start.");
    }
  }

  state.changed.wait_for(lock, state.probe_timeout, [&job] { return job->done; });
  if (!job->done) {
    job->abandoned = true;
    lock.unlock();
    state.changed.notify_all();
    return failedProbe("The driver did not answer within the probe timeout.");
  }
  return job->facts;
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

ASIOClaim claimASIODriverSlot(IASIOOpenDriver& driver, const std::string& clsid) {
  ProcessState& state = processState();
  const std::string key = upperAscii(clsid);
  std::unique_lock<std::mutex> lock(state.mutex);
  // Probes still inside their timeout finish first (they are bounded); an
  // abandoned probe of this very driver refuses the claim instead.
  for (;;) {
    const auto same = state.probes.find(key);
    if (same != state.probes.end() && same->second->abandoned) {
      return ASIOClaim::DriverStuck;
    }
    const bool probing = std::any_of(state.probes.begin(), state.probes.end(),
                                     [](const auto& probe) { return !probe.second->abandoned; });
    if (!probing) {
      break;
    }
    state.changed.wait(lock);
  }
  if (state.open_driver != nullptr) {
    switch (state.open_driver->surrenderSlot()) {
    case ASIOSurrender::Surrendered:
      break;
    case ASIOSurrender::Running:
      return ASIOClaim::HolderRunning;
    case ASIOSurrender::Busy:
      return ASIOClaim::HolderBusy;
    }
  }
  state.open_driver = &driver;
  state.open_clsid = key;
  return ASIOClaim::Claimed;
}

void releaseASIODriverSlot(IASIOOpenDriver& driver) noexcept {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.open_driver == &driver) {
    state.open_driver = nullptr;
    state.open_clsid.clear();
  }
}

std::string ansiToUtf8(const char* text) {
  if (text == nullptr || text[0] == '\0') {
    return {};
  }
  const int wide_size = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
  if (wide_size > 1) {
    std::wstring wide(static_cast<size_t>(wide_size), L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, text, -1, wide.data(), wide_size) > 0) {
      const int size =
          WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_size - 1, nullptr, 0, nullptr, nullptr);
      if (size > 0) {
        std::string result(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_size - 1, result.data(), size, nullptr,
                            nullptr);
        return result;
      }
    }
  }
  std::string ascii;
  for (const char* cursor = text; *cursor != '\0'; ++cursor) {
    ascii.push_back(static_cast<unsigned char>(*cursor) < 0x80 ? *cursor : '?');
  }
  return ascii;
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
  state.probes.clear();
  state.probe_timeout = kDefaultProbeTimeout;
}

void setASIOProbeTimeoutForTesting(std::chrono::milliseconds timeout) {
  ProcessState& state = processState();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.probe_timeout = timeout;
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
      channel_facts.name = ansiToUtf8(info.name);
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
    devices.push_back(makeDeviceInfo(entry, factsFor(backend, entry, ProbeMode::Never)));
  }
  return devices;
}

ASIODeviceLookup lookupASIODevice(const std::string& device_id) {
  const auto backend = asioProcessBackend();
  const auto entry = findEntry(*backend, device_id);
  if (!entry) {
    return {};
  }
  const ASIODriverFacts facts = factsFor(backend, *entry, ProbeMode::OnDemand);
  return {makeDeviceInfo(*entry, facts), facts.state};
}

std::optional<AudioDeviceInfo> asioDeviceInfo(const std::string& device_id) {
  return lookupASIODevice(device_id).info;
}

std::vector<AudioEndpointCapabilities> asioEndpointCapabilities() {
  const auto backend = asioProcessBackend();
  std::vector<AudioEndpointCapabilities> endpoints;
  for (const ASIODriverEntry& entry : backend->installedDrivers()) {
    endpoints.push_back(makeEndpoint(entry, factsFor(backend, entry, ProbeMode::Never)));
  }
  return endpoints;
}

std::optional<AudioEndpointCapabilities> asioEndpointCapabilitiesFor(const std::string& device_id) {
  const auto backend = asioProcessBackend();
  const auto entry = findEntry(*backend, device_id);
  if (!entry) {
    return std::nullopt;
  }
  return makeEndpoint(*entry, factsFor(backend, *entry, ProbeMode::OnDemand));
}

} // namespace orpheus::detail

#endif
