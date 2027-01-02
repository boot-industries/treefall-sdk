// SPDX-License-Identifier: MIT
#include <orpheus/clip_source.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstring>
#include <utility>

namespace orpheus {

namespace {

int64_t steadyNowNs() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

} // namespace

// ============================================================================
// PreparedClipSource
// ============================================================================

PreparedClipSource::PreparedClipSource(std::vector<float> pcm, uint16_t numChannels,
                                       int64_t lengthFrames)
    : m_pcm(std::move(pcm)), m_numChannels(numChannels), m_lengthFrames(lengthFrames) {}

std::shared_ptr<PreparedClipSource>
PreparedClipSource::decode(IAudioFileReader& reader, uint16_t numChannels, int64_t lengthFrames) {
  if (numChannels == 0 || lengthFrames < 0) {
    return nullptr;
  }

  std::vector<float> pcm(static_cast<size_t>(lengthFrames) * numChannels, 0.0f);

  if (reader.seek(0) != SessionGraphError::OK) {
    return nullptr;
  }

  // Chunked sequential decode (background thread; blocking I/O is fine here).
  constexpr size_t kChunkFrames = 65536;
  int64_t framesDecoded = 0;
  while (framesDecoded < lengthFrames) {
    const size_t want = static_cast<size_t>(
        std::min<int64_t>(static_cast<int64_t>(kChunkFrames), lengthFrames - framesDecoded));
    float* dest = pcm.data() + static_cast<size_t>(framesDecoded) * numChannels;
    auto result = reader.readSamples(dest, want);
    if (!result.isOk() || result.value != want) {
      return nullptr;
    }
    framesDecoded += static_cast<int64_t>(result.value);
  }

  return std::shared_ptr<PreparedClipSource>(
      new PreparedClipSource(std::move(pcm), numChannels, lengthFrames));
}

bool PreparedClipSource::read(int64_t pos, float* dest, size_t frames, size_t& framesRead) {
  framesRead = 0;
  if (pos < 0 || pos >= m_lengthFrames) {
    return true; // valid read of zero frames (EOF / out of range)
  }
  const int64_t available = m_lengthFrames - pos;
  const size_t toCopy =
      static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(frames), available));
  std::memcpy(dest, m_pcm.data() + static_cast<size_t>(pos) * m_numChannels,
              toCopy * m_numChannels * sizeof(float));
  framesRead = toCopy;
  return true;
}

// ============================================================================
// StreamingClipSource
// ============================================================================

StreamingClipSource::StreamingClipSource(std::shared_ptr<IAudioFileReader> reader,
                                         uint16_t numChannels, int64_t lengthFrames)
    : m_reader(std::move(reader)), m_numChannels(numChannels), m_lengthFrames(lengthFrames) {
  for (auto& page : m_pages) {
    page.data.assign(kPageFrames * m_numChannels, 0.0f);
  }
}

bool StreamingClipSource::copyFromResidentPage(int64_t pos, float* dest, size_t frames) {
  const int64_t pageStart = alignDown(pos);
  for (auto& page : m_pages) {
    if (page.start.load(std::memory_order_acquire) != pageStart ||
        !acquireTransientReadPin(page, pageStart)) {
      continue;
    }

    const size_t offset = static_cast<size_t>(pos - pageStart);
    std::memcpy(dest, page.data.data() + offset * m_numChannels,
                frames * m_numChannels * sizeof(float));
    releaseReadyPin(page);
    return true;
  }
  return false;
}

