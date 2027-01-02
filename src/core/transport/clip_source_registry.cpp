// SPDX-License-Identifier: MIT
#include "clip_source_registry.h"

#include "audio_io/resampling_audio_file_reader.h" // SRC decorator

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <optional>

namespace orpheus {

namespace {

std::optional<ChannelFormat> standardChannelFormat(ChannelLayout layout) {
  switch (layout) {
  case ChannelLayout::Mono:
    return ChannelFormat::Mono();
  case ChannelLayout::Stereo:
    return ChannelFormat::Stereo();
  case ChannelLayout::LCR:
    return ChannelFormat::LCR();
  case ChannelLayout::Quad:
    return ChannelFormat::Quad();
  case ChannelLayout::Surround_5_0:
    return ChannelFormat::Surround50();
  case ChannelLayout::Surround_5_1:
    return ChannelFormat::Surround51();
  case ChannelLayout::Surround_7_1:
    return ChannelFormat::Surround71();
  case ChannelLayout::SMPTE_51_ST:
    return ChannelFormat::SMPTE51Stereo();
  case ChannelLayout::SMPTE_51_LTRT:
    return ChannelFormat::SMPTE51MatrixStereo();
  default:
    return std::nullopt;
  }
}

std::optional<ChannelFormat> inferUnambiguousChannelFormat(uint16_t channels) {
  switch (channels) {
  case 1:
    return ChannelFormat::Mono();
  case 2:
    return ChannelFormat::Stereo();
  case 3:
    return ChannelFormat::LCR();
  case 4:
    return ChannelFormat::Quad();
  case 5:
    return ChannelFormat::Surround50();
  case 6:
    return ChannelFormat::Surround51();
  default:
    return std::nullopt;
  }
}

} // namespace

bool isValidSpeakerPatch(ChannelLayout layout, uint8_t patchSize,
                         const std::array<Speaker, 8>& patch, uint16_t fileChannels) {
  if (layout == ChannelLayout::Unspecified) {
    return patchSize == 0;
  }
  if (fileChannels == 0 || fileChannels > patch.size() || patchSize != fileChannels) {
    return false;
  }
  for (size_t channel = 0; channel < patchSize; ++channel) {
    if (patch[channel] == Speaker::None) {
      return false;
    }
    for (size_t earlier = 0; earlier < channel; ++earlier) {
      if (patch[channel] == patch[earlier]) {
        return false;
      }
    }
  }

  if (layout == ChannelLayout::Custom) {
    return true;
  }
  const auto standard = standardChannelFormat(layout);
  if (!standard.has_value() || standard->num_channels != fileChannels) {
    return false;
  }
  return std::equal(patch.begin(), patch.begin() + patchSize, standard->channel_map.begin());
}

ClipSourceRegistry::ClipSourceRegistry(uint32_t sampleRate, const TransportConfig& config,
                                       const std::atomic<uint16_t>* groupOutputWidths) noexcept
    : m_sampleRate(sampleRate), m_numGroups(config.numGroups),
      m_maxSourceChannels(config.maxSourceChannels), m_outputChannels(config.outputChannels),
      m_sourceChannelPolicy(config.sourceChannelPolicy),
      m_firstRenderFrames(firstRenderFrames(config.maxBlockFrames)),
      m_groupOutputWidths(groupOutputWidths) {}

void ClipSourceRegistry::setPreparedSourceMaxFrames(int64_t maxFrames) noexcept {
  preparedSourceMaxFrames_.store(maxFrames, std::memory_order_relaxed);
}

int64_t ClipSourceRegistry::preparedSourceMaxFrames() const noexcept {
  return preparedSourceMaxFrames_.load(std::memory_order_relaxed);
}

ClipSourceRegistry::LockedEntry ClipSourceRegistry::lockEntry(ClipHandle handle) const {
  LockedEntry locked;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(handle);
    if (it == entries_.end()) {
      return locked;
    }
    locked.entry_ = it->second;
  }
  locked.lock_ = std::unique_lock<std::mutex>(locked.entry_->mutex);
  if (locked.entry_->retired) {
    return {};
  }
  return locked;
}

