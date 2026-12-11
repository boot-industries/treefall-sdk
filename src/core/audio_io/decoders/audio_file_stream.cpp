// SPDX-License-Identifier: MIT
#include "audio_file_stream.h"

#include <algorithm>
#include <limits>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <vector>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace orpheus::audio_io {
namespace {

void setError(std::string* error_text, const char* text) {
  if (error_text != nullptr) {
    *error_text = text;
  }
}

#if defined(_WIN32)
// UTF-8 to a `\\?\`-prefixed full path. Empty result on invalid UTF-8.
std::wstring extendedLengthPath(const std::string& utf8_path) {
  const int input_length = static_cast<int>(utf8_path.size());
  const int wide_length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path.data(),
                                              input_length, nullptr, 0);
  if (wide_length <= 0) {
    return {};
  }
  std::wstring wide(static_cast<size_t>(wide_length), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path.data(), input_length, wide.data(),
                      wide_length);
  if (wide.rfind(L"\\\\?\\", 0) == 0) {
    return wide;
  }
  const DWORD needed = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
  if (needed == 0) {
    return {};
  }
  std::vector<wchar_t> full(static_cast<size_t>(needed) + 1u, L'\0');
  const DWORD written =
      GetFullPathNameW(wide.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
  if (written == 0 || written >= full.size()) {
    return {};
  }
  std::wstring resolved(full.data(), written);
  if (resolved.rfind(L"\\\\", 0) == 0) {
    return L"\\\\?\\UNC\\" + resolved.substr(2);
  }
  return L"\\\\?\\" + resolved;
}
#endif

} // namespace

AudioFileStream::~AudioFileStream() {
  close();
}

FileOpenStatus AudioFileStream::open(const std::string& utf8_path, std::string* error_text) {
  close();
  if (utf8_path.empty() || utf8_path.find('\0') != std::string::npos) {
    setError(error_text, "invalid path");
    return FileOpenStatus::InvalidPath;
  }
#if defined(_WIN32)
  const std::wstring wide = extendedLengthPath(utf8_path);
  if (wide.empty()) {
    setError(error_text, "invalid path");
    return FileOpenStatus::InvalidPath;
  }
  HANDLE handle = CreateFileW(wide.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
      setError(error_text, "file not found");
      return FileOpenStatus::NotFound;
    }
    if (error == ERROR_INVALID_NAME) {
      setError(error_text, "invalid path");
      return FileOpenStatus::InvalidPath;
    }
    setError(error_text, error == ERROR_ACCESS_DENIED ? "access denied" : "cannot open file");
    return FileOpenStatus::OpenError;
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0) {
    CloseHandle(handle);
    setError(error_text, "cannot read file size");
    return FileOpenStatus::OpenError;
  }
  handle_ = handle;
  file_size_ = static_cast<uint64_t>(size.QuadPart);
#else
  int fd = -1;
  do {
    fd = ::open(utf8_path.c_str(), O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    const int error = errno;
    if (error == ENOENT || error == ENOTDIR) {
      setError(error_text, "file not found");
      return FileOpenStatus::NotFound;
    }
    if (error == ENAMETOOLONG) {
      setError(error_text, "invalid path");
      return FileOpenStatus::InvalidPath;
    }
    setError(error_text, error == EACCES ? "access denied" : "cannot open file");
    return FileOpenStatus::OpenError;
  }
  struct stat info {};
  if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0) {
    ::close(fd);
    setError(error_text, "not a regular file");
    return FileOpenStatus::OpenError;
  }
  fd_ = fd;
  file_size_ = static_cast<uint64_t>(info.st_size);
#endif
  base_ = 0;
  cursor_ = 0;
  read_error_ = false;
  return FileOpenStatus::OK;
}

void AudioFileStream::close() noexcept {
#if defined(_WIN32)
  if (handle_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(handle_));
    handle_ = nullptr;
  }
#else
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
#endif
  file_size_ = 0;
  base_ = 0;
  cursor_ = 0;
  read_error_ = false;
}

bool AudioFileStream::isOpen() const noexcept {
#if defined(_WIN32)
  return handle_ != nullptr;
#else
  return fd_ >= 0;
#endif
}

uint64_t AudioFileStream::size() const noexcept {
  return file_size_ - base_;
}

void AudioFileStream::setBase(uint64_t absolute_offset) noexcept {
  base_ = std::min(absolute_offset, file_size_);
  cursor_ = 0;
}

uint64_t AudioFileStream::base() const noexcept {
  return base_;
}

size_t AudioFileStream::readAt(uint64_t offset, void* destination, size_t bytes) noexcept {
  if (!isOpen() || destination == nullptr || bytes == 0 || offset >= size()) {
    return 0;
  }
  const uint64_t available = size() - offset;
  size_t remaining = static_cast<size_t>(std::min<uint64_t>(bytes, available));
  uint64_t position = base_ + offset;
  auto* out = static_cast<unsigned char*>(destination);
  size_t total = 0;
  while (remaining > 0) {
#if defined(_WIN32)
    const DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(remaining, static_cast<size_t>(std::numeric_limits<DWORD>::max())));
    OVERLAPPED overlapped{};
    overlapped.Offset = static_cast<DWORD>(position & 0xFFFFFFFFu);
    overlapped.OffsetHigh = static_cast<DWORD>(position >> 32);
    DWORD got = 0;
    if (!ReadFile(static_cast<HANDLE>(handle_), out + total, chunk, &got, &overlapped)) {
      if (GetLastError() != ERROR_HANDLE_EOF) {
        read_error_ = true;
      }
      break;
    }
    const size_t count = static_cast<size_t>(got);
#else
    const ssize_t got = ::pread(fd_, out + total, remaining, static_cast<off_t>(position));
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      read_error_ = true;
      break;
    }
    const size_t count = static_cast<size_t>(got);
#endif
    if (count == 0) {
      break;
    }
    total += count;
    remaining -= count;
    position += count;
  }
  return total;
}

size_t AudioFileStream::read(void* destination, size_t bytes) noexcept {
  const size_t count = readAt(cursor_, destination, bytes);
  cursor_ += count;
  return count;
}

bool AudioFileStream::seek(int64_t offset, Origin origin) noexcept {
  int64_t anchor = 0;
  switch (origin) {
  case Origin::Begin:
    anchor = 0;
    break;
  case Origin::Current:
    anchor = static_cast<int64_t>(cursor_);
    break;
  case Origin::End:
    anchor = static_cast<int64_t>(size());
    break;
  }
  if (offset > 0 && anchor > std::numeric_limits<int64_t>::max() - offset) {
    return false;
  }
  const int64_t target = anchor + offset;
  if (target < 0) {
    return false;
  }
  cursor_ = static_cast<uint64_t>(target);
  return true;
}

uint64_t AudioFileStream::tell() const noexcept {
  return cursor_;
}

bool AudioFileStream::hadReadError() const noexcept {
  return read_error_;
}

} // namespace orpheus::audio_io
