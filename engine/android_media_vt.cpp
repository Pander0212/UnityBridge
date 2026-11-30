// SPDX-License-Identifier: GPL-3.0-or-later
// AMediaCodec's decoding on Apple platforms: video through VideoToolbox, AAC through AudioToolbox
// (see android_media.h).
//
// The track's avcC/hvcC box goes into the format description as a sample description extension atom, so
// VideoToolbox reads the parameter sets itself; MP4 samples are already length-prefixed NAL units. Frames
// come out as NV12 (the decoder's native format) and are copied to I420, which Unity's buffer path reads.
#if defined(__APPLE__)
#include "engine/android_media.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <cstdio>
#include <cstring>

namespace UnityBridge::AndroidMedia {
namespace {

class VtBackend final : public Backend {
public:
  ~VtBackend() override { Close(); if (format_) CFRelease(format_); }

  bool Init(const Mp4::Track& track, std::string& error) {
    const CMVideoCodecType codec = track.mime == "video/hevc" ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
    CFDataRef config = CFDataCreate(nullptr, track.config.data(), static_cast<CFIndex>(track.config.size()));
    CFStringRef key = CFStringCreateWithCString(nullptr, track.configBox.c_str(), kCFStringEncodingASCII);
    const void* atomKeys[] = {key};
    const void* atomValues[] = {config};
    CFDictionaryRef atoms = CFDictionaryCreate(nullptr, atomKeys, atomValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    const void* extKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
    const void* extValues[] = {atoms};
    CFDictionaryRef extensions = CFDictionaryCreate(nullptr, extKeys, extValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    const OSStatus st = CMVideoFormatDescriptionCreate(nullptr, codec, track.width, track.height, extensions, &format_);
    CFRelease(extensions);
    CFRelease(atoms);
    CFRelease(key);
    CFRelease(config);
    if (st != noErr || format_ == nullptr) { error = "format description refused (" + std::to_string(st) + ")"; return false; }
    width = track.width & ~1;
    height = track.height & ~1;
    return Open(error);
  }

  bool Decode(const uint8_t* data, size_t size, int64_t ptsUs, std::vector<Frame>& out) override {
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (session_ == nullptr) { std::string error; if (!Open(error)) return false; }
      CMBlockBufferRef block = nullptr;
      if (CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, size, kCFAllocatorDefault, nullptr, 0, size, 0, &block) != noErr)
        return false;
      CMBlockBufferReplaceDataBytes(data, block, 0, size);
      CMSampleTimingInfo timing {kCMTimeInvalid, CMTimeMake(ptsUs, 1000000), kCMTimeInvalid};
      CMSampleBufferRef sample = nullptr;
      const size_t sizes[] = {size};
      const OSStatus made = CMSampleBufferCreateReady(nullptr, block, format_, 1, 1, &timing, 1, sizes, &sample);
      CFRelease(block);
      if (made != noErr) return false;
      sink_ = &out;
      status_ = noErr;
      VTDecodeInfoFlags info = 0;
      const OSStatus st = VTDecompressionSessionDecodeFrame(session_, sample, 0, nullptr, &info);
      VTDecompressionSessionWaitForAsynchronousFrames(session_);
      sink_ = nullptr;
      CFRelease(sample);
      if (st == kVTInvalidSessionErr) {  // the app went to the background: a new session
        Close();
        continue;
      }
      return st == noErr && status_ == noErr;
    }
    return false;
  }

  void Drain(std::vector<Frame>& out) override {
    if (session_ == nullptr) return;
    sink_ = &out;
    VTDecompressionSessionFinishDelayedFrames(session_);
    VTDecompressionSessionWaitForAsynchronousFrames(session_);
    sink_ = nullptr;
  }

  void Flush() override {
    if (session_ == nullptr) return;
    std::vector<Frame> dropped;
    sink_ = &dropped;
    VTDecompressionSessionWaitForAsynchronousFrames(session_);
    sink_ = nullptr;
  }

private:
  bool Open(std::string& error) {
    const int32_t pixel = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef pixelNumber = CFNumberCreate(nullptr, kCFNumberSInt32Type, &pixel);
    const void* keys[] = {kCVPixelBufferPixelFormatTypeKey};
    const void* values[] = {pixelNumber};
    CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    VTDecompressionOutputCallbackRecord cb {&VtBackend::Output, this};
    const OSStatus st = VTDecompressionSessionCreate(nullptr, format_, nullptr, attrs, &cb, &session_);
    CFRelease(attrs);
    CFRelease(pixelNumber);
    if (st != noErr) { session_ = nullptr; error = "VideoToolbox session refused (" + std::to_string(st) + ")"; return false; }
    return true;
  }

