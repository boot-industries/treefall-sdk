// SPDX-License-Identifier: MIT
//
// orpheus_decode_acceptance: manual acceptance measurements for the in-SDK decoders.
//
// For each input file (or every audio file under an input directory) the tool prints one JSON
// line with the file's metadata, the decoder availability on this machine and the outcome of a
// full sequential decode. Optional measurements:
//   --reference REF.wav   lag and length difference against a reference decoded by the SDK
//   --seek-test           sequential decode versus block reads that follow a real reposition
//   --out DIR             the sequential decode (and the stitched seek decode) as Float32 WAV
//   --results FILE.jsonl  every printed line is also appended to FILE
// It uses only the public reader, writer and capability headers. Usage: see --help and
// docs/DECODE_ACCEPTANCE.md.

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>
#include <orpheus/audio_file_writer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <shellapi.h>
#else
#include <sys/utsname.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#ifndef TREEFALL_ACCEPTANCE_SDK_VERSION
#define TREEFALL_ACCEPTANCE_SDK_VERSION "unknown"
#endif

namespace {

namespace fs = std::filesystem;
using orpheus::AudioDecoderAvailability;
using orpheus::AudioFileFormat;
using orpheus::AudioFileMetadata;
using orpheus::SessionGraphError;

constexpr size_t kReadChunkFrames = 4096;
constexpr int64_t kLagWindowFrames = 4096;
constexpr size_t kLagAnalysisFrames = size_t{1} << 20;
constexpr size_t kRepositionReadFrames = 1024;
constexpr int kEndingChecks = 8;

// ---------------------------------------------------------------------------------------------
// Paths and text
// ---------------------------------------------------------------------------------------------

fs::path PathFromUtf8(const std::string& utf8) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string Utf8FromPath(const fs::path& path) {
  const std::u8string text = path.u8string();
  return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::string Lower(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return text;
}

bool EndsWith(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// ---------------------------------------------------------------------------------------------
// JSON (ASCII-only output, so a console code page never alters a result)
// ---------------------------------------------------------------------------------------------

void AppendUnicodeEscape(std::string& out, uint32_t unit) {
  char buffer[8];
  std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(unit));
  out += buffer;
}

std::string JsonString(const std::string& text) {
  std::string out = "\"";
  size_t i = 0;
  while (i < text.size()) {
    const auto byte = static_cast<unsigned char>(text[i]);
    if (byte < 0x80) {
      switch (byte) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (byte < 0x20 || byte == 0x7f) {
          AppendUnicodeEscape(out, byte);
        } else {
          out += static_cast<char>(byte);
        }
      }
      ++i;
      continue;
    }
    // Decode one UTF-8 sequence; anything malformed becomes U+FFFD.
    size_t length = 0;
    uint32_t code = 0;
    if ((byte & 0xe0) == 0xc0) {
      length = 2;
      code = byte & 0x1fu;
    } else if ((byte & 0xf0) == 0xe0) {
      length = 3;
      code = byte & 0x0fu;
    } else if ((byte & 0xf8) == 0xf0) {
      length = 4;
      code = byte & 0x07u;
    }
    bool valid = length != 0 && i + length <= text.size();
    for (size_t k = 1; valid && k < length; ++k) {
      const auto next = static_cast<unsigned char>(text[i + k]);
      valid = (next & 0xc0) == 0x80;
      code = (code << 6) | (next & 0x3fu);
    }
    if (!valid || code > 0x10ffff || (code >= 0xd800 && code < 0xe000)) {
      AppendUnicodeEscape(out, 0xfffd);
      ++i;
      continue;
    }
    if (code >= 0x10000) {
      code -= 0x10000;
      AppendUnicodeEscape(out, 0xd800 + (code >> 10));
      AppendUnicodeEscape(out, 0xdc00 + (code & 0x3ff));
    } else {
      AppendUnicodeEscape(out, code);
    }
    i += length;
  }
  out += '"';
  return out;
}

std::string JsonNumber(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  char buffer[40];
  std::snprintf(buffer, sizeof buffer, "%.9g", value);
  return buffer;
}

class JsonObject {
public:
  JsonObject& Raw(const char* key, const std::string& json) {
    if (!body_.empty()) {
      body_ += ',';
    }
    body_ += JsonString(key);
    body_ += ':';
    body_ += json;
    return *this;
  }
  JsonObject& Str(const char* key, const std::string& value) {
    return Raw(key, JsonString(value));
  }
  JsonObject& Int(const char* key, int64_t value) {
    return Raw(key, std::to_string(value));
  }
  JsonObject& Num(const char* key, double value) {
    return Raw(key, JsonNumber(value));
  }
  JsonObject& Bool(const char* key, bool value) {
    return Raw(key, value ? "true" : "false");
  }
  JsonObject& Null(const char* key) {
    return Raw(key, "null");
  }
  JsonObject& Obj(const char* key, const JsonObject& value) {
    return Raw(key, value.Text());
  }
  std::string Text() const {
    return "{" + body_ + "}";
  }

private:
  std::string body_;
};

// ---------------------------------------------------------------------------------------------
// Output sink: stdout plus the optional results file
// ---------------------------------------------------------------------------------------------

class Sink {
public:
  bool OpenResults(const std::string& path_utf8) {
    results_.open(PathFromUtf8(path_utf8), std::ios::binary | std::ios::app);
    return results_.is_open();
  }
  void Line(const JsonObject& object) {
    const std::string text = object.Text();
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (results_.is_open()) {
      results_ << text << '\n';
      results_.flush();
    }
  }

private:
  std::ofstream results_;
};

// ---------------------------------------------------------------------------------------------
// Platform header
// ---------------------------------------------------------------------------------------------

const char* ArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#else
  return "unknown";
#endif
}

