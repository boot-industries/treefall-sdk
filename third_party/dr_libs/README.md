<!-- SPDX-License-Identifier: MIT-0 -->
# dr_libs (vendored)

Single-file audio decoders by David Reid, used by the SDK's built-in WAV, AIFF,
FLAC and MP3 decoders.

| File | Upstream version at the pin | SHA-256 |
|---|---|---|
| `dr_wav.h` | 0.14.7 (unreleased) | `b5e762adf507b1d7ed02bc479475b5520a80522f32fa8e25701c4279e50f5969` |
| `dr_flac.h` | 0.13.5 (unreleased) | `bd569c910a7c465e481fd50af84e2871e81e2154e30ac510d98f953cc0d5a546` |
| `dr_mp3.h` | 0.7.5 (unreleased) | `bd539c0cafee96a73b6075607aa3caae375ca1eda7eeb8479b87b33b16212570` |

- Upstream: https://github.com/mackron/dr_libs
- Pin: master commit `dfbebc36e7a17a0f9511798c1bd77d96f0e74413` (2026-11-27), not a tag.
- Licence: each file offers public domain or MIT No Attribution; the SDK elects
  MIT-0 (`LICENSES/MIT-0.txt`). `NOTICE` quotes each file's licence statement.
- Modifications: none. A local change would be a `.patch` file in this directory
  with its reason, listed in `THIRD_PARTY.md`.
- The files are compiled into the SDK's static libraries through one
  implementation unit (`src/core/audio_io/decoders/dr_libs_impl.cpp`) without the
  SDK's warning flags. They are never installed.

To update: replace the three files from one upstream commit, update the table,
`THIRD_PARTY.md` and the SBOM entry, and rerun the audio-file test suites.
