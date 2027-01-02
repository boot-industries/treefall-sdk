// SPDX-License-Identifier: MIT
#pragma once

#include <orpheus/audio_file_reader.h>
#include <orpheus/clip_source.h>
#include <orpheus/routing_matrix.h>
#include <orpheus/transport_controller.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace orpheus {

/// Control-thread-owned token which pins a registered source while a Start or
/// Seek command still carries a raw source pointer through the bounded MPSC pool.
struct SourceCommandLifetime {
  std::atomic<uint32_t> unread{0};
  std::atomic<uint32_t> active_voices{0};
};

/// Largest clip playback rate ClipMetadata validation accepts.
inline constexpr size_t kMaxClipPlaybackRate = 4;
/// Source frames a render block reads past its last output frame for interpolation.
inline constexpr size_t kInterpolationGuardFrames = 2;

/// Source frames one render block can consume from a voice's first render position
/// at any accepted playback rate. Seek, start, restart and loop-anchor primes pin
/// every page covering this window so the first block never misses.
constexpr size_t firstRenderFrames(uint32_t maxBlockFrames) noexcept {
  return static_cast<size_t>(maxBlockFrames) * kMaxClipPlaybackRate + kInterpolationGuardFrames;
}

/// First source frame a voice renders after a start, restart or loop wrap.
inline int64_t programStartSample(
    int64_t trimInSamples, uint32_t segmentCount,
    const std::array<ClipPlaybackSegment, kMaxClipPlaybackSegments>& segments) noexcept {
  return segmentCount == 0 ? trimInSamples : segments[0].startSample;
}

/// A file opened for one registration with no lock held.
struct OpenedClipMedia {
  std::shared_ptr<IAudioFileReader> reader; // the resampling decorator when rates differ
  AudioFileMetadata metadata;               // engine-rate timeline
};

class ClipSourceRegistry;

/// What ITransportController::prepareClipMedia() hands to commitPreparedClip(). Written once by
/// the preparing thread before it is shared; afterwards only a commit touches it, under the
/// registry lock.
class PreparedClipMedia {
public:
  ClipPreparationTicket ticket;
  OpenedClipMedia media;
  std::shared_ptr<IClipSource> source;
  bool hasMetadata{false};
  ClipMetadata metadata{};
  const ClipSourceRegistry* owner{nullptr};
  bool committed{false};
};

/// Control-side registry of the transport's registered clip sources.
///
/// Owns every registered clip's reader, prepared/streaming source, persistent
/// metadata and cue points, and the lazily created streaming worker that
/// services long sources. All of it is control-thread state: the audio thread
/// only ever reaches a source through the immutable view published with an
/// admitted command.
///
/// Locks:
/// - `mutex_` (the registry lock) guards the map structure, the session
///   defaults, the `streamWorker_` pointer, the output count, the preparation
///   tickets and every write of `Entry::routingGroup`. It is held only to look a
///   clip up or to publish one.
/// - `Entry::mutex` (the clip lock) guards every other field of its entry and is
///   held for the whole control call on that clip, file reads and waits on the
///   stream worker included. Calls on different clips never wait for each other.
/// - Order: clip lock, then registry lock. Never wait for a clip lock while
///   holding the registry lock, and never read a file or wait on the stream
///   worker while holding it.
/// - `Entry::metadata` is immutable once the entry is in the map.
///   `Entry::routingGroup` is written only with both locks held, so either one
///   suffices to read it.
class ClipSourceRegistry {
public:
  struct Entry {
    static constexpr size_t MAX_FILE_CHANNELS = 8;

    std::mutex mutex;    // the clip lock
    bool retired{false}; // unregistered while another call waited for the clip lock

    std::shared_ptr<orpheus::IAudioFileReader> reader;
    AudioFileMetadata metadata;

    // Persistent clip metadata (stored with audio file registration)
    int64_t trimInSamples = 0;
    int64_t trimOutSamples = 0; // 0 means use file duration
    double fadeInSeconds = 0.0;
    double fadeOutSeconds = 0.0;
    FadeCurve fadeInCurve = FadeCurve::Linear;
    FadeCurve fadeOutCurve = FadeCurve::Linear;
    double stopFadeOutSeconds = 0.01;
    FadeCurve stopFadeOutCurve = FadeCurve::Linear;
    float gainDb = 0.0f;           // Gain in decibels (0.0 = unity)
    bool loopEnabled = false;      // true = loop indefinitely
    bool stopOthersOnPlay = false; // true = stop all other clips when this one starts
    bool muted = false;
    float pan = 0.0f;
    double playbackRate = 1.0;
    double playDelaySeconds = 0.0;

