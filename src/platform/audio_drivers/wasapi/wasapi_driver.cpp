// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_driver.h"

#include <orpheus/performance_monitor.h>

#include "../../../core/audio_io/output_route.h"
#include "../../../core/audio_io/route_state.h"
#include "../../../core/common/realtime_counter.h"
#include "wasapi_endpoint_notifier.h"
#include "wasapi_format_negotiation.h"
#include "wasapi_text.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <objbase.h>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <xmmintrin.h>
#define ORPHEUS_WASAPI_HAS_MXCSR 1
#else
#define ORPHEUS_WASAPI_HAS_MXCSR 0
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace orpheus {
namespace {

static_assert(detail::kWASAPIStreamFlagAutoConvertPcm == AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM);
static_assert(detail::kWASAPIStreamFlagSrcDefaultQuality ==
              AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY);

#if ORPHEUS_WASAPI_HAS_MXCSR
// MXCSR flush-to-zero (bit 15) and denormals-are-zero (bit 6).
constexpr unsigned int kMxcsrFlushDenormals = 0x8040u;
#endif

uint32_t framesFromReferenceTime(REFERENCE_TIME duration, uint32_t sample_rate) noexcept {
  if (duration <= 0 || sample_rate == 0) {
    return 0;
  }
  const uint64_t frames = static_cast<uint64_t>(duration) * sample_rate / 10'000'000ULL;
  return static_cast<uint32_t>(std::min<uint64_t>(frames, std::numeric_limits<uint32_t>::max()));
}

/// Every service the runtime holds between initialize() and cleanup().
enum class ComService : uint8_t {
  MtaUsage,
  Enumerator,
  Device,
  Client,
  RenderClient,
  Clock,
  Notifier,
  Count,
};

#if !defined(NDEBUG)
/// Diagnostic builds: the thread that acquired each service, checked when the
/// service is released. Release builds keep nothing and check nothing.
class ComServiceThreads final {
public:
  void acquired(ComService service) noexcept {
    threads_[static_cast<size_t>(service)] = std::this_thread::get_id();
  }
  void released(ComService service) noexcept {
    std::thread::id& owner = threads_[static_cast<size_t>(service)];
    assert(owner == std::this_thread::get_id() &&
           "a WASAPI service is released on a thread other than the one that acquired it");
    owner = std::thread::id{};
  }

private:
  std::array<std::thread::id, static_cast<size_t>(ComService::Count)> threads_{};
};
#else
class ComServiceThreads final {
public:
  void acquired(ComService) noexcept {}
  void released(ComService) noexcept {}
};
#endif

class WASAPIComRenderRuntime final : public detail::IWASAPIRenderRuntime {
public:
  ~WASAPIComRenderRuntime() override {
    cleanup();
  }

  SessionGraphError initialize(const AudioDriverConfig& requested,
                               detail::WASAPIResolvedFormat& resolved) override {
    cleanup();
    last_error_.store(0, std::memory_order_release);

    // The driver's owner thread acquires and releases the stream's COM
    // objects; the render thread, which joins the multithreaded apartment
    // itself, renders through them. Holding the multithreaded apartment from
    // here to cleanup() puts the owner thread in it, whatever thread that is.
    HRESULT result = CoIncrementMTAUsage(&mta_usage_);
    if (FAILED(result)) {
      mta_usage_ = nullptr;
      recordFailure(result);
      return SessionGraphError::InternalError;
    }
    service_threads_.acquired(ComService::MtaUsage);

    result =
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                         __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator_));
    if (FAILED(result)) {
      enumerator_ = nullptr;
      recordFailure(result);
      cleanup();
      return SessionGraphError::InternalError;
    }
    service_threads_.acquired(ComService::Enumerator);

    follows_default_ = requested.output_device_id.empty();
    if (follows_default_) {
      result = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    } else {
      const std::wstring id = detail::wasapiUtf8ToWide(requested.output_device_id.substr(7));
      result = id.empty() ? E_INVALIDARG : enumerator_->GetDevice(id.c_str(), &device_);
    }
    if (device_ != nullptr) {
      service_threads_.acquired(ComService::Device);
    }
    if (FAILED(result) || device_ == nullptr) {
      recordFailure(result);
      const bool followed_default = follows_default_;
      cleanup();
      return followed_default ? SessionGraphError::NotReady : SessionGraphError::InvalidParameter;
    }

    result = activateClient();
    if (FAILED(result)) {
      recordFailure(result);
      cleanup();
      return SessionGraphError::NotReady;
    }

    WAVEFORMATEX* mix_format = nullptr;
    result = client_->GetMixFormat(&mix_format);
    if (FAILED(result) || mix_format == nullptr) {
      recordFailure(result);
      cleanup();
      return SessionGraphError::InternalError;
    }

    // The stream keeps the endpoint's own channel count and speaker layout;
    // only the sample rate follows the host.
    const uint32_t mix_rate = mix_format->nSamplesPerSec;
    const uint16_t mix_channels = mix_format->nChannels;
    const size_t mix_bytes = sizeof(WAVEFORMATEX) + mix_format->cbSize;
    std::vector<std::byte> requested_bytes;
    const bool built = detail::buildWASAPIRequestDescriptor(mix_format, mix_bytes,
                                                            requested.sample_rate, requested_bytes);
    CoTaskMemFree(mix_format);
    detail::WASAPIFormatShape requested_shape;
    if (!built || !detail::validateWASAPINativeFormat(requested_bytes.data(),
                                                      requested_bytes.size(), requested_shape)) {
      cleanup();
      return SessionGraphError::InvalidParameter;
    }
    auto* requested_format = reinterpret_cast<WAVEFORMATEX*>(requested_bytes.data());

    WAVEFORMATEX* closest = nullptr;
    const HRESULT support =
        client_->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, requested_format, &closest);
    detail::WASAPIFormatOffer offer;
    offer.mix_rate = mix_rate;
    offer.requested_rate = requested.sample_rate;
    offer.requested_channels = mix_channels;
    if (support == S_OK) {
      offer.support = detail::WASAPIFormatSupport::Exact;
    } else if (support == S_FALSE && closest != nullptr) {
      offer.support = detail::WASAPIFormatSupport::Closest;
      offer.closest_rate = closest->nSamplesPerSec;
      offer.closest_channels = closest->nChannels;
    } else {
      offer.support = FAILED(support) ? detail::WASAPIFormatSupport::Failed
                                      : detail::WASAPIFormatSupport::Unsupported;
    }
    // A rate that differs from the mix rate is converted by the engine.
    const detail::WASAPIFormatChoice choice = detail::chooseWASAPIFormat(offer);
    std::vector<std::byte> selected_bytes;
    if (choice.source == detail::WASAPIFormatSource::Requested) {
      selected_bytes = std::move(requested_bytes);
    } else if (choice.source == detail::WASAPIFormatSource::Closest) {
      const size_t closest_bytes = sizeof(WAVEFORMATEX) + closest->cbSize;
      selected_bytes.resize(closest_bytes);
      std::memcpy(selected_bytes.data(), closest, closest_bytes);
    }
    CoTaskMemFree(closest);
    if (choice.source == detail::WASAPIFormatSource::None) {
      if (FAILED(support)) {
        recordFailure(support);
      }
      cleanup();
      return choice.error;
    }

    auto* selected_format = reinterpret_cast<WAVEFORMATEX*>(selected_bytes.data());
    detail::WASAPIFormatShape selected_shape;
    if (!detail::validateWASAPINativeFormat(selected_bytes.data(), selected_bytes.size(),
                                            selected_shape)) {
      cleanup();
      return SessionGraphError::InvalidParameter;
    }

    // IAudioClient3 takes the engine's own format only, so a stream the engine
    // has to rate-convert opens the classic way.
    uint32_t engine_period_frames = 0;
    bool low_latency = false;
    if (choice.stream_flags == 0) {
      low_latency =
          initializeLowLatency(requested.buffer_size, selected_format, engine_period_frames);
      if (client_ == nullptr) {
        cleanup();
        return SessionGraphError::NotReady;
      }
    }
    if (!low_latency) {
      // A buffer of the host's size alone can be little more than one device
      // period, so one late wake would empty it: keep at least two periods.
      REFERENCE_TIME default_period = 0;
      REFERENCE_TIME minimum_period = 0;
      if (FAILED(client_->GetDevicePeriod(&default_period, &minimum_period))) {
        default_period = 0;
      }
      const REFERENCE_TIME requested_duration = detail::wasapiSharedBufferDuration(
          requested.buffer_size, selected_format->nSamplesPerSec, default_period);
      const DWORD stream_flags =
          static_cast<DWORD>(AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST) |
          static_cast<DWORD>(choice.stream_flags);
      result = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags, requested_duration, 0,
                                   selected_format, nullptr);
      if (FAILED(result)) {
        recordFailure(result);
        cleanup();
        return SessionGraphError::NotReady;
      }
      if (engine_period_frames == 0) {
        engine_period_frames =
            framesFromReferenceTime(default_period, selected_format->nSamplesPerSec);
      }
    }

    result = client_->GetBufferSize(&buffer_frames_);
    if (SUCCEEDED(result) && buffer_frames_ != 0) {
      result = client_->GetService(__uuidof(IAudioRenderClient),
                                   reinterpret_cast<void**>(&render_client_));
      if (render_client_ != nullptr) {
        service_threads_.acquired(ComService::RenderClient);
      }
    }
    if (FAILED(result) || buffer_frames_ == 0 || render_client_ == nullptr) {
      recordFailure(result);
      cleanup();
      return SessionGraphError::NotReady;
    }

    // The device clock is optional: without it blocks carry no host time.
    if (FAILED(client_->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(&clock_)))) {
      clock_ = nullptr;
    }
    if (clock_ != nullptr) {
      service_threads_.acquired(ComService::Clock);
    }
    LARGE_INTEGER counter_frequency{};
    if (clock_ != nullptr &&
        (FAILED(clock_->GetFrequency(&clock_frequency_)) || clock_frequency_ == 0 ||
         QueryPerformanceFrequency(&counter_frequency) == 0 || counter_frequency.QuadPart <= 0)) {
      service_threads_.released(ComService::Clock);
      clock_->Release();
      clock_ = nullptr;
      clock_frequency_ = 0;
    }
    counter_frequency_ = clock_ != nullptr ? static_cast<uint64_t>(counter_frequency.QuadPart) : 0;

    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_ == nullptr) {
      recordFailure(HRESULT_FROM_WIN32(GetLastError()));
      cleanup();
      return SessionGraphError::InternalError;
    }
    result = client_->SetEventHandle(event_);
    if (FAILED(result)) {
      recordFailure(result);
      cleanup();
      return SessionGraphError::InternalError;
    }

    float32_ = selected_shape.encoding == detail::WASAPISampleType::Float32;
    stream_rate_ = selected_shape.sample_rate;
    resolved.sample_rate = selected_shape.sample_rate;
    resolved.buffer_size = static_cast<uint16_t>(
        std::min<UINT32>(buffer_frames_, std::numeric_limits<uint16_t>::max()));
    resolved.stream_channels = selected_shape.channels;
    resolved.float32 = float32_;
    resolved.format_shape = selected_shape;
    resolved.device_sample_rate = mix_rate;
    resolved.stream_flags = choice.stream_flags;
    resolved.engine_period_frames = engine_period_frames;
    resolved.low_latency = low_latency;
    REFERENCE_TIME stream_latency = 0;
    if (SUCCEEDED(client_->GetStreamLatency(&stream_latency)) && stream_latency >= 0) {
      resolved.stream_latency_frames =
          framesFromReferenceTime(stream_latency, selected_shape.sample_rate);
    }
    LPWSTR endpoint_id = nullptr;
    if (SUCCEEDED(device_->GetId(&endpoint_id)) && endpoint_id != nullptr) {
      resolved.endpoint_id = "wasapi:" + detail::wasapiWideToUtf8(endpoint_id);
    }
    CoTaskMemFree(endpoint_id);

    // Endpoint notifications are best effort: without them a lost endpoint is
    // still reported by the stream itself, only later.
    opened_endpoint_id_ = resolved.endpoint_id;
    if (!opened_endpoint_id_.empty()) {
      notifier_ = detail::WasapiEndpointNotifier::create(
          [this](const detail::WasapiEndpointNotification& notification) {
            onEndpointNotification(notification);
          });
      if (notifier_) {
        service_threads_.acquired(ComService::Notifier);
      }
    }
    return SessionGraphError::OK;
  }

  detail::WASAPIRenderStatus prefillSilence(uint32_t target_frames,
                                            uint32_t& frames) noexcept override {
    frames = 0;
    if (client_ == nullptr || render_client_ == nullptr) {
      return detail::WASAPIRenderStatus::BackendFailure;
    }
    UINT32 padding = 0;
    HRESULT result = client_->GetCurrentPadding(&padding);
    if (FAILED(result)) {
      return failureStatus(result);
    }
    const UINT32 target = std::min<UINT32>(target_frames, buffer_frames_);
    if (padding >= target) {
      return detail::WASAPIRenderStatus::Ready;
    }
    const UINT32 free_frames = target - padding;
    BYTE* device_buffer = nullptr;
    result = render_client_->GetBuffer(free_frames, &device_buffer);
    if (FAILED(result)) {
      return failureStatus(result);
    }
    result = render_client_->ReleaseBuffer(free_frames, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(result)) {
      return failureStatus(result);
    }
    frames = free_frames;
    return detail::WASAPIRenderStatus::Ready;
  }

  detail::WASAPIRenderStatus start() noexcept override {
    // A code an earlier, rolled-back start recorded says nothing about this run.
    last_error_.store(0, std::memory_order_release);
    return client_ == nullptr ? detail::WASAPIRenderStatus::BackendFailure
                              : statusFromHRESULT(client_->Start());
  }

  void signalStop() noexcept override {
    if (event_ != nullptr) {
      SetEvent(event_);
    }
  }

  detail::WASAPIRenderStatus wait() noexcept override {
    if (event_ == nullptr) {
      return detail::WASAPIRenderStatus::BackendFailure;
    }
    const DWORD result = WaitForSingleObject(event_, 2000);
    if (result == WAIT_OBJECT_0) {
      return detail::WASAPIRenderStatus::Ready;
    }
    if (result == WAIT_TIMEOUT) {
      return detail::WASAPIRenderStatus::Timeout;
    }
    recordFailure(HRESULT_FROM_WIN32(GetLastError()));
    return detail::WASAPIRenderStatus::BackendFailure;
  }

  detail::WASAPIRenderStatus getPadding(uint32_t& padding) noexcept override {
    padding = 0;
    if (client_ == nullptr) {
      return detail::WASAPIRenderStatus::BackendFailure;
    }
    const HRESULT result = client_->GetCurrentPadding(&padding);
    if (FAILED(result)) {
      return failureStatus(result);
    }
    return padding >= buffer_frames_ ? detail::WASAPIRenderStatus::NoFrames
                                     : detail::WASAPIRenderStatus::Ready;
  }

  detail::WASAPIRenderStatus acquire(uint32_t frames, BYTE*& device_buffer) noexcept override {
    device_buffer = nullptr;
    if (render_client_ == nullptr || frames == 0) {
      return detail::WASAPIRenderStatus::BackendFailure;
    }
    return statusFromHRESULT(render_client_->GetBuffer(frames, &device_buffer));
  }

  detail::WASAPIRenderStatus release(uint32_t frames) noexcept override {
    if (render_client_ == nullptr) {
      return detail::WASAPIRenderStatus::BackendFailure;
    }
    return statusFromHRESULT(render_client_->ReleaseBuffer(frames, 0));
  }

  detail::WASAPIRenderStatus stop() noexcept override {
    return client_ == nullptr ? detail::WASAPIRenderStatus::Ready
                              : statusFromHRESULT(client_->Stop());
  }

  detail::WASAPIRenderStatus reset() noexcept override {
    // Stop() keeps the queued audio; without a reset the next Start() would
    // play the tail of the previous run.
    return client_ == nullptr ? detail::WASAPIRenderStatus::Ready
                              : statusFromHRESULT(client_->Reset());
  }

  void cleanup() noexcept override {
    // First: once this returns no notification can touch the event below.
    if (notifier_) {
      service_threads_.released(ComService::Notifier);
      notifier_.reset();
    }
    opened_endpoint_id_.clear();
    follows_default_ = false;
    default_moved_.store(false, std::memory_order_release);
    float32_ = false;
    buffer_frames_ = 0;
    stream_rate_ = 0;
    clock_frequency_ = 0;
    if (event_ != nullptr) {
      CloseHandle(event_);
      event_ = nullptr;
    }
    if (clock_ != nullptr) {
      service_threads_.released(ComService::Clock);
      clock_->Release();
      clock_ = nullptr;
    }
    if (render_client_ != nullptr) {
      service_threads_.released(ComService::RenderClient);
      render_client_->Release();
      render_client_ = nullptr;
    }
    if (client_ != nullptr) {
      service_threads_.released(ComService::Client);
      client_->Release();
      client_ = nullptr;
    }
    if (device_ != nullptr) {
      service_threads_.released(ComService::Device);
      device_->Release();
      device_ = nullptr;
    }
    if (enumerator_ != nullptr) {
      service_threads_.released(ComService::Enumerator);
      enumerator_->Release();
      enumerator_ = nullptr;
    }
    if (mta_usage_ != nullptr) {
      service_threads_.released(ComService::MtaUsage);
      CoDecrementMTAUsage(mta_usage_);
      mta_usage_ = nullptr;
    }
  }

  uint32_t bufferFrames() const noexcept override {
    return buffer_frames_;
  }
  bool float32() const noexcept override {
    return float32_;
  }

  uint64_t monotonicNanoseconds() noexcept override {
    LARGE_INTEGER counter{};
    LARGE_INTEGER frequency{};
    if (QueryPerformanceCounter(&counter) == 0 || QueryPerformanceFrequency(&frequency) == 0 ||
        counter.QuadPart <= 0 || frequency.QuadPart <= 0) {
      return 0;
    }
    const auto ticks = static_cast<uint64_t>(counter.QuadPart);
    const auto per_second = static_cast<uint64_t>(frequency.QuadPart);
    return ticks / per_second * 1'000'000'000ULL +
           ticks % per_second * 1'000'000'000ULL / per_second;
  }

  bool clockPosition(uint64_t& played_frames, uint64_t& host_time_ns) noexcept override {
    played_frames = 0;
    host_time_ns = 0;
    if (clock_ == nullptr) {
      return false;
    }
    UINT64 position = 0;
    UINT64 counter_stamp = 0;
    LARGE_INTEGER counter{};
    if (clock_->GetPosition(&position, &counter_stamp) != S_OK ||
        QueryPerformanceCounter(&counter) == 0 || counter.QuadPart <= 0) {
      return false;
    }
    // Position is in units of the clock frequency. Split the divisions so a
    // long-running stream or a long-running machine cannot overflow the
    // intermediate products.
    played_frames = position / clock_frequency_ * stream_rate_ +
                    position % clock_frequency_ * stream_rate_ / clock_frequency_;
    const uint64_t ticks = static_cast<uint64_t>(counter.QuadPart);
    const uint64_t now_ns = ticks / counter_frequency_ * 1'000'000'000ULL +
                            ticks % counter_frequency_ * 1'000'000'000ULL / counter_frequency_;
    host_time_ns = detail::wasapiClockHostTime(counter_stamp, now_ns);
    return host_time_ns != 0;
  }

  bool defaultEndpointMoved() const noexcept override {
    return default_moved_.load(std::memory_order_acquire);
  }

  int32_t lastError() const noexcept override {
    return last_error_.load(std::memory_order_acquire);
  }

  bool enterRenderThread() noexcept override {
    render_com_initialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
#if ORPHEUS_WASAPI_HAS_MXCSR
    // Denormal results cost orders of magnitude more than normal ones on x86;
    // a decaying tail must not stall the render thread.
    saved_mxcsr_ = _mm_getcsr();
    _mm_setcsr(saved_mxcsr_ | kMxcsrFlushDenormals);
#endif
    // The thread's own priority first: it is what keeps the thread ahead of
    // normal work where the multimedia class scheduler does nothing (its
    // service can be disabled, and Wine's is a stub). Where the scheduler
    // works it takes the priority over, and hands this one back on revert.
    const HANDLE thread = GetCurrentThread();
    saved_thread_priority_ = GetThreadPriority(thread);
    thread_priority_raised_ = saved_thread_priority_ != THREAD_PRIORITY_ERROR_RETURN &&
                              SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL) != 0;
    // "Pro Audio" is the multimedia class scheduler task for low-latency
    // audio: the thread runs at real-time priority, ahead of normal work.
    DWORD task_index = 0;
    mmcss_task_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
    return mmcss_task_ != nullptr || thread_priority_raised_;
  }

  void leaveRenderThread() noexcept override {
    if (mmcss_task_ != nullptr) {
      AvRevertMmThreadCharacteristics(mmcss_task_);
      mmcss_task_ = nullptr;
    }
    if (thread_priority_raised_) {
      SetThreadPriority(GetCurrentThread(), saved_thread_priority_);
      thread_priority_raised_ = false;
    }
#if ORPHEUS_WASAPI_HAS_MXCSR
    _mm_setcsr(saved_mxcsr_);
#endif
    if (render_com_initialized_) {
      CoUninitialize();
      render_com_initialized_ = false;
    }
  }

