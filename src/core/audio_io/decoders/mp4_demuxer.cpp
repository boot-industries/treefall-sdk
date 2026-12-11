// SPDX-License-Identifier: MIT
#include "mp4_demuxer.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace orpheus::audio_io {
namespace {

using Bytes = std::span<const uint8_t>;

constexpr uint32_t fourcc(char a, char b, char c, char d) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(d));
}

constexpr uint32_t kMoov = fourcc('m', 'o', 'o', 'v');
constexpr uint32_t kMvhd = fourcc('m', 'v', 'h', 'd');
constexpr uint32_t kMvex = fourcc('m', 'v', 'e', 'x');
constexpr uint32_t kTrak = fourcc('t', 'r', 'a', 'k');
constexpr uint32_t kEdts = fourcc('e', 'd', 't', 's');
constexpr uint32_t kElst = fourcc('e', 'l', 's', 't');
constexpr uint32_t kMdia = fourcc('m', 'd', 'i', 'a');
constexpr uint32_t kMdhd = fourcc('m', 'd', 'h', 'd');
constexpr uint32_t kHdlr = fourcc('h', 'd', 'l', 'r');
constexpr uint32_t kMinf = fourcc('m', 'i', 'n', 'f');
constexpr uint32_t kStbl = fourcc('s', 't', 'b', 'l');
constexpr uint32_t kStsd = fourcc('s', 't', 's', 'd');
constexpr uint32_t kStts = fourcc('s', 't', 't', 's');
constexpr uint32_t kStsc = fourcc('s', 't', 's', 'c');
constexpr uint32_t kStsz = fourcc('s', 't', 's', 'z');
constexpr uint32_t kStz2 = fourcc('s', 't', 'z', '2');
constexpr uint32_t kStco = fourcc('s', 't', 'c', 'o');
constexpr uint32_t kCo64 = fourcc('c', 'o', '6', '4');
constexpr uint32_t kSgpd = fourcc('s', 'g', 'p', 'd');
constexpr uint32_t kUdta = fourcc('u', 'd', 't', 'a');
constexpr uint32_t kMeta = fourcc('m', 'e', 't', 'a');
constexpr uint32_t kIlst = fourcc('i', 'l', 's', 't');
constexpr uint32_t kMean = fourcc('m', 'e', 'a', 'n');
constexpr uint32_t kName = fourcc('n', 'a', 'm', 'e');
constexpr uint32_t kData = fourcc('d', 'a', 't', 'a');
constexpr uint32_t kSoun = fourcc('s', 'o', 'u', 'n');
constexpr uint32_t kMp4a = fourcc('m', 'p', '4', 'a');
constexpr uint32_t kEsds = fourcc('e', 's', 'd', 's');
constexpr uint32_t kWave = fourcc('w', 'a', 'v', 'e');
constexpr uint32_t kRoll = fourcc('r', 'o', 'l', 'l');

/// Upper bound for the moov payload read into memory.
constexpr uint64_t kMaxMoovBytes = 256ull * 1024 * 1024;
constexpr int kMaxTopLevelBoxes = 4096;
constexpr size_t kMaxTracks = 1024;
/// Roll distances beyond this are not honoured (a seek decodes at most this
/// many extra packets).
constexpr uint32_t kMaxRollPackets = 16;
/// Frame counts above this are treated as saturated when rescaling.
constexpr uint64_t kFrameCap = uint64_t{1} << 50;

uint16_t be16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint32_t>(p[0]) << 8) | static_cast<uint32_t>(p[1]));
}

uint32_t be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint64_t be64(const uint8_t* p) {
  return (static_cast<uint64_t>(be32(p)) << 32) | static_cast<uint64_t>(be32(p + 4));
}

std::string fourccText(uint32_t type) {
  std::string text(4, '?');
  for (size_t i = 0; i < 4; ++i) {
    const auto c = static_cast<char>((type >> (24 - 8 * i)) & 0xFFu);
    if (c >= 0x20 && c < 0x7F) {
      text[i] = c;
    }
  }
  return text;
}

/// Round-half-up `value * to / from`, saturating at kFrameCap.
int64_t rescale(uint64_t value, uint32_t from, uint32_t to) {
  if (from == to) {
    return static_cast<int64_t>(std::min(value, kFrameCap));
  }
  const uint64_t whole = value / from;
  if (whole > kFrameCap / to) {
    return static_cast<int64_t>(kFrameCap);
  }
  const uint64_t rest = value % from;
  return static_cast<int64_t>(whole * to + (rest * to + from / 2) / from);
}

struct Box {
  uint32_t type = 0;
  Bytes payload;
};

/// Walks the boxes of one enclosing range. Never reads outside it.
class BoxIterator {
public:
  enum class Step : uint8_t { Box, End, Corrupt };

  explicit BoxIterator(Bytes range) : range_(range) {}

