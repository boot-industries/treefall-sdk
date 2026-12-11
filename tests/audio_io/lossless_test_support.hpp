// SPDX-License-Identifier: MIT
#pragma once

// Decode-and-compare helpers shared by the lossless reader tests.

#include <orpheus/audio_file_capabilities.h>
#include <orpheus/audio_file_reader.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace orpheus::tests::lossless {

struct Decoded {
  Result<AudioFileMetadata> opened;
  std::vector<float> samples; // interleaved
  std::size_t frames = 0;
};

// Opens `path` with a fresh reader and reads it to the end in `chunk_frames` pieces.
inline Decoded DecodeAll(const std::string& path, std::size_t chunk_frames = 1000) {
  Decoded decoded;
  auto reader = createAudioFileReader();
  decoded.opened = reader->open(path);
  if (!decoded.opened.isOk()) {
    return decoded;
  }
  const std::size_t channels = decoded.opened.value.num_channels;
  std::vector<float> chunk(chunk_frames * channels);
  for (;;) {
    const auto read = reader->readSamples(chunk.data(), chunk_frames);
    if (!read.isOk() || read.value == 0) {
      break;
    }
    decoded.samples.insert(decoded.samples.end(), chunk.begin(),
                           chunk.begin() + static_cast<std::ptrdiff_t>(read.value * channels));
    decoded.frames += read.value;
  }
  return decoded;
}

// Exact (tolerance 0, bit for bit) or absolute-difference comparison. Reports the first
// mismatch only, so a wrong decode of a long file does not print thousands of lines.
inline ::testing::AssertionResult SamplesMatch(const std::vector<float>& got,
                                               const std::vector<float>& want, double tolerance,
                                               std::size_t channels = 1) {
  if (got.size() != want.size()) {
    return ::testing::AssertionFailure()
           << "decoded " << got.size() / channels << " frames, expected " << want.size() / channels;
  }
  for (std::size_t i = 0; i < got.size(); ++i) {
    const bool equal =
        tolerance == 0.0
            ? std::memcmp(&got[i], &want[i], sizeof(float)) == 0
            : std::fabs(static_cast<double>(got[i]) - static_cast<double>(want[i])) <= tolerance;
    if (!equal) {
      return ::testing::AssertionFailure()
             << "first difference at frame " << i / channels << " channel " << i % channels
             << ": decoded " << got[i] << ", expected " << want[i];
    }
  }
  return ::testing::AssertionSuccess();
}

} // namespace orpheus::tests::lossless
