// SPDX-License-Identifier: MIT
// AAC-LC access units to float PCM through the Media Foundation AAC decoder
// transform (CLSID_CMSAACDecMFT, MSAudDecMFT.dll). The SDK feeds one raw access
// unit per ProcessInput and collects what ProcessOutput returns; Media
// Foundation never sees the container, the file or its gapless numbers.
//
// What the transform is asked to do (Microsoft's AAC Decoder page):
//   input  MFAudioFormat_AAC, payload type 0 (raw_data_block() only), sample rate
//          and channels of the AudioSpecificConfig (before SBR, which the demuxer
//          refuses), MF_MT_USER_DATA = the 12-byte HEAACWAVEINFO tail
//          (wPayloadType 0, wAudioProfileLevelIndication 0xFE "unspecified",
//          wStructType 0, reserved) followed by the AudioSpecificConfig bytes;
//   output the MFAudioFormat_Float type the transform offers for that input
//          (32-bit, interleaved, same rate and channel count).
//
// Output timing: a raw AAC-LC access unit decodes to 1024 frames, and the
// documented input contract is one complete access unit per input sample. Wine's
// implementation of this transform answers each input with its 1024 frames at
// once; Windows' own transform (on the hosted Windows Server 2022 CI image)
// answers the first access unit with no output and hands that PCM out later,
// in stream order: decoded so, the CI corpus matches the macOS decode in
// length, trims and alignment. The implementation therefore keeps what ProcessOutput returns
// in a bounded queue (kMaxHeldPackets access units), decode() hands out at most
// 1024 frames per call in stream order, and drain() sends
// MFT_MESSAGE_COMMAND_DRAIN after the last access unit and hands out the rest
// (IAacPacketDecoder). Every output must be whole frames; a queue that would
// overflow (a transform holding more than kMaxHeldPackets access units, or an
// SBR stream the demuxer failed to refuse, at 2048 frames per access unit) is a
// read error, never a silent shift.
//
// reset() drops the transform and decode() recreates it, rather than sending
// MFT_MESSAGE_COMMAND_FLUSH: a flush is documented to discard queued samples, not
// to clear a decoder's internal state (the overlap carried between frames), and
// measured under Wine it does not: the first access unit decoded after a flush
// came out different from the first one decoded after configure(). Only a new
// instance is provably "freshly configured". A reset of a decoder that has not
// decoded anything since it was created does nothing. The recreation costs one
// CoCreateInstance plus the type negotiation per seek (3 to 16 ms under Wine);
// seeks are control-thread work.
//
// COM and Media Foundation lifetime (R17). The transform is an in-process COM
// object registered with ThreadingModel "Both" (observed in Wine's registration of
// the same CLSID; Windows' own registration is not observed here) and is called
// directly through the interface pointer, so it needs a COM apartment on whichever
// thread calls it, nothing more:
//   * every public call (configure, reset, decode, the destructor) runs inside a
//     scope that does CoInitializeEx(COINIT_MULTITHREADED) and calls
//     CoUninitialize only when that call returned S_OK or S_FALSE. A thread that
//     is already in a single-threaded apartment (RPC_E_CHANGED_MODE) is used as
//     it is, and a thread that is already in the MTA only gets its reference
//     count raised. The SDK never changes the apartment model of a host thread.
//   * configure() takes CoIncrementMTAUsage so the process MTA, and with it the
//     transform's DLL, stays alive between calls even when every calling thread
//     is momentarily uninitialised; the destructor releases it. That call is
//     not tied to a thread, unlike CoInitializeEx.
//   * configure() calls MFStartup(MF_VERSION, MFSTARTUP_LITE) and the destructor
//     MFShutdown after every Media Foundation object was released; both are
//     process-wide reference counts and may run on different threads. A failed
//     configure() unwinds everything it took.
// One instance is used by one reader and its calls are serialised by the owner;
// the owner may move between threads between calls.
//
// Media Foundation Platform (mfplat.dll) is bound at run time, not import-linked:
// Windows N/KN editions without the Media Feature Pack do not ship it, and an
// import would stop the whole host from starting there instead of reporting the
// decoder unavailable. Only the GUID tables (mfuuid.lib, static data) and ole32
// are linked.
//
// availability() builds one decoder for a reference configuration (stereo
// 44.1 kHz AAC-LC) once, caches the answer in a function-local static, and
// destroys it again. Windows N/KN editions without the Media Feature Pack,
// Windows Server without the Media Foundation feature, and Wine without the
// transform give UnavailableOnThisSystem.
#include "aac_packet_decoder.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <objbase.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace orpheus::audio_io {
namespace {

using Microsoft::WRL::ComPtr;

/// CLSID_CMSAACDecMFT {32D186A7-218F-4C75-8876-DD77273A8999} (wmcodecdsp.h). Spelled
/// out so the build needs neither that header nor wmcodecdspuuid.lib.
constexpr GUID kClsidAacDecoderMft = {
    0x32D186A7, 0x218F, 0x4C75, {0x88, 0x76, 0xDD, 0x77, 0x27, 0x3A, 0x89, 0x99}};

/// wAudioProfileLevelIndication: "no audio profile specified".
constexpr uint8_t kProfileLevelUnspecified = 0xFE;
constexpr size_t kHeaacWaveInfoTailBytes = 12;
constexpr UINT32 kBytesPerFloat = 4;
/// Access units of decoded PCM the transform may hold back or emit at once.
constexpr size_t kMaxHeldPackets = 8;

/// GetProcAddress result as the entry point's type, through void (*)(void): the
/// one function type GCC's -Wcast-function-type accepts as matching every other.
template <class Function> Function procAddress(HMODULE module, const char* name) noexcept {
  return reinterpret_cast<Function>(reinterpret_cast<void (*)()>(GetProcAddress(module, name)));
}

/// The five mfplat.dll entry points used, resolved once. Never unloaded.
struct MfPlatform {
  HRESULT(STDAPICALLTYPE* startup)(ULONG, DWORD) = nullptr;
  HRESULT(STDAPICALLTYPE* shutdown)() = nullptr;
  HRESULT(STDAPICALLTYPE* createMediaType)(IMFMediaType**) = nullptr;
  HRESULT(STDAPICALLTYPE* createSample)(IMFSample**) = nullptr;
  HRESULT(STDAPICALLTYPE* createMemoryBuffer)(DWORD, IMFMediaBuffer**) = nullptr;
  bool loaded = false;
};

MfPlatform loadMfPlatform() noexcept {
  MfPlatform api;
  const HMODULE module = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (module == nullptr) {
    return api;
  }
  api.startup = procAddress<decltype(api.startup)>(module, "MFStartup");
  api.shutdown = procAddress<decltype(api.shutdown)>(module, "MFShutdown");
  api.createMediaType = procAddress<decltype(api.createMediaType)>(module, "MFCreateMediaType");
  api.createSample = procAddress<decltype(api.createSample)>(module, "MFCreateSample");
  api.createMemoryBuffer =
      procAddress<decltype(api.createMemoryBuffer)>(module, "MFCreateMemoryBuffer");
  api.loaded = api.startup != nullptr && api.shutdown != nullptr &&
               api.createMediaType != nullptr && api.createSample != nullptr &&
               api.createMemoryBuffer != nullptr;
  return api;
}

const MfPlatform& mfPlatform() noexcept {
  static const MfPlatform api = loadMfPlatform();
  return api;
}

std::string hresultText(const char* what, HRESULT hr) {
  char code[16];
  std::snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(hr));
  return std::string(what) + " failed (" + code + ")";
}

