// SPDX-License-Identifier: GPL-3.0-or-later
// Android's NDK media API: see android_media.h.
#include "engine/android_media.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace UnityBridge::AndroidMedia {

#if defined(__APPLE__)
std::unique_ptr<Backend> VideoToolboxBackend(const Mp4::Track& track, std::string& error);  // android_media_vt.cpp
#endif

namespace {

constexpr int kOk = 0;
constexpr int kErrorUnknown = -10000;
constexpr int kErrorMalformed = -10001;
constexpr int kErrorUnsupported = -10002;
constexpr int kErrorInvalidObject = -10003;
constexpr int kErrorInvalidParameter = -10004;
constexpr int kErrorInvalidOperation = -10005;

constexpr long kTryAgainLater = -1;
constexpr long kOutputFormatChanged = -2;

constexpr uint32_t kBufferFlagCodecConfig = 2;
constexpr uint32_t kBufferFlagEndOfStream = 4;

constexpr int kColorFormatYuv420Planar = 19;  // MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Planar

std::atomic<BackendFactory> g_factory {
#if defined(__APPLE__)
    &VideoToolboxBackend
#else
    nullptr
#endif
};
// Audio tracks are listed where a backend decodes AAC (Apple: AudioToolbox).
std::atomic<bool> g_audio {
#if defined(__APPLE__)
    true
#else
    false
#endif
};
GuestIo g_io;

long HostPread(int fd, void* data, size_t size, long offset) { return ::pread(fd, data, size, offset); }
int HostOpen(const char* path, int flags, unsigned mode) { return ::open(path, flags, mode); }

const GuestIo& Io() {
  static const GuestIo host = [] {
    GuestIo io;
    io.open = &HostOpen;
    io.pread = &HostPread;
    io.close = &::close;
    return io;
  }();
  return g_io.pread ? g_io : host;
}

void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  std::fprintf(stderr, "UB_MEDIA %s\n", line);
}

// ---- data sources ------------------------------------------------------------------------------------

// A range of a host file descriptor this code owns.
class FdSource final : public Mp4::Source {
public:
  FdSource(int fd, int64_t base, int64_t size, long (*pread)(int, void*, size_t, long), int (*close)(int))
      : fd_(fd), base_(base), size_(size), pread_(pread), close_(close) {}
  ~FdSource() override { close_(fd_); }
  int64_t Size() override { return size_; }
  bool ReadAt(int64_t offset, void* data, size_t size) override {
    if (offset < 0 || offset > size_ || static_cast<int64_t>(size) > size_ - offset) return false;
    auto* p = static_cast<uint8_t*>(data);
    while (size) {
      const long got = pread_(fd_, p, size, static_cast<long>(base_ + offset));
      if (got <= 0) return false;
      p += got; size -= static_cast<size_t>(got); offset += got;
    }
    return true;
  }

private:
  int fd_;
  int64_t base_, size_;
  long (*pread_)(int, void*, size_t, long);
  int (*close_)(int);
};

} // namespace
} // namespace UnityBridge::AndroidMedia

// The NDK's object types. The guest only ever holds pointers to them.
struct AMediaDataSource {
  void* userdata = nullptr;
  long (*readAt)(void* userdata, int64_t offset, void* buffer, size_t size) = nullptr;
  long (*getSize)(void* userdata) = nullptr;
  void (*close)(void* userdata) = nullptr;
};

struct AMediaFormat {
  struct Value {
    char type = 'i';  // 'i' int32, 'l' int64, 'f' float, 'd' double, 's' string
    int64_t i = 0;
    double f = 0;
    std::string s;
  };
  std::map<std::string, Value, std::less<>> values;
  std::shared_ptr<const UnityBridge::Mp4::Track> track;  // set on a track's format; what configure() decodes
};

namespace UnityBridge::AndroidMedia {
namespace {

// The game's AMediaDataSource: its callbacks, called on the thread that uses the extractor.
class CallbackSource final : public Mp4::Source {
public:
  explicit CallbackSource(const AMediaDataSource& ds) : ds_(ds) {}
  ~CallbackSource() override { if (ds_.close) ds_.close(ds_.userdata); }
  int64_t Size() override {
    const long n = ds_.getSize ? ds_.getSize(ds_.userdata) : -1;
    return n >= 0 ? n : (int64_t(1) << 50);
  }
  bool ReadAt(int64_t offset, void* data, size_t size) override {
    auto* p = static_cast<uint8_t*>(data);
    while (size) {
      const long got = ds_.readAt(ds_.userdata, offset, p, size);
      if (got <= 0) return false;
      p += got; size -= static_cast<size_t>(got); offset += got;
    }
    return true;
  }

private:
  AMediaDataSource ds_;
};

} // namespace
} // namespace UnityBridge::AndroidMedia

