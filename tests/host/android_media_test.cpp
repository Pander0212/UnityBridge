// SPDX-License-Identifier: GPL-3.0-or-later
// Host test for the NDK media API (engine/android_media, engine/mp4_demux): a synthetic MP4 with a
// reordered H.264-style video track and an AAC-style audio track, read through each kind of data source,
// and decoded by a stand-in backend.
#include "engine/android_media.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

using namespace UnityBridge;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } \
  } while (0)

using Bytes = std::vector<uint8_t>;

void Put32(Bytes& b, uint32_t v) { for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<uint8_t>(v >> s)); }
void Put16(Bytes& b, uint16_t v) { b.push_back(static_cast<uint8_t>(v >> 8)); b.push_back(static_cast<uint8_t>(v)); }
void PutN(Bytes& b, size_t n, uint8_t v = 0) { b.insert(b.end(), n, v); }
void Append(Bytes& b, const Bytes& c) { b.insert(b.end(), c.begin(), c.end()); }

Bytes Box(const char* type, const Bytes& payload) {
  Bytes b;
  Put32(b, static_cast<uint32_t>(payload.size() + 8));
  b.insert(b.end(), type, type + 4);
  Append(b, payload);
  return b;
}
Bytes Full(const char* type, uint8_t version, const Bytes& payload) {
  Bytes p {version, 0, 0, 0};
  Append(p, payload);
  return Box(type, p);
}
Bytes Cat(std::initializer_list<Bytes> parts) { Bytes b; for (const auto& p : parts) Append(b, p); return b; }

// Video: 5 samples in decoding order I P B B P (timescale 1000, 40 ms a frame, composition offsets for
// B-frames, an edit list starting at 80). Audio: 3 samples. Samples interleave: v v a v a v v a.
struct Movie {
  Bytes file;
  std::vector<Bytes> video, audio;
  std::vector<int64_t> videoOffsets, audioOffsets;
};