/// COM on the calling thread for the length of one public call.
class ComScope {
public:
  ComScope() noexcept : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
  ~ComScope() {
    if (SUCCEEDED(result_)) { // S_OK or S_FALSE both took a reference
      CoUninitialize();
    }
  }
  ComScope(const ComScope&) = delete;
  ComScope& operator=(const ComScope&) = delete;

private:
  HRESULT result_;
};

class WindowsAacPacketDecoder final : public IAacPacketDecoder {
public:
  ~WindowsAacPacketDecoder() override {
    ComScope com;
    teardown();
  }

  SessionGraphError configure(const AacConfig& config, std::string& error_text) override {
    ComScope com;
    teardown();
    config_ = config;
    held_.assign(kMaxHeldPackets * kAacFramesPerPacket * config.channels, 0.0f);
    held_frames_ = 0;

    if (!mfPlatform().loaded) {
      error_text = "Media Foundation (mfplat.dll) is not installed on this system";
      return SessionGraphError::NotSupported;
    }
    const HRESULT startup = mfPlatform().startup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(startup)) {
      error_text = hresultText("MFStartup", startup);
      return SessionGraphError::NotSupported;
    }
    mf_started_ = true;
    const HRESULT mta = CoIncrementMTAUsage(&mta_cookie_);
    if (FAILED(mta)) {
      teardown();
      error_text = hresultText("CoIncrementMTAUsage", mta);
      return SessionGraphError::InternalError;
    }
    mta_held_ = true;