  Step next(Box& box) {
    const size_t remaining = range_.size() - pos_;
    if (remaining == 0) {
      return Step::End;
    }
    if (remaining < 8) {
      // QuickTime ends a udta with a 32-bit zero; any other tail is damage.
      const bool zero = std::all_of(range_.begin() + static_cast<std::ptrdiff_t>(pos_),
                                    range_.end(), [](uint8_t b) { return b == 0; });
      return zero ? Step::End : Step::Corrupt;
    }
    const uint8_t* p = range_.data() + pos_;
    uint64_t size = be32(p);
    size_t header = 8;
    if (size == 1) {
      if (remaining < 16) {
        return Step::Corrupt;
      }
      size = be64(p + 8);
      header = 16;
    } else if (size == 0) {
      size = remaining; // runs to the end of the enclosing box
    }
    if (size < header || size > remaining) {
      return Step::Corrupt;
    }
    box.type = be32(p + 4);
    box.payload = range_.subspan(pos_ + header, static_cast<size_t>(size) - header);
    pos_ += static_cast<size_t>(size);
    return Step::Box;
  }

private:
  Bytes range_;
  size_t pos_ = 0;
};

enum class Find : uint8_t { Found, Missing, Corrupt };

/// First child of `range` with `type`.
Find findChild(Bytes range, uint32_t type, Bytes& out) {
  BoxIterator it(range);
  Box box;
  for (;;) {
    switch (it.next(box)) {
    case BoxIterator::Step::Box:
      if (box.type == type) {
        out = box.payload;
        return Find::Found;
      }
      break;
    case BoxIterator::Step::End:
      return Find::Missing;
    case BoxIterator::Step::Corrupt:
      return Find::Corrupt;
    }
  }
}

class BitReader {
public:
  explicit BitReader(Bytes data) : data_(data) {}
  size_t remaining() const {
    return data_.size() * 8 - pos_;
  }
  bool read(unsigned count, uint32_t& value) {
    if (count > 32 || remaining() < count) {
      return false;
    }
    value = 0;
    for (unsigned i = 0; i < count; ++i, ++pos_) {
      const uint32_t bit = (static_cast<uint32_t>(data_[pos_ >> 3]) >> (7 - (pos_ & 7))) & 1u;
      value = (value << 1) | bit;
    }
    return true;
  }
  bool peek(unsigned count, uint32_t& value) const {
    BitReader copy = *this;
    return copy.read(count, value);
  }

private:
  Bytes data_;
  size_t pos_ = 0;
};

constexpr uint32_t kAacSampleRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                          22050, 16000, 12000, 11025, 8000,  7350};

struct ElstEntry {
  uint64_t segment_duration = 0; ///< Movie timescale
  int64_t media_time = 0;        ///< Media timescale; -1 = empty edit
  uint16_t rate_integer = 1;
  uint16_t rate_fraction = 0;
};

struct Smpb {
  uint64_t priming = 0;
  uint64_t remainder = 0;
  uint64_t valid = 0;
};

class Parser {
public:
  explicit Parser(AudioFileStream& stream) : stream_(stream), file_size_(stream.size()) {}

  Mp4ParseResult run() {
    scanTopLevel();
    return std::move(result_);
  }

private:
  bool fail(Mp4Status status, std::string message) {
    result_.status = status;
    result_.message = std::move(message);
    return false;
  }
  bool corrupt(const std::string& what) {
    return fail(Mp4Status::Corrupt, what);
  }

  bool scanTopLevel();
  bool parseMoov(Bytes moov);
  bool parseAudioTrak(Bytes trak);
  bool parseSampleEntry(Bytes stsd);
  bool parseEsds(Bytes esds, uint32_t sample_entry_rate);
  bool parseAudioSpecificConfig(Bytes asc, uint32_t sample_entry_rate);
  bool buildPackets(Bytes stsz, Bytes stsc, Bytes chunk_offsets, bool offsets64);
  void parseSttsTotal(Bytes stts);
  void parseRoll(Bytes sgpd);
  bool parseElst(Bytes elst);
  std::optional<Smpb> findSmpb(Bytes meta);
  std::optional<Smpb> smpbFromIlst(Bytes ilst);
  bool chooseGapless(const std::optional<Smpb>& smpb);

  AudioFileStream& stream_;
  const uint64_t file_size_;
  Mp4ParseResult result_;

  uint32_t movie_timescale_ = 0;
  uint32_t media_timescale_ = 0;
  uint64_t media_duration_ = 0;
  int64_t stts_total_frames_ = -1; ///< -1 when stts is missing or disagrees with stsz
  std::vector<ElstEntry> elst_;
  bool has_elst_ = false;
};

