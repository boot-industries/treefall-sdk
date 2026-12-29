#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regenerate the committed audio fixtures under tests/fixtures/audio/.

A developer runs this once (and again only to change the corpus). Neither the script nor
the encoders run in CI, and no encoder is ever linked into the SDK.

  1. builds and runs the `make_audio_fixture_sources` test target, which writes the source WAVs
     from the generators in tests/support/synth.hpp plus sources.json;
  2. runs the reference encoders (flac, LAME, afconvert, ffmpeg) with the exact commands in
     FIXTURES below;
  3. checks every encode (tags and boxes it claims, FLAC decode equal to the source, reference
     decoder frame counts);
  4. writes <name>.b64 (base64 text) and MANIFEST.json next to each other.

Requires: cmake, flac, metaflac, lame, ffmpeg, ffprobe and, on macOS, afconvert.

  tools/make_audio_fixtures.py [--build-dir build] [--work-dir DIR]
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
FIXTURE_DIR = REPO / "tests" / "fixtures" / "audio"

# ---------------------------------------------------------------------------------------------
# The corpus. `cmd` is run in a scratch directory that holds <source>.wav, and is recorded in the
# manifest as written ({src} and {out} are the source and output file names).
# ---------------------------------------------------------------------------------------------

def flac(name, source, options="", seektable=True, pipe=False, defaults=False, notes=""):
    """A `flac` encode. `defaults` keeps the encoder's own PADDING block (8 KiB); `pipe` feeds
    the source through stdin to stdout so flac cannot seek back to fill in STREAMINFO."""
    if pipe:
        cmd = "cat {src} | flac -s -c --no-padding --ignore-chunk-sizes - > {out}"
    else:
        base = "flac -s -f" if defaults else "flac -s -f --no-padding"
        cmd = " ".join(part for part in (base, options, "-o {out} {src}") if part)
    return dict(name=name, kind="flac", source=source, cmd=cmd, seektable=seektable,
                unknown_total=pipe, notes=notes)


def mp3(name, source, options, **expect):
    return dict(name=name, kind="mp3", source=source,
                cmd=f"lame --silent {options} {{src}} {{out}}", expect=expect, notes="")


def m4a(name, source, cmd, kind="m4a", notes=""):
    return dict(name=name, kind=kind, source=source, cmd=cmd, notes=notes)


