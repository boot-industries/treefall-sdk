// SPDX-License-Identifier: MIT
#include "coreaudio/coreaudio_endpoint_catalog.h"
#include "wasapi/wasapi_endpoint_catalog.h"
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
#include "coreaudio/coreaudio_endpoint_monitor.h"
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
#include "wasapi/wasapi_device_format.h"
#include "wasapi/wasapi_endpoint_monitor.h"
#include "wasapi/wasapi_text.h"
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
#include "asio/asio_catalog.h"
#endif

#include <orpheus/audio_driver.h>
#include <orpheus/audio_driver_manager.h>
#include <orpheus/routing_matrix.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
#include <CoreAudio/CoreAudio.h>
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <propkeydef.h>

#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#endif

namespace orpheus {

namespace {

bool isSampleRateSupported(const std::vector<uint32_t>& supported, uint32_t rate) {
  return std::find(supported.begin(), supported.end(), rate) != supported.end();
}

bool isBufferSizeSupported(const std::vector<uint32_t>& supported, uint32_t size) {
  return std::find(supported.begin(), supported.end(), size) != supported.end();
}

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
// Holds the multithreaded apartment for the lifetime of the object. The caller
// may be a thread that never initialized COM or one in a single-threaded
// apartment (a JUCE host), so enumeration never pairs CoInitializeEx with
// CoUninitialize on that thread: it keeps the MTA alive and uses it directly.
class ScopedMtaUsage {
public:
  ScopedMtaUsage() {
    if (FAILED(CoIncrementMTAUsage(&m_cookie))) {
      m_cookie = nullptr;
    }
  }
  ~ScopedMtaUsage() {
    if (m_cookie != nullptr) {
      CoDecrementMTAUsage(m_cookie);
    }
  }
  ScopedMtaUsage(const ScopedMtaUsage&) = delete;
  ScopedMtaUsage& operator=(const ScopedMtaUsage&) = delete;

  bool held() const {
    return m_cookie != nullptr;
  }

private:
  CO_MTA_USAGE_COOKIE m_cookie{nullptr};
};

template <typename T> struct ComRelease {
  void operator()(T* object) const noexcept {
    object->Release();
  }
};
template <typename T> using ComPtr = std::unique_ptr<T, ComRelease<T>>;

struct CoTaskMemRelease {
  void operator()(void* memory) const noexcept {
    CoTaskMemFree(memory);
  }
};
template <typename T> using CoTaskMemPtr = std::unique_ptr<T, CoTaskMemRelease>;

void appendUnique(std::vector<uint32_t>& values, uint32_t value) {
  if (value > 0 && std::find(values.begin(), values.end(), value) == values.end()) {
    values.push_back(value);
  }
}

detail::WasapiFormatReading readFormat(const WAVEFORMATEX& format) {
  return {static_cast<uint32_t>(format.nChannels), static_cast<uint32_t>(format.nSamplesPerSec)};
}

// The shared-mode device format the endpoint stores. It is readable without
// activating the endpoint, so it survives an endpoint another application
// holds or a driver that refuses activation.
detail::WasapiFormatReading readDeviceFormatProperty(IPropertyStore& properties) {
  detail::WasapiFormatReading reading;
  PROPVARIANT value;
  PropVariantInit(&value);
  if (SUCCEEDED(properties.GetValue(detail::kWasapiDeviceFormatKey, &value)) &&
      value.vt == VT_BLOB && value.blob.cbSize >= sizeof(WAVEFORMATEX) &&
      value.blob.pBlobData != nullptr) {
    WAVEFORMATEX format;
    std::memcpy(&format, value.blob.pBlobData, sizeof(format));
    reading = readFormat(format);
  }
  PropVariantClear(&value);
  return reading;
}

// Rates the engine confirms for the endpoint's mix format, one query each.
std::vector<uint32_t> probeSharedSampleRates(IAudioClient& client, const WAVEFORMATEX& mix_format) {
  constexpr std::array<uint32_t, 6> sample_rates = {44100, 48000, 88200, 96000, 176400, 192000};
  std::vector<uint32_t> verified;
  const size_t format_bytes = sizeof(WAVEFORMATEX) + mix_format.cbSize;
  std::vector<unsigned char> candidate_bytes(format_bytes);
  std::memcpy(candidate_bytes.data(), &mix_format, format_bytes);
  auto* candidate_format = reinterpret_cast<WAVEFORMATEX*>(candidate_bytes.data());
  for (const uint32_t sample_rate : sample_rates) {
    candidate_format->nSamplesPerSec = sample_rate;
    candidate_format->nAvgBytesPerSec = sample_rate * candidate_format->nBlockAlign;
    WAVEFORMATEX* closest = nullptr;
    if (client.IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, candidate_format, &closest) == S_OK) {
      appendUnique(verified, sample_rate);
    }
    CoTaskMemFree(closest);
  }
  return verified;
}

void readEnginePeriods(IAudioClient& client, const WAVEFORMATEX& mix_format,
                       detail::WasapiEndpointReadings& readings) {
  IAudioClient3* raw_client3 = nullptr;
  if (SUCCEEDED(
          client.QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&raw_client3))) &&
      raw_client3 != nullptr) {
    const ComPtr<IAudioClient3> client3(raw_client3);
    UINT32 default_frames = 0;
    UINT32 fundamental_frames = 0;
    UINT32 minimum_frames = 0;
    UINT32 maximum_frames = 0;
    if (SUCCEEDED(client3->GetSharedModeEnginePeriod(
            &mix_format, &default_frames, &fundamental_frames, &minimum_frames, &maximum_frames))) {
      appendUnique(readings.buffer_sizes, minimum_frames);
      appendUnique(readings.buffer_sizes, default_frames);
      appendUnique(readings.buffer_sizes, maximum_frames);
      readings.default_period_frames = default_frames;
      readings.minimum_period_frames = minimum_frames;
    }
  }
  if (readings.buffer_sizes.empty()) {
    REFERENCE_TIME default_period = 0;
    REFERENCE_TIME minimum_period = 0;
    if (SUCCEEDED(client.GetDevicePeriod(&default_period, &minimum_period))) {
      appendUnique(
          readings.buffer_sizes,
          static_cast<uint32_t>(
              (static_cast<uint64_t>(minimum_period) * mix_format.nSamplesPerSec) / 10'000'000ULL));
      readings.default_period_frames = static_cast<uint32_t>(
          (static_cast<uint64_t>(default_period) * mix_format.nSamplesPerSec) / 10'000'000ULL);
      appendUnique(readings.buffer_sizes, readings.default_period_frames);
    }
  }
}