#if defined(_WIN32)
const char* WindowsEditionName(DWORD product) {
  switch (product) {
  case PRODUCT_CORE:
    return "Home";
  case PRODUCT_CORE_N:
    return "Home N";
  case PRODUCT_PROFESSIONAL:
    return "Pro";
  case PRODUCT_PROFESSIONAL_N:
    return "Pro N";
  case PRODUCT_PRO_WORKSTATION:
    return "Pro for Workstations";
  case PRODUCT_PRO_WORKSTATION_N:
    return "Pro for Workstations N";
  case PRODUCT_ENTERPRISE:
    return "Enterprise";
  case PRODUCT_ENTERPRISE_N:
    return "Enterprise N";
  case PRODUCT_EDUCATION:
    return "Education";
  case PRODUCT_EDUCATION_N:
    return "Education N";
  case PRODUCT_STANDARD_SERVER:
    return "Server Standard";
  case PRODUCT_DATACENTER_SERVER:
    return "Server Datacenter";
  case PRODUCT_STANDARD_SERVER_CORE:
    return "Server Standard (Server Core)";
  case PRODUCT_DATACENTER_SERVER_CORE:
    return "Server Datacenter (Server Core)";
  default:
    return "other";
  }
}

void DescribePlatform(JsonObject& header) {
  header.Str("platform", "Windows");
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
  OSVERSIONINFOEXW version{};
  version.dwOSVersionInfoSize = sizeof version;
  bool have_version = false;
  if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
    void* symbol = reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (symbol != nullptr) {
      have_version = reinterpret_cast<RtlGetVersionFn>(symbol)(&version) == 0;
    }
  }
  if (have_version) {
    char text[64];
    std::snprintf(text, sizeof text, "%lu.%lu.%lu",
                  static_cast<unsigned long>(version.dwMajorVersion),
                  static_cast<unsigned long>(version.dwMinorVersion),
                  static_cast<unsigned long>(version.dwBuildNumber));
    header.Str("os_version", text);
    header.Int("windows_build", static_cast<int64_t>(version.dwBuildNumber));
    header.Str("windows_product_type",
               version.wProductType == VER_NT_WORKSTATION
                   ? "workstation"
                   : (version.wProductType == VER_NT_SERVER ? "server" : "domain_controller"));
    DWORD product = 0;
    if (GetProductInfo(version.dwMajorVersion, version.dwMinorVersion, 0, 0, &product) != FALSE) {
      char id[16];
      std::snprintf(id, sizeof id, "0x%02lx", static_cast<unsigned long>(product));
      header.Str("windows_edition", WindowsEditionName(product));
      header.Str("windows_edition_id", id);
    }
  }
  // Media Foundation (the AAC decoder's host) is absent on Windows Server without the
  // Server-Media-Foundation feature and on N/KN editions without the Media Feature Pack.
  HMODULE mfplat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  header.Bool("mfplat_dll_present", mfplat != nullptr);
  if (mfplat != nullptr) {
    FreeLibrary(mfplat);
  }
}
#else
void DescribePlatform(JsonObject& header) {
#if defined(__APPLE__)
  header.Str("platform", "macOS");
  char text[64];
  size_t size = sizeof text;
  if (sysctlbyname("kern.osproductversion", text, &size, nullptr, 0) == 0) {
    header.Str("os_version", text);
  }
  size = sizeof text;
  if (sysctlbyname("kern.osversion", text, &size, nullptr, 0) == 0) {
    header.Str("os_build", text);
  }
#else
  header.Str("platform", "Linux");
  std::ifstream release("/etc/os-release");
  std::string line;
  while (std::getline(release, line)) {
    if (line.rfind("PRETTY_NAME=", 0) == 0) {
      std::string value = line.substr(12);
      if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
      }
      header.Str("os_version", value);
    }
  }
#endif
  utsname name{};
  if (uname(&name) == 0) {
    header.Str("kernel", std::string(name.sysname) + " " + name.release);
  }
}
#endif

const char* FormatName(AudioFileFormat format) {
  switch (format) {
  case AudioFileFormat::WAV:
    return "WAV";
  case AudioFileFormat::AIFF:
    return "AIFF";
  case AudioFileFormat::FLAC:
    return "FLAC";
  case AudioFileFormat::MP3:
    return "MP3";
  case AudioFileFormat::OGG:
    return "OGG";
  case AudioFileFormat::AAC:
    return "AAC";
  case AudioFileFormat::Unknown:
    break;
  }
  return "Unknown";
}

const char* AvailabilityName(AudioDecoderAvailability availability) {
  switch (availability) {
  case AudioDecoderAvailability::Available:
    return "Available";
  case AudioDecoderAvailability::UnavailableOnThisSystem:
    return "UnavailableOnThisSystem";
  case AudioDecoderAvailability::NotBuilt:
    return "NotBuilt";
  }
  return "unknown";
}

std::string UtcTimestamp() {
  const std::time_t now = std::time(nullptr);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  char text[32];
  std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
  return text;
}

