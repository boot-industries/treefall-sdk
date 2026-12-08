// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "asio_driver.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <xmmintrin.h>
#elif defined(_M_ARM64) && !defined(__clang__)
#include <intrin.h>
#endif

namespace orpheus {

namespace detail {

std::optional<ASIOOutputFormat> asioOutputFormatFor(int32_t sample_type) noexcept {
  switch (sample_type) {
  case ASIOSTInt16LSB:
    return ASIOOutputFormat::Int16;
  case ASIOSTInt24LSB:
    return ASIOOutputFormat::Int24;
  case ASIOSTInt32LSB:
    return ASIOOutputFormat::Int32;
  case ASIOSTFloat32LSB:
    return ASIOOutputFormat::Float32;
  case ASIOSTFloat64LSB:
    return ASIOOutputFormat::Float64;
  case ASIOSTInt32LSB16:
    return ASIOOutputFormat::Int32Lsb16;
  case ASIOSTInt32LSB18:
    return ASIOOutputFormat::Int32Lsb18;
  case ASIOSTInt32LSB20:
    return ASIOOutputFormat::Int32Lsb20;
  case ASIOSTInt32LSB24:
    return ASIOOutputFormat::Int32Lsb24;
  default:
    return std::nullopt;
  }
}

} // namespace detail

namespace {

using detail::ASIOOutputFormat;

constexpr char kDeviceIdPrefix[] = "asio:";
constexpr size_t kDeviceIdPrefixLength = sizeof(kDeviceIdPrefix) - 1;

/// The single open driver; the driver's C callbacks carry no context pointer.
std::atomic<ASIOAudioDriver*> g_open_driver{nullptr};

uint8_t bytesPerSample(ASIOOutputFormat format) noexcept {
  switch (format) {
  case ASIOOutputFormat::Int16:
    return 2;
  case ASIOOutputFormat::Int24:
    return 3;
  case ASIOOutputFormat::Float64:
    return 8;
  default:
    return 4;
  }
}

/// Sets flush-to-zero and denormals-are-zero for the scope of one driver
/// callback and restores the driver thread's previous floating-point control
/// state before control returns to the driver.
class FloatingPointModeGuard {
public:
  FloatingPointModeGuard() noexcept : saved_(read()) {
    write(saved_ | kFlushBits);
  }
  ~FloatingPointModeGuard() {
    write(saved_);
  }
  FloatingPointModeGuard(const FloatingPointModeGuard&) = delete;
  FloatingPointModeGuard& operator=(const FloatingPointModeGuard&) = delete;

private:
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  using Word = unsigned int;
  static constexpr Word kFlushBits = 0x8040u; // FTZ | DAZ
  static Word read() noexcept {
    return _mm_getcsr();
  }
  static void write(Word value) noexcept {
    _mm_setcsr(value);
  }
#elif defined(_M_ARM64) || defined(__aarch64__)
  using Word = uint64_t;
  static constexpr Word kFlushBits = uint64_t{1} << 24; // FPCR.FZ
#if defined(__clang__)
  static Word read() noexcept {
    return __builtin_arm_rsr64("fpcr");
  }
  static void write(Word value) noexcept {
    __builtin_arm_wsr64("fpcr", value);
  }
#else
  static Word read() noexcept {
    return static_cast<Word>(_ReadStatusReg(ARM64_FPCR));
  }
  static void write(Word value) noexcept {
    _WriteStatusReg(ARM64_FPCR, static_cast<__int64>(value));
  }
#endif
#else
#error "The ASIO backend needs a flush-to-zero control for this architecture"
#endif
  Word saved_;
};

/// Out-of-range input clamps to full scale and NaN becomes silence.
float clampUnit(float value) noexcept {
  if (value > 1.0f) {
    return 1.0f;
  }
  if (value < -1.0f) {
    return -1.0f;
  }
  return value == value ? value : 0.0f;
}

int32_t quantize(float value, double scale) noexcept {
  return static_cast<int32_t>(std::lrint(static_cast<double>(clampUnit(value)) * scale));
}

/// Converts `frames` planar float samples into the driver's native layout.
/// Integer formats clamp to [-1, 1] and round to nearest; float formats pass
/// through unchanged.
void convertChannel(const float* source, std::byte* destination, uint32_t frames,
                    ASIOOutputFormat format) noexcept {
  switch (format) {
  case ASIOOutputFormat::Int16:
    for (uint32_t frame = 0; frame < frames; ++frame) {
      const auto value = static_cast<int16_t>(quantize(source[frame], 32767.0));
      std::memcpy(destination + static_cast<size_t>(frame) * 2, &value, 2);
    }
    break;
  case ASIOOutputFormat::Int24:
    for (uint32_t frame = 0; frame < frames; ++frame) {
      const auto value = static_cast<uint32_t>(quantize(source[frame], 8388607.0));
      std::byte* out = destination + static_cast<size_t>(frame) * 3;
      out[0] = static_cast<std::byte>(value & 0xffu);
      out[1] = static_cast<std::byte>((value >> 8) & 0xffu);
      out[2] = static_cast<std::byte>((value >> 16) & 0xffu);
    }
    break;
  case ASIOOutputFormat::Int32:
    for (uint32_t frame = 0; frame < frames; ++frame) {
      const int32_t value = quantize(source[frame], 2147483647.0);
      std::memcpy(destination + static_cast<size_t>(frame) * 4, &value, 4);
    }
    break;
  case ASIOOutputFormat::Float32:
    std::memcpy(destination, source, static_cast<size_t>(frames) * sizeof(float));
    break;
  case ASIOOutputFormat::Float64:
    for (uint32_t frame = 0; frame < frames; ++frame) {
      const double value = static_cast<double>(source[frame]);
      std::memcpy(destination + static_cast<size_t>(frame) * 8, &value, 8);
    }
    break;
  case ASIOOutputFormat::Int32Lsb16:
  case ASIOOutputFormat::Int32Lsb18:
  case ASIOOutputFormat::Int32Lsb20:
  case ASIOOutputFormat::Int32Lsb24: {
    const double scale = format == ASIOOutputFormat::Int32Lsb16   ? 32767.0
                         : format == ASIOOutputFormat::Int32Lsb18 ? 131071.0
                         : format == ASIOOutputFormat::Int32Lsb20 ? 524287.0
                                                                  : 8388607.0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
      const int32_t value = quantize(source[frame], scale);
      std::memcpy(destination + static_cast<size_t>(frame) * 4, &value, 4);
    }
    break;
  }
  }
}

bool equalsIgnoreAsciiCase(const std::string& left, const std::string& right) {
  return left.size() == right.size() &&
         std::equal(left.begin(), left.end(), right.begin(), [](char a, char b) {
           const auto fold = [](char c) {
             return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
           };
           return fold(a) == fold(b);
         });
}

} // namespace