// Reads what is readable about one render endpoint. Only an endpoint with no
// readable id is dropped: a refused activation or mix format leaves the
// endpoint listed with whatever the property store could still supply.
std::optional<detail::WasapiEndpointFacts>
readEndpointFacts(IMMDevice& device, const wchar_t* default_id, bool probe_sample_rates) {
  wchar_t* raw_id = nullptr;
  if (FAILED(device.GetId(&raw_id))) {
    return std::nullopt;
  }
  const CoTaskMemPtr<wchar_t> id(raw_id);
  detail::WasapiEndpointReadings readings;
  readings.endpoint_id = detail::wasapiWideToUtf8(id.get());
  if (readings.endpoint_id.empty()) {
    return std::nullopt;
  }
  readings.is_default = default_id != nullptr && std::wcscmp(id.get(), default_id) == 0;

  IPropertyStore* raw_properties = nullptr;
  if (SUCCEEDED(device.OpenPropertyStore(STGM_READ, &raw_properties)) &&
      raw_properties != nullptr) {
    const ComPtr<IPropertyStore> properties(raw_properties);
    PROPVARIANT name;
    PropVariantInit(&name);
    if (SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR) {
      readings.friendly_name = detail::wasapiWideToUtf8(name.pwszVal);
    }
    PropVariantClear(&name);
    readings.device_format = readDeviceFormatProperty(*properties);
  }

  IAudioClient* raw_client = nullptr;
  if (SUCCEEDED(device.Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(&raw_client))) &&
      raw_client != nullptr) {
    const ComPtr<IAudioClient> client(raw_client);
    WAVEFORMATEX* raw_mix_format = nullptr;
    if (SUCCEEDED(client->GetMixFormat(&raw_mix_format)) && raw_mix_format != nullptr) {
      const CoTaskMemPtr<WAVEFORMATEX> mix_format(raw_mix_format);
      readings.mix_format = readFormat(*mix_format);
      if (readings.mix_format.usable()) {
        if (probe_sample_rates) {
          readings.verified_sample_rates = probeSharedSampleRates(*client, *mix_format);
        }
        readEnginePeriods(*client, *mix_format, readings);
      }
    }
  }
  return detail::makeWasapiEndpointFacts(readings);
}

ComPtr<IMMDeviceEnumerator> createDeviceEnumerator() {
  IMMDeviceEnumerator* enumerator = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator)))) {
    return nullptr;
  }
  return ComPtr<IMMDeviceEnumerator>(enumerator);
}

CoTaskMemPtr<wchar_t> readDefaultRenderId(IMMDeviceEnumerator& enumerator) {
  IMMDevice* raw_device = nullptr;
  if (FAILED(enumerator.GetDefaultAudioEndpoint(eRender, eConsole, &raw_device)) ||
      raw_device == nullptr) {
    return nullptr;
  }
  const ComPtr<IMMDevice> device(raw_device);
  wchar_t* id = nullptr;
  if (FAILED(device->GetId(&id))) {
    return nullptr;
  }
  return CoTaskMemPtr<wchar_t>(id);
}
#endif

} // anonymous namespace

class AudioDriverManager : public IAudioDriverManager {
public:
  using DriverFactory = std::function<std::unique_ptr<IAudioDriver>(const std::string&)>;
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  using EndpointMonitorFactory = std::function<std::unique_ptr<CoreAudioEndpointMonitor>()>;
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  using WasapiEndpointMonitorFactory = std::function<std::unique_ptr<WasapiEndpointMonitor>()>;
#endif

  AudioDriverManager();
  explicit AudioDriverManager(DriverFactory factory);
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  AudioDriverManager(DriverFactory factory, EndpointMonitorFactory endpoint_monitor_factory);
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  AudioDriverManager(DriverFactory factory, WasapiEndpointMonitorFactory endpoint_monitor_factory);
#endif
  ~AudioDriverManager() override;