bool StreamingClipSource::acquireTransientReadPin(Page& page, int64_t expectedStart) noexcept {
  if (page.start.load(std::memory_order_acquire) != expectedStart) {
    return false;
  }
  uint32_t observed = page.guard.load(std::memory_order_acquire);
  for (unsigned attempt = 0; attempt < 8 && observed < kClaimed - 1; ++attempt) {
    if (!page.guard.compare_exchange_weak(observed, observed + 1, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
      continue;
    }
    if (page.start.load(std::memory_order_acquire) == expectedStart) {
      return true;
    }
    releaseReadyPin(page);
    return false;
  }
  return false;
}

void StreamingClipSource::releaseReadyPin(Page& page) noexcept {
  const uint32_t observed = page.guard.load(std::memory_order_acquire);
  assert(observed > 0 && observed < kClaimed);
  if (observed == 0 || observed >= kClaimed) {
    return;
  }
  const uint32_t previous = page.guard.fetch_sub(1, std::memory_order_acq_rel);
  assert(previous > 0 && previous < kClaimed);
  static_cast<void>(previous);
}

void StreamingClipSource::computeVoiceWindowPages(
    const VoiceDemand* demands, size_t count,
    std::array<uint8_t, kMaxVoiceDemands>& pages) const noexcept {
  static_assert(kMaxVoiceDemands <= UINT8_MAX, "window ranks are stored in the plan bytes");
  constexpr size_t kBudget = kWindowPages;
  count = std::min(count, kMaxVoiceDemands);

  // First pass: store each voice's window rank in its plan byte. Voices share a window only
  // when they read the same pages: same cursor page, same window length and same hop.
  std::array<ProgramShape, kMaxVoiceDemands> shapes;
  size_t windows = 0;
  for (size_t voice = 0; voice < count; ++voice) {
    shapes[voice] = programShape(demands[voice]);
    size_t rank = windows;
    for (size_t earlier = 0; earlier < voice; ++earlier) {
      if (shapes[earlier] == shapes[voice]) {
        rank = pages[earlier];
        break;
      }
    }
    if (rank == windows) {
      ++windows;
    }
    pages[voice] = static_cast<uint8_t>(rank);
  }
  if (windows == 0) {
    return;
  }

  // Second pass: replace each rank with its window's share of the budget.
  const size_t base = kBudget / windows;
  const size_t remainder = kBudget % windows;
  for (size_t voice = 0; voice < count; ++voice) {
    pages[voice] = static_cast<uint8_t>(base + (pages[voice] < remainder ? 1u : 0u));
  }
}

StreamingClipSource::ProgramShape
StreamingClipSource::programShape(const VoiceDemand& demand) const noexcept {
  ProgramShape shape;
  shape.current = alignDown(std::max<int64_t>(0, demand.position));
  // The read interpolates one frame past windowEnd - 1, so the window's last page is the one
  // holding frame windowEnd (clamped to the clip).
  const int64_t lastFrame = std::max<int64_t>(0, std::min(demand.windowEnd, m_lengthFrames - 1));
  const int64_t lastLinear = std::max(shape.current, alignDown(lastFrame));
  shape.linear =
      static_cast<size_t>((lastLinear - shape.current) / static_cast<int64_t>(kPageFrames)) + 1;
  if (demand.jumpTarget >= 0 && m_lengthFrames > 0) {
    shape.hop = alignDown(std::min(demand.jumpTarget, m_lengthFrames - 1));
  }
  return shape;
}

int64_t StreamingClipSource::programPageStart(const VoiceDemand& demand,
                                              size_t ahead) const noexcept {
  const ProgramShape shape = programShape(demand);
  const int64_t page = static_cast<int64_t>(kPageFrames);
  int64_t start = -1;
  if (ahead < shape.linear) {
    start = shape.current + static_cast<int64_t>(ahead) * page;
  } else if (shape.hop >= 0) {
    start = shape.hop + static_cast<int64_t>(ahead - shape.linear) * page;
  }
  return start >= 0 && start < m_lengthFrames ? start : -1;
}

void StreamingClipSource::beginVoiceDemands() noexcept {
  m_voiceDemandCount = 0;
}

size_t StreamingClipSource::addVoiceDemand(int64_t position, int64_t windowEnd,
                                           int64_t jumpTarget) noexcept {
  assert(m_voiceDemandCount < kMaxVoiceDemands);
  if (m_voiceDemandCount >= kMaxVoiceDemands) {
    return kMaxVoiceDemands;
  }
  const size_t index = m_voiceDemandCount++;
  m_voiceDemands[index] = VoiceDemand{position, windowEnd, jumpTarget};
  return index;
}

void StreamingClipSource::refreshVoicePagePins() noexcept {
  uint16_t desiredMask = 0;
  if (m_voiceDemandCount != 0) {
    for (size_t index = kWindowPages; index < kNumPages; ++index) {
      const int64_t start = m_pages[index].start.load(std::memory_order_acquire);
      if (start >= 0 && keepsPage(start, m_demand.load(std::memory_order_relaxed))) {
        desiredMask |= static_cast<uint16_t>(uint16_t{1} << index);
      }
    }
  }

  uint16_t ownedMask = static_cast<uint16_t>(m_voiceDemandPagePinMask & desiredMask);
  for (size_t index = kWindowPages; index < kNumPages; ++index) {
    const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
    if ((desiredMask & bit) == 0 || (ownedMask & bit) != 0) {
      continue;
    }
    Page& page = m_pages[index];
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
      const int64_t start = page.start.load(std::memory_order_acquire);
      if (start < 0 || !keepsPage(start, m_demand.load(std::memory_order_relaxed))) {
        break;
      }
      uint32_t observed = page.guard.load(std::memory_order_acquire);
      if (observed >= kClaimed - 1) {
        break;
      }
      if (!page.guard.compare_exchange_weak(observed, observed + 1, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
        continue;
      }
      if (page.start.load(std::memory_order_acquire) == start &&
          keepsPage(start, m_demand.load(std::memory_order_relaxed))) {
        ownedMask |= bit;
        break;
      }
      releaseReadyPin(page);
    }
  }

  const uint16_t releasedMask =
      static_cast<uint16_t>(m_voiceDemandPagePinMask & static_cast<uint16_t>(~ownedMask));
  for (size_t index = kWindowPages; index < kNumPages; ++index) {
    const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
    if ((releasedMask & bit) != 0) {
      releaseReadyPin(m_pages[index]);
    }
  }
  m_voiceDemandPagePinMask = ownedMask;
}

void StreamingClipSource::publishVoiceDemands() noexcept {
  // Derive the window plan from exactly the positions published below, then
  // keep command-pool pages owned by the live audio-side windows even if the
  // worker is concurrently reading the preceding coherent demand snapshot.
  computeVoiceWindowPages(m_voiceDemands.data(), m_voiceDemandCount, m_voiceWindowPlan);
  refreshVoicePagePins();
  const uint32_t active = m_activeVoiceDemandBuffer.load(std::memory_order_relaxed);
  uint32_t target = kVoiceDemandBufferCount;
  for (uint32_t offset = 1; offset < kVoiceDemandBufferCount; ++offset) {
    const uint32_t candidate = (active + offset) % kVoiceDemandBufferCount;
    VoiceDemandBuffer& buffer = m_voiceDemandBuffers[candidate];
    uint32_t expected = 0;
    if (buffer.access.compare_exchange_strong(
            expected, kVoiceDemandWriter, std::memory_order_acquire, std::memory_order_relaxed)) {
      target = candidate;
      break;
    }
  }
  if (target == kVoiceDemandBufferCount) {
    return;
  }

  VoiceDemandBuffer& buffer = m_voiceDemandBuffers[target];
  buffer.count = m_voiceDemandCount;
  for (size_t index = 0; index < m_voiceDemandCount; ++index) {
    buffer.demands[index] = m_voiceDemands[index];
  }
  buffer.access.store(0, std::memory_order_release);
  m_activeVoiceDemandBuffer.store(target, std::memory_order_release);
}

bool StreamingClipSource::readWorkerVoiceDemands(VoiceDemandSnapshot& snapshot) noexcept {
  constexpr size_t kSnapshotAttempts = 3;
  for (size_t attempt = 0; attempt < kSnapshotAttempts; ++attempt) {
    const size_t index = m_activeVoiceDemandBuffer.load(std::memory_order_acquire);
    if (index >= m_voiceDemandBuffers.size()) {
      return false;
    }
    VoiceDemandBuffer& buffer = m_voiceDemandBuffers[index];
    uint32_t observed = buffer.access.load(std::memory_order_acquire);
    if (observed >= kVoiceDemandWriter - 1 ||
        !buffer.access.compare_exchange_strong(observed, observed + 1, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
      continue;
    }

    if (m_activeVoiceDemandBuffer.load(std::memory_order_acquire) != index) {
      buffer.access.fetch_sub(1, std::memory_order_release);
      continue;
    }

    const size_t count = buffer.count;
    if (count > kMaxVoiceDemands) {
      buffer.access.fetch_sub(1, std::memory_order_release);
      return false;
    }
    snapshot.count = count;
    for (size_t voice = 0; voice < count; ++voice) {
      snapshot.demands[voice] = buffer.demands[voice];
    }
    buffer.access.fetch_sub(1, std::memory_order_release);
    return true;
  }
  return false;
}

bool StreamingClipSource::keepsPage(int64_t pageStart, int64_t fallbackPosition) const noexcept {
  const size_t count = m_voiceDemandCount;
  const int64_t page = static_cast<int64_t>(kPageFrames);
  // Must agree exactly with programPageStart(): the pages a voice keeps are the pages the worker
  // fills for it.
  const auto keepsDemand = [&](const VoiceDemand& demand, size_t pages) {
    if (pages == 0) {
      return false;
    }
    const size_t behind = pages >= 3 ? 1 : 0;
    const size_t forward = pages - behind;
    const ProgramShape shape = programShape(demand);
    if (behind != 0 && shape.current >= page && pageStart == shape.current - page) {
      return true;
    }
    const int64_t linearDelta = pageStart - shape.current;
    if (linearDelta >= 0 &&
        linearDelta < static_cast<int64_t>(std::min(forward, shape.linear)) * page) {
      return true;
    }
    if (shape.hop >= 0 && forward > shape.linear) {
      const int64_t hopDelta = pageStart - shape.hop;
      return hopDelta >= 0 && hopDelta < static_cast<int64_t>(forward - shape.linear) * page;
    }
    return false;
  };

  if (count == 0) {
    return keepsDemand(VoiceDemand{fallbackPosition, m_lengthFrames, -1}, kWindowPages);
  }
  for (size_t voice = 0; voice < count; ++voice) {
    if (keepsDemand(m_voiceDemands[voice], m_voiceWindowPlan[voice])) {
      return true;
    }
  }
  return false;
}

bool StreamingClipSource::readForVoice(size_t demandIndex, int64_t pos, int64_t windowEnd,
                                       int64_t jumpTarget, float* dest, size_t frames,
                                       size_t& framesRead) {
  assert(demandIndex < m_voiceDemandCount);
  if (demandIndex < m_voiceDemandCount) {
    m_voiceDemands[demandIndex] = VoiceDemand{pos, windowEnd, jumpTarget};
  }
  return readCached(pos, dest, frames, framesRead);
}

bool StreamingClipSource::read(int64_t pos, float* dest, size_t frames, size_t& framesRead) {
  const bool hit = readCached(pos, dest, frames, framesRead);
  if (!hit) {
    framesRead = 0; // IClipSource contract: a miss reports no frames
  }
  return hit;
}

bool StreamingClipSource::readCached(int64_t pos, float* dest, size_t frames, size_t& framesRead) {
  framesRead = 0;
  if (pos < 0 || pos >= m_lengthFrames) {
    return true;
  }
  const int64_t available = m_lengthFrames - pos;
  const size_t toCopy =
      static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(frames), available));

  m_demand.store(pos, std::memory_order_relaxed);
  for (auto& page : m_pages) {
    const int64_t start = page.start.load(std::memory_order_acquire);
    if (start >= 0 && !keepsPage(start, pos)) {
      uint32_t expected = 0;
      if (page.guard.compare_exchange_strong(expected, kClaimed, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        page.start.store(-1, std::memory_order_release);
        page.guard.store(0, std::memory_order_release);
      }
    }
  }

  size_t copied = 0;
  while (copied < toCopy) {
    const int64_t subPos = pos + static_cast<int64_t>(copied);
    const int64_t pageEnd = alignDown(subPos) + static_cast<int64_t>(kPageFrames);
    const size_t subFrames = static_cast<size_t>(
        std::min<int64_t>(static_cast<int64_t>(toCopy - copied), pageEnd - subPos));
    if (!copyFromResidentPage(subPos, dest + copied * m_numChannels, subFrames)) {
      framesRead = copied; // the resident prefix, already written to dest
      return false;
    }
    copied += subFrames;
  }

  framesRead = toCopy;
  return true;
}

bool StreamingClipSource::readResidentFrame(int64_t pos, float* dest) noexcept {
  if (pos < 0 || pos >= m_lengthFrames) {
    return false;
  }
  return copyFromResidentPage(pos, dest, 1);
}

SessionGraphError StreamingClipSource::decodePage(Page& page, int64_t alignedStart) {
  if (!m_reader || !m_reader->isOpen()) {
    return SessionGraphError::NotReady;
  }
  if (alignedStart < 0 || alignedStart >= m_lengthFrames) {
    return SessionGraphError::InvalidParameter;
  }

  const size_t want = static_cast<size_t>(
      std::min<int64_t>(static_cast<int64_t>(kPageFrames), m_lengthFrames - alignedStart));
  if (want == 0) {
    return SessionGraphError::InvalidParameter;
  }

  m_readStartedNs.store(steadyNowNs(), std::memory_order_relaxed);
  const SessionGraphError seekResult = m_reader->seek(alignedStart);
  if (seekResult != SessionGraphError::OK) {
    return seekResult;
  }
  const auto readResult = m_reader->readSamples(page.data.data(), want);
  if (!readResult.isOk()) {
    return readResult.error;
  }
  if (readResult.value != want) {
    return SessionGraphError::InternalError;
  }

  if (want < kPageFrames) {
    std::fill(page.data.begin() + static_cast<ptrdiff_t>(want * m_numChannels), page.data.end(),
              0.0f);
  }
  return SessionGraphError::OK;
}

SessionGraphError StreamingClipSource::fillPage(int64_t alignedStart) {
  std::lock_guard<std::mutex> lock(m_readerMutex);
  if (alignedStart < 0 || alignedStart >= m_lengthFrames) {
    return SessionGraphError::InvalidParameter;
  }

  for (auto& page : m_pages) {
    if (page.start.load(std::memory_order_acquire) == alignedStart) {
      return SessionGraphError::OK;
    }
  }

  Page* target = nullptr;
  for (size_t index = 0; index < kWindowPages; ++index) {
    Page& page = m_pages[index];
    if (page.start.load(std::memory_order_acquire) != -1) {
      continue;
    }
    uint32_t expected = 0;
    if (page.guard.compare_exchange_strong(expected, kClaimed, std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
      target = &page;
      break;
    }
  }
  if (target == nullptr) {
    return SessionGraphError::NotReady;
  }

  const SessionGraphError result = decodePage(*target, alignedStart);
  if (result == SessionGraphError::OK) {
    target->start.store(alignedStart, std::memory_order_release);
  }
  target->guard.store(0, std::memory_order_release);
  return result;
}

SessionGraphError StreamingClipSource::decodeMissingIntoCommandPool(
    const std::array<int64_t, kCommandPrimePages>& missingPages, size_t missingCount,
    uint16_t& claimedMask) {
  claimedMask = 0;
  struct ClaimedPage {
    Page* page{nullptr};
    int64_t start{-1};
  };
  std::array<ClaimedPage, kCommandPrimePages> claimedPages{};
  size_t claimedCount = 0;

  const auto releaseClaims = [&]() noexcept {
    for (size_t index = 0; index < claimedCount; ++index) {
      claimedPages[index].page->start.store(-1, std::memory_order_release);
      claimedPages[index].page->guard.store(0, std::memory_order_release);
    }
  };

  for (size_t missingIndex = 0; missingIndex < missingCount; ++missingIndex) {
    const int64_t requestedStart = missingPages[missingIndex];
    Page* target = nullptr;
    size_t targetIndex = kNumPages;
    for (size_t pageIndex = kWindowPages; pageIndex < kNumPages; ++pageIndex) {
      Page& page = m_pages[pageIndex];
      const int64_t existingStart = page.start.load(std::memory_order_acquire);
      if (existingStart != -1) {
        const int64_t demand =
            alignDown(std::max<int64_t>(0, m_demand.load(std::memory_order_relaxed)));
        const int64_t windowBase = demand - static_cast<int64_t>(kPageFrames);
        const int64_t windowEnd =
            demand + static_cast<int64_t>(kWindowPages - 1) * static_cast<int64_t>(kPageFrames);
        if (existingStart >= windowBase && existingStart < windowEnd) {
          continue;
        }
      }
      uint32_t expected = 0;
      if (page.guard.compare_exchange_strong(expected, kClaimed, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        page.start.store(-1, std::memory_order_release);
        target = &page;
        targetIndex = pageIndex;
        claimedPages[claimedCount++] = {target, requestedStart};
        claimedMask |= static_cast<uint16_t>(uint16_t{1} << targetIndex);
        break;
      }
    }
    if (target == nullptr) {
      releaseClaims();
      claimedMask = 0;
      return SessionGraphError::NotReady;
    }
  }

  for (size_t index = 0; index < claimedCount; ++index) {
    const SessionGraphError result =
        decodePage(*claimedPages[index].page, claimedPages[index].start);
    if (result != SessionGraphError::OK) {
      releaseClaims();
      claimedMask = 0;
      return result;
    }
  }
  for (size_t index = 0; index < claimedCount; ++index) {
    claimedPages[index].page->start.store(claimedPages[index].start, std::memory_order_release);
    claimedPages[index].page->guard.store(1, std::memory_order_release);
  }
  return SessionGraphError::OK;
}

SessionGraphError StreamingClipSource::primeForCommand(int64_t pos, size_t frames,
                                                       PrimeReservation& reservation) {
  if (m_lengthFrames <= 0 || frames == 0) {
    return SessionGraphError::OK;
  }

  const int64_t rangeStart = std::clamp<int64_t>(pos, 0, m_lengthFrames);
  if (rangeStart == m_lengthFrames) {
    return SessionGraphError::OK;
  }
  const int64_t available = m_lengthFrames - rangeStart;
  const int64_t rangeFrames =
      frames > static_cast<size_t>(available) ? available : static_cast<int64_t>(frames);
  const int64_t firstPage = alignDown(rangeStart);
  const int64_t lastPage = alignDown(rangeStart + rangeFrames - 1);
  const size_t pageCount =
      static_cast<size_t>((lastPage - firstPage) / static_cast<int64_t>(kPageFrames) + 1);
  if (pageCount > kCommandPrimePages) {
    return SessionGraphError::InvalidParameter;
  }

  std::array<int64_t, kCommandPrimePages> requestedPages{};
  for (size_t index = 0; index < pageCount; ++index) {
    requestedPages[index] =
        firstPage + static_cast<int64_t>(index * static_cast<size_t>(kPageFrames));
  }

  const uint16_t originalMask = reservation.pageMask;
  uint16_t readyPinMask = 0;
  uint16_t claimedMask = 0;

  const auto reservationSize = [](uint16_t mask) noexcept {
    size_t count = 0;
    for (size_t index = 0; index < kNumPages; ++index) {
      count += (mask & static_cast<uint16_t>(uint16_t{1} << index)) != 0 ? 1u : 0u;
    }
    return count;
  };

  const auto rollback = [&]() noexcept {
    for (size_t index = 0; index < kNumPages; ++index) {
      const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
      if ((readyPinMask & bit) != 0) {
        releaseReadyPin(m_pages[index]);
      }
    }
  };

  const auto commit = [&](uint16_t mask) -> SessionGraphError {
    reservation.pageMask = mask;
    if (originalMask == 0 && reservation.pageMask != 0) {
      m_pendingCommandPrimes.fetch_add(1, std::memory_order_release);
    }
    return SessionGraphError::OK;
  };

  // Phase one only acquires pins for pages that are already resident. The
  // worker receives these bits so it can distinguish them from late residents
  // it pins itself and preserve their page contents during rollback.
  std::array<int64_t, kCommandPrimePages> missingPages{};
  size_t missingCount = 0;
  for (size_t requestIndex = 0; requestIndex < pageCount; ++requestIndex) {
    const int64_t requestedStart = requestedPages[requestIndex];
    bool satisfied = false;
    bool exhaustedByContention = true;
    for (size_t scan = 0; scan < kNumPages; ++scan) {
      bool retry = false;
      bool foundReady = false;
      for (size_t pageIndex = 0; pageIndex < kNumPages; ++pageIndex) {
        Page& page = m_pages[pageIndex];
        const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << pageIndex);
        if (page.start.load(std::memory_order_acquire) != requestedStart) {
          continue;
        }
        foundReady = true;
        if ((originalMask & bit) != 0) {
          satisfied = true;
          break;
        }

        if (reservationSize(static_cast<uint16_t>(originalMask | readyPinMask | claimedMask)) >=
            kCommandPrimePages) {
          rollback();
          return SessionGraphError::NotReady;
        }

        uint32_t expected = page.guard.load(std::memory_order_acquire);
        if (expected >= kClaimed - 1) {
          retry = true;
          break;
        }
        if (!page.guard.compare_exchange_strong(expected, expected + 1, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
          retry = true;
          break;
        }
        if (page.start.load(std::memory_order_acquire) == requestedStart) {
          readyPinMask |= bit;
          satisfied = true;
          break;
        }

        releaseReadyPin(page);
        retry = true;
        break;
      }
      if (satisfied) {
        break;
      }
      if (!foundReady) {
        exhaustedByContention = false;
        break;
      }
      if (!retry) {
        exhaustedByContention = false;
        break;
      }
    }
    if (satisfied) {
      continue;
    }
    if (exhaustedByContention) {
      rollback();
      return SessionGraphError::NotReady;
    }
    missingPages[missingCount++] = requestedStart;
  }

  if (missingCount == 0) {
    return commit(static_cast<uint16_t>(originalMask | readyPinMask));
  }
  if (reservationSize(static_cast<uint16_t>(originalMask | readyPinMask)) + missingCount >
      kCommandPrimePages) {
    rollback();
    return SessionGraphError::NotReady;
  }

  if (!m_attached.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(m_readerMutex);
    const SessionGraphError result =
        decodeMissingIntoCommandPool(missingPages, missingCount, claimedMask);
    if (result != SessionGraphError::OK) {
      rollback();
      return result;
    }
    return commit(static_cast<uint16_t>(originalMask | readyPinMask | claimedMask));
  }

  const int64_t firstMissing = missingPages[0];
  const int64_t lastMissing = missingPages[missingCount - 1];
  std::unique_lock<std::mutex> lock(m_fillMutex);
  if (m_commandFillRequest.state != CommandFillState::Idle) {
    lock.unlock();
    rollback();
    return SessionGraphError::NotReady;
  }

  const uint64_t generation = m_nextCommandFillGeneration++;
  m_commandFillRequest = {};
  m_commandFillRequest.generation = generation;
  m_commandFillRequest.start = firstMissing;
  m_commandFillRequest.frames = lastMissing - firstMissing + static_cast<int64_t>(kPageFrames);
  m_commandFillRequest.state = CommandFillState::Pending;
  m_commandFillRequest.residentPinMask = readyPinMask;
  m_commandFillRequest.freshPageMask = 0;
  m_fillCv.notify_all();

  // Reads that keep returning are slow, not stalled, so the demand wait starts again with each
  // reader call of this source. At most one look-ahead read precedes the command's own pages.
  const auto settled = [&]() {
    return m_commandFillRequest.generation != generation ||
           m_commandFillRequest.state == CommandFillState::Succeeded ||
           m_commandFillRequest.state == CommandFillState::Failed ||
           m_commandFillRequest.state == CommandFillState::Cancelled;
  };
  auto deadline = std::chrono::steady_clock::now() + kFillWaitTimeout;
  while (!m_fillCv.wait_until(lock, deadline, settled)) {
    const std::chrono::steady_clock::time_point latestRead{
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(m_readStartedNs.load(std::memory_order_relaxed)))};
    if (latestRead + kFillWaitTimeout <= deadline) {
      break;
    }
    deadline = latestRead + kFillWaitTimeout;
  }

  if (m_commandFillRequest.generation != generation) {
    lock.unlock();
    rollback();
    return SessionGraphError::NotReady;
  }

  const auto adoptSucceeded = [&]() -> SessionGraphError {
    const uint16_t workerMask = static_cast<uint16_t>(m_commandFillRequest.residentPinMask |
                                                      m_commandFillRequest.freshPageMask);
    m_commandFillRequest = {};
    lock.unlock();
    return commit(static_cast<uint16_t>(originalMask | workerMask));
  };

  if (m_commandFillRequest.state == CommandFillState::Succeeded) {
    return adoptSucceeded();
  }
  if (m_commandFillRequest.state == CommandFillState::Failed ||
      m_commandFillRequest.state == CommandFillState::Cancelled) {
    m_commandFillRequest = {};
    lock.unlock();
    rollback();
    return SessionGraphError::NotReady;
  }

  // The demand deadline is an ownership fence. A started decode must acknowledge cancellation
  // before the reader fallback; one that does not is stuck inside a reader call.
  if (m_commandFillRequest.state == CommandFillState::Pending) {
    m_commandFillRequest.state = CommandFillState::Cancelled;
    m_fillCv.notify_all();
  } else if (m_commandFillRequest.state == CommandFillState::Filling) {
    m_commandFillRequest.state = CommandFillState::CancelRequested;
    m_fillCv.notify_all();
    if (!m_fillCv.wait_for(lock, kFillCancelAckTimeout, settled)) {
      // The worker still owns the pages it claimed and releases them when the read returns.
      m_commandFillRequest.abandoned = true;
      lock.unlock();
      rollback();
      return SessionGraphError::NotReady;
    }
    if (m_commandFillRequest.generation != generation) {
      lock.unlock();
      rollback();
      return SessionGraphError::NotReady;
    }
    if (m_commandFillRequest.state == CommandFillState::Succeeded) {
      return adoptSucceeded();
    }
    if (m_commandFillRequest.state == CommandFillState::Failed) {
      m_commandFillRequest = {};
      lock.unlock();
      rollback();
      return SessionGraphError::NotReady;
    }
  }

  // The worker has acknowledged cancellation (or never claimed the pending request). Read here
  // once no other read of this source is in progress: a look-ahead read that is merely slow
  // finishes within the rest of the bound, and one that does not return must not hold up this
  // control call with it. Every window pass of the worker notifies m_fillCv.
  std::unique_lock<std::mutex> readerLock(m_readerMutex, std::defer_lock);
  if (!m_fillCv.wait_until(lock, deadline + kFillCancelAckTimeout,
                           [&readerLock]() { return readerLock.try_lock(); })) {
    markReadStalledLocked();
    lock.unlock();
    rollback();
    return SessionGraphError::NotReady;
  }
  m_commandFillRequest = {};
  lock.unlock();
  const SessionGraphError result =
      decodeMissingIntoCommandPool(missingPages, missingCount, claimedMask);
  if (result != SessionGraphError::OK) {
    rollback();
    return result;
  }
  return commit(static_cast<uint16_t>(originalMask | readyPinMask | claimedMask));
}

void StreamingClipSource::markReadStalledLocked() noexcept {
  m_commandFillRequest = {};
  m_commandFillRequest.generation = m_nextCommandFillGeneration++;
  m_commandFillRequest.state = CommandFillState::CancelRequested;
  m_commandFillRequest.abandoned = true;
}

void StreamingClipSource::releaseCommandPrime(PrimeReservation reservation) noexcept {
  if (reservation.pageMask == 0) {
    return;
  }
  for (size_t index = 0; index < kNumPages; ++index) {
    const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
    if ((reservation.pageMask & bit) == 0) {
      continue;
    }
    const uint32_t observed = m_pages[index].guard.load(std::memory_order_acquire);
    assert(observed > 0 && observed < kClaimed);
    if (observed == 0 || observed >= kClaimed) {
      continue;
    }
    const uint32_t previous = m_pages[index].guard.fetch_sub(1, std::memory_order_acq_rel);
    assert(previous > 0 && previous < kClaimed);
    static_cast<void>(previous);
  }
  const uint32_t pending = m_pendingCommandPrimes.load(std::memory_order_acquire);
  assert(pending > 0);
  if (pending != 0) {
    m_pendingCommandPrimes.fetch_sub(1, std::memory_order_release);
  }
}

SessionGraphError StreamingClipSource::fillWindow(int64_t base, size_t max_pages,
                                                  size_t pageOpportunities) {
  // Fill order: audible demand, forward look-ahead, then reverse runway.
  std::array<int64_t, kWindowPages> wanted{};
  size_t wantedCount = 0;
  for (size_t index = 0; index + 1 < kWindowPages; ++index) {
    wanted[wantedCount++] = base + static_cast<int64_t>(index * static_cast<size_t>(kPageFrames));
  }
  wanted[wantedCount++] = base - static_cast<int64_t>(kPageFrames);

  size_t filled = 0;
  size_t attempted = 0;
  for (size_t index = 0; index < wantedCount && filled < max_pages && attempted < pageOpportunities;
       ++index) {
    const int64_t start = wanted[index];
    if (start < 0 || start >= m_lengthFrames) {
      continue;
    }
    bool resident = false;
    for (auto& page : m_pages) {
      if (page.start.load(std::memory_order_acquire) == start) {
        resident = true;
        break;
      }
    }
    if (resident) {
      continue;
    }

    ++attempted;
    const SessionGraphError result = fillPage(start);
    if (result != SessionGraphError::OK) {
      if (index == 0) {
        return result; // the audible demand page is mandatory
      }
      continue; // look-ahead is deliberately best effort
    }
    ++filled;
  }
  return SessionGraphError::OK;
}

SessionGraphError StreamingClipSource::prefill(int64_t pos, size_t max_pages,
                                               PrimeReservation* commandReservation) {
  if (m_lengthFrames <= 0 || pos >= m_lengthFrames) {
    return SessionGraphError::OK;
  }
  if (max_pages == 0) {
    return SessionGraphError::NotReady;
  }
  const int64_t base = alignDown(std::max<int64_t>(0, pos));

  // A command publisher must pin the page the first render will consume. This
  // path deliberately uses the transactional command-prime lease rather than
  // allowing a full steady window to turn preparation into NotReady.
  const auto primeDemand = [&]() -> SessionGraphError {
    if (commandReservation == nullptr) {
      return SessionGraphError::OK;
    }
    return primeForCommand(base, 1, *commandReservation);
  };

  // Unattached direct-drive path: synchronous fill, exactly as before (with
  // the demand pin acquired first when a reservation is supplied).
  if (!m_attached.load(std::memory_order_acquire)) {
    const SessionGraphError result = primeDemand();
    if (result != SessionGraphError::OK) {
      return result;
    }
    return fillWindow(base, max_pages);
  }

  // Attached: steer the worker, then wait for it to fill the wanted window.
  // With a reservation the pinned demand page is skipped by the resident check
  // instead of consuming `max_pages`, so one extra look-ahead page may fill —
  // harmless, and no test depends on it.
  m_demand.store(pos, std::memory_order_relaxed);
  const SessionGraphError result = primeDemand();
  if (result != SessionGraphError::OK) {
    return result;
  }

  std::array<int64_t, kWindowPages> wanted{};
  size_t wantedCount = 0;
  for (size_t index = 0; index + 1 < kWindowPages; ++index) {
    wanted[wantedCount++] = base + static_cast<int64_t>(index * static_cast<size_t>(kPageFrames));
  }
  wanted[wantedCount++] = base - static_cast<int64_t>(kPageFrames);
  if (wantedCount > max_pages) {
    wantedCount = max_pages;
  }

  const auto allWantedResident = [&]() {
    for (size_t index = 0; index < wantedCount; ++index) {
      const int64_t start = wanted[index];
      if (start < 0 || start >= m_lengthFrames) {
        continue;
      }
      bool resident = false;
      for (auto& page : m_pages) {
        if (page.start.load(std::memory_order_acquire) == start) {
          resident = true;
          break;
        }
      }
      if (!resident) {
        return false;
      }
    }
    return true;
  };

  std::unique_lock<std::mutex> lock(m_fillMutex);
  m_fillCv.wait_for(lock, kFillWaitTimeout,
                    [&]() { return m_commandFillRequest.abandoned || allWantedResident(); });
  for (auto& page : m_pages) {
    if (page.start.load(std::memory_order_acquire) == base) {
      return SessionGraphError::OK;
    }
  }
  if (m_commandFillRequest.state == CommandFillState::Idle &&
      !std::unique_lock<std::mutex>(m_readerMutex, std::try_to_lock).owns_lock()) {
    markReadStalledLocked();
  }
  return SessionGraphError::NotReady;
}

void StreamingClipSource::serviceVoiceWindow(const VoiceDemandSnapshot& snapshot,
                                             size_t pageOpportunities) {
  if (snapshot.count == 0) {
    return;
  }
  const size_t count = snapshot.count;
  std::array<uint8_t, kMaxVoiceDemands> plan{};
  computeVoiceWindowPages(snapshot.demands.data(), count, plan);
  size_t maxBehind = 0;
  size_t maxForward = 0;
  for (size_t voice = 0; voice < count; ++voice) {
    const size_t voicePages = plan[voice];
    const size_t behind = voicePages >= 3 ? 1 : 0;
    maxBehind = std::max(maxBehind, behind);
    if (voicePages > behind) {
      maxForward = std::max(maxForward, voicePages - behind - 1);
    }
  }
  const size_t firstVoice = m_voiceDemandServiceCursor % count;
  const size_t attemptLimit = std::min(pageOpportunities, kWindowPages);
  size_t attempts = 0;

  const auto isResident = [this](int64_t start) {
    for (const auto& page : m_pages) {
      if (page.start.load(std::memory_order_acquire) == start) {
        return true;
      }
    }
    return false;
  };
  const auto tryPage = [&](size_t voice, int64_t start, bool mandatory) {
    if (start < 0 || start >= m_lengthFrames || isResident(start)) {
      return true;
    }
    if (attempts >= attemptLimit) {
      return false;
    }
    ++attempts;
    const SessionGraphError result = fillPage(start);
    m_voiceDemandServiceCursor = (voice + 1) % count;
    if (result != SessionGraphError::OK && mandatory) {
      return false;
    }
    return attempts < attemptLimit;
  };

  // Every current page gets priority over any look-ahead. Within each tier,
  // rotate the first voice so a full steady ring cannot starve later cursors.
  for (size_t offset = 0; offset < count && attempts < attemptLimit; ++offset) {
    const size_t voice = (firstVoice + offset) % count;
    if (plan[voice] == 0) {
      continue;
    }
    const int64_t base = programPageStart(snapshot.demands[voice], 0);
    if (!tryPage(voice, base, true)) {
      return;
    }
  }
  for (size_t ahead = 1; ahead <= maxForward && attempts < attemptLimit; ++ahead) {
    for (size_t offset = 0; offset < count && attempts < attemptLimit; ++offset) {
      const size_t voice = (firstVoice + offset) % count;
      const size_t voicePages = plan[voice];
      const size_t behind = voicePages >= 3 ? 1 : 0;
      if (voicePages <= ahead + behind) {
        continue;
      }
      const int64_t start = programPageStart(snapshot.demands[voice], ahead);
      if (!tryPage(voice, start, false)) {
        break;
      }
    }
  }
  if (maxBehind != 0 && attempts < attemptLimit) {
    for (size_t offset = 0; offset < count && attempts < attemptLimit; ++offset) {
      const size_t voice = (firstVoice + offset) % count;
      if (plan[voice] < 3) {
        continue;
      }
      const int64_t base = alignDown(std::max<int64_t>(0, snapshot.demands[voice].position));
      if (base >= static_cast<int64_t>(kPageFrames) &&
          !tryPage(voice, base - static_cast<int64_t>(kPageFrames), false)) {
        break;
      }
    }
  }
}

void StreamingClipSource::serviceWindow(size_t pageOpportunities) {
  VoiceDemandSnapshot snapshot{};
  if (!readWorkerVoiceDemands(snapshot)) {
    m_fillCv.notify_all();
    return;
  }
  if (snapshot.count != 0) {
    serviceVoiceWindow(snapshot, pageOpportunities);
  } else {
    const int64_t pos = m_demand.load(std::memory_order_relaxed);
    // No voice reads this source, so nothing on the audio side will evict (readCached is the
    // only other evictor). Pages a finished play left behind would otherwise fill the steady
    // pool and starve the next window: fillPage needs a free slot, so the demand page would stay
    // NotReady and prefill() would run out kFillWaitTimeout. Drop every unpinned steady page
    // outside the window keepsPage() grants a source without voices; the guard CAS skips pages
    // a loop anchor, command lease or reader still holds. A voice that starts after the
    // snapshot above is primed from the command pool, then fed by the voice path.
    if (m_lengthFrames > 0) {
      const int64_t keepBase = alignDown(std::max<int64_t>(0, pos));
      const int64_t keepFirst = keepBase - static_cast<int64_t>(kPageFrames);
      const int64_t keepEnd =
          keepBase + static_cast<int64_t>(kWindowPages - 1) * static_cast<int64_t>(kPageFrames);
      for (size_t index = 0; index < kWindowPages; ++index) {
        Page& page = m_pages[index];
        const int64_t start = page.start.load(std::memory_order_acquire);
        if (start < 0 || (start >= keepFirst && start < keepEnd)) {
          continue;
        }
        uint32_t expected = 0;
        if (page.guard.compare_exchange_strong(expected, kClaimed, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
          page.start.store(-1, std::memory_order_release);
          page.guard.store(0, std::memory_order_release);
        }
      }
    }
    if (m_lengthFrames > 0 && pos < m_lengthFrames) {
      (void)fillWindow(alignDown(std::max<int64_t>(0, pos)), kWindowPages, pageOpportunities);
    }
  }
  m_fillCv.notify_all();
}

void StreamingClipSource::service() {
  serviceWindow(kWindowPages);
}

void StreamingClipSource::finishCommandFillFailure(CommandFillWork& work,
                                                   CommandFillState failureState) {
  for (size_t index = 0; index < kNumPages; ++index) {
    const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
    if ((work.workerResidentMask & bit) != 0) {
      releaseReadyPin(m_pages[index]);
    }
    if ((work.freshPageMask & bit) != 0) {
      m_pages[index].start.store(-1, std::memory_order_release);
      m_pages[index].guard.store(0, std::memory_order_release);
    }
  }
  {
    std::lock_guard<std::mutex> lock(m_fillMutex);
    if (m_commandFillRequest.generation == work.generation && m_commandFillRequest.abandoned) {
      m_commandFillRequest = {};
    } else if (m_commandFillRequest.generation == work.generation) {
      m_commandFillRequest.residentPinMask = work.initialResidentMask;
      m_commandFillRequest.freshPageMask = 0;
      m_commandFillRequest.state = m_commandFillRequest.state == CommandFillState::CancelRequested
                                       ? CommandFillState::Cancelled
                                       : failureState;
    }
  }
  work = {};
  m_fillCv.notify_all();
}

bool StreamingClipSource::serviceCommandDemandPage(CommandFillWork& work) {
  if (!m_attached.load(std::memory_order_acquire)) {
    return false;
  }
  if (work.generation == 0) {
    std::lock_guard<std::mutex> lock(m_fillMutex);
    if (m_commandFillRequest.abandoned) {
      // The read that stalled has returned, or this call would not run.
      m_commandFillRequest = {};
      return false;
    }
    if (m_commandFillRequest.state != CommandFillState::Pending ||
        m_commandFillRequest.generation == 0) {
      return false;
    }
    work.generation = m_commandFillRequest.generation;
    work.firstPage = alignDown(m_commandFillRequest.start);
    const int64_t lastPage = alignDown(m_commandFillRequest.start +
                                       std::max<int64_t>(1, m_commandFillRequest.frames) - 1);
    work.pageCount =
        static_cast<size_t>((lastPage - work.firstPage) / static_cast<int64_t>(kPageFrames) + 1);
    work.initialResidentMask = m_commandFillRequest.residentPinMask;
    work.freshStarts.fill(-1);
    m_commandFillRequest.state = CommandFillState::Filling;
  }

  const auto requestIsFilling = [&]() {
    std::lock_guard<std::mutex> lock(m_fillMutex);
    return m_commandFillRequest.generation == work.generation &&
           m_commandFillRequest.state == CommandFillState::Filling;
  };
  if (!requestIsFilling()) {
    finishCommandFillFailure(work, CommandFillState::Cancelled);
    return true;
  }

  // One command page opportunity per round. Fresh decoded pages retain their
  // exclusive claims, without publishing start, until the entire set succeeds.
  const int64_t pageStart = work.firstPage + static_cast<int64_t>(work.pageOffset * kPageFrames);
  bool residentPinned = false;
  for (size_t index = 0; index < kNumPages; ++index) {
    Page& page = m_pages[index];
    if (page.start.load(std::memory_order_acquire) != pageStart) {
      continue;
    }
    const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
    if ((work.initialResidentMask & bit) != 0) {
      residentPinned = true;
      break;
    }
    uint32_t expected = page.guard.load(std::memory_order_acquire);
    for (size_t attempt = 0; attempt < kNumPages && expected < kClaimed - 1; ++attempt) {
      if (page.guard.compare_exchange_strong(expected, expected + 1, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        if (page.start.load(std::memory_order_acquire) == pageStart) {
          work.workerResidentMask |= bit;
          residentPinned = true;
        } else {
          releaseReadyPin(page);
        }
        break;
      }
    }
    break;
  }

  if (!residentPinned) {
    if (!requestIsFilling()) {
      finishCommandFillFailure(work, CommandFillState::Cancelled);
      return true;
    }
    size_t targetIndex = kNumPages;
    SessionGraphError decodeResult = SessionGraphError::NotReady;
    {
      std::lock_guard<std::mutex> readerLock(m_readerMutex);
      for (size_t index = kWindowPages; index < kNumPages; ++index) {
        Page& page = m_pages[index];
        const int64_t existingStart = page.start.load(std::memory_order_acquire);
        if (existingStart != -1) {
          const int64_t demand =
              alignDown(std::max<int64_t>(0, m_demand.load(std::memory_order_relaxed)));
          const int64_t windowBase = demand - static_cast<int64_t>(kPageFrames);
          const int64_t windowEnd =
              demand + static_cast<int64_t>(kWindowPages - 1) * static_cast<int64_t>(kPageFrames);
          if (existingStart >= windowBase && existingStart < windowEnd) {
            continue;
          }
        }
        uint32_t expected = 0;
        if (page.guard.compare_exchange_strong(expected, kClaimed, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
          page.start.store(-1, std::memory_order_release);
          targetIndex = index;
          work.freshPageMask |= static_cast<uint16_t>(uint16_t{1} << index);
          decodeResult = decodePage(page, pageStart);
          break;
        }
      }
    }
    if (decodeResult != SessionGraphError::OK) {
      finishCommandFillFailure(work, CommandFillState::Failed);
      return true;
    }
    work.freshStarts[targetIndex] = pageStart;
  }
  if (!requestIsFilling()) {
    finishCommandFillFailure(work, CommandFillState::Cancelled);
    return true;
  }
  if (++work.pageOffset < work.pageCount) {
    return true;
  }

  bool published = false;
  {
    std::lock_guard<std::mutex> lock(m_fillMutex);
    if (m_commandFillRequest.generation == work.generation &&
        m_commandFillRequest.state == CommandFillState::Filling) {
      for (size_t index = kWindowPages; index < kNumPages; ++index) {
        const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << index);
        if ((work.freshPageMask & bit) != 0) {
          m_pages[index].start.store(work.freshStarts[index], std::memory_order_release);
          m_pages[index].guard.store(1, std::memory_order_release);
        }
      }
      m_commandFillRequest.residentPinMask =
          static_cast<uint16_t>(work.initialResidentMask | work.workerResidentMask);
      m_commandFillRequest.freshPageMask = work.freshPageMask;
      m_commandFillRequest.state = CommandFillState::Succeeded;
      published = true;
    }
  }
  if (published) {
    work = {};
    m_fillCv.notify_all();
  } else {
    finishCommandFillFailure(work, CommandFillState::Cancelled);
  }
  return true;
}

void StreamingClipSource::serviceCommandDemand() {
  CommandFillWork work{};
  do {
    if (!serviceCommandDemandPage(work)) {
      return;
    }
  } while (work.generation != 0);
}

void StreamingClipSource::releasePinMask(uint16_t mask) noexcept {
  for (size_t index = 0; index < kNumPages; ++index) {
    if ((mask & static_cast<uint16_t>(uint16_t{1} << index)) != 0) {
      releaseReadyPin(m_pages[index]);
    }
  }
}

SessionGraphError
StreamingClipSource::prepareLoopAnchorTransition(int64_t pos, size_t frames, bool enabled,
                                                 LoopAnchorTransition& transition) {
  transition = {};
  transition.previousPageMask = m_loopAnchorPageMask;
  transition.previousStart = m_loopAnchorStart;
  transition.previousPageCount = m_loopAnchorPageCount;
  transition.replacementPageMask = m_loopAnchorPageMask;
  transition.replacementStart = m_loopAnchorStart;
  transition.replacementPageCount = m_loopAnchorPageCount;

  if (!enabled) {
    transition.replacementPageMask = 0;
    transition.replacementStart = -1;
    transition.replacementPageCount = 0;
    m_loopAnchorPageMask = 0;
    m_loopAnchorStart = -1;
    m_loopAnchorPageCount = 0;
    return SessionGraphError::OK;
  }
  if (m_lengthFrames <= 0) {
    transition = {};
    return SessionGraphError::NotReady;
  }
  if (frames == 0) {
    transition = {};
    return SessionGraphError::InvalidParameter;
  }

  const int64_t first = std::clamp<int64_t>(pos, 0, m_lengthFrames - 1);
  const int64_t last = std::min<int64_t>(first + static_cast<int64_t>(frames), m_lengthFrames) - 1;
  const int64_t firstPage = alignDown(first);
  size_t pageCount =
      static_cast<size_t>((alignDown(last) - firstPage) / static_cast<int64_t>(kPageFrames)) + 1;
  // A fresh acquisition always differs from the current anchor in (start, count); commit and
  // rollback rely on that to tell a new pin set from an anchor that was left untouched.
  const auto anchorHolds = [&](size_t count) noexcept {
    return m_loopAnchorPageMask != 0 && m_loopAnchorStart == firstPage &&
           m_loopAnchorPageCount == count;
  };
  if (anchorHolds(pageCount)) {
    return SessionGraphError::OK;
  }

  PrimeReservation temporaryReservation{};
  SessionGraphError primeResult = primeForCommand(first, frames, temporaryReservation);
  if (primeResult == SessionGraphError::NotReady && pageCount > 1) {
    // The command pool cannot hold the whole window: keep today's one-page anchor. If that
    // is the anchor already held, pinning it again would leak one pin per repeat.
    pageCount = 1;
    if (anchorHolds(pageCount)) {
      return SessionGraphError::OK;
    }
    primeResult = primeForCommand(first, 1, temporaryReservation);
  }
  if (primeResult != SessionGraphError::OK) {
    transition = {};
    return primeResult;
  }

  if (static_cast<size_t>(std::popcount(temporaryReservation.pageMask)) != pageCount) {
    releaseCommandPrime(temporaryReservation);
    transition = {};
    return SessionGraphError::InternalError;
  }
  for (size_t index = 0; index < kNumPages; ++index) {
    if ((temporaryReservation.pageMask & static_cast<uint16_t>(uint16_t{1} << index)) == 0) {
      continue;
    }
    const int64_t offset = m_pages[index].start.load(std::memory_order_acquire) - firstPage;
    if (offset < 0 || offset % static_cast<int64_t>(kPageFrames) != 0 ||
        static_cast<size_t>(offset / static_cast<int64_t>(kPageFrames)) >= pageCount) {
      releaseCommandPrime(temporaryReservation);
      transition = {};
      return SessionGraphError::NotReady;
    }
  }

  const uint32_t pending = m_pendingCommandPrimes.load(std::memory_order_acquire);
  assert(pending > 0);
  if (pending == 0) {
    releaseCommandPrime(temporaryReservation);
    transition = {};
    return SessionGraphError::InternalError;
  }
  m_pendingCommandPrimes.fetch_sub(1, std::memory_order_release);

  transition.replacementPageMask = temporaryReservation.pageMask;
  transition.replacementStart = firstPage;
  transition.replacementPageCount = pageCount;
  m_loopAnchorPageMask = temporaryReservation.pageMask;
  m_loopAnchorStart = firstPage;
  m_loopAnchorPageCount = pageCount;
  return SessionGraphError::OK;
}

void StreamingClipSource::commitLoopAnchorTransition(LoopAnchorTransition& transition) noexcept {
  if (transition.previousStart != transition.replacementStart ||
      transition.previousPageCount != transition.replacementPageCount) {
    releasePinMask(transition.previousPageMask);
  }
  transition = {};
}

void StreamingClipSource::rollbackLoopAnchorTransition(LoopAnchorTransition& transition) noexcept {
  if (transition.previousStart != transition.replacementStart ||
      transition.previousPageCount != transition.replacementPageCount) {
    releasePinMask(transition.replacementPageMask);
  }
  m_loopAnchorPageMask = transition.previousPageMask;
  m_loopAnchorStart = transition.previousStart;
  m_loopAnchorPageCount = transition.previousPageCount;
  transition = {};
}

// ============================================================================
// MediaStreamWorker
// ============================================================================

MediaStreamWorker::MediaStreamWorker() : m_state(std::make_shared<State>()) {
  size_t started = 0;
  try {
    for (; started < kThreadCount; ++started) {
      m_threads[started] = std::thread(&MediaStreamWorker::run, m_state, started);
    }
  } catch (...) {
    m_state->mutex.lock();
    std::fill(m_state->finished.begin() + static_cast<ptrdiff_t>(started), m_state->finished.end(),
              true);
    m_state->mutex.unlock();
    stop();
    throw;
  }
}

MediaStreamWorker::~MediaStreamWorker() {
  stop();
}

void MediaStreamWorker::stop() noexcept {
  std::array<bool, kThreadCount> finished{};
  {
    std::unique_lock<std::mutex> lock(m_state->mutex);
    m_state->stop = true;
    m_state->wake.notify_all();
    m_state->wake.wait_for(lock, kShutdownBound, [this]() {
      return std::all_of(m_state->finished.begin(), m_state->finished.end(),
                         [](bool done) { return done; });
    });
    finished = m_state->finished;
  }
  for (size_t thread = 0; thread < kThreadCount; ++thread) {
    if (!m_threads[thread].joinable()) {
      continue;
    }
    if (finished[thread]) {
      m_threads[thread].join();
    } else {
      m_threads[thread].detach();
    }
  }
}

void MediaStreamWorker::attach(const std::shared_ptr<StreamingClipSource>& source) {
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    auto& sources = m_state->sources;
    // Compare ownership instead of locking: a strong reference taken here could become the last
    // one and close the file under the mutex.
    std::erase_if(sources, [](const auto& registered) { return registered.expired(); });
    const bool registered =
        std::any_of(sources.begin(), sources.end(), [&source](const auto& candidate) {
          return !candidate.owner_before(source) && !source.owner_before(candidate);
        });
    if (!registered) {
      sources.push_back(source);
    }
    // Publish attachment under the snapshot lock, before the first service.
    source->m_attached.store(true, std::memory_order_release);
  }
  m_state->wake.notify_all();
}

void MediaStreamWorker::snapshotSources(State& state, std::vector<SourceService>& live,
                                        std::vector<SourceService>& next) {
  next.clear();
  next.reserve(state.sources.size());
  for (auto it = state.sources.begin(); it != state.sources.end();) {
    if (auto source = it->lock()) {
      next.push_back({std::move(source), false});
      ++it;
    } else {
      it = state.sources.erase(it);
    }
  }
  // What `live` still holds has command work in progress and is registered, so it is in the new
  // snapshot too: dropping the old references destroys nothing under the mutex.
  live.swap(next);
  next.clear();
}

void MediaStreamWorker::serviceRound(State& state, size_t thread, std::vector<SourceService>& live,
                                     size_t& cursor) {
  if (live.empty()) {
    cursor = 0;
    return;
  }
  cursor %= live.size();
  // Runs one source call and returns whether this thread still services the sources afterwards. A
  // source another thread is still inside has a stalled read: it is set aside, not waited for.
  const auto callSource = [&](StreamingClipSource& source, auto&& call) {
    if (!source.m_serviceBusy.exchange(true, std::memory_order_acquire)) {
      state.callStartedNs[thread].store(steadyNowNs(), std::memory_order_relaxed);
      call(source);
      state.callStartedNs[thread].store(0, std::memory_order_relaxed);
      source.m_serviceBusy.store(false, std::memory_order_release);
    }
    return state.active.load(std::memory_order_relaxed) == thread;
  };
  // Mark sources with a command opportunity so completion cannot also grant
  // them a look-ahead page in this round. All command work precedes look-ahead.
  for (size_t offset = 0; offset < live.size(); ++offset) {
    SourceService& entry = live[(cursor + offset) % live.size()];
    entry.commandServiced = false;
    const bool servicing = callSource(*entry.source, [&entry](StreamingClipSource& source) {
      entry.commandServiced = source.serviceCommandDemandPage(source.m_workerCommand);
      source.m_workerCommandActive.store(source.m_workerCommand.generation != 0,
                                         std::memory_order_release);
    });
    if (!servicing) {
      return;
    }
  }
  for (size_t offset = 0; offset < live.size(); ++offset) {
    SourceService& entry = live[(cursor + offset) % live.size()];
    if (entry.commandServiced) {
      continue;
    }
    if (!callSource(*entry.source, [](StreamingClipSource& source) { source.serviceWindow(1); })) {
      return;
    }
  }
  cursor = (cursor + 1) % live.size();
}

void MediaStreamWorker::run(std::shared_ptr<State> state, size_t thread) {
  constexpr int64_t kStallThresholdNs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(kStallThreshold).count();
  std::vector<SourceService> live;
  std::vector<SourceService> next;
  size_t cursor = 0;
  // Drops snapshot ownership with the mutex released, because the last reference closes the file.
  // Closing counts as a source call: it can stall like a read.
  const auto releaseSources = [&](bool keepCommandWork) {
    state->callStartedNs[thread].store(steadyNowNs(), std::memory_order_relaxed);
    std::erase_if(live, [keepCommandWork](const SourceService& entry) {
      return !keepCommandWork ||
             !entry.source->m_workerCommandActive.load(std::memory_order_acquire);
    });
    state->callStartedNs[thread].store(0, std::memory_order_relaxed);
  };

  std::unique_lock<std::mutex> lock(state->mutex);
  while (!state->stop) {
    const size_t active = state->active.load(std::memory_order_relaxed);
    if (active != thread) {
      if (!live.empty()) {
        // Another thread took over during a call of this one: it owns the sources now.
        lock.unlock();
        releaseSources(false);
        lock.lock();
        continue;
      }
      const int64_t started = state->callStartedNs[active].load(std::memory_order_relaxed);
      if (started != 0 && steadyNowNs() - started >= kStallThresholdNs) {
        state->active.store(thread, std::memory_order_relaxed);
        continue;
      }
      state->wake.wait_for(lock, kStandbyPollInterval);
      continue;
    }
    snapshotSources(*state, live, next);
    lock.unlock();
    serviceRound(*state, thread, live, cursor);
    releaseSources(true);
    lock.lock();
    // Audio demand is polled without audio-side locking/notification. The
    // polling cadence is not a reader-service or command-latency guarantee.
    state->wake.wait_for(lock, std::chrono::milliseconds(2), [&state]() { return state->stop; });
  }
  lock.unlock();
  for (auto& entry : live) {
    StreamingClipSource& source = *entry.source;
    if (source.m_serviceBusy.exchange(true, std::memory_order_acquire)) {
      continue; // the thread inside the source ends its command work when the read returns
    }
    if (source.m_workerCommand.generation != 0) {
      source.finishCommandFillFailure(source.m_workerCommand,
                                      StreamingClipSource::CommandFillState::Cancelled);
      source.m_workerCommandActive.store(false, std::memory_order_release);
    }
    source.m_serviceBusy.store(false, std::memory_order_release);
  }
  live.clear();
  lock.lock();
  state->finished[thread] = true;
  state->wake.notify_all();
}

} // namespace orpheus
