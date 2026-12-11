// SPDX-License-Identifier: MIT
#pragma once

#include "utf8_path.hpp"

// Access to the committed audio fixtures under tests/fixtures/audio/.
//
// Binary fixtures are committed as base64 text (<name>.b64) and a MANIFEST.json that records,
// per fixture, where it came from. A test decodes a fixture into its own UniqueTempDir:
//
//   UniqueTempDir dir("my-test");
//   auto path = MaterializeAudioFixture("flac_16bit_mono_44100.flac", dir.path());
//   const AudioFixtureEntry& facts = FindAudioFixture("flac_16bit_mono_44100.flac");
//
// The directory comes from the compile definition ORPHEUS_AUDIO_FIXTURES_DIR (set in CMake for
// the targets that include this header), unless $TREEFALL_AUDIO_FIXTURES_DIR is set.

#ifndef ORPHEUS_AUDIO_FIXTURES_DIR
#error                                                                                             \
    "ORPHEUS_AUDIO_FIXTURES_DIR must name tests/fixtures/audio (set it with target_compile_definitions)"
#endif

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace orpheus::tests::support {

inline std::vector<std::uint8_t> ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    throw std::runtime_error("Unable to open for reading: " + Utf8Path(path));
  }
  return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(file)),
                                   std::istreambuf_iterator<char>());
}

inline void WriteFileBytes(const std::filesystem::path& path,
                           const std::vector<std::uint8_t>& bytes) {
  std::ofstream file(path, std::ios::binary);
  if (!file) {
    throw std::runtime_error("Unable to open for writing: " + Utf8Path(path));
  }
  file.write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
  file.close();
  if (!file) {
    throw std::runtime_error("Unable to write: " + Utf8Path(path));
  }
}

// Standard-alphabet base64; whitespace (the committed files are line-wrapped) is ignored.
inline std::vector<std::uint8_t> DecodeBase64(const std::string& text) {
  std::vector<std::uint8_t> out;
  out.reserve(text.size() / 4 * 3);
  std::uint32_t accumulator = 0;
  int bits = 0;
  for (const char c : text) {
    std::uint32_t value = 0;
    if (c >= 'A' && c <= 'Z') {
      value = static_cast<std::uint32_t>(c - 'A');
    } else if (c >= 'a' && c <= 'z') {
      value = static_cast<std::uint32_t>(c - 'a') + 26u;
    } else if (c >= '0' && c <= '9') {
      value = static_cast<std::uint32_t>(c - '0') + 52u;
    } else if (c == '+') {
      value = 62;
    } else if (c == '/') {
      value = 63;
    } else if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') {
      continue;
    } else {
      throw std::runtime_error("Invalid base64 character in fixture");
    }
    accumulator = (accumulator << 6) | value;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xffu));
    }
  }
  return out;
}

// $TREEFALL_AUDIO_FIXTURES_DIR, when set and non-empty, replaces the compiled-in directory so a
// test executable copied away from the source tree (an acceptance kit) finds its fixtures.
inline std::filesystem::path AudioFixtureDirectory() {
  if (const char* override_dir = std::getenv("TREEFALL_AUDIO_FIXTURES_DIR")) {
    if (*override_dir != '\0') {
      return std::filesystem::path(override_dir);
    }
  }
  return std::filesystem::path(ORPHEUS_AUDIO_FIXTURES_DIR);
}

// Decode <fixture dir>/<name>.b64 into <dir>/<name> and return that path. `name` is the file
// name recorded in the manifest (with its extension) and must not contain a directory part.
inline std::filesystem::path MaterializeAudioFixture(const std::string& name,
                                                     const std::filesystem::path& dir) {
  if (name.empty() || name.find_first_of("/\\") != std::string::npos) {
    throw std::invalid_argument("Fixture name must be a bare file name: " + name);
  }
  const std::filesystem::path source = AudioFixtureDirectory() / (name + ".b64");
  std::ifstream file(source, std::ios::binary);
  if (!file) {
    throw std::runtime_error("Unable to open fixture: " + Utf8Path(source));
  }
  const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  const std::filesystem::path target = dir / name;
  WriteFileBytes(target, DecodeBase64(text));
  return target;
}