  std::vector<AudioDeviceInfo> enumerateDevices() override;
  std::optional<AudioDeviceInfo> getDeviceInfo(const std::string& deviceId) override;
  SessionGraphError setActiveDevice(const std::string& deviceId, uint32_t sampleRate,
                                    uint32_t bufferSize) override;
  std::optional<std::string> getCurrentDevice() const override;
  uint32_t getCurrentSampleRate() const override;
  uint32_t getCurrentBufferSize() const override;
  void setDeviceChangeCallback(std::function<void()> callback) override;
  IAudioDriver* getActiveDriver() override;
  std::vector<AudioEndpointCapabilities> enumerateEndpointCapabilities() override;
  std::optional<AudioEndpointCapabilities>
  getEndpointCapabilities(const std::string& deviceId) override;
  void setEndpointChangeCallback(std::function<void()> callback) override;

private:
  std::vector<AudioDeviceInfo> enumerateCoreAudioDevices();
  std::vector<AudioDeviceInfo> enumerateWindowsDevices();
  std::vector<detail::WasapiEndpointFacts> enumerateWindowsEndpointFacts(bool probe_sample_rates);
  std::optional<detail::WasapiEndpointFacts>
  lookupWindowsEndpointFacts(const std::string& device_id, bool probe_sample_rates);
  std::vector<AudioDeviceInfo> enumerateLinuxDevices();
  std::vector<AudioEndpointCapabilities> enumerateCoreAudioEndpointCapabilities();
  AudioDeviceInfo getDummyDeviceInfo();
  std::unique_ptr<IAudioDriver> createDriverForDevice(const std::string& deviceId);
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  EndpointMonitorFactory m_endpointMonitorFactory{&createCoreAudioEndpointMonitor};
  std::unique_ptr<CoreAudioEndpointMonitor> m_endpointMonitor;
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  WasapiEndpointMonitorFactory m_endpointMonitorFactory{&createWasapiEndpointMonitor};
  std::unique_ptr<WasapiEndpointMonitor> m_endpointMonitor;
#endif

  std::unique_ptr<IAudioDriver> m_activeDriver;
  DriverFactory m_driverFactory;
  std::string m_currentDeviceId;
  uint32_t m_currentSampleRate{48000};
  uint32_t m_currentBufferSize{512};
  std::function<void()> m_deviceChangeCallback;
  std::mutex m_transitionMutex;
  mutable std::mutex m_mutex;
};

AudioDriverManager::AudioDriverManager()
    : m_driverFactory(
          [this](const std::string& deviceId) { return createDriverForDevice(deviceId); }) {}

AudioDriverManager::AudioDriverManager(DriverFactory factory)
    : m_driverFactory(std::move(factory)) {}

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
AudioDriverManager::AudioDriverManager(DriverFactory factory,
                                       EndpointMonitorFactory endpoint_monitor_factory)
    : m_endpointMonitorFactory(std::move(endpoint_monitor_factory)),
      m_driverFactory(std::move(factory)) {}
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
AudioDriverManager::AudioDriverManager(DriverFactory factory,
                                       WasapiEndpointMonitorFactory endpoint_monitor_factory)
    : m_endpointMonitorFactory(std::move(endpoint_monitor_factory)),
      m_driverFactory(std::move(factory)) {}
#endif

AudioDriverManager::~AudioDriverManager() {
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  m_endpointMonitor.reset();
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  m_endpointMonitor.reset();
#endif
  std::lock_guard<std::mutex> transition_lock(m_transitionMutex);
  IAudioDriver* active_driver;
  {
    std::lock_guard<std::mutex> state_lock(m_mutex);
    active_driver = m_activeDriver.get();
  }
  if (active_driver) {
    active_driver->stop();
  }
  std::unique_ptr<IAudioDriver> retired_driver;
  {
    std::lock_guard<std::mutex> state_lock(m_mutex);
    retired_driver = std::move(m_activeDriver);
  }
  // Destroy the backend while the manager state mutex is still available to
  // reentrant getters, but without holding that mutex.
}

std::vector<AudioDeviceInfo> AudioDriverManager::enumerateDevices() {
  std::vector<AudioDeviceInfo> devices;
  devices.push_back(getDummyDeviceInfo());

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  auto core_audio_devices = enumerateCoreAudioDevices();
  devices.insert(devices.end(), core_audio_devices.begin(), core_audio_devices.end());
#elif defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  auto windows_devices = enumerateWindowsDevices();
  devices.insert(devices.end(), windows_devices.begin(), windows_devices.end());
#elif defined(__linux__)
  auto linux_devices = enumerateLinuxDevices();
  devices.insert(devices.end(), linux_devices.begin(), linux_devices.end());
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
  auto asio_devices = detail::asioDeviceInfos();
  devices.insert(devices.end(), asio_devices.begin(), asio_devices.end());
#endif

  return devices;
}

std::optional<AudioDeviceInfo> AudioDriverManager::getDeviceInfo(const std::string& device_id) {
  if (device_id == "dummy") {
    return getDummyDeviceInfo();
  }

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  for (const auto& device : enumerateCoreAudioDevices()) {
    if (device.deviceId == device_id) {
      return device;
    }
  }
#elif defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  if (device_id.rfind("wasapi:", 0) == 0) {
    if (auto facts = lookupWindowsEndpointFacts(device_id, true)) {
      return std::move(facts->info);
    }
  }