private:
  void recordFailure(HRESULT result) noexcept {
    if (FAILED(result)) {
      last_error_.store(static_cast<int32_t>(result), std::memory_order_release);
    }
  }

  detail::WASAPIRenderStatus failureStatus(HRESULT result) noexcept {
    recordFailure(result);
    if (result == AUDCLNT_E_DEVICE_INVALIDATED || result == AUDCLNT_E_RESOURCES_INVALIDATED) {
      return detail::WASAPIRenderStatus::DeviceInvalidated;
    }
    return detail::WASAPIRenderStatus::BackendFailure;
  }

  detail::WASAPIRenderStatus statusFromHRESULT(HRESULT result) noexcept {
    return SUCCEEDED(result) ? detail::WASAPIRenderStatus::Ready : failureStatus(result);
  }

  HRESULT activateClient() noexcept {
    const HRESULT result = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                             reinterpret_cast<void**>(&client_));
    if (FAILED(result)) {
      client_ = nullptr;
    } else if (client_ != nullptr) {
      service_threads_.acquired(ComService::Client);
    }
    return result;
  }

  /// Opens the stream through IAudioClient3 when the host asked for less than
  /// the engine's default period and the engine offers one whose buffer keeps
  /// a period of margin. Returns false to open the classic way. A client the
  /// engine refused, or one opened on too short a buffer, is not reused: client_
  /// is then a fresh one, or null when the endpoint could not be activated
  /// again.
  bool initializeLowLatency(uint32_t requested_frames, const WAVEFORMATEX* format,
                            uint32_t& engine_period_frames) noexcept {
    IAudioClient3* client3 = nullptr;
    if (FAILED(
            client_->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&client3))) ||
        client3 == nullptr) {
      return false;
    }
    UINT32 default_period = 0;
    UINT32 fundamental_period = 0;
    UINT32 minimum_period = 0;
    UINT32 maximum_period = 0;
    bool opened = false;
    if (SUCCEEDED(client3->GetSharedModeEnginePeriod(format, &default_period, &fundamental_period,
                                                     &minimum_period, &maximum_period))) {
      engine_period_frames = default_period;
      const uint32_t period = detail::wasapiLowLatencyEnginePeriod(
          requested_frames, default_period, fundamental_period, minimum_period, maximum_period);
      if (period != 0) {
        UINT32 granted_frames = 0;
        opened = SUCCEEDED(client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                                period, format, nullptr)) &&
                 SUCCEEDED(client_->GetBufferSize(&granted_frames)) &&
                 detail::wasapiLowLatencyBufferHoldsMargin(granted_frames, period);
        if (opened) {
          engine_period_frames = period;
        } else {
          // Another stream may hold the engine at a different period, or the
          // engine granted a buffer with no room for a late wake.
          client3->Release();
          client3 = nullptr;
          service_threads_.released(ComService::Client);
          client_->Release();
          client_ = nullptr;
          (void)activateClient();
        }
      }
    }
    if (client3 != nullptr) {
      client3->Release();
    }
    return opened;
  }

  /// System notification thread.
  void onEndpointNotification(const detail::WasapiEndpointNotification& notification) noexcept {
    if (notification.event == detail::WasapiEndpointEvent::DefaultRenderChanged) {
      if (follows_default_) {
        default_moved_.store(!notification.endpoint_id.empty() &&
                                 notification.endpoint_id != opened_endpoint_id_,
                             std::memory_order_release);
      }
      return;
    }
    const bool lost =
        notification.event == detail::WasapiEndpointEvent::Removed ||
        (notification.event == detail::WasapiEndpointEvent::StateChanged && !notification.active);
    if (lost && notification.endpoint_id == opened_endpoint_id_) {
      // Wake the render thread now: an invalidated stream reports itself on
      // its next call instead of after the wait times out.
      SetEvent(event_);
    }
  }

  /// Diagnostic builds: where each held service was acquired.
  ComServiceThreads service_threads_;
  CO_MTA_USAGE_COOKIE mta_usage_{nullptr};
  IMMDeviceEnumerator* enumerator_{nullptr};
  IMMDevice* device_{nullptr};
  IAudioClient* client_{nullptr};
  IAudioRenderClient* render_client_{nullptr};
  IAudioClock* clock_{nullptr};
  UINT64 clock_frequency_{0};
  /// QueryPerformanceFrequency; zero when the device clock is unavailable.
  uint64_t counter_frequency_{0};
  HANDLE event_{nullptr};
  bool float32_{false};
  UINT32 buffer_frames_{0};
  uint32_t stream_rate_{0};
  bool follows_default_{false};
  /// Written before the notifier exists, cleared after it is gone.
  std::string opened_endpoint_id_;
  std::unique_ptr<detail::WasapiEndpointNotifier> notifier_;
  std::atomic<bool> default_moved_{false};
  std::atomic<int32_t> last_error_{0};
  /// Render thread only: its priority before enterRenderThread raised it.
  int saved_thread_priority_{0};
  bool thread_priority_raised_{false};
  /// Render-thread state: touched only between enter and leave.
  HANDLE mmcss_task_{nullptr};
  bool render_com_initialized_{false};