    const SessionGraphError created = createTransform(error_text);
    if (created != SessionGraphError::OK) {
      teardown();
      return created;
    }
    return SessionGraphError::OK;
  }

  void reset() noexcept override {
    // A decoder that has not decoded anything since it was created is already in
    // the configured state; otherwise drop the transform, which decode() recreates
    // on its next call so that no state of the previous stream survives.
    if (used_) {
      ComScope com;
      releaseTransform();
    }
  }

  Result<size_t> decode(const uint8_t* packet, size_t size, float* out) override {
    Result<size_t> result;
    result.value = 0;
    ComScope com;
    if (!mf_started_) {
      result.error = SessionGraphError::NotReady;
      result.errorMessage = "AAC decoder not configured";
      return result;
    }
    if (!transform_) {
      std::string why;
      if (const SessionGraphError error = createTransform(why); error != SessionGraphError::OK) {
        result.error = error;
        result.errorMessage = why;
        return result;
      }
    }
    used_ = true;
    std::string text = drained_ ? std::string("Media Foundation AAC decoder was given an access "
                                              "unit after the end of the stream")
                                : feed(packet, size);
    if (text.empty()) {
      text = collect();
    }
    if (!text.empty()) {
      result.error = SessionGraphError::InternalError;
      result.errorMessage = text;
      return result;
    }
    result.value = takeHeld(out);
    return result;
  }

  Result<size_t> drain(float* out) override {
    Result<size_t> result;
    result.value = 0;
    ComScope com;
    if (transform_ && used_ && !drained_) {
      drained_ = true;
      HRESULT hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
      if (SUCCEEDED(hr)) {
        hr = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
      }
      std::string text = FAILED(hr) ? hresultText("Draining the AAC decoder", hr) : collect();
      if (!text.empty()) {
        result.error = SessionGraphError::InternalError;
        result.errorMessage = text;
        return result;
      }
    }
    result.value = takeHeld(out);
    return result;
  }