struct AMediaExtractor {
  std::shared_ptr<UnityBridge::Mp4::Demuxer> demux;
  std::vector<size_t> exposed;   // demuxer track indices the guest sees
  std::vector<bool> selected;    // per exposed track
  std::vector<size_t> next;      // per exposed track: its next sample
};

struct AMediaCodec {
  std::mutex mutex;
  std::condition_variable ready;
  std::string mime;
  bool video = true;
  std::shared_ptr<const UnityBridge::Mp4::Track> track;
  std::unique_ptr<UnityBridge::AndroidMedia::Backend> backend;
  bool configured = false, started = false;
  std::vector<std::vector<uint8_t>> inputs;
  std::vector<bool> inputFree;
  struct Output {
    std::vector<uint8_t> data;
    int64_t ptsUs = 0;
    uint32_t flags = 0;
    bool busy = false;
  };
  std::vector<Output> outputs;
  std::deque<UnityBridge::AndroidMedia::Frame> pending;  // sorted by presentation time
  size_t reorderDepth = 0;
  bool inputEnded = false, endSent = false, formatAnnounced = false;
  uint64_t decoded = 0, failed = 0;
};

struct AMediaCodecBufferInfo {
  int32_t offset;
  int32_t size;
  int64_t presentationTimeUs;
  uint32_t flags;
};