#elif defined(__linux__)
  for (const auto& device : enumerateLinuxDevices()) {
    if (device.deviceId == device_id) {
      return device;
    }
  }
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
  if (device_id.rfind("asio:", 0) == 0) {
    return detail::asioDeviceInfo(device_id);
  }
#endif

  return std::nullopt;
}

SessionGraphError AudioDriverManager::setActiveDevice(const std::string& device_id,
                                                      uint32_t sample_rate, uint32_t buffer_size) {
  std::function<void()> notification;

  {
    std::lock_guard<std::mutex> transition_lock(m_transitionMutex);
    try {
      // Enumeration and backend calls may block or reenter state getters.
      std::optional<AudioDeviceInfo> device_info;
      bool driver_checks_format = false;
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
      if (device_id.rfind("asio:", 0) == 0) {
        auto lookup = detail::lookupASIODevice(device_id);
        device_info = std::move(lookup.info);
        // A driver that cannot be probed because another ASIO driver is open
        // (the active one, for a switch) has no facts yet; its own
        // initialize() checks the rate exactly and resolves the buffer size.
        driver_checks_format = lookup.state == detail::ASIOProbeState::Unprobed;
      } else {
        device_info = getDeviceInfo(device_id);
      }
#else
      device_info = getDeviceInfo(device_id);
#endif
      if (!device_info.has_value() ||
          (!driver_checks_format &&
           (!isSampleRateSupported(device_info->supportedSampleRates, sample_rate) ||
            !isBufferSizeSupported(device_info->supportedBufferSizes, buffer_size)))) {
        return SessionGraphError::InvalidParameter;
      }

      std::string candidate_device_id = device_id;
      IAudioDriver* old_driver;
      [[maybe_unused]] std::string old_device_id;
      {
        std::lock_guard<std::mutex> state_lock(m_mutex);
        old_driver = m_activeDriver.get();
        old_device_id = m_currentDeviceId;
        notification = m_deviceChangeCallback;
      }
      // The transition lock keeps the manager's old driver owned and published
      // throughout candidate preparation and stop, including failed transitions.
      AudioDriverConfig config;
      config.sample_rate = sample_rate;
      config.buffer_size = static_cast<uint16_t>(buffer_size);
      config.num_inputs = 0;
      config.num_outputs = 2;
      config.input_device_id = "";
      config.output_device_id = (device_id == "dummy") ? "" : device_id;
      config.device_name = (device_id == "dummy") ? "" : device_info->name;

      if (!m_driverFactory) {
        return SessionGraphError::InternalError;
      }
      auto candidate = m_driverFactory(device_id);
      if (!candidate) {
        return SessionGraphError::InternalError;
      }
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
      // Only one ASIO driver can be open per process, and a driver cannot be
      // opened twice. Switching ASIO device, or changing rate or buffer size
      // on the same driver, therefore stops the active ASIO driver first (an
      // audible gap) and lets the candidate take over its slot. When the
      // candidate fails, the previous route is initialised again (open but
      // stopped; the host starts it); when that fails too the previous driver
      // reports the loss in its route state. Nothing else is ever torn down.
      std::optional<AudioDriverConfig> previous_route;
      if (old_driver && device_id.rfind("asio:", 0) == 0 && old_device_id.rfind("asio:", 0) == 0) {
        previous_route = old_driver->getConfig();
        const SessionGraphError stop_result = old_driver->stop();
        if (stop_result != SessionGraphError::OK) {
          return stop_result;
        }
      }
#endif
      const SessionGraphError init_result = candidate->initialize(config);
      if (init_result != SessionGraphError::OK) {
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
        if (previous_route && old_driver->getAudioIoRouteState().active_output_device_id.empty()) {
          (void)old_driver->initialize(*previous_route);
        }
#endif
        return init_result;
      }
      const auto& candidate_config = candidate->getConfig();
      const uint32_t candidate_sample_rate = candidate_config.sample_rate;
      const uint32_t candidate_buffer_size = candidate_config.buffer_size;

      if (old_driver) {
        const SessionGraphError stop_result = old_driver->stop();
        if (stop_result != SessionGraphError::OK) {
          return stop_result;
        }
      }

      {
        std::lock_guard<std::mutex> state_lock(m_mutex);
        m_activeDriver.swap(candidate);
        m_currentDeviceId.swap(candidate_device_id);
        m_currentSampleRate = candidate_sample_rate;
        m_currentBufferSize = candidate_buffer_size;
      }
      // candidate now owns the retired driver; destruction is outside the state
      // lock and completes before another transition may begin.
    } catch (...) {
      return SessionGraphError::InternalError;
    }
  }

  if (notification) {
    notification();
  }
  return SessionGraphError::OK;
}

std::optional<std::string> AudioDriverManager::getCurrentDevice() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_currentDeviceId.empty()) {
    return std::nullopt;
  }
  return m_currentDeviceId;
}

uint32_t AudioDriverManager::getCurrentSampleRate() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_currentSampleRate;
}

uint32_t AudioDriverManager::getCurrentBufferSize() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_currentBufferSize;
}

void AudioDriverManager::setDeviceChangeCallback(std::function<void()> callback) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_deviceChangeCallback = std::move(callback);
}

