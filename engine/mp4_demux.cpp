// SPDX-License-Identifier: GPL-3.0-or-later
// MP4 demuxing: see mp4_demux.h.
#include "engine/mp4_demux.h"

#include <algorithm>
#include <cstring>

namespace UnityBridge::Mp4 {

bool MemorySource::ReadAt(int64_t offset, void* data, size_t size) {
  if (offset < 0 || static_cast<uint64_t>(offset) > data_.size() || size > data_.size() - static_cast<size_t>(offset))
    return false;
  std::memcpy(data, data_.data() + offset, size);
  return true;
}

namespace {

uint16_t U16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t U64(const uint8_t* p) { return uint64_t(U32(p)) << 32 | U32(p + 4); }

// A run of boxes in memory.
struct Box {
  uint32_t type = 0;
  const uint8_t* data = nullptr;  // payload
  size_t size = 0;                // payload size
};

constexpr uint32_t Tag(const char (&s)[5]) {
  return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]);
}

std::vector<Box> Children(const uint8_t* p, size_t n) {
  std::vector<Box> out;
  size_t at = 0;
  while (n - at >= 8) {
    uint64_t size = U32(p + at);
    const uint32_t type = U32(p + at + 4);
    size_t header = 8;
    if (size == 1) {
      if (n - at < 16) break;
      size = U64(p + at + 8);
      header = 16;
    } else if (size == 0) {
      size = n - at;
    }
    if (size < header || size > n - at) break;
    out.push_back({type, p + at + header, static_cast<size_t>(size - header)});
    at += static_cast<size_t>(size);
  }
  return out;
}

const Box* Find(const std::vector<Box>& boxes, uint32_t type) {
  for (const Box& b : boxes)
    if (b.type == type) return &b;
  return nullptr;
}

int64_t ToUs(int64_t value, uint32_t timescale) {
  if (timescale == 0) return 0;
  const int64_t whole = value / timescale, part = value % timescale;
  return whole * 1000000 + part * 1000000 / timescale;
}

// An MPEG-4 descriptor's length: up to four bytes of seven bits each.
bool DescriptorLength(const uint8_t*& p, const uint8_t* end, uint32_t& len) {
  len = 0;
  for (int k = 0; k < 4; ++k) {
    if (p >= end) return false;
    const uint8_t b = *p++;
    len = len << 7 | (b & 0x7f);
    if (!(b & 0x80)) return true;
  }
  return true;
}

// esds: ES_Descriptor (3) > DecoderConfigDescriptor (4) > DecoderSpecificInfo (5).
std::vector<uint8_t> AudioSpecificConfig(const Box& esds) {
  if (esds.size < 4) return {};
  const uint8_t* p = esds.data + 4;  // version and flags
  const uint8_t* end = esds.data + esds.size;
  uint32_t len = 0;
  if (p >= end || *p++ != 3 || !DescriptorLength(p, end, len) || end - p < 3) return {};
  p += 2;  // ES_ID
  const uint8_t flags = *p++;
  if (flags & 0x80) p += 2;
  if (flags & 0x40) { if (p >= end) return {}; p += 1 + *p; }
  if (flags & 0x20) p += 2;
  if (p >= end || *p++ != 4 || !DescriptorLength(p, end, len) || end - p < 13) return {};
  p += 13;
  if (p >= end || *p++ != 5 || !DescriptorLength(p, end, len) || static_cast<size_t>(end - p) < len) return {};
  return {p, p + len};
}