bool Parser::scanTopLevel() {
  uint64_t offset = 0;
  for (int index = 0; index < kMaxTopLevelBoxes && offset < file_size_; ++index) {
    uint8_t header[16] = {};
    const size_t want = static_cast<size_t>(std::min<uint64_t>(16, file_size_ - offset));
    const size_t got = stream_.readAt(offset, header, want);
    if (stream_.hadReadError()) {
      return corrupt("read error");
    }
    if (got < 8) {
      return corrupt("truncated box header");
    }
    uint64_t size = be32(header);
    uint64_t header_size = 8;
    const uint32_t type = be32(header + 4);
    if (size == 1) {
      if (got < 16) {
        return corrupt("truncated box header");
      }
      size = be64(header + 8);
      header_size = 16;
    } else if (size == 0) {
      size = file_size_ - offset;
    }
    if (size < header_size) {
      return corrupt("invalid box size");
    }
    if (type == kMoov) {
      if (size > file_size_ - offset) {
        return corrupt("truncated moov box");
      }
      const uint64_t payload_size = size - header_size;
      if (payload_size > kMaxMoovBytes) {
        return corrupt("moov box too large");
      }
      std::vector<uint8_t> moov(static_cast<size_t>(payload_size));
      if (stream_.readAt(offset + header_size, moov.data(), moov.size()) != moov.size()) {
        return corrupt("truncated moov box");
      }
      return parseMoov(Bytes(moov.data(), moov.size()));
    }
    if (size > file_size_ - offset) {
      break; // truncated media data: no moov can follow
    }
    offset += size;
  }
  return corrupt("no moov box (truncated file)");
}

bool Parser::parseMoov(Bytes moov) {
  std::vector<Bytes> traks;
  std::vector<Bytes> udtas;
  std::vector<Bytes> metas;
  bool fragmented = false;
  {
    BoxIterator it(moov);
    Box box;
    for (;;) {
      const auto step = it.next(box);
      if (step == BoxIterator::Step::End) {
        break;
      }
      if (step == BoxIterator::Step::Corrupt) {
        return corrupt("corrupt moov box");
      }
      switch (box.type) {
      case kMvhd: {
        const Bytes p = box.payload;
        const size_t need = p.empty() ? 4 : (p[0] == 1 ? 32 : 20);
        if (p.size() < need) {
          return corrupt("truncated mvhd box");
        }
        movie_timescale_ = be32(p.data() + (p[0] == 1 ? 20 : 12));
        break;
      }
      case kMvex:
        fragmented = true;
        break;
      case kTrak:
        if (traks.size() >= kMaxTracks) {
          return corrupt("too many tracks");
        }
        traks.push_back(box.payload);
        break;
      case kUdta:
        udtas.push_back(box.payload);
        break;
      case kMeta:
        metas.push_back(box.payload);
        break;
      default:
        break;
      }
    }
  }
  if (fragmented) {
    return fail(Mp4Status::Unsupported, "fragmented MP4");
  }

  Bytes audio;
  bool found_audio = false;
  for (const Bytes trak : traks) {
    Bytes mdia;
    Bytes hdlr;
    Find f = findChild(trak, kMdia, mdia);
    if (f == Find::Corrupt) {
      return corrupt("corrupt trak box");
    }
    if (f == Find::Missing) {
      continue;
    }
    f = findChild(mdia, kHdlr, hdlr);
    if (f == Find::Corrupt) {
      return corrupt("corrupt mdia box");
    }
    if (f == Find::Missing) {
      continue;
    }
    if (hdlr.size() < 12) {
      return corrupt("truncated hdlr box");
    }
    if (be32(hdlr.data() + 8) == kSoun) {
      audio = trak;
      found_audio = true;
      break;
    }
  }
  if (!found_audio) {
    return fail(Mp4Status::Unsupported, "no audio track");
  }
  if (!parseAudioTrak(audio)) {
    return false;
  }

  std::optional<Smpb> smpb;
  for (const Bytes udta : udtas) {
    Bytes meta;
    if (findChild(udta, kMeta, meta) == Find::Found) {
      smpb = findSmpb(meta);
      if (smpb) {
        break;
      }
    }
  }
  if (!smpb) {
    for (const Bytes meta : metas) {
      smpb = findSmpb(meta);
      if (smpb) {
        break;
      }
    }
  }
  return chooseGapless(smpb);
}