struct ASIOAudioDriver::OpenOutcome {
  SessionGraphError error = SessionGraphError::InternalError;
  AudioRouteRuntimeOutcome outcome = AudioRouteRuntimeOutcome::BackendFailure;
  int32_t backend_error = 0;
  std::string detail;
};

ASIOAudioDriver::ASIOAudioDriver() : ASIOAudioDriver(detail::asioProcessBackend()) {}

ASIOAudioDriver::ASIOAudioDriver(std::shared_ptr<detail::IASIOHostBackend> backend)
    : backend_(std::move(backend)) {
  callbacks_.bufferSwitch = &ASIOAudioDriver::onBufferSwitch;
  callbacks_.sampleRateDidChange = &ASIOAudioDriver::onSampleRateDidChange;
  callbacks_.asioMessage = &ASIOAudioDriver::onAsioMessage;
  callbacks_.bufferSwitchTimeInfo = &ASIOAudioDriver::onBufferSwitchTimeInfo;
  LARGE_INTEGER frequency;
  if (QueryPerformanceFrequency(&frequency) != 0 && frequency.QuadPart > 0) {
    qpc_frequency_ = static_cast<uint64_t>(frequency.QuadPart);
  }
}

ASIOAudioDriver::~ASIOAudioDriver() {
  teardown();
  apartment_.reset();
}

SessionGraphError ASIOAudioDriver::initialize(const AudioDriverConfig& requested) {
  if (running_.load(std::memory_order_acquire)) {
    return SessionGraphError::NotReady;
  }
  if (requested.sample_rate == 0 || requested.buffer_size == 0 || requested.num_outputs == 0 ||
      requested.num_inputs != 0 || !requested.input_device_id.empty() ||
      !requested.channel_map.input_channels.empty() ||
      requested.output_device_id.size() <= kDeviceIdPrefixLength ||
      requested.output_device_id.compare(0, kDeviceIdPrefixLength, kDeviceIdPrefix) != 0) {
    return SessionGraphError::InvalidParameter;
  }

  std::vector<uint16_t> channel_map = requested.channel_map.output_channels;
  if (channel_map.empty()) {
    for (uint16_t channel = 0; channel < requested.num_outputs; ++channel) {
      channel_map.push_back(channel);
    }
  } else if (channel_map.size() != requested.num_outputs) {
    return SessionGraphError::InvalidParameter;
  }
  std::vector<uint16_t> sorted = channel_map;
  std::sort(sorted.begin(), sorted.end());
  if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) {
    return SessionGraphError::InvalidParameter;
  }
  return openDriver(requested, channel_map);
}