JsonObject HeaderRecord(const std::vector<std::string>& args) {
  JsonObject header;
  header.Str("record", "header");
  header.Str("tool", "orpheus_decode_acceptance");
  header.Str("sdk_version", TREEFALL_ACCEPTANCE_SDK_VERSION);
  header.Str("time_utc", UtcTimestamp());
  header.Str("arch", ArchName());
  DescribePlatform(header);
  JsonObject decoders;
  for (const AudioFileFormat format :
       {AudioFileFormat::WAV, AudioFileFormat::AIFF, AudioFileFormat::FLAC, AudioFileFormat::MP3,
        AudioFileFormat::AAC}) {
    decoders.Str(FormatName(format), AvailabilityName(orpheus::queryAudioFileDecoder(format)));
  }
  header.Obj("decoders", decoders);
  std::string argv = "[";
  for (size_t i = 0; i < args.size(); ++i) {
    argv += (i == 0 ? "" : ",") + JsonString(args[i]);
  }
  header.Raw("args", argv + "]");
  return header;
}

// ---------------------------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------------------------

struct Pcm {
  uint32_t sample_rate = 0;
  size_t channels = 0;
  std::vector<float> samples; // interleaved

  size_t Frames() const {
    return channels == 0 ? 0 : samples.size() / channels;
  }
};

std::string DescribeError(const char* what, SessionGraphError error, const std::string& message) {
  return std::string(what) + ": " +
         (message.empty() ? "error " + std::to_string(static_cast<int>(error)) : message);
}

// Opens `path` and decodes every frame in order. Returns an empty string on success.
std::string DecodeSequential(const std::string& path, AudioFileMetadata& meta, Pcm& pcm,
                             double& milliseconds, bool& opened_ok) {
  auto reader = orpheus::createAudioFileReader();
  auto opened = reader->open(path);
  if (!opened.isOk()) {
    return DescribeError("open", opened.error, opened.errorMessage);
  }
  opened_ok = true;
  meta = opened.value;
  pcm.sample_rate = meta.sample_rate;
  pcm.channels = meta.num_channels;
  pcm.samples.clear();
  if (meta.duration_samples > 0 && pcm.channels > 0) {
    pcm.samples.reserve(static_cast<size_t>(meta.duration_samples) * pcm.channels);
  }
  std::vector<float> chunk(kReadChunkFrames * pcm.channels);
  const auto begin = std::chrono::steady_clock::now();
  for (;;) {
    auto got = reader->readSamples(chunk.data(), kReadChunkFrames);
    if (!got.isOk()) {
      return DescribeError("read", got.error, got.errorMessage);
    }
    if (got.value == 0) {
      break;
    }
    pcm.samples.insert(pcm.samples.end(), chunk.begin(),
                       chunk.begin() + static_cast<std::ptrdiff_t>(got.value * pcm.channels));
  }
  milliseconds =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
  reader->close();
  return {};
}

std::string WriteFloatWav(const std::string& path, const Pcm& pcm) {
  auto writer = orpheus::createAudioFileWriter();
  orpheus::AudioFileWriterConfig config;
  config.format = AudioFileFormat::WAV;
  config.sample_rate = pcm.sample_rate;
  config.num_channels = static_cast<uint16_t>(pcm.channels);
  config.sample_format = orpheus::AudioSampleFormat::Float32;
  if (writer->open(path, config) != SessionGraphError::OK) {
    return "cannot create " + path;
  }
  const size_t frames = pcm.Frames();
  for (size_t at = 0; at < frames; at += kReadChunkFrames) {
    const size_t count = std::min(kReadChunkFrames, frames - at);
    auto written = writer->writeSamples(pcm.samples.data() + at * pcm.channels, count);
    if (!written.isOk() || written.value != count) {
      writer->close();
      return "write failed for " + path;
    }
  }
  if (writer->close() != SessionGraphError::OK) {
    return "close failed for " + path;
  }
  return {};
}

// ---------------------------------------------------------------------------------------------
// Lag against a reference (decision 1)
// ---------------------------------------------------------------------------------------------

std::vector<double> MonoMix(const Pcm& pcm) {
  const size_t frames = std::min(pcm.Frames(), kLagAnalysisFrames);
  std::vector<double> mono(frames, 0.0);
  const double scale = 1.0 / static_cast<double>(pcm.channels);
  for (size_t n = 0; n < frames; ++n) {
    double sum = 0.0;
    for (size_t c = 0; c < pcm.channels; ++c) {
      sum += static_cast<double>(pcm.samples[n * pcm.channels + c]);
    }
    mono[n] = sum * scale;
  }
  return mono;
}

void Fft(std::vector<std::complex<double>>& data, const std::vector<std::complex<double>>& twiddle,
         bool inverse) {
  const size_t n = data.size();
  for (size_t i = 1, j = 0; i < n; ++i) {
    size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) {
      j ^= bit;
    }
    j ^= bit;
    if (i < j) {
      std::swap(data[i], data[j]);
    }
  }
  for (size_t length = 2; length <= n; length <<= 1) {
    const size_t stride = n / length;
    const size_t half = length / 2;
    for (size_t start = 0; start < n; start += length) {
      for (size_t k = 0; k < half; ++k) {
        std::complex<double> w = twiddle[k * stride];
        if (inverse) {
          w = std::conj(w);
        }
        const std::complex<double> even = data[start + k];
        const std::complex<double> odd = data[start + k + half] * w;
        data[start + k] = even + odd;
        data[start + k + half] = even - odd;
      }
    }
  }
  if (inverse) {
    const double scale = 1.0 / static_cast<double>(n);
    for (auto& value : data) {
      value *= scale;
    }
  }
}