# Note: afconvert stamps creation times, so regenerating changes the bytes (and hashes) of its files.
FIXTURES = [
    # --- FLAC, encoded from integer-exact twins -------------------------------------------
    flac("flac_16bit_mono_44100.flac", "int_16bit_mono_44100", defaults=True,
         notes="encoder defaults: 4096-sample blocks, one seek point, 8 KiB PADDING block"),
    flac("flac_16bit_stereo_48000_blk1024.flac", "int_16bit_stereo_48000", "-b 1024 -S 4x",
         notes="1024-sample blocks; four evenly spaced seek points"),
    flac("flac_24bit_stereo_96000.flac", "int_24bit_stereo_96000", "-b 1152"),
    flac("flac_16bit_6ch_48000.flac", "int_16bit_6ch_48000", "",
         notes="5.1 from a WAVE_FORMAT_EXTENSIBLE source (mask 0x3F)"),
    flac("flac_24bit_6ch_44100.flac", "int_24bit_6ch_44100", "-b 1024",
         notes="5.1 from a WAVE_FORMAT_EXTENSIBLE source (mask 0x3F)"),
    flac("flac_24bit_8ch_48000.flac", "int_24bit_8ch_48000", "",
         notes="7.1 from a WAVE_FORMAT_EXTENSIBLE source (mask 0x63F)"),
    flac("flac_16bit_stereo_192000.flac", "int_16bit_stereo_192000", ""),
    flac("flac_24bit_mono_192000_blk1024.flac", "int_24bit_mono_192000", "-b 1024 -S 3x"),
    flac("flac_16bit_stereo_44100_noseektable.flac", "int_16bit_stereo_44100",
         "--no-seektable -b 1024", seektable=False,
         notes="no SEEKTABLE block; five 1024-sample blocks, so a seek must scan frames"),
    flac("flac_24bit_mono_48000_noseektable.flac", "int_24bit_mono_48000", "--no-seektable",
         seektable=False),
    flac("flac_16bit_stereo_44100_unknown_total.flac", "int_16bit_stereo_44100_unknown", "",
         seektable=False, pipe=True,
         notes="STREAMINFO total samples is 0 (unknown) and the MD5 is unset: the source "
               "WAV has a streaming header (sizes 0xFFFFFFFF) and was piped to flac, which "
               "cannot seek back on stdout"),
    # --- MP3 (LAME) --------------------------------------------------------------------------
    mp3("mp3_cbr128_stereo_44100.mp3", "tonal_44100_2ch_44100", "--cbr -b 128",
        version="MPEG-1", layer=3, rate=44100, channels=2, tag="Info", lame=True, id3v2=False,
        id3v1=False),
    mp3("mp3_vbr_v2_stereo_48000.mp3", "tonal_48000_2ch_48000", "-V 2",
        version="MPEG-1", layer=3, rate=48000, channels=2, tag="Xing", lame=True, id3v2=False,
        id3v1=False),
    mp3("mp3_abr160_stereo_44100.mp3", "tonal_44100_2ch_35000", "--abr 160",
        version="MPEG-1", layer=3, rate=44100, channels=2, tag="Xing", lame=True, id3v2=False,
        id3v1=False),
    mp3("mp3_mpeg2_mono_22050.mp3", "tonal_22050_1ch_22050", "--cbr -b 64 -m m",
        version="MPEG-2", layer=3, rate=22050, channels=1, lame=True, id3v2=False, id3v1=False),
    mp3("mp3_mpeg25_mono_11025.mp3", "tonal_11025_1ch_9000", "--cbr -b 24 -m m",
        version="MPEG-2.5", layer=3, rate=11025, channels=1, id3v2=False, id3v1=False),
    mp3("mp3_cbr128_stereo_44100_noinfo.mp3", "tonal_44100_2ch_30000", "--cbr -b 128 -t",
        version="MPEG-1", layer=3, rate=44100, channels=2, tag=None, lame=False, id3v2=False,
        id3v1=False),
    mp3("mp3_cbr128_stereo_44100_id3v2.mp3", "tonal_44100_2ch_26000",
        "--cbr -b 128 --id3v2-only --tt 'Treefall fixture' --ta synthetic",
        version="MPEG-1", layer=3, rate=44100, channels=2, tag="Info", lame=True, id3v2=True,
        id3v1=False),
    mp3("mp3_cbr128_stereo_44100_id3v1.mp3", "tonal_44100_2ch_28000",
        "--cbr -b 128 --id3v1-only --tt 'Treefall fixture' --ta synthetic",
        version="MPEG-1", layer=3, rate=44100, channels=2, tag="Info", lame=True, id3v2=False,
        id3v1=True),
    # --- AAC in MP4 and neighbours ------------------------------------------------------------
    m4a("m4a_afconvert_aac_mono_44100.m4a", "tonal_44100_1ch_43210",
        "afconvert -f m4af -d aac -b 64000 {src} {out}",
        notes="mono: the mp4a sample entry says 2 channels, the AudioSpecificConfig "
              "(channel configuration 1) says mono"),
    m4a("m4a_afconvert_aac_stereo_48000.m4a", "tonal_48000_2ch_47001",
        "afconvert -f m4af -d aac -b 128000 {src} {out}"),
    m4a("mp4_afconvert_aac_stereo_44100.mp4", "tonal_44100_2ch_35000",
        "afconvert -f mp4f -d aac -b 128000 {src} {out}", kind="m4a",
        notes="Apple encoder, mp4f container: an edit list but no iTunSMPB item"),
    m4a("m4a_ffmpeg_aac_stereo_44100.m4a", "tonal_44100_2ch_44100",
        "ffmpeg -v error -y -i {src} -c:a aac -b:a 128k {out}"),
    m4a("m4a_ffmpeg_aac_mono_48000.m4a", "tonal_48000_1ch_36000",
        "ffmpeg -v error -y -i {src} -c:a aac -b:a 64k {out}"),
    m4a("m4a_afconvert_heaac_stereo_44100.m4a", "tonal_44100_2ch_44100",
        "afconvert -f m4af -d aach -b 64000 {src} {out}",
        notes="HE-AAC (SBR); for the refusal test. The sample entry and the base "
              "AudioSpecificConfig say AAC-LC at 22050 Hz; SBR is signalled by the 0x2B7 "
              "extension (output 44100 Hz)"),
    m4a("m4a_afconvert_alac_stereo_44100.m4a", "tonal_44100_2ch_20000",
        "afconvert -f m4af -d alac {src} {out}", kind="alac",
        notes="ALAC (lossless) in M4A; for the refusal test"),
    m4a("m4a_ffmpeg_aac_6ch_48000.m4a", "tonal_48000_6ch_24000",
        "ffmpeg -v error -y -i {src} -c:a aac -b:a 256k {out}",
        notes="5.1 AAC-LC; for the refusal test. AAC channel configuration 6 orders the "
              "channels C, L, R, Ls, Rs, LFE; the source WAV is FL, FR, FC, LFE, BL, BR, and "
              "afconvert returns the codec order (decoded 0..4 = source 2, 0, 1, 4, 5)"),
    m4a("adts_ffmpeg_aac_stereo_44100.aac", "tonal_44100_2ch_44100",
        "ffmpeg -v error -y -i {src} -c:a aac -b:a 128k -f adts {out}", kind="adts",
        notes="raw ADTS AAC-LC, no container; for the refusal test"),
    m4a("mp2_ffmpeg_stereo_44100.mp2", "tonal_44100_2ch_44100",
        "ffmpeg -v error -y -i {src} -c:a mp2 -b:a 192k {out}", kind="mp2",
        notes="MPEG-1 Layer II; for the refusal test"),
]

