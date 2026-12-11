// SPDX-License-Identifier: MIT
//
// The committed audio corpus (tests/fixtures/audio) must not change by accident: every manifest
// entry materialises from its base64 file to bytes whose SHA-256 equals the manifest, and every
// base64 file has an entry. No decoder is involved; reader suites assert what is inside.

#include "../support/audio_fixtures.hpp"
#include "../support/unique_temp_dir.hpp"

#include "orpheus/media_integrity.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace orpheus::tests::support;

bool IsLowerHex64(const std::string& text) {
  return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

TEST(AudioFixtureManifestTest, EveryEntryMaterialisesToTheRecordedHash) {
  const auto& manifest = AudioFixtureManifest();
  ASSERT_FALSE(manifest.empty());
  UniqueTempDir dir("audio-fixture-manifest");
  for (const AudioFixtureEntry& entry : manifest) {
    SCOPED_TRACE(entry.name);
    ASSERT_TRUE(IsLowerHex64(entry.sha256)) << "manifest hash must be 64 lowercase hex characters";
    const std::filesystem::path path = MaterializeAudioFixture(entry.name, dir.path());
    ASSERT_TRUE(std::filesystem::exists(path));
    const orpheus::FileHashResult hash = orpheus::sha256File(path.string());
    ASSERT_TRUE(hash.isOK()) << hash.message;
    EXPECT_EQ(hash.digestHex, entry.sha256);
    EXPECT_EQ(hash.bytesRead, std::filesystem::file_size(path));
    if (entry.file_bytes != 0) {
      EXPECT_EQ(hash.bytesRead, entry.file_bytes);
    }
  }
}

TEST(AudioFixtureManifestTest, EveryBase64FileHasAnEntryAndNamesAreUnique) {
  std::set<std::string> listed;
  for (const AudioFixtureEntry& entry : AudioFixtureManifest()) {
    EXPECT_TRUE(listed.insert(entry.name).second) << "duplicate manifest entry " << entry.name;
  }
  std::set<std::string> on_disk;
  for (const auto& item : std::filesystem::directory_iterator(AudioFixtureDirectory())) {
    const std::string file = item.path().filename().string();
    if (file == "MANIFEST.json") {
      continue;
    }
    ASSERT_EQ(item.path().extension().string(), ".b64")
        << file << ": only base64 text (and MANIFEST.json) may be committed here";
    on_disk.insert(file.substr(0, file.size() - 4));
  }
  EXPECT_EQ(on_disk, listed) << "every .b64 needs a manifest entry and every entry a .b64";
}

TEST(AudioFixtureManifestTest, EntriesRecordTheirSourceAndEncoder) {
  for (const AudioFixtureEntry& entry : AudioFixtureManifest()) {
    SCOPED_TRACE(entry.name);
    EXPECT_FALSE(entry.source_generator.empty());
    EXPECT_FALSE(entry.encoder_name.empty());
    EXPECT_FALSE(entry.encoder_version.empty());
    EXPECT_FALSE(entry.encoder_command.empty());
    EXPECT_GT(entry.sample_rate, 0u);
    EXPECT_GT(entry.channels, 0);
    EXPECT_GT(entry.frames, 0u);
    if (entry.source_generator == "tonal_test_signal") {
      EXPECT_GT(entry.marker_frame, 2048) << "the burst marker must be well past the first block";
      EXPECT_LT(static_cast<std::uint64_t>(entry.marker_frame), entry.frames);
    } else {
      EXPECT_EQ(entry.source_generator, "integer_pattern");
      EXPECT_EQ(entry.marker_frame, -1);
      EXPECT_TRUE(entry.bits_per_sample == 16 || entry.bits_per_sample == 24);
    }
  }
}

} // namespace