IAudioDriver* AudioDriverManager::getActiveDriver() {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_activeDriver.get();
}

std::vector<AudioEndpointCapabilities> AudioDriverManager::enumerateEndpointCapabilities() {
  AudioEndpointCapabilities dummy;
  dummy.device_id = "dummy";
  dummy.display_name = "Dummy Audio Driver";
  dummy.availability = AudioEndpointAvailability::Available;
  dummy.supports_output = true;
  dummy.output_channels.reserve(kRoutingMaxOutputs);
  for (uint16_t channel = 0; channel < kRoutingMaxOutputs; ++channel) {
    dummy.output_channels.push_back({channel, "dummy:output:" + std::to_string(channel),
                                     "Dummy Output " + std::to_string(channel + 1)});
  }
  dummy.supported_sample_rates = {44100, 48000, 88200, 96000};
  dummy.supported_buffer_sizes = {128, 256, 512, 1024, 2048};
  dummy.nominal_sample_rate = 48000;
  dummy.current_buffer_size = 512;

  std::vector<AudioEndpointCapabilities> endpoints;
  endpoints.push_back(std::move(dummy));
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  auto core_audio_endpoints = enumerateCoreAudioEndpointCapabilities();
  endpoints.insert(endpoints.end(), core_audio_endpoints.begin(), core_audio_endpoints.end());
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  for (const auto& facts : enumerateWindowsEndpointFacts(false)) {
    endpoints.push_back(detail::makeWasapiEndpointCapabilities(facts));
  }
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
  for (auto& asio_endpoint : detail::asioEndpointCapabilities()) {
    endpoints.push_back(std::move(asio_endpoint));
  }
#endif
  return endpoints;
}

std::optional<AudioEndpointCapabilities>
AudioDriverManager::getEndpointCapabilities(const std::string& deviceId) {
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  if (deviceId.rfind("wasapi:", 0) == 0) {
    if (const auto facts = lookupWindowsEndpointFacts(deviceId, false)) {
      return detail::makeWasapiEndpointCapabilities(*facts);
    }
    return std::nullopt;
  }
#endif
#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
  if (deviceId.rfind("asio:", 0) == 0) {
    return detail::asioEndpointCapabilitiesFor(deviceId);
  }
#endif
  for (auto& endpoint : enumerateEndpointCapabilities()) {
    if (endpoint.device_id == deviceId) {
      return endpoint;
    }
  }
  return std::nullopt;
}

void AudioDriverManager::setEndpointChangeCallback(std::function<void()> callback) {
#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  CoreAudioEndpointMonitor* monitor = nullptr;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_endpointMonitor) {
      m_endpointMonitor = m_endpointMonitorFactory();
    }
    monitor = m_endpointMonitor.get();
  }
  // Replacing or clearing the callback may stop and join the monitor worker.
  // A callback in flight on that worker may call back into this manager, so
  // the join must not run under m_mutex. The monitor serializes itself, and
  // the pointer stays valid until this manager is destroyed.
  monitor->setCallback(std::move(callback));
#elif defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  WasapiEndpointMonitor* monitor = nullptr;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_endpointMonitor) {
      m_endpointMonitor = m_endpointMonitorFactory();
    }
    monitor = m_endpointMonitor.get();
  }
  // Replacing or clearing the callback may stop and join the monitor worker.
  // A callback in flight on that worker may call back into this manager, so
  // the join must not run under m_mutex. The monitor serializes itself, and
  // the pointer stays valid until this manager is destroyed.
  monitor->setCallback(std::move(callback));
#else
  (void)callback;
#endif
}