bool Parser::parseAudioTrak(Bytes trak) {
  Bytes mdia;
  Bytes mdhd;
  Bytes minf;
  Bytes stbl;
  if (findChild(trak, kMdia, mdia) != Find::Found) {
    return corrupt("missing mdia box");
  }

  // Optional edit list.
  Bytes edts;
  const Find edts_found = findChild(trak, kEdts, edts);
  if (edts_found == Find::Corrupt) {
    return corrupt("corrupt edts box");
  }
  if (edts_found == Find::Found) {
    Bytes elst;
    const Find elst_found = findChild(edts, kElst, elst);
    if (elst_found == Find::Corrupt) {
      return corrupt("corrupt edts box");
    }
    if (elst_found == Find::Found && !parseElst(elst)) {
      return false;
    }
  }

  if (findChild(mdia, kMdhd, mdhd) != Find::Found) {
    return corrupt("missing mdhd box");
  }
  {
    const size_t need = mdhd.empty() ? 4 : (mdhd[0] == 1 ? 32 : 20);
    if (mdhd.size() < need) {
      return corrupt("truncated mdhd box");
    }
    const bool v1 = mdhd[0] == 1;
    media_timescale_ = be32(mdhd.data() + (v1 ? 20 : 12));
    media_duration_ = v1 ? be64(mdhd.data() + 24) : be32(mdhd.data() + 16);
    if (media_timescale_ == 0) {
      return corrupt("zero media timescale");
    }
  }
  if (findChild(mdia, kMinf, minf) != Find::Found || findChild(minf, kStbl, stbl) != Find::Found) {
    return corrupt("missing stbl box");
  }

  Bytes stsd;
  Bytes stts;
  Bytes stsc;
  Bytes stsz;
  Bytes stco;
  bool have_stsd = false;
  bool have_stts = false;
  bool have_stsc = false;
  bool have_stsz = false;
  bool have_stco = false;
  bool have_co64 = false;
  {
    BoxIterator it(stbl);
    Box box;
    for (;;) {
      const auto step = it.next(box);
      if (step == BoxIterator::Step::End) {
        break;
      }
      if (step == BoxIterator::Step::Corrupt) {
        return corrupt("corrupt stbl box");
      }
      switch (box.type) {
      case kStsd:
        stsd = box.payload;
        have_stsd = true;
        break;
      case kStts:
        stts = box.payload;
        have_stts = true;
        break;
      case kStsc:
        stsc = box.payload;
        have_stsc = true;
        break;
      case kStsz:
        stsz = box.payload;
        have_stsz = true;
        break;
      case kStz2:
        return fail(Mp4Status::Unsupported, "compact sample size table");
      case kStco:
        if (!have_stco && !have_co64) {
          stco = box.payload;
          have_stco = true;
        }
        break;
      case kCo64:
        if (!have_stco && !have_co64) {
          stco = box.payload;
          have_co64 = true;
        }
        break;
      case kSgpd:
        parseRoll(box.payload);
        break;
      default:
        break;
      }
    }
  }
  if (!have_stsd) {
    return corrupt("missing stsd box");
  }
  if (!parseSampleEntry(stsd)) {
    return false;
  }
  if (!have_stsc || !have_stsz || (!have_stco && !have_co64)) {
    return corrupt("missing sample table");
  }
  if (!buildPackets(stsz, stsc, stco, have_co64)) {
    return false;
  }
  if (have_stts) {
    parseSttsTotal(stts);
  }
  return true;
}

bool Parser::parseSampleEntry(Bytes stsd) {
  if (stsd.size() < 8) {
    return corrupt("truncated stsd box");
  }
  const uint32_t entry_count = be32(stsd.data() + 4);
  if (entry_count == 0) {
    return corrupt("empty stsd box");
  }
  BoxIterator it(stsd.subspan(8));
  Box entry;
  const auto step = it.next(entry);
  if (step != BoxIterator::Step::Box) {
    return corrupt("corrupt stsd box");
  }
  if (entry.type != kMp4a) {
    return fail(Mp4Status::Unsupported, "audio codec '" + fourccText(entry.type) + "'");
  }
  if (entry_count != 1) {
    return fail(Mp4Status::Unsupported, "more than one sample description");
  }
  const Bytes p = entry.payload;
  if (p.size() < 28) {
    return corrupt("truncated mp4a box");
  }
  const uint16_t sound_version = be16(p.data() + 8);
  size_t children = 28;
  if (sound_version == 1) {
    children += 16;
  } else if (sound_version == 2) {
    children += 36;
  } else if (sound_version != 0) {
    return corrupt("invalid mp4a sound version");
  }
  if (p.size() < children) {
    return corrupt("truncated mp4a box");
  }
  const uint32_t entry_rate = be32(p.data() + 24) >> 16; // 16.16 fixed point
  const Bytes tail = p.subspan(children);

  Bytes esds;
  Find f = findChild(tail, kEsds, esds);
  if (f == Find::Missing) {
    Bytes wave;
    f = findChild(tail, kWave, wave);
    if (f == Find::Found) {
      f = findChild(wave, kEsds, esds);
    }
  }
  if (f == Find::Corrupt) {
    return corrupt("corrupt mp4a box");
  }
  if (f == Find::Missing) {
    return corrupt("missing esds box");
  }
  return parseEsds(esds, entry_rate);
}

/// Reads one MPEG-4 descriptor header (tag, expandable length) from the front
/// of `cursor`; on success `cursor` starts at the descriptor body.
bool readDescriptor(Bytes& cursor, uint8_t& tag, Bytes& body) {
  if (cursor.size() < 2) {
    return false;
  }
  tag = cursor[0];
  size_t length = 0;
  size_t used = 1;
  for (int i = 0; i < 4; ++i) {
    if (used >= cursor.size()) {
      return false;
    }
    const uint8_t b = cursor[used++];
    length = (length << 7) | (b & 0x7Fu);
    if ((b & 0x80u) == 0) {
      break;
    }
  }
  if (length > cursor.size() - used) {
    return false;
  }
  body = cursor.subspan(used, length);
  cursor = cursor.subspan(used + length);
  return true;
}