struct LagResult {
  int64_t lag_frames = 0;   // positive: the file is late against the reference
  double correlation = 0.0; // normalised, at the peak
  double correlation_at_zero = 0.0;
  bool peak_on_window_edge = false;
  int64_t window_frames = 0;
};

// Normalised cross-correlation c(L) = sum_m a[m] r[m-L] / sqrt(E_a E_r) over the overlap, for
// L in [-window, window]. A peak at +L means `a` is the reference delayed by L frames.
LagResult MeasureLag(const std::vector<double>& a, const std::vector<double>& r) {
  LagResult result;
  const int64_t na = static_cast<int64_t>(a.size());
  const int64_t nr = static_cast<int64_t>(r.size());
  const int64_t window = std::min<int64_t>(kLagWindowFrames, std::min(na, nr) / 2);
  result.window_frames = window;
  if (window <= 0) {
    return result;
  }
  size_t size = 1;
  while (static_cast<int64_t>(size) < na + nr) {
    size <<= 1;
  }
  std::vector<std::complex<double>> twiddle(size / 2);
  const double pi = std::acos(-1.0);
  for (size_t k = 0; k < twiddle.size(); ++k) {
    twiddle[k] = std::polar(1.0, -2.0 * pi * static_cast<double>(k) / static_cast<double>(size));
  }
  std::vector<std::complex<double>> fa(size), fr(size);
  for (int64_t i = 0; i < na; ++i) {
    fa[static_cast<size_t>(i)] = a[static_cast<size_t>(i)];
  }
  for (int64_t i = 0; i < nr; ++i) {
    fr[static_cast<size_t>(i)] = r[static_cast<size_t>(i)];
  }
  Fft(fa, twiddle, false);
  Fft(fr, twiddle, false);
  for (size_t k = 0; k < size; ++k) {
    fa[k] *= std::conj(fr[k]);
  }
  Fft(fa, twiddle, true);
  // fa[k] now holds sum_m a[m + k] r[m] (circular), so lag L sits at index L mod size.

  std::vector<double> prefix_a(a.size() + 1, 0.0), prefix_r(r.size() + 1, 0.0);
  for (size_t i = 0; i < a.size(); ++i) {
    prefix_a[i + 1] = prefix_a[i] + a[i] * a[i];
  }
  for (size_t i = 0; i < r.size(); ++i) {
    prefix_r[i + 1] = prefix_r[i] + r[i] * r[i];
  }
  const auto normalised = [&](int64_t lag) {
    const int64_t from = std::max<int64_t>(0, lag);
    const int64_t to = std::min(na, nr + lag);
    if (to <= from) {
      return 0.0;
    }
    const double energy_a = prefix_a[static_cast<size_t>(to)] - prefix_a[static_cast<size_t>(from)];
    const double energy_r =
        prefix_r[static_cast<size_t>(to - lag)] - prefix_r[static_cast<size_t>(from - lag)];
    if (energy_a <= 0.0 || energy_r <= 0.0) {
      return 0.0;
    }
    const size_t index = lag >= 0 ? static_cast<size_t>(lag) : size - static_cast<size_t>(-lag);
    return fa[index].real() / std::sqrt(energy_a * energy_r);
  };
  double best = -std::numeric_limits<double>::infinity();
  for (int64_t lag = -window; lag <= window; ++lag) {
    const double value = normalised(lag);
    if (value > best) {
      best = value;
      result.lag_frames = lag;
    }
  }
  result.correlation = best;
  result.correlation_at_zero = normalised(0);
  result.peak_on_window_edge = std::llabs(result.lag_frames) == window;
  return result;
}

// ---------------------------------------------------------------------------------------------
// Seek test (decision 2)
// ---------------------------------------------------------------------------------------------

struct Diff {
  double max_abs = 0.0;
  bool any = false;
};

void Compare(const float* a, const float* b, size_t count, Diff& diff, double& squared_sum) {
  for (size_t i = 0; i < count; ++i) {
    if (a[i] == b[i]) {
      continue;
    }
    diff.any = true;
    double d = std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
    if (std::isnan(d)) {
      d = std::numeric_limits<double>::infinity();
    }
    diff.max_abs = std::max(diff.max_abs, d);
    squared_sum += d * d;
  }
}

std::string ToDbfs(double linear) {
  return JsonNumber(linear > 0.0 ? 20.0 * std::log10(linear)
                                 : -std::numeric_limits<double>::infinity());
}

struct SeekOutcome {
  JsonObject report;
  Pcm stitched;
  std::string error; // non-empty: the measurement could not complete (counts as a failure)
};

// Reads exactly `frames` frames; a short read is reported as an error.
std::string ReadExactly(orpheus::IAudioFileReader& reader, float* out, size_t frames,
                        size_t channels) {
  size_t done = 0;
  while (done < frames) {
    auto got = reader.readSamples(out + done * channels, frames - done);
    if (!got.isOk()) {
      return DescribeError("read", got.error, got.errorMessage);
    }
    if (got.value == 0) {
      return "short read: " + std::to_string(done) + " of " + std::to_string(frames) + " frames";
    }
    done += got.value;
  }
  return {};
}