AudioDeviceInfo AudioDriverManager::getDummyDeviceInfo() {
  AudioDeviceInfo info;
  info.deviceId = "dummy";
  info.name = "Dummy Audio Driver";
  info.driverType = "Dummy";
  info.minChannels = 2;
  info.maxChannels = 2;
  info.supportedSampleRates = {44100, 48000, 88200, 96000};
  info.supportedBufferSizes = {128, 256, 512, 1024, 2048};
  info.isDefaultDevice = false;
  return info;
}

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
std::vector<AudioDeviceInfo> AudioDriverManager::enumerateCoreAudioDevices() {
  std::vector<AudioDeviceInfo> devices;
  AudioObjectPropertyAddress property_address = {kAudioHardwarePropertyDevices,
                                                 kAudioObjectPropertyScopeGlobal,
                                                 kAudioObjectPropertyElementMain};
  UInt32 data_size = 0;
  OSStatus status = AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &property_address, 0,
                                                   nullptr, &data_size);
  if (status != noErr || data_size == 0) {
    return devices;
  }

  const UInt32 device_count = data_size / sizeof(AudioDeviceID);
  std::vector<AudioDeviceID> device_ids(device_count);
  status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &property_address, 0, nullptr,
                                      &data_size, device_ids.data());
  if (status != noErr) {
    return devices;
  }

  AudioObjectPropertyAddress default_device_address = {kAudioHardwarePropertyDefaultOutputDevice,
                                                       kAudioObjectPropertyScopeGlobal,
                                                       kAudioObjectPropertyElementMain};
  AudioDeviceID default_device_id = 0;
  UInt32 default_device_size = sizeof(AudioDeviceID);
  AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_device_address, 0, nullptr,
                             &default_device_size, &default_device_id);

  for (AudioDeviceID device_id : device_ids) {
    AudioObjectPropertyAddress name_address = {kAudioDevicePropertyDeviceNameCFString,
                                               kAudioObjectPropertyScopeGlobal,
                                               kAudioObjectPropertyElementMain};
    CFStringRef cf_name = nullptr;
    UInt32 name_size = sizeof(CFStringRef);
    status = AudioObjectGetPropertyData(device_id, &name_address, 0, nullptr, &name_size, &cf_name);
    if (status != noErr || !cf_name) {
      continue;
    }

    char name_buffer[256];
    const Boolean name_success =
        CFStringGetCString(cf_name, name_buffer, sizeof(name_buffer), kCFStringEncodingUTF8);
    CFRelease(cf_name);
    if (!name_success) {
      continue;
    }

    AudioObjectPropertyAddress uid_address = {kAudioDevicePropertyDeviceUID,
                                              kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain};
    CFStringRef cf_uid = nullptr;
    UInt32 uid_size = sizeof(CFStringRef);
    status = AudioObjectGetPropertyData(device_id, &uid_address, 0, nullptr, &uid_size, &cf_uid);
    char uid_buffer[1024];
    const Boolean has_uid =
        status == noErr && cf_uid != nullptr &&
        CFStringGetCString(cf_uid, uid_buffer, sizeof(uid_buffer), kCFStringEncodingUTF8);
    if (cf_uid) {
      CFRelease(cf_uid);
    }
    if (!has_uid) {
      continue;
    }

    AudioObjectPropertyAddress stream_config_address = {kAudioDevicePropertyStreamConfiguration,
                                                        kAudioObjectPropertyScopeOutput,
                                                        kAudioObjectPropertyElementMain};
    UInt32 stream_config_size = 0;
    status = AudioObjectGetPropertyDataSize(device_id, &stream_config_address, 0, nullptr,
                                            &stream_config_size);
    if (status != noErr || stream_config_size < sizeof(AudioBufferList)) {
      continue;
    }
    std::vector<uint8_t> stream_config_storage(stream_config_size);
    auto* buffer_list = reinterpret_cast<AudioBufferList*>(stream_config_storage.data());
    status = AudioObjectGetPropertyData(device_id, &stream_config_address, 0, nullptr,
                                        &stream_config_size, buffer_list);
    uint32_t total_channels = 0;
    if (status == noErr) {
      for (UInt32 index = 0; index < buffer_list->mNumberBuffers; ++index) {
        total_channels += buffer_list->mBuffers[index].mNumberChannels;
      }
    }
    if (total_channels == 0) {
      continue;
    }

    AudioObjectPropertyAddress sample_rate_address = {
        kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    UInt32 sample_rate_size = 0;
    status = AudioObjectGetPropertyDataSize(device_id, &sample_rate_address, 0, nullptr,
                                            &sample_rate_size);
    std::vector<uint32_t> supported_sample_rates;
    if (status == noErr && sample_rate_size > 0) {
      const UInt32 range_count = sample_rate_size / sizeof(AudioValueRange);
      std::vector<AudioValueRange> ranges(range_count);
      status = AudioObjectGetPropertyData(device_id, &sample_rate_address, 0, nullptr,
                                          &sample_rate_size, ranges.data());
      if (status == noErr) {
        const std::vector<uint32_t> common_rates = {44100, 48000, 88200, 96000, 176400, 192000};
        for (uint32_t rate : common_rates) {
          for (const auto& range : ranges) {
            if (rate >= range.mMinimum && rate <= range.mMaximum) {
              supported_sample_rates.push_back(rate);
              break;
            }
          }
        }
      }
    }
    if (supported_sample_rates.empty()) {
      supported_sample_rates = {44100, 48000, 96000};
    }

    AudioDeviceInfo device_info;
    device_info.deviceId = uid_buffer;
    device_info.name = std::string(name_buffer);
    device_info.driverType = "CoreAudio";
    device_info.minChannels = 2;
    device_info.maxChannels = total_channels;
    device_info.supportedSampleRates = supported_sample_rates;
    device_info.supportedBufferSizes = {128, 256, 512, 1024, 2048};
    device_info.isDefaultDevice = device_id == default_device_id;
    devices.push_back(std::move(device_info));
  }

  return devices;
}