#if ORPHEUS_WASAPI_HAS_MXCSR
  unsigned int saved_mxcsr_{0};
#endif
};

} // namespace

namespace detail {

bool validateWASAPINativeFormat(const void* descriptor, size_t descriptor_bytes,
                                WASAPIFormatShape& shape) noexcept {
  shape = {};
  if (descriptor == nullptr || descriptor_bytes < sizeof(WAVEFORMATEX)) {
    return false;
  }
  WAVEFORMATEXTENSIBLE native{};
  WAVEFORMATEX& format = native.Format;
  std::memcpy(&format, descriptor, sizeof(format));
  if (format.cbSize > descriptor_bytes - sizeof(WAVEFORMATEX)) {
    return false;
  }

  WASAPIFormatShape candidate;
  candidate.sample_rate = format.nSamplesPerSec;
  candidate.channels = format.nChannels;
  candidate.bits_per_sample = format.wBitsPerSample;
  candidate.block_align = format.nBlockAlign;
  candidate.average_bytes_per_second = format.nAvgBytesPerSec;
  if (format.wFormatTag == WAVE_FORMAT_PCM) {
    candidate.encoding = WASAPISampleType::Pcm16;
  } else if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
    candidate.encoding = WASAPISampleType::Float32;
  } else if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    if (format.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
      return false;
    }
    std::memcpy(reinterpret_cast<std::byte*>(&native) + sizeof(WAVEFORMATEX),
                static_cast<const std::byte*>(descriptor) + sizeof(WAVEFORMATEX),
                sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX));
    candidate.extensible = true;
    candidate.valid_bits_per_sample = native.Samples.wValidBitsPerSample;
    candidate.channel_mask = native.dwChannelMask;
    if (native.SubFormat == KSDATAFORMAT_SUBTYPE_PCM) {
      candidate.encoding = WASAPISampleType::Pcm16;
    } else if (native.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
      candidate.encoding = WASAPISampleType::Float32;
    }
  }
  if (!validateWASAPIFormatShape(candidate)) {
    return false;
  }
  shape = candidate;
  return true;
}