bool Parser::parseEsds(Bytes esds, uint32_t sample_entry_rate) {
  if (esds.size() < 4) {
    return corrupt("truncated esds box");
  }
  Bytes descriptors = esds.subspan(4); // version and flags
  result_.track.config.es_descriptor.assign(descriptors.begin(), descriptors.end());

  uint8_t tag = 0;
  Bytes es;
  if (!readDescriptor(descriptors, tag, es) || tag != 0x03 || es.size() < 3) {
    return corrupt("invalid esds descriptor");
  }
  const uint8_t flags = es[2];
  size_t skip = 3;
  if ((flags & 0x80u) != 0) {
    skip += 2;
  }
  if ((flags & 0x40u) != 0) {
    if (es.size() <= skip) {
      return corrupt("invalid esds descriptor");
    }
    skip += 1u + static_cast<size_t>(es[skip]);
  }
  if ((flags & 0x20u) != 0) {
    skip += 2;
  }
  if (skip > es.size()) {
    return corrupt("invalid esds descriptor");
  }
  Bytes inner = es.subspan(skip);
  Bytes config;
  bool found = false;
  while (!inner.empty()) {
    Bytes body;
    if (!readDescriptor(inner, tag, body)) {
      return corrupt("invalid esds descriptor");
    }
    if (tag == 0x04) {
      config = body;
      found = true;
      break;
    }
  }
  if (!found || config.size() < 13) {
    return corrupt("missing decoder configuration");
  }
  const uint8_t object_type = config[0];
  if (object_type != 0x40 && object_type != 0x66 && object_type != 0x67 && object_type != 0x68) {
    return fail(Mp4Status::Unsupported,
                "MPEG-4 object type indication " + std::to_string(object_type));
  }
  result_.track.bit_rate_bps = be32(config.data() + 9);

  Bytes specific = config.subspan(13);
  Bytes asc;
  bool have_asc = false;
  while (!specific.empty()) {
    Bytes body;
    if (!readDescriptor(specific, tag, body)) {
      return corrupt("invalid esds descriptor");
    }
    if (tag == 0x05) {
      asc = body;
      have_asc = true;
      break;
    }
  }
  if (!have_asc || asc.size() < 2) {
    return corrupt("missing AudioSpecificConfig");
  }
  result_.track.config.audio_specific_config.assign(asc.begin(), asc.end());
  return parseAudioSpecificConfig(asc, sample_entry_rate);
}

bool Parser::parseAudioSpecificConfig(Bytes asc, uint32_t sample_entry_rate) {
  BitReader bits(asc);
  uint32_t aot = 0;
  uint32_t escape = 0;
  uint32_t sfi = 0;
  uint32_t rate = 0;
  uint32_t channel_config = 0;
  if (!bits.read(5, aot)) {
    return corrupt("truncated AudioSpecificConfig");
  }
  if (aot == 31) {
    if (!bits.read(6, escape)) {
      return corrupt("truncated AudioSpecificConfig");
    }
    aot = 32 + escape;
  }
  if (!bits.read(4, sfi)) {
    return corrupt("truncated AudioSpecificConfig");
  }
  if (sfi == 15) {
    if (!bits.read(24, rate)) {
      return corrupt("truncated AudioSpecificConfig");
    }
  } else if (sfi < 13) {
    rate = kAacSampleRates[sfi];
  } else {
    return corrupt("invalid AAC sampling frequency index");
  }
  if (!bits.read(4, channel_config)) {
    return corrupt("truncated AudioSpecificConfig");
  }
  if (aot == 5 || aot == 29) {
    return fail(Mp4Status::Unsupported, "HE-AAC (SBR) is not decoded; only AAC-LC");
  }
  if (aot != 2) {
    return fail(Mp4Status::Unsupported,
                "AAC object type " + std::to_string(aot) + " (only AAC-LC is decoded)");
  }
  uint32_t frame_length_flag = 0;
  uint32_t depends_on_core = 0;
  uint32_t extension_flag = 0;
  if (!bits.read(1, frame_length_flag) || !bits.read(1, depends_on_core)) {
    return corrupt("truncated AudioSpecificConfig");
  }
  uint32_t core_delay = 0;
  if ((depends_on_core != 0 && !bits.read(14, core_delay)) || !bits.read(1, extension_flag)) {
    return corrupt("truncated AudioSpecificConfig");
  }
  if (frame_length_flag != 0) {
    return fail(Mp4Status::Unsupported, "960-frame AAC");
  }
  // Backward-compatible extension: SBR (0x2b7) and parametric stereo (0x548).
  uint32_t sync = 0;
  if (bits.remaining() >= 16 && bits.peek(11, sync) && sync == 0x2b7) {
    uint32_t extension_aot = 0;
    uint32_t sbr_present = 0;
    bits.read(11, sync);
    if (bits.read(5, extension_aot) && extension_aot == 5 && bits.read(1, sbr_present) &&
        sbr_present != 0) {
      return fail(Mp4Status::Unsupported, "HE-AAC (SBR) is not decoded; only AAC-LC");
    }
  }
  if (bits.remaining() >= 12 && bits.peek(11, sync) && sync == 0x548) {
    uint32_t ps_present = 0;
    bits.read(11, sync);
    if (bits.read(1, ps_present) && ps_present != 0) {
      return fail(Mp4Status::Unsupported, "HE-AAC v2 (PS) is not decoded; only AAC-LC");
    }
  }
  // Implicit HE-AAC: the sample entry states twice the core rate.
  if (sample_entry_rate != 0 && sample_entry_rate == 2 * rate) {
    return fail(Mp4Status::Unsupported, "HE-AAC (implicit SBR) is not decoded; only AAC-LC");
  }
  if (rate == 0) {
    return corrupt("zero sample rate");
  }
  if (channel_config == 0) {
    return fail(Mp4Status::Unsupported, "AAC program config element");
  }
  if (channel_config > 2) {
    return fail(Mp4Status::Unsupported, "more than two channels");
  }
  AacConfig& config = result_.track.config;
  config.audio_object_type = aot;
  config.sample_rate = rate;
  config.channels = static_cast<uint16_t>(channel_config);
  return true;
}