SeekOutcome RunSeekTest(const std::string& path, const Pcm& sequential, size_t block_frames) {
  SeekOutcome outcome;
  const size_t channels = sequential.channels;
  const auto total = static_cast<int64_t>(sequential.Frames());
  const auto block = static_cast<int64_t>(block_frames);
  outcome.stitched.sample_rate = sequential.sample_rate;
  outcome.stitched.channels = channels;
  outcome.stitched.samples.assign(sequential.samples.size(), 0.0F);

  auto reader = orpheus::createAudioFileReader();
  auto opened = reader->open(path);
  if (!opened.isOk()) {
    outcome.error = DescribeError("seek-test open", opened.error, opened.errorMessage);
    return outcome;
  }
  std::vector<float> scratch(static_cast<size_t>(block) * channels);

  // Pass 1: sequential refill with a seek to the current position between blocks.
  Diff noop_diff;
  double noop_squared = 0.0;
  int64_t noop_position_errors = 0;
  for (int64_t start = 0; start < total; start += block) {
    const int64_t length = std::min(block, total - start);
    if (reader->getCurrentPosition() != start) {
      ++noop_position_errors;
    }
    if (reader->seek(reader->getCurrentPosition()) != SessionGraphError::OK) {
      outcome.error = "seek to the current position failed at frame " + std::to_string(start);
      return outcome;
    }
    outcome.error = ReadExactly(*reader, scratch.data(), static_cast<size_t>(length), channels);
    if (!outcome.error.empty()) {
      outcome.error += " (current-position pass, frame " + std::to_string(start) + ")";
      return outcome;
    }
    Compare(scratch.data(), sequential.samples.data() + static_cast<size_t>(start) * channels,
            static_cast<size_t>(length) * channels, noop_diff, noop_squared);
  }

  // Pass 2: every block follows a real jump: far away, a short read, then the block start.
  Diff overall;
  double squared = 0.0;
  double signal_squared = 0.0;
  int64_t blocks = 0;
  int64_t differing = 0;
  int64_t differing_audible = 0; // max abs difference above -60 dBFS
  int64_t worst_block = 0;
  double worst_diff = 0.0;
  int64_t position_errors = 0;
  double join_step_seek = 0.0;
  double join_step_sequential = 0.0;
  double join_excess = -std::numeric_limits<double>::infinity();
  std::vector<float>& stitched = outcome.stitched.samples;
  for (int64_t start = 0; start < total; start += block, ++blocks) {
    const int64_t length = std::min(block, total - start);
    const int64_t jump_to = (start + total / 2) % total;
    if (reader->seek(jump_to) != SessionGraphError::OK) {
      outcome.error = "seek failed at frame " + std::to_string(jump_to);
      return outcome;
    }
    const auto little = static_cast<size_t>(
        std::min<int64_t>(static_cast<int64_t>(kRepositionReadFrames), total - jump_to));
    std::vector<float> junk(little * channels);
    outcome.error = ReadExactly(*reader, junk.data(), little, channels);
    if (!outcome.error.empty()) {
      outcome.error += " (after seek to " + std::to_string(jump_to) + ")";
      return outcome;
    }
    if (reader->seek(start) != SessionGraphError::OK) {
      outcome.error = "seek failed at frame " + std::to_string(start);
      return outcome;
    }
    if (reader->getCurrentPosition() != start) {
      ++position_errors;
    }
    float* dest = stitched.data() + static_cast<size_t>(start) * channels;
    outcome.error = ReadExactly(*reader, dest, static_cast<size_t>(length), channels);
    if (!outcome.error.empty()) {
      outcome.error += " (block at frame " + std::to_string(start) + ")";
      return outcome;
    }
    Diff block_diff;
    Compare(dest, sequential.samples.data() + static_cast<size_t>(start) * channels,
            static_cast<size_t>(length) * channels, block_diff, squared);
    if (block_diff.any) {
      ++differing;
      overall.any = true;
      if (block_diff.max_abs > 1.0e-3) {
        ++differing_audible;
      }
      if (block_diff.max_abs > worst_diff) {
        worst_diff = block_diff.max_abs;
        worst_block = blocks;
      }
      overall.max_abs = std::max(overall.max_abs, block_diff.max_abs);
    }
    if (start > 0) {
      double step_seek = 0.0;
      double step_sequential = 0.0;
      for (size_t c = 0; c < channels; ++c) {
        const size_t at = static_cast<size_t>(start) * channels + c;
        step_seek = std::max(step_seek, std::fabs(static_cast<double>(stitched[at]) -
                                                  static_cast<double>(stitched[at - channels])));
        step_sequential = std::max(
            step_sequential, std::fabs(static_cast<double>(sequential.samples[at]) -
                                       static_cast<double>(sequential.samples[at - channels])));
      }
      join_step_seek = std::max(join_step_seek, step_seek);
      join_step_sequential = std::max(join_step_sequential, step_sequential);
      join_excess = std::max(join_excess, step_seek - step_sequential);
    }
  }
  for (const float value : sequential.samples) {
    signal_squared += static_cast<double>(value) * static_cast<double>(value);
  }

  // readSamplesEndingAt spot check; the reader must keep its position.
  int64_t ending_checks = 0;
  int64_t ending_position_errors = 0;
  Diff ending_diff;
  double ending_squared = 0.0;
  const int64_t parked = total / 3;
  if (reader->seek(parked) != SessionGraphError::OK) {
    outcome.error = "seek failed at frame " + std::to_string(parked);
    return outcome;
  }
  for (int k = 1; k <= kEndingChecks; ++k) {
    const int64_t end = std::min(total - 1, total * k / (kEndingChecks + 1));
    const int64_t length = std::min(block, end + 1);
    const int64_t before = reader->getCurrentPosition();
    auto got = reader->readSamplesEndingAt(end, scratch.data(), static_cast<size_t>(length));
    if (!got.isOk() || got.value != static_cast<size_t>(length)) {
      outcome.error = "readSamplesEndingAt(" + std::to_string(end) + ") returned " +
                      (got.isOk() ? std::to_string(got.value) + " frames"
                                  : DescribeError("error", got.error, got.errorMessage));
      return outcome;
    }
    ++ending_checks;
    if (reader->getCurrentPosition() != before) {
      ++ending_position_errors;
    }
    Compare(scratch.data(),
            sequential.samples.data() + static_cast<size_t>(end + 1 - length) * channels,
            static_cast<size_t>(length) * channels, ending_diff, ending_squared);
  }
  reader->close();

  const double rms_diff = std::sqrt(squared / static_cast<double>(sequential.samples.size()));
  const double rms_signal =
      std::sqrt(signal_squared / static_cast<double>(sequential.samples.size()));
  JsonObject& report = outcome.report;
  report.Int("block_frames", block);
  report.Int("blocks", blocks);
  report.Num("max_abs_diff", overall.max_abs);
  report.Raw("max_abs_diff_dbfs", ToDbfs(overall.max_abs));
  report.Int("differing_blocks", differing);
  report.Int("differing_blocks_above_minus60_dbfs", differing_audible);
  report.Int("worst_block_index", worst_block);
  report.Num("worst_block_seconds", static_cast<double>(worst_block * block) /
                                        static_cast<double>(sequential.sample_rate));
  report.Raw("diff_rms_dbfs", ToDbfs(rms_diff));
  if (rms_diff > 0.0 && rms_signal > 0.0) {
    report.Num("snr_db", 20.0 * std::log10(rms_signal / rms_diff));
  } else {
    report.Null("snr_db");
  }
  report.Num("max_join_step_seek", join_step_seek);
  report.Num("max_join_step_sequential", join_step_sequential);
  report.Num("max_join_step_excess", blocks > 1 ? join_excess : 0.0);
  report.Int("seek_position_errors", position_errors);
  report.Bool("bit_identical", !overall.any);
  report.Num("current_position_seek_max_abs_diff", noop_diff.max_abs);
  report.Int("current_position_seek_position_errors", noop_position_errors);
  report.Int("ending_at_checks", ending_checks);
  report.Num("ending_at_max_abs_diff", ending_diff.max_abs);
  report.Int("ending_at_position_errors", ending_position_errors);
  return outcome;
}