bool buildWASAPIRequestDescriptor(const void* mix_descriptor, size_t mix_bytes,
                                  uint32_t sample_rate,
                                  std::vector<std::byte>& request_bytes) noexcept {
  if (mix_descriptor == nullptr || mix_bytes < sizeof(WAVEFORMATEX) || sample_rate == 0) {
    return false;
  }
  request_bytes.assign(mix_bytes, std::byte{0});
  std::memcpy(request_bytes.data(), mix_descriptor, mix_bytes);
  auto* format = reinterpret_cast<WAVEFORMATEX*>(request_bytes.data());
  const uint64_t average_bytes = static_cast<uint64_t>(sample_rate) * format->nBlockAlign;
  if (format->nBlockAlign == 0 || average_bytes > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  format->nSamplesPerSec = sample_rate;
  format->nAvgBytesPerSec = static_cast<uint32_t>(average_bytes);
  return true;
}

std::unique_ptr<IWASAPIRenderRuntime> createWASAPIRenderRuntime() {
  return std::make_unique<WASAPIComRenderRuntime>();
}

bool wasapiCallbackTimingCompiled() noexcept {
#if defined(ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
  return true;
#else
  return false;
#endif
}

} // namespace detail

WASAPIAudioDriver::WASAPIAudioDriver()
    : WASAPIAudioDriver(detail::createWASAPIRenderRuntime(), {}) {}