    // Voice allocation policy for this clip (default preserves the
    // SDK's historical polyphonic behavior).
    VoiceMode voiceMode = VoiceMode::Polyphonic;
    RoutingGroupIndex routingGroup = 0;
    ChannelLayout sourceLayout = ChannelLayout::Unspecified;
    uint8_t speakerPatchSize = 0;
    std::array<Speaker, MAX_FILE_CHANNELS> speakerPatch = {
        Speaker::None, Speaker::None, Speaker::None, Speaker::None,
        Speaker::None, Speaker::None, Speaker::None, Speaker::None};
    uint32_t segmentCount = 0;
    std::array<ClipPlaybackSegment, kMaxClipPlaybackSegments> segments{};
    ClipDspProgram dsp;

    // The realtime playback source built by prepareClipAudio()
    // (or lazily by startClip). The reader above remains the background
    // decode/metadata handle; the audio thread only ever touches `source`.
    std::shared_ptr<IClipSource> source;

    // The registry owns this token until every queued registered-source
    // Start/Seek command has been consumed.
    std::unique_ptr<SourceCommandLifetime> commandLifetime;

    // Cue points (stored sorted by position)
    std::vector<CuePoint> cuePoints;
  };

  /// The registry needs the transport's immutable rate/channel policy and the
  /// live routing-group output widths to validate a registration or a metadata
  /// batch exactly like the controller did before the extraction. The width
  /// array must stay valid for the registry's lifetime.
  ClipSourceRegistry(uint32_t sampleRate, const TransportConfig& config,
                     const std::atomic<uint16_t>* groupOutputWidths) noexcept;

  ClipSourceRegistry(const ClipSourceRegistry&) = delete;
  ClipSourceRegistry& operator=(const ClipSourceRegistry&) = delete;

  /// One registered clip with its lock held, for the length of one control call.
  class LockedEntry {
  public:
    LockedEntry() = default;
    explicit operator bool() const noexcept {
      return static_cast<bool>(entry_);
    }
    Entry& operator*() const noexcept {
      return *entry_;
    }
    Entry* operator->() const noexcept {
      return entry_.get();
    }
    Entry* get() const noexcept {
      return entry_.get();
    }

  private:
    friend class ClipSourceRegistry;
    std::shared_ptr<Entry> entry_; // declared first: released after lock_
    std::unique_lock<std::mutex> lock_;
  };

  /// The registered clip, locked for one control call; empty when the handle is not registered.
  /// Waits only for a call in progress on the same clip.
  LockedEntry lockEntry(ClipHandle handle) const;

  /// The registry lock. See the class comment for what it guards.
  std::mutex& mutex() const noexcept {
    return mutex_;
  }

  /// The registered clips, keyed by handle. Caller holds mutex().
  std::unordered_map<ClipHandle, std::shared_ptr<Entry>>& entries() noexcept {
    return entries_;
  }
  const std::unordered_map<ClipHandle, std::shared_ptr<Entry>>& entries() const noexcept {
    return entries_;
  }

  /// Open a file with no lock held, then publish it as the handle's entry.
  SessionGraphError registerClipAudioImpl(ClipHandle handle, const std::string& file_path,
                                          const ClipMetadata* initialMetadata);
  /// Issue the handle's only valid preparation ticket.
  SessionGraphError beginPreparation(ClipHandle handle, ClipPreparationTicket& ticket);
  /// Open, hash and decode or prime a file for a ticket. Any thread; no lock held over file work.
  SessionGraphError prepareMedia(const ClipPreparationTicket& ticket, const std::string& file_path,
                                 const ClipMetadata* metadata,
                                 std::shared_ptr<PreparedClipMedia>& prepared);
  /// Publish prepared media as its handle's entry if the ticket is still current.
  SessionGraphError commitPrepared(const std::shared_ptr<PreparedClipMedia>& prepared);
  /// Make the handle's outstanding ticket stale. Caller holds mutex().
  void dropPreparationLocked(ClipHandle handle) {
    pendingPreparations_.erase(handle);
  }
  SessionGraphError validateClipMetadataFields(const AudioFileMetadata& file,
                                               const ClipMetadata& metadata,
                                               int64_t& trimOut) const;
  static void applyClipMetadata(Entry& entry, const ClipMetadata& metadata, int64_t trimOut);

  /// Build or re-prime the clip's playback source. Caller holds the entry's mutex, never the
  /// registry mutex.
  SessionGraphError
  ensurePreparedSourceLocked(Entry& entry,
                             StreamingClipSource::PrimeReservation* reservation = nullptr);

