<!-- SPDX-License-Identifier: MIT -->

# Treefall SDK decode acceptance

Three decoder behaviours are accepted by hand, on real files, in a real host, before a
release ships. The SDK keeps the behaviour described here; this document gives the tool,
the media and the procedure that let a person confirm it and judge whether to ship it.

| # | Behaviour | Procedure |
| --- | --- | --- |
| 1 | An MP3 without a LAME/Info gapless tag is not trimmed: it decodes 1105 frames late | [Procedure 1](#procedure-1-mp3-without-a-gapless-tag) |
| 2 | An AAC file that uses perceptual noise substitution (PNS) does not seek bit-identically | [Procedure 2](#procedure-2-aac-seek-on-pns-files) |
| 3 | AAC decode on Windows is proven on Windows Server CI and under a compatibility layer, not on a desktop PC | [Procedure 3](#procedure-3-aac-on-a-real-windows-pc) |

A fourth stated limit needs no procedure: the MP3 reader skips ID3v2 tags of any size, then
accepts at most 32 KiB of other leading junk before the first frame.

## The tool

`orpheus_decode_acceptance` is built with the other tools, never installed and not a test.
It uses only the public reader, writer and capability headers.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target orpheus_decode_acceptance
build/tools/orpheus_decode_acceptance --help
```

```text
orpheus_decode_acceptance [options] FILE_OR_DIR...
  --out DIR           write <stem>.sdk.wav (and <stem>.seeks.wav with --seek-test)
  --reference REF     decode REF as well; report each input's lag and length difference
  --seek-test         compare a sequential decode with block reads after a real reposition
  --block-frames N    block length for --seek-test (default: half a second)
  --results FILE      append every printed JSON line to FILE
```

A directory argument stands for every audio file below it. On Windows, arguments are taken as
UTF-16 and converted to UTF-8, the encoding the reader takes. Output is JSON lines, ASCII
only: a `header` record (platform, OS version, per-format decoder availability), one `file`
record per input and a final `summary`. The exit status is 0 when every file decoded or its
decoder is `UnavailableOnThisSystem` (reported as `"status":"unavailable"`), 1 on any failure
and 2 on a usage error.

Each `file` record carries the reader's metadata (`format`, `codec`, `sample_rate`,
`channels`, `duration_samples`, `leading_trim_frames`, `trailing_trim_frames`,
`gapless_info_present`, `is_lossy`, `bit_rate_bps`), `decoder` (availability for that
format), `open_error` and `status`. The measurements add:

- `--reference` adds a `reference` object. `lag_frames` is the peak of the normalised
  cross-correlation of the two files' mono mixdowns over +/-4096 frames; positive means the file
  is late against the reference. `length_diff_frames` is the file's decoded length minus the
  reference's.
- `--seek-test` adds a `seek_test` object. The file is decoded in sequence, then block by block,
  and every block is fetched after a real reposition: a seek far away, a short read, then a seek
  to the block start. The object reports `max_abs_diff`, `differing_blocks` (and how many exceed
  -60 dBFS), `snr_db`, the largest step at the block joins in the seek-decoded signal and in the
  sequential one (`max_join_step_seek`, `max_join_step_sequential`, `max_join_step_excess`),
  and `bit_identical`. Seeking to the current position between sequential blocks is measured
  separately (`current_position_seek_max_abs_diff`; 0 means sequential refills are seamless).
  `ending_at_*` is a spot check of `readSamplesEndingAt`, which must also leave the read
  position unchanged.
- `--out` writes the sequential decode as `<stem>.sdk.wav` (Float32) and, with `--seek-test`,
  the stitched seek-decoded signal as `<stem>.seeks.wav`, for listening.

## The media

`tools/make_decode_acceptance_media.py` writes the test media from deterministic synthetic
sources with the developer encoders (`lame`, `ffmpeg`, and `afconvert` on macOS). It needs
Python with NumPy, and it commits nothing:

```sh
python3 tools/make_decode_acceptance_media.py --out decode-acceptance-media
```

| Folder | Contents |
| --- | --- |
| `untagged_mp3/` | `click_source.wav` (a click at frame 0, at every whole second and 50 ms before the end, over a chord loop) and MP3 twins: LAME CBR 128 and VBR V2 with their tag, LAME `-t` and ffmpeg `-write_xing 0` without one |
| `aac_seek/` | `noise_source.wav` (pink-noise bursts, cymbal-like noise, tones) and AAC twins: ffmpeg `aac` with PNS (its default [1]), ffmpeg with `-aac_pns 0`, `afconvert` m4af and mp4f |
| `corpus/` | ten-second WAV, AIFF, FLAC, MP3 and AAC files for the Windows run |
| `MANIFEST.json` | tool versions, the exact commands, the expected measurement per file, SHA-256 sums |

All sources are 44.1 kHz stereo and 20 s unless the name says otherwise.

## Procedure 1: MP3 without a gapless tag

**Behaviour.** A LAME or Xing/Info tag records the encoder delay and padding, and the SDK
trims them (`gapless_info_present: true`). Without a tag the SDK trims nothing: the file decodes
the encoder delay plus the decoder delay late. For LAME defaults that is 576 + 528 + 1 = 1105
frames [2], 25.06 ms at 44.1 kHz, and the decoded length is a whole number of 1152-frame
frames, longer than the source.

**Tool run.**

```sh
orpheus_decode_acceptance --reference decode-acceptance-media/untagged_mp3/click_source.wav \
  --results results.jsonl decode-acceptance-media/untagged_mp3
```

| File | `gapless_info_present` | `lag_frames` | `length_diff_frames` |
| --- | --- | --- | --- |
| `click_lame_cbr128_tagged.mp3`, `click_lame_vbr_v2_tagged.mp3` | true | 0 | 0 |
| `click_lame_cbr128_notag.mp3`, `click_ffmpeg_notag.mp3` | false | 1105 | > 0 |

**Listening check, in a host.** Load `click_source.wav` and one MP3 twin as two clips and
trigger them together. With a tagged twin you hear one click per second. With an untagged twin
you hear a double click, 25 ms apart, every second. Repeat for all four twins.

**Pass.** Every tool number matches the table exactly and every twin sounds as described. Any
other lag is a failure. Whether to ship with the untagged behaviour is then the release
owner's decision. Record the tool's JSON lines, the host and its version, what each twin sounded
like, and whether the host applied any compensation of its own.

## Procedure 2: AAC seek on PNS files

**Behaviour.** The operating-system AAC decoder generates the noise of PNS bands from internal
state that the SDK cannot restore, so after a real jump the noise bands differ from an
uninterrupted decode. Length and alignment are exact, and a file without PNS seeks
bit-identically. Seeking to the current position does nothing, so sequential page refills are
seamless; only real jumps (a cue, a loop restart in a streaming source, a scrub) re-decode.
PNS replaces noise-like high-frequency bands by noise generated in the decoder [1].

**Tool run.**

```sh
orpheus_decode_acceptance --seek-test --reference decode-acceptance-media/aac_seek/noise_source.wav \
  --out out --results results.jsonl decode-acceptance-media/aac_seek
```

| File | `seek_test.bit_identical` | other `seek_test` and `reference` fields |
| --- | --- | --- |
| `noise_ffmpeg_aac_nopns.m4a`, `noise_afconvert_m4af.m4a`, `noise_afconvert_mp4f.mp4` | true | `max_abs_diff` 0 |
| `noise_ffmpeg_aac_pns.m4a` | false | `differing_blocks` > 0; record `max_abs_diff`, `snr_db` and `max_join_step_excess` |
| every AAC file | | `reference.lag_frames` 0; `current_position_seek_max_abs_diff` 0; `seek_position_errors` 0; `ending_at_position_errors` 0 |

**Listening check.** On headphones, play `noise_ffmpeg_aac_pns.sdk.wav` and
`noise_ffmpeg_aac_pns.seeks.wav` one after the other. The second is stitched from
half-second blocks that each followed a real jump. Listen at the joins (every 0.5 s) for clicks and
for a change in the character of the noise. Then, in a host, load `noise_ffmpeg_aac_pns.m4a` and its
`nopns` twin and trigger cues and loop restarts repeatedly, switching between the two.

**Pass.** The three files without PNS are bit-identical, the checks in the last table row hold
for every AAC file, and the PNS file differs only in the character of its noise, with no click at
a join and no shift in timing. Record the tool's JSON lines, the host and its version, and your listening
notes for the PNS file against the `nopns` twin.

## Procedure 3: AAC on a real Windows PC

**Behaviour.** AAC decodes through the Media Foundation AAC decoder [3]. Its behaviour has been
proven on the Windows Server 2022 CI image, which carries the decoder, and under a compatibility
layer, not on a desktop edition. On Windows Server, Media Foundation is an optional feature
(`Server-Media-Foundation`) [4], so the AAC tests skip on a server image without it; N editions
of Windows omit the media technologies until the Media Feature Pack is installed [5]. Until
this procedure passes on a Windows 10 or 11 desktop PC, Windows AAC stays below the supported
tier.

**Run.** The kit is a folder assembled for the release: the Windows executables (built Release
with the C runtime linked statically), `fixtures\` (a copy of `tests/fixtures/audio`),
`media\` (the folder above) and `run-acceptance.cmd`. On a Windows 10 or 11 desktop PC, copy it
to a local disk, open it and run
`run-acceptance.cmd` (a double click is enough; it needs no installation and no Visual C++
runtime). It runs the decoder test executables (`audio_file_aac_test`, `audio_file_mp3_test`,
`audio_file_lossless_test`, `audio_file_path_test`, `audio_decoder_seam_test`,
`audio_file_writer_test`) with `TREEFALL_AUDIO_FIXTURES_DIR` pointing at the kit's `fixtures`
folder, then `orpheus_decode_acceptance --seek-test` over the media, and writes `results\`:

| File | Contents |
| --- | --- |
| `system.txt` | `ver`, the `systeminfo` OS lines, whether `mfplat.dll` exists |
| `<test>.xml`, `<test>.log`, `exitcodes.txt` | GoogleTest results and exit codes |
| `decode.jsonl`, `decode-*.out`, `decode-*.err` | the tool's JSON lines (its `header` names the Windows build and edition) |
| `wav\` | `.sdk.wav` and `.seeks.wav` of the `aac_seek` files, decoded on Windows |

The script also writes `results.zip` when the system has `tar`. Send back `results.zip`
(or a zip of `results\`).

**Pass.** All six test executables exit 0 and every `file` record in `decode.jsonl` has
`"status":"ok"`. Against the macOS run of the same media, each AAC file reports the same
`duration_samples`, `leading_trim_frames` and `trailing_trim_frames`; `reference.lag_frames` is 0;
the non-PNS twins are `bit_identical`. Record the Windows version and build, the edition, and
the numbers of the PNS file.

**Windows Server, N and KN editions.** Where Media Foundation or its AAC decoder is missing, the
correct outcome is different: the tool reports the AAC files with `"decoder":"UnavailableOnThisSystem"`
and `"status":"unavailable"`, exits 0, and the AAC tests skip. That confirms the fallback; it
does not count as AAC acceptance, which needs a PC where the decoder is `Available`.

## References

[1] FFmpeg Developers, "FFmpeg Codecs Documentation: aac, `aac_pns`." [Online]. Accessed: Dec. 11, 2026. Available:
<https://ffmpeg.org/ffmpeg-codecs.html#aac>

[2] LAME Project, "libmp3lame/encoder.h: ENCDELAY, DECDELAY" (total encode and decode delay is
ENCDELAY + 528 + 1; ENCDELAY is 576), and "LAME technical FAQ, section 2." [Online]. Available:
<https://svn.code.sf.net/p/lame/svn/trunk/lame/libmp3lame/encoder.h> and
<https://lame.sourceforge.io/tech-FAQ.txt>

[3] Microsoft, "AAC Decoder (Media Foundation)." [Online]. Available:
<https://learn.microsoft.com/en-us/windows/win32/medfound/aac-decoder>

[4] Microsoft, "Desktop Experience Overview" (Media Foundation on Windows Server is installed
as a separate feature). [Online]. Available:
<https://learn.microsoft.com/en-us/previous-versions/windows/it-pro/windows-server-2012-r2-and-2012/dn609826(v=ws.11)>

[5] Microsoft, "Media Feature Pack list for Windows N editions." [Online]. Available:
<https://support.microsoft.com/en-us/topic/media-feature-pack-list-for-windows-n-editions-c1c6fffa-d052-8338-7a79-a4bb980a700a>