WASAPIAudioDriver::WASAPIAudioDriver(std::unique_ptr<detail::IWASAPIRenderRuntime> runtime,
                                     detail::WASAPIWorkerLauncher worker_launcher)
    : runtime_(std::move(runtime)), worker_launcher_(std::move(worker_launcher)) {
  if (!runtime_) {
    runtime_ = detail::createWASAPIRenderRuntime();
  }
  if (!worker_launcher_) {
    worker_launcher_ = [](std::function<void()> worker) { return std::thread(std::move(worker)); };
  }
}

WASAPIAudioDriver::~WASAPIAudioDriver() {
  // The runtime ends on the owner thread too: whatever it still holds is
  // released where it was acquired. The owner thread ends after this.
  owner_.call([this]() noexcept {
    (void)stopOnOwner();
    cleanup();
    runtime_.reset();
  });
}

SessionGraphError WASAPIAudioDriver::initialize(const AudioDriverConfig& requested) {
  if (!owner_.start()) {
    return SessionGraphError::InternalError;
  }
  return owner_.call([this, &requested]() noexcept { return initializeOnOwner(requested); });
}

SessionGraphError WASAPIAudioDriver::start(IAudioCallback* callback) {
  return owner_.call([this, callback]() noexcept { return startOnOwner(callback); });
}

SessionGraphError WASAPIAudioDriver::stop() {
  return owner_.call([this]() noexcept { return stopOnOwner(); });
}

SessionGraphError
WASAPIAudioDriver::initializeOnOwner(const AudioDriverConfig& requested) noexcept {
  if (running_.load(std::memory_order_acquire)) {
    return SessionGraphError::NotReady;
  }
  const std::vector<uint16_t>& requested_lanes = requested.channel_map.output_channels;
  if (requested.sample_rate == 0 || requested.buffer_size == 0 || requested.num_outputs == 0 ||
      requested.num_inputs != 0 || !requested.input_device_id.empty() ||
      (!requested_lanes.empty() && requested_lanes.size() != requested.num_outputs) ||
      (!requested.output_device_id.empty() &&
       (requested.output_device_id.rfind("wasapi:", 0) != 0 ||
        requested.output_device_id.size() == 7))) {
    return SessionGraphError::InvalidParameter;
  }
  if (requested.output_device_sample_rate.has_value()) {
    return SessionGraphError::NotSupported;
  }
  // Two host channels cannot share one endpoint lane.
  for (size_t first = 0; first < requested_lanes.size(); ++first) {
    for (size_t second = first + 1; second < requested_lanes.size(); ++second) {
      if (requested_lanes[first] == requested_lanes[second]) {
        return SessionGraphError::InvalidParameter;
      }
    }
  }

  // Reinitialize is the explicit recovery boundary after any terminal worker or
  // backend failure. Join and release all previous COM/runtime state first.
  if (hasResources()) {
    (void)stopOnOwner();
  }
  clearCallback();
  runtime_->cleanup();
  planar_storage_.clear();
  planar_pointers_.clear();
  output_lanes_.clear();
  chunk_frames_ = 0;
  fill_frames_ = 0;
  resolved_ = {};
  initialized_.store(false, std::memory_order_release);

  detail::WASAPIResolvedFormat resolved;
  std::vector<uint16_t> lanes;
  uint32_t chunk_frames = 0;
  try {
    // An empty map selects the endpoint's first lanes in order.
    lanes = requested_lanes;
    if (lanes.empty()) {
      lanes.resize(requested.num_outputs);
      std::iota(lanes.begin(), lanes.end(), uint16_t{0});
    }

    const SessionGraphError result = runtime_->initialize(requested, resolved);
    if (result != SessionGraphError::OK) {
      runtime_->cleanup();
      return result;
    }
    if (!detail::validateWASAPIFormatShape(resolved.format_shape) ||
        resolved.stream_channels != resolved.format_shape.channels ||
        resolved.sample_rate != resolved.format_shape.sample_rate ||
        resolved.float32 != (resolved.format_shape.encoding == detail::WASAPISampleType::Float32) ||
        resolved.float32 != runtime_->float32() || resolved.buffer_size == 0 ||
        runtime_->bufferFrames() == 0 ||
        resolved.buffer_size !=
            std::min<uint32_t>(runtime_->bufferFrames(), std::numeric_limits<uint16_t>::max())) {
      runtime_->cleanup();
      return SessionGraphError::InvalidParameter;
    }
    // The selected stream format must carry the rate the host asked for: the
    // host's transport runs at that rate, so a stream consuming another one
    // would play everything at the wrong speed and pitch.
    if (resolved.sample_rate != requested.sample_rate) {
      runtime_->cleanup();
      return SessionGraphError::NotSupported;
    }
    // A lane the endpoint does not have cannot be routed, and nothing is
    // folded down to make it fit.
    for (const uint16_t lane : lanes) {
      if (lane >= resolved.stream_channels) {
        runtime_->cleanup();
        return SessionGraphError::InvalidParameter;
      }
    }

    // The callback never sees more than the host asked for; a larger endpoint
    // buffer is rendered in several blocks.
    chunk_frames = std::min<uint32_t>(requested.buffer_size, runtime_->bufferFrames());
    // A low-latency stream keeps the same number of engine periods queued as
    // a classic buffer holds: one being played and one of margin for a late
    // wake. Filling its whole endpoint buffer would put back the latency the
    // short period was opened to remove.
    fill_frames_ = runtime_->bufferFrames();
    if (resolved.low_latency && resolved.engine_period_frames != 0) {
      fill_frames_ = static_cast<uint32_t>(std::min<uint64_t>(
          fill_frames_, static_cast<uint64_t>(resolved.engine_period_frames) *
                            static_cast<uint64_t>(detail::kWASAPIMinimumBufferPeriods)));
    }
    const size_t channels = lanes.size();
    planar_storage_.assign(channels * chunk_frames, 0.0f);
    planar_pointers_.resize(channels);
    for (size_t channel = 0; channel < channels; ++channel) {
      planar_pointers_[channel] = planar_storage_.data() + channel * chunk_frames;
    }
    config_ = requested;
    config_.channel_map.output_channels = lanes;
    output_lanes_ = std::move(lanes);
  } catch (...) {
    runtime_->cleanup();
    planar_storage_.clear();
    planar_pointers_.clear();
    output_lanes_.clear();
    return SessionGraphError::InternalError;
  }

  requested_sample_rate_ = requested.sample_rate;
  requested_buffer_size_ = requested.buffer_size;
  config_.sample_rate = resolved.sample_rate;
  config_.buffer_size = static_cast<uint16_t>(chunk_frames);
  config_.num_inputs = 0;
  chunk_frames_ = chunk_frames;
  frames_written_ = 0;
  resolved_ = std::move(resolved);
  initialized_.store(true, std::memory_order_release);
  reinitialize_required_.store(false, std::memory_order_release);
  route_backend_error_.store(0, std::memory_order_release);
  route_outcome_.store(AudioRouteRuntimeOutcome::Healthy, std::memory_order_release);
  return SessionGraphError::OK;
}

