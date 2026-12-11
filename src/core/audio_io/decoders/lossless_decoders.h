// SPDX-License-Identifier: MIT
#pragma once

// Registry rows for the in-SDK lossless readers (WAV and AIFF over dr_wav, FLAC
// over dr_flac) and for the containers the SDK recognises but refuses.

#include "audio_decoder.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace orpheus::audio_io {

/// RIFF/WAVE, RF64 and BW64 (WAVE_FORMAT_EXTENSIBLE included).
bool sniffWav(const uint8_t* head, size_t size) noexcept;
/// FORM/AIFF and FORM/AIFC.
bool sniffAiff(const uint8_t* head, size_t size) noexcept;
bool sniffFlac(const uint8_t* head, size_t size) noexcept;

/// Containers that are recognised and refused with NotSupported.
bool sniffRifx(const uint8_t* head, size_t size) noexcept;
bool sniffWave64(const uint8_t* head, size_t size) noexcept;
bool sniffSunAu(const uint8_t* head, size_t size) noexcept;
bool sniffCaf(const uint8_t* head, size_t size) noexcept;
bool sniffOgg(const uint8_t* head, size_t size) noexcept;

/// One decoder serves both WAV and AIFF: dr_wav reads both containers.
std::unique_ptr<IAudioDecoder> createWavAiffDecoder();
std::unique_ptr<IAudioDecoder> createFlacDecoder();

} // namespace orpheus::audio_io