SessionGraphError ASIOAudioDriver::initializeAudioOutput(const AudioOutputRouteRequest& request) {
  const size_t outputs = request.output_channel_map.size();
  if (outputs == 0 || outputs > std::numeric_limits<uint16_t>::max() ||
      request.requested_sample_rate == 0 || request.requested_buffer_size == 0 ||
      request.requested_buffer_size > std::numeric_limits<uint16_t>::max()) {
    return SessionGraphError::InvalidParameter;
  }
  // ASIO has no default driver: an empty id is refused by initialize().
  AudioDriverConfig config;
  config.sample_rate = request.requested_sample_rate;
  config.buffer_size = static_cast<uint16_t>(request.requested_buffer_size);
  config.num_inputs = 0;
  config.num_outputs = static_cast<uint16_t>(outputs);
  config.output_device_id = request.output_device_id;
  config.channel_map.output_channels = request.output_channel_map;
  return initialize(config);
}

SessionGraphError ASIOAudioDriver::openDriver(const AudioDriverConfig& requested,
                                              const std::vector<uint16_t>& channel_map) {
  // Reinitialize is the explicit recovery boundary: release everything first.
  teardown();
  config_ = {};
  requested_sample_rate_ = requested.sample_rate;
  requested_buffer_size_ = requested.buffer_size;
  selected_device_id_ = requested.output_device_id;
  active_device_id_.clear();
  detail_.clear();
  route_outcome_.store(AudioRouteRuntimeOutcome::Healthy, std::memory_order_release);
  route_backend_error_.store(0, std::memory_order_release);
  latencies_dirty_.store(false, std::memory_order_release);
  latency_complete_.store(false, std::memory_order_release);
  output_latency_frames_.store(0, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(facts_mutex_);
    facts_ = {};
  }

  const auto refuse = [this](SessionGraphError error, AudioRouteRuntimeOutcome outcome,
                             int32_t backend_error, std::string text) {
    detail_ = std::move(text);
    publishOutcome(outcome, backend_error);
    return error;
  };

  try {
    if (!apartment_) {
      apartment_ = std::make_unique<detail::ASIOApartment>();
    }
  } catch (...) {
    return SessionGraphError::InternalError;
  }
  if (!apartment_->ready()) {
    return SessionGraphError::InternalError;
  }

  const std::string wanted = requested.output_device_id.substr(kDeviceIdPrefixLength);
  detail::ASIODriverEntry entry;
  bool found = false;
  try {
    for (detail::ASIODriverEntry& candidate : backend_->installedDrivers()) {
      if (equalsIgnoreAsciiCase(candidate.clsid, wanted)) {
        entry = std::move(candidate);
        found = true;
        break;
      }
    }
  } catch (...) {
    return SessionGraphError::InternalError;
  }
  if (!found) {
    return refuse(SessionGraphError::NotReady, AudioRouteRuntimeOutcome::OutputRouteUnavailable, 0,
                  "No ASIO driver with that class id is installed.");
  }

  if (!detail::claimASIODriverSlot(*this, entry.clsid)) {
    return refuse(SessionGraphError::NotReady, AudioRouteRuntimeOutcome::OutputRouteUnavailable, 0,
                  "Another ASIO driver is open in this process.");
  }
  slot_held_ = true;
  g_open_driver.store(this, std::memory_order_release);

  OpenOutcome outcome;
  try {
    apartment_->run([&] { openOnApartment(entry, requested, channel_map, outcome); });
  } catch (...) {
    outcome = {};
    outcome.detail = "The ASIO driver could not be opened.";
  }
  if (outcome.error != SessionGraphError::OK) {
    teardown();
    return refuse(outcome.error, outcome.outcome, outcome.backend_error, std::move(outcome.detail));
  }

  active_device_id_ = kDeviceIdPrefix + entry.clsid;
  config_ = requested;
  config_.sample_rate = sample_rate_;
  config_.buffer_size = static_cast<uint16_t>(driver_frames_);
  config_.num_inputs = 0;
  config_.num_outputs = static_cast<uint16_t>(channel_map.size());
  config_.input_device_id.clear();
  config_.channel_map.input_channels.clear();
  config_.channel_map.output_channels = channel_map;
  config_.device_name = entry.name;
  detail::ASIODriverFacts snapshot;
  {
    std::lock_guard<std::mutex> lock(facts_mutex_);
    output_channel_ids_.clear();
    for (const detail::ASIOChannelFacts& channel : facts_.outputs) {
      if (channel.supported) {
        output_channel_ids_.push_back(active_device_id_ +
                                      ":output:" + std::to_string(channel.index));
      }
    }
    snapshot = facts_;
  }
  // The catalogue reads live facts under its own lock, so it is never called
  // while facts_mutex_ is held.
  detail::rememberASIODriverFacts(entry.clsid, snapshot);
  initialized_.store(true, std::memory_order_release);
  return SessionGraphError::OK;
}