SessionGraphError WASAPIAudioDriver::initializeAudioOutput(const AudioOutputRouteRequest& request) {
  // An empty device id selects the default render endpoint; initialize()
  // refuses a non-empty id that is not a `wasapi:` identifier, a map that
  // names one lane twice, and a lane the endpoint does not have.
  const auto config = detail::makeOutputOnlyConfig(request);
  if (!config.has_value()) {
    return SessionGraphError::InvalidParameter;
  }
  return initialize(*config);
}

SessionGraphError WASAPIAudioDriver::startOnOwner(IAudioCallback* callback) noexcept {
  if (callback == nullptr) {
    return SessionGraphError::InvalidParameter;
  }
  if (!initialized_.load(std::memory_order_acquire) ||
      reinitialize_required_.load(std::memory_order_acquire) ||
      running_.load(std::memory_order_acquire) || thread_.joinable()) {
    return SessionGraphError::NotReady;
  }

  callback_target_.replaceAndDrain(callback);
  running_.store(true, std::memory_order_release);

  // Silence queued ahead of the first block gives the first wake a full
  // buffer of slack, and makes the first block a period instead of the whole
  // endpoint buffer.
  uint32_t prefilled = 0;
  auto start_result = runtime_->prefillSilence(fill_frames_, prefilled);
  if (start_result == detail::WASAPIRenderStatus::Ready) {
    start_result = runtime_->start();
  }
  if (start_result != detail::WASAPIRenderStatus::Ready) {
    running_.store(false, std::memory_order_release);
    clearCallback();
    const auto rollback = rollbackStart();
    if (rollback != detail::WASAPIRenderStatus::Ready) {
      markTerminalFailure(rollback);
    } else if (start_result == detail::WASAPIRenderStatus::DeviceInvalidated) {
      markTerminalFailure(start_result);
    }
    return SessionGraphError::InternalError;
  }
  frames_written_ = prefilled;
  service_log_.reset(resolved_.engine_period_frames != 0 ? resolved_.engine_period_frames
                                                         : fill_frames_,
                     config_.sample_rate);

  try {
    thread_ = worker_launcher_([this] { audioLoop(); });
    if (!thread_.joinable()) {
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    }
  } catch (...) {
    running_.store(false, std::memory_order_release);
    clearCallback();
    runtime_->signalStop();
    const auto rollback = rollbackStart();
    if (rollback != detail::WASAPIRenderStatus::Ready) {
      markTerminalFailure(rollback);
    }
    return SessionGraphError::InternalError;
  }
  return SessionGraphError::OK;
}

SessionGraphError WASAPIAudioDriver::stopOnOwner() noexcept {
  if (!hasResources()) {
    return SessionGraphError::OK;
  }

  const bool worker_joinable = thread_.joinable();
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (!was_running && !worker_joinable) {
    clearCallback();
    return SessionGraphError::OK;
  }

  clearCallback();
  runtime_->signalStop();
  if (thread_.joinable()) {
    thread_.join();
  }

  // A route that already failed keeps its outcome: the stream it would stop
  // may be gone, and reinitialize releases it either way.
  const bool already_failed = reinitialize_required_.load(std::memory_order_acquire);
  const auto result = rollbackStart();
  if (result != detail::WASAPIRenderStatus::Ready && !already_failed) {
    markTerminalFailure(result);
    return SessionGraphError::InternalError;
  }
  return SessionGraphError::OK;
}

bool WASAPIAudioDriver::isRunning() const {
  return running_.load(std::memory_order_acquire);
}

const AudioDriverConfig& WASAPIAudioDriver::getConfig() const {
  return config_;
}

std::string WASAPIAudioDriver::getDriverName() const {
  return "WASAPI";
}

uint32_t WASAPIAudioDriver::getLatencySamples() const {
  // The queued endpoint buffer plus the engine's own figure for the stream;
  // zero when the engine reported none.
  if (!initialized_.load(std::memory_order_acquire) || !resolved_.stream_latency_frames) {
    return 0;
  }
  const uint64_t total = static_cast<uint64_t>(fill_frames_) + *resolved_.stream_latency_frames;
  return static_cast<uint32_t>(std::min<uint64_t>(total, std::numeric_limits<uint32_t>::max()));
}

AudioIoTelemetry WASAPIAudioDriver::getTelemetry() const noexcept {
  AudioIoTelemetry telemetry;
  telemetry.route_outcome = route_outcome_.load(std::memory_order_acquire);
  telemetry.route_backend_error = route_backend_error_.load(std::memory_order_acquire);
  telemetry.output_discontinuities = output_discontinuities_.load(std::memory_order_acquire);
  return telemetry;
}

AudioDriverCapabilities WASAPIAudioDriver::getCapabilities() const {
  AudioDriverCapabilities capabilities;
  capabilities.backend = AudioBackend::WASAPI;
  capabilities.platform = AudioPlatform::Windows;
  capabilities.supports_exclusive_mode = false;
  capabilities.supports_shared_mode = true;
  capabilities.supports_device_hot_swap = false;
  capabilities.supports_input = false;
  capabilities.max_input_channels = 0;
  capabilities.max_output_channels = config_.num_outputs;
  if (initialized_.load(std::memory_order_acquire)) {
    capabilities.max_output_channels = resolved_.stream_channels;
    capabilities.reports_hardware_latency = resolved_.stream_latency_frames.has_value();
    capabilities.native_sample_rates.push_back(config_.sample_rate);
    capabilities.native_buffer_sizes.push_back(config_.buffer_size);
    const std::string endpoint =
        config_.output_device_id.empty() ? "wasapi:default" : config_.output_device_id;
    for (const uint16_t lane : output_lanes_) {
      capabilities.output_channel_ids.push_back(endpoint + ":output:" + std::to_string(lane));
    }
  }
  capabilities.supports_multichannel_output = capabilities.max_output_channels > 2;
  return capabilities;
}