# ---------------------------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------------------------


def run(args, cwd=None, shell=False, check=True):
    result = subprocess.run(args, cwd=cwd, shell=shell, capture_output=True, text=False)
    if check and result.returncode != 0:
        sys.exit(f"command failed ({result.returncode}): {args}\n"
                 f"{result.stderr.decode(errors='replace')}")
    return result


def first_line(args):
    out = run(args, check=False)
    text = (out.stdout + out.stderr).decode(errors="replace").strip().splitlines()
    return text[0] if text else "unknown"


def tool_versions():
    versions = {
        "flac": first_line(["flac", "--version"]),
        "lame": first_line(["lame", "--version"]),
        "ffmpeg": first_line(["ffmpeg", "-version"]),
    }
    if shutil.which("afconvert"):
        out = run(["afconvert", "-h"], check=False)
        text = (out.stdout + out.stderr).decode(errors="replace")
        version = next((l.strip() for l in text.splitlines() if l.strip().startswith("Version:")),
                       "Version: unknown")
        mac = first_line(["sw_vers", "-productVersion"])
        versions["afconvert"] = f"afconvert {version.split(':', 1)[1].strip()} (macOS {mac})"
    return versions


def wav_info(path_or_bytes):
    """(channels, rate, bits, frames, pcm bytes) of a RIFF/WAVE file; tolerates streaming sizes."""
    data = path_or_bytes if isinstance(path_or_bytes, bytes) else Path(path_or_bytes).read_bytes()
    assert data[:4] == b"RIFF" and data[8:12] == b"WAVE", "not a WAV"
    pos = 12
    fmt = None
    while pos + 8 <= len(data):
        cid = data[pos:pos + 4]
        size = struct.unpack("<I", data[pos + 4:pos + 8])[0]
        body = pos + 8
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", data[body:body + 16])
        elif cid == b"data":
            end = min(len(data), body + size)
            channels, rate, bits = fmt[1], fmt[2], fmt[5]
            pcm = data[body:end]
            return channels, rate, bits, len(pcm) // (channels * bits // 8), pcm
        pos = body + size + (size & 1)
    sys.exit("WAV has no data chunk")


def decode_to_wav(cmd_args, out_wav):
    run(cmd_args)
    return wav_info(out_wav)


# ---- FLAC ------------------------------------------------------------------------------------