MediaStreamWorker& ClipSourceRegistry::streamWorker() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!streamWorker_) {
    streamWorker_ = std::make_unique<MediaStreamWorker>();
  }
  return *streamWorker_;
}

void ClipSourceRegistry::setSessionDefaults(const SessionDefaults& defaults) {
  std::lock_guard<std::mutex> lock(mutex_);
  m_sessionDefaults = defaults;
}

SessionDefaults ClipSourceRegistry::getSessionDefaults() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return m_sessionDefaults;
}

void ClipSourceRegistry::shutdown() noexcept {
  // Stop and join the worker before any registered source is released: the
  // worker is the only other thread that touches those sources.
  streamWorker_.reset();
}

void ClipSourceRegistry::retainSourceCommand(SourceCommandLifetime* lifetime) noexcept {
  if (lifetime) {
    lifetime->unread.fetch_add(1, std::memory_order_relaxed);
  }
}

void ClipSourceRegistry::releaseSourceCommand(SourceCommandLifetime* lifetime) noexcept {
  if (lifetime) {
    const uint32_t previous = lifetime->unread.fetch_sub(1, std::memory_order_release);
    assert(previous > 0);
    static_cast<void>(previous);
  }
}

void ClipSourceRegistry::retainActiveSource(SourceCommandLifetime* lifetime) noexcept {
  if (lifetime) {
    lifetime->active_voices.fetch_add(1, std::memory_order_relaxed);
  }
}

void ClipSourceRegistry::releaseActiveSource(SourceCommandLifetime* lifetime) noexcept {
  if (lifetime) {
    const uint32_t previous = lifetime->active_voices.fetch_sub(1, std::memory_order_release);
    assert(previous > 0);
    static_cast<void>(previous);
  }
}

SessionGraphError ClipSourceRegistry::registerClipAudioImpl(ClipHandle handle,
                                                            const std::string& file_path,
                                                            const ClipMetadata* initialMetadata) {
  if (handle == 0) {
    return SessionGraphError::InvalidHandle;
  }

  if (file_path.empty()) {
    return SessionGraphError::InvalidParameter;
  }

  {
    // Refuse a taken handle before any file work. Publication checks again.
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.find(handle) != entries_.end()) {
      return SessionGraphError::NotReady;
    }
  }

  OpenedClipMedia opened;
  const SessionGraphError openResult = openMedia(file_path, opened);
  if (openResult != SessionGraphError::OK) {
    return openResult;
  }
  if (initialMetadata != nullptr) {
    const SessionGraphError validation = validateInitialMetadata(opened.metadata, *initialMetadata);
    if (validation != SessionGraphError::OK) {
      return validation;
    }
  }

  std::lock_guard<std::mutex> lock(mutex_);
  return publishEntryLocked(handle, std::move(opened), nullptr, initialMetadata);
}