AudioIoRouteState WASAPIAudioDriver::getAudioIoRouteState() const {
  AudioIoRouteState state;
  const bool initialized = initialized_.load(std::memory_order_acquire);
  const AudioRouteRuntimeOutcome outcome = route_outcome_.load(std::memory_order_acquire);
  const bool default_moved = initialized && runtime_->defaultEndpointMoved();
  state.output_default_changed = default_moved;
  state.state = detail::routeStateForOutcome(outcome, running_.load(std::memory_order_acquire));
  if (state.state == AudioRouteState::OutputUnavailable) {
    if (default_moved) {
      // The endpoint a follow-default route opened is gone and the system has
      // a new default: reinitializing opens it.
      state.state = AudioRouteState::ReconfigurationRequired;
      state.detail = "The default output endpoint changed and the one this route opened is no "
                     "longer available; reinitialize to open the current default.";
    } else {
      state.detail = "The WASAPI output endpoint was removed or invalidated; reconnect it or "
                     "choose another endpoint, then reinitialize.";
    }
  } else if (state.state == AudioRouteState::Failed) {
    state.detail = "WASAPI reported a terminal route failure; reinitialize explicitly.";
  } else if (default_moved) {
    state.detail = "The default output endpoint changed; this route keeps playing on the "
                   "endpoint it opened until it is reinitialized.";
  }

  state.selected_output_device_id = config_.output_device_id;
  state.requested_sample_rate = requested_sample_rate_;
  state.requested_buffer_size = requested_buffer_size_;
  state.requested_output_channels = config_.num_outputs;
  if (!initialized) {
    return state;
  }
  state.active_output_device_id =
      resolved_.endpoint_id.empty() ? config_.output_device_id : resolved_.endpoint_id;
  state.active_output_channel_map = output_lanes_;
  state.actual_sample_rate = config_.sample_rate;
  state.actual_buffer_size = fill_frames_;
  state.output_client_sample_rate = config_.sample_rate;
  state.output_physical_sample_rate = resolved_.device_sample_rate;
  state.resolved_output_channels = config_.num_outputs;
  state.output_client_format_channels = resolved_.stream_channels;
  state.output_conversion_active = resolved_.stream_flags != 0;
  if (resolved_.stream_latency_frames) {
    // Windows publishes one figure for everything below the endpoint buffer
    // (IAudioClient::GetStreamLatency, the engine's maximum for this stream,
    // its rate converter included). It is the stream term. The terms Windows
    // does not report separately are zero because that figure contains them,
    // and the driver itself runs no converter. The render thread keeps the
    // endpoint buffer topped up, so its full capacity is queued ahead of every
    // frame written.
    state.latency.output_device_frames = 0;
    state.latency.output_safety_offset_frames = 0;
    state.latency.output_stream_frames = *resolved_.stream_latency_frames;
    state.latency.output_converter_frames = 0;
    state.latency.callback_buffer_frames = fill_frames_;
    state.latency.aggregate_or_audio_unit_frames = 0;
    state.latency.complete = true;
  }
  return state;
}

void WASAPIAudioDriver::setPerformanceMonitor(IPerformanceMonitor* monitor) {
  performance_monitor_target_.replaceAndDrain(monitor);
}

AudioDeviceStreamState WASAPIAudioDriver::getDeviceStreamState() const noexcept {
  return service_log_.state();
}

size_t WASAPIAudioDriver::readDeviceWakeRecords(AudioDeviceWakeRecord* records,
                                                size_t capacity) noexcept {
  return service_log_.read(records, capacity);
}

void WASAPIAudioDriver::clearCallback() noexcept {
  callback_target_.replaceAndDrain(nullptr);
}

detail::WASAPIRenderStatus WASAPIAudioDriver::rollbackStart() noexcept {
  const auto stopped = runtime_->stop();
  return stopped == detail::WASAPIRenderStatus::Ready ? runtime_->reset() : stopped;
}