bool Parser::buildPackets(Bytes stsz, Bytes stsc, Bytes chunk_offsets, bool offsets64) {
  if (stsz.size() < 12) {
    return corrupt("truncated stsz box");
  }
  const uint32_t uniform = be32(stsz.data() + 4);
  const uint32_t count = be32(stsz.data() + 8);
  if (count > file_size_) {
    return corrupt("access unit count exceeds the file size");
  }
  if (count > kMp4MaxPackets) {
    return fail(Mp4Status::Unsupported, "too many access units");
  }
  const Bytes sizes = stsz.subspan(12);
  if (uniform == 0 && sizes.size() / 4 < count) {
    return corrupt("truncated stsz box");
  }
  if (uniform > kMp4MaxPacketBytes) {
    return corrupt("access unit too large");
  }

  if (stsc.size() < 8) {
    return corrupt("truncated stsc box");
  }
  const uint32_t run_count = be32(stsc.data() + 4);
  if (run_count == 0 && count != 0) {
    return corrupt("empty stsc box");
  }
  if ((stsc.size() - 8) / 12 < run_count) {
    return corrupt("truncated stsc box");
  }
  const uint8_t* runs = stsc.data() + 8;
  uint32_t previous_first = 0;
  for (uint32_t i = 0; i < run_count; ++i) {
    const uint32_t first = be32(runs + 12 * static_cast<size_t>(i));
    const uint32_t per_chunk = be32(runs + 12 * static_cast<size_t>(i) + 4);
    const uint32_t description = be32(runs + 12 * static_cast<size_t>(i) + 8);
    if (first <= previous_first || (i == 0 && first != 1) || per_chunk == 0 || description != 1) {
      return corrupt("invalid stsc box");
    }
    previous_first = first;
  }

  if (chunk_offsets.size() < 8) {
    return corrupt("truncated chunk offset box");
  }
  const uint32_t chunk_count = be32(chunk_offsets.data() + 4);
  const size_t entry_bytes = offsets64 ? 8 : 4;
  if ((chunk_offsets.size() - 8) / entry_bytes < chunk_count) {
    return corrupt("truncated chunk offset box");
  }
  const uint8_t* offsets = chunk_offsets.data() + 8;

  Mp4AudioTrack& track = result_.track;
  track.packets.resize(count);
  uint32_t index = 0;
  uint32_t run = 0;
  uint32_t max_size = 0;
  for (uint32_t chunk = 1; chunk <= chunk_count && index < count; ++chunk) {
    while (run + 1 < run_count && be32(runs + 12 * static_cast<size_t>(run + 1)) <= chunk) {
      ++run;
    }
    const uint32_t per_chunk = be32(runs + 12 * static_cast<size_t>(run) + 4);
    const uint8_t* entry = offsets + entry_bytes * static_cast<size_t>(chunk - 1);
    uint64_t position = offsets64 ? be64(entry) : be32(entry);
    for (uint32_t k = 0; k < per_chunk && index < count; ++k, ++index) {
      const uint32_t size =
          uniform != 0 ? uniform : be32(sizes.data() + 4 * static_cast<size_t>(index));
      if (size == 0 || size > kMp4MaxPacketBytes) {
        return corrupt("invalid access unit size");
      }
      if (position > file_size_ || size > file_size_ - position) {
        return corrupt("access unit outside the file (truncated)");
      }
      track.packets[index] = Mp4Packet{position, size};
      position += size;
      max_size = std::max(max_size, size);
    }
  }
  if (index != count) {
    return corrupt("sample tables disagree on the access unit count");
  }
  track.max_packet_bytes = max_size;
  track.decoded_frames = static_cast<int64_t>(count) * kAacFramesPerPacket;
  return true;
}

