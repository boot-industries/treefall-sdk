// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "asio_driver.h"

#include <objbase.h>

#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace orpheus::detail {

namespace {

std::string wideToUtf8(const wchar_t* value, int length) {
  if (value == nullptr || length <= 0) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, length, nullptr, 0,
                                       nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, length, result.data(), size, nullptr,
                      nullptr);
  return result;
}

/// Reads a REG_SZ value; empty when absent or not a string.
std::wstring readString(HKEY key, const wchar_t* name) {
  DWORD bytes = 0;
  if (RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
      bytes < sizeof(wchar_t)) {
    return {};
  }
  std::wstring value(bytes / sizeof(wchar_t), L'\0');
  if (RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes) !=
      ERROR_SUCCESS) {
    return {};
  }
  const size_t terminator = value.find(L'\0');
  if (terminator != std::wstring::npos) {
    value.resize(terminator);
  }
  return value;
}

/// Installed drivers come from `HKLM\SOFTWARE\ASIO\<name>` (`CLSID`,
/// `Description`), the registration every ASIO host reads. Drivers are created
/// with `CoCreateInstance`; the class id doubles as the interface id.
class SystemASIOBackend final : public IASIOHostBackend {
public:
  std::vector<ASIODriverEntry> installedDrivers() override {
    std::vector<ASIODriverEntry> drivers;
    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &root) != ERROR_SUCCESS) {
      return drivers;
    }
    for (DWORD index = 0;; ++index) {
      wchar_t name[256];
      DWORD name_length = static_cast<DWORD>(std::size(name));
      const LSTATUS status =
          RegEnumKeyExW(root, index, name, &name_length, nullptr, nullptr, nullptr, nullptr);
      if (status == ERROR_MORE_DATA) {
        continue; // a key name longer than the buffer is not an ASIO driver key
      }
      if (status != ERROR_SUCCESS) {
        break; // ERROR_NO_MORE_ITEMS ends the scan; so does any persistent error
      }
      HKEY key = nullptr;
      if (RegOpenKeyExW(root, name, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        continue;
      }
      const std::wstring clsid_text = readString(key, L"CLSID");
      const std::wstring description = readString(key, L"Description");
      RegCloseKey(key);

      CLSID clsid;
      if (CLSIDFromString(clsid_text.c_str(), &clsid) != S_OK) {
        continue;
      }
      wchar_t canonical[64];
      const int canonical_length =
          StringFromGUID2(clsid, canonical, static_cast<int>(std::size(canonical)));
      if (canonical_length <= 1) {
        continue;
      }
      ASIODriverEntry entry;
      entry.name = wideToUtf8(name, static_cast<int>(name_length));
      entry.clsid = wideToUtf8(canonical, canonical_length - 1);
      entry.description = wideToUtf8(description.c_str(), static_cast<int>(description.size()));
      if (!entry.name.empty() && !entry.clsid.empty()) {
        drivers.push_back(std::move(entry));
      }
    }
    RegCloseKey(root);
    return drivers;
  }

  HRESULT createDriver(const ASIODriverEntry& entry, IASIO*& driver) override {
    driver = nullptr;
    const int wide_size = MultiByteToWideChar(CP_UTF8, 0, entry.clsid.c_str(), -1, nullptr, 0);
    if (wide_size <= 0) {
      return E_INVALIDARG;
    }
    std::wstring wide(static_cast<size_t>(wide_size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, entry.clsid.c_str(), -1, wide.data(), wide_size);
    CLSID clsid;
    const HRESULT parsed = CLSIDFromString(wide.c_str(), &clsid);
    if (FAILED(parsed)) {
      return parsed;
    }
    return CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                            reinterpret_cast<void**>(&driver));
  }

  void* systemHandle() noexcept override {
    return GetDesktopWindow();
  }
};

} // namespace

std::shared_ptr<IASIOHostBackend> createSystemASIOBackend() {
  return std::make_shared<SystemASIOBackend>();
}

} // namespace orpheus::detail

#endif