void ASIOAudioDriver::openOnApartment(const detail::ASIODriverEntry& entry,
                                      const AudioDriverConfig& requested,
                                      const std::vector<uint16_t>& channel_map,
                                      OpenOutcome& outcome) {
  const auto fail = [&outcome](SessionGraphError error, AudioRouteRuntimeOutcome route,
                               int32_t backend_error, std::string text) {
    outcome.error = error;
    outcome.outcome = route;
    outcome.backend_error = backend_error;
    outcome.detail = std::move(text);
  };

  IASIO* created = nullptr;
  const HRESULT created_result = backend_->createDriver(entry, created);
  if (FAILED(created_result) || created == nullptr) {
    fail(SessionGraphError::NotReady, AudioRouteRuntimeOutcome::OutputRouteUnavailable,
         static_cast<int32_t>(created_result), "The ASIO driver could not be created.");
    return;
  }
  asio_ = created;
  if (asio_->init(backend_->systemHandle()) == ASIOFalse) {
    char message[128] = {};
    asio_->getErrorMessage(message);
    message[sizeof(message) - 1] = '\0';
    fail(SessionGraphError::NotReady, AudioRouteRuntimeOutcome::OutputRouteUnavailable, 0,
         message[0] != '\0' ? message : "The ASIO driver failed to initialise.");
    return;
  }

  detail::ASIODriverFacts facts;
  const int32_t probe_error = detail::probeLoadedASIODriver(*asio_, facts);
  if (probe_error != 0) {
    fail(SessionGraphError::InternalError, AudioRouteRuntimeOutcome::BackendFailure, probe_error,
         "The ASIO driver did not answer its capability queries.");
    return;
  }
  facts.state = detail::ASIOProbeState::Loaded;

  for (const uint16_t channel : channel_map) {
    if (static_cast<size_t>(channel) >= facts.outputs.size()) {
      fail(SessionGraphError::InvalidParameter, AudioRouteRuntimeOutcome::ChannelMapInvalid, 0,
           "The channel map names an output channel the driver does not have.");
      return;
    }
  }
  for (const uint16_t channel : channel_map) {
    const detail::ASIOChannelFacts& channel_facts = facts.outputs[channel];
    if (!channel_facts.supported) {
      fail(SessionGraphError::NotSupported, AudioRouteRuntimeOutcome::OutputConversionFailed,
           channel_facts.sample_type,
           "The driver's sample type for an output channel is not supported.");
      return;
    }
  }

  // The rate is exact: there is no conversion in this backend.
  const auto rate = static_cast<ASIOSampleRate>(requested.sample_rate);
  const char* const rate_text = "The driver does not support the requested sample rate.";
  ASIOError error = asio_->canSampleRate(rate);
  if (error != ASE_OK) {
    fail(SessionGraphError::NotSupported, AudioRouteRuntimeOutcome::SampleRateUnsupported,
         static_cast<int32_t>(error), rate_text);
    return;
  }
  error = asio_->setSampleRate(rate);
  if (error != ASE_OK) {
    fail(SessionGraphError::NotSupported, AudioRouteRuntimeOutcome::SampleRateUnsupported,
         static_cast<int32_t>(error), rate_text);
    return;
  }
  ASIOSampleRate actual_rate = 0;
  error = asio_->getSampleRate(&actual_rate);
  if (error != ASE_OK || std::fabs(actual_rate - rate) >= 0.5) {
    fail(SessionGraphError::NotSupported, AudioRouteRuntimeOutcome::SampleRateUnsupported,
         static_cast<int32_t>(error), "The driver did not adopt the requested sample rate.");
    return;
  }
  facts.current_sample_rate = requested.sample_rate;

  // Buffer limits may depend on the rate, so they are read after it is set.
  long minimum = 0;
  long maximum = 0;
  long preferred = 0;
  long granularity = 0;
  error = asio_->getBufferSize(&minimum, &maximum, &preferred, &granularity);
  if (error != ASE_OK) {
    fail(SessionGraphError::InternalError, AudioRouteRuntimeOutcome::BackendFailure,
         static_cast<int32_t>(error), "The driver did not report its buffer sizes.");
    return;
  }
  facts.buffer_range = {static_cast<int32_t>(minimum), static_cast<int32_t>(maximum),
                        static_cast<int32_t>(preferred), static_cast<int32_t>(granularity)};
  const uint32_t resolved =
      detail::resolveASIOBufferSize(facts.buffer_range, requested.buffer_size);
  if (resolved == 0) {
    fail(SessionGraphError::NotSupported, AudioRouteRuntimeOutcome::BackendFailure, 0,
         "The driver offers no usable buffer size.");
    return;
  }

  // Everything the driver thread reads is sized here, before createBuffers.
  const size_t outputs = channel_map.size();
  const uint32_t chunk = std::min<uint32_t>(requested.buffer_size, resolved);
  buffer_infos_.assign(outputs, ASIOBufferInfo{});
  for (size_t index = 0; index < outputs; ++index) {
    buffer_infos_[index].isInput = ASIOFalse;
    buffer_infos_[index].channelNum = static_cast<long>(channel_map[index]);
  }
  channels_.assign(outputs, OutputChannel{});
  planar_storage_.assign(outputs * chunk, 0.0f);
  planar_pointers_.resize(outputs);
  for (size_t index = 0; index < outputs; ++index) {
    planar_pointers_[index] = planar_storage_.data() + index * chunk;
    const auto format = detail::asioOutputFormatFor(facts.outputs[channel_map[index]].sample_type);
    channels_[index].format = *format;
    channels_[index].bytes_per_sample = bytesPerSample(*format);
  }
  driver_frames_ = resolved;
  chunk_frames_ = chunk;
  sample_rate_ = requested.sample_rate;

  error = asio_->createBuffers(buffer_infos_.data(), static_cast<long>(outputs),
                               static_cast<long>(resolved), &callbacks_);
  if (error != ASE_OK) {
    fail(SessionGraphError::InternalError, AudioRouteRuntimeOutcome::BackendFailure,
         static_cast<int32_t>(error), "The driver could not create its buffers.");
    return;
  }
  buffers_created_ = true;
  for (size_t index = 0; index < outputs; ++index) {
    channels_[index].buffers[0] = buffer_infos_[index].buffers[0];
    channels_[index].buffers[1] = buffer_infos_[index].buffers[1];
    if (channels_[index].buffers[0] == nullptr || channels_[index].buffers[1] == nullptr) {
      fail(SessionGraphError::InternalError, AudioRouteRuntimeOutcome::BackendFailure, 0,
           "The driver returned a null output buffer.");
      return;
    }
  }

  // A driver that supports ASIOOutputReady expects it after every buffer fill.
  post_output_ready_ = asio_->outputReady() == ASE_OK;
  latencies_dirty_.store(true, std::memory_order_release);
  refreshLatencies();

  physical_output_channels_ = static_cast<uint32_t>(facts.outputs.size());
  facts.current_buffer_size = resolved;
  facts.open_in_process = true;
  {
    std::lock_guard<std::mutex> lock(facts_mutex_);
    facts_ = std::move(facts);
  }
  render_ready_.store(true, std::memory_order_release);
  outcome.error = SessionGraphError::OK;
  outcome.outcome = AudioRouteRuntimeOutcome::Healthy;
}