// ---------------------------------------------------------------------------------------------
// Per-file driver
// ---------------------------------------------------------------------------------------------

struct Options {
  std::vector<std::string> inputs;
  std::string out_dir;
  std::string reference;
  std::string results;
  bool seek_test = false;
  size_t block_frames = 0; // 0: half a second
};

struct Tally {
  int ok = 0;
  int unavailable = 0;
  int failed = 0;
};

bool IsAudioFile(const fs::path& path) {
  const std::string name = Lower(Utf8FromPath(path.filename()));
  if (EndsWith(name, ".sdk.wav") || EndsWith(name, ".seeks.wav")) {
    return false;
  }
  const std::string ext = Lower(Utf8FromPath(path.extension()));
  static const std::array<const char*, 10> known = {".wav",  ".wave", ".aif", ".aiff", ".aifc",
                                                    ".flac", ".mp3",  ".m4a", ".mp4",  ".aac"};
  return std::find(known.begin(), known.end(), ext) != known.end();
}

std::vector<std::string> ExpandInputs(const std::vector<std::string>& inputs) {
  std::vector<std::string> files;
  for (const std::string& input : inputs) {
    std::error_code ec;
    const fs::path path = PathFromUtf8(input);
    if (!fs::is_directory(path, ec)) {
      files.push_back(input);
      continue;
    }
    std::vector<std::string> found;
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
      if (it->is_regular_file(ec) && IsAudioFile(it->path())) {
        found.push_back(Utf8FromPath(it->path()));
      }
    }
    std::sort(found.begin(), found.end());
    files.insert(files.end(), found.begin(), found.end());
  }
  return files;
}

class Runner {
public:
  Runner(const Options& options, Sink& sink) : options_(options), sink_(sink) {}