def inspect_flac(path):
    text = run(["metaflac", "--list", str(path)]).stdout.decode()
    blocks = []
    seek_points = 0
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("type:"):
            blocks.append(line.split("(")[1].split(")")[0])
        elif line.startswith("seek points:"):
            seek_points = int(line.split(":")[1])
    total = int(run(["metaflac", "--show-total-samples", str(path)]).stdout.decode())
    comments = run(["metaflac", "--export-tags-to=-", str(path)]).stdout.decode().strip()
    return blocks, seek_points, total, comments


# ---- MP3 ---------------------------------------------------------------------------------------

BITRATES = {
    ("MPEG-1", 3): [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0],
    ("MPEG-2", 3): [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0],
    ("MPEG-2.5", 3): [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0],
}
RATES = {"MPEG-1": [44100, 48000, 32000], "MPEG-2": [22050, 24000, 16000],
         "MPEG-2.5": [11025, 12000, 8000]}


def inspect_mp3(path):
    data = Path(path).read_bytes()
    info = {"id3v2": False, "id3v1": False, "apev2": False, "tag": None, "lame": None}
    pos = 0
    if data[:3] == b"ID3":
        size = ((data[6] & 0x7F) << 21) | ((data[7] & 0x7F) << 14) | ((data[8] & 0x7F) << 7) | (
            data[9] & 0x7F)
        info["id3v2"] = f"ID3v2.{data[3]}.{data[4]}"
        pos = 10 + size
    info["id3v1"] = len(data) >= 128 and data[-128:-125] == b"TAG"
    info["apev2"] = b"APETAGEX" in data[-256:]
    while pos + 4 <= len(data) and not (data[pos] == 0xFF and (data[pos + 1] & 0xE0) == 0xE0):
        pos += 1
    h = data[pos:pos + 4]
    version = {3: "MPEG-1", 2: "MPEG-2", 0: "MPEG-2.5"}[(h[1] >> 3) & 3]
    layer = {1: 3, 2: 2, 3: 1}[(h[1] >> 1) & 3]
    protected = (h[1] & 1) == 0
    info.update(version=version, layer=layer, first_frame=pos)
    info["rate"] = RATES[version][(h[2] >> 2) & 3]
    info["channels"] = 1 if (h[3] >> 6) == 3 else 2
    if layer == 3:
        info["bitrate_kbps"] = BITRATES[(version, 3)][h[2] >> 4]
    side = (17 if info["channels"] == 1 else 32) if version == "MPEG-1" else (
        9 if info["channels"] == 1 else 17)
    body = pos + 4 + (2 if protected else 0) + side
    for marker in (b"Xing", b"Info"):
        if data[body:body + 4] == marker:
            info["tag"] = marker.decode()
            flags = struct.unpack(">I", data[body + 4:body + 8])[0]
            at = body + 8
            if flags & 1:
                info["tag_frames"] = struct.unpack(">I", data[at:at + 4])[0]
                at += 4
            if flags & 2:
                info["tag_bytes"] = struct.unpack(">I", data[at:at + 4])[0]
                at += 4
            if flags & 4:
                at += 100
            if flags & 8:
                at += 4
            if data[at:at + 4] == b"LAME" or data[at:at + 4] == b"Lavf" or data[at:at + 4] == b"Lavc":
                info["lame"] = data[at:at + 9].decode("latin1")
                packed = data[at + 21:at + 24]
                info["enc_delay"] = (packed[0] << 4) | (packed[1] >> 4)
                info["enc_padding"] = ((packed[1] & 0xF) << 8) | packed[2]
    if data[pos + 36:pos + 40] == b"VBRI":
        info["tag"] = "VBRI"
    return info


# ---- MP4 ---------------------------------------------------------------------------------------

MP4_CONTAINERS = {b"moov", b"trak", b"mdia", b"minf", b"stbl", b"udta", b"edts", b"ilst", b"dinf"}


def mp4_boxes(data, start, end, path, out):
    pos = start
    while pos + 8 <= end:
        size, typ = struct.unpack(">I4s", data[pos:pos + 8])
        header = 8
        if size == 1:
            size = struct.unpack(">Q", data[pos + 8:pos + 16])[0]
            header = 16
        elif size == 0:
            size = end - pos
        if size < header or pos + size > end:
            break
        name = typ.decode("latin1")
        full = f"{path}/{name}"
        out.append((full, pos + header, pos + size))
        if typ in MP4_CONTAINERS or path.endswith("ilst"):
            mp4_boxes(data, pos + header, pos + size, full, out)
        elif typ == b"meta":
            mp4_boxes(data, pos + header + 4, pos + size, full, out)
        pos += size