void ASIOAudioDriver::closeOnApartment() noexcept {
  if (asio_ == nullptr) {
    return;
  }
  if (started_) {
    (void)asio_->stop();
    started_ = false;
  }
  if (buffers_created_) {
    (void)asio_->disposeBuffers();
    buffers_created_ = false;
  }
  asio_->Release();
  asio_ = nullptr;
}

void ASIOAudioDriver::teardown() noexcept {
  stopping_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  render_ready_.store(false, std::memory_order_release);
  clearCallback();
  if (asio_ != nullptr && apartment_ && apartment_->ready()) {
    try {
      apartment_->run([this] { closeOnApartment(); });
    } catch (...) {
      // The apartment thread owns the driver; nothing else can release it.
    }
  }
  buffer_infos_.clear();
  channels_.clear();
  planar_pointers_.clear();
  planar_storage_.clear();
  driver_frames_ = 0;
  chunk_frames_ = 0;
  initialized_.store(false, std::memory_order_release);
  if (slot_held_) {
    g_open_driver.store(nullptr, std::memory_order_release);
    detail::releaseASIODriverSlot(*this);
    slot_held_ = false;
  }
  {
    std::lock_guard<std::mutex> lock(facts_mutex_);
    facts_.open_in_process = false;
  }
  stopping_.store(false, std::memory_order_release);
}

SessionGraphError ASIOAudioDriver::start(IAudioCallback* callback) {
  if (callback == nullptr) {
    return SessionGraphError::InvalidParameter;
  }
  if (!initialized_.load(std::memory_order_acquire) ||
      route_outcome_.load(std::memory_order_acquire) != AudioRouteRuntimeOutcome::Healthy ||
      running_.load(std::memory_order_acquire) || started_) {
    return SessionGraphError::NotReady;
  }

  stopping_.store(false, std::memory_order_release);
  pending_discontinuity_.store(true, std::memory_order_release);
  running_frames_ = 0;
  callback_target_.replaceAndDrain(callback);

  ASIOError error = ASE_OK;
  try {
    apartment_->run([this, &error] {
      error = asio_->start();
      if (error == ASE_OK) {
        started_ = true;
      } else {
        (void)asio_->stop();
      }
    });
  } catch (...) {
    error = ASE_HWMalfunction;
  }
  if (error != ASE_OK) {
    markTerminalFailure(static_cast<int32_t>(error));
    return SessionGraphError::InternalError;
  }
  running_.store(true, std::memory_order_release);
  return SessionGraphError::OK;
}