std::vector<AudioEndpointCapabilities>
AudioDriverManager::enumerateCoreAudioEndpointCapabilities() {
  std::vector<AudioEndpointCapabilities> endpoints;
  const AudioObjectPropertyAddress devices_address = {kAudioHardwarePropertyDevices,
                                                      kAudioObjectPropertyScopeGlobal,
                                                      kAudioObjectPropertyElementMain};
  UInt32 devices_size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devices_address, 0, nullptr,
                                     &devices_size) != noErr ||
      devices_size == 0) {
    return endpoints;
  }
  std::vector<AudioDeviceID> device_ids(devices_size / sizeof(AudioDeviceID));
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devices_address, 0, nullptr,
                                 &devices_size, device_ids.data()) != noErr) {
    return endpoints;
  }

  const auto read_string = [](AudioDeviceID device_id,
                              AudioObjectPropertySelector selector) -> std::string {
    const AudioObjectPropertyAddress address = {selector, kAudioObjectPropertyScopeGlobal,
                                                kAudioObjectPropertyElementMain};
    CFStringRef value = nullptr;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(device_id, &address, 0, nullptr, &size, &value) != noErr ||
        value == nullptr) {
      return {};
    }
    char buffer[1024] = {};
    const Boolean converted =
        CFStringGetCString(value, buffer, sizeof(buffer), kCFStringEncodingUTF8);
    CFRelease(value);
    return converted ? std::string(buffer) : std::string{};
  };
  const auto read_channel_count = [](AudioDeviceID device_id,
                                     AudioObjectPropertyScope scope) -> uint32_t {
    const AudioObjectPropertyAddress address = {kAudioDevicePropertyStreamConfiguration, scope,
                                                kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device_id, &address, 0, nullptr, &size) != noErr ||
        size < sizeof(AudioBufferList)) {
      return 0;
    }
    std::vector<uint8_t> storage(size);
    auto* buffers = reinterpret_cast<AudioBufferList*>(storage.data());
    if (AudioObjectGetPropertyData(device_id, &address, 0, nullptr, &size, buffers) != noErr) {
      return 0;
    }
    uint32_t channels = 0;
    for (UInt32 index = 0; index < buffers->mNumberBuffers; ++index) {
      channels += buffers->mBuffers[index].mNumberChannels;
    }
    return channels;
  };
  const auto read_uint32 = [](AudioDeviceID device_id, AudioObjectPropertySelector selector,
                              AudioObjectPropertyScope scope) -> uint32_t {
    const AudioObjectPropertyAddress address = {selector, scope, kAudioObjectPropertyElementMain};
    UInt32 value = 0;
    UInt32 size = sizeof(value);
    return AudioObjectGetPropertyData(device_id, &address, 0, nullptr, &size, &value) == noErr
               ? value
               : 0;
  };
  const auto read_nominal_rate = [](AudioDeviceID device_id) -> uint32_t {
    const AudioObjectPropertyAddress address = {kAudioDevicePropertyNominalSampleRate,
                                                kAudioObjectPropertyScopeGlobal,
                                                kAudioObjectPropertyElementMain};
    Float64 value = 0.0;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(device_id, &address, 0, nullptr, &size, &value) != noErr ||
        value <= 0.0) {
      return 0;
    }
    return static_cast<uint32_t>(value);
  };

  AudioDeviceID default_input = 0;
  AudioDeviceID default_output = 0;
  const AudioObjectPropertyAddress default_input_address = {
      kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  const AudioObjectPropertyAddress default_output_address = {
      kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  UInt32 default_size = sizeof(default_input);
  AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_input_address, 0, nullptr,
                             &default_size, &default_input);
  default_size = sizeof(default_output);
  AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_output_address, 0, nullptr,
                             &default_size, &default_output);

  for (const AudioDeviceID device_id : device_ids) {
    const std::string uid = read_string(device_id, kAudioDevicePropertyDeviceUID);
    if (uid.empty()) {
      continue;
    }

    detail::CoreAudioEndpointFacts facts;
    facts.device_id = uid;
    facts.display_name = read_string(device_id, kAudioDevicePropertyDeviceNameCFString);
    facts.is_default_input = device_id == default_input;
    facts.is_default_output = device_id == default_output;
    facts.input_channel_count = read_channel_count(device_id, kAudioObjectPropertyScopeInput);
    facts.output_channel_count = read_channel_count(device_id, kAudioObjectPropertyScopeOutput);

    const AudioObjectPropertyAddress rates_address = {
        kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    UInt32 rates_size = 0;
    if (AudioObjectGetPropertyDataSize(device_id, &rates_address, 0, nullptr, &rates_size) ==
            noErr &&
        rates_size >= sizeof(AudioValueRange)) {
      std::vector<AudioValueRange> ranges(rates_size / sizeof(AudioValueRange));
      if (AudioObjectGetPropertyData(device_id, &rates_address, 0, nullptr, &rates_size,
                                     ranges.data()) == noErr) {
        facts.sample_rate_ranges.reserve(ranges.size());
        for (const auto& range : ranges) {
          facts.sample_rate_ranges.push_back(
              {static_cast<double>(range.mMinimum), static_cast<double>(range.mMaximum)});
        }
      }
    }
    facts.nominal_sample_rate = read_nominal_rate(device_id);

    const AudioObjectPropertyAddress buffer_range_address = {
        kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    AudioValueRange buffer_range{};
    UInt32 buffer_range_size = sizeof(buffer_range);
    if (AudioObjectGetPropertyData(device_id, &buffer_range_address, 0, nullptr, &buffer_range_size,
                                   &buffer_range) == noErr) {
      facts.buffer_size_ranges.push_back(
          {static_cast<double>(buffer_range.mMinimum), static_cast<double>(buffer_range.mMaximum)});
    }
    facts.current_buffer_size = read_uint32(device_id, kAudioDevicePropertyBufferFrameSize,
                                            kAudioObjectPropertyScopeGlobal);
    facts.is_running_somewhere =
        read_uint32(device_id, kAudioDevicePropertyDeviceIsRunningSomewhere,
                    kAudioObjectPropertyScopeGlobal) != 0;

    endpoints.push_back(detail::makeCoreAudioEndpointCapabilities(facts));
  }
  return endpoints;
}
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
std::vector<detail::WasapiEndpointFacts>
AudioDriverManager::enumerateWindowsEndpointFacts(bool probe_sample_rates) {
  std::vector<detail::WasapiEndpointFacts> devices;
  const ScopedMtaUsage mta_usage;
  if (!mta_usage.held()) {
    return devices;
  }
  const ComPtr<IMMDeviceEnumerator> enumerator = createDeviceEnumerator();
  if (!enumerator) {
    return devices;
  }
  IMMDeviceCollection* raw_collection = nullptr;
  if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &raw_collection)) ||
      raw_collection == nullptr) {
    return devices;
  }
  const ComPtr<IMMDeviceCollection> collection(raw_collection);
  const CoTaskMemPtr<wchar_t> default_id = readDefaultRenderId(*enumerator);

  UINT count = 0;
  collection->GetCount(&count);
  for (UINT index = 0; index < count; ++index) {
    IMMDevice* raw_device = nullptr;
    if (FAILED(collection->Item(index, &raw_device)) || raw_device == nullptr) {
      continue;
    }
    const ComPtr<IMMDevice> device(raw_device);
    if (auto facts = readEndpointFacts(*device, default_id.get(), probe_sample_rates)) {
      devices.push_back(std::move(*facts));
    }
  }
  return devices;
}