def descriptor_length(data, pos):
    length = 0
    for _ in range(4):
        b = data[pos]
        pos += 1
        length = (length << 7) | (b & 0x7F)
        if not b & 0x80:
            break
    return length, pos


def audio_specific_config(data, pos):
    """AudioSpecificConfig bytes from an `esds` payload (pos: version/flags)."""
    at = pos + 4
    assert data[at] == 0x03, "esds: no ES_Descriptor"
    _, at = descriptor_length(data, at + 1)
    flags = data[at + 2]
    at += 3
    if flags & 0x80:
        at += 2
    if flags & 0x40:
        at += 1 + data[at]
    if flags & 0x20:
        at += 2
    assert data[at] == 0x04, "esds: no DecoderConfigDescriptor"
    _, at = descriptor_length(data, at + 1)
    at += 13  # objectTypeIndication, streamType, bufferSizeDB, maxBitrate, avgBitrate
    assert data[at] == 0x05, "esds: no DecoderSpecificInfo"
    length, at = descriptor_length(data, at + 1)
    return data[at:at + length]


AAC_RATES = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000,
             7350]


def asc_sbr_extension(asc):
    """The backward-compatible SBR signalling after an AAC-LC config (0x2B7 sync extension),
    as (extension object type, sbr present, extension sampling rate), or None."""
    n = len(asc) * 8
    bits = int.from_bytes(asc, "big")

    def get(pos, count):
        return (bits >> (n - pos - count)) & ((1 << count) - 1) if pos + count <= n else -1

    if get(0, 5) != 2:
        return None
    pos = 9 + (24 if get(5, 4) == 15 else 0) + 4 + 3  # rate index, channel config, GASpecific
    if get(pos, 11) != 0x2B7:
        return None
    ext_type = get(pos + 11, 5)
    sbr = get(pos + 16, 1) == 1
    ext_index = get(pos + 17, 4)
    return ext_type, sbr, AAC_RATES[ext_index] if 0 <= ext_index < len(AAC_RATES) else None


def inspect_mp4(path):
    data = Path(path).read_bytes()
    boxes = []
    mp4_boxes(data, 0, len(data), "", boxes)
    names = [b[0] for b in boxes]
    info = {"brand": data[8:12].decode("latin1"), "boxes": names}
    info["has_edit_list"] = "/moov/trak/edts/elst" in names
    info["has_itunsmpb"] = False
    for full, start, end in boxes:
        if full == "/moov/trak/edts/elst":
            version = data[start]
            count = struct.unpack(">I", data[start + 4:start + 8])[0]
            entries = []
            at = start + 8
            for _ in range(count):
                if version == 1:
                    dur, media = struct.unpack(">Qq", data[at:at + 16])
                    at += 20
                else:
                    dur, media = struct.unpack(">Ii", data[at:at + 8])
                    at += 12
                entries.append((dur, media))
            info["elst"] = entries
        if full == "/moov/mvhd":
            version = data[start]
            off = start + (20 if version == 1 else 12)
            info["movie_timescale"] = struct.unpack(">I", data[off:off + 4])[0]
        if full.endswith("/ilst/----"):
            blob = data[start:end]
            if b"iTunSMPB" in blob:
                info["has_itunsmpb"] = True
                tail = blob[blob.rfind(b"data") + 4 + 8:]
                info["itunsmpb"] = tail.decode("latin1").strip()
        if full.endswith("/ilst/\u00a9too/data"):
            info["encoder_tag"] = data[start + 8:end].decode("utf-8", "replace")
        if full.endswith("/stsd"):
            entry = start + 8  # past version/flags and entry count
            size, fmt = struct.unpack(">I4s", data[entry:entry + 8])
            info["sample_entry"] = fmt.decode("latin1")
            channels, _, _, _, rate = struct.unpack(">HHHHI", data[entry + 24:entry + 36])
            info["entry_channels"] = channels
            info["entry_rate"] = rate >> 16
            esds = data.find(b"esds", entry, entry + size)
            if esds > 0:
                asc = audio_specific_config(data, esds + 4)
                info["audio_object_type"] = asc[0] >> 3
                info["asc_hex"] = asc.hex()
                info["sbr_extension"] = asc_sbr_extension(asc)
    return info