void Parser::parseSttsTotal(Bytes stts) {
  if (stts.size() < 8) {
    return;
  }
  const uint32_t entries = be32(stts.data() + 4);
  if ((stts.size() - 8) / 8 < entries) {
    return;
  }
  uint64_t samples = 0;
  uint64_t total = 0;
  for (uint32_t i = 0; i < entries; ++i) {
    const uint64_t count = be32(stts.data() + 8 + 8 * static_cast<size_t>(i));
    const uint64_t delta = be32(stts.data() + 12 + 8 * static_cast<size_t>(i));
    samples += count;
    total += count * delta; // each factor < 2^32, at most 2^32 entries: cannot reach 2^64
    if (total > (uint64_t{1} << 62)) {
      return;
    }
  }
  if (samples != result_.track.packets.size()) {
    return;
  }
  stts_total_frames_ = rescale(total, media_timescale_, result_.track.config.sample_rate);
}

void Parser::parseRoll(Bytes sgpd) {
  // fullbox, grouping_type, [default_length (v1) | default_index (v2+)], count
  if (sgpd.size() < 12 || be32(sgpd.data() + 4) != kRoll) {
    return;
  }
  const uint8_t version = sgpd[0];
  size_t pos = 8;
  uint32_t default_length = 0;
  if (version == 1) {
    if (sgpd.size() < pos + 4) {
      return;
    }
    default_length = be32(sgpd.data() + pos);
    pos += 4;
  } else if (version >= 2) {
    pos += 4;
  }
  if (sgpd.size() < pos + 4) {
    return;
  }
  const uint32_t entries = be32(sgpd.data() + pos);
  pos += 4;
  int32_t most_negative = 0;
  for (uint32_t i = 0; i < entries; ++i) {
    uint32_t length = version == 1 ? default_length : 2;
    if (version == 1 && default_length == 0) {
      if (sgpd.size() < pos + 4) {
        return;
      }
      length = be32(sgpd.data() + pos);
      pos += 4;
    }
    if (length < 2 || sgpd.size() < pos || sgpd.size() - pos < length) {
      return;
    }
    most_negative = std::min(most_negative,
                             static_cast<int32_t>(static_cast<int16_t>(be16(sgpd.data() + pos))));
    pos += length;
  }
  result_.track.roll_distance_packets =
      std::min(static_cast<uint32_t>(-most_negative), kMaxRollPackets);
}

bool Parser::parseElst(Bytes elst) {
  if (elst.size() < 8) {
    return corrupt("truncated elst box");
  }
  const bool v1 = elst[0] == 1;
  const size_t entry_size = v1 ? 20 : 12;
  const uint32_t entries = be32(elst.data() + 4);
  if ((elst.size() - 8) / entry_size < entries) {
    return corrupt("truncated elst box");
  }
  has_elst_ = true;
  elst_.reserve(entries);
  for (uint32_t i = 0; i < entries; ++i) {
    const uint8_t* p = elst.data() + 8 + entry_size * static_cast<size_t>(i);
    ElstEntry e;
    if (v1) {
      e.segment_duration = be64(p);
      e.media_time = static_cast<int64_t>(be64(p + 8));
      e.rate_integer = be16(p + 16);
      e.rate_fraction = be16(p + 18);
    } else {
      e.segment_duration = be32(p);
      e.media_time = static_cast<int32_t>(be32(p + 4));
      e.rate_integer = be16(p + 8);
      e.rate_fraction = be16(p + 10);
    }
    elst_.push_back(e);
  }
  return true;
}

std::optional<Smpb> Parser::smpbFromIlst(Bytes ilst) {
  BoxIterator items(ilst);
  Box item;
  for (;;) {
    const auto step = items.next(item);
    if (step != BoxIterator::Step::Box) {
      return std::nullopt;
    }
    Bytes mean;
    Bytes name;
    Bytes data;
    bool have_mean = false;
    bool have_name = false;
    bool have_data = false;
    BoxIterator parts(item.payload);
    Box part;
    for (;;) {
      const auto s = parts.next(part);
      if (s != BoxIterator::Step::Box) {
        break;
      }
      if (part.type == kMean && !have_mean) {
        mean = part.payload;
        have_mean = true;
      } else if (part.type == kName && !have_name) {
        name = part.payload;
        have_name = true;
      } else if (part.type == kData && !have_data) {
        data = part.payload;
        have_data = true;
      }
    }
    if (!have_mean || !have_name || !have_data || mean.size() < 4 || name.size() < 4 ||
        data.size() < 8) {
      continue;
    }
    const std::string_view mean_text(reinterpret_cast<const char*>(mean.data()) + 4,
                                     mean.size() - 4);
    const std::string_view name_text(reinterpret_cast<const char*>(name.data()) + 4,
                                     name.size() - 4);
    if (mean_text != "com.apple.iTunes" || name_text != "iTunSMPB") {
      continue;
    }
    // " 00000000 PPPPPPPP RRRRRRRR VVVVVVVVVVVVVVVV ..." (hex words)
    const std::string_view text(reinterpret_cast<const char*>(data.data()) + 8, data.size() - 8);
    uint64_t words[4] = {};
    size_t word = 0;
    size_t pos = 0;
    while (word < 4) {
      while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n')) {
        ++pos;
      }
      const size_t begin = pos;
      uint64_t value = 0;
      while (pos < text.size()) {
        const char c = text[pos];
        uint64_t digit = 0;
        if (c >= '0' && c <= '9') {
          digit = static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
          digit = static_cast<uint64_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
          digit = static_cast<uint64_t>(c - 'A' + 10);
        } else {
          break;
        }
        value = (value << 4) | digit;
        ++pos;
      }
      const size_t digits = pos - begin;
      if (digits == 0 || digits > 16 ||
          (pos < text.size() && text[pos] != ' ' && text[pos] != '\t' && text[pos] != '\n' &&
           text[pos] != '\0')) {
        return std::nullopt;
      }
      words[word++] = value;
    }
    return Smpb{words[1], words[2], words[3]};
  }
}

