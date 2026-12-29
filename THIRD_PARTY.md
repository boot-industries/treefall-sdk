<!-- SPDX-License-Identifier: MIT -->
# Third-Party Components

## Vendored source

| Component | Upstream | Version | Licence | Copyright | Directory | Modified | Installed |
|---|---|---|---|---|---|---|---|
| dr_wav, dr_flac, dr_mp3 (dr_mp3 is based on minimp3, CC0 1.0) | https://github.com/mackron/dr_libs | master commit `dfbebc36e7a17a0f9511798c1bd77d96f0e74413` (dr_wav 0.14.7, dr_flac 0.13.5, dr_mp3 0.7.5, all unreleased at the pin) | MIT-0, elected from "public domain or MIT-0" | 2023 David Reid | `third_party/dr_libs/` | No | No (compiled into the static libraries; headers not installed) |

`third_party/dr_libs/NOTICE` quotes each file's licence statement. A binary
distribution that wants one notice file can ship that file.

## Integrator-supplied

The REAPER adapter builds against the Cockos REAPER C/C++ extension mini-SDK
(`LicenseRef-Cockos-REAPER`), which integrators supply themselves; see
`adapters/reaper/NOTICE`.

## Build-time and system dependencies

None of these is in this repository or in the release packages.

| Component | Used for | Licence |
|---|---|---|
| GoogleTest 1.14.0 | Tests; downloaded by CMake when tests are enabled | BSD-3-Clause |
| OpenSSL (`Crypto`) | SHA-256 on Linux; the system library | Apache-2.0 (3.x) |
| JUCE 8.0.4 | The optional demo host, off by default; downloaded by CMake | AGPL-3.0 or a commercial JUCE licence; whoever builds or distributes the demo host must comply |

## Operating-system components

AAC decoding uses the operating system's decoder (AudioToolbox on macOS, Media
Foundation on Windows). Those components are part of the operating system and
are not redistributed.