SessionGraphError ASIOAudioDriver::stop() {
  running_.store(false, std::memory_order_release);
  if (!started_) {
    clearCallback();
    return SessionGraphError::OK;
  }

  // Silence first, then the driver: callbacks that race with the stop write
  // zeros instead of reaching the host callback.
  stopping_.store(true, std::memory_order_release);
  clearCallback();
  ASIOError error = ASE_OK;
  try {
    apartment_->run([this, &error] {
      error = asio_->stop();
      started_ = false;
    });
  } catch (...) {
    error = ASE_HWMalfunction;
  }
  stopping_.store(false, std::memory_order_release);
  if (error != ASE_OK) {
    markTerminalFailure(static_cast<int32_t>(error));
    return SessionGraphError::InternalError;
  }
  return SessionGraphError::OK;
}

bool ASIOAudioDriver::isRunning() const {
  return running_.load(std::memory_order_acquire);
}

const AudioDriverConfig& ASIOAudioDriver::getConfig() const {
  return config_;
}

std::string ASIOAudioDriver::getDriverName() const {
  return "ASIO";
}

void ASIOAudioDriver::refreshLatencies() const {
  if (!latencies_dirty_.exchange(false, std::memory_order_acq_rel) || asio_ == nullptr ||
      !apartment_) {
    return;
  }
  try {
    apartment_->run([this] {
      long input = 0;
      long output = 0;
      const bool measured = asio_->getLatencies(&input, &output) == ASE_OK && output >= 0;
      output_latency_frames_.store(measured ? static_cast<uint32_t>(output) : 0,
                                   std::memory_order_release);
      latency_complete_.store(measured, std::memory_order_release);
    });
  } catch (...) {
    latency_complete_.store(false, std::memory_order_release);
  }
}

uint32_t ASIOAudioDriver::getLatencySamples() const {
  refreshLatencies();
  return latency_complete_.load(std::memory_order_acquire)
             ? output_latency_frames_.load(std::memory_order_acquire)
             : 0;
}

AudioIoTelemetry ASIOAudioDriver::getTelemetry() const noexcept {
  AudioIoTelemetry telemetry;
  telemetry.route_outcome = route_outcome_.load(std::memory_order_acquire);
  telemetry.route_backend_error = route_backend_error_.load(std::memory_order_acquire);
  telemetry.output_discontinuities = output_discontinuities_.load(std::memory_order_acquire);
  return telemetry;
}

AudioDriverCapabilities ASIOAudioDriver::getCapabilities() const {
  AudioDriverCapabilities capabilities;
  capabilities.backend = AudioBackend::ASIO;
  capabilities.platform = AudioPlatform::Windows;
  // The driver owns the device and the SDK exposes no sharing control.
  capabilities.supports_exclusive_mode = true;
  capabilities.supports_shared_mode = false;
  capabilities.supports_device_hot_swap = false;
  capabilities.supports_input = false;
  if (!initialized_.load(std::memory_order_acquire)) {
    return capabilities;
  }
  std::lock_guard<std::mutex> lock(facts_mutex_);
  capabilities.min_output_channels = 1;
  capabilities.max_output_channels = physical_output_channels_;
  capabilities.supports_multichannel_output = physical_output_channels_ > 2;
  capabilities.native_sample_rates = facts_.sample_rates;
  capabilities.native_buffer_sizes = detail::listASIOBufferSizes(facts_.buffer_range);
  capabilities.output_channel_ids = output_channel_ids_;
  capabilities.reports_hardware_latency =
      latency_complete_.load(std::memory_order_acquire) &&
      output_latency_frames_.load(std::memory_order_acquire) > 0;
  return capabilities;
}