std::optional<Smpb> Parser::findSmpb(Bytes meta) {
  // ISO meta is a fullbox; the QuickTime form has no version and flags.
  size_t skip = 4;
  if (meta.size() >= 12 && be32(meta.data() + 8) != kHdlr && be32(meta.data() + 4) == kHdlr) {
    skip = 0;
  }
  Bytes ilst;
  if (findChild(meta.subspan(skip), kIlst, ilst) != Find::Found) {
    return std::nullopt;
  }
  return smpbFromIlst(ilst);
}

bool Parser::chooseGapless(const std::optional<Smpb>& smpb) {
  Mp4AudioTrack& track = result_.track;
  const int64_t decoded = track.decoded_frames;

  // 1. iTunSMPB: sample-denominated and exact. Coherent when the audible span
  // fits inside the decoded frames.
  if (smpb && smpb->valid >= 1 && smpb->priming <= kFrameCap && smpb->valid <= kFrameCap &&
      static_cast<int64_t>(smpb->priming) + static_cast<int64_t>(smpb->valid) <= decoded) {
    track.gapless_source = Mp4GaplessSource::ITunSmpb;
    track.leading_trim_frames = static_cast<int64_t>(smpb->priming);
    track.valid_frames = static_cast<int64_t>(smpb->valid);
    track.trailing_trim_frames = decoded - track.leading_trim_frames - track.valid_frames;
    return true;
  }

  // 2. Edit list.
  const uint32_t rate = track.config.sample_rate;
  if (has_elst_) {
    if (elst_.size() != 1) {
      return fail(Mp4Status::Unsupported,
                  "edit list with " + std::to_string(elst_.size()) + " entries");
    }
    const ElstEntry& e = elst_[0];
    if (e.media_time < 0) {
      return fail(Mp4Status::Unsupported, "edit list with an empty edit");
    }
    if (e.rate_integer != 1 || e.rate_fraction != 0) {
      return fail(Mp4Status::Unsupported, "edit list with a media rate");
    }
    const int64_t priming = rescale(static_cast<uint64_t>(e.media_time), media_timescale_, rate);
    int64_t valid = 0;
    int64_t tolerance = 0;
    bool usable = true;
    if (e.segment_duration == 0) {
      valid = (stts_total_frames_ >= 0 ? stts_total_frames_ : decoded) - priming;
    } else if (movie_timescale_ == 0) {
      usable = false;
    } else {
      valid = rescale(e.segment_duration, movie_timescale_, rate);
      if (movie_timescale_ < rate) {
        // The movie timescale quantises the segment length; the media
        // duration, in sample units, is exact when the two agree.
        tolerance = static_cast<int64_t>((rate + movie_timescale_ - 1) / movie_timescale_);
        if (stts_total_frames_ >= 0) {
          const int64_t exact = stts_total_frames_ - priming;
          if (exact >= 1 && (exact > valid ? exact - valid : valid - exact) <= tolerance) {
            valid = exact;
          }
        }
      }
    }
    if (usable && valid > decoded - priming && valid - (decoded - priming) <= tolerance) {
      valid = decoded - priming; // rounding overshoot of the last tick
    }
    if (usable && priming >= 0 && valid >= 1 && priming + valid <= decoded) {
      track.gapless_source = Mp4GaplessSource::EditList;
      track.leading_trim_frames = priming;
      track.valid_frames = valid;
      track.trailing_trim_frames = decoded - priming - valid;
      return true;
    }
  }

  // 3. Nothing usable: no trim.
  track.gapless_source = Mp4GaplessSource::None;
  track.leading_trim_frames = 0;
  track.valid_frames = decoded;
  track.trailing_trim_frames = 0;
  return true;
}

} // namespace

bool sniffMp4(const uint8_t* head, size_t size) noexcept {
  return size >= 12 && head[4] == 'f' && head[5] == 't' && head[6] == 'y' && head[7] == 'p';
}

Mp4ParseResult parseMp4AudioTrack(AudioFileStream& stream) {
  Parser parser(stream);
  return parser.run();
}

} // namespace orpheus::audio_io