# ---------------------------------------------------------------------------------------------


def encode_and_check(spec, work, sources, versions):
    src = sources[spec["source"]]
    src_file = src["file"]
    out_name = spec["name"]
    cmd = spec["cmd"].format(src=shlex.quote(src_file), out=shlex.quote(out_name))
    if spec["kind"] == "flac":
        tool = "flac"
    elif spec["kind"] == "mp3":
        tool = "lame"
    else:
        tool = "afconvert" if cmd.startswith("afconvert") else "ffmpeg"
    if tool not in versions:
        sys.exit(f"{tool} is not installed; cannot build {out_name}")
    run(cmd, cwd=work, shell=True)
    path = work / out_name
    blob = path.read_bytes()

    entry = {
        "name": out_name,
        "format": spec["kind"],
        "source_generator": src["generator"],
        "source_parameters": (
            f"{src['parameters']};sample_rate={src['sample_rate']};channels={src['channels']};"
            f"frames={src['frames']}"),
        "source_wav": (
            f"{src_file}: PCM {src['bits']}-bit WAV"
            + (", WAVE_FORMAT_EXTENSIBLE" if src["extensible"] else "")
            + (", streaming header (RIFF and data sizes 0xFFFFFFFF)" if src["streaming_header"]
               else "")),
        "encoder_name": tool,
        "encoder_version": versions[tool],
        "encoder_command": cmd,
        "sha256": hashlib.sha256(blob).hexdigest(),
        "file_bytes": len(blob),
        "sample_rate": src["sample_rate"],
        "channels": src["channels"],
        "frames": src["frames"],
        "marker_frame": src["marker_frame"],
        "bits_per_sample": src["bits"] if spec["kind"] in ("flac", "alac") else 0,
    }
    notes = [spec["notes"]] if spec["notes"] else []

    if spec["kind"] == "flac":
        blocks, seek_points, total, comments = inspect_flac(path)
        assert ("SEEKTABLE" in blocks) == spec["seektable"], f"{out_name}: seek table mismatch"
        if spec["unknown_total"]:
            assert total == 0, f"{out_name}: total samples should be unknown, got {total}"
        else:
            assert total == src["frames"], f"{out_name}: total samples {total}"
        tags = [b if b != "SEEKTABLE" else f"SEEKTABLE({seek_points} points)" for b in blocks]
        entry["tags"] = ",".join(tags)
        if "CHANNEL_MASK" in comments:
            notes.append("Vorbis comment " + [l for l in comments.splitlines()
                                              if "CHANNEL_MASK" in l][0])
        run(["flac", "-t", "-s", str(path)])
        ch, rate, bits, frames, pcm = decode_to_wav(
            ["flac", "-d", "-f", "-s", "-o", str(work / "decoded.wav"), str(path)],
            work / "decoded.wav")
        _, _, _, _, source_pcm = wav_info(work / src_file)
        assert (ch, rate, bits) == (src["channels"], src["sample_rate"], src["bits"])
        assert pcm == source_pcm, f"{out_name}: flac -d output differs from the integer twin"
        entry["reference_decoder"] = f"{versions['flac']} (flac -t, flac -d); PCM identical to the source WAV"
        entry["reference_decoded_frames"] = frames
        entry["ffmpeg_decoded_frames"] = ffmpeg_frames(path, work)
        assert frames == (src["frames"])
    elif spec["kind"] == "mp3":
        info = inspect_mp3(path)
        expect = spec["expect"]
        for key in ("version", "layer", "rate", "channels"):
            assert info[key] == expect[key], f"{out_name}: {key} is {info[key]}"
        assert bool(info["id3v2"]) == expect["id3v2"], f"{out_name}: ID3v2 presence"
        assert info["id3v1"] == expect["id3v1"], f"{out_name}: ID3v1 presence"
        assert not info["apev2"]
        if "tag" in expect:
            assert info["tag"] == expect["tag"], f"{out_name}: tag is {info['tag']}"
        if "lame" in expect:
            assert bool(info["lame"]) == expect["lame"], f"{out_name}: LAME tag presence"
        tags = []
        if info["id3v2"]:
            tags.append(info["id3v2"])
        if info["tag"]:
            tags.append(info["tag"])
        if info["lame"]:
            tags.append(info["lame"])
        if info["id3v1"]:
            tags.append("ID3v1")
        entry["tags"] = ",".join(tags) if tags else "none"
        facts = [f"{info['version']} Layer III {info['rate']} Hz, "
                 f"{'mono' if info['channels'] == 1 else 'stereo'}, first frame at byte "
                 f"{info['first_frame']}, first header {info.get('bitrate_kbps')} kbps"]
        if "tag_frames" in info:
            facts.append(f"tag frame count {info['tag_frames']}")
        if "enc_delay" in info:
            facts.append(f"LAME enc_delay {info['enc_delay']}, enc_padding {info['enc_padding']}")
        if not info["tag"]:
            facts.append("no Xing, Info or VBRI frame")
            signature = blob.find(b"LAME")
            if signature >= 0:
                facts.append(f"an encoder signature string 'LAME...' sits in the audio data at "
                             f"byte {signature} (not a tag header)")
        notes.append("; ".join(facts))
        ch, rate, bits, frames, _ = decode_to_wav(
            ["lame", "--silent", "--decode", str(path), str(work / "decoded.wav")],
            work / "decoded.wav")
        entry["reference_decoder"] = (f"{versions['lame']} (lame --decode: {frames} frames, "
                                      f"{ch} ch, {rate} Hz)")
        entry["reference_decoded_frames"] = frames
        entry["ffmpeg_decoded_frames"] = ffmpeg_frames(path, work)
    else:
        if spec["kind"] in ("m4a", "alac"):
            info = inspect_mp4(path)
            tags = [f"ftyp:{info['brand'].strip()}"]
            if info["has_edit_list"]:
                tags.append("edts/elst")
            if info["has_itunsmpb"]:
                tags.append("ilst:iTunSMPB")
            if "encoder_tag" in info:
                tags.append("ilst:\u00a9too")
            tags.append(f"stsd:{info.get('sample_entry')}")
            if "audio_object_type" in info:
                tags.append(f"AudioObjectType={info['audio_object_type']}")
            if info.get("sbr_extension"):
                ext_type, sbr, ext_rate = info["sbr_extension"]
                tags.append("ASC SBR extension (sbr on, output rate %s)" % ext_rate if sbr
                            else f"ASC SBR extension (type {ext_type}, sbr off)")
            entry["tags"] = ",".join(tags)
            entry["has_edit_list"] = info["has_edit_list"]
            entry["has_itunsmpb"] = info["has_itunsmpb"]
            if info["has_edit_list"]:
                notes.append("elst (movie timescale %s): %s" % (
                    info.get("movie_timescale"),
                    "; ".join(f"segment_duration={d} media_time={m}" for d, m in info["elst"])))
            if info["has_itunsmpb"]:
                notes.append("iTunSMPB: " + info["itunsmpb"])
            if "encoder_tag" in info:
                notes.append("encoder tag: " + info["encoder_tag"])
            notes.append(f"sample entry {info['sample_entry']}: {info['entry_channels']} ch, "
                         f"{info['entry_rate']} Hz; asc {info.get('asc_hex', 'n/a')}")
        else:
            entry["tags"] = "ADTS" if spec["kind"] == "adts" else "MPEG-1 Layer II"
        frames_native = None
        if shutil.which("afconvert") and spec["kind"] in ("m4a", "alac", "adts"):
            res = run(["afconvert", "-f", "WAVE", "-d", "LEI16", str(path),
                       str(work / "decoded.wav")], check=False)
            if res.returncode == 0:
                ch, rate, bits, frames_native, pcm = wav_info(work / "decoded.wav")
                if spec["kind"] == "alac":
                    _, _, _, _, source_pcm = wav_info(work / src_file)
                    assert pcm == source_pcm, "ALAC decode differs from the source"
                    notes.append("afconvert decode of the ALAC file equals the source PCM")
                entry["reference_decoder"] = (f"{versions['afconvert']} (afconvert -f WAVE -d LEI16: "
                                              f"{frames_native} frames, {ch} ch, {rate} Hz)")
        entry["reference_decoded_frames"] = frames_native if frames_native is not None else -1
        entry["ffmpeg_decoded_frames"] = ffmpeg_frames(path, work)
        if frames_native is None:
            entry["reference_decoder"] = f"{versions['ffmpeg']} (ffmpeg -i ... .wav)"
            entry["reference_decoded_frames"] = entry["ffmpeg_decoded_frames"]
    entry["notes"] = " | ".join(n for n in notes if n)
    return entry, blob