bool ParseTrack(const Box& trak, Track& t, std::string& error) {
  const auto kids = Children(trak.data, trak.size);
  const Box* tkhd = Find(kids, Tag("tkhd"));
  if (tkhd && tkhd->size >= 20) t.trackId = U32(tkhd->data + (tkhd->data[0] == 1 ? 20 : 12));
  const Box* mdia = Find(kids, Tag("mdia"));
  if (!mdia) return false;
  const auto media = Children(mdia->data, mdia->size);
  const Box* hdlr = Find(media, Tag("hdlr"));
  const Box* mdhd = Find(media, Tag("mdhd"));
  const Box* minf = Find(media, Tag("minf"));
  if (!hdlr || hdlr->size < 12 || !mdhd || !minf) return false;
  const uint32_t handler = U32(hdlr->data + 8);
  if (handler == Tag("vide")) t.kind = Track::Kind::Video;
  else if (handler == Tag("soun")) t.kind = Track::Kind::Audio;
  else return false;

  int64_t mediaDuration = 0;
  if (mdhd->data[0] == 1 && mdhd->size >= 32) { t.timescale = U32(mdhd->data + 20); mediaDuration = static_cast<int64_t>(U64(mdhd->data + 24)); }
  else if (mdhd->size >= 20) { t.timescale = U32(mdhd->data + 12); mediaDuration = U32(mdhd->data + 16); }
  if (t.timescale == 0) { error = "track without a timescale"; return false; }

  // The edit list's first media edit says where presentation starts (B-frame delay).
  int64_t shift = 0;
  if (const Box* edts = Find(kids, Tag("edts"))) {
    const auto e = Children(edts->data, edts->size);
    if (const Box* elst = Find(e, Tag("elst")); elst && elst->size >= 8) {
      const bool v1 = elst->data[0] == 1;
      const uint32_t n = U32(elst->data + 4);
      const size_t entry = v1 ? 20 : 12;
      for (uint32_t k = 0; k < n && 8 + (k + 1) * entry <= elst->size; ++k) {
        const uint8_t* q = elst->data + 8 + k * entry;
        const int64_t mediaTime = v1 ? static_cast<int64_t>(U64(q + 8)) : static_cast<int32_t>(U32(q + 4));
        if (mediaTime >= 0) { shift = mediaTime; break; }
      }
    }
  }

  const auto mi = Children(minf->data, minf->size);
  const Box* stbl = Find(mi, Tag("stbl"));
  if (!stbl) return false;
  const auto st = Children(stbl->data, stbl->size);
  const Box* stsd = Find(st, Tag("stsd"));
  if (!stsd || stsd->size < 16) return false;
  const auto entries = Children(stsd->data + 8, stsd->size - 8);
  if (entries.empty()) return false;
  const Box& entry = entries[0];
  if (t.kind == Track::Kind::Video) {
    if (entry.type == Tag("avc1") || entry.type == Tag("avc3")) { t.mime = "video/avc"; t.configBox = "avcC"; }
    else if (entry.type == Tag("hvc1") || entry.type == Tag("hev1")) { t.mime = "video/hevc"; t.configBox = "hvcC"; }
    else return false;
    if (entry.size < 78) return false;
    t.width = U16(entry.data + 24);
    t.height = U16(entry.data + 26);
    const auto ext = Children(entry.data + 78, entry.size - 78);
    const Box* cfg = Find(ext, Tag(t.configBox == "avcC" ? "avcC" : "hvcC"));
    if (!cfg) { error = "video track without " + t.configBox; return false; }
    t.config.assign(cfg->data, cfg->data + cfg->size);
  } else {
    if (entry.type != Tag("mp4a") || entry.size < 28) return false;
    t.mime = "audio/mp4a-latm";
    const uint16_t version = U16(entry.data + 8);
    t.channels = U16(entry.data + 16);
    t.sampleRate = static_cast<int>(U32(entry.data + 24) >> 16);
    const size_t skip = version == 1 ? 44 : version == 2 ? 64 : 28;
    if (entry.size < skip) return false;
    auto ext = Children(entry.data + skip, entry.size - skip);
    const Box* esds = Find(ext, Tag("esds"));
    if (!esds) {  // QuickTime: inside a wave box
      if (const Box* wave = Find(ext, Tag("wave"))) { ext = Children(wave->data, wave->size); esds = Find(ext, Tag("esds")); }
    }
    if (esds) t.audioConfig = AudioSpecificConfig(*esds);
    if (t.audioConfig.size() >= 2) {  // the config's own rate and channels win
      static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
      const int index = (t.audioConfig[0] & 7) << 1 | t.audioConfig[1] >> 7;
      const int channels = (t.audioConfig[1] >> 3) & 15;
      if (index < 13) t.sampleRate = rates[index];
      if (channels > 0 && channels < 8) t.channels = channels;
    }
  }

  // Sample sizes.
  std::vector<uint32_t> sizes;
  if (const Box* stsz = Find(st, Tag("stsz")); stsz && stsz->size >= 12) {
    const uint32_t fixed = U32(stsz->data + 4), n = U32(stsz->data + 8);
    if (fixed == 0 && stsz->size < 12 + uint64_t(n) * 4) { error = "short stsz"; return false; }
    sizes.resize(n);
    for (uint32_t k = 0; k < n; ++k) sizes[k] = fixed ? fixed : U32(stsz->data + 12 + k * 4);
  } else if (const Box* stz2 = Find(st, Tag("stz2")); stz2 && stz2->size >= 12) {
    const uint8_t bits = stz2->data[7];
    const uint32_t n = U32(stz2->data + 8);
    if ((bits != 4 && bits != 8 && bits != 16) || stz2->size < 12 + (uint64_t(n) * bits + 7) / 8) { error = "bad stz2"; return false; }
    sizes.resize(n);
    for (uint32_t k = 0; k < n; ++k) {
      const uint8_t* q = stz2->data + 12;
      sizes[k] = bits == 16 ? U16(q + k * 2) : bits == 8 ? q[k] : (k & 1 ? q[k / 2] & 15 : q[k / 2] >> 4);
    }
  } else {
    error = "track without sample sizes";
    return false;
  }
  const size_t count = sizes.size();

  // Chunk offsets and the samples in each chunk.
  std::vector<int64_t> chunks;
  if (const Box* stco = Find(st, Tag("stco")); stco && stco->size >= 8) {
    const uint32_t n = U32(stco->data + 4);
    if (stco->size < 8 + uint64_t(n) * 4) { error = "short stco"; return false; }
    for (uint32_t k = 0; k < n; ++k) chunks.push_back(U32(stco->data + 8 + k * 4));
  } else if (const Box* co64 = Find(st, Tag("co64")); co64 && co64->size >= 8) {
    const uint32_t n = U32(co64->data + 4);
    if (co64->size < 8 + uint64_t(n) * 8) { error = "short co64"; return false; }
    for (uint32_t k = 0; k < n; ++k) chunks.push_back(static_cast<int64_t>(U64(co64->data + 8 + k * 8)));
  } else {
    error = "track without chunk offsets";
    return false;
  }
  const Box* stsc = Find(st, Tag("stsc"));
  if (!stsc || stsc->size < 8) { error = "track without stsc"; return false; }
  const uint32_t nsc = U32(stsc->data + 4);
  if (stsc->size < 8 + uint64_t(nsc) * 12) { error = "short stsc"; return false; }

  t.samples.resize(count);
  size_t sample = 0;
  for (uint32_t e = 0; e < nsc && sample < count; ++e) {
    const uint32_t first = U32(stsc->data + 8 + e * 12), per = U32(stsc->data + 12 + e * 12);
    const uint32_t last = e + 1 < nsc ? U32(stsc->data + 8 + (e + 1) * 12) : static_cast<uint32_t>(chunks.size() + 1);
    for (uint32_t c = first; c < last && c >= 1 && c <= chunks.size() && sample < count; ++c) {
      int64_t at = chunks[c - 1];
      for (uint32_t k = 0; k < per && sample < count; ++k, ++sample) {
        t.samples[sample].offset = at;
        t.samples[sample].size = sizes[sample];
        at += sizes[sample];
      }
    }
  }
  if (sample < count) { error = "stsc covers fewer samples than stsz"; return false; }

  // Decoding times (stts), composition offsets (ctts), sync samples (stss).
  const Box* stts = Find(st, Tag("stts"));
  if (!stts || stts->size < 8) { error = "track without stts"; return false; }
  std::vector<int64_t> dts(count, 0);
  {
    const uint32_t n = U32(stts->data + 4);
    if (stts->size < 8 + uint64_t(n) * 8) { error = "short stts"; return false; }
    int64_t now = 0;
    size_t k = 0;
    for (uint32_t e = 0; e < n && k < count; ++e) {
      const uint32_t times = U32(stts->data + 8 + e * 8), delta = U32(stts->data + 12 + e * 8);
      for (uint32_t r = 0; r < times && k < count; ++r) { dts[k++] = now; now += delta; }
    }
    for (; k < count; ++k) dts[k] = now;
  }
  std::vector<int64_t> cts(count, 0);
  if (const Box* ctts = Find(st, Tag("ctts")); ctts && ctts->size >= 8) {
    const bool signedOffsets = ctts->data[0] == 1;
    const uint32_t n = U32(ctts->data + 4);
    if (ctts->size < 8 + uint64_t(n) * 8) { error = "short ctts"; return false; }
    size_t k = 0;
    for (uint32_t e = 0; e < n && k < count; ++e) {
      const uint32_t times = U32(ctts->data + 8 + e * 8);
      const uint32_t raw = U32(ctts->data + 12 + e * 8);
      const int64_t off = signedOffsets ? static_cast<int32_t>(raw) : static_cast<int64_t>(raw);
      for (uint32_t r = 0; r < times && k < count; ++r) cts[k++] = off;
    }
  }
  std::vector<bool> sync(count, true);
  if (const Box* stss = Find(st, Tag("stss")); stss && stss->size >= 8) {
    const uint32_t n = U32(stss->data + 4);
    if (stss->size < 8 + uint64_t(n) * 4) { error = "short stss"; return false; }
    std::fill(sync.begin(), sync.end(), false);
    for (uint32_t e = 0; e < n; ++e) {
      const uint32_t s = U32(stss->data + 8 + e * 4);
      if (s >= 1 && s <= count) sync[s - 1] = true;
    }
  }
  for (size_t k = 0; k < count; ++k) {
    Sample& s = t.samples[k];
    s.ptsUs = std::max<int64_t>(0, ToUs(dts[k] + cts[k] - shift, t.timescale));
    s.sync = sync[k];
    t.maxSampleSize = std::max(t.maxSampleSize, s.size);
    if (cts[k] != cts[0]) t.reorders = true;
  }
  t.durationUs = ToUs(mediaDuration, t.timescale);
  if (t.durationUs <= 0 && count) t.durationUs = t.samples.back().ptsUs;
  return true;
}

} // namespace