  void Close() {
    if (session_ == nullptr) return;
    VTDecompressionSessionWaitForAsynchronousFrames(session_);
    VTDecompressionSessionInvalidate(session_);
    CFRelease(session_);
    session_ = nullptr;
  }

  static void Output(void* refcon, void* frameRefcon, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                     CMTime pts, CMTime duration) {
    (void)frameRefcon; (void)duration;
    auto* self = static_cast<VtBackend*>(refcon);
    if (status != noErr) { self->status_ = status; return; }
    if (image == nullptr || (flags & kVTDecodeInfo_FrameDropped) || self->sink_ == nullptr) return;
    self->Copy(image, pts);
  }

  // NV12 to I420, cropped to an even size.
  void Copy(CVImageBufferRef image, CMTime pts) {
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;
    if (CVPixelBufferGetPlaneCount(image) >= 2) {
      const int w = static_cast<int>(CVPixelBufferGetWidthOfPlane(image, 0)) & ~1;
      const int h = static_cast<int>(CVPixelBufferGetHeightOfPlane(image, 0)) & ~1;
      const auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
      const auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, 1));
      const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
      const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
      if (w > 0 && h > 0 && y && uv) {
        width = w;
        height = h;
        Frame f;
        const CMTime us = CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
        f.ptsUs = CMTIME_IS_VALID(us) ? us.value : 0;
        const size_t ySize = static_cast<size_t>(w) * static_cast<size_t>(h);
        const int cw = w / 2, ch = h / 2;
        f.data.resize(ySize + 2 * static_cast<size_t>(cw) * static_cast<size_t>(ch));
        uint8_t* dy = f.data.data();
        uint8_t* du = dy + ySize;
        uint8_t* dv = du + static_cast<size_t>(cw) * static_cast<size_t>(ch);
        for (int r = 0; r < h; ++r) std::memcpy(dy + static_cast<size_t>(r) * w, y + r * yStride, static_cast<size_t>(w));
        for (int r = 0; r < ch; ++r) {
          const uint8_t* src = uv + r * uvStride;
          uint8_t* u = du + static_cast<size_t>(r) * cw;
          uint8_t* v = dv + static_cast<size_t>(r) * cw;
          for (int c = 0; c < cw; ++c) { u[c] = src[2 * c]; v[c] = src[2 * c + 1]; }
        }
        sink_->push_back(std::move(f));
      }
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  }

  CMVideoFormatDescriptionRef format_ = nullptr;
  VTDecompressionSessionRef session_ = nullptr;
  std::vector<Frame>* sink_ = nullptr;
  OSStatus status_ = noErr;
};

// AAC (LC, HE) to interleaved 16-bit PCM through an AudioConverter. The track's AudioSpecificConfig goes
// in as the decompression magic cookie, wrapped in the esds descriptors the converter expects.
class AacBackend final : public Backend {
public:
  ~AacBackend() override { if (converter_) AudioConverterDispose(converter_); }

  bool Init(const Mp4::Track& track, std::string& error) {
    if (track.audioConfig.size() < 2) { error = "AAC track without an AudioSpecificConfig"; return false; }
    channels = track.channels > 0 ? track.channels : 2;
    sampleRate = track.sampleRate > 0 ? track.sampleRate : 44100;
    AudioStreamBasicDescription in {};
    in.mFormatID = kAudioFormatMPEG4AAC;
    in.mFormatFlags = static_cast<UInt32>(track.audioConfig[0] >> 3);  // the audio object type
    in.mSampleRate = sampleRate;
    in.mChannelsPerFrame = static_cast<UInt32>(channels);
    in.mFramesPerPacket = 1024;
    AudioStreamBasicDescription out {};
    out.mFormatID = kAudioFormatLinearPCM;
    out.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    out.mSampleRate = sampleRate;
    out.mChannelsPerFrame = static_cast<UInt32>(channels);
    out.mBitsPerChannel = 16;
    out.mFramesPerPacket = 1;
    out.mBytesPerFrame = out.mBytesPerPacket = static_cast<UInt32>(2 * channels);
    OSStatus st = AudioConverterNew(&in, &out, &converter_);
    if (st != noErr) { error = "AudioConverter refused AAC (" + std::to_string(st) + ")"; converter_ = nullptr; return false; }
    const std::vector<uint8_t> cookie = Esds(track.audioConfig);
    st = AudioConverterSetProperty(converter_, kAudioConverterDecompressionMagicCookie, static_cast<UInt32>(cookie.size()), cookie.data());
    if (st != noErr) {  // some versions take the bare AudioSpecificConfig
      st = AudioConverterSetProperty(converter_, kAudioConverterDecompressionMagicCookie,
                                     static_cast<UInt32>(track.audioConfig.size()), track.audioConfig.data());
    }
    if (st != noErr) { error = "AudioConverter refused the AAC configuration (" + std::to_string(st) + ")"; return false; }
    return true;
  }