SessionGraphError ClipSourceRegistry::beginPreparation(ClipHandle handle,
                                                       ClipPreparationTicket& ticket) {
  ticket = {};
  if (handle == 0) {
    return SessionGraphError::InvalidHandle;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (entries_.find(handle) != entries_.end()) {
    return SessionGraphError::NotReady;
  }
  const uint64_t serial = nextPreparationSerial_++;
  pendingPreparations_[handle] = serial;
  ticket = {handle, serial};
  return SessionGraphError::OK;
}

SessionGraphError ClipSourceRegistry::prepareMedia(const ClipPreparationTicket& ticket,
                                                   const std::string& file_path,
                                                   const ClipMetadata* metadata,
                                                   std::shared_ptr<PreparedClipMedia>& prepared) {
  prepared.reset();
  if (ticket.handle == 0) {
    return SessionGraphError::InvalidHandle;
  }
  if (ticket.serial == 0 || file_path.empty()) {
    return SessionGraphError::InvalidParameter;
  }
  bool loopEnabled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto pending = pendingPreparations_.find(ticket.handle);
    if (pending == pendingPreparations_.end() || pending->second != ticket.serial) {
      return SessionGraphError::PreparationSuperseded;
    }
    loopEnabled = m_sessionDefaults.loopEnabled;
  }

  auto result = std::make_shared<PreparedClipMedia>();
  result->ticket = ticket;
  result->owner = this;
  const SessionGraphError opened = openMedia(file_path, result->media);
  if (opened != SessionGraphError::OK) {
    return opened;
  }
  int64_t start = 0;
  if (metadata != nullptr) {
    const SessionGraphError validation = validateInitialMetadata(result->media.metadata, *metadata);
    if (validation != SessionGraphError::OK) {
      return validation;
    }
    result->hasMetadata = true;
    result->metadata = *metadata;
    start = programStartSample(metadata->trimInSamples, metadata->segmentCount, metadata->segments);
    loopEnabled = metadata->loopEnabled;
  }
  const SessionGraphError built = buildSource(result->media.reader, result->media.metadata, start,
                                              loopEnabled, nullptr, result->source);
  if (built != SessionGraphError::OK) {
    return built;
  }
  prepared = std::move(result);
  return SessionGraphError::OK;
}