Movie MakeMovie(size_t prefix) {
  Movie m;
  for (int k = 0; k < 5; ++k) m.video.push_back(Bytes(100 + k * 10, static_cast<uint8_t>(0x10 + k)));
  for (int k = 0; k < 3; ++k) m.audio.push_back(Bytes(20 + k, static_cast<uint8_t>(0xa0 + k)));
  const char order[] = "vvavavva";
  Bytes mdat;
  size_t vi = 0, ai = 0;
  const size_t mdatStart = 24 /* ftyp */ + 8;  // offsets count from the movie's start, after the prefix
  for (const char* c = order; *c; ++c) {
    if (*c == 'v') { m.videoOffsets.push_back(static_cast<int64_t>(mdatStart + mdat.size())); Append(mdat, m.video[vi++]); }
    else { m.audioOffsets.push_back(static_cast<int64_t>(mdatStart + mdat.size())); Append(mdat, m.audio[ai++]); }
  }

  auto stco = [](const std::vector<int64_t>& offsets) {  // one sample a chunk
    Bytes p; Put32(p, static_cast<uint32_t>(offsets.size()));
    for (auto o : offsets) Put32(p, static_cast<uint32_t>(o));
    return Full("stco", 0, p);
  };
  auto stsz = [](const std::vector<Bytes>& samples) {
    Bytes p; Put32(p, 0); Put32(p, static_cast<uint32_t>(samples.size()));
    for (const auto& s : samples) Put32(p, static_cast<uint32_t>(s.size()));
    return Full("stsz", 0, p);
  };
  Bytes stsc1; Put32(stsc1, 1); Put32(stsc1, 1); Put32(stsc1, 1); Put32(stsc1, 1);

  // Video track.
  Bytes avcC {1, 0x64, 0, 0x1f, 0xff, 0xe1, 0, 4, 0x67, 0x64, 0, 0x1f, 1, 0, 2, 0x68, 0xee};
  Bytes avc1;
  PutN(avc1, 6); Put16(avc1, 1);  // reserved, data reference index
  PutN(avc1, 16); Put16(avc1, 320); Put16(avc1, 240);
  Put32(avc1, 0x00480000); Put32(avc1, 0x00480000); Put32(avc1, 0); Put16(avc1, 1); PutN(avc1, 32); Put16(avc1, 24); Put16(avc1, 0xffff);
  Append(avc1, Box("avcC", avcC));
  Bytes stsdV; Put32(stsdV, 1); Append(stsdV, Box("avc1", avc1));
  Bytes stts; Put32(stts, 1); Put32(stts, 5); Put32(stts, 40);
  // An IBBP-style pattern: dts 0,40,80,120,160 ms; composition offsets 40,120,0,0,40 -> pts 40,160,80,120,200,
  // minus the edit list's 40 -> 0,120,40,80,160.
  Bytes ctts; Put32(ctts, 4);
  Put32(ctts, 1); Put32(ctts, 40); Put32(ctts, 1); Put32(ctts, 120); Put32(ctts, 2); Put32(ctts, 0); Put32(ctts, 1); Put32(ctts, 40);
  Bytes stss; Put32(stss, 2); Put32(stss, 1); Put32(stss, 4);
  Bytes stblV = Cat({Full("stsd", 0, stsdV), Full("stts", 0, stts), Full("ctts", 0, ctts), Full("stss", 0, stss),
                     Full("stsc", 0, stsc1), stsz(m.video), stco(m.videoOffsets)});
  Bytes mdhdV; PutN(mdhdV, 8); Put32(mdhdV, 1000); Put32(mdhdV, 200); Put32(mdhdV, 0);
  Bytes hdlrV; Put32(hdlrV, 0); hdlrV.insert(hdlrV.end(), {'v', 'i', 'd', 'e'}); PutN(hdlrV, 13);
  Bytes tkhdV; PutN(tkhdV, 8); Put32(tkhdV, 1); PutN(tkhdV, 68);
  Bytes elst; Put32(elst, 1); Put32(elst, 200); Put32(elst, 40); Put32(elst, 0x00010000);
  Bytes trakV = Box("trak", Cat({Full("tkhd", 0, tkhdV), Box("edts", Full("elst", 0, elst)),
                                 Box("mdia", Cat({Full("mdhd", 0, mdhdV), Full("hdlr", 0, hdlrV),
                                                  Box("minf", Box("stbl", stblV))}))}));

  // Audio track (AAC LC, 44100 Hz, stereo: AudioSpecificConfig 0x12 0x10).
  Bytes esds {3, 25, 0, 1, 0, 4, 17, 0x40, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5, 2, 0x12, 0x10, 6, 1, 2};
  Bytes mp4a; PutN(mp4a, 6); Put16(mp4a, 1); Put16(mp4a, 0); PutN(mp4a, 6); Put16(mp4a, 2); Put16(mp4a, 16); PutN(mp4a, 4);
  Put32(mp4a, 44100u << 16);
  Append(mp4a, Full("esds", 0, esds));
  Bytes stsdA; Put32(stsdA, 1); Append(stsdA, Box("mp4a", mp4a));
  Bytes sttsA; Put32(sttsA, 1); Put32(sttsA, 3); Put32(sttsA, 1024);
  Bytes stblA = Cat({Full("stsd", 0, stsdA), Full("stts", 0, sttsA), Full("stsc", 0, stsc1), stsz(m.audio), stco(m.audioOffsets)});
  Bytes mdhdA; PutN(mdhdA, 8); Put32(mdhdA, 44100); Put32(mdhdA, 3072); Put32(mdhdA, 0);
  Bytes hdlrA; Put32(hdlrA, 0); hdlrA.insert(hdlrA.end(), {'s', 'o', 'u', 'n'}); PutN(hdlrA, 13);
  Bytes tkhdA; PutN(tkhdA, 8); Put32(tkhdA, 2); PutN(tkhdA, 68);
  Bytes trakA = Box("trak", Cat({Full("tkhd", 0, tkhdA), Box("mdia", Cat({Full("mdhd", 0, mdhdA), Full("hdlr", 0, hdlrA),
                                                                          Box("minf", Box("stbl", stblA))}))}));
  Bytes mvhd; PutN(mvhd, 96);

  PutN(m.file, prefix, 0xee);
  Append(m.file, Box("ftyp", Bytes {'i', 's', 'o', 'm', 0, 0, 2, 0, 'i', 's', 'o', 'm', 'a', 'v', 'c', '1'}));
  Append(m.file, Box("mdat", mdat));
  Append(m.file, Box("moov", Cat({Full("mvhd", 0, mvhd), trakV, trakA})));
  return m;
}