  void Process(const std::string& file) {
    detail_.clear();
    JsonObject record;
    record.Str("record", "file");
    record.Str("file", file);

    // Header-only probe: format and the decoder's availability for it.
    AudioDecoderAvailability availability = AudioDecoderAvailability::Available;
    bool availability_known = false;
    std::string probe_error;
    auto probed = orpheus::probeAudioFile(file);
    if (probed.isOk()) {
      availability = orpheus::queryAudioFileDecoder(probed.value.format);
      availability_known = true;
    } else {
      probe_error = DescribeError("probe", probed.error, probed.errorMessage);
    }

    AudioFileMetadata meta;
    Pcm pcm;
    double decode_ms = 0.0;
    std::string error;
    bool opened = false;
    try {
      error = DecodeSequential(file, meta, pcm, decode_ms, opened);
    } catch (const std::exception& e) {
      error = std::string("exception: ") + e.what();
    }
    // Metadata of the opened reader; else of the header probe; else none.
    const AudioFileMetadata* shown = opened ? &meta : (probed.isOk() ? &probed.value : nullptr);
    record.Str("format", shown != nullptr ? FormatName(shown->format) : "Unknown");
    if (shown != nullptr) {
      record.Str("codec", shown->codec);
      record.Int("sample_rate", shown->sample_rate);
      record.Int("channels", shown->num_channels);
      record.Int("bit_depth", shown->bit_depth);
      record.Int("duration_samples", shown->duration_samples);
      record.Num("duration_seconds", shown->sample_rate == 0 ? 0.0 : shown->durationSeconds());
      record.Int("leading_trim_frames", shown->leading_trim_frames);
      record.Int("trailing_trim_frames", shown->trailing_trim_frames);
      record.Bool("gapless_info_present", shown->gapless_info_present);
      record.Bool("is_lossy", shown->is_lossy);
      record.Int("bit_rate_bps", shown->bit_rate_bps);
    }
    record.Str("decoder", availability_known ? AvailabilityName(availability) : "unknown");

    std::string status = "ok";
    if (!error.empty()) {
      const bool unavailable =
          availability_known && availability == AudioDecoderAvailability::UnavailableOnThisSystem;
      status = unavailable ? "unavailable" : "failed";
      record.Str("open_error", error);
      if (!probe_error.empty()) {
        record.Str("probe_error", probe_error);
      }
    } else {
      record.Null("open_error");
      record.Int("frames_decoded", static_cast<int64_t>(pcm.Frames()));
      record.Num("decode_ms", decode_ms);
      double peak = 0.0;
      for (const float sample : pcm.samples) {
        peak = std::max(peak, static_cast<double>(std::fabs(sample)));
      }
      record.Num("peak", peak);
      if (static_cast<int64_t>(pcm.Frames()) != meta.duration_samples) {
        const std::string message = "decoded " + std::to_string(pcm.Frames()) +
                                    " frames, metadata says " +
                                    std::to_string(meta.duration_samples);
        Fail(status, message);
        record.Str("error", message);
      }
    }

    if (status == "ok") {
      std::string wav_path;
      if (!options_.out_dir.empty()) {
        const std::string name = OutputName(file);
        wav_path = Utf8FromPath(PathFromUtf8(options_.out_dir) / PathFromUtf8(name + ".sdk.wav"));
        const std::string failure = WriteFloatWav(wav_path, pcm);
        if (failure.empty()) {
          record.Str("sdk_wav", wav_path);
        } else {
          Fail(status, failure);
          record.Str("error", failure);
        }
        out_name_ = name;
      }
      if (!options_.reference.empty()) {
        record.Obj("reference", MeasureReference(pcm, status));
      }
      if (options_.seek_test) {
        record.Obj("seek_test", MeasureSeeks(file, pcm, status, record));
      }
    }
    record.Str("status", status);
    sink_.Line(record);

    if (status == "ok") {
      ++tally_.ok;
    } else if (status == "unavailable") {
      ++tally_.unavailable;
    } else {
      ++tally_.failed;
    }
    const std::string& detail = error.empty() ? detail_ : error;
    std::fprintf(stderr, "%-11s %s%s%s\n", status.c_str(), file.c_str(), detail.empty() ? "" : "  ",
                 detail.c_str());
  }

  const Tally& Totals() const {
    return tally_;
  }

private:
  void Fail(std::string& status, const std::string& message) {
    status = "failed";
    detail_ = message;
  }

  std::string OutputName(const std::string& file) {
    const std::string stem = Utf8FromPath(PathFromUtf8(file).stem());
    std::string name = stem;
    for (int suffix = 2; !used_names_.insert(name).second; ++suffix) {
      name = stem + "-" + std::to_string(suffix);
    }
    return name;
  }

  JsonObject MeasureReference(const Pcm& pcm, std::string& status) {
    JsonObject report;
    report.Str("file", options_.reference);
    if (!reference_loaded_) {
      reference_loaded_ = true;
      double ms = 0.0;
      bool opened = false;
      try {
        reference_error_ =
            DecodeSequential(options_.reference, reference_meta_, reference_, ms, opened);
      } catch (const std::exception& e) {
        reference_error_ = std::string("exception: ") + e.what();
      }
    }
    if (!reference_error_.empty()) {
      Fail(status, reference_error_);
      report.Str("error", reference_error_);
      return report;
    }
    report.Int("sample_rate", reference_.sample_rate);
    report.Int("duration_samples", static_cast<int64_t>(reference_.Frames()));
    report.Int("length_diff_frames",
               static_cast<int64_t>(pcm.Frames()) - static_cast<int64_t>(reference_.Frames()));
    if (pcm.sample_rate != reference_.sample_rate) {
      report.Str("error", "sample rates differ; lag not measured");
      return report;
    }
    const std::vector<double> a = MonoMix(pcm);
    const std::vector<double> r = MonoMix(reference_);
    const LagResult lag = MeasureLag(a, r);
    report.Int("lag_frames", lag.lag_frames);
    report.Num("lag_ms",
               1000.0 * static_cast<double>(lag.lag_frames) / static_cast<double>(pcm.sample_rate));
    report.Num("correlation", lag.correlation);
    report.Num("correlation_at_lag_0", lag.correlation_at_zero);
    report.Int("search_window_frames", lag.window_frames);
    report.Bool("peak_on_window_edge", lag.peak_on_window_edge);
    report.Int("analysed_frames", static_cast<int64_t>(std::min(a.size(), r.size())));
    return report;
  }