def ffmpeg_frames(path, work):
    out = work / "ffmpeg_decoded.wav"
    run(["ffmpeg", "-v", "error", "-y", "-i", str(path), "-c:a", "pcm_s16le", str(out)])
    return wav_info(out)[3]


def build_sources(build_dir, out_dir):
    if not (build_dir / "CMakeCache.txt").exists():
        sys.exit(f"{build_dir} is not a configured build tree; run: "
                 f"cmake -S . -B {build_dir} -G Ninja -DCMAKE_BUILD_TYPE=Debug")
    run(["cmake", "--build", str(build_dir), "--target", "make_audio_fixture_sources"])
    exe = next((p for p in build_dir.rglob("make_audio_fixture_sources*")
                if p.is_file() and os.access(p, os.X_OK) and p.suffix in ("", ".exe")), None)
    if exe is None:
        sys.exit("make_audio_fixture_sources was not built")
    run([str(exe), str(out_dir)])
    listing = json.loads((out_dir / "sources.json").read_text())
    return {s["name"]: s for s in listing["sources"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--build-dir", type=Path, default=REPO / "build")
    parser.add_argument("--work-dir", type=Path, default=None,
                        help="scratch directory (default: a temporary one, removed afterwards)")
    args = parser.parse_args()

    for tool in ("cmake", "flac", "metaflac", "lame", "ffmpeg", "ffprobe"):
        if not shutil.which(tool):
            sys.exit(f"{tool} not found on PATH")
    versions = tool_versions()
    work_root = args.work_dir or Path(tempfile.mkdtemp(prefix="treefall-fixtures-"))
    work_root.mkdir(parents=True, exist_ok=True)
    try:
        sources = build_sources(args.build_dir.resolve(), work_root)
        entries = []
        blobs = {}
        for spec in FIXTURES:
            work = work_root / "enc"
            if work.exists():
                shutil.rmtree(work)
            work.mkdir()
            for f in work_root.glob("*.wav"):
                shutil.copy(f, work / f.name)
            entry, blob = encode_and_check(spec, work, sources, versions)
            print(f"{entry['name']:50s} {len(blob):7d} bytes  tags: {entry['tags']}")
            entries.append(entry)
            blobs[entry["name"]] = blob

        FIXTURE_DIR.mkdir(parents=True, exist_ok=True)
        for stale in list(FIXTURE_DIR.glob("*.b64")) + list(FIXTURE_DIR.glob("MANIFEST.json")):
            stale.unlink()
        total = 0
        for name, blob in blobs.items():
            text = base64.encodebytes(blob).decode("ascii")  # 76-column lines
            (FIXTURE_DIR / f"{name}.b64").write_text(text, newline="\n")
            total += len(text)
        entries.sort(key=lambda e: e["name"])
        manifest = {
            "schema": 1,
            "description": ("Audio fixtures for the reader tests. Each <name>.b64 is the base64 "
                            "of the file <name>; sha256 is of the decoded file. Sources are "
                            "regenerated by tests/support/synth.hpp (see make_audio_fixtures.py)."),
            "tool_versions": "; ".join(f"{k}: {v}" for k, v in sorted(versions.items())),
            "fixtures": entries,
        }
        (FIXTURE_DIR / "MANIFEST.json").write_text(
            json.dumps(manifest, indent=2, ensure_ascii=True) + "\n", newline="\n")
        print(f"\n{len(entries)} fixtures, {total} bytes of base64 text")
    finally:
        if args.work_dir is None:
            shutil.rmtree(work_root, ignore_errors=True)


if __name__ == "__main__":
    main()
