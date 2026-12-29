// SPDX-License-Identifier: MIT
#pragma once

// Builds small MP4/M4A files for the AAC tests: valid container structure with
// access units whose first four bytes are their index, so a fake packet decoder
// can derive PCM from the packet. The AAC payload is not real audio.

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace orpheus::tests::aac {

using Bytes = std::vector<uint8_t>;

struct SmpbSpec {
  uint32_t priming = 0;
  uint32_t remainder = 0;
  uint64_t valid = 0;
};

struct ElstEntrySpec {
  int64_t media_time = 0;
  uint64_t segment_duration = 0;
  uint16_t rate_integer = 1;
};

struct Mp4Spec {
  uint32_t sample_rate = 44100;
  uint16_t channels = 2;
  /// 0: the AudioSpecificConfig channel configuration equals `channels`.
  uint32_t channel_config = 0;
  uint32_t object_type = 2;
  uint32_t packets = 40;
  uint32_t packets_per_chunk = 3;
  bool uniform_packet_size = false;
  std::string sample_entry = "mp4a";
  /// 0: none; 1: SBR extension present with the flag off (what ffmpeg writes);
  /// 2: SBR extension with the flag on; 3: explicit hierarchical SBR (AOT 5).
  int sbr_signalling = 0;
  bool implicit_sbr_sample_entry = false; ///< Sample entry states twice the rate
  bool audio_track = true;                ///< false: a video track only
  std::optional<SmpbSpec> smpb;
  std::string smpb_text; ///< Overrides the formatted iTunSMPB text when non-empty
  std::vector<ElstEntrySpec> elst;
  uint32_t movie_timescale = 0; ///< 0: the sample rate
  uint32_t media_timescale = 0; ///< 0: the sample rate
  /// >= 0: the media duration in frames; stts then ends with a short packet.
  int64_t media_duration_frames = -1;
  int roll_distance = 0; ///< Negative: a `roll` sample group with this distance
  bool moov_last = false;
  bool co64 = false;
  bool mdat_largesize = false;
  bool mdat_size_zero = false; ///< mdat runs to the end of the file
  bool fragmented = false;
  uint32_t bit_rate = 96000;
};

inline void put16(Bytes& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v >> 8));
  out.push_back(static_cast<uint8_t>(v));
}
inline void put32(Bytes& out, uint32_t v) {
  put16(out, v >> 16);
  put16(out, v & 0xFFFFu);
}
inline void put64(Bytes& out, uint64_t v) {
  put32(out, static_cast<uint32_t>(v >> 32));
  put32(out, static_cast<uint32_t>(v & 0xFFFFFFFFull));
}
inline void putText(Bytes& out, const std::string& text) {
  out.insert(out.end(), text.begin(), text.end());
}
inline void append(Bytes& out, const Bytes& more) {
  out.insert(out.end(), more.begin(), more.end());
}

inline Bytes box(const std::string& type, const Bytes& payload) {
  Bytes out;
  put32(out, static_cast<uint32_t>(8 + payload.size()));
  putText(out, type);
  append(out, payload);
  return out;
}

inline Bytes fullBox(const std::string& type, uint32_t version, const Bytes& payload) {
  Bytes inner;
  put32(inner, version << 24);
  append(inner, payload);
  return box(type, inner);
}

class BitWriter {
public:
  void write(uint32_t value, int bits) {
    for (int i = bits - 1; i >= 0; --i) {
      if (used_ == 0) {
        bytes_.push_back(0);
      }
      if (((value >> i) & 1u) != 0) {
        bytes_.back() = static_cast<uint8_t>(bytes_.back() | (0x80u >> used_));
      }
      used_ = (used_ + 1) % 8;
    }
  }
  const Bytes& bytes() const {
    return bytes_;
  }

private:
  Bytes bytes_;
  int used_ = 0;
};

inline uint32_t rateIndex(uint32_t rate) {
  constexpr uint32_t rates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                  22050, 16000, 12000, 11025, 8000,  7350};
  for (uint32_t i = 0; i < 13; ++i) {
    if (rates[i] == rate) {
      return i;
    }
  }
  return 15;
}