bool Demuxer::Open(std::shared_ptr<Source> source, std::string& error) {
  source_ = std::move(source);
  tracks_.clear();
  const int64_t size = source_->Size();
  int64_t at = 0;
  std::vector<uint8_t> moov;
  while (at + 8 <= size) {
    uint8_t h[16];
    if (!source_->ReadAt(at, h, 8)) break;
    uint64_t boxSize = U32(h);
    const uint32_t type = U32(h + 4);
    int64_t header = 8;
    if (boxSize == 1) {
      if (at + 16 > size || !source_->ReadAt(at + 8, h + 8, 8)) break;
      boxSize = U64(h + 8);
      header = 16;
    } else if (boxSize == 0) {
      boxSize = static_cast<uint64_t>(size - at);
    }
    if (boxSize < static_cast<uint64_t>(header) || boxSize > static_cast<uint64_t>(size - at)) break;
    if (type == Tag("moov")) {
      if (boxSize - header > (256u << 20)) { error = "moov larger than 256 MiB"; return false; }
      moov.resize(static_cast<size_t>(boxSize - header));
      if (!source_->ReadAt(at + header, moov.data(), moov.size())) { error = "cannot read moov"; return false; }
      break;
    }
    at += static_cast<int64_t>(boxSize);
  }
  if (moov.empty()) { error = "no moov box (not an MP4 file, or a fragmented one)"; return false; }
  for (const Box& b : Children(moov.data(), moov.size())) {
    if (b.type != Tag("trak")) continue;
    Track t;
    std::string trackError;
    if (ParseTrack(b, t, trackError) && !t.samples.empty()) tracks_.push_back(std::move(t));
    else if (!trackError.empty() && error.empty()) error = trackError;
  }
  if (tracks_.empty()) {
    if (error.empty()) error = "no video or audio track this demuxer can read";
    return false;
  }
  return true;
}

} // namespace UnityBridge::Mp4
