# Treefall Minhost CLI

`orpheus_minhost` is a lightweight host harness that exercises the public
session ABI. It can load a session JSON file, render metronome clicks and track
stems, or drive a simple transport simulation without relying on a specific DAW.

## Building

```sh
cmake -S . -B build
cmake --build build --target orpheus_minhost
```

The resulting binary lives at `build/adapters/minhost/orpheus_minhost`.

## Global flags

All subcommands understand the following global options:

* `--session <file>` – default session JSON to load.
* `--spec <file>` – default click render spec overrides.
* `--tracks <a,b,c>` – restrict session loading/rendering to named tracks.
* `--range <start:end>` – limit the session beat range (start and/or end).
* `--sr <hz>` – override render/click sample rate.
* `--bd <bits>` – override render bit depth (16/24/32) or click bit-depth hint.
* `--json` – emit structured JSON summaries (success + error cases).

Run `orpheus_minhost --help` to see the list of available subcommands:

```text
Treefall Minhost (session ABI 1.0)
Usage: orpheus_minhost [global options] <command> [options]
Global options:
  --json             Emit structured JSON summaries
  --session <file>   Default session JSON to load
  --spec <file>      Default click-spec override JSON
  --tracks <a,b,c>   Restrict commands to the named tracks
  --range <start:end>Limit session range in beats
  --sr <hz>          Override render/click sample rate
  --bd <bits>        Override render bit depth (16/24/32)
Commands:
  load                 Load a session and print metadata
  render-click         Render a metronome click track
  render-tracks        Render track stems to disk
  simulate-transport   Run a transport simulation

Use 'orpheus_minhost <command> --help' for command options.
```

Each subcommand also supports `--help` for command-specific options.

## Examples

### Load a session and inspect negotiated capabilities

```sh
orpheus_minhost --session tools/fixtures/two_tracks.json load
```

Example output:

```text
ABI negotiation
  session    v1.0 ✅
  clipgrid   v1.0 ✅
  render     v1.0 ✅
Session: 'Two Tracks'
  tempo       : 100.00 bpm
  range       : 0.00 → 32.00 beats
  tracks      : 2 loaded
  clips       : 3
  render spec : 48000 Hz, 24-bit, dither on
```

Use `--tracks` and `--range` to scope the load:

```sh
orpheus_minhost --session tools/fixtures/two_tracks.json \
  --tracks Drums,Bass \
  --range 16:32 \
  load
```

```text
ABI negotiation
  session    v1.0 ✅
  clipgrid   v1.0 ✅
  render     v1.0 ✅
Session: 'Two Tracks'
  tempo       : 100.00 bpm
  range       : 16.00 → 32.00 beats
  tracks      : 2 loaded
  clips       : 2
  render spec : 48000 Hz, 24-bit, dither on
```

### Render a metronome click

```sh
orpheus_minhost --session tools/fixtures/two_tracks.json \
  --range 0:16 \
  --sr 48000 \
  --bd 24 \
  render-click \
  --out /tmp/minhost-click.wav
```

```text
ABI negotiation
  session    v1.0 ✅
  clipgrid   v1.0 ✅
  render     v1.0 ✅
Rendered click track to "/tmp/minhost-click.wav"
Suggested render path: out/two_tracks_click_48k_24b.wav
```

The click renderer accepts optional JSON overrides via `--spec`:

```json
{
  "tempo_bpm": 90.0,
  "bars": 8,
  "gain": 0.25,
  "output_path": "/tmp/custom-click.wav"
}
```

When supplied, these overrides merge into the generated spec.

### Render track stems

```sh
orpheus_minhost --session tools/fixtures/two_tracks.json \
  --tracks Drums,Bass \
  --sr 96000 \
  --bd 24 \
  render-tracks \
  --out /tmp/minhost-stems
```

```text
ABI negotiation
  session    v1.0 ✅
  clipgrid   v1.0 ✅
  render     v1.0 ✅
Rendered stems to "/tmp/minhost-stems"
  - "/tmp/minhost-stems/two_tracks_bass_96k_24b.wav"
  - "/tmp/minhost-stems/two_tracks_drums_96k_24b.wav"
```

This command writes per-track stems using the negotiated render spec (or the
provided overrides) and lists the generated filenames.

### Simulate the transport

```sh
orpheus_minhost --session tools/fixtures/two_tracks.json \
  --range 0:8 \
  simulate-transport
```

```text
ABI negotiation
  session    v1.0 ✅
  clipgrid   v1.0 ✅
  render     v1.0 ✅
Simulating transport for 4.80 seconds
[transport] beat 1 at 0.00s
[transport] beat 2 at 0.60s
[transport] beat 3 at 1.20s
[transport] beat 4 at 1.80s
[transport] beat 5 at 2.40s
[transport] beat 6 at 3.00s
[transport] beat 7 at 3.60s
[transport] beat 8 at 4.20s
[transport] simulation complete
```

The simulation honours the session tempo and prints beat callbacks over the
requested beat range. Without `--range`, it defaults to four bars.

## JSON diagnostics

Add `--json` to any invocation to receive structured summaries that are easy to
consume from automation:

```sh
orpheus_minhost --session tools/fixtures/two_tracks.json \
  --range 0:8 \
  render-click --json
```

```json
{
  "command": "render-click",
  "abi": {
    "session": {"major": 1, "minor": 0, "ok": true},
    "clipgrid": {"major": 1, "minor": 0, "ok": true},
    "render": {"major": 1, "minor": 0, "ok": true}
  },
  "spec": {
    "tempo_bpm": 100.000000,
    "bars": 2,
    "sample_rate": 44100,
    "channels": 2,
    "gain": 0.300000,
    "click_frequency_hz": 1000.000000,
    "click_duration_seconds": 0.050000
  },
  "output_path": null,
  "suggested_path": "out/two_tracks_click_44p1k_16b.wav"
}
```

Errors are also emitted in the same JSON envelope with an `"error"` object.
