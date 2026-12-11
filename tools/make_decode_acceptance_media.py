#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Write the media folder for the manual decode acceptance (docs/DECODE_ACCEPTANCE.md).

A developer tool, like make_audio_fixtures.py: it runs the reference encoders (lame, ffmpeg and,
on macOS, afconvert) over deterministic synthetic sources and writes nothing into the repository.
Neither the script nor the media are part of CI or of any shipped artifact.

    tools/make_decode_acceptance_media.py [--out DIR]

Folder layout (44.1 kHz stereo, 20 s, unless the name says otherwise):
  untagged_mp3/   click-track source WAV and MP3 twins with and without a LAME/Info tag
  aac_seek/       noise-rich source WAV and AAC twins with and without perceptual noise
                  substitution (PNS)
  corpus/         ten-second files in every supported format, for the Windows decoder run
  MANIFEST.json   tool versions, the exact commands, the expected measurements, SHA-256 sums

Requires: python3 with numpy, lame, ffmpeg; afconvert (macOS) for the Apple AAC twins.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

RATE = 44100
SECONDS = 20
CORPUS_SECONDS = 10


# ---------------------------------------------------------------------------------------------
# Deterministic sources
# ---------------------------------------------------------------------------------------------

def rng(seed: int) -> np.random.Generator:
    return np.random.Generator(np.random.PCG64(seed))


def pink_noise(generator: np.random.Generator, frames: int) -> np.ndarray:
    """White noise shaped to a 1/f power spectrum, unit RMS."""
    spectrum = np.fft.rfft(generator.standard_normal(frames))
    freqs = np.fft.rfftfreq(frames)
    freqs[0] = freqs[1]
    noise = np.fft.irfft(spectrum / np.sqrt(freqs), frames)
    return noise / np.sqrt(np.mean(noise ** 2))


def highpassed_noise(generator: np.random.Generator, frames: int, low_hz: float) -> np.ndarray:
    """White noise with everything below `low_hz` removed, unit RMS."""
    spectrum = np.fft.rfft(generator.standard_normal(frames))
    freqs = np.fft.rfftfreq(frames, 1.0 / RATE)
    spectrum[freqs < low_hz] = 0.0
    noise = np.fft.irfft(spectrum, frames)
    return noise / np.sqrt(np.mean(noise ** 2))


def write_wav16(path: Path, stereo: np.ndarray) -> None:
    """16-bit PCM WAV from a (frames, channels) float array in [-1, 1]."""
    pcm = np.round(np.clip(stereo, -1.0, 1.0) * 32767.0).astype("<i2")
    frames, channels = pcm.shape
    data = pcm.tobytes()
    header = b"RIFF" + (36 + len(data)).to_bytes(4, "little") + b"WAVEfmt "
    header += (16).to_bytes(4, "little") + (1).to_bytes(2, "little") + channels.to_bytes(2, "little")
    header += RATE.to_bytes(4, "little") + (RATE * channels * 2).to_bytes(4, "little")
    header += (channels * 2).to_bytes(2, "little") + (16).to_bytes(2, "little")
    header += b"data" + len(data).to_bytes(4, "little")
    path.write_bytes(header + data)