SessionGraphError
ClipSourceRegistry::commitPrepared(const std::shared_ptr<PreparedClipMedia>& prepared) {
  if (!prepared || prepared->owner != this) {
    return SessionGraphError::InvalidParameter;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (prepared->committed) {
    return SessionGraphError::InvalidParameter;
  }
  const auto pending = pendingPreparations_.find(prepared->ticket.handle);
  if (pending == pendingPreparations_.end() || pending->second != prepared->ticket.serial) {
    return SessionGraphError::PreparationSuperseded;
  }
  const SessionGraphError published =
      publishEntryLocked(prepared->ticket.handle, std::move(prepared->media), prepared->source,
                         prepared->hasMetadata ? &prepared->metadata : nullptr);
  if (published == SessionGraphError::OK) {
    prepared->committed = true;
    prepared->media = {};
    prepared->source.reset();
  }
  return published;
}

SessionGraphError ClipSourceRegistry::openMedia(const std::string& file_path,
                                                OpenedClipMedia& opened) const {
  std::shared_ptr<IAudioFileReader> reader = createAudioFileReader();
  auto result = reader->open(file_path);
  if (!result.isOk()) {
    fprintf(stderr, "TransportController: AudioFileReader::open('%s') failed with error %d\n",
            file_path.c_str(), (int)result.error);
    return result.error;
  }

  // If the file's sample rate differs from the engine rate, wrap the
  // reader in a deterministic polyphase resampler so it plays at correct pitch.
  // The decorator presents metadata/positions in the ENGINE-rate timeline, so
  // trims/fades/cues stay sample-accurate against the transport.
  if (result.value.sample_rate != m_sampleRate) {
    auto resampling = std::make_shared<ResamplingAudioFileReader>(std::move(reader), m_sampleRate);
    result = resampling->adoptOpenInner(result.value);
    if (!result.isOk()) {
      return result.error;
    }
    reader = std::move(resampling);
  }
  if (result.value.num_channels == 0 || result.value.num_channels > m_maxSourceChannels) {
    return SessionGraphError::InvalidParameter;
  }
  opened.reader = std::move(reader);
  opened.metadata = std::move(result.value);
  return SessionGraphError::OK;
}

SessionGraphError ClipSourceRegistry::validateInitialMetadata(const AudioFileMetadata& file,
                                                              const ClipMetadata& metadata) const {
  int64_t trimOut = 0;
  const SessionGraphError validation = validateClipMetadataFields(file, metadata, trimOut);
  if (validation != SessionGraphError::OK) {
    return validation;
  }
  ClipDspProcessor preparedDsp;
  if (preparedDsp.prepare(metadata.dsp, m_sampleRate, file.num_channels) !=
      ClipDspValidationError::OK) {
    return SessionGraphError::InvalidParameter;
  }
  return SessionGraphError::OK;
}

SessionGraphError ClipSourceRegistry::publishEntryLocked(ClipHandle handle,
                                                         OpenedClipMedia&& opened,
                                                         std::shared_ptr<IClipSource> source,
                                                         const ClipMetadata* initialMetadata) {
  if (entries_.find(handle) != entries_.end()) {
    // Registration is a clean-cutover operation: callers must stop, drain,
    // and unregister before supplying replacement media for a handle.
    return SessionGraphError::NotReady;
  }
  if (m_sourceChannelPolicy == SourceChannelPolicy::Discrete &&
      opened.metadata.num_channels > m_outputChannels) {
    return SessionGraphError::InvalidParameter;
  }
  // Group widths can change until this lock is taken, so the metadata is admitted here. Every
  // refusal comes before the media moves: a refused file is closed by the caller, not under the
  // registry lock.
  int64_t trimOut = 0;
  if (initialMetadata != nullptr) {
    const auto validation = validateClipMetadataFields(opened.metadata, *initialMetadata, trimOut);
    if (validation != SessionGraphError::OK) {
      return validation;
    }
  }

  std::shared_ptr<Entry> created;
  try {
    created = std::make_shared<Entry>();
    created->commandLifetime = std::make_unique<SourceCommandLifetime>();
  } catch (const std::bad_alloc&) {
    return SessionGraphError::InternalError;
  }
  Entry& entry = *created;
  entry.reader = std::move(opened.reader);
  entry.metadata = std::move(opened.metadata);
  entry.source = std::move(source);

  if (const auto inferred = inferUnambiguousChannelFormat(entry.metadata.num_channels)) {
    entry.sourceLayout = inferred->layout;
    entry.speakerPatchSize = inferred->num_channels;
    std::copy_n(inferred->channel_map.begin(), inferred->num_channels, entry.speakerPatch.begin());
  }
  const double clipDurationSeconds =
      static_cast<double>(entry.metadata.duration_samples) / static_cast<double>(m_sampleRate);
  entry.stopFadeOutSeconds = std::min(m_sessionDefaults.stopFadeOutSeconds, clipDurationSeconds);
  entry.stopFadeOutCurve = m_sessionDefaults.stopFadeOutCurve;

  // Apply session defaults to new clip
  entry.muted = m_sessionDefaults.muted;
  entry.pan = m_sessionDefaults.pan;
  entry.playbackRate = m_sessionDefaults.playbackRate;
  entry.playDelaySeconds = m_sessionDefaults.playDelaySeconds;
  entry.fadeInSeconds = m_sessionDefaults.fadeInSeconds;
  entry.fadeOutSeconds = m_sessionDefaults.fadeOutSeconds;
  entry.fadeInCurve = m_sessionDefaults.fadeInCurve;
  entry.fadeOutCurve = m_sessionDefaults.fadeOutCurve;
  entry.loopEnabled = m_sessionDefaults.loopEnabled;
  entry.stopOthersOnPlay = m_sessionDefaults.stopOthersOnPlay;
  entry.gainDb = m_sessionDefaults.gainDb;

  // Trim points default to full file duration. Use entry.metadata (engine-rate
  // for resampled files) so trims are in the same timeline as the transport.
  entry.trimInSamples = 0;
  entry.trimOutSamples = entry.metadata.duration_samples;

  if (initialMetadata != nullptr) {
    applyClipMetadata(entry, *initialMetadata, trimOut);
  }

  entries_.emplace(handle, std::move(created));
  dropPreparationLocked(handle);

  return SessionGraphError::OK;
}

SessionGraphError ClipSourceRegistry::validateClipMetadataFields(const AudioFileMetadata& file,
                                                                 const ClipMetadata& metadata,
                                                                 int64_t& trimOut) const {
  const int64_t fileDurationSamples = file.duration_samples;
  const uint16_t fileChannels = file.num_channels;
  trimOut = metadata.trimOutSamples == 0 ? fileDurationSamples : metadata.trimOutSamples;
  if (metadata.trimInSamples < 0 || metadata.trimInSamples >= fileDurationSamples ||
      trimOut <= metadata.trimInSamples || trimOut > fileDurationSamples) {
    return SessionGraphError::InvalidClipTrimPoints;
  }
  if (metadata.segmentCount > kMaxClipPlaybackSegments)
    return SessionGraphError::InvalidParameter;
  for (uint32_t index = 0; index < metadata.segmentCount; ++index) {
    const auto& segment = metadata.segments[index];
    if (segment.startSample < metadata.trimInSamples || segment.endSample <= segment.startSample ||
        segment.endSample > trimOut || segment.repeatCount == 0 ||
        segment.repeatCount > kMaxClipSegmentRepeatCount) {
      return SessionGraphError::InvalidParameter;
    }
  }

  const int64_t clipDuration = trimOut - metadata.trimInSamples;
  const double clipDurationSeconds =
      static_cast<double>(clipDuration) / static_cast<double>(m_sampleRate);
  if (metadata.fadeInSeconds < 0.0 || metadata.fadeInSeconds > clipDurationSeconds ||
      metadata.fadeOutSeconds < 0.0 || metadata.fadeOutSeconds > clipDurationSeconds ||
      !std::isfinite(metadata.stopFadeOutSeconds) || metadata.stopFadeOutSeconds < 0.0 ||
      metadata.stopFadeOutSeconds > clipDurationSeconds) {
    return SessionGraphError::InvalidFadeDuration;
  }

  if (!std::isfinite(metadata.gainDb) || !std::isfinite(metadata.pan) || metadata.pan < -1.0f ||
      metadata.pan > 1.0f || !std::isfinite(metadata.playbackRate) ||
      metadata.playbackRate < 0.25 || metadata.playbackRate > 4.0 ||
      !std::isfinite(metadata.playDelaySeconds) || metadata.playDelaySeconds < 0.0 ||
      metadata.playDelaySeconds > 99.9) {
    return SessionGraphError::InvalidParameter;
  }
  if (metadata.routingGroup >= m_numGroups ||
      fileChannels > m_groupOutputWidths[metadata.routingGroup].load(std::memory_order_acquire)) {
    return SessionGraphError::InvalidParameter;
  }
  if (!isValidSpeakerPatch(metadata.sourceLayout, metadata.speakerPatchSize, metadata.speakerPatch,
                           fileChannels)) {
    return SessionGraphError::InvalidParameter;
  }
  return SessionGraphError::OK;
}

void ClipSourceRegistry::applyClipMetadata(Entry& entry, const ClipMetadata& metadata,
                                           int64_t trimOut) {
  entry.trimInSamples = metadata.trimInSamples;
  entry.trimOutSamples = trimOut;
  entry.fadeInSeconds = metadata.fadeInSeconds;
  entry.fadeOutSeconds = metadata.fadeOutSeconds;
  entry.fadeInCurve = metadata.fadeInCurve;
  entry.fadeOutCurve = metadata.fadeOutCurve;
  entry.stopFadeOutSeconds = metadata.stopFadeOutSeconds;
  entry.stopFadeOutCurve = metadata.stopFadeOutCurve;
  entry.loopEnabled = metadata.loopEnabled;
  entry.stopOthersOnPlay = metadata.stopOthersOnPlay;
  entry.voiceMode = metadata.voiceMode;
  entry.gainDb = metadata.gainDb;
  entry.muted = metadata.muted;
  entry.pan = metadata.pan;
  entry.playbackRate = metadata.playbackRate;
  entry.playDelaySeconds = metadata.playDelaySeconds;
  entry.routingGroup = metadata.routingGroup;
  entry.sourceLayout = metadata.sourceLayout;
  entry.speakerPatchSize = metadata.speakerPatchSize;
  entry.speakerPatch = metadata.speakerPatch;
  entry.segmentCount = metadata.segmentCount;
  entry.segments = metadata.segments;
  entry.dsp = metadata.dsp;
}

SessionGraphError
ClipSourceRegistry::ensurePreparedSourceLocked(Entry& entry,
                                               StreamingClipSource::PrimeReservation* reservation) {
  // Build the realtime playback source on the CONTROL thread. All
  // decode/resample/file I/O happens here (or on the stream worker) - the
  // audio thread only ever memcpy-reads the published source.
  const int64_t start = programStartSample(entry.trimInSamples, entry.segmentCount, entry.segments);
  if (!entry.source) {
    return buildSource(entry.reader, entry.metadata, start, entry.loopEnabled, reservation,
                       entry.source);
  }
  if (auto* streaming = dynamic_cast<StreamingClipSource*>(entry.source.get())) {
    return primeStreaming(*streaming, start, entry.loopEnabled, reservation);
  }
  return SessionGraphError::OK;
}

SessionGraphError
ClipSourceRegistry::primeStreaming(StreamingClipSource& streaming, int64_t start, bool loopEnabled,
                                   StreamingClipSource::PrimeReservation* reservation) const {
  StreamingClipSource::LoopAnchorTransition transition{};
  SessionGraphError result =
      streaming.prepareLoopAnchorTransition(start, m_firstRenderFrames, loopEnabled, transition);
  if (result != SessionGraphError::OK) {
    return result;
  }
  if (reservation != nullptr) {
    result = streaming.primeForCommand(start, m_firstRenderFrames, *reservation);
    if (result == SessionGraphError::NotReady) {
      // The command pool cannot hold the whole window: keep the one-frame prime.
      result = streaming.primeForCommand(start, 1, *reservation);
    }
  } else {
    result = streaming.prefill(start);
  }
  if (result != SessionGraphError::OK) {
    streaming.rollbackLoopAnchorTransition(transition);
    return result;
  }
  streaming.commitLoopAnchorTransition(transition);
  return SessionGraphError::OK;
}

SessionGraphError
ClipSourceRegistry::buildSource(const std::shared_ptr<IAudioFileReader>& reader,
                                const AudioFileMetadata& file, int64_t start, bool loopEnabled,
                                StreamingClipSource::PrimeReservation* reservation,
                                std::shared_ptr<IClipSource>& source) {
  const uint16_t numChannels = file.num_channels;
  if (!reader || !reader->isOpen() || numChannels == 0 || numChannels > m_maxSourceChannels) {
    return SessionGraphError::NotReady;
  }

  const int64_t lengthFrames = file.duration_samples;
  if (lengthFrames <= preparedSourceMaxFrames()) {
    // Short clip: decode the whole file (engine-rate; the reader is already
    // wrapped in the resampler when rates differ).
    auto decoded = PreparedClipSource::decode(*reader, numChannels, lengthFrames);
    if (!decoded) {
      return SessionGraphError::InternalError;
    }
    source = std::move(decoded);
    return SessionGraphError::OK;
  }

  // Attach before handing the source out. If any preparation step fails, only
  // the worker's weak reference remains and the source is destroyed.
  auto streaming = std::make_shared<StreamingClipSource>(reader, numChannels, lengthFrames);
  streamWorker().attach(streaming);
  streaming->setDemand(start);
  const SessionGraphError result = primeStreaming(*streaming, start, loopEnabled, reservation);
  if (result != SessionGraphError::OK) {
    return result;
  }
  source = std::move(streaming);
  return SessionGraphError::OK;
}

SessionGraphError ClipSourceRegistry::pinRestartWindowLocked(Entry& entry) {
  if (!entry.source) {
    return ensurePreparedSourceLocked(entry);
  }
  auto streaming = std::dynamic_pointer_cast<StreamingClipSource>(entry.source);
  if (!streaming) {
    return SessionGraphError::OK;
  }
  StreamingClipSource::LoopAnchorTransition transition{};
  const SessionGraphError result = streaming->prepareLoopAnchorTransition(
      programStartSample(entry.trimInSamples, entry.segmentCount, entry.segments),
      m_firstRenderFrames, true, transition);
  if (result != SessionGraphError::OK) {
    return result;
  }
  streaming->commitLoopAnchorTransition(transition);
  return SessionGraphError::OK;
}

} // namespace orpheus
