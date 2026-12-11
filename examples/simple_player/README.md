# Simple Clip Player Example

**Purpose:** Demonstrates basic audio file playback using the Treefall SDK

This is the simplest possible example of using the Treefall SDK for audio playback. It loads a single audio file and plays it back through the system's audio output.

## Features Demonstrated

- Opening audio files with `IAudioFileReader`
- Creating and configuring `ITransportController`
- Registering audio clips for playback
- Starting and stopping audio playback
- Using platform audio drivers (CoreAudio on macOS)
- Basic audio callback implementation

## Building

```bash
cd /path/to/treefall-sdk
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTREEFALL_BUILD_EXAMPLES=ON
cmake --build build --target simple_player
```

## Usage

```bash
./build/examples/simple_player/simple_player <audio_file.wav>
```

**Example:**

```bash
./build/examples/simple_player/simple_player /path/to/music.wav
```

**Expected Output:**

```
Loaded: /path/to/music.wav
Duration: 3.5 seconds
Sample rate: 48000 Hz
Channels: 2

Playing...
Playback complete!
```

## Supported Audio Formats

- **WAV** (PCM, IEEE float), **AIFF** and **FLAC** (lossless), and **MP3**, on
  every platform
- **AAC-LC in MP4/M4A** on macOS, and on Windows where the Media Foundation AAC
  decoder is present; not on Linux

The SDK picks the decoder from the file's content, so no format-specific code is
needed. The full table, the refused formats and the error codes are in the
"Audio File Formats" section of the [top-level README](../../README.md).

## Code Structure

The example follows a simple 7-step pattern:

1. **Open audio file** - Use `createAudioFileReader()` and `open()`
2. **Create transport** - Use `createTransportController()` with config
3. **Register clip** - Use `registerClipAudio()` with file path and trim points
4. **Create driver** - Platform-specific (CoreAudio on macOS)
5. **Set up callback** - Implement `IAudioCallback` to connect driver to transport
6. **Start playback** - Use `startClip()` to begin audio
7. **Clean up** - Stop driver when done

## Platform Support

- **macOS:** CoreAudio driver (real-time audio output)
- **Windows and Linux:** Dummy driver (no audio output); see `docs/SUPPORT_MATRIX.md` for backend status

## Key Concepts

### Audio Callback

The `SimpleAudioCallback` class connects the audio driver to the transport controller:

```cpp
class SimpleAudioCallback : public treefall::IAudioCallback {
public:
  void processAudio(const treefall::AudioProcessBlock& block) noexcept override {
    treefall::TransportTimeReference reference;
    reference.device_sample_position = block.device_sample_position;
    reference.host_time_nanoseconds = block.host_time_nanoseconds;
    reference.discontinuity = block.discontinuity;
    transport_->processAudioWithTimeReference(block.output_buffers, block.num_output_channels,
                                              block.num_frames, reference);
  }
private:
  treefall::ITransportController* transport_;
};
```

This callback runs on a **real-time audio thread** - no allocations, no locks, no I/O!
The block's device sample position, host time and discontinuity flag travel with the buffers, so
`RealtimeTelemetrySnapshot::clock` reports the backend clock reference and every clock break.

### Clip Registration

Register and prepare a clip from the control thread before starting playback:

```cpp
treefall::ClipHandle clip_handle = 1;  // stable application-owned handle
transport->registerClipAudio(clip_handle, "/path/to/audio.wav");
transport->prepareClipAudio(clip_handle);
transport->startClip(clip_handle, 0);
```

`processCallbacks()` is pumped by the control thread, never from `processAudio()`.

### Error Handling

All SDK operations return error codes or result objects:

```cpp
auto result = reader->open(file_path);
if (!result.isOk()) {
  std::cerr << "Error: " << result.errorMessage << std::endl;
  return 1;
}
```

Always check return values before proceeding!

## Limitations

- Plays entire file from start to finish (no seeking)
- Single clip playback (no mixing multiple clips)
- No gain/fade controls
- No loop support
- Blocks until playback finishes
For deterministic non-real-time composition, see `../offline_renderer/README.md`. It documents the installed public API recipe; no offline renderer executable is shipped.


## Troubleshooting

**Problem: "Failed to open audio file"**

- Check file path is correct
- Verify the file is a supported format (WAV, AIFF, FLAC, MP3, or AAC-LC in
  MP4/M4A where the system has an AAC decoder); the error message says
  "Unsupported audio format" for a recognised format the SDK does not decode and
  "Audio decoder unavailable" when the system lacks the AAC decoder
- Ensure file is not corrupted

**Problem: "Failed to initialize audio driver"**

- macOS: Check audio output device in System Settings → Sound
- Windows/Linux: Dummy driver is used (no audio output)

**Problem: No audio output**

- macOS: Check volume and output device
- macOS: Grant audio permissions in System Settings → Privacy & Security
- Verify sample rate matches your audio interface (48kHz is standard)

**Problem: Audio glitches/dropouts**

- Increase buffer size from 512 to 1024 samples in `TransportConfig`
- Close other audio applications
- Check CPU usage isn't near 100%

## Next Steps

**For more advanced examples:**

- `multi_clip_trigger` - Play multiple clips simultaneously with triggering
- `../offline_renderer/README.md` - Installed public-API offline rendering recipe

**For SDK documentation:**

- [Treefall SDK documentation](https://docs.treefall.dev/)
- [`ARCHITECTURE.md`](../../ARCHITECTURE.md)
- [`docs/SUPPORT_MATRIX.md`](../../docs/SUPPORT_MATRIX.md)

## Related Files

- `simple_player.cpp` - Main source code
- `CMakeLists.txt` - Build configuration

---

**SDK Version:** 0.9.6