private:
  /// Builds the input type: raw AAC, HEAACWAVEINFO tail + AudioSpecificConfig.
  HRESULT makeInputType(ComPtr<IMFMediaType>& type) const {
    HRESULT hr = mfPlatform().createMediaType(&type);
    if (FAILED(hr)) {
      return hr;
    }
    std::vector<uint8_t> user_data(kHeaacWaveInfoTailBytes, 0); // wPayloadType 0, wStructType 0
    user_data[2] = kProfileLevelUnspecified; // wAudioProfileLevelIndication, little-endian
    user_data.insert(user_data.end(), config_.audio_specific_config.begin(),
                     config_.audio_specific_config.end());
    if (FAILED(hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)) ||
        FAILED(hr = type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC)) ||
        FAILED(hr = type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, config_.channels)) ||
        FAILED(hr = type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, config_.sample_rate)) ||
        FAILED(hr = type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16)) ||
        FAILED(hr = type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0)) ||
        FAILED(hr = type->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION,
                                    kProfileLevelUnspecified)) ||
        FAILED(hr = type->SetBlob(MF_MT_USER_DATA, user_data.data(),
                                  static_cast<UINT32>(user_data.size())))) {
      return hr;
    }
    return S_OK;
  }

  /// Chooses, among the output types the transform offers for the current input,
  /// the float one with this configuration's rate and channel count.
  HRESULT selectOutputType() {
    for (DWORD index = 0;; ++index) {
      ComPtr<IMFMediaType> candidate;
      const HRESULT hr = transform_->GetOutputAvailableType(0, index, &candidate);
      if (FAILED(hr)) {
        return hr == MF_E_NO_MORE_TYPES ? MF_E_INVALIDMEDIATYPE : hr;
      }
      GUID subtype{};
      UINT32 channels = 0;
      UINT32 rate = 0;
      if (FAILED(candidate->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFAudioFormat_Float ||
          FAILED(candidate->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) ||
          channels != config_.channels ||
          FAILED(candidate->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) ||
          rate != config_.sample_rate) {
        continue;
      }
      return transform_->SetOutputType(0, candidate.Get(), 0);
    }
  }

  /// (Re)sizes the output sample the transform fills, unless it provides its own.
  HRESULT prepareOutputSample() {
    MFT_OUTPUT_STREAM_INFO info{};
    HRESULT hr = transform_->GetOutputStreamInfo(0, &info);
    if (FAILED(hr)) {
      return hr;
    }
    provides_samples_ = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
    out_sample_.Reset();
    out_buffer_.Reset();
    if (provides_samples_) {
      return S_OK;
    }
    const DWORD wanted = static_cast<DWORD>(kMaxHeldPackets * kAacFramesPerPacket) *
                         config_.channels * kBytesPerFloat;
    if (FAILED(hr = mfPlatform().createSample(&out_sample_)) ||
        FAILED(hr = mfPlatform().createMemoryBuffer(info.cbSize > wanted ? info.cbSize : wanted,
                                                    &out_buffer_)) ||
        FAILED(hr = out_sample_->AddBuffer(out_buffer_.Get()))) {
      return hr;
    }
    return S_OK;
  }

  SessionGraphError createTransform(std::string& error_text) {
    HRESULT hr = CoCreateInstance(kClsidAacDecoderMft, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&transform_));
    if (FAILED(hr)) {
      transform_.Reset();
      error_text = hresultText("Creating the Media Foundation AAC decoder", hr);
      return hr == REGDB_E_CLASSNOTREG || hr == CLASS_E_CLASSNOTAVAILABLE
                 ? SessionGraphError::NotSupported
                 : SessionGraphError::InternalError;
    }
    ComPtr<IMFMediaType> input;
    if (FAILED(hr = makeInputType(input)) ||
        FAILED(hr = transform_->SetInputType(0, input.Get(), 0))) {
      releaseTransform();
      error_text = hresultText("The AAC decoder refused the input type", hr);
      return hr == MF_E_INVALIDMEDIATYPE ? SessionGraphError::NotSupported
                                         : SessionGraphError::InternalError;
    }
    const char* stage = "selecting the float output type";
    if (SUCCEEDED(hr = selectOutputType())) {
      stage = "sizing the output buffer";
      if (SUCCEEDED(hr = prepareOutputSample())) {
        stage = "starting the stream";
        if (SUCCEEDED(hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0))) {
          hr = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        }
      }
    }
    if (FAILED(hr)) {
      releaseTransform();
      error_text = hresultText((std::string("The AAC decoder failed ") + stage).c_str(), hr);
      return hr == MF_E_INVALIDMEDIATYPE ? SessionGraphError::NotSupported
                                         : SessionGraphError::InternalError;
    }
    return SessionGraphError::OK;
  }

  void releaseTransform() noexcept {
    in_sample_.Reset();
    in_buffer_.Reset();
    in_capacity_ = 0;
    out_sample_.Reset();
    out_buffer_.Reset();
    transform_.Reset();
    used_ = false;
    drained_ = false;
    held_frames_ = 0;
  }

  /// Releases everything configure() took, in reverse order.
  void teardown() noexcept {
    releaseTransform();
    if (mta_held_) {
      CoDecrementMTAUsage(mta_cookie_);
      mta_held_ = false;
    }
    if (mf_started_) {
      mfPlatform().shutdown();
      mf_started_ = false;
    }
  }

  /// Hands one access unit to the transform; empty string on success.
  std::string feed(const uint8_t* packet, size_t size) {
    if (!in_sample_ || size > in_capacity_) {
      in_sample_.Reset();
      in_buffer_.Reset();
      in_capacity_ = 0;
      HRESULT hr = mfPlatform().createSample(&in_sample_);
      if (FAILED(hr)) {
        return hresultText("MFCreateSample", hr);
      }
      if (FAILED(hr = mfPlatform().createMemoryBuffer(static_cast<DWORD>(size), &in_buffer_)) ||
          FAILED(hr = in_sample_->AddBuffer(in_buffer_.Get()))) {
        in_sample_.Reset();
        in_buffer_.Reset();
        return hresultText("Creating the input buffer", hr);
      }
      in_capacity_ = size;
    }
    BYTE* data = nullptr;
    HRESULT hr = in_buffer_->Lock(&data, nullptr, nullptr);
    if (FAILED(hr)) {
      return hresultText("Locking the input buffer", hr);
    }
    std::memcpy(data, packet, size);
    in_buffer_->Unlock();
    if (FAILED(hr = in_buffer_->SetCurrentLength(static_cast<DWORD>(size)))) {
      return hresultText("Setting the input length", hr);
    }
    hr = transform_->ProcessInput(0, in_sample_.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      // The transform wants its output taken first.
      if (std::string text = collect(); !text.empty()) {
        return text;
      }
      hr = transform_->ProcessInput(0, in_sample_.Get(), 0);
    }
    if (FAILED(hr)) {
      return hresultText("ProcessInput", hr);
    }
    return {};
  }

  /// Hands out up to kAacFramesPerPacket held frames, oldest first.
  size_t takeHeld(float* out) noexcept {
    const size_t channels = config_.channels;
    const size_t count = held_frames_ < kAacFramesPerPacket ? held_frames_ : kAacFramesPerPacket;
    std::memcpy(out, held_.data(), count * channels * sizeof(float));
    std::memmove(held_.data(), held_.data() + count * channels,
                 (held_frames_ - count) * channels * sizeof(float));
    held_frames_ -= count;
    return count;
  }

  /// Moves every output the transform has into the held queue. Empty string on
  /// success.
  std::string collect() {
    const size_t frame_bytes = static_cast<size_t>(config_.channels) * kBytesPerFloat;
    for (;;) {
      MFT_OUTPUT_DATA_BUFFER output{};
      output.pSample = provides_samples_ ? nullptr : out_sample_.Get();
      if (!provides_samples_) {
        out_buffer_->SetCurrentLength(0);
      }
      DWORD status = 0;
      const HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
      ComPtr<IMFSample> provided;
      if (provides_samples_) {
        provided.Attach(output.pSample);
      }
      if (output.pEvents != nullptr) {
        output.pEvents->Release();
      }
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        return {};
      }
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        // The transform finished negotiating after its first input: take the
        // float type it now offers.
        if (const HRESULT again = selectOutputType(); FAILED(again)) {
          return hresultText("Re-selecting the float output type", again);
        }
        if (const HRESULT sized = prepareOutputSample(); FAILED(sized)) {
          return hresultText("Sizing the output buffer", sized);
        }
        continue;
      }
      if (FAILED(hr)) {
        return hresultText("ProcessOutput", hr);
      }
      ComPtr<IMFMediaBuffer> buffer;
      const HRESULT contiguous = (provides_samples_ ? provided.Get() : out_sample_.Get())
                                     ->ConvertToContiguousBuffer(&buffer);
      if (FAILED(contiguous)) {
        return hresultText("Reading the decoded sample", contiguous);
      }
      BYTE* data = nullptr;
      DWORD length = 0;
      if (const HRESULT locked = buffer->Lock(&data, nullptr, &length); FAILED(locked)) {
        return hresultText("Locking the decoded sample", locked);
      }
      if (length % frame_bytes != 0) {
        buffer->Unlock();
        return "Media Foundation AAC decoder returned a partial frame";
      }
      const size_t produced = length / frame_bytes;
      if (held_frames_ + produced > kMaxHeldPackets * kAacFramesPerPacket) {
        buffer->Unlock();
        return "Media Foundation AAC decoder held more than " + std::to_string(kMaxHeldPackets) +
               " access units of output";
      }
      std::memcpy(held_.data() + held_frames_ * config_.channels, data, produced * frame_bytes);
      buffer->Unlock();
      held_frames_ += produced;
    }
  }

  AacConfig config_;
  ComPtr<IMFTransform> transform_;
  ComPtr<IMFSample> in_sample_;
  ComPtr<IMFMediaBuffer> in_buffer_;
  size_t in_capacity_ = 0;
  ComPtr<IMFSample> out_sample_;
  ComPtr<IMFMediaBuffer> out_buffer_;
  bool provides_samples_ = false;
  bool mf_started_ = false;
  bool mta_held_ = false;
  CO_MTA_USAGE_COOKIE mta_cookie_ = nullptr;
  bool used_ = false;       ///< Something was decoded since the transform was created
  bool drained_ = false;    ///< End of stream sent to this transform
  std::vector<float> held_; ///< Decoded frames not handed out yet, interleaved
  size_t held_frames_ = 0;
};

std::unique_ptr<IAacPacketDecoder> createWindows() {
  return std::make_unique<WindowsAacPacketDecoder>();
}

/// A decoder for a reference configuration (stereo 44.1 kHz AAC-LC) decides the
/// answer once; it is cached for the life of the process.
AudioDecoderAvailability probeWindows() noexcept {
  AacConfig reference;
  reference.audio_object_type = 2;
  reference.sample_rate = 44100;
  reference.channels = 2;
  reference.audio_specific_config = {0x12, 0x10};
  WindowsAacPacketDecoder decoder;
  std::string unused;
  return decoder.configure(reference, unused) == SessionGraphError::OK
             ? AudioDecoderAvailability::Available
             : AudioDecoderAvailability::UnavailableOnThisSystem;
}

AudioDecoderAvailability availabilityWindows() noexcept {
  static const AudioDecoderAvailability cached = probeWindows();
  return cached;
}

constexpr AacPacketDecoderProvider kProvider{"AAC (Media Foundation)", createWindows,
                                             availabilityWindows};

} // namespace

const AacPacketDecoderProvider& platformAacPacketDecoderProvider() noexcept {
  return kProvider;
}

} // namespace orpheus::audio_io