void WASAPIAudioDriver::markTerminalFailure(detail::WASAPIRenderStatus status,
                                            bool backend_reported) noexcept {
  // The first failure after a successful initialize() describes the cause; a later
  // failure does not replace it.
  AudioRouteRuntimeOutcome expected = AudioRouteRuntimeOutcome::Healthy;
  const AudioRouteRuntimeOutcome failure = status == detail::WASAPIRenderStatus::DeviceInvalidated
                                               ? AudioRouteRuntimeOutcome::OutputRouteUnavailable
                                               : AudioRouteRuntimeOutcome::BackendFailure;
  if (route_outcome_.compare_exchange_strong(expected, failure, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
    route_backend_error_.store(backend_reported ? runtime_->lastError() : 0,
                               std::memory_order_release);
  }
  reinitialize_required_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  clearCallback();
}

void WASAPIAudioDriver::recordOutputDiscontinuity() noexcept {
  detail::publishSaturatingIncrement(output_discontinuities_);
}

void WASAPIAudioDriver::noteIdleWake(uint64_t wake_ns, uint32_t queued_frames) noexcept {
  uint64_t played_frames = 0;
  uint64_t clock_time_ns = 0;
  const bool clock_valid = runtime_->clockPosition(played_frames, clock_time_ns);
  service_log_.observeClock(clock_valid, played_frames, clock_time_ns);
  service_log_.endWake(wake_ns, queued_frames, 0, false);
}

bool WASAPIAudioDriver::hasResources() const noexcept {
  return initialized_.load(std::memory_order_acquire) || thread_.joinable() ||
         resolved_.buffer_size != 0;
}

void WASAPIAudioDriver::renderChunk(BYTE* device_frames, uint32_t frames, uint64_t stream_position,
                                    uint64_t host_time_ns, bool discontinuity) noexcept {
  for (float* channel : planar_pointers_) {
    std::fill_n(channel, frames, 0.0f);
  }

  if (auto callback_lease = callback_target_.tryAcquire()) {
    AudioProcessBlock block;
    block.output_buffers = planar_pointers_.data();
    block.num_output_channels = static_cast<uint16_t>(planar_pointers_.size());
    block.num_frames = frames;
    block.device_sample_position = stream_position;
    block.host_time_nanoseconds = host_time_ns;
    block.discontinuity = discontinuity;
    callback_lease.get()->processAudio(block);
  }

  // Host channels land on the endpoint lanes the route names; every other
  // lane of the endpoint's frame is silence.
  const size_t stream_channels = resolved_.stream_channels;
  const size_t host_channels = planar_pointers_.size();
  const size_t samples = static_cast<size_t>(frames) * stream_channels;
  if (resolved_.float32) {
    auto* output = reinterpret_cast<float*>(device_frames);
    if (host_channels != stream_channels) {
      std::fill_n(output, samples, 0.0f);
    }
    for (size_t channel = 0; channel < host_channels; ++channel) {
      const float* source = planar_pointers_[channel];
      float* lane = output + output_lanes_[channel];
      for (uint32_t frame = 0; frame < frames; ++frame) {
        lane[static_cast<size_t>(frame) * stream_channels] = source[frame];
      }
    }
  } else {
    auto* output = reinterpret_cast<int16_t*>(device_frames);
    if (host_channels != stream_channels) {
      std::fill_n(output, samples, int16_t{0});
    }
    for (size_t channel = 0; channel < host_channels; ++channel) {
      const float* source = planar_pointers_[channel];
      int16_t* lane = output + output_lanes_[channel];
      for (uint32_t frame = 0; frame < frames; ++frame) {
        const float sample = std::clamp(source[frame], -1.0f, 1.0f);
        lane[static_cast<size_t>(frame) * stream_channels] =
            static_cast<int16_t>(std::lrint(sample * 32767.0f));
      }
    }
  }
}

void WASAPIAudioDriver::audioLoop() noexcept {
  bool discontinuity = true;
  bool rendered_block = false;
  uint32_t consecutive_timeouts = 0;
  // When the queue was last topped up to fill_frames_; zero before the first
  // block and when the runtime has no monotonic time.
  uint64_t refilled_at_ns = 0;
  auto failure = detail::WASAPIRenderStatus::Ready;
  // False for a failure this loop decided without a failing backend call: the
  // runtime's last code is then unrelated and is not published.
  bool backend_reported = true;
  const uint32_t buffer_frames = runtime_->bufferFrames();
  const size_t frame_bytes = resolved_.format_shape.block_align;
  const int64_t sample_rate = config_.sample_rate;
  service_log_.setScheduling(runtime_->enterRenderThread());

  while (running_.load(std::memory_order_acquire)) {
    // A wake with no room to write means the device still holds a full buffer.
    // That is the opposite of a dropout, so it is neither counted nor marked.
    const auto wait_result = runtime_->wait();
    if (wait_result == detail::WASAPIRenderStatus::NoFrames) {
      const uint64_t wake_ns = runtime_->monotonicNanoseconds();
      service_log_.beginWake(wake_ns);
      noteIdleWake(wake_ns, buffer_frames);
      continue;
    }
    if (wait_result == detail::WASAPIRenderStatus::Timeout) {
      // The device's event did not arrive. While stopping that means nothing;
      // otherwise look at the stream itself: an invalidated one says so below,
      // a live one is refilled, and one that stays silent is a failed route.
      if (!running_.load(std::memory_order_acquire)) {
        break;
      }
      if (++consecutive_timeouts >= detail::kWASAPIMaxConsecutiveWaitTimeouts) {
        failure = detail::WASAPIRenderStatus::Timeout;
        backend_reported = false;
        break;
      }
    } else if (wait_result != detail::WASAPIRenderStatus::Ready) {
      failure = wait_result;
      break;
    } else {
      consecutive_timeouts = 0;
    }
    if (!running_.load(std::memory_order_acquire)) {
      break;
    }
    const uint64_t wake_ns = runtime_->monotonicNanoseconds();
    service_log_.beginWake(wake_ns);

    uint32_t padding = 0;
    const auto padding_result = runtime_->getPadding(padding);
    if (padding_result == detail::WASAPIRenderStatus::NoFrames) {
      noteIdleWake(wake_ns, buffer_frames);
      continue;
    }
    if (padding_result != detail::WASAPIRenderStatus::Ready) {
      failure = padding_result;
      break;
    }
    if (padding >= buffer_frames) {
      failure = detail::WASAPIRenderStatus::BackendFailure;
      backend_reported = false;
      break;
    }
    // The queue already holds what this stream keeps queued.
    if (padding >= fill_frames_) {
      noteIdleWake(wake_ns, padding);
      continue;
    }
    // An empty buffer after a rendered block means the device took every
    // queued frame before this wake. That is a gap only when the wake is also
    // late enough for the queue to have played out: an engine that drains
    // ahead in large pulls empties a short queue on every on-time wake.
    bool starved_wake = false;
    if (rendered_block && padding == 0) {
      const bool timed = refilled_at_ns != 0 && wake_ns >= refilled_at_ns;
      if (!timed ||
          detail::wasapiEmptyQueueIsStarved(wake_ns - refilled_at_ns, fill_frames_,
                                            resolved_.engine_period_frames, config_.sample_rate)) {
        starved_wake = true;
        discontinuity = true;
        recordOutputDiscontinuity();
      }
    }

    const uint32_t frames = fill_frames_ - padding;
    BYTE* device_buffer = nullptr;
    const auto acquire_result = runtime_->acquire(frames, device_buffer);
    if (acquire_result != detail::WASAPIRenderStatus::Ready) {
      failure = acquire_result;
      break;
    }
    if (device_buffer == nullptr) {
      failure = detail::WASAPIRenderStatus::BackendFailure;
      backend_reported = false;
      break;
    }

    // One clock reading per wake: where the endpoint's play position was, and
    // when. Each block's host time is the moment that position reaches it.
    uint64_t played_frames = 0;
    uint64_t clock_time_ns = 0;
    const bool clock_valid = runtime_->clockPosition(played_frames, clock_time_ns);
    service_log_.observeClock(clock_valid, played_frames, clock_time_ns);
    // The device kept running while it had nothing to play. Continue from
    // where its clock is, or every later host time would lag by the gap.
    if (starved_wake && clock_valid) {
      frames_written_ = detail::wasapiRebasedStreamPosition(frames_written_, played_frames);
    }

#if defined(ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
    // One wake is one device callback, however many blocks it takes: the
    // monitor gets one entry with every frame rendered and the time spent
    // rendering them. Waiting for the device, acquiring and releasing its
    // buffer stay out of it.
    auto monitor_lease = performance_monitor_target_.tryAcquire();
    const uint64_t render_start_ns = monitor_lease ? runtime_->monotonicNanoseconds() : 0;
#endif
    for (uint32_t offset = 0; offset < frames;) {
      const uint32_t chunk = std::min(chunk_frames_, frames - offset);
      const uint64_t position = frames_written_ + offset;
      uint64_t host_time_ns = 0;
      if (clock_valid) {
        const int64_t ahead_frames =
            static_cast<int64_t>(position) - static_cast<int64_t>(played_frames);
        const int64_t block_time_ns =
            static_cast<int64_t>(clock_time_ns) + ahead_frames * 1'000'000'000LL / sample_rate;
        host_time_ns = block_time_ns > 0 ? static_cast<uint64_t>(block_time_ns) : 0;
      }
      renderChunk(device_buffer + static_cast<size_t>(offset) * frame_bytes, chunk, position,
                  host_time_ns, discontinuity && offset == 0);
      offset += chunk;
    }
#if defined(ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
    if (auto* monitor = monitor_lease.get()) {
      const uint64_t render_end_ns = runtime_->monotonicNanoseconds();
      const uint64_t render_us =
          render_end_ns > render_start_ns ? (render_end_ns - render_start_ns) / 1'000ULL : 0;
      // The clip count is a snapshot the host computes on demand: it is asked
      // for once per recorded wake, outside the measured time.
      uint32_t active_clips = 0;
      if (auto callback_lease = callback_target_.tryAcquire()) {
        active_clips = callback_lease.get()->activeClipCount();
      }
      // The frames last as long as the client rate says: the stream runs at it.
      const uint64_t buffer_us =
          static_cast<uint64_t>(frames) * 1'000'000ULL / static_cast<uint64_t>(sample_rate);
      monitor->recordAudioCallback(render_us, buffer_us, active_clips, config_.sample_rate, frames);
    }
#endif

    const auto release_result = runtime_->release(frames);
    if (release_result != detail::WASAPIRenderStatus::Ready) {
      failure = release_result;
      break;
    }
    frames_written_ += frames;
    refilled_at_ns = runtime_->monotonicNanoseconds();
    service_log_.endWake(refilled_at_ns, padding, frames, starved_wake);
    rendered_block = true;
    discontinuity = false;
  }

  runtime_->leaveRenderThread();
  if (failure != detail::WASAPIRenderStatus::Ready) {
    markTerminalFailure(failure, backend_reported);
  }
}

void WASAPIAudioDriver::cleanup() noexcept {
  clearCallback();
  performance_monitor_target_.replaceAndDrain(nullptr);
  runtime_->cleanup();
  planar_pointers_.clear();
  planar_storage_.clear();
  output_lanes_.clear();
  chunk_frames_ = 0;
  fill_frames_ = 0;
  resolved_ = {};
  initialized_.store(false, std::memory_order_release);
}

std::unique_ptr<IAudioDriver> createWASAPIAudioDriver() {
  return std::make_unique<WASAPIAudioDriver>();
}

} // namespace orpheus

#endif