// One manifest record. `source_*`, `encoder_*` and the other strings are free text; frames is
// the frame count of the source signal the fixture was encoded from (what a correct decoder
// reports as the duration), not necessarily what a raw decode returns.
struct AudioFixtureEntry {
  std::string
      name; // file name, e.g. "flac_16bit_mono_44100.flac"; the committed file is <name>.b64
  std::string format;            // flac, mp3, m4a, adts or mp2
  std::string source_generator;  // integer_pattern or tonal_test_signal
  std::string source_parameters; // generator parameters not in the fields below
  std::string source_wav;        // the PCM file handed to the encoder
  std::string encoder_name;
  std::string encoder_version;
  std::string encoder_command;
  std::string sha256; // of the decoded binary, 64 lowercase hex characters
  std::string tags;   // metadata present, comma separated (tags, FLAC blocks or MP4 boxes)
  std::string notes;
  std::string reference_decoder; // tool that decoded it to confirm the frame count
  std::uint32_t sample_rate = 0;
  std::uint16_t channels = 0;
  std::uint16_t bits_per_sample = 0; // 16 or 24 for FLAC and ALAC; 0 for lossy
  std::uint64_t frames = 0;
  std::int64_t marker_frame = -1; // first frame of the tone burst; -1 for integer-pattern sources
  std::int64_t reference_decoded_frames = -1; // what the reference decoder returned; -1 unknown
  std::uint64_t file_bytes = 0;
  bool has_itunsmpb = false;                 // M4A: an iTunSMPB item is present
  bool has_edit_list = false;                // M4A: an edts/elst box is present
  std::map<std::string, std::string> fields; // every field, as text
};

namespace audio_fixtures_detail {

using FlatObject = std::map<std::string, std::string>;

class ManifestParser {
public:
  explicit ManifestParser(const std::string& text) : text_(text) {}

  // Parses {"...": scalar, ..., "fixtures": [ {flat object}, ... ]}. Scalars are strings,
  // numbers, true, false or null; nothing else nests.
  std::vector<FlatObject> ParseFixtures() {
    std::vector<FlatObject> fixtures;
    Expect('{');
    bool first = true;
    while (true) {
      SkipSpace();
      if (Peek() == '}') {
        ++pos_;
        break;
      }
      if (!first) {
        Expect(',');
      }
      first = false;
      const std::string key = ParseString();
      Expect(':');
      SkipSpace();
      if (Peek() == '[') {
        if (key != "fixtures") {
          Fail("unexpected array");
        }
        ParseObjectArray(fixtures);
      } else {
        (void)ParseScalar();
      }
    }
    return fixtures;
  }

private:
  [[noreturn]] void Fail(const std::string& what) const {
    throw std::runtime_error("MANIFEST.json: " + what + " at offset " + std::to_string(pos_));
  }

  void SkipSpace() {
    while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\n' ||
                                   text_[pos_] == '\r' || text_[pos_] == '\t')) {
      ++pos_;
    }
  }

  char Peek() const {
    return pos_ < text_.size() ? text_[pos_] : '\0';
  }

  void Expect(char c) {
    SkipSpace();
    if (Peek() != c) {
      Fail(std::string("expected '") + c + "'");
    }
    ++pos_;
  }

  static void AppendUtf8(std::string& out, std::uint32_t code) {
    if (code < 0x80u) {
      out.push_back(static_cast<char>(code));
    } else if (code < 0x800u) {
      out.push_back(static_cast<char>(0xc0u | (code >> 6)));
      out.push_back(static_cast<char>(0x80u | (code & 0x3fu)));
    } else {
      out.push_back(static_cast<char>(0xe0u | (code >> 12)));
      out.push_back(static_cast<char>(0x80u | ((code >> 6) & 0x3fu)));
      out.push_back(static_cast<char>(0x80u | (code & 0x3fu)));
    }
  }

  std::string ParseString() {
    Expect('"');
    std::string out;
    while (true) {
      if (pos_ >= text_.size()) {
        Fail("unterminated string");
      }
      const char c = text_[pos_++];
      if (c == '"') {
        return out;
      }
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (pos_ >= text_.size()) {
        Fail("unterminated escape");
      }
      const char escape = text_[pos_++];
      switch (escape) {
      case 'n':
        out.push_back('\n');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 'b':
        out.push_back('\b');
        break;
      case 'f':
        out.push_back('\f');
        break;
      case 'u': {
        if (pos_ + 4 > text_.size()) {
          Fail("short \\u escape");
        }
        const std::uint32_t code =
            static_cast<std::uint32_t>(std::strtoul(text_.substr(pos_, 4).c_str(), nullptr, 16));
        pos_ += 4;
        AppendUtf8(out, code);
        break;
      }
      default: // \" \\ \/
        out.push_back(escape);
        break;
      }
    }
  }

  // A string value (unescaped) or the literal text of a number, true, false or null.
  std::string ParseScalar() {
    SkipSpace();
    if (Peek() == '"') {
      return ParseString();
    }
    const std::size_t begin = pos_;
    while (pos_ < text_.size() && text_[pos_] != ',' && text_[pos_] != '}' && text_[pos_] != ']' &&
           text_[pos_] != ' ' && text_[pos_] != '\n' && text_[pos_] != '\r' &&
           text_[pos_] != '\t') {
      ++pos_;
    }
    if (pos_ == begin) {
      Fail("expected a value");
    }
    return text_.substr(begin, pos_ - begin);
  }

  FlatObject ParseObject() {
    FlatObject object;
    Expect('{');
    bool first = true;
    while (true) {
      SkipSpace();
      if (Peek() == '}') {
        ++pos_;
        return object;
      }
      if (!first) {
        Expect(',');
      }
      first = false;
      const std::string key = ParseString();
      Expect(':');
      object[key] = ParseScalar();
    }
  }

  void ParseObjectArray(std::vector<FlatObject>& out) {
    Expect('[');
    bool first = true;
    while (true) {
      SkipSpace();
      if (Peek() == ']') {
        ++pos_;
        return;
      }
      if (!first) {
        Expect(',');
      }
      first = false;
      out.push_back(ParseObject());
    }
  }

  const std::string& text_;
  std::size_t pos_ = 0;
};