std::optional<detail::WasapiEndpointFacts>
AudioDriverManager::lookupWindowsEndpointFacts(const std::string& device_id,
                                               bool probe_sample_rates) {
  constexpr size_t kPrefixLength = sizeof("wasapi:") - 1;
  if (device_id.rfind("wasapi:", 0) != 0) {
    return std::nullopt;
  }
  const std::wstring wide_id = detail::wasapiUtf8ToWide(device_id.substr(kPrefixLength));
  if (wide_id.empty()) {
    return std::nullopt;
  }
  const ScopedMtaUsage mta_usage;
  if (!mta_usage.held()) {
    return std::nullopt;
  }
  const ComPtr<IMMDeviceEnumerator> enumerator = createDeviceEnumerator();
  if (!enumerator) {
    return std::nullopt;
  }
  IMMDevice* raw_device = nullptr;
  if (FAILED(enumerator->GetDevice(wide_id.c_str(), &raw_device)) || raw_device == nullptr) {
    return std::nullopt;
  }
  const ComPtr<IMMDevice> device(raw_device);

  DWORD state = 0;
  if (FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE) {
    return std::nullopt;
  }
  IMMEndpoint* raw_endpoint = nullptr;
  if (FAILED(
          device->QueryInterface(__uuidof(IMMEndpoint), reinterpret_cast<void**>(&raw_endpoint))) ||
      raw_endpoint == nullptr) {
    return std::nullopt;
  }
  const ComPtr<IMMEndpoint> endpoint(raw_endpoint);
  EDataFlow flow = eAll;
  if (FAILED(endpoint->GetDataFlow(&flow)) || flow != eRender) {
    return std::nullopt;
  }

  const CoTaskMemPtr<wchar_t> default_id = readDefaultRenderId(*enumerator);
  return readEndpointFacts(*device, default_id.get(), probe_sample_rates);
}

std::vector<AudioDeviceInfo> AudioDriverManager::enumerateWindowsDevices() {
  std::vector<AudioDeviceInfo> devices;
  for (auto& facts : enumerateWindowsEndpointFacts(true)) {
    devices.push_back(std::move(facts.info));
  }
  return devices;
}
#endif

#ifdef __linux__
std::vector<AudioDeviceInfo> AudioDriverManager::enumerateLinuxDevices() {
  return {};
}
#endif

std::unique_ptr<IAudioDriver>
AudioDriverManager::createDriverForDevice(const std::string& device_id) {
  if (device_id == "dummy") {
    return createDummyAudioDriver();
  }

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
  return createCoreAudioDriver();
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
  if (device_id.rfind("wasapi:", 0) == 0) {
    return createWASAPIAudioDriver();
  }
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_ASIO)
  if (device_id.rfind("asio:", 0) == 0) {
    return createASIOAudioDriver();
  }
#endif

  return nullptr;
}

namespace detail {

std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory) {
  return std::make_unique<AudioDriverManager>(std::move(factory));
}

#if defined(__APPLE__) && defined(ORPHEUS_ENABLE_COREAUDIO)
std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory,
    std::function<std::unique_ptr<CoreAudioEndpointMonitor>()> endpoint_monitor_factory) {
  return std::make_unique<AudioDriverManager>(std::move(factory),
                                              std::move(endpoint_monitor_factory));
}
#endif

#if defined(_WIN32) && defined(ORPHEUS_ENABLE_WASAPI)
std::unique_ptr<IAudioDriverManager> createAudioDriverManagerForTesting(
    std::function<std::unique_ptr<IAudioDriver>(const std::string&)> factory,
    std::function<std::unique_ptr<WasapiEndpointMonitor>()> endpoint_monitor_factory) {
  return std::make_unique<AudioDriverManager>(std::move(factory),
                                              std::move(endpoint_monitor_factory));
}
#endif

} // namespace detail

std::unique_ptr<IAudioDriverManager> createAudioDriverManager() {
  return std::make_unique<AudioDriverManager>();
}

} // namespace orpheus