namespace UnityBridge::AndroidMedia {
namespace {

// ---- AMediaFormat ------------------------------------------------------------------------------------

AMediaFormat* FormatNew() { return new AMediaFormat; }
int FormatDelete(AMediaFormat* f) { delete f; return kOk; }

const AMediaFormat::Value* Get(const AMediaFormat* f, const char* name) {
  if (f == nullptr || name == nullptr) return nullptr;
  const auto it = f->values.find(std::string_view(name));
  return it == f->values.end() ? nullptr : &it->second;
}

// Android's getters are strict about the type; these also convert between numbers, which costs nothing
// here and spares a game that asks for a frame rate as an int what a real codec reports as a float.
bool FormatGetInt32(AMediaFormat* f, const char* name, int32_t* out) {
  const auto* v = Get(f, name);
  if (!v || v->type == 's') return false;
  if (out) *out = v->type == 'f' || v->type == 'd' ? static_cast<int32_t>(v->f + 0.5) : static_cast<int32_t>(v->i);
  return true;
}
bool FormatGetInt64(AMediaFormat* f, const char* name, int64_t* out) {
  const auto* v = Get(f, name);
  if (!v || v->type == 's') return false;
  if (out) *out = v->type == 'f' || v->type == 'd' ? static_cast<int64_t>(v->f) : v->i;
  return true;
}
bool FormatGetFloat(AMediaFormat* f, const char* name, float* out) {
  const auto* v = Get(f, name);
  if (!v || v->type == 's') return false;
  if (out) *out = v->type == 'f' || v->type == 'd' ? static_cast<float>(v->f) : static_cast<float>(v->i);
  return true;
}
bool FormatGetDouble(AMediaFormat* f, const char* name, double* out) {
  const auto* v = Get(f, name);
  if (!v || v->type == 's') return false;
  if (out) *out = v->type == 'f' || v->type == 'd' ? v->f : static_cast<double>(v->i);
  return true;
}
bool FormatGetSize(AMediaFormat* f, const char* name, size_t* out) {
  int64_t v = 0;
  if (!FormatGetInt64(f, name, &v)) return false;
  if (out) *out = static_cast<size_t>(v);
  return true;
}
bool FormatGetString(AMediaFormat* f, const char* name, const char** out) {
  const auto* v = Get(f, name);
  if (!v || v->type != 's') return false;
  if (out) *out = v->s.c_str();
  return true;
}
bool FormatGetBuffer(AMediaFormat* f, const char* name, void** data, size_t* size) {
  (void)f; (void)name; (void)data; (void)size;
  return false;
}
void Set(AMediaFormat* f, const char* name, AMediaFormat::Value v) {
  if (f && name) f->values[name] = std::move(v);
}
void FormatSetInt32(AMediaFormat* f, const char* name, int32_t v) { Set(f, name, {'i', v, 0, {}}); }
void FormatSetInt64(AMediaFormat* f, const char* name, int64_t v) { Set(f, name, {'l', v, 0, {}}); }
void FormatSetFloat(AMediaFormat* f, const char* name, float v) { Set(f, name, {'f', 0, v, {}}); }
void FormatSetDouble(AMediaFormat* f, const char* name, double v) { Set(f, name, {'d', 0, v, {}}); }
void FormatSetSize(AMediaFormat* f, const char* name, size_t v) { Set(f, name, {'l', static_cast<int64_t>(v), 0, {}}); }
void FormatSetString(AMediaFormat* f, const char* name, const char* v) { Set(f, name, {'s', 0, 0, v ? v : ""}); }
void FormatSetBuffer(AMediaFormat* f, const char* name, const void* data, size_t size) { (void)f; (void)name; (void)data; (void)size; }
const char* FormatToString(AMediaFormat* f) {
  static thread_local std::string s;
  s = "AMediaFormat{";
  if (f)
    for (const auto& [k, v] : f->values) {
      s += k + "=";
      s += v.type == 's' ? v.s : v.type == 'f' || v.type == 'd' ? std::to_string(v.f) : std::to_string(v.i);
      s += ", ";
    }
  s += "}";
  return s.c_str();
}

AMediaFormat* TrackFormat(const std::shared_ptr<const Mp4::Track>& t) {
  auto* f = new AMediaFormat;
  f->track = t;
  FormatSetString(f, "mime", t->mime.c_str());
  FormatSetInt64(f, "durationUs", t->durationUs);
  FormatSetInt32(f, "max-input-size", static_cast<int32_t>(t->maxSampleSize + 64));
  FormatSetInt32(f, "track-id", static_cast<int32_t>(t->trackId));
  FormatSetString(f, "language", "und");
  if (t->kind == Mp4::Track::Kind::Video) {
    FormatSetInt32(f, "width", t->width);
    FormatSetInt32(f, "height", t->height);
    FormatSetInt32(f, "color-format", kColorFormatYuv420Planar);
    FormatSetInt32(f, "rotation-degrees", 0);
    if (t->durationUs > 0) {
      const double fps = static_cast<double>(t->samples.size()) * 1e6 / static_cast<double>(t->durationUs);
      FormatSetFloat(f, "frame-rate", static_cast<float>(fps));
    }
  } else {
    FormatSetInt32(f, "channel-count", t->channels);
    FormatSetInt32(f, "sample-rate", t->sampleRate);
    FormatSetInt32(f, "pcm-encoding", 2);
  }
  return f;
}

// ---- AMediaDataSource --------------------------------------------------------------------------------

AMediaDataSource* DataSourceNew() { return new AMediaDataSource; }
void DataSourceDelete(AMediaDataSource* ds) { delete ds; }
void DataSourceSetUserdata(AMediaDataSource* ds, void* u) { if (ds) ds->userdata = u; }
void DataSourceSetReadAt(AMediaDataSource* ds, long (*f)(void*, int64_t, void*, size_t)) { if (ds) ds->readAt = f; }
void DataSourceSetGetSize(AMediaDataSource* ds, long (*f)(void*)) { if (ds) ds->getSize = f; }
void DataSourceSetClose(AMediaDataSource* ds, void (*f)(void*)) { if (ds) ds->close = f; }

// ---- AMediaExtractor ---------------------------------------------------------------------------------

AMediaExtractor* ExtractorNew() { return new AMediaExtractor; }
int ExtractorDelete(AMediaExtractor* e) { delete e; return kOk; }

int Open(AMediaExtractor* e, std::shared_ptr<Mp4::Source> source, const char* what) {
  if (e == nullptr) return kErrorInvalidObject;
  auto demux = std::make_shared<Mp4::Demuxer>();
  std::string error;
  if (!demux->Open(std::move(source), error)) {
    Log("extractor: %s: %s", what, error.c_str());
    return kErrorMalformed;
  }
  e->demux = demux;
  e->exposed.clear();
  const auto& tracks = demux->Tracks();
  std::string list;
  for (size_t k = 0; k < tracks.size(); ++k) {
    const auto& t = tracks[k];
    const bool shown = t.kind == Mp4::Track::Kind::Video || g_audio.load();
    if (shown) e->exposed.push_back(k);
    char one[160];
    if (t.kind == Mp4::Track::Kind::Video)
      std::snprintf(one, sizeof(one), "%s %dx%d %zu samples %.2f s%s; ", t.mime.c_str(), t.width, t.height,
                    t.samples.size(), static_cast<double>(t.durationUs) / 1e6, t.reorders ? " (reordered)" : "");
    else
      std::snprintf(one, sizeof(one), "%s %d Hz x%d %zu samples%s; ", t.mime.c_str(), t.sampleRate, t.channels,
                    t.samples.size(), shown ? "" : " (not listed)");
    list += one;
  }
  e->selected.assign(e->exposed.size(), false);
  e->next.assign(e->exposed.size(), 0);
  Log("extractor: %s: %s", what, list.c_str());
  return kOk;
}

int ExtractorSetDataSourceFd(AMediaExtractor* e, int fd, int64_t offset, int64_t length) {
  const GuestIo& io = Io();
  if (length <= 0) {
    struct stat st {};
    if (fstat(fd, &st) != 0) return kErrorInvalidParameter;
    length = st.st_size - offset;
  }
  // The caller closes `fd` when this returns. A plain file is read through a duplicate; one of Husk's
  // virtual descriptors (a stored entry of the APK, its offset known only to Husk) is read into memory.
  int dupFd = dup(fd);
  bool plain = dupFd >= 0;
  if (plain) {
    uint8_t a[16], b[16];
    const size_t n = static_cast<size_t>(std::min<int64_t>(16, length));
    const int64_t probes[2] = {offset, offset + length - static_cast<int64_t>(n)};
    for (const int64_t at : probes)
      if (io.pread(fd, a, n, static_cast<long>(at)) != static_cast<long>(n) ||
          ::pread(dupFd, b, n, static_cast<off_t>(at)) != static_cast<ssize_t>(n) || std::memcmp(a, b, n) != 0)
        plain = false;
  }
  char what[64];
  std::snprintf(what, sizeof(what), "fd %d +%lld (%lld bytes)", fd, static_cast<long long>(offset), static_cast<long long>(length));
  if (plain) return Open(e, std::make_shared<FdSource>(dupFd, offset, length, &HostPread, &::close), what);
  if (dupFd >= 0) ::close(dupFd);
  if (length > (int64_t(512) << 20)) { Log("extractor: %s: too large to read into memory", what); return kErrorUnsupported; }
  std::vector<uint8_t> data(static_cast<size_t>(length));
  size_t got = 0;
  while (got < data.size()) {
    const long n = io.pread(fd, data.data() + got, data.size() - got, static_cast<long>(offset + static_cast<int64_t>(got)));
    if (n <= 0) { Log("extractor: %s: read failed after %zu bytes", what, got); return kErrorMalformed; }
    got += static_cast<size_t>(n);
  }
  return Open(e, std::make_shared<Mp4::MemorySource>(std::move(data)), what);
}

int ExtractorSetDataSource(AMediaExtractor* e, const char* location) {
  if (location == nullptr) return kErrorInvalidParameter;
  std::string path = location;
  if (path.rfind("file://", 0) == 0) path = path.substr(7);
  if (path.find("://") != std::string::npos) { Log("extractor: %s: only files are played", location); return kErrorUnsupported; }
  const GuestIo& io = Io();
  const int fd = io.open(path.c_str(), O_RDONLY, 0);
  if (fd < 0) { Log("extractor: cannot open %s", path.c_str()); return kErrorUnknown; }
  // The size from the end: a guest descriptor's pread is bounded by its (virtual) file.
  int64_t lo = 0, hi = int64_t(1) << 40;
  uint8_t byte;
  while (lo < hi) {  // the first offset with nothing to read
    const int64_t mid = lo + (hi - lo) / 2;
    if (io.pread(fd, &byte, 1, static_cast<long>(mid)) == 1) lo = mid + 1; else hi = mid;
  }
  return Open(e, std::make_shared<FdSource>(fd, 0, lo, io.pread, io.close), path.c_str());
}

int ExtractorSetDataSourceCustom(AMediaExtractor* e, AMediaDataSource* ds) {
  if (ds == nullptr || ds->readAt == nullptr) return kErrorInvalidParameter;
  return Open(e, std::make_shared<CallbackSource>(*ds), "data source");
}

size_t ExtractorGetTrackCount(AMediaExtractor* e) { return e ? e->exposed.size() : 0; }

AMediaFormat* ExtractorGetTrackFormat(AMediaExtractor* e, size_t idx) {
  if (e == nullptr || idx >= e->exposed.size()) return nullptr;
  std::shared_ptr<const Mp4::Track> t(e->demux, &e->demux->Tracks()[e->exposed[idx]]);
  return TrackFormat(t);
}

int ExtractorSelectTrack(AMediaExtractor* e, size_t idx) {
  if (e == nullptr || idx >= e->exposed.size()) return kErrorInvalidParameter;
  e->selected[idx] = true;
  return kOk;
}
int ExtractorUnselectTrack(AMediaExtractor* e, size_t idx) {
  if (e == nullptr || idx >= e->exposed.size()) return kErrorInvalidParameter;
  e->selected[idx] = false;
  return kOk;
}

const Mp4::Track& TrackOf(const AMediaExtractor* e, size_t k) { return e->demux->Tracks()[e->exposed[k]]; }

// The selected track whose next sample comes first in the file (decoding order across interleaved tracks).
int Current(const AMediaExtractor* e) {
  int best = -1;
  int64_t bestOffset = 0;
  for (size_t k = 0; e && k < e->exposed.size(); ++k) {
    if (!e->selected[k]) continue;
    const auto& samples = TrackOf(e, k).samples;
    if (e->next[k] >= samples.size()) continue;
    const int64_t at = samples[e->next[k]].offset;
    if (best < 0 || at < bestOffset) { best = static_cast<int>(k); bestOffset = at; }
  }
  return best;
}

long ExtractorReadSampleData(AMediaExtractor* e, uint8_t* buffer, size_t capacity) {
  const int k = Current(e);
  if (k < 0) return -1;
  const auto& s = TrackOf(e, k).samples[e->next[k]];
  if (s.size > capacity || buffer == nullptr) return -1;
  if (!e->demux->Data().ReadAt(s.offset, buffer, s.size)) return -1;
  return static_cast<long>(s.size);
}

int ExtractorGetSampleTrackIndex(AMediaExtractor* e) { return Current(e); }

int64_t ExtractorGetSampleTime(AMediaExtractor* e) {
  const int k = Current(e);
  return k < 0 ? -1 : TrackOf(e, k).samples[e->next[k]].ptsUs;
}

uint32_t ExtractorGetSampleFlags(AMediaExtractor* e) {
  const int k = Current(e);
  return k < 0 ? 0 : TrackOf(e, k).samples[e->next[k]].sync ? 1u : 0u;
}

int64_t ExtractorGetCachedDuration(AMediaExtractor* e) { (void)e; return -1; }

bool ExtractorAdvance(AMediaExtractor* e) {
  const int k = Current(e);
  if (k < 0) return false;
  ++e->next[k];
  return Current(e) >= 0;
}

// Mode: 0 previous sync sample, 1 next sync sample, 2 closest sync sample.
size_t SeekIndex(const Mp4::Track& t, int64_t us, int mode) {
  const auto& s = t.samples;
  long prev = -1, next = -1;
  for (size_t k = 0; k < s.size(); ++k) {
    if (!s[k].sync) continue;
    if (s[k].ptsUs <= us) prev = static_cast<long>(k);
    else if (next < 0) { next = static_cast<long>(k); }
    if (s[k].ptsUs > us && next >= 0 && prev >= 0) break;
  }
  if (prev < 0 && next < 0) return 0;
  if (mode == 1) return static_cast<size_t>(next >= 0 ? next : prev);
  if (mode == 2 && prev >= 0 && next >= 0)
    return static_cast<size_t>(us - s[prev].ptsUs <= s[next].ptsUs - us ? prev : next);
  return static_cast<size_t>(prev >= 0 ? prev : next);
}

int ExtractorSeekTo(AMediaExtractor* e, int64_t us, int mode) {
  if (e == nullptr || !e->demux) return kErrorInvalidObject;
  // Video decides the time; other tracks follow it, as Android's extractor does.
  int64_t target = us;
  for (size_t k = 0; k < e->exposed.size(); ++k) {
    if (!e->selected[k] || TrackOf(e, k).kind != Mp4::Track::Kind::Video) continue;
    e->next[k] = SeekIndex(TrackOf(e, k), us, mode);
    if (e->next[k] < TrackOf(e, k).samples.size()) target = TrackOf(e, k).samples[e->next[k]].ptsUs;
  }
  for (size_t k = 0; k < e->exposed.size(); ++k)
    if (e->selected[k] && TrackOf(e, k).kind != Mp4::Track::Kind::Video) e->next[k] = SeekIndex(TrackOf(e, k), target, 0);
  return kOk;
}

// ---- AMediaCodec -------------------------------------------------------------------------------------

AMediaCodec* CodecCreateDecoderByType(const char* mime) {
  if (mime == nullptr) return nullptr;
  const std::string m = mime;
  const bool video = m.rfind("video/", 0) == 0;
  if (m != "video/avc" && m != "video/hevc" && m != "audio/mp4a-latm") {
    Log("codec: no decoder for %s", mime);
    return nullptr;
  }
  if (g_factory.load() == nullptr) {
    Log("codec: no decoders on this platform (%s)", mime);
    return nullptr;
  }
  auto* c = new AMediaCodec;
  c->mime = m;
  c->video = video;
  return c;
}

AMediaCodec* CodecCreateCodecByName(const char* name) {
  Log("codec: createCodecByName(%s) is not provided", name ? name : "(null)");
  return nullptr;
}

int CodecDelete(AMediaCodec* c) { delete c; return kOk; }

int CodecConfigure(AMediaCodec* c, const AMediaFormat* format, void* surface, void* crypto, uint32_t flags) {
  (void)crypto;
  if (c == nullptr || format == nullptr) return kErrorInvalidParameter;
  if (flags & 1) { Log("codec: encoders are not provided"); return kErrorUnsupported; }
  if (surface) Log("codec: output to a surface is not provided; decoding to buffers");
  if (!format->track || format->track->mime != c->mime) {
    Log("codec: configure without a track format from the extractor (%s)", c->mime.c_str());
    return kErrorUnsupported;
  }
  std::string error;
  auto backend = g_factory.load()(*format->track, error);
  if (!backend) { Log("codec: %s: %s", c->mime.c_str(), error.c_str()); return kErrorUnsupported; }
  std::scoped_lock lock {c->mutex};
  c->track = format->track;
  c->backend = std::move(backend);
  const size_t inputSize = std::max<size_t>(c->track->maxSampleSize + 64, 64 * 1024);
  c->inputs.assign(4, std::vector<uint8_t>(inputSize));
  c->inputFree.assign(4, true);
  c->outputs.clear();
  c->pending.clear();
  c->reorderDepth = c->video && c->track->reorders ? 4 : 0;
  c->configured = true;
  Log("codec: %s configured (%dx%d%s)", c->mime.c_str(), c->backend->width, c->backend->height,
      c->reorderDepth ? ", frames reordered" : "");
  return kOk;
}

void ResetLocked(AMediaCodec* c) {
  if (c->backend) c->backend->Flush();
  c->pending.clear();
  for (auto& o : c->outputs) o.busy = false;
  std::fill(c->inputFree.begin(), c->inputFree.end(), true);
  c->inputEnded = c->endSent = false;
}

int CodecStart(AMediaCodec* c) {
  if (c == nullptr) return kErrorInvalidObject;
  std::scoped_lock lock {c->mutex};
  if (!c->configured) return kErrorInvalidOperation;
  c->started = true;
  return kOk;
}
int CodecStop(AMediaCodec* c) {
  if (c == nullptr) return kErrorInvalidObject;
  std::scoped_lock lock {c->mutex};
  ResetLocked(c);
  c->started = false;
  c->formatAnnounced = false;
  Log("codec: %s stopped after %llu frames (%llu samples failed)", c->mime.c_str(),
      static_cast<unsigned long long>(c->decoded), static_cast<unsigned long long>(c->failed));
  return kOk;
}
int CodecFlush(AMediaCodec* c) {
  if (c == nullptr) return kErrorInvalidObject;
  std::scoped_lock lock {c->mutex};
  ResetLocked(c);
  c->ready.notify_all();
  return kOk;
}

long CodecDequeueInputBuffer(AMediaCodec* c, int64_t timeoutUs) {
  (void)timeoutUs;
  if (c == nullptr) return kErrorInvalidObject;
  std::scoped_lock lock {c->mutex};
  if (!c->started || c->inputEnded) return kTryAgainLater;
  for (size_t k = 0; k < c->inputFree.size(); ++k)
    if (c->inputFree[k]) { c->inputFree[k] = false; return static_cast<long>(k); }
  return kTryAgainLater;
}

uint8_t* CodecGetInputBuffer(AMediaCodec* c, size_t idx, size_t* size) {
  if (c == nullptr || idx >= c->inputs.size()) return nullptr;
  if (size) *size = c->inputs[idx].size();
  return c->inputs[idx].data();
}

void Insert(std::deque<Frame>& pending, Frame&& f) {
  auto at = std::upper_bound(pending.begin(), pending.end(), f.ptsUs,
                             [](int64_t pts, const Frame& g) { return pts < g.ptsUs; });
  pending.insert(at, std::move(f));
}

int CodecQueueInputBuffer(AMediaCodec* c, size_t idx, int64_t offset, size_t size, uint64_t timeUs, uint32_t flags) {
  if (c == nullptr || idx >= c->inputs.size()) return kErrorInvalidParameter;
  std::unique_lock lock {c->mutex};
  if (offset < 0 || static_cast<size_t>(offset) > c->inputs[idx].size() || size > c->inputs[idx].size() - static_cast<size_t>(offset)) {
    c->inputFree[idx] = true;
    return kErrorInvalidParameter;
  }
  std::vector<Frame> frames;
  if (size > 0 && !(flags & kBufferFlagCodecConfig)) {
    if (!c->backend->Decode(c->inputs[idx].data() + offset, size, static_cast<int64_t>(timeUs), frames)) {
      if (c->failed++ < 5) Log("codec: %s: sample at %lld us did not decode", c->mime.c_str(), static_cast<long long>(timeUs));
    }
  }
  if (flags & kBufferFlagEndOfStream) {
    c->backend->Drain(frames);
    c->inputEnded = true;
  }
  for (auto& f : frames) Insert(c->pending, std::move(f));
  c->inputFree[idx] = true;
  c->ready.notify_all();
  return kOk;
}

long CodecDequeueOutputBuffer(AMediaCodec* c, AMediaCodecBufferInfo* info, int64_t timeoutUs) {
  if (c == nullptr || info == nullptr) return kErrorInvalidParameter;
  std::unique_lock lock {c->mutex};
  for (int round = 0; round < 2; ++round) {
    const bool frameReady = !c->pending.empty() && (c->pending.size() > c->reorderDepth || c->inputEnded);
    if (frameReady && !c->formatAnnounced) {
      c->formatAnnounced = true;
      return kOutputFormatChanged;
    }
    if (frameReady || (c->inputEnded && c->pending.empty() && !c->endSent)) {
      size_t slot = 0;
      while (slot < c->outputs.size() && c->outputs[slot].busy) ++slot;
      if (slot == c->outputs.size()) {
        if (c->outputs.size() >= 16) return kTryAgainLater;  // the guest holds them all
        c->outputs.emplace_back();
      }
      auto& o = c->outputs[slot];
      o.busy = true;
      if (frameReady) {
        o.data = std::move(c->pending.front().data);
        o.ptsUs = c->pending.front().ptsUs;
        o.flags = 0;
        c->pending.pop_front();
        ++c->decoded;
      } else {
        o.data.clear();
        o.flags = kBufferFlagEndOfStream;
        c->endSent = true;
      }
      info->offset = 0;
      info->size = static_cast<int32_t>(o.data.size());
      info->presentationTimeUs = o.ptsUs;
      info->flags = o.flags;
      return static_cast<long>(slot);
    }
    if (round == 0 && timeoutUs != 0) {
      const int64_t wait = timeoutUs < 0 ? 20000 : std::min<int64_t>(timeoutUs, 20000);
      c->ready.wait_for(lock, std::chrono::microseconds(wait));
    } else {
      break;
    }
  }
  return kTryAgainLater;
}

uint8_t* CodecGetOutputBuffer(AMediaCodec* c, size_t idx, size_t* size) {
  if (c == nullptr) return nullptr;
  std::scoped_lock lock {c->mutex};
  if (idx >= c->outputs.size() || !c->outputs[idx].busy) return nullptr;
  if (size) *size = c->outputs[idx].data.size();
  return c->outputs[idx].data.data();
}

int CodecReleaseOutputBuffer(AMediaCodec* c, size_t idx, bool render) {
  (void)render;
  if (c == nullptr) return kErrorInvalidObject;
  std::scoped_lock lock {c->mutex};
  if (idx >= c->outputs.size()) return kErrorInvalidParameter;
  c->outputs[idx].busy = false;
  return kOk;
}

int CodecReleaseOutputBufferAtTime(AMediaCodec* c, size_t idx, int64_t timestampNs) {
  (void)timestampNs;
  return CodecReleaseOutputBuffer(c, idx, true);
}

AMediaFormat* CodecGetOutputFormat(AMediaCodec* c) {
  if (c == nullptr) return nullptr;
  std::scoped_lock lock {c->mutex};
  auto* f = new AMediaFormat;
  FormatSetString(f, "mime", c->video ? "video/raw" : "audio/raw");
  if (c->video) {
    const int w = c->backend ? c->backend->width : 0, h = c->backend ? c->backend->height : 0;
    FormatSetInt32(f, "width", w);
    FormatSetInt32(f, "height", h);
    FormatSetInt32(f, "stride", w);
    FormatSetInt32(f, "slice-height", h);
    FormatSetInt32(f, "color-format", kColorFormatYuv420Planar);
    FormatSetInt32(f, "crop-left", 0);
    FormatSetInt32(f, "crop-top", 0);
    FormatSetInt32(f, "crop-right", w - 1);
    FormatSetInt32(f, "crop-bottom", h - 1);
  } else {
    FormatSetInt32(f, "channel-count", c->backend ? c->backend->channels : 0);
    FormatSetInt32(f, "sample-rate", c->backend ? c->backend->sampleRate : 0);
    FormatSetInt32(f, "pcm-encoding", 2);
  }
  return f;
}

AMediaFormat* CodecGetInputFormat(AMediaCodec* c) {
  if (c == nullptr || !c->track) return nullptr;
  return TrackFormat(c->track);
}

int CodecSetOutputSurface(AMediaCodec* c, void* surface) {
  (void)c; (void)surface;
  return kErrorUnsupported;
}

int CodecSignalEndOfInputStream(AMediaCodec* c) { (void)c; return kErrorUnsupported; }

// ---- the table ---------------------------------------------------------------------------------------

struct Entry {
  const char* name;
  void* fn;
};

#define ENTRY(name, fn) {name, reinterpret_cast<void*>(&fn)}
const Entry kEntries[] = {
    ENTRY("AMediaFormat_new", FormatNew),
    ENTRY("AMediaFormat_delete", FormatDelete),
    ENTRY("AMediaFormat_getInt32", FormatGetInt32),
    ENTRY("AMediaFormat_getInt64", FormatGetInt64),
    ENTRY("AMediaFormat_getFloat", FormatGetFloat),
    ENTRY("AMediaFormat_getDouble", FormatGetDouble),
    ENTRY("AMediaFormat_getSize", FormatGetSize),
    ENTRY("AMediaFormat_getString", FormatGetString),
    ENTRY("AMediaFormat_getBuffer", FormatGetBuffer),
    ENTRY("AMediaFormat_setInt32", FormatSetInt32),
    ENTRY("AMediaFormat_setInt64", FormatSetInt64),
    ENTRY("AMediaFormat_setFloat", FormatSetFloat),
    ENTRY("AMediaFormat_setDouble", FormatSetDouble),
    ENTRY("AMediaFormat_setSize", FormatSetSize),
    ENTRY("AMediaFormat_setString", FormatSetString),
    ENTRY("AMediaFormat_setBuffer", FormatSetBuffer),
    ENTRY("AMediaFormat_toString", FormatToString),
    ENTRY("AMediaDataSource_new", DataSourceNew),
    ENTRY("AMediaDataSource_delete", DataSourceDelete),
    ENTRY("AMediaDataSource_setUserdata", DataSourceSetUserdata),
    ENTRY("AMediaDataSource_setReadAt", DataSourceSetReadAt),
    ENTRY("AMediaDataSource_setGetSize", DataSourceSetGetSize),
    ENTRY("AMediaDataSource_setClose", DataSourceSetClose),
    ENTRY("AMediaExtractor_new", ExtractorNew),
    ENTRY("AMediaExtractor_delete", ExtractorDelete),
    ENTRY("AMediaExtractor_setDataSourceFd", ExtractorSetDataSourceFd),
    ENTRY("AMediaExtractor_setDataSource", ExtractorSetDataSource),
    ENTRY("AMediaExtractor_setDataSourceCustom", ExtractorSetDataSourceCustom),
    ENTRY("AMediaExtractor_getTrackCount", ExtractorGetTrackCount),
    ENTRY("AMediaExtractor_getTrackFormat", ExtractorGetTrackFormat),
    ENTRY("AMediaExtractor_selectTrack", ExtractorSelectTrack),
    ENTRY("AMediaExtractor_unselectTrack", ExtractorUnselectTrack),
    ENTRY("AMediaExtractor_readSampleData", ExtractorReadSampleData),
    ENTRY("AMediaExtractor_getSampleTrackIndex", ExtractorGetSampleTrackIndex),
    ENTRY("AMediaExtractor_getSampleTime", ExtractorGetSampleTime),
    ENTRY("AMediaExtractor_getSampleFlags", ExtractorGetSampleFlags),
    ENTRY("AMediaExtractor_getCachedDuration", ExtractorGetCachedDuration),
    ENTRY("AMediaExtractor_advance", ExtractorAdvance),
    ENTRY("AMediaExtractor_seekTo", ExtractorSeekTo),
    ENTRY("AMediaCodec_createDecoderByType", CodecCreateDecoderByType),
    ENTRY("AMediaCodec_createCodecByName", CodecCreateCodecByName),
    ENTRY("AMediaCodec_delete", CodecDelete),
    ENTRY("AMediaCodec_configure", CodecConfigure),
    ENTRY("AMediaCodec_start", CodecStart),
    ENTRY("AMediaCodec_stop", CodecStop),
    ENTRY("AMediaCodec_flush", CodecFlush),
    ENTRY("AMediaCodec_dequeueInputBuffer", CodecDequeueInputBuffer),
    ENTRY("AMediaCodec_getInputBuffer", CodecGetInputBuffer),
    ENTRY("AMediaCodec_queueInputBuffer", CodecQueueInputBuffer),
    ENTRY("AMediaCodec_dequeueOutputBuffer", CodecDequeueOutputBuffer),
    ENTRY("AMediaCodec_getOutputBuffer", CodecGetOutputBuffer),
    ENTRY("AMediaCodec_releaseOutputBuffer", CodecReleaseOutputBuffer),
    ENTRY("AMediaCodec_releaseOutputBufferAtTime", CodecReleaseOutputBufferAtTime),
    ENTRY("AMediaCodec_getOutputFormat", CodecGetOutputFormat),
    ENTRY("AMediaCodec_getInputFormat", CodecGetInputFormat),
    ENTRY("AMediaCodec_setOutputSurface", CodecSetOutputSurface),
    ENTRY("AMediaCodec_signalEndOfInputStream", CodecSignalEndOfInputStream),
};
#undef ENTRY

} // namespace

void SetBackendFactory(BackendFactory factory) { g_factory.store(factory); }
void SetAudioTracks(bool on) { g_audio.store(on); }
void SetGuestIo(const GuestIo& io) { g_io = io; }

void* Symbol(const char* name) {
  if (name == nullptr) return nullptr;
  for (const Entry& e : kEntries)
    if (std::strcmp(e.name, name) == 0) return e.fn;
  return nullptr;
}

const std::vector<const char*>& Names() {
  static const std::vector<const char*> names = [] {
    std::vector<const char*> v;
    for (const Entry& e : kEntries) v.push_back(e.name);
    return v;
  }();
  return names;
}

} // namespace UnityBridge::AndroidMedia

extern "C" void* ub_android_media_symbol(const char* name) { return UnityBridge::AndroidMedia::Symbol(name); }

extern "C" const char* ub_android_media_name(int index) {
  const auto& names = UnityBridge::AndroidMedia::Names();
  return index >= 0 && static_cast<size_t>(index) < names.size() ? names[static_cast<size_t>(index)] : nullptr;
}

extern "C" void ub_android_media_set_guest_io(int (*open)(const char*, int, unsigned), long (*pread)(int, void*, size_t, long),
                                              int (*close)(int)) {
  UnityBridge::AndroidMedia::GuestIo io;
  io.open = open;
  io.pread = pread;
  io.close = close;
  UnityBridge::AndroidMedia::SetGuestIo(io);
}