inline Bytes audioSpecificConfig(const Mp4Spec& spec) {
  const uint32_t config = spec.channel_config != 0 ? spec.channel_config : spec.channels;
  BitWriter w;
  const uint32_t index = rateIndex(spec.sample_rate);
  if (spec.sbr_signalling == 3) {
    w.write(5, 5);
    w.write(index, 4);
    w.write(config, 4);
    w.write(index, 4); // extension sampling frequency
    w.write(spec.object_type, 5);
  } else {
    w.write(spec.object_type, 5);
    w.write(index, 4);
    if (index == 15) {
      w.write(spec.sample_rate, 24);
    }
    w.write(config, 4);
  }
  w.write(0, 3); // frameLengthFlag, dependsOnCoreCoder, extensionFlag
  if (spec.sbr_signalling == 1 || spec.sbr_signalling == 2) {
    w.write(0x2b7, 11);
    w.write(5, 5);
    w.write(spec.sbr_signalling == 2 ? 1u : 0u, 1);
  }
  return w.bytes();
}

inline Bytes descriptor(uint8_t tag, const Bytes& body) {
  Bytes out{tag, static_cast<uint8_t>(body.size())};
  append(out, body);
  return out;
}

inline Bytes esdsBox(const Mp4Spec& spec) {
  Bytes config;
  config.push_back(0x40);
  config.push_back(0x15);
  config.insert(config.end(), {0, 0, 0});
  put32(config, spec.bit_rate);
  put32(config, spec.bit_rate);
  append(config, descriptor(0x05, audioSpecificConfig(spec)));
  Bytes es;
  put16(es, 1); // ES_ID
  es.push_back(0);
  append(es, descriptor(0x04, config));
  append(es, descriptor(0x06, Bytes{0x02}));
  return fullBox("esds", 0, descriptor(0x03, es));
}

inline Bytes packetBytes(const Mp4Spec& spec, uint32_t index) {
  Bytes out;
  put32(out, index);
  const size_t extra = spec.uniform_packet_size ? 12 : 4 + (index % 7);
  out.insert(out.end(), extra, static_cast<uint8_t>(0xA5));
  return out;
}

inline std::string smpbText(const SmpbSpec& s) {
  char text[160];
  std::snprintf(text, sizeof(text),
                " 00000000 %08X %08X %016llX 00000000 00000000 00000000 00000000 00000000 "
                "00000000 00000000",
                s.priming, s.remainder, static_cast<unsigned long long>(s.valid));
  return text;
}

inline Bytes handler(const std::string& type) {
  Bytes p;
  put32(p, 0);
  putText(p, type);
  p.insert(p.end(), 12, 0);
  p.push_back(0);
  return fullBox("hdlr", 0, p);
}

