// SPDX-License-Identifier: MIT
#pragma once

// Cross-platform decode evidence (R13). When TREEFALL_DECODE_EVIDENCE_DIR is
// set, corpus tests append one JSON line per decoded file to
// <dir>/decode-evidence-<platform>.jsonl; a CI step compares the files from
// every runner. Without the variable nothing is written.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace orpheus::tests::support {

struct DecodeEvidence {
  std::string file;          ///< Fixture name (not a path)
  std::string decoder;       ///< "MP3", "AAC", "FLAC", ...
  int64_t frames = 0;        ///< duration_samples
  uint32_t sample_rate = 0;  ///< metadata sample_rate
  uint16_t channels = 0;     ///< metadata num_channels
  int64_t leading_trim = 0;  ///< metadata leading_trim_frames
  int64_t trailing_trim = 0; ///< metadata trailing_trim_frames
  int64_t lag = 0;           ///< Cross-correlation peak lag against the source
  int64_t marker_frame = -1; ///< Onset of the marker burst in the decoded signal
  double error_ratio_db = 0; ///< Windowed error ratio against the source
  std::string pcm_hash;      ///< FNV-1a 64 of the decoded float bits, hex
};

inline const char* DecodeEvidencePlatform() {
#if defined(_WIN32)
  return "windows-x64";
#elif defined(__APPLE__)
  return "macos-arm64";
#else
  return "linux-x86_64";
#endif
}

inline void AppendDecodeEvidence(const DecodeEvidence& record) {
  const char* dir = std::getenv("TREEFALL_DECODE_EVIDENCE_DIR");
  if (dir == nullptr || *dir == '\0') {
    return;
  }
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  std::filesystem::create_directories(dir);
  const auto path = std::filesystem::path(dir) /
                    (std::string("decode-evidence-") + DecodeEvidencePlatform() + ".jsonl");
  std::ofstream out(path, std::ios::app);
  out << "{\"file\":\"" << record.file << "\",\"decoder\":\"" << record.decoder
      << "\",\"platform\":\"" << DecodeEvidencePlatform() << "\",\"frames\":" << record.frames
      << ",\"sample_rate\":" << record.sample_rate << ",\"channels\":" << record.channels
      << ",\"leading_trim\":" << record.leading_trim
      << ",\"trailing_trim\":" << record.trailing_trim << ",\"lag\":" << record.lag
      << ",\"marker_frame\":" << record.marker_frame
      << ",\"error_ratio_db\":" << record.error_ratio_db << ",\"pcm_hash\":\"" << record.pcm_hash
      << "\"}\n";

  /// Writes the decoded interleaved float PCM to
  /// <dir>/pcm-<platform>/<file>.f32 (little-endian float32) so the comparison
  /// step can measure the largest sample difference between platforms.
  inline void WriteDecodedPcmEvidence(const std::string& file, const float* samples, size_t count) {
    const char* dir = std::getenv("TREEFALL_DECODE_EVIDENCE_DIR");
    if (dir == nullptr || *dir == '\0') {
      return;
    }
    const auto folder =
        std::filesystem::path(dir) / (std::string("pcm-") + DecodeEvidencePlatform());
    std::filesystem::create_directories(folder);
    std::ofstream out(folder / (file + ".f32"), std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(samples),
              static_cast<std::streamsize>(count * sizeof(float)));
  }
}

} // namespace orpheus::tests::support