def music_bed(frames: int, seed: int) -> np.ndarray:
    """A chord loop (Am F C G, two seconds each at 120 bpm), a bass line and hi-hat noise."""
    t = np.arange(frames) / RATE
    bed = np.zeros((frames, 2))
    chords = np.array([(220.0, 261.63, 329.63), (174.61, 220.0, 261.63),
                       (261.63, 329.63, 392.0), (196.0, 246.94, 293.66)])
    chord_index = (t // 2.0).astype(int) % len(chords)
    for voice in range(3):
        freq = chords[chord_index, voice]
        phase = 2 * np.pi * np.cumsum(freq) / RATE
        # Slow tremolo, a different phase per channel so the field is not mono.
        for channel, shift in enumerate((0.0, 1.3)):
            tremolo = 0.75 + 0.25 * np.sin(2 * np.pi * 0.4 * t + shift + voice)
            tone = np.sin(phase) + 0.4 * np.sin(2 * phase) + 0.15 * np.sin(3 * phase)
            bed[:, channel] += 0.05 * tremolo * tone
    beat = (t % 0.5)
    bass_freq = chords[chord_index, 0] / 2
    bass = np.sin(2 * np.pi * np.cumsum(bass_freq) / RATE) * np.exp(-beat / 0.18)
    bed += 0.12 * bass[:, None]
    hat = highpassed_noise(rng(seed), frames, 7000.0)
    hat_env = np.exp(-((t + 0.25) % 0.5) / 0.015)
    bed += 0.03 * (hat * hat_env)[:, None]
    return bed


def click_track_source(seconds: int) -> np.ndarray:
    """Music-like bed with a sharp click at every whole second, one at frame 0 and one 50 ms
    before the end, so leading and trailing alignment are both audible and measurable."""
    frames = seconds * RATE
    out = music_bed(frames, seed=1)
    positions = [s * RATE for s in range(seconds)] + [frames - RATE // 20]
    burst = np.arange(int(0.004 * RATE)) / RATE
    click = 0.55 * np.sin(2 * np.pi * 2500.0 * burst) * np.exp(-burst / 0.0008)
    click[0] += 0.4  # a single-sample impulse makes the onset exact
    for position in positions:
        end = min(frames, position + len(click))
        out[position:end, :] += click[:end - position, None]
    return out / max(1.0, np.max(np.abs(out)) / 0.9)


def noise_rich_source(seconds: int) -> np.ndarray:
    """Pink-noise bursts, cymbal-like noise and tones over a quiet pink-noise floor: bands
    that an AAC encoder with perceptual noise substitution replaces by generated noise."""
    frames = seconds * RATE
    t = np.arange(frames) / RATE
    out = np.zeros((frames, 2))
    for channel in range(2):
        out[:, channel] += 0.02 * pink_noise(rng(10 + channel), frames)  # floor, about -34 dB
    third = frames // 3
    # 0-1/3: pink-noise bursts, 300 ms on and 300 ms off, independent per channel.
    burst_gate = ((t % 0.6) < 0.3) & (np.arange(frames) < third)
    for channel in range(2):
        out[:, channel] += 0.22 * pink_noise(rng(20 + channel), frames) * burst_gate
    # 1/3-2/3: cymbal-like hits (noise above 5 kHz, 1.2 s decay) every 2 s, over a soft pad.
    middle = (np.arange(frames) >= third) & (np.arange(frames) < 2 * third)
    hit_env = np.exp(-(t % 2.0) / 0.5) * middle
    for channel in range(2):
        out[:, channel] += 0.3 * highpassed_noise(rng(30 + channel), frames, 5000.0) * hit_env
    out += 0.06 * (np.sin(2 * np.pi * 220.0 * t) + np.sin(2 * np.pi * 330.0 * t))[:, None] * \
        middle[:, None]
    # 2/3-end: tones, a vibrato A4 and an upward sweep.
    tail = (np.arange(frames) >= 2 * third)
    vibrato = np.sin(2 * np.pi * 440.0 * t + 3.0 * np.sin(2 * np.pi * 5.0 * t))
    sweep_phase = 2 * np.pi * np.cumsum(200.0 * (30.0 ** (t / seconds))) / RATE
    out += (0.16 * vibrato + 0.1 * np.sin(sweep_phase))[:, None] * tail[:, None]
    return out / max(1.0, np.max(np.abs(out)) / 0.9)


# ---------------------------------------------------------------------------------------------
# Encoders
# ---------------------------------------------------------------------------------------------

def run(args: list[str], check: bool = True) -> subprocess.CompletedProcess:
    result = subprocess.run(args, capture_output=True, text=True)
    if check and result.returncode != 0:
        sys.exit(f"command failed ({result.returncode}): {' '.join(args)}\n{result.stderr}")
    return result


def first_line(args: list[str]) -> str:
    result = run(args, check=False)
    text = (result.stdout + result.stderr).strip().splitlines()
    return text[0] if text else "unknown"


def tool_versions() -> dict[str, str]:
    versions = {
        "lame": first_line(["lame", "--version"]),
        "ffmpeg": first_line(["ffmpeg", "-version"]),
        "numpy": np.__version__,
        "python": platform.python_version(),
        "host": f"{platform.system()} {platform.release()} {platform.machine()}",
    }
    if shutil.which("afconvert"):
        out = run(["afconvert", "-h"], check=False)
        text = (out.stdout + out.stderr).splitlines()
        version = next((line.strip() for line in text if line.strip().startswith("Version")),
                       "version unknown")
        versions["afconvert"] = version
    return versions


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Builder:
    def __init__(self, out: Path):
        self.out = out
        self.entries: list[dict] = []
        self.have_afconvert = shutil.which("afconvert") is not None

    def record(self, relative: str, group: str, command: str, **fields) -> None:
        path = self.out / relative
        if not path.is_file() or path.stat().st_size == 0:
            sys.exit(f"encoder produced no output for {relative}: {command}")
        self.entries.append({"file": relative, "group": group, "command": command,
                             "bytes": path.stat().st_size, "sha256": sha256(path), **fields})

    def ffmpeg(self, source: Path, target: Path, options: list[str]) -> str:
        args = ["ffmpeg", "-v", "error", "-y", "-i", str(source), *options, str(target)]
        run(args)
        return "ffmpeg -v error -y -i {src} " + " ".join(options) + " {out}"

    def lame(self, source: Path, target: Path, options: list[str]) -> str:
        run(["lame", "--silent", *options, str(source), str(target)])
        return "lame --silent " + " ".join(options) + " {src} {out}"

    def afconvert(self, source: Path, target: Path, options: list[str]) -> str:
        run(["afconvert", *options, str(source), str(target)])
        return "afconvert " + " ".join(options) + " {src} {out}"


def build(out: Path) -> dict:
    builder = Builder(out)
    for sub in ("untagged_mp3", "aac_seek", "corpus"):
        (out / sub).mkdir(parents=True, exist_ok=True)

    # ---- (a) decision 1: MP3 without a gapless tag ------------------------------------------
    folder = out / "untagged_mp3"
    source = folder / "click_source.wav"
    write_wav16(source, click_track_source(SECONDS))
    builder.record("untagged_mp3/click_source.wav", "decision1", "synthetic",
                   role="reference", expected_lag_frames=0,
                   notes="Click at frame 0, at every whole second and 50 ms before the end, over "
                         "a chord loop. Use as --reference for the MP3 twins below.")
    notag = ("Decodes 1105 frames late (576 encoder delay + 529 decoder delay): the SDK does "
             "not trim without a LAME/Info tag. Expect a 25 ms double click against the source "
             "at 44.1 kHz, gapless_info_present=false and a decoded length longer than the source.")
    twins = [
        ("click_lame_cbr128_tagged.mp3", ["--cbr", "-b", "128"], "Info", 0,
         "LAME CBR 128 with its Info/LAME tag: trimmed, aligned and exactly as long as the "
         "source."),
        ("click_lame_vbr_v2_tagged.mp3", ["-V", "2"], "Xing", 0,
         "LAME VBR V2 with its Xing/LAME tag: trimmed, aligned and exactly as long as the source."),
        ("click_lame_cbr128_notag.mp3", ["--cbr", "-b", "128", "-t"], None, 1105,
         "LAME -t writes no tag. " + notag),
    ]
    for name, options, tag, lag, note in twins:
        command = builder.lame(source, folder / name, options)
        builder.record(f"untagged_mp3/{name}", "decision1", command, role="twin", tag=tag,
                       expected_lag_frames=lag, expected_gapless_info_present=tag is not None,
                       notes=note)
    command = builder.ffmpeg(source, folder / "click_ffmpeg_notag.mp3",
                             ["-c:a", "libmp3lame", "-b:a", "128k", "-write_xing", "0"])
    builder.record("untagged_mp3/click_ffmpeg_notag.mp3", "decision1", command, role="twin",
                   tag=None, expected_lag_frames=1105, expected_gapless_info_present=False,
                   notes="ffmpeg libmp3lame with -write_xing 0 (it still writes an ID3v2 tag). "
                         + notag)

    # ---- (b) decision 2: AAC seek on perceptual-noise-substitution files ----------------------
    folder = out / "aac_seek"
    source = folder / "noise_source.wav"
    write_wav16(source, noise_rich_source(SECONDS))
    builder.record("aac_seek/noise_source.wav", "decision2", "synthetic", role="reference",
                   notes="Pink-noise bursts, cymbal-like noise and tones over a noise floor.")
    seek_note = ("The seek-test blocks match the sequential decode exactly when the stream has no "
                 "PNS; with PNS the operating-system decoder's noise generator state cannot be "
                 "reproduced by a bounded-cost seek, so noise bands differ after a real jump "
                 "(length and alignment stay exact). Seeking to the current position is a no-op.")
    command = builder.ffmpeg(source, folder / "noise_ffmpeg_aac_pns.m4a",
                             ["-c:a", "aac", "-b:a", "128k"])
    builder.record("aac_seek/noise_ffmpeg_aac_pns.m4a", "decision2", command, pns=True,
                   expected_seek_bit_identical=False, notes="ffmpeg aac, PNS on (default). " + seek_note)
    command = builder.ffmpeg(source, folder / "noise_ffmpeg_aac_nopns.m4a",
                             ["-c:a", "aac", "-b:a", "128k", "-aac_pns", "0"])
    builder.record("aac_seek/noise_ffmpeg_aac_nopns.m4a", "decision2", command, pns=False,
                   expected_seek_bit_identical=True, notes="ffmpeg aac with -aac_pns 0.")
    if builder.have_afconvert:
        for kind, ext in (("m4af", "m4a"), ("mp4f", "mp4")):
            name = f"noise_afconvert_{kind}.{ext}"
            command = builder.afconvert(source, folder / name,
                                        ["-f", kind, "-d", "aac", "-b", "128000"])
            builder.record(f"aac_seek/{name}", "decision2", command, pns=False,
                           expected_seek_bit_identical=True,
                           notes=f"Apple encoder, {kind} container.")
    else:
        print("afconvert not found: the Apple AAC twins are skipped", file=sys.stderr)

    # ---- (c) corpus-like files for the Windows decoder run ------------------------------------
    folder = out / "corpus"
    source = folder / "corpus_pcm16_stereo_44100.wav"
    mixed = click_track_source(CORPUS_SECONDS)[: CORPUS_SECONDS * RATE]
    mixed = mixed + 0.5 * noise_rich_source(CORPUS_SECONDS)
    write_wav16(source, mixed / max(1.0, np.max(np.abs(mixed)) / 0.9))
    builder.record("corpus/corpus_pcm16_stereo_44100.wav", "corpus", "synthetic", role="source")
    work = Path(tempfile.mkdtemp(prefix="treefall-media-"))
    try:
        for name, options in (
                ("corpus_float32_stereo_48000.wav", ["-c:a", "pcm_f32le", "-ar", "48000"]),
                ("corpus_pcm24_stereo_96000.aiff", ["-c:a", "pcm_s24be", "-ar", "96000"]),
                ("corpus_flac24_stereo_44100.flac",
                 ["-c:a", "flac", "-sample_fmt", "s32", "-bits_per_raw_sample", "24"])):
            command = builder.ffmpeg(source, folder / name, options)
            builder.record(f"corpus/{name}", "corpus", command)
        resampled = work / "stereo_48000.wav"
        builder.ffmpeg(source, resampled, ["-ar", "48000"])
        command = builder.lame(resampled, folder / "corpus_mp3_cbr128_stereo_48000.mp3",
                               ["--cbr", "-b", "128"])
        builder.record("corpus/corpus_mp3_cbr128_stereo_48000.mp3", "corpus", command, tag="Info")
        command = builder.ffmpeg(source, folder / "corpus_m4a_ffmpeg_stereo_44100.m4a",
                                 ["-c:a", "aac", "-b:a", "128k"])
        builder.record("corpus/corpus_m4a_ffmpeg_stereo_44100.m4a", "corpus", command, pns=True)
        command = builder.ffmpeg(source, folder / "corpus_m4a_ffmpeg_mono_48000.m4a",
                                 ["-c:a", "aac", "-b:a", "64k", "-ac", "1", "-ar", "48000"])
        builder.record("corpus/corpus_m4a_ffmpeg_mono_48000.m4a", "corpus", command, pns=True)
        if builder.have_afconvert:
            command = builder.afconvert(resampled, folder / "corpus_m4a_afconvert_stereo_48000.m4a",
                                        ["-f", "m4af", "-d", "aac", "-b", "128000"])
            builder.record("corpus/corpus_m4a_afconvert_stereo_48000.m4a", "corpus", command)
            mono = work / "mono_44100.wav"
            builder.ffmpeg(source, mono, ["-ac", "1"])
            command = builder.afconvert(mono, folder / "corpus_m4a_afconvert_mono_44100.m4a",
                                        ["-f", "m4af", "-d", "aac", "-b", "64000"])
            builder.record("corpus/corpus_m4a_afconvert_mono_44100.m4a", "corpus", command)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    return {
        "description": "Media for the manual decode acceptance. Sources are synthetic and "
                       "deterministic; encoders are the ones recorded under tools.",
        "sample_rate": RATE,
        "source_seconds": SECONDS,
        "tools": tool_versions(),
        "lag_convention": "lag_frames > 0 means the decoded file is late against its reference",
        "files": builder.entries,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--out", type=Path, default=Path("decode-acceptance-media"),
                        help="media folder to create (default: ./decode-acceptance-media)")
    args = parser.parse_args()
    for tool in ("lame", "ffmpeg"):
        if not shutil.which(tool):
            sys.exit(f"{tool} not found on PATH")
    args.out.mkdir(parents=True, exist_ok=True)
    manifest = build(args.out.resolve())
    (args.out / "MANIFEST.json").write_text(json.dumps(manifest, indent=2) + "\n")
    for entry in manifest["files"]:
        print(f"{entry['file']:55s} {entry['bytes']:9d} bytes")
    print(f"wrote {len(manifest['files'])} files and MANIFEST.json to {args.out}")


if __name__ == "__main__":
    main()