inline Bytes buildTrak(const Mp4Spec& spec, uint32_t media_ts, const std::vector<uint32_t>& sizes,
                       uint64_t first_chunk_offset) {
  const uint32_t count = static_cast<uint32_t>(sizes.size());
  // stsd
  Bytes entry(6, 0);
  put16(entry, 1);
  put16(entry, 0);
  put16(entry, 0);
  put32(entry, 0);
  put16(entry, spec.channels);
  put16(entry, 16);
  put16(entry, 0);
  put16(entry, 0);
  put32(entry, (spec.implicit_sbr_sample_entry ? spec.sample_rate * 2 : spec.sample_rate) << 16);
  if (spec.sample_entry == "mp4a") {
    append(entry, esdsBox(spec));
  } else {
    append(entry, box("dfLa", Bytes(8, 0)));
  }
  Bytes stsd_payload;
  put32(stsd_payload, 1);
  append(stsd_payload, box(spec.sample_entry, entry));
  const Bytes stsd = fullBox("stsd", 0, stsd_payload);

  // stts
  Bytes stts_payload;
  if (spec.media_duration_frames >= 0 && count > 0) {
    const int64_t last = spec.media_duration_frames - static_cast<int64_t>(count - 1) * 1024;
    put32(stts_payload, 2);
    put32(stts_payload, count - 1);
    put32(stts_payload, 1024);
    put32(stts_payload, 1);
    put32(stts_payload, static_cast<uint32_t>(last));
  } else {
    put32(stts_payload, 1);
    put32(stts_payload, count);
    put32(stts_payload, 1024);
  }
  const Bytes stts = fullBox("stts", 0, stts_payload);

  // stsc, stsz, chunk offsets
  Bytes stsc_payload;
  put32(stsc_payload, 1);
  put32(stsc_payload, 1);
  put32(stsc_payload, spec.packets_per_chunk);
  put32(stsc_payload, 1);
  const Bytes stsc = fullBox("stsc", 0, stsc_payload);

  Bytes stsz_payload;
  put32(stsz_payload, spec.uniform_packet_size ? sizes.empty() ? 0 : sizes[0] : 0);
  put32(stsz_payload, count);
  if (!spec.uniform_packet_size) {
    for (uint32_t s : sizes) {
      put32(stsz_payload, s);
    }
  }
  const Bytes stsz = fullBox("stsz", 0, stsz_payload);

  std::vector<uint64_t> chunk_offsets;
  uint64_t offset = first_chunk_offset;
  for (uint32_t i = 0; i < count; ++i) {
    if (i % spec.packets_per_chunk == 0) {
      chunk_offsets.push_back(offset);
    }
    offset += sizes[i];
  }
  Bytes co_payload;
  put32(co_payload, static_cast<uint32_t>(chunk_offsets.size()));
  for (uint64_t o : chunk_offsets) {
    if (spec.co64) {
      put64(co_payload, o);
    } else {
      put32(co_payload, static_cast<uint32_t>(o));
    }
  }
  const Bytes chunk_box = fullBox(spec.co64 ? "co64" : "stco", 0, co_payload);

  Bytes stbl_payload;
  append(stbl_payload, stsd);
  append(stbl_payload, stts);
  append(stbl_payload, stsc);
  append(stbl_payload, stsz);
  append(stbl_payload, chunk_box);
  if (spec.roll_distance < 0) {
    Bytes sgpd;
    putText(sgpd, "roll");
    put32(sgpd, 2);
    put32(sgpd, 1);
    put16(sgpd, static_cast<uint16_t>(static_cast<int16_t>(spec.roll_distance)));
    append(stbl_payload, fullBox("sgpd", 1, sgpd));
  }

  Bytes mdhd;
  put32(mdhd, 0);
  put32(mdhd, 0);
  put32(mdhd, media_ts);
  const int64_t media_frames =
      spec.media_duration_frames >= 0 ? spec.media_duration_frames : int64_t{count} * 1024;
  put32(mdhd, static_cast<uint32_t>(media_frames));
  put32(mdhd, 0x55C40000u);

  Bytes minf_payload;
  append(minf_payload, box("smhd", Bytes(8, 0)));
  append(minf_payload, box("stbl", stbl_payload));
  Bytes mdia_payload;
  append(mdia_payload, fullBox("mdhd", 0, mdhd));
  append(mdia_payload, handler(spec.audio_track ? "soun" : "vide"));
  append(mdia_payload, box("minf", minf_payload));

  Bytes trak_payload;
  append(trak_payload, fullBox("tkhd", 0, Bytes(80, 0)));
  if (!spec.elst.empty()) {
    Bytes elst;
    put32(elst, static_cast<uint32_t>(spec.elst.size()));
    for (const ElstEntrySpec& e : spec.elst) {
      put32(elst, static_cast<uint32_t>(e.segment_duration));
      put32(elst, static_cast<uint32_t>(static_cast<int32_t>(e.media_time)));
      put16(elst, e.rate_integer);
      put16(elst, 0);
    }
    append(trak_payload, box("edts", fullBox("elst", 0, elst)));
  }
  append(trak_payload, box("mdia", mdia_payload));
  return box("trak", trak_payload);
}