AudioIoRouteState ASIOAudioDriver::getAudioIoRouteState() const {
  refreshLatencies();
  AudioIoRouteState state;
  const AudioRouteRuntimeOutcome outcome = route_outcome_.load(std::memory_order_acquire);
  state.detail = detail_;
  if (running_.load(std::memory_order_acquire) && outcome == AudioRouteRuntimeOutcome::Healthy) {
    state.state = AudioRouteState::Running;
  } else if (outcome == AudioRouteRuntimeOutcome::OutputRouteUnavailable) {
    state.state = AudioRouteState::OutputUnavailable;
  } else if (outcome == AudioRouteRuntimeOutcome::PermissionDenied) {
    state.state = AudioRouteState::PermissionDenied;
  } else if (outcome == AudioRouteRuntimeOutcome::SampleRateChanged ||
             outcome == AudioRouteRuntimeOutcome::BufferSizeChanged ||
             outcome == AudioRouteRuntimeOutcome::FormatChanged) {
    state.state = AudioRouteState::ReconfigurationRequired;
    state.detail =
        "The ASIO driver changed its format or asked for a reset; reinitialize explicitly.";
  } else if (outcome != AudioRouteRuntimeOutcome::Healthy) {
    state.state = AudioRouteState::Failed;
    if (state.detail.empty()) {
      state.detail = "ASIO reported a terminal route failure; reinitialize explicitly.";
    }
  } else {
    state.state = AudioRouteState::Inactive;
  }

  state.selected_output_device_id = selected_device_id_;
  state.requested_sample_rate = requested_sample_rate_;
  state.requested_buffer_size = requested_buffer_size_;
  state.requested_output_channels = config_.num_outputs;
  if (!initialized_.load(std::memory_order_acquire)) {
    return state;
  }
  state.active_output_device_id = active_device_id_;
  state.active_output_channel_map = config_.channel_map.output_channels;
  state.actual_sample_rate = config_.sample_rate;
  state.actual_buffer_size = config_.buffer_size;
  state.output_client_sample_rate = config_.sample_rate;
  state.output_physical_sample_rate = config_.sample_rate;
  state.resolved_output_channels = config_.num_outputs;
  state.output_client_format_channels = config_.num_outputs;
  state.output_conversion_active = false;

  // One measured term: the driver's output figure, which already contains its
  // buffer period (see the class comment). The rest do not exist for ASIO.
  if (latency_complete_.load(std::memory_order_acquire)) {
    AudioLatencyBreakdown& latency = state.latency;
    latency.output_device_frames = output_latency_frames_.load(std::memory_order_acquire);
    latency.output_safety_offset_frames = 0;
    latency.output_stream_frames = 0;
    latency.output_converter_frames = 0;
    latency.callback_buffer_frames = 0;
    latency.aggregate_or_audio_unit_frames = 0;
    latency.output_audio_unit_frames = 0;
    latency.complete = true;
  }
  return state;
}

detail::ASIODriverFacts ASIOAudioDriver::liveFacts() const {
  std::lock_guard<std::mutex> lock(facts_mutex_);
  return facts_;
}

void ASIOAudioDriver::publishOutcome(AudioRouteRuntimeOutcome outcome,
                                     int32_t backend_error) noexcept {
  // The first outcome after a successful open describes the cause; later ones
  // (a reset request that follows a rate change) do not replace it.
  AudioRouteRuntimeOutcome expected = AudioRouteRuntimeOutcome::Healthy;
  if (route_outcome_.compare_exchange_strong(expected, outcome, std::memory_order_acq_rel)) {
    route_backend_error_.store(backend_error, std::memory_order_release);
  }
}

void ASIOAudioDriver::markTerminalFailure(int32_t backend_error) noexcept {
  publishOutcome(AudioRouteRuntimeOutcome::BackendFailure, backend_error);
  running_.store(false, std::memory_order_release);
  clearCallback();
}

void ASIOAudioDriver::clearCallback() noexcept {
  callback_target_.replaceAndDrain(nullptr);
}

void ASIOAudioDriver::onBufferSwitch(long index, ASIOBool) {
  ASIOAudioDriver* driver = g_open_driver.load(std::memory_order_acquire);
  if (driver != nullptr) {
    driver->renderBuffer(index, nullptr);
  }
}

ASIOTime* ASIOAudioDriver::onBufferSwitchTimeInfo(ASIOTime* time, long index, ASIOBool) {
  ASIOAudioDriver* driver = g_open_driver.load(std::memory_order_acquire);
  if (driver != nullptr) {
    driver->renderBuffer(index, time);
  }
  return nullptr;
}

void ASIOAudioDriver::onSampleRateDidChange(ASIOSampleRate rate) {
  ASIOAudioDriver* driver = g_open_driver.load(std::memory_order_acquire);
  if (driver != nullptr) {
    driver->sampleRateChanged(rate);
  }
}

long ASIOAudioDriver::onAsioMessage(long selector, long value, void*, double*) {
  ASIOAudioDriver* driver = g_open_driver.load(std::memory_order_acquire);
  return driver != nullptr ? driver->handleMessage(selector, value) : 0;
}