// The NDK functions, as the guest binds them.
template <typename F> F Fn(const char* name) {
  void* p = ub_android_media_symbol(name);
  if (p == nullptr) { std::fprintf(stderr, "FAIL: no %s\n", name); std::exit(1); }
  return reinterpret_cast<F>(p);
}

struct AMediaCodecBufferInfo { int32_t offset, size; int64_t presentationTimeUs; uint32_t flags; };

// A stand-in decoder: one frame per sample, I420 of the track's size, the first byte the sample's first.
class FakeBackend final : public AndroidMedia::Backend {
public:
  explicit FakeBackend(const Mp4::Track& t) { width = t.width; height = t.height; }
  bool Decode(const uint8_t* data, size_t size, int64_t ptsUs, std::vector<AndroidMedia::Frame>& out) override {
    (void)size;
    AndroidMedia::Frame f;
    f.ptsUs = ptsUs;
    f.data.assign(static_cast<size_t>(width * height * 3 / 2), data[0]);
    out.push_back(std::move(f));
    return true;
  }
};
std::unique_ptr<AndroidMedia::Backend> MakeFake(const Mp4::Track& t, std::string& error) {
  if (t.kind != Mp4::Track::Kind::Video) { error = "video only"; return nullptr; }
  return std::make_unique<FakeBackend>(t);
}

struct CallbackFile { const Bytes* data; int closed = 0; };
long CbReadAt(void* u, int64_t offset, void* buf, size_t size) {
  auto* f = static_cast<CallbackFile*>(u);
  if (offset >= static_cast<int64_t>(f->data->size())) return -1;
  size = std::min(size, std::min<size_t>(7, f->data->size() - static_cast<size_t>(offset)));  // short reads
  std::memcpy(buf, f->data->data() + offset, size);
  return static_cast<long>(size);
}
long CbGetSize(void* u) { return static_cast<long>(static_cast<CallbackFile*>(u)->data->size()); }
void CbClose(void* u) { ++static_cast<CallbackFile*>(u)->closed; }

} // namespace