inline Bytes buildUdta(const Mp4Spec& spec) {
  Bytes item;
  append(item, fullBox("mean", 0,
                       Bytes{'c', 'o', 'm', '.', 'a', 'p', 'p', 'l', 'e', '.', 'i', 'T', 'u', 'n',
                             'e', 's'}));
  append(item, fullBox("name", 0, Bytes{'i', 'T', 'u', 'n', 'S', 'M', 'P', 'B'}));
  Bytes data;
  put32(data, 1);
  put32(data, 0);
  putText(data, spec.smpb_text.empty() ? smpbText(*spec.smpb) : spec.smpb_text);
  append(item, box("data", data));
  Bytes ilst = box("----", item);
  Bytes meta_payload;
  append(meta_payload, handler("mdir"));
  append(meta_payload, box("ilst", ilst));
  return box("udta", fullBox("meta", 0, meta_payload));
}

/// A complete file for `spec`.
inline Bytes buildMp4(const Mp4Spec& spec) {
  const uint32_t movie_ts = spec.movie_timescale != 0 ? spec.movie_timescale : spec.sample_rate;
  const uint32_t media_ts = spec.media_timescale != 0 ? spec.media_timescale : spec.sample_rate;
  std::vector<Bytes> packets;
  std::vector<uint32_t> sizes;
  Bytes mdat_payload;
  for (uint32_t i = 0; i < spec.packets; ++i) {
    packets.push_back(packetBytes(spec, i));
    sizes.push_back(static_cast<uint32_t>(packets.back().size()));
    append(mdat_payload, packets.back());
  }

  Bytes ftyp_payload;
  putText(ftyp_payload, "M4A ");
  put32(ftyp_payload, 0);
  putText(ftyp_payload, "M4A mp42isom");
  const Bytes ftyp = box("ftyp", ftyp_payload);

  Bytes mdat;
  if (spec.mdat_largesize) {
    put32(mdat, 1);
    putText(mdat, "mdat");
    put64(mdat, 16 + mdat_payload.size());
  } else {
    put32(mdat, spec.mdat_size_zero ? 0u : static_cast<uint32_t>(8 + mdat_payload.size()));
    putText(mdat, "mdat");
  }
  const size_t mdat_header = mdat.size();
  append(mdat, mdat_payload);

  auto buildMoov = [&](uint64_t mdat_payload_offset) {
    Bytes mv;
    put32(mv, 0);
    put32(mv, 0);
    put32(mv, movie_ts);
    put32(mv, 0);
    mv.insert(mv.end(), 80, 0);
    Bytes moov_payload;
    append(moov_payload, fullBox("mvhd", 0, mv));
    if (spec.fragmented) {
      append(moov_payload, box("mvex", Bytes{}));
    }
    append(moov_payload, buildTrak(spec, media_ts, sizes, mdat_payload_offset));
    if (spec.smpb || !spec.smpb_text.empty()) {
      append(moov_payload, buildUdta(spec));
    }
    return box("moov", moov_payload);
  };

  Bytes file = ftyp;
  if (spec.moov_last) {
    append(file, mdat);
    append(file, buildMoov(ftyp.size() + mdat_header));
  } else {
    const size_t moov_size = buildMoov(0).size();
    append(file, buildMoov(ftyp.size() + moov_size + mdat_header));
    append(file, mdat);
  }
  return file;
}

/// Offset of the first box of `type` (the position of its size field), or -1.
inline int64_t findBox(const Bytes& file, const std::string& type, size_t from = 0) {
  for (size_t i = from + 4; i + 4 <= file.size(); ++i) {
    if (file[i] == static_cast<uint8_t>(type[0]) && file[i + 1] == static_cast<uint8_t>(type[1]) &&
        file[i + 2] == static_cast<uint8_t>(type[2]) &&
        file[i + 3] == static_cast<uint8_t>(type[3])) {
      return static_cast<int64_t>(i - 4);
    }
  }
  return -1;
}

} // namespace orpheus::tests::aac