long ASIOAudioDriver::handleMessage(long selector, long value) noexcept {
  switch (selector) {
  case kAsioSelectorSupported:
    switch (value) {
    case kAsioSelectorSupported:
    case kAsioEngineVersion:
    case kAsioResetRequest:
    case kAsioBufferSizeChange:
    case kAsioResyncRequest:
    case kAsioLatenciesChanged:
    case kAsioSupportsTimeInfo:
      return 1;
    default:
      return 0;
    }
  case kAsioEngineVersion:
    return 2;
  case kAsioSupportsTimeInfo:
    return 1;
  case kAsioResetRequest:
    publishOutcome(AudioRouteRuntimeOutcome::FormatChanged, 0);
    return 1;
  case kAsioBufferSizeChange:
    publishOutcome(AudioRouteRuntimeOutcome::BufferSizeChanged, 0);
    return 1;
  case kAsioResyncRequest:
    output_discontinuities_.fetch_add(1, std::memory_order_acq_rel);
    pending_discontinuity_.store(true, std::memory_order_release);
    return 1;
  case kAsioLatenciesChanged:
    latencies_dirty_.store(true, std::memory_order_release);
    return 1;
  default:
    return 0;
  }
}

void ASIOAudioDriver::sampleRateChanged(double rate) noexcept {
  if (std::fabs(rate - static_cast<double>(sample_rate_)) < 0.5) {
    return;
  }
  publishOutcome(AudioRouteRuntimeOutcome::SampleRateChanged, 0);
}

uint64_t ASIOAudioDriver::hostTimeNanoseconds() const noexcept {
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  const auto ticks = static_cast<uint64_t>(counter.QuadPart);
  const uint64_t seconds = ticks / qpc_frequency_;
  const uint64_t remainder = ticks % qpc_frequency_;
  const uint64_t nanoseconds =
      seconds * 1'000'000'000ULL + (remainder * 1'000'000'000ULL) / qpc_frequency_;
  // Zero means unavailable in the block contract.
  return nanoseconds == 0 ? 1 : nanoseconds;
}

void ASIOAudioDriver::writeSilence(long index) noexcept {
  for (const OutputChannel& channel : channels_) {
    std::memset(channel.buffers[index], 0,
                static_cast<size_t>(driver_frames_) * channel.bytes_per_sample);
  }
}

void ASIOAudioDriver::renderBuffer(long index, const ASIOTime* time) noexcept {
  const FloatingPointModeGuard floating_point_guard;
  const uint64_t entry_nanoseconds = hostTimeNanoseconds();
  if (!render_ready_.load(std::memory_order_acquire) || (index != 0 && index != 1)) {
    return;
  }

  using Lease = detail::RealtimeBorrowedTarget<IAudioCallback>::Lease;
  Lease lease = stopping_.load(std::memory_order_acquire) ? Lease{} : callback_target_.tryAcquire();
  if (lease) {
    const bool position_valid =
        time != nullptr && (time->timeInfo.flags & kSamplePositionValid) != 0;
    const uint64_t base_position =
        position_valid ? (static_cast<uint64_t>(time->timeInfo.samplePosition.hi) << 32) |
                             static_cast<uint64_t>(time->timeInfo.samplePosition.lo)
                       : running_frames_;
    bool discontinuity = pending_discontinuity_.exchange(false, std::memory_order_acq_rel);

    // A driver buffer larger than the configured block size is delivered in
    // chunks: the host never sees a block above the size it asked for.
    uint32_t done = 0;
    while (done < driver_frames_) {
      const uint32_t frames = std::min(chunk_frames_, driver_frames_ - done);
      for (float* channel : planar_pointers_) {
        std::fill_n(channel, frames, 0.0f);
      }
      AudioProcessBlock block;
      block.output_buffers = planar_pointers_.data();
      block.num_output_channels = static_cast<uint16_t>(planar_pointers_.size());
      block.num_frames = frames;
      block.device_sample_position = base_position + done;
      block.host_time_nanoseconds =
          entry_nanoseconds + (static_cast<uint64_t>(done) * 1'000'000'000ULL) / sample_rate_;
      block.discontinuity = discontinuity;
      lease.get()->processAudio(block);

      for (size_t channel = 0; channel < channels_.size(); ++channel) {
        const OutputChannel& output = channels_[channel];
        convertChannel(planar_pointers_[channel],
                       static_cast<std::byte*>(output.buffers[index]) +
                           static_cast<size_t>(done) * output.bytes_per_sample,
                       frames, output.format);
      }
      discontinuity = false;
      done += frames;
    }
    running_frames_ += driver_frames_;
    lease = Lease{};
  } else {
    writeSilence(index);
  }

  if (post_output_ready_) {
    (void)asio_->outputReady();
  }
}

std::unique_ptr<IAudioDriver> createASIOAudioDriver() {
  return std::make_unique<ASIOAudioDriver>();
}

} // namespace orpheus

#endif
