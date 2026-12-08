// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "wasapi_endpoint_notifier.h"

#include "wasapi_text.h"

#include <objbase.h>

#include <atomic>
#include <mutex>
#include <new>
#include <utility>

namespace orpheus::detail {
namespace {

// PKEY_AudioEngine_DeviceFormat. Spelled out so the comparison does not depend
// on which translation unit instantiates the SDK's property-key definitions.
constexpr GUID kDeviceFormatPropertySet = {
    0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}};
constexpr DWORD kDeviceFormatPropertyId = 0;

class NotificationClient final : public IMMNotificationClient {
public:
  explicit NotificationClient(WasapiEndpointNotifier::Sink sink) : sink_(std::move(sink)) {}

  ULONG STDMETHODCALLTYPE AddRef() override {
    return references_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = references_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
      delete this;
    }
    return remaining;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    if (IsEqualIID(iid, __uuidof(IUnknown)) || IsEqualIID(iid, __uuidof(IMMNotificationClient))) {
      *object = static_cast<IMMNotificationClient*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR device_id, DWORD new_state) override {
    publish(WasapiEndpointEvent::StateChanged, device_id, new_state == DEVICE_STATE_ACTIVE);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR device_id) override {
    publish(WasapiEndpointEvent::Added, device_id, true);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR device_id) override {
    publish(WasapiEndpointEvent::Removed, device_id, false);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                                   LPCWSTR device_id) override {
    // One default change is reported once per role; the console role is the
    // one a follow-default route opens.
    if (flow == eRender && role == eConsole) {
      publish(WasapiEndpointEvent::DefaultRenderChanged, device_id, device_id != nullptr);
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR device_id,
                                                   const PROPERTYKEY key) override {
    if (IsEqualGUID(key.fmtid, kDeviceFormatPropertySet) && key.pid == kDeviceFormatPropertyId) {
      publish(WasapiEndpointEvent::FormatChanged, device_id, true);
    }
    return S_OK;
  }

  /// Waits for a sink call in flight, then drops the sink.
  void disconnect() noexcept {
    mutex_.lock();
    sink_ = nullptr;
    mutex_.unlock();
  }

private:
  ~NotificationClient() = default;

  void publish(WasapiEndpointEvent event, LPCWSTR device_id, bool active) noexcept {
    try {
      WasapiEndpointNotification notification;
      notification.event = event;
      notification.active = active;
      const std::string id = wasapiWideToUtf8(device_id);
      if (!id.empty()) {
        notification.endpoint_id = "wasapi:" + id;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (sink_) {
        sink_(notification);
      }
    } catch (...) {
      // A notification that cannot be delivered is dropped: an exception must
      // not cross the COM boundary.
    }
  }

  std::atomic<ULONG> references_{1};
  std::mutex mutex_;
  WasapiEndpointNotifier::Sink sink_;
};

class EndpointNotifier final : public WasapiEndpointNotifier {
public:
  EndpointNotifier() = default;

  ~EndpointNotifier() override {
    if (registered_) {
      enumerator_->UnregisterEndpointNotificationCallback(client_);
    }
    if (client_ != nullptr) {
      client_->disconnect();
      client_->Release();
    }
    if (enumerator_ != nullptr) {
      enumerator_->Release();
    }
    if (mta_usage_ != nullptr) {
      CoDecrementMTAUsage(mta_usage_);
    }
  }

  bool start(Sink sink) {
    // Holding the multithreaded apartment keeps the enumerator usable from any
    // thread, whichever thread creates or destroys the notifier.
    if (FAILED(CoIncrementMTAUsage(&mta_usage_))) {
      mta_usage_ = nullptr;
      return false;
    }
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&enumerator_))) ||
        enumerator_ == nullptr) {
      enumerator_ = nullptr;
      return false;
    }
    client_ = new (std::nothrow) NotificationClient(std::move(sink));
    if (client_ == nullptr) {
      return false;
    }
    registered_ = SUCCEEDED(enumerator_->RegisterEndpointNotificationCallback(client_));
    return registered_;
  }

private:
  CO_MTA_USAGE_COOKIE mta_usage_{nullptr};
  IMMDeviceEnumerator* enumerator_{nullptr};
  NotificationClient* client_{nullptr};
  bool registered_{false};
};

} // namespace

std::unique_ptr<WasapiEndpointNotifier> WasapiEndpointNotifier::create(Sink sink) {
  if (!sink) {
    return nullptr;
  }
  try {
    auto notifier = std::make_unique<EndpointNotifier>();
    if (!notifier->start(std::move(sink))) {
      return nullptr;
    }
    return notifier;
  } catch (...) {
    return nullptr;
  }
}

IMMNotificationClient* createWasapiNotificationClientForTesting(WasapiEndpointNotifier::Sink sink) {
  if (!sink) {
    return nullptr;
  }
  return new (std::nothrow) NotificationClient(std::move(sink));
}

} // namespace orpheus::detail

#endif
