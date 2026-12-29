// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace orpheus::audio_io {

enum class FileOpenStatus : uint8_t {
  OK = 0,
  NotFound,    ///< The file or a parent directory does not exist
  InvalidPath, ///< Empty path or invalid UTF-8
  OpenError    ///< Exists but cannot be opened (permissions, a directory, sharing)
};

/// Read-only file with positioned reads, opened from a UTF-8 path.
///
/// On Windows the path is converted to UTF-16 (invalid UTF-8 fails with
/// InvalidPath), resolved to a full path and given the `\\?\` prefix, so paths
/// longer than MAX_PATH open without the caller's help. Elsewhere the bytes are
/// passed to `open(2)` unchanged.
///
/// No stdio buffering: every read is one `pread`/`ReadFile`, so reads never
/// allocate after `open`. A base offset turns the stream into a view of
/// `[base, file size)`; positions given to and returned by the stream are
/// relative to the base. Not thread-safe; one owner at a time.
class AudioFileStream {
public:
  enum class Origin : uint8_t { Begin, Current, End };

  AudioFileStream() = default;
  ~AudioFileStream();
  AudioFileStream(const AudioFileStream&) = delete;
  AudioFileStream& operator=(const AudioFileStream&) = delete;

  /// Opens `utf8_path`. On failure `error_text` (when given) receives a short
  /// reason for the "Failed to open audio file: " message.
  FileOpenStatus open(const std::string& utf8_path, std::string* error_text = nullptr);
  void close() noexcept;
  bool isOpen() const noexcept;

  /// Bytes in the view (file size minus base).
  uint64_t size() const noexcept;
  /// Moves the view's start to `absolute_offset` (clamped to the file size) and
  /// the cursor to the new start.
  void setBase(uint64_t absolute_offset) noexcept;
  uint64_t base() const noexcept;

  /// Positioned read relative to the base; does not move the cursor. Returns
  /// the bytes read: fewer than asked only at the end of the view or on error.
  size_t readAt(uint64_t offset, void* destination, size_t bytes) noexcept;

  /// Cursor API for decoder callbacks.
  size_t read(void* destination, size_t bytes) noexcept;
  /// Fails (returns false, cursor unchanged) for a target before the base;
  /// a target past the end is allowed and reads return 0 there.
  bool seek(int64_t offset, Origin origin) noexcept;
  uint64_t tell() const noexcept;

  /// True once any read failed for a reason other than end of file.
  bool hadReadError() const noexcept;

private:
#if defined(_WIN32)
  void* handle_ = nullptr;
#else
  int fd_ = -1;
#endif
  uint64_t file_size_ = 0;
  uint64_t base_ = 0;
  uint64_t cursor_ = 0; // relative to base_
  bool read_error_ = false;
};

} // namespace orpheus::audio_io