inline const std::string& Field(const FlatObject& object, const std::string& key,
                                const std::string& entry) {
  const auto it = object.find(key);
  if (it == object.end()) {
    throw std::runtime_error("MANIFEST.json: entry '" + entry + "' has no field '" + key + "'");
  }
  return it->second;
}

inline std::string OptionalField(const FlatObject& object, const std::string& key) {
  const auto it = object.find(key);
  return it == object.end() ? std::string() : it->second;
}

inline std::int64_t Number(const FlatObject& object, const std::string& key,
                           const std::string& entry, bool required) {
  const auto it = object.find(key);
  if (it == object.end() || it->second == "null") {
    if (required) {
      throw std::runtime_error("MANIFEST.json: entry '" + entry + "' has no field '" + key + "'");
    }
    return -1;
  }
  char* end = nullptr;
  const long long value = std::strtoll(it->second.c_str(), &end, 10);
  if (end == it->second.c_str() || *end != '\0') {
    throw std::runtime_error("MANIFEST.json: field '" + key + "' of '" + entry +
                             "' is not an integer");
  }
  return static_cast<std::int64_t>(value);
}

} // namespace audio_fixtures_detail

// Parse MANIFEST.json text.
inline std::vector<AudioFixtureEntry> ParseAudioFixtureManifest(const std::string& text) {
  using namespace audio_fixtures_detail;
  std::vector<AudioFixtureEntry> entries;
  for (const FlatObject& object : ManifestParser(text).ParseFixtures()) {
    AudioFixtureEntry entry;
    entry.fields = object;
    entry.name = Field(object, "name", "?");
    entry.format = Field(object, "format", entry.name);
    entry.source_generator = Field(object, "source_generator", entry.name);
    entry.source_parameters = Field(object, "source_parameters", entry.name);
    entry.source_wav = OptionalField(object, "source_wav");
    entry.encoder_name = Field(object, "encoder_name", entry.name);
    entry.encoder_version = Field(object, "encoder_version", entry.name);
    entry.encoder_command = Field(object, "encoder_command", entry.name);
    entry.sha256 = Field(object, "sha256", entry.name);
    entry.tags = OptionalField(object, "tags");
    entry.notes = OptionalField(object, "notes");
    entry.reference_decoder = OptionalField(object, "reference_decoder");
    entry.sample_rate = static_cast<std::uint32_t>(Number(object, "sample_rate", entry.name, true));
    entry.channels = static_cast<std::uint16_t>(Number(object, "channels", entry.name, true));
    const std::int64_t bits = Number(object, "bits_per_sample", entry.name, false);
    entry.bits_per_sample = bits < 0 ? std::uint16_t{0} : static_cast<std::uint16_t>(bits);
    entry.frames = static_cast<std::uint64_t>(Number(object, "frames", entry.name, true));
    entry.marker_frame = Number(object, "marker_frame", entry.name, false);
    entry.reference_decoded_frames = Number(object, "reference_decoded_frames", entry.name, false);
    const std::int64_t bytes = Number(object, "file_bytes", entry.name, false);
    entry.file_bytes = bytes < 0 ? 0u : static_cast<std::uint64_t>(bytes);
    entry.has_itunsmpb = OptionalField(object, "has_itunsmpb") == "true";
    entry.has_edit_list = OptionalField(object, "has_edit_list") == "true";
    entries.push_back(std::move(entry));
  }
  return entries;
}

// The committed manifest, parsed once.
inline const std::vector<AudioFixtureEntry>& AudioFixtureManifest() {
  static const std::vector<AudioFixtureEntry> manifest = [] {
    std::ifstream file(AudioFixtureDirectory() / "MANIFEST.json", std::ios::binary);
    if (!file) {
      throw std::runtime_error("Unable to open MANIFEST.json in " +
                               Utf8Path(AudioFixtureDirectory()));
    }
    const std::string text((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    return ParseAudioFixtureManifest(text);
  }();
  return manifest;
}

// The manifest entry for `name`; throws if there is none.
inline const AudioFixtureEntry& FindAudioFixture(const std::string& name) {
  for (const AudioFixtureEntry& entry : AudioFixtureManifest()) {
    if (entry.name == name) {
      return entry;
    }
  }
  throw std::runtime_error("No audio fixture named " + name);
}

} // namespace orpheus::tests::support