  JsonObject MeasureSeeks(const std::string& file, const Pcm& pcm, std::string& status,
                          JsonObject& record) {
    JsonObject report;
    if (pcm.Frames() == 0) {
      report.Str("error", "empty file; nothing to seek");
      return report;
    }
    const size_t block = options_.block_frames != 0 ? options_.block_frames
                                                    : std::max<size_t>(1, pcm.sample_rate / 2);
    SeekOutcome outcome;
    try {
      outcome = RunSeekTest(file, pcm, block);
    } catch (const std::exception& e) {
      outcome.error = std::string("exception: ") + e.what();
    }
    if (!outcome.error.empty()) {
      Fail(status, outcome.error);
      report.Str("error", outcome.error);
      return report;
    }
    if (!options_.out_dir.empty()) {
      const std::string seeks_path =
          Utf8FromPath(PathFromUtf8(options_.out_dir) / PathFromUtf8(out_name_ + ".seeks.wav"));
      const std::string failure = WriteFloatWav(seeks_path, outcome.stitched);
      if (failure.empty()) {
        record.Str("seeks_wav", seeks_path);
      } else {
        Fail(status, failure);
        record.Str("error", failure);
      }
    }
    return outcome.report;
  }

  const Options& options_;
  Sink& sink_;
  Tally tally_;
  std::set<std::string> used_names_;
  std::string out_name_;
  std::string detail_;
  bool reference_loaded_ = false;
  AudioFileMetadata reference_meta_;
  Pcm reference_;
  std::string reference_error_;
};

// ---------------------------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------------------------

void PrintUsage(std::FILE* stream) {
  std::fputs(
      "usage: orpheus_decode_acceptance [options] FILE_OR_DIR...\n"
      "  --out DIR           write <stem>.sdk.wav (and <stem>.seeks.wav with --seek-test)\n"
      "  --reference REF     decode REF as well and report the lag and length difference of\n"
      "                      each input against it (integer lag, +/-4096 frames)\n"
      "  --seek-test         compare a sequential decode with block reads that follow a real\n"
      "                      reposition\n"
      "  --block-frames N    block length for --seek-test (default: half a second)\n"
      "  --results FILE      append every printed JSON line to FILE\n"
      "A directory argument stands for every audio file below it. Exit status: 0 when every\n"
      "file decoded or its decoder is UnavailableOnThisSystem, 1 on any failure, 2 on bad usage.\n",
      stream);
}

bool ParseCount(const std::string& text, size_t& value) {
  if (text.empty() || text.size() > 12 ||
      text.find_first_not_of("0123456789") != std::string::npos) {
    return false;
  }
  value = static_cast<size_t>(std::stoull(text));
  return value > 0;
}

int Run(const std::vector<std::string>& args) {
  Options options;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& arg = args[i];
    const auto value = [&](std::string& target) {
      if (i + 1 >= args.size()) {
        std::fprintf(stderr, "%s needs a value\n", arg.c_str());
        return false;
      }
      target = args[++i];
      return true;
    };
    if (arg == "--help" || arg == "-h") {
      PrintUsage(stdout);
      return 0;
    }
    if (arg == "--seek-test") {
      options.seek_test = true;
    } else if (arg == "--out") {
      if (!value(options.out_dir)) {
        return 2;
      }
    } else if (arg == "--reference") {
      if (!value(options.reference)) {
        return 2;
      }
    } else if (arg == "--results") {
      if (!value(options.results)) {
        return 2;
      }
    } else if (arg == "--block-frames") {
      std::string text;
      if (!value(text)) {
        return 2;
      }
      if (!ParseCount(text, options.block_frames)) {
        std::fprintf(stderr, "--block-frames needs a positive integer\n");
        return 2;
      }
    } else if (arg.rfind("--", 0) == 0) {
      std::fprintf(stderr, "unknown option %s\n", arg.c_str());
      PrintUsage(stderr);
      return 2;
    } else {
      options.inputs.push_back(arg);
    }
  }
  if (options.inputs.empty()) {
    PrintUsage(stderr);
    return 2;
  }

  Sink sink;
  if (!options.results.empty() && !sink.OpenResults(options.results)) {
    std::fprintf(stderr, "cannot open results file %s\n", options.results.c_str());
    return 2;
  }
  if (!options.out_dir.empty()) {
    std::error_code ec;
    fs::create_directories(PathFromUtf8(options.out_dir), ec);
    if (ec) {
      std::fprintf(stderr, "cannot create %s: %s\n", options.out_dir.c_str(), ec.message().c_str());
      return 2;
    }
  }

  sink.Line(HeaderRecord(args));
  const std::vector<std::string> files = ExpandInputs(options.inputs);
  Runner runner(options, sink);
  for (const std::string& file : files) {
    runner.Process(file);
  }
  const Tally& totals = runner.Totals();
  JsonObject summary;
  summary.Str("record", "summary");
  summary.Int("files", static_cast<int64_t>(files.size()));
  summary.Int("ok", totals.ok);
  summary.Int("unavailable", totals.unavailable);
  summary.Int("failed", totals.failed);
  sink.Line(summary);
  return totals.failed == 0 && !files.empty() ? 0 : 1;
}

} // namespace

#if defined(_WIN32)
namespace {
std::string WideToUtf8(const wchar_t* wide) {
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (bytes <= 1) {
    return {};
  }
  std::string text(static_cast<size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), bytes, nullptr, nullptr);
  text.resize(static_cast<size_t>(bytes - 1));
  return text;
}
} // namespace

// The UTF-16 command line rather than wmain, which MinGW links only with -municode.
int main() {
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  std::vector<std::string> args;
  for (int i = 1; argv != nullptr && i < argc; ++i) {
    args.push_back(WideToUtf8(argv[i]));
  }
  LocalFree(argv);
  return Run(args);
}
#else
int main(int argc, char** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    args.emplace_back(argv[i]);
  }
  return Run(args);
}
#endif
