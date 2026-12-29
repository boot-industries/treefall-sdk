// SPDX-License-Identifier: MIT
#include "audio_decoder.h"
#include "lossless_decoders.h"
#include "mp3_decoder.h"

#include "aac_decoder.h"

#include <atomic>

namespace orpheus::audio_io {
namespace {

std::atomic<const AudioDecoderEntry*> g_override{nullptr};

AudioDecoderAvailability alwaysAvailable() noexcept {
  return AudioDecoderAvailability::Available;
}

constexpr AudioDecoderEntry kEntries[] = {
    // Lossless formats and refused containers first: their magic is exact, and PCM data
    // that happens to hold MPEG frame sync bytes must never be sniffed as MP3.
    {AudioFileFormat::WAV, "WAV", sniffWav, createWavAiffDecoder, alwaysAvailable},
    {AudioFileFormat::AIFF, "AIFF", sniffAiff, createWavAiffDecoder, alwaysAvailable},
    {AudioFileFormat::FLAC, "FLAC", sniffFlac, createFlacDecoder, alwaysAvailable},
    // Recognised and refused (NotSupported).
    {AudioFileFormat::WAV, "RIFX", sniffRifx, nullptr, alwaysAvailable},
    {AudioFileFormat::WAV, "Wave64", sniffWave64, nullptr, alwaysAvailable},
    {AudioFileFormat::Unknown, "Sun AU", sniffSunAu, nullptr, alwaysAvailable},
    {AudioFileFormat::Unknown, "CAF", sniffCaf, nullptr, alwaysAvailable},
    {AudioFileFormat::OGG, "Ogg", sniffOgg, nullptr, alwaysAvailable},
    // AAC-LC in MP4/M4A; raw ADTS AAC is recognised and refused (NotSupported).
    {AudioFileFormat::AAC, "AAC", sniffAacInMp4, createAacDecoder, aacDecoderAvailability},
    {AudioFileFormat::AAC, "raw ADTS AAC (only AAC in MP4 is decoded)", sniffAdtsAac, nullptr,
     alwaysAvailable},
    {AudioFileFormat::MP3, "MPEG audio", sniffMp3, createMp3Decoder, mp3Availability},
    // Sentinel that matches nothing, so the table is never empty.
    {AudioFileFormat::Unknown, "none", [](const uint8_t*, size_t) noexcept { return false; },
     nullptr, alwaysAvailable},
};

} // namespace

std::span<const AudioDecoderEntry> builtInAudioDecoders() noexcept {
  return kEntries;
}

const AudioDecoderEntry* findAudioDecoder(const uint8_t* head, size_t size) noexcept {
  const AudioDecoderEntry* test_entry = g_override.load(std::memory_order_acquire);
  if (test_entry != nullptr && test_entry->sniff(head, size)) {
    return test_entry;
  }
  for (const AudioDecoderEntry& entry : kEntries) {
    if (entry.sniff(head, size)) {
      return &entry;
    }
  }
  return nullptr;
}

void setAudioDecoderOverrideForTesting(const AudioDecoderEntry* entry) noexcept {
  g_override.store(entry, std::memory_order_release);
}

uint64_t id3v2TagsSize(AudioFileStream& stream) noexcept {
  constexpr int kMaxTags = 16;
  uint64_t offset = 0;
  for (int tag = 0; tag < kMaxTags; ++tag) {
    uint8_t header[10] = {};
    if (stream.readAt(offset, header, sizeof(header)) != sizeof(header)) {
      break;
    }
    const bool valid = header[0] == 'I' && header[1] == 'D' && header[2] == '3' &&
                       header[3] != 0xFF && header[4] != 0xFF && header[6] < 0x80 &&
                       header[7] < 0x80 && header[8] < 0x80 && header[9] < 0x80;
    if (!valid) {
      break;
    }
    uint64_t size = (static_cast<uint64_t>(header[6]) << 21) |
                    (static_cast<uint64_t>(header[7]) << 14) |
                    (static_cast<uint64_t>(header[8]) << 7) | static_cast<uint64_t>(header[9]);
    size += 10;
    if (header[3] >= 4 && (header[5] & 0x10) != 0) {
      size += 10; // footer
    }
    offset += size;
    if (offset >= stream.size()) {
      return stream.size();
    }
  }
  return offset;
}

} // namespace orpheus::audio_io

namespace orpheus {

AudioDecoderAvailability queryAudioFileDecoder(AudioFileFormat format) noexcept {
  for (const audio_io::AudioDecoderEntry& entry : audio_io::builtInAudioDecoders()) {
    if (entry.format == format && entry.create != nullptr) {
      return entry.availability();
    }
  }
  return AudioDecoderAvailability::NotBuilt;
}

} // namespace orpheus
