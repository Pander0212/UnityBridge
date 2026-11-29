// SPDX-License-Identifier: GPL-3.0-or-later
// A small MP4/QuickTime demuxer for Android's NDK media API (M9: Unity's VideoPlayer under Husk).
//
// Reads the movie box (moov) of an ISO base media file and builds, for each video and audio track, its
// codec configuration (avcC, hvcC, or the AudioSpecificConfig from esds) and its sample table: where each
// sample lies in the file, its size, its presentation time and whether it is a sync sample. Fragmented
// files (moof) are not handled. The data comes through a Source, so the same code reads a file, a range
// of the APK, or a guest callback.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace UnityBridge::Mp4 {

class Source {
public:
  virtual ~Source() = default;
  virtual int64_t Size() = 0;
  // Reads exactly `size` bytes at `offset`; false if they are not all there.
  virtual bool ReadAt(int64_t offset, void* data, size_t size) = 0;
};

class MemorySource final : public Source {
public:
  explicit MemorySource(std::vector<uint8_t> data) : data_(std::move(data)) {}
  int64_t Size() override { return static_cast<int64_t>(data_.size()); }
  bool ReadAt(int64_t offset, void* data, size_t size) override;

private:
  std::vector<uint8_t> data_;
};

struct Sample {
  int64_t offset = 0;
  uint32_t size = 0;
  int64_t ptsUs = 0;  // presentation time, after the edit list's start
  bool sync = false;
};

struct Track {
  enum class Kind { Video, Audio } kind = Kind::Video;
  std::string mime;  // "video/avc", "video/hevc", "audio/mp4a-latm"
  uint32_t trackId = 0;
  uint32_t timescale = 0;
  int64_t durationUs = 0;
  // Video
  int width = 0, height = 0;
  std::string configBox;           // "avcC" or "hvcC"
  std::vector<uint8_t> config;     // that box's payload
  // Audio
  int channels = 0, sampleRate = 0;
  std::vector<uint8_t> audioConfig;  // AudioSpecificConfig (esds DecoderSpecificInfo)
  std::vector<Sample> samples;       // in decoding order
  uint32_t maxSampleSize = 0;
  bool reorders = false;             // presentation order differs from decoding order (B-frames)
};

class Demuxer {
public:
  // Parses the file's moov; false (with `error` set) if there is none or it is malformed.
  bool Open(std::shared_ptr<Source> source, std::string& error);
  const std::vector<Track>& Tracks() const { return tracks_; }
  Source& Data() { return *source_; }

private:
  std::shared_ptr<Source> source_;
  std::vector<Track> tracks_;
};

} // namespace UnityBridge::Mp4