  /// Pin the restart working set of a clip whose voices may be live: the first-render window at
  /// the program start, held as the loop anchor until the next start or restart, a trim, loop or
  /// metadata update, or unregistration. A source that does not exist yet is prepared normally.
  /// Non-streaming sources are always resident and need no pin. Caller holds the entry's mutex,
  /// never the registry mutex.
  SessionGraphError pinRestartWindowLocked(Entry& entry);
  void retainSourceCommand(SourceCommandLifetime* lifetime) noexcept;
  void releaseSourceCommand(SourceCommandLifetime* lifetime) noexcept;
  void retainActiveSource(SourceCommandLifetime* lifetime) noexcept;
  void releaseActiveSource(SourceCommandLifetime* lifetime) noexcept;
  void setPreparedSourceMaxFrames(int64_t maxFrames) noexcept;
  int64_t preparedSourceMaxFrames() const noexcept;

  /// Session defaults applied to newly registered clips. Guarded by the
  /// registry mutex, exactly like the controller's session-default storage.
  void setSessionDefaults(const SessionDefaults& defaults);
  SessionDefaults getSessionDefaults() const;

  /// Output count the Discrete registration rule checks against. Caller holds mutex().
  void setOutputChannelsLocked(uint32_t outputChannels) noexcept {
    m_outputChannels = outputChannels;
  }

  /// Stop and join the streaming worker before releasing any registered source.
  void shutdown() noexcept;

private:
  /// The stream worker, created on first use. Takes the registry lock.
  MediaStreamWorker& streamWorker();

  /// Open and fingerprint a file once, at the engine rate. File I/O: caller holds no lock.
  SessionGraphError openMedia(const std::string& file_path, OpenedClipMedia& opened) const;

  /// Field and clip-DSP validation of a registration's initial metadata. Caller holds no lock.
  SessionGraphError validateInitialMetadata(const AudioFileMetadata& file,
                                            const ClipMetadata& metadata) const;

  /// Build a playback source ready at `start`: the whole file decoded, or a streaming source
  /// attached to the worker and primed. File I/O: caller never holds mutex_.
  SessionGraphError buildSource(const std::shared_ptr<IAudioFileReader>& reader,
                                const AudioFileMetadata& file, int64_t start, bool loopEnabled,
                                StreamingClipSource::PrimeReservation* reservation,
                                std::shared_ptr<IClipSource>& source);

  /// Make a streaming source ready to play from `start`: its loop anchor, then either the command
  /// prime a start carries or the steady window. Waits on the stream worker.
  SessionGraphError primeStreaming(StreamingClipSource& streaming, int64_t start, bool loopEnabled,
                                   StreamingClipSource::PrimeReservation* reservation) const;

  /// Admit an opened file against the current output count and group widths and insert its entry.
  /// Caller holds mutex_. `opened` is consumed only on OK.
  SessionGraphError publishEntryLocked(ClipHandle handle, OpenedClipMedia&& opened,
                                       std::shared_ptr<IClipSource> source,
                                       const ClipMetadata* initialMetadata);

  uint32_t m_sampleRate;
  uint32_t m_numGroups;
  uint32_t m_maxSourceChannels;
  uint32_t m_outputChannels;
  SourceChannelPolicy m_sourceChannelPolicy;
  size_t m_firstRenderFrames;
  // Routing-group output widths published by the transport. Read-only here:
  // a metadata batch is validated against the group's current width.
  const std::atomic<uint16_t>* m_groupOutputWidths{nullptr};
  SessionDefaults m_sessionDefaults;

  mutable std::mutex mutex_;
  std::unordered_map<ClipHandle, std::shared_ptr<Entry>> entries_; // guarded by mutex_
  // Serial of each handle's current preparation ticket. Guarded by mutex_.
  std::unordered_map<ClipHandle, uint64_t> pendingPreparations_;
  uint64_t nextPreparationSerial_{1};

  // Streaming-source machinery. The worker thread is created
  // lazily when the first streaming source is prepared (short-clip-only hosts
  // never spawn it). kDefaultPreparedSourceMaxFrames ≈ 30s @ 48k: below
  // it, clips decode fully to memory (soundboard case, ~11.5 MB stereo max);
  // above it, they stream through a fixed page ring (long beds, songs).
  static constexpr int64_t kDefaultPreparedSourceMaxFrames = 48000ll * 30;
  std::atomic<int64_t> preparedSourceMaxFrames_{kDefaultPreparedSourceMaxFrames};
  std::unique_ptr<MediaStreamWorker> streamWorker_; // guarded by mutex_
};

/// True when a speaker patch matches the clip's channel layout and the file's
/// channel count.
bool isValidSpeakerPatch(ChannelLayout layout, uint8_t patchSize,
                         const std::array<Speaker, 8>& patch, uint16_t fileChannels);

/// True when a registered clip can start: its source layout is set and its speaker patch is
/// valid.
inline bool hasStartableSourceLayout(const ClipSourceRegistry::Entry& e) {
  return e.sourceLayout != ChannelLayout::Unspecified &&
         isValidSpeakerPatch(e.sourceLayout, e.speakerPatchSize, e.speakerPatch,
                             e.metadata.num_channels);
}

} // namespace orpheus
