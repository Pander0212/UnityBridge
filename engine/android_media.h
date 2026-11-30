// SPDX-License-Identifier: GPL-3.0-or-later
// Android's NDK media API (libmediandk) for Unity's VideoPlayer under Husk (M9).
//
// Unity's Android player plays a VideoClip through AMediaExtractor (demuxing) and AMediaCodec (decoding).
// Husk provides neither, so every clip failed to open ("VideoPlayer cannot play clip"). These functions take
// their place through Husk's tl_ld_interpose:
//   - AMediaFormat: a key/value store;
//   - AMediaExtractor: MP4/QuickTime files (engine/mp4_demux) from a path, a file descriptor range or the
//     game's AMediaDataSource callbacks;
//   - AMediaCodec: decoders with output to buffers. Video comes out as YUV420 planar (I420), Android's
//     COLOR_FormatYUV420Planar, which Unity's buffer path (ConvertToYUVPlanar) reads. The decoding itself is
//     a Backend: on Apple platforms VideoToolbox (android_media_vt.cpp); tests install their own.
// Unity is made to take its buffer path rather than its SurfaceTexture path (which needs
// GL_TEXTURE_EXTERNAL_OES and the Android-only Hidden/VideoDecodeAndroid shader) by app/Sources/unity_loader.c.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "engine/mp4_demux.h"

namespace UnityBridge::AndroidMedia {

struct Frame {
  int64_t ptsUs = 0;
  std::vector<uint8_t> data;  // video: I420, width x height; audio: interleaved 16-bit PCM
};

class Backend {
public:
  virtual ~Backend() = default;
  // Decodes one sample (in the container's format: length-prefixed NAL units for H.264/HEVC). Frames that
  // are ready are appended to `out`, in whatever order the decoder produces them.
  virtual bool Decode(const uint8_t* data, size_t size, int64_t ptsUs, std::vector<Frame>& out) = 0;
  // End of stream: any frames still held.
  virtual void Drain(std::vector<Frame>& out) { (void)out; }
  // A seek: frames in flight are dropped.
  virtual void Flush() {}
  // What the frames are, once known (before the first frame: the track's own values).
  int width = 0, height = 0;          // even
  int channels = 0, sampleRate = 0;   // audio
};

using BackendFactory = std::unique_ptr<Backend> (*)(const Mp4::Track& track, std::string& error);
// The factory codecs are made with. On Apple platforms, VideoToolbox by default.
void SetBackendFactory(BackendFactory factory);
// Whether extractors also list audio tracks (only when a backend can decode them).
void SetAudioTracks(bool on);

// How guest file descriptors are read (Husk's bionic gives some of them a virtual range of the APK).
struct GuestIo {
  int (*open)(const char* path, int flags, unsigned mode) = nullptr;
  long (*pread)(int fd, void* data, size_t size, long offset) = nullptr;
  int (*close)(int fd) = nullptr;
};
void SetGuestIo(const GuestIo& io);

// The NDK function to bind for `name`, or nullptr if it is not one of these. `names` lists them all.
void* Symbol(const char* name);
const std::vector<const char*>& Names();

} // namespace UnityBridge::AndroidMedia

extern "C" void* ub_android_media_symbol(const char* name);
extern "C" const char* ub_android_media_name(int index);  // nullptr past the last
extern "C" void ub_android_media_set_guest_io(int (*open)(const char*, int, unsigned),
                                              long (*pread)(int, void*, size_t, long), int (*close)(int));