int main() {
  using Ex = void;
  auto exNew = Fn<Ex* (*)()>("AMediaExtractor_new");
  auto exDelete = Fn<int (*)(Ex*)>("AMediaExtractor_delete");
  auto exSetFd = Fn<int (*)(Ex*, int, int64_t, int64_t)>("AMediaExtractor_setDataSourceFd");
  auto exSetPath = Fn<int (*)(Ex*, const char*)>("AMediaExtractor_setDataSource");
  auto exSetCustom = Fn<int (*)(Ex*, void*)>("AMediaExtractor_setDataSourceCustom");
  auto exCount = Fn<size_t (*)(Ex*)>("AMediaExtractor_getTrackCount");
  auto exFormat = Fn<void* (*)(Ex*, size_t)>("AMediaExtractor_getTrackFormat");
  auto exSelect = Fn<int (*)(Ex*, size_t)>("AMediaExtractor_selectTrack");
  auto exRead = Fn<long (*)(Ex*, uint8_t*, size_t)>("AMediaExtractor_readSampleData");
  auto exTrack = Fn<int (*)(Ex*)>("AMediaExtractor_getSampleTrackIndex");
  auto exTime = Fn<int64_t (*)(Ex*)>("AMediaExtractor_getSampleTime");
  auto exAdvance = Fn<bool (*)(Ex*)>("AMediaExtractor_advance");
  auto exSeek = Fn<int (*)(Ex*, int64_t, int)>("AMediaExtractor_seekTo");
  auto fmtInt32 = Fn<bool (*)(void*, const char*, int32_t*)>("AMediaFormat_getInt32");
  auto fmtInt64 = Fn<bool (*)(void*, const char*, int64_t*)>("AMediaFormat_getInt64");
  auto fmtFloat = Fn<bool (*)(void*, const char*, float*)>("AMediaFormat_getFloat");
  auto fmtString = Fn<bool (*)(void*, const char*, const char**)>("AMediaFormat_getString");
  auto fmtDelete = Fn<int (*)(void*)>("AMediaFormat_delete");
  auto dsNew = Fn<void* (*)()>("AMediaDataSource_new");
  auto dsDelete = Fn<void (*)(void*)>("AMediaDataSource_delete");
  auto dsUser = Fn<void (*)(void*, void*)>("AMediaDataSource_setUserdata");
  auto dsRead = Fn<void (*)(void*, long (*)(void*, int64_t, void*, size_t))>("AMediaDataSource_setReadAt");
  auto dsSize = Fn<void (*)(void*, long (*)(void*))>("AMediaDataSource_setGetSize");
  auto dsClose = Fn<void (*)(void*, void (*)(void*))>("AMediaDataSource_setClose");
  auto coCreate = Fn<void* (*)(const char*)>("AMediaCodec_createDecoderByType");
  auto coConfigure = Fn<int (*)(void*, void*, void*, void*, uint32_t)>("AMediaCodec_configure");
  auto coStart = Fn<int (*)(void*)>("AMediaCodec_start");
  auto coStop = Fn<int (*)(void*)>("AMediaCodec_stop");
  auto coFlush = Fn<int (*)(void*)>("AMediaCodec_flush");
  auto coDelete = Fn<int (*)(void*)>("AMediaCodec_delete");
  auto coInIdx = Fn<long (*)(void*, int64_t)>("AMediaCodec_dequeueInputBuffer");
  auto coInBuf = Fn<uint8_t* (*)(void*, size_t, size_t*)>("AMediaCodec_getInputBuffer");
  auto coQueue = Fn<int (*)(void*, size_t, int64_t, size_t, uint64_t, uint32_t)>("AMediaCodec_queueInputBuffer");
  auto coOutIdx = Fn<long (*)(void*, AMediaCodecBufferInfo*, int64_t)>("AMediaCodec_dequeueOutputBuffer");
  auto coOutBuf = Fn<uint8_t* (*)(void*, size_t, size_t*)>("AMediaCodec_getOutputBuffer");
  auto coRelease = Fn<int (*)(void*, size_t, bool)>("AMediaCodec_releaseOutputBuffer");
  auto coOutFormat = Fn<void* (*)(void*)>("AMediaCodec_getOutputFormat");

  CHECK(ub_android_media_name(0) != nullptr);
  CHECK(ub_android_media_symbol("AMediaCodec_nonexistent") == nullptr);

  const size_t prefix = 37;
  Movie m = MakeMovie(prefix);
  char path[] = "/tmp/ub-media-test-XXXXXX";
  const int fd = mkstemp(path);
  CHECK(fd >= 0);
  CHECK(write(fd, m.file.data(), m.file.size()) == static_cast<ssize_t>(m.file.size()));

  // 1. A range of a file descriptor (the file after the prefix), video only.
  Ex* e = exNew();
  CHECK(exSetFd(e, fd, static_cast<int64_t>(prefix), static_cast<int64_t>(m.file.size() - prefix)) == 0);
  CHECK(exCount(e) == 1);
  void* f = exFormat(e, 0);
  const char* mime = nullptr;
  int32_t w = 0, h = 0, color = 0, fpsInt = 0;
  int64_t dur = 0;
  float fps = 0;
  CHECK(fmtString(f, "mime", &mime) && std::string(mime) == "video/avc");
  CHECK(fmtInt32(f, "width", &w) && w == 320);
  CHECK(fmtInt32(f, "height", &h) && h == 240);
  CHECK(fmtInt64(f, "durationUs", &dur) && dur == 200000);
  CHECK(fmtInt32(f, "color-format", &color) && color == 19);
  CHECK(fmtFloat(f, "frame-rate", &fps) && fps > 24.9f && fps < 25.1f);
  CHECK(fmtInt32(f, "frame-rate", &fpsInt) && fpsInt == 25);
  CHECK(!fmtString(f, "width", &mime));
  CHECK(exTrack(e) == -1);  // nothing selected yet
  CHECK(exSelect(e, 0) == 0);
  const int64_t expectPts[] = {0, 120000, 40000, 80000, 160000};  // (dts + cts - 40 ms edit) in us
  uint8_t sample[512];
  for (int k = 0; k < 5; ++k) {
    CHECK(exTrack(e) == 0);
    CHECK(exTime(e) == expectPts[k]);
    CHECK(exRead(e, sample, sizeof(sample)) == static_cast<long>(m.video[k].size()) && sample[0] == m.video[k][0]);
    CHECK(exRead(e, sample, 10) == -1);  // too small a buffer
    const bool more = exAdvance(e);
    CHECK(more == (k < 4));
  }
  CHECK(exTime(e) == -1);
  fmtDelete(f);
  exDelete(e);

  // 2. The whole file by path, with audio listed: interleaved in file order, sample bytes right.
  AndroidMedia::SetAudioTracks(true);
  Movie m0 = MakeMovie(0);
  char path0[] = "/tmp/ub-media-test0-XXXXXX";
  const int fd0 = mkstemp(path0);
  CHECK(fd0 >= 0 && write(fd0, m0.file.data(), m0.file.size()) == static_cast<ssize_t>(m0.file.size()));
  close(fd0);
  e = exNew();
  CHECK(exSetPath(e, path0) == 0);
  CHECK(exCount(e) == 2);
  void* fa = exFormat(e, 1);
  int32_t rate = 0, channels = 0;
  CHECK(fmtString(fa, "mime", &mime) && std::string(mime) == "audio/mp4a-latm");
  CHECK(fmtInt32(fa, "sample-rate", &rate) && rate == 44100);
  CHECK(fmtInt32(fa, "channel-count", &channels) && channels == 2);
  fmtDelete(fa);
  exSelect(e, 0);
  exSelect(e, 1);
  const char order[] = "vvavavva";
  size_t vi = 0, ai = 0;
  uint8_t buf[512];
  for (const char* c = order; *c; ++c) {
    const int t = exTrack(e);
    CHECK(t == (*c == 'v' ? 0 : 1));
    const Bytes& want = *c == 'v' ? m.video[vi++] : m.audio[ai++];
    const long n = exRead(e, buf, sizeof(buf));
    CHECK(n == static_cast<long>(want.size()) && std::memcmp(buf, want.data(), want.size()) == 0);
    exAdvance(e);
  }
  CHECK(exTrack(e) == -1);
  // Seeking (sync samples: pts 0 and 80 ms). Audio follows the video's time and comes later in the file.
  CHECK(exSeek(e, 50000, 0) == 0);
  CHECK(exTrack(e) == 0 && exTime(e) == 0);
  CHECK(exSeek(e, 100000, 0) == 0);
  CHECK(exTrack(e) == 0 && exTime(e) == 80000);
  CHECK(exSeek(e, 10000, 1) == 0);
  CHECK(exTrack(e) == 0 && exTime(e) == 80000);
  CHECK(exSeek(e, 30000, 2) == 0);
  CHECK(exTrack(e) == 0 && exTime(e) == 0);
  exDelete(e);
  AndroidMedia::SetAudioTracks(false);

  // 3. The game's own data source callbacks (with short reads); close is called when the extractor goes.
  CallbackFile cf {&m0.file};
  void* ds = dsNew();
  dsUser(ds, &cf);
  dsRead(ds, &CbReadAt);
  dsSize(ds, &CbGetSize);
  dsClose(ds, &CbClose);
  e = exNew();
  CHECK(exSetCustom(e, ds) == 0);
  dsDelete(ds);
  CHECK(exCount(e) == 1);
  exSelect(e, 0);

  // 4. Decoding with the stand-in backend: format change first, frames in presentation order, then EOS.
  AndroidMedia::SetBackendFactory(&MakeFake);
  CHECK(coCreate("video/vp9") == nullptr);
  void* codec = coCreate("video/avc");
  CHECK(codec != nullptr);
  void* vf = exFormat(e, 0);
  CHECK(coConfigure(codec, vf, nullptr, nullptr, 0) == 0);
  fmtDelete(vf);
  CHECK(coStart(codec) == 0);
  std::vector<int64_t> outPts;
  std::vector<uint8_t> outFirst;
  bool formatSeen = false, eos = false, inputDone = false;
  for (int guard = 0; guard < 100 && !eos; ++guard) {
    if (!inputDone) {
      const long in = coInIdx(codec, 0);
      if (in >= 0) {
        size_t cap = 0;
        uint8_t* p = coInBuf(codec, static_cast<size_t>(in), &cap);
        const long n = exRead(e, p, cap);
        if (n < 0) { coQueue(codec, static_cast<size_t>(in), 0, 0, 0, 4); inputDone = true; }
        else { coQueue(codec, static_cast<size_t>(in), 0, static_cast<size_t>(n), static_cast<uint64_t>(exTime(e)), 0); exAdvance(e); }
      }
    }
    AMediaCodecBufferInfo info {};
    const long out = coOutIdx(codec, &info, 1000);
    if (out == -2) {
      formatSeen = true;
      void* of = coOutFormat(codec);
      int32_t stride = 0, slice = 0, cf2 = 0;
      CHECK(fmtInt32(of, "stride", &stride) && stride == 320);
      CHECK(fmtInt32(of, "slice-height", &slice) && slice == 240);
      CHECK(fmtInt32(of, "color-format", &cf2) && cf2 == 19);
      fmtDelete(of);
    } else if (out >= 0) {
      CHECK(formatSeen);
      size_t size = 0;
      uint8_t* p = coOutBuf(codec, static_cast<size_t>(out), &size);
      if (info.flags & 4) { eos = true; CHECK(info.size == 0); }
      else {
        CHECK(p != nullptr && size == 320 * 240 * 3 / 2 && info.size == static_cast<int32_t>(size));
        outPts.push_back(info.presentationTimeUs);
        outFirst.push_back(p[0]);
      }
      coRelease(codec, static_cast<size_t>(out), false);
    }
  }
  CHECK(eos);
  CHECK((outPts == std::vector<int64_t> {0, 40000, 80000, 120000, 160000}));
  CHECK((outFirst == std::vector<uint8_t> {0x10, 0x12, 0x13, 0x11, 0x14}));  // decode order I P B B P -> I B B P P
  CHECK(coFlush(codec) == 0);
  CHECK(coInIdx(codec, 0) >= 0);
  CHECK(coStop(codec) == 0);
  CHECK(coDelete(codec) == 0);
  CHECK(cf.closed == 0);
  exDelete(e);
  CHECK(cf.closed == 1);

  // 5. Not an MP4 file: the extractor says so.
  Bytes junk(1000, 0x5a);
  CallbackFile jf {&junk};
  ds = dsNew(); dsUser(ds, &jf); dsRead(ds, &CbReadAt); dsSize(ds, &CbGetSize);
  e = exNew();
  CHECK(exSetCustom(e, ds) != 0);
  CHECK(exCount(e) == 0);
  exDelete(e);
  dsDelete(ds);

  close(fd);
  unlink(path);
  unlink(path0);
  if (g_failures) { std::fprintf(stderr, "%d failure(s)\n", g_failures); return 1; }
  std::printf("android-media-test: all passed\n");
  return 0;
}