  bool Decode(const uint8_t* data, size_t size, int64_t ptsUs, std::vector<Frame>& out) override {
    packet_ = data;
    packetSize_ = static_cast<UInt32>(size);
    std::vector<int16_t> pcm(static_cast<size_t>(4096 * channels));  // up to 2048 frames (HE-AAC), twice over
    AudioBufferList list {};
    list.mNumberBuffers = 1;
    list.mBuffers[0].mNumberChannels = static_cast<UInt32>(channels);
    list.mBuffers[0].mDataByteSize = static_cast<UInt32>(pcm.size() * sizeof(int16_t));
    list.mBuffers[0].mData = pcm.data();
    UInt32 frames = 4096;
    const OSStatus st = AudioConverterFillComplexBuffer(converter_, &AacBackend::Input, this, &frames, &list, nullptr);
    packet_ = nullptr;
    if (st != noErr && st != kNoMoreData) return false;
    if (frames == 0) return true;  // the decoder's priming delay
    Frame f;
    f.ptsUs = ptsUs;
    const auto* bytes = reinterpret_cast<const uint8_t*>(pcm.data());
    f.data.assign(bytes, bytes + static_cast<size_t>(frames) * 2 * static_cast<size_t>(channels));
    out.push_back(std::move(f));
    return true;
  }

  void Flush() override { if (converter_) AudioConverterReset(converter_); }

private:
  static constexpr OSStatus kNoMoreData = 'nmd!';

  static OSStatus Input(AudioConverterRef, UInt32* packets, AudioBufferList* data, AudioStreamPacketDescription** desc, void* user) {
    auto* self = static_cast<AacBackend*>(user);
    if (self->packet_ == nullptr) { *packets = 0; return kNoMoreData; }
    data->mNumberBuffers = 1;
    data->mBuffers[0].mData = const_cast<uint8_t*>(self->packet_);
    data->mBuffers[0].mDataByteSize = self->packetSize_;
    data->mBuffers[0].mNumberChannels = static_cast<UInt32>(self->channels);
    self->description_ = {0, 0, self->packetSize_};
    if (desc) *desc = &self->description_;
    *packets = 1;
    self->packet_ = nullptr;
    return noErr;
  }

  static std::vector<uint8_t> Esds(const std::vector<uint8_t>& asc) {
    std::vector<uint8_t> dsi {5, static_cast<uint8_t>(asc.size())};
    dsi.insert(dsi.end(), asc.begin(), asc.end());
    std::vector<uint8_t> dcd {4, static_cast<uint8_t>(13 + dsi.size()), 0x40, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    dcd.insert(dcd.end(), dsi.begin(), dsi.end());
    std::vector<uint8_t> es {3, static_cast<uint8_t>(3 + dcd.size() + 3), 0, 0, 0};
    es.insert(es.end(), dcd.begin(), dcd.end());
    es.insert(es.end(), {6, 1, 2});
    return es;
  }

  AudioConverterRef converter_ = nullptr;
  const uint8_t* packet_ = nullptr;
  UInt32 packetSize_ = 0;
  AudioStreamPacketDescription description_ {};
};

} // namespace

std::unique_ptr<Backend> VideoToolboxBackend(const Mp4::Track& track, std::string& error) {
  if (track.kind == Mp4::Track::Kind::Audio) {
    auto a = std::make_unique<AacBackend>();
    if (!a->Init(track, error)) return nullptr;
    return a;
  }
  auto b = std::make_unique<VtBackend>();
  if (!b->Init(track, error)) return nullptr;
  return b;
}

} // namespace UnityBridge::AndroidMedia
#endif
