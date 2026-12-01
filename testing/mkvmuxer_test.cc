// Copyright (c) 2016 The WebM project authors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS.  All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.
#include "mkvmuxer/mkvmuxer.h"

#include <stdint.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <map>
#include <memory>
#include <new>
#include <ostream>
#include <set>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "common/file_util.h"
#include "common/libwebm_util.h"
#include "common/webmids.h"
#include "mkvmuxer/mkvmuxerutil.h"
#include "mkvmuxer/mkvwriter.h"
#include "mkvparser/mkvparser.h"
#include "mkvparser/mkvreader.h"
#include "testing/test_util.h"

using mkvmuxer::AudioTrack;
using mkvmuxer::Chapter;
using mkvmuxer::Frame;
using mkvmuxer::MkvWriter;
using mkvmuxer::Segment;
using mkvmuxer::SegmentInfo;
using mkvmuxer::Tag;
using mkvmuxer::Track;
using mkvmuxer::VideoTrack;

namespace test {

class FailingWriter : public mkvmuxer::IMkvWriter {
 public:
  mkvmuxer::int32 Write(const void* /*buf*/, mkvmuxer::uint32 len) override {
    if (fail_ && len >= fail_min_len_) {
      return -1;
    }
    pos_ += len;
    return 0;
  }
  mkvmuxer::int64 Position() const override { return pos_; }
  mkvmuxer::int32 Position(mkvmuxer::int64 position) override {
    pos_ = position;
    return 0;
  }
  bool Seekable() const override { return true; }
  void ElementStartNotify(mkvmuxer::uint64, mkvmuxer::int64) override {}

  void StartFailing(mkvmuxer::uint32 min_len) {
    fail_ = true;
    fail_min_len_ = min_len;
  }

 private:
  mkvmuxer::int64 pos_ = 0;
  bool fail_ = false;
  mkvmuxer::uint32 fail_min_len_ = 0;
};

constexpr uint64_t kMs = 1000000ULL;  // 1 ms in ns (default timecode_scale).
constexpr uint64_t kAudioFrameLen = 100;  // > all EBML metadata writes.
constexpr uint64_t kVideoFrameLen = 8;

// Test case from crbug.com/504660052.
TEST(MkvmuxerUafTest, WriteFramesLessThanDanglingSlot_UseAfterFreeRead) {
  FailingWriter writer;
  mkvmuxer::Segment segment;
  ASSERT_TRUE(segment.Init(&writer));

  const uint64_t vtrack = segment.AddVideoTrack(320, 240, 1);
  const uint64_t atrack = segment.AddAudioTrack(48000, 2, 2);
  ASSERT_NE(vtrack, 0u);
  ASSERT_NE(atrack, 0u);

  uint8_t vdata[kVideoFrameLen] = {};
  uint8_t adata[kAudioFrameLen] = {};

  ASSERT_TRUE(segment.AddFrame(vdata, kVideoFrameLen, vtrack, 0 * kMs, true));
  ASSERT_TRUE(segment.AddFrame(adata, kAudioFrameLen, atrack, 10 * kMs, true));
  ASSERT_TRUE(segment.AddFrame(adata, kAudioFrameLen, atrack, 20 * kMs, true));
  ASSERT_TRUE(segment.AddFrame(adata, kAudioFrameLen, atrack, 30 * kMs, true));

  writer.StartFailing(/*min_len=*/50);

  // It does not matter whether this succeeds or fails, it should not crash.
  segment.AddFrame(vdata, kVideoFrameLen, vtrack, 40 * kMs, true);
}

// Test case from crbug.com/504660052.
TEST(MkvmuxerUafTest, WriteFramesLessThanDanglingSlot_DoubleFree) {
  FailingWriter writer;
  mkvmuxer::Segment segment;
  ASSERT_TRUE(segment.Init(&writer));

  const uint64_t vtrack = segment.AddVideoTrack(320, 240, 1);
  const uint64_t atrack = segment.AddAudioTrack(48000, 2, 2);
  ASSERT_NE(vtrack, 0u);
  ASSERT_NE(atrack, 0u);

  uint8_t vdata[kVideoFrameLen] = {};
  uint8_t adata[kAudioFrameLen] = {};

  ASSERT_TRUE(segment.AddFrame(vdata, kVideoFrameLen, vtrack, 0 * kMs, true));
  ASSERT_TRUE(segment.AddFrame(adata, kAudioFrameLen, atrack, 10 * kMs, true));
  ASSERT_TRUE(segment.AddFrame(adata, kAudioFrameLen, atrack, 20 * kMs, true));
  ASSERT_TRUE(segment.AddFrame(adata, kAudioFrameLen, atrack, 30 * kMs, true));

  writer.StartFailing(/*min_len=*/0);

  EXPECT_FALSE(segment.AddFrame(vdata, kVideoFrameLen, vtrack, 40 * kMs, true));
}

// Regression tests for Cluster::QueueOrWriteFrame() write failures.
TEST(MkvmuxerUafTest, ClusterQueueOrWriteFrameWriteFailure_Destructor) {
  FailingWriter writer;
  mkvmuxer::Cluster cluster(0, -1, kTimeCodeScale,
                            /*write_last_frame_with_duration=*/true, false);
  ASSERT_TRUE(cluster.Init(&writer));

  uint8_t data[kVideoFrameLen] = {};
  ASSERT_TRUE(cluster.AddFrame(data, kVideoFrameLen, 1, 0 * kMs, true));

  writer.StartFailing(/*min_len=*/0);
  EXPECT_FALSE(cluster.AddFrame(data, kVideoFrameLen, 1, 10 * kMs, true));
}

TEST(MkvmuxerUafTest, ClusterQueueOrWriteFramePartialWriteFailure_Finalize) {
  FailingWriter writer;
  mkvmuxer::Cluster cluster(0, -1, kTimeCodeScale,
                            /*write_last_frame_with_duration=*/true, false);
  ASSERT_TRUE(cluster.Init(&writer));

  uint8_t small_data[kVideoFrameLen] = {};
  uint8_t large_data[kAudioFrameLen] = {};

  // Queue track 2 at ts=5ms to hold back track 1 frames with ts > 5ms.
  ASSERT_TRUE(cluster.AddFrame(small_data, kVideoFrameLen, 2, 5 * kMs, true));
  ASSERT_TRUE(cluster.AddFrame(small_data, kVideoFrameLen, 1, 10 * kMs, true));
  ASSERT_TRUE(cluster.AddFrame(large_data, kAudioFrameLen, 1, 20 * kMs, true));

  // Unblock track 1 frames by advancing track 2 past 20ms.
  ASSERT_TRUE(cluster.AddFrame(small_data, kVideoFrameLen, 2, 25 * kMs, true));

  // Fail on large_data (100 bytes) after small_data (8 bytes) succeeds.
  writer.StartFailing(/*min_len=*/50);
  EXPECT_FALSE(cluster.AddFrame(small_data, kVideoFrameLen, 1, 30 * kMs, true));

  // Finalize and destructor must not dereference or double-free deleted frames.
  EXPECT_TRUE(cluster.Finalize(true, 40 * kMs));
}

TEST(MkvmuxerUafTest, SegmentAccurateClusterDurationWriteFailure) {
  FailingWriter writer;
  mkvmuxer::Segment segment;
  ASSERT_TRUE(segment.Init(&writer));
  segment.AccurateClusterDuration(true);

  const uint64_t vtrack = segment.AddVideoTrack(320, 240, 1);
  ASSERT_NE(vtrack, 0u);

  uint8_t vdata[kVideoFrameLen] = {};
  ASSERT_TRUE(segment.AddFrame(vdata, kVideoFrameLen, vtrack, 0 * kMs, true));

  writer.StartFailing(/*min_len=*/0);
  EXPECT_FALSE(
      segment.AddFrame(vdata, kVideoFrameLen, vtrack, 10 * kMs, false));
}

// A minimal, byte-level EBML/WebM reader used to independently verify files
// rewritten by Segment::CopyAndMoveCuesBeforeClusters().
//
// It deliberately shares no parsing code with either the muxer or mkvparser:
// IDs, VINT sizes, master payloads, CueClusterPosition values and SeekPosition
// values are all decoded directly from the bytes on disk. Every contract
// assertion in the Cues-front-loading tests is therefore based on the encoded
// stream (EBML element sizes and Matroska segment-relative offsets), not on the
// same interpretation that produced the stream.
class RawEbmlScanner {
 public:
  struct Element {
    uint64_t id = 0;
    int64_t header_pos = 0;   // absolute file position of the element ID.
    int id_size = 0;          // byte width of the encoded ID.
    int size_width = 0;       // byte width of the encoded element size.
    uint64_t size = 0;        // decoded payload size.
    int64_t payload_pos = 0;  // absolute file position of the payload.
    int64_t end_pos = 0;      // absolute position just past the element.
  };

  struct SeekEntry {
    uint64_t target_id = 0;
    uint64_t position = 0;  // segment-relative, per the Matroska contract.
  };

  struct CueTrackPosition {
    uint64_t track = 0;
    uint64_t cluster_position = 0;  // segment-relative, per the contract.
    int cluster_position_width = 0; // encoded width of CueClusterPosition.
  };

  struct CuePointData {
    uint64_t time = 0;  // CueTime, in TimecodeScale units.
    std::vector<CueTrackPosition> track_positions;
  };

  struct BlockData {
    uint64_t track_number = 0;
    int64_t relative_timecode = 0;
    bool is_key = false;
    std::vector<uint8_t> frame;  // decoded frame payload.
  };

  struct ClusterData {
    Element element;
    uint64_t timecode = 0;  // Cluster Timecode, in TimecodeScale units.
    std::vector<BlockData> blocks;
  };

  RawEbmlScanner() = default;

  bool LoadFile(const std::string& filename) {
    std::FILE* const file = std::fopen(filename.c_str(), "rb");
    if (!file)
      return false;
    if (std::fseek(file, 0, SEEK_END) != 0) {
      std::fclose(file);
      return false;
    }
    const long len = std::ftell(file);
    if (len < 0) {
      std::fclose(file);
      return false;
    }
    data_.resize(static_cast<size_t>(len));
    std::rewind(file);
    const size_t read =
        std::fread(data_.empty() ? nullptr : data_.data(), 1, data_.size(),
                   file);
    std::fclose(file);
    if (read != data_.size())
      return false;
    return Scan();
  }

  int64_t segment_payload_pos() const { return segment_.payload_pos; }
  uint64_t timecode_scale() const { return timecode_scale_; }

  const std::vector<SeekEntry>& seek_entries() const { return seek_entries_; }
  const std::vector<CuePointData>& cue_points() const { return cue_points_; }
  const std::vector<ClusterData>& clusters() const { return clusters_; }
  const std::vector<Element>& top_level_order() const { return top_level_; }

  int64_t CuesHeaderPos() const {
    for (const Element& e : top_level_) {
      if (e.id == libwebm::kMkvCues)
        return e.header_pos;
    }
    return -1;
  }

  // Total on-disk size of the Cues element (ID + size VINT + payload), i.e.
  // the encoded length of the whole index. Returns 0 when no Cues exist.
  int64_t CuesTotalSize() const {
    for (const Element& e : top_level_) {
      if (e.id == libwebm::kMkvCues)
        return e.end_pos - e.header_pos;
    }
    return 0;
  }

  // The encoded byte width of the Cues master element's own size VINT -- the
  // "outermost" EBML size associated with the index.
  int CuesMasterSizeWidth() const {
    for (const Element& e : top_level_) {
      if (e.id == libwebm::kMkvCues)
        return e.size_width;
    }
    return 0;
  }

  // Returns the raw encoded bytes (element ID, size and payload) of every
  // Cluster, in file order. Two files that describe the same media must carry
  // byte-identical cluster payloads even after the Cues move.
  std::vector<std::vector<uint8_t>> ClusterBlobs() const {
    std::vector<std::vector<uint8_t>> blobs;
    blobs.reserve(clusters_.size());
    for (const ClusterData& cluster : clusters_) {
      const size_t begin = static_cast<size_t>(cluster.element.header_pos);
      const size_t end = static_cast<size_t>(cluster.element.end_pos);
      blobs.emplace_back(data_.begin() + begin, data_.begin() + end);
    }
    return blobs;
  }

  // Resolves a CueClusterPosition (segment-relative) to the absolute file
  // position of the element it names, then verifies a Cluster element actually
  // starts there. Returns the absolute header position, or -1 on a violation.
  int64_t ResolveCueClusterPosition(uint64_t cluster_position) const {
    const int64_t absolute = segment_.payload_pos +
                             static_cast<int64_t>(cluster_position);
    if (absolute < 0 || absolute >= static_cast<int64_t>(data_.size()))
      return -1;
    Element element;
    if (!ReadElement(absolute, &element) ||
        element.id != libwebm::kMkvCluster) {
      return -1;
    }
    return absolute;
  }

 private:
  // Reads an EBML element header (ID + size) at |pos|.
  bool ReadElement(int64_t pos, Element* element) const {
    int64_t cursor = pos;
    uint64_t id = 0;
    int id_width = 0;
    if (!ReadVint(cursor, /*strip_marker=*/false, &id, &id_width))
      return false;
    cursor += id_width;

    uint64_t size = 0;
    int size_width = 0;
    if (!ReadVint(cursor, /*strip_marker=*/true, &size, &size_width))
      return false;

    element->id = id;
    element->header_pos = pos;
    element->id_size = id_width;
    element->size_width = size_width;
    element->size = size;
    element->payload_pos = cursor + size_width;
    element->end_pos = element->payload_pos + static_cast<int64_t>(size);
    if (element->end_pos > static_cast<int64_t>(data_.size()))
      return false;
    return true;
  }

  // Decodes an EBML VINT. When |strip_marker| is true the length-marker bit is
  // removed (element-size semantics); otherwise the full ID value is returned.
  bool ReadVint(int64_t pos, bool strip_marker, uint64_t* value,
                int* width) const {
    if (pos < 0 || pos >= static_cast<int64_t>(data_.size()))
      return false;
    const uint8_t first = data_[static_cast<size_t>(pos)];
    int len = 0;
    for (int mask = 0x80; mask != 0; mask >>= 1) {
      ++len;
      if (first & mask)
        break;
      if (len == 8)
        return false;  // No length marker in the allowed 8 octets.
    }
    if (pos + len > static_cast<int64_t>(data_.size()))
      return false;
    uint64_t result = 0;
    for (int i = 0; i < len; ++i)
      result = (result << 8) | data_[static_cast<size_t>(pos) + i];
    if (strip_marker) {
      // An EBML VINT of width |len| carries 7*|len| payload bits.
      result &= (1ULL << (7 * len)) - 1;
    }
    *value = result;
    *width = len;
    return true;
  }

  uint64_t ReadUInt(int64_t pos, int width) const {
    uint64_t value = 0;
    for (int i = 0; i < width; ++i)
      value = (value << 8) | data_[static_cast<size_t>(pos) + i];
    return value;
  }

  bool Scan() {
    int64_t pos = 0;
    // EBML header precedes the Segment; skip everything up to the Segment ID.
    while (pos < static_cast<int64_t>(data_.size())) {
      Element element;
      if (!ReadElement(pos, &element))
        return false;
      if (element.id == libwebm::kMkvSegment) {
        segment_ = element;
        pos = element.payload_pos;
        break;
      }
      pos = element.end_pos;
    }
    if (segment_.id != libwebm::kMkvSegment)
      return false;

    const int64_t segment_end = segment_.end_pos;
    while (pos < segment_end) {
      Element element;
      if (!ReadElement(pos, &element))
        return false;
      top_level_.push_back(element);
      switch (element.id) {
        case libwebm::kMkvSeekHead:
          if (!ParseSeekHead(element))
            return false;
          break;
        case libwebm::kMkvInfo:
          if (!ParseInfo(element))
            return false;
          break;
        case libwebm::kMkvCues:
          if (!ParseCues(element))
            return false;
          break;
        case libwebm::kMkvCluster:
          if (!ParseCluster(element))
            return false;
          break;
        default:
          break;  // Tracks, Chapters, Tags, Void, ... are opaque here.
      }
      pos = element.end_pos;
    }
    return !clusters_.empty();
  }

  bool ParseSeekHead(const Element& seek_head) {
    int64_t pos = seek_head.payload_pos;
    while (pos < seek_head.end_pos) {
      Element seek;
      if (!ReadElement(pos, &seek))
        return false;
      if (seek.id == libwebm::kMkvSeek) {
        SeekEntry entry;
        int64_t child = seek.payload_pos;
        while (child < seek.end_pos) {
          Element field;
          if (!ReadElement(child, &field))
            return false;
          if (field.id == libwebm::kMkvSeekID) {
            // SeekID stores a full EBML ID left-aligned with zero padding.
            uint64_t id = 0;
            for (uint64_t i = 0; i < field.size; ++i) {
              id = (id << 8) |
                   data_[static_cast<size_t>(field.payload_pos) + i];
            }
            entry.target_id = id;
          } else if (field.id == libwebm::kMkvSeekPosition) {
            entry.position = ReadUInt(field.payload_pos,
                                      static_cast<int>(field.size));
          }
          child = field.end_pos;
        }
        seek_entries_.push_back(entry);
      }
      pos = seek.end_pos;
    }
    return true;
  }

  bool ParseInfo(const Element& info) {
    timecode_scale_ = 1000000ULL;  // Matroska default.
    int64_t pos = info.payload_pos;
    while (pos < info.end_pos) {
      Element field;
      if (!ReadElement(pos, &field))
        return false;
      if (field.id == libwebm::kMkvTimecodeScale)
        timecode_scale_ = ReadUInt(field.payload_pos,
                                   static_cast<int>(field.size));
      pos = field.end_pos;
    }
    return true;
  }

  bool ParseCues(const Element& cues) {
    int64_t pos = cues.payload_pos;
    while (pos < cues.end_pos) {
      Element cue_point_element;
      if (!ReadElement(pos, &cue_point_element))
        return false;
      if (cue_point_element.id != libwebm::kMkvCuePoint)
        return false;
      CuePointData cue_point;
      int64_t child = cue_point_element.payload_pos;
      while (child < cue_point_element.end_pos) {
        Element field;
        if (!ReadElement(child, &field))
          return false;
        if (field.id == libwebm::kMkvCueTime) {
          cue_point.time = ReadUInt(field.payload_pos,
                                    static_cast<int>(field.size));
        } else if (field.id == libwebm::kMkvCueTrackPositions) {
          CueTrackPosition track_position;
          int64_t tp = field.payload_pos;
          while (tp < field.end_pos) {
            Element tp_field;
            if (!ReadElement(tp, &tp_field))
              return false;
            if (tp_field.id == libwebm::kMkvCueTrack) {
              track_position.track = ReadUInt(
                  tp_field.payload_pos, static_cast<int>(tp_field.size));
            } else if (tp_field.id ==
                       libwebm::kMkvCueClusterPosition) {
              track_position.cluster_position_width =
                  static_cast<int>(tp_field.size);
              track_position.cluster_position = ReadUInt(
                  tp_field.payload_pos, static_cast<int>(tp_field.size));
            }
            // CueBlockNumber, when present, is not needed by these checks.
            tp = tp_field.end_pos;
          }
          cue_point.track_positions.push_back(track_position);
        }
        child = field.end_pos;
      }
      cue_points_.push_back(cue_point);
      pos = cue_point_element.end_pos;
    }
    return true;
  }

  // Decodes the block header (track VINT, signed 16-bit relative timecode,
  // flags) starting at |block_payload_pos| (the payload of a SimpleBlock
  // element, or of a Block element nested in a BlockGroup). With no lacing in
  // the muxer output, the single frame follows the three header fields.
  BlockData ParseBlockHeader(int64_t block_payload_pos) const {
    BlockData block;
    uint64_t track = 0;
    int track_width = 0;
    if (!ReadVint(block_payload_pos, /*strip_marker=*/true, &track,
                  &track_width))
      return block;
    block.track_number = track;
    const int64_t timecode_pos = block_payload_pos + track_width;
    const int64_t raw_timecode =
        (static_cast<int64_t>(data_[static_cast<size_t>(timecode_pos)]) << 8) |
        data_[static_cast<size_t>(timecode_pos) + 1];
    block.relative_timecode =
        raw_timecode >= 0x8000 ? raw_timecode - 0x10000 : raw_timecode;
    const uint8_t flags =
        data_[static_cast<size_t>(timecode_pos) + 2];
    block.is_key = (flags & 0x80) != 0;
    return block;
  }

  bool ParseCluster(const Element& cluster_element) {
    ClusterData cluster;
    cluster.element = cluster_element;
    int64_t pos = cluster_element.payload_pos;
    while (pos < cluster_element.end_pos) {
      Element element;
      if (!ReadElement(pos, &element))
        return false;
      if (element.id == libwebm::kMkvTimecode) {
        cluster.timecode = ReadUInt(element.payload_pos,
                                    static_cast<int>(element.size));
      } else if (element.id == libwebm::kMkvSimpleBlock) {
        // |element.payload_pos| is where the block header (track VINT,
        // relative timecode, flags) starts.
        BlockData block = ParseBlockHeader(element.payload_pos);
        const int track_width = mkvmuxer::GetCodedUIntSize(block.track_number);
        const int64_t frame_pos = element.payload_pos + track_width + 3;
        // No lacing is used: one frame fills the remainder of the block.
        block.frame.assign(data_.begin() + frame_pos,
                           data_.begin() + element.end_pos);
        cluster.blocks.push_back(block);
      } else if (element.id == libwebm::kMkvBlockGroup) {
        // BlockGroups wrap a Block element; only the Block carries media.
        int64_t bg = element.payload_pos;
        while (bg < element.end_pos) {
          Element child;
          if (!ReadElement(bg, &child))
            return false;
          if (child.id == libwebm::kMkvBlock) {
            BlockData block = ParseBlockHeader(child.payload_pos);
            const int track_width = mkvmuxer::GetCodedUIntSize(block.track_number);
            const int64_t frame_pos = child.payload_pos + track_width + 3;
            block.frame.assign(
                data_.begin() + frame_pos,
                data_.begin() + child.end_pos);
            cluster.blocks.push_back(block);
          }
          bg = child.end_pos;
        }
      }
      pos = element.end_pos;
    }
    clusters_.push_back(cluster);
    return true;
  }

  std::vector<uint8_t> data_;
  Element segment_;
  uint64_t timecode_scale_ = 1000000ULL;
  std::vector<Element> top_level_;
  std::vector<SeekEntry> seek_entries_;
  std::vector<CuePointData> cue_points_;
  std::vector<ClusterData> clusters_;
};

// Base class containing boiler plate stuff.
class MuxerTest : public testing::Test {
 public:
  MuxerTest() { Init(); }

  ~MuxerTest() { CloseWriter(); }

  // Simple init function for use by constructor. Calls made here to allow use
  // of ASSERT_* macros-- this is necessary here because all failures in Init()
  // are fatal, but the ASSERT_* gtest macros cannot be used in a constructor.
  void Init() {
    ASSERT_TRUE(GetTestDataDir().length() > 0);
    filename_ = libwebm::GetTempFileName();
    ASSERT_GT(filename_.length(), 0u);
    temp_file_ = libwebm::FilePtr(std::fopen(filename_.c_str(), "wb"),
                                  libwebm::FILEDeleter());
    ASSERT_TRUE(temp_file_.get() != nullptr);
    writer_.reset(new (std::nothrow) MkvWriter(temp_file_.get()));
    ASSERT_NE(writer_, nullptr);
    is_writer_open_ = true;
    memset(dummy_data_, 0, kFrameLength);
  }

  void AddDummyFrameAndFinalize(int track_number) {
    EXPECT_TRUE(segment_.AddFrame(&dummy_data_[0], kFrameLength, track_number,
                                  0, false));
    EXPECT_TRUE(segment_.Finalize());
  }

  void AddVideoTrack() {
    const int vid_track = static_cast<int>(
        segment_.AddVideoTrack(kWidth, kHeight, kVideoTrackNumber));
    ASSERT_EQ(kVideoTrackNumber, vid_track);
    VideoTrack* const video =
        dynamic_cast<VideoTrack*>(segment_.GetTrackByNumber(vid_track));
    ASSERT_TRUE(video != NULL);
    video->set_uid(kVideoTrackNumber);
  }

  void AddAudioTrack() {
    const int aud_track = static_cast<int>(
        segment_.AddAudioTrack(kSampleRate, kChannels, kAudioTrackNumber));
    ASSERT_EQ(kAudioTrackNumber, aud_track);
    AudioTrack* const audio =
        dynamic_cast<AudioTrack*>(segment_.GetTrackByNumber(aud_track));
    ASSERT_TRUE(audio != NULL);
    audio->set_uid(kAudioTrackNumber);
    audio->set_codec_id(kOpusCodecId);
  }

  void CloseWriter() {
    if (is_writer_open_)
      writer_->Close();
    is_writer_open_ = false;
  }

  bool SegmentInit(bool output_cues, bool accurate_cluster_duration,
                   bool fixed_size_cluster_timecode) {
    if (!segment_.Init(writer_.get()))
      return false;
    SegmentInfo* const info = segment_.GetSegmentInfo();
    info->set_writing_app(kAppString);
    info->set_muxing_app(kAppString);
    segment_.OutputCues(output_cues);
    segment_.AccurateClusterDuration(accurate_cluster_duration);
    segment_.UseFixedSizeClusterTimecode(fixed_size_cluster_timecode);
    return true;
  }

 protected:
  virtual void TearDown() {
    remove(filename_.c_str());
    testing::Test::TearDown();
  }

  std::unique_ptr<MkvWriter> writer_;
  bool is_writer_open_ = false;
  Segment segment_;
  std::string filename_;
  libwebm::FilePtr temp_file_;
  std::uint8_t dummy_data_[kFrameLength];
};

TEST_F(MuxerTest, SegmentInfo) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  SegmentInfo* const info = segment_.GetSegmentInfo();
  info->set_timecode_scale(kTimeCodeScale);
  info->set_duration(2.345);
  EXPECT_STREQ(kAppString, info->muxing_app());
  EXPECT_STREQ(kAppString, info->writing_app());
  EXPECT_EQ(static_cast<uint64_t>(kTimeCodeScale), info->timecode_scale());
  EXPECT_DOUBLE_EQ(2.345, info->duration());
  AddVideoTrack();

  AddDummyFrameAndFinalize(kVideoTrackNumber);
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("segment_info.webm"), filename_));
}

TEST_F(MuxerTest, AddTracks) {
  EXPECT_TRUE(SegmentInit(false, false, false));

  // Add a Video Track
  AddVideoTrack();
  VideoTrack* const video =
      dynamic_cast<VideoTrack*>(segment_.GetTrackByNumber(kVideoTrackNumber));
  ASSERT_TRUE(video != NULL);
  EXPECT_EQ(static_cast<uint64_t>(kWidth), video->width());
  EXPECT_EQ(static_cast<uint64_t>(kHeight), video->height());
  video->set_name(kTrackName);
  video->set_display_width(kWidth - 10);
  video->set_display_height(kHeight - 10);
  video->set_frame_rate(0.5);
  EXPECT_STREQ(kTrackName, video->name());
  const uint64_t kDisplayWidth = kWidth - 10;
  EXPECT_EQ(kDisplayWidth, video->display_width());
  const uint64_t kDisplayHeight = kHeight - 10;
  EXPECT_EQ(kDisplayHeight, video->display_height());
  EXPECT_DOUBLE_EQ(0.5, video->frame_rate());
  EXPECT_EQ(static_cast<uint64_t>(kVideoTrackNumber), video->uid());

  // Add an Audio Track
  const int aud_track = static_cast<int>(
      segment_.AddAudioTrack(kSampleRate, kChannels, kAudioTrackNumber));
  EXPECT_EQ(kAudioTrackNumber, aud_track);
  AudioTrack* const audio =
      dynamic_cast<AudioTrack*>(segment_.GetTrackByNumber(aud_track));
  EXPECT_EQ(kSampleRate, audio->sample_rate());
  EXPECT_EQ(static_cast<uint64_t>(kChannels), audio->channels());
  ASSERT_TRUE(audio != NULL);
  audio->set_name(kTrackName);
  audio->set_bit_depth(kBitDepth);
  audio->set_uid(kAudioTrackNumber);
  EXPECT_STREQ(kTrackName, audio->name());
  EXPECT_EQ(static_cast<uint64_t>(kBitDepth), audio->bit_depth());
  EXPECT_EQ(static_cast<uint64_t>(kAudioTrackNumber), audio->uid());

  AddDummyFrameAndFinalize(kVideoTrackNumber);
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("tracks.webm"), filename_));
}

TEST_F(MuxerTest, AddTracksWithBlockAdditionMapping) {
  EXPECT_TRUE(SegmentInit(false, false, false));

  AddVideoTrack();
  VideoTrack* const video =
      dynamic_cast<VideoTrack*>(segment_.GetTrackByNumber(kVideoTrackNumber));
  ASSERT_TRUE(video != NULL);
  EXPECT_TRUE(video->AddBlockAdditionMapping(4, "itut35", 4, NULL, 0));

  AddDummyFrameAndFinalize(kVideoTrackNumber);
  CloseWriter();

  EXPECT_TRUE(CompareFiles(
      GetTestFilePath("tracks_with_block_addition_mapping.webm"), filename_));

  // Ensure that the created file is valid.
  MkvParser parser;
  EXPECT_TRUE(ParseMkvFileReleaseParser(filename_, &parser));
}

TEST_F(MuxerTest, AddChapters) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  // Add a Chapter
  Chapter* chapter = segment_.AddChapter();
  EXPECT_TRUE(chapter->set_id("unit_test"));
  chapter->set_time(segment_, 0, 1000000000);
  EXPECT_TRUE(chapter->add_string("unit_test", "english", "us"));
  chapter->set_uid(1);

  AddDummyFrameAndFinalize(kVideoTrackNumber);
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("chapters.webm"), filename_));
}

TEST_F(MuxerTest, SimpleBlock) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  // Valid Frame
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));

  // Valid Frame
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));

  // Invalid Frame - Non monotonically increasing timestamp
  EXPECT_FALSE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                 1, false));

  // Invalid Frame - Null pointer
  EXPECT_FALSE(segment_.AddFrame(NULL, 0, kVideoTrackNumber, 8000000, false));

  // Invalid Frame - Invalid track number
  EXPECT_FALSE(segment_.AddFrame(NULL, 0, kInvalidTrackNumber, 8000000, false));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("simple_block.webm"), filename_));
}

TEST_F(MuxerTest, SimpleBlockWithAddGenericFrame) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  Frame frame;
  frame.Init(dummy_data_, kFrameLength);
  frame.set_track_number(kVideoTrackNumber);
  frame.set_is_key(false);

  // Valid Frame
  frame.set_timestamp(0);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));

  // Valid Frame
  frame.set_timestamp(2000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));

  // Invalid Frame - Non monotonically increasing timestamp
  frame.set_timestamp(1);
  EXPECT_FALSE(segment_.AddGenericFrame(&frame));

  // Invalid Frame - Invalid track number
  frame.set_track_number(kInvalidTrackNumber);
  frame.set_timestamp(8000000);
  EXPECT_FALSE(segment_.AddGenericFrame(&frame));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("simple_block.webm"), filename_));
}

TEST_F(MuxerTest, MetadataBlock) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  Track* const track = segment_.AddTrack(kMetadataTrackNumber);
  track->set_uid(kMetadataTrackNumber);
  track->set_type(kMetadataTrackType);
  track->set_codec_id(kMetadataCodecId);

  // Valid Frame
  EXPECT_TRUE(segment_.AddMetadata(dummy_data_, kFrameLength,
                                   kMetadataTrackNumber, 0, 2000000));

  // Valid Frame
  EXPECT_TRUE(segment_.AddMetadata(dummy_data_, kFrameLength,
                                   kMetadataTrackNumber, 2000000, 6000000));

  // Invalid Frame - Non monotonically increasing timestamp
  EXPECT_FALSE(segment_.AddMetadata(dummy_data_, kFrameLength,
                                    kMetadataTrackNumber, 1, 2000000));

  // Invalid Frame - Null pointer
  EXPECT_FALSE(segment_.AddMetadata(NULL, 0, kMetadataTrackNumber, 0, 8000000));

  // Invalid Frame - Invalid track number
  EXPECT_FALSE(segment_.AddMetadata(NULL, 0, kInvalidTrackNumber, 0, 8000000));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("metadata_block.webm"), filename_));
}

TEST_F(MuxerTest, TrackType) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  Track* const track = segment_.AddTrack(kMetadataTrackNumber);
  track->set_uid(kMetadataTrackNumber);
  track->set_codec_id(kMetadataCodecId);

  // Invalid Frame - Incomplete track information (Track Type not set).
  EXPECT_FALSE(segment_.AddMetadata(dummy_data_, kFrameLength,
                                    kMetadataTrackNumber, 0, 2000000));

  track->set_type(kMetadataTrackType);

  // Valid Frame
  EXPECT_TRUE(segment_.AddMetadata(dummy_data_, kFrameLength,
                                   kMetadataTrackNumber, 0, 2000000));

  segment_.Finalize();
  CloseWriter();
}

TEST_F(MuxerTest, BlockWithAdditional) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  // Valid Frame
  EXPECT_TRUE(segment_.AddFrameWithAdditional(dummy_data_, kFrameLength,
                                              dummy_data_, kFrameLength, 1,
                                              kVideoTrackNumber, 0, true));

  // Valid Frame
  EXPECT_TRUE(segment_.AddFrameWithAdditional(
      dummy_data_, kFrameLength, dummy_data_, kFrameLength, 1,
      kVideoTrackNumber, 2000000, false));

  // Invalid Frame - Non monotonically increasing timestamp
  EXPECT_FALSE(segment_.AddFrameWithAdditional(dummy_data_, kFrameLength,
                                               dummy_data_, kFrameLength, 1,
                                               kVideoTrackNumber, 1, false));

  // Invalid Frame - Null frame pointer
  EXPECT_FALSE(
      segment_.AddFrameWithAdditional(NULL, 0, dummy_data_, kFrameLength, 1,
                                      kVideoTrackNumber, 3000000, false));

  // Invalid Frame - Null additional pointer
  EXPECT_FALSE(segment_.AddFrameWithAdditional(dummy_data_, kFrameLength, NULL,
                                               0, 1, kVideoTrackNumber, 4000000,
                                               false));

  // Invalid Frame - Invalid track number
  EXPECT_FALSE(segment_.AddFrameWithAdditional(
      dummy_data_, kFrameLength, dummy_data_, kFrameLength, 1,
      kInvalidTrackNumber, 8000000, false));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("block_with_additional.webm"), filename_));
}

TEST_F(MuxerTest, BlockAdditionalWithAddGenericFrame) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  Frame frame;
  frame.Init(dummy_data_, kFrameLength);
  frame.AddAdditionalData(dummy_data_, kFrameLength, 1);
  frame.set_track_number(kVideoTrackNumber);
  frame.set_is_key(true);

  // Valid Frame
  frame.set_timestamp(0);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));

  // Valid Frame
  frame.set_timestamp(2000000);
  frame.set_is_key(false);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));

  // Invalid Frame - Non monotonically increasing timestamp
  frame.set_timestamp(1);
  EXPECT_FALSE(segment_.AddGenericFrame(&frame));

  // Invalid Frame - Invalid track number
  frame.set_track_number(kInvalidTrackNumber);
  frame.set_timestamp(4000000);
  EXPECT_FALSE(segment_.AddGenericFrame(&frame));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("block_with_additional.webm"), filename_));
}

TEST_F(MuxerTest, SegmentDurationComputation) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  Frame frame;
  frame.Init(dummy_data_, kFrameLength);
  frame.set_track_number(kVideoTrackNumber);
  frame.set_timestamp(0);
  frame.set_is_key(false);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  frame.set_timestamp(2000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  frame.set_timestamp(4000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  frame.set_timestamp(6000000);
  frame.set_duration(2000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.Finalize();

  // SegmentInfo's duration is in timecode scale
  EXPECT_EQ(8, segment_.GetSegmentInfo()->duration());

  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("segment_duration.webm"), filename_));
}

TEST_F(MuxerTest, SetSegmentDuration) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));

  segment_.set_duration(10500.0);
  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("set_segment_duration.webm"), filename_));
}

TEST_F(MuxerTest, ForceNewCluster) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));
  segment_.ForceNewClusterOnNextFrame();
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                4000000, false));
  segment_.ForceNewClusterOnNextFrame();
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, false));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("force_new_cluster.webm"), filename_));
}

TEST_F(MuxerTest, OutputCues) {
  EXPECT_TRUE(SegmentInit(true, false, false));
  AddVideoTrack();

  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0, true));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                4000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, true));
  EXPECT_TRUE(segment_.AddCuePoint(4000000, kVideoTrackNumber));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("output_cues.webm"), filename_));
}

TEST_F(MuxerTest, CuesBeforeClusters) {
  EXPECT_TRUE(SegmentInit(true, false, false));
  AddVideoTrack();

  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0, true));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                4000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, true));
  segment_.Finalize();
  CloseWriter();
#ifdef _MSC_VER
  // Close the output file: the MS run time won't allow mkvparser::MkvReader
  // to open a file for reading when it's still open for writing.
  temp_file_.reset();
#endif
  mkvparser::MkvReader reader;
  ASSERT_EQ(0, reader.Open(filename_.c_str()));
  MkvWriter cues_writer;
  std::string cues_filename = libwebm::GetTempFileName();
  ASSERT_GT(cues_filename.length(), 0u);
  cues_writer.Open(cues_filename.c_str());
  EXPECT_TRUE(segment_.CopyAndMoveCuesBeforeClusters(&reader, &cues_writer));
  reader.Close();
  cues_writer.Close();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("cues_before_clusters.webm"),
                           cues_filename));
  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(cues_filename, &parser));
  int64_t cues_offset = 0;
  ASSERT_TRUE(HasCuePoints(parser.segment, &cues_offset));
  ASSERT_GT(cues_offset, 0);
  ASSERT_TRUE(ValidateCues(parser.segment, parser.reader));
  remove(cues_filename.c_str());
}

namespace {

// Rewrites |source_file| with Cues moved before the Clusters using the segment
// under test, returning the output file name in |rewritten_file|.
bool RewriteWithCuesFirst(Segment* segment, const std::string& source_file,
                          std::string* rewritten_file) {
  mkvparser::MkvReader reader;
  if (reader.Open(source_file.c_str()) != 0)
    return false;
  *rewritten_file = libwebm::GetTempFileName();
  if (rewritten_file->empty()) {
    reader.Close();
    return false;
  }
  MkvWriter cues_writer;
  if (!cues_writer.Open(rewritten_file->c_str())) {
    reader.Close();
    return false;
  }
  const bool ok = segment->CopyAndMoveCuesBeforeClusters(&reader, &cues_writer);
  reader.Close();
  cues_writer.Close();
  return ok;
}

// Flattens every block of every cluster into one ordered list, recording the
// owning cluster index so block ownership can be compared across files.
struct ScannedBlock {
  size_t cluster_index;
  uint64_t track_number;
  uint64_t absolute_timecode;  // cluster timecode + relative block timecode.
  bool is_key;
  std::vector<uint8_t> frame;
};

std::vector<ScannedBlock> FlattenBlocks(const RawEbmlScanner& scanner) {
  std::vector<ScannedBlock> blocks;
  for (size_t c = 0; c < scanner.clusters().size(); ++c) {
    const RawEbmlScanner::ClusterData& cluster = scanner.clusters()[c];
    for (const RawEbmlScanner::BlockData& block : cluster.blocks) {
      ScannedBlock flattened;
      flattened.cluster_index = c;
      flattened.track_number = block.track_number;
      flattened.absolute_timecode =
          cluster.timecode + block.relative_timecode;
      flattened.is_key = block.is_key;
      flattened.frame = block.frame;
      blocks.push_back(flattened);
    }
  }
  return blocks;
}

// Requirement 2, media half: the rewritten stream must describe the same media
// as the original -- same blocks, same timecodes, same track ownership and same
// frame bytes, in the same order.
void ExpectMediaUnchanged(const RawEbmlScanner& before,
                          const RawEbmlScanner& after) {
  EXPECT_EQ(before.timecode_scale(), after.timecode_scale());
  ASSERT_EQ(before.clusters().size(), after.clusters().size());

  const std::vector<ScannedBlock> before_blocks = FlattenBlocks(before);
  const std::vector<ScannedBlock> after_blocks = FlattenBlocks(after);
  ASSERT_EQ(before_blocks.size(), after_blocks.size());
  for (size_t i = 0; i < before_blocks.size(); ++i) {
    EXPECT_EQ(before_blocks[i].cluster_index, after_blocks[i].cluster_index);
    EXPECT_EQ(before_blocks[i].track_number, after_blocks[i].track_number);
    EXPECT_EQ(before_blocks[i].absolute_timecode,
              after_blocks[i].absolute_timecode);
    EXPECT_EQ(before_blocks[i].is_key, after_blocks[i].is_key);
    EXPECT_EQ(before_blocks[i].frame, after_blocks[i].frame);
  }

  // The Cluster elements themselves must be byte-identical (header and
  // payload); only their segment-relative offsets change.
  EXPECT_EQ(before.ClusterBlobs(), after.ClusterBlobs());
}

// Requirement 2, index half: the Cues and the segment SeekHead are two
// directories over the same rewritten file. Each must independently name the
// actual on-disk position of the element it catalogues, and they must agree
// with one another. All checks decode raw bytes rather than trust the muxer.
void ExpectDirectoriesAgreeWithFile(const RawEbmlScanner& scanner) {
  const int64_t segment_payload = scanner.segment_payload_pos();

  // SeekHead contract: every SeekPosition, added to the Segment payload
  // position, lands on the element ID named by the SeekID.
  const RawEbmlScanner::SeekEntry* cues_seek = nullptr;
  const RawEbmlScanner::SeekEntry* cluster_seek = nullptr;
  for (const RawEbmlScanner::SeekEntry& entry : scanner.seek_entries()) {
    const int64_t absolute =
        segment_payload + static_cast<int64_t>(entry.position);
    ASSERT_GE(absolute, 0);
    if (entry.target_id == libwebm::kMkvCues)
      cues_seek = &entry;
    if (entry.target_id == libwebm::kMkvCluster)
      cluster_seek = &entry;
  }
  ASSERT_NE(cues_seek, nullptr);
  ASSERT_NE(cluster_seek, nullptr);

  // The Cues element must sit before the first Cluster in the rewritten file.
  const int64_t cues_absolute =
      segment_payload + static_cast<int64_t>(cues_seek->position);
  const int64_t first_cluster_absolute =
      segment_payload + static_cast<int64_t>(cluster_seek->position);
  EXPECT_EQ(cues_absolute, scanner.CuesHeaderPos());
  EXPECT_LT(cues_absolute, first_cluster_absolute);

  // The first Cluster really starts where the Cluster SeekEntry points.
  ASSERT_FALSE(scanner.clusters().empty());
  EXPECT_EQ(first_cluster_absolute,
            scanner.clusters().front().element.header_pos);

  // Build the set of actual Cluster header offsets (segment-relative) straight
  // from the encoded Cluster elements.
  std::map<uint64_t, size_t> cluster_offsets;
  for (size_t i = 0; i < scanner.clusters().size(); ++i) {
    const int64_t relative =
        scanner.clusters()[i].element.header_pos - segment_payload;
    ASSERT_GE(relative, 0);
    cluster_offsets[static_cast<uint64_t>(relative)] = i;
  }

  // Cues contract: every CueClusterPosition, added to the Segment payload
  // position, lands on a real Cluster element; the cue's CueTime matches the
  // timecode of the cluster it names (per Matroska, CueTime is the absolute
  // timecode of the referenced Cluster); and the cue's track carries a key
  // frame inside that cluster.
  ASSERT_FALSE(scanner.cue_points().empty());
  for (const RawEbmlScanner::CuePointData& cue : scanner.cue_points()) {
    ASSERT_EQ(1u, cue.track_positions.size());
    const RawEbmlScanner::CueTrackPosition& position =
        cue.track_positions.front();
    const int64_t resolved =
        scanner.ResolveCueClusterPosition(position.cluster_position);
    ASSERT_NE(resolved, -1)
        << "CueClusterPosition does not name a Cluster element";
    const auto found = cluster_offsets.find(position.cluster_position);
    ASSERT_NE(found, cluster_offsets.end());
    const size_t cluster_index = found->second;
    const RawEbmlScanner::ClusterData& named_cluster =
        scanner.clusters()[cluster_index];
    EXPECT_EQ(cue.time, named_cluster.timecode);
    EXPECT_GT(position.cluster_position_width, 0);

    bool track_has_keyframe = false;
    for (const RawEbmlScanner::BlockData& block : named_cluster.blocks) {
      if (block.track_number == position.track && block.is_key) {
        track_has_keyframe = true;
        break;
      }
    }
    EXPECT_TRUE(track_has_keyframe)
        << "cue track " << position.track
        << " has no key frame in the named cluster";
  }
}

}  // namespace

// Requirement 1 (two tracks, several clusters): moving the Cues in front of the
// Clusters shifts every media element by the encoded Cues size. Every
// CueClusterPosition and every SeekPosition in the rewritten file must resolve
// to the element it names, and the shift must equal the difference between
// corresponding encoded offsets -- including when individual CueClusterPosition
// fields grow to a wider UInt encoding.
TEST_F(MuxerTest, CuesBeforeClustersOffsetsTrackEncodedSize) {
  EXPECT_TRUE(SegmentInit(/*output_cues=*/true,
                          /*accurate_cluster_duration=*/false,
                          /*fixed_size_cluster_timecode=*/false));
  AddVideoTrack();
  AddAudioTrack();

  // Three clusters; the video keyframe opening each one produces a cue point.
  // Audio frames give the cues a second track dimension without changing the
  // video-track cue ownership.
  const int kClusterCount = 3;
  for (int cluster = 0; cluster < kClusterCount; ++cluster) {
    const uint64_t video_ts = static_cast<uint64_t>(cluster) * 10 * kMs;
    EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength,
                                  kVideoTrackNumber, video_ts,
                                  /*is_key=*/true));
    EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength,
                                  kAudioTrackNumber, video_ts + kMs,
                                  /*is_key=*/true));
    EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength,
                                  kVideoTrackNumber, video_ts + 2 * kMs,
                                  /*is_key=*/false));
    if (cluster + 1 < kClusterCount)
      segment_.ForceNewClusterOnNextFrame();
  }
  ASSERT_TRUE(segment_.Finalize());
  CloseWriter();
#ifdef _MSC_VER
  temp_file_.reset();
#endif

  RawEbmlScanner before;
  ASSERT_TRUE(before.LoadFile(filename_));
  ASSERT_EQ(static_cast<size_t>(kClusterCount), before.clusters().size());
  ASSERT_EQ(static_cast<size_t>(kClusterCount), before.cue_points().size());

  std::string rewritten;
  ASSERT_TRUE(RewriteWithCuesFirst(&segment_, filename_, &rewritten));

  RawEbmlScanner after;
  ASSERT_TRUE(after.LoadFile(rewritten));
  ASSERT_EQ(static_cast<size_t>(kClusterCount), after.clusters().size());
  ASSERT_EQ(before.cue_points().size(), after.cue_points().size());

  // The Cues now precede the Clusters.
  bool seen_cues = false;
  for (const RawEbmlScanner::Element& element : after.top_level_order()) {
    if (element.id == libwebm::kMkvCues) {
      seen_cues = true;
    } else if (element.id == libwebm::kMkvCluster) {
      EXPECT_TRUE(seen_cues) << "Cluster appears before the Cues element";
    }
  }
  EXPECT_TRUE(seen_cues);

  // Encoded-size contract: each media element moves by exactly the difference
  // of its segment-relative offsets, which must be identical across all
  // clusters (the whole media region shifts rigidly).
  const int64_t payload_before = before.segment_payload_pos();
  const int64_t payload_after = after.segment_payload_pos();
  ASSERT_EQ(payload_before, payload_after);  // headers are copied verbatim.
  int64_t shift = -1;
  for (size_t i = 0; i < before.clusters().size(); ++i) {
    const int64_t before_relative =
        before.clusters()[i].element.header_pos - payload_before;
    const int64_t after_relative =
        after.clusters()[i].element.header_pos - payload_after;
    if (i == 0) {
      shift = after_relative - before_relative;
      EXPECT_GT(shift, 0);
    } else {
      EXPECT_EQ(shift, after_relative - before_relative);
    }
  }

  // Index-length contract: front-loading rewrites the index in place, and its
  // position fields grow as their offsets increase. The whole index therefore
  // occupies more bytes than it did at the back of the original file, and that
  // growth is exactly what displaces the media region.
  const int64_t cues_size_before = before.CuesTotalSize();
  const int64_t cues_size_after = after.CuesTotalSize();
  EXPECT_GT(cues_size_before, 0);
  EXPECT_GT(cues_size_after, cues_size_before)
      << "front-loaded Cues must grow as its offsets widen";
  EXPECT_EQ(cues_size_after,
            after.clusters().front().element.header_pos -
                after.CuesHeaderPos())
      << "the Cues element must fill the region directly before the first "
         "Cluster with no gap";
  // The master element's own size VINT stays width-stable for a small index;
  // the growth is carried by the position fields inside it.
  EXPECT_EQ(before.CuesMasterSizeWidth(), after.CuesMasterSizeWidth());

  // Cue-by-cue: the rewritten CueClusterPosition equals the original plus the
  // rigid shift, names a real Cluster, and -- when the value crosses an EBML
  // UInt boundary -- is encoded with a wider field. CueTime and the named track
  // are untouched.
  bool observed_width_growth = false;
  for (size_t i = 0; i < before.cue_points().size(); ++i) {
    const RawEbmlScanner::CuePointData& old_cue = before.cue_points()[i];
    const RawEbmlScanner::CuePointData& new_cue = after.cue_points()[i];
    ASSERT_EQ(1u, old_cue.track_positions.size());
    ASSERT_EQ(1u, new_cue.track_positions.size());
    const uint64_t old_pos = old_cue.track_positions.front().cluster_position;
    const uint64_t new_pos = new_cue.track_positions.front().cluster_position;
    EXPECT_EQ(old_cue.time, new_cue.time);
    EXPECT_EQ(old_cue.track_positions.front().track,
              new_cue.track_positions.front().track);
    EXPECT_EQ(static_cast<uint64_t>(shift), new_pos - old_pos);
    EXPECT_GE(new_cue.track_positions.front().cluster_position_width,
              old_cue.track_positions.front().cluster_position_width);
    if (new_cue.track_positions.front().cluster_position_width >
        old_cue.track_positions.front().cluster_position_width) {
      observed_width_growth = true;
    }
    ASSERT_NE(after.ResolveCueClusterPosition(new_pos), -1);
  }
  // This file is built so at least one offset crosses a UInt width boundary;
  // if that ever stops happening the premise of the test must be revisited
  // rather than silently weakening it.
  EXPECT_TRUE(observed_width_growth)
      << "no CueClusterPosition field changed encoded width";

  ExpectDirectoriesAgreeWithFile(after);
  ExpectMediaUnchanged(before, after);

  // Independent cross-check with mkvparser, which shares no decoding code with
  // RawEbmlScanner: its view of the cue offsets must match the raw view.
  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(rewritten, &parser));
  ASSERT_TRUE(ValidateCues(parser.segment, parser.reader));
  int64_t cues_offset = 0;
  ASSERT_TRUE(HasCuePoints(parser.segment, &cues_offset));
  EXPECT_EQ(after.CuesHeaderPos(),
            parser.segment->m_start + cues_offset);

  remove(rewritten.c_str());
}

// Requirement 1, boundary stress: construct enough clusters with large enough
// payloads that cue offsets span several EBML UInt widths (1/2/3-byte
// CueClusterPosition values). After front-loading, every cue must still
// resolve, individual fields may widen but never shrink, and the complete
// encoded Cues element (master size included) must be self-consistent with its
// position in the rewritten stream.
TEST_F(MuxerTest, CuesBeforeClustersAcrossUIntWidthBoundaries) {
  EXPECT_TRUE(SegmentInit(/*output_cues=*/true,
                          /*accurate_cluster_duration=*/false,
                          /*fixed_size_cluster_timecode=*/false));
  AddVideoTrack();

  // Large frames push the later cluster offsets past the 2-byte UInt boundary
  // (16383), so CueClusterPosition fields span 1, 2 and 3 encoded bytes.
  const int kClusterCount = 48;
  const int kLargeFrameLength = 4096;
  std::vector<uint8_t> large_frame(kLargeFrameLength);
  for (int cluster = 0; cluster < kClusterCount; ++cluster) {
    for (int byte = 0; byte < kLargeFrameLength; ++byte)
      large_frame[byte] = static_cast<uint8_t>((cluster * 7 + byte) & 0xFF);
    const uint64_t ts = static_cast<uint64_t>(cluster) * 10 * kMs;
    EXPECT_TRUE(segment_.AddFrame(large_frame.data(), kLargeFrameLength,
                                  kVideoTrackNumber, ts, /*is_key=*/true));
    if (cluster + 1 < kClusterCount)
      segment_.ForceNewClusterOnNextFrame();
  }
  ASSERT_TRUE(segment_.Finalize());
  CloseWriter();
#ifdef _MSC_VER
  temp_file_.reset();
#endif

  RawEbmlScanner before;
  ASSERT_TRUE(before.LoadFile(filename_));
  ASSERT_EQ(static_cast<size_t>(kClusterCount), before.clusters().size());
  ASSERT_EQ(static_cast<size_t>(kClusterCount), before.cue_points().size());

  // Sanity check the premise: the original file already uses more than one
  // UInt width for CueClusterPosition, including 3-byte fields near the end.
  std::set<int> widths_before;
  for (const RawEbmlScanner::CuePointData& cue : before.cue_points())
    widths_before.insert(cue.track_positions.front().cluster_position_width);
  ASSERT_GE(widths_before.size(), 2u);
  EXPECT_EQ(3, *widths_before.rbegin());

  std::string rewritten;
  ASSERT_TRUE(RewriteWithCuesFirst(&segment_, filename_, &rewritten));

  RawEbmlScanner after;
  ASSERT_TRUE(after.LoadFile(rewritten));
  ASSERT_EQ(before.cue_points().size(), after.cue_points().size());

  // Per-cue contract: front-loading only increases offsets, so each field's
  // encoded width stays the same or grows -- never shrinks -- and every value
  // still resolves to a real Cluster.
  std::set<int> widths_after;
  for (size_t i = 0; i < before.cue_points().size(); ++i) {
    const int old_width =
        before.cue_points()[i].track_positions.front().cluster_position_width;
    const RawEbmlScanner::CueTrackPosition& position =
        after.cue_points()[i].track_positions.front();
    widths_after.insert(position.cluster_position_width);
    EXPECT_GE(position.cluster_position_width, old_width);
    ASSERT_NE(after.ResolveCueClusterPosition(position.cluster_position), -1);
  }
  // Offsets grew, so the narrowest width present afterward cannot be smaller
  // than the narrowest width present beforehand.
  EXPECT_GE(*widths_after.begin(), *widths_before.begin());

  // The encoded Cues element's reported payload bounds must match the gap
  // between the end of the headers/seek region and the first Cluster.
  const int64_t cues_end = [&after]() {
    for (const RawEbmlScanner::Element& element : after.top_level_order()) {
      if (element.id == libwebm::kMkvCues)
        return element.end_pos;
    }
    return int64_t{-1};
  }();
  ASSERT_NE(cues_end, -1);
  EXPECT_EQ(cues_end, after.clusters().front().element.header_pos);

  // Offset the muxer itself reports for each cue against the raw encoding:
  // both describe the same rewritten file.
  ASSERT_EQ(segment_.GetCues()->cue_entries_size(),
            static_cast<int32_t>(after.cue_points().size()));
  for (size_t i = 0; i < after.cue_points().size(); ++i) {
    const mkvmuxer::CuePoint* const muxer_cue =
        segment_.GetCues()->GetCueByIndex(static_cast<int32_t>(i));
    ASSERT_NE(muxer_cue, nullptr);
    EXPECT_EQ(muxer_cue->cluster_pos(),
              after.cue_points()[i].track_positions.front().cluster_position);
    EXPECT_EQ(muxer_cue->time(), after.cue_points()[i].time);
    EXPECT_EQ(muxer_cue->track(),
              after.cue_points()[i].track_positions.front().track);
  }

  ExpectDirectoriesAgreeWithFile(after);
  ExpectMediaUnchanged(before, after);

  remove(rewritten.c_str());
}

// Requirement 2, end-to-end semantics: after front-loading, a player using only
// the Cues (via mkvparser's seek path) must land on the same keyframes, with
// the same timestamps and track ownership, as walking the Clusters in order.
// This guards against muxer and parser silently sharing a bad offset
// interpretation: the raw scanner independently pins every position first.
TEST_F(MuxerTest, CuesBeforeClustersIndexDescribesSameMedia) {
  EXPECT_TRUE(SegmentInit(/*output_cues=*/true,
                          /*accurate_cluster_duration=*/false,
                          /*fixed_size_cluster_timecode=*/false));
  AddVideoTrack();
  AddAudioTrack();

  // Two tracks with interleaved timestamps across four clusters. The keyframe
  // is the first frame submitted to each cluster and every other block in the
  // cluster follows it in time, so each Cluster Timecode (which CueTime
  // carries) equals the opening keyframe's time. A 5 ms gap separates the last
  // block of one cluster from the next keyframe so nothing back-fills.
  struct FrameSpec {
    uint64_t track;
    uint64_t timestamp_ns;
    bool key;
  };
  // Ordered by cluster; |starts_cluster| marks each opening video keyframe.
  const std::vector<FrameSpec> specs = {
      // Cluster 0, timecode 0 ms.
      {kVideoTrackNumber, 0 * kMs, true},
      {kAudioTrackNumber, 1 * kMs, true},
      {kVideoTrackNumber, 5 * kMs, false},
      // Cluster 1, timecode 10 ms.
      {kVideoTrackNumber, 10 * kMs, true},
      {kAudioTrackNumber, 11 * kMs, true},
      {kVideoTrackNumber, 15 * kMs, false},
      // Cluster 2, timecode 20 ms.
      {kVideoTrackNumber, 20 * kMs, true},
      {kAudioTrackNumber, 21 * kMs, true},
      {kVideoTrackNumber, 25 * kMs, false},
      // Cluster 3, timecode 30 ms.
      {kVideoTrackNumber, 30 * kMs, true},
      {kAudioTrackNumber, 31 * kMs, true},
      {kVideoTrackNumber, 35 * kMs, false},
  };
  for (size_t i = 0; i < specs.size(); ++i) {
    // Force a fresh cluster ahead of every video keyframe after the first one.
    // The keyframe is the next frame submitted, so it opens the new cluster.
    if (specs[i].track == static_cast<uint64_t>(kVideoTrackNumber) &&
        specs[i].key && i != 0) {
      segment_.ForceNewClusterOnNextFrame();
    }
    std::vector<uint8_t> payload(kFrameLength);
    for (int byte = 0; byte < kFrameLength; ++byte)
      payload[byte] = static_cast<uint8_t>((i * 31 + byte) & 0xFF);
    EXPECT_TRUE(segment_.AddFrame(payload.data(), kFrameLength,
                                  specs[i].track, specs[i].timestamp_ns,
                                  specs[i].key));
  }
  ASSERT_TRUE(segment_.Finalize());
  CloseWriter();
#ifdef _MSC_VER
  temp_file_.reset();
#endif

  RawEbmlScanner before;
  ASSERT_TRUE(before.LoadFile(filename_));
  const size_t expected_clusters = before.clusters().size();
  ASSERT_GT(expected_clusters, 1u);

  std::string rewritten;
  ASSERT_TRUE(RewriteWithCuesFirst(&segment_, filename_, &rewritten));

  RawEbmlScanner after;
  ASSERT_TRUE(after.LoadFile(rewritten));
  ASSERT_EQ(expected_clusters, after.clusters().size());

  // 1. Raw contract: directories and stream agree.
  ExpectDirectoriesAgreeWithFile(after);
  ExpectMediaUnchanged(before, after);

  // 2. Parser contract: follow every cue through mkvparser's own seek path and
  //    confirm it reaches the keyframe block with the expected time/track.
  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(rewritten, &parser));
  mkvparser::Segment* const parsed = parser.segment;
  ASSERT_NE(parsed, nullptr);
  ASSERT_TRUE(ValidateCues(parsed, parser.reader));
  const mkvparser::Cues* const cues = parsed->GetCues();
  ASSERT_NE(cues, nullptr);
  ASSERT_TRUE(cues->DoneParsing());
  ASSERT_EQ(after.cue_points().size(), static_cast<size_t>(cues->GetCount()));

  const mkvparser::Track* const video_track =
      parsed->GetTracks()->GetTrackByNumber(kVideoTrackNumber);
  ASSERT_NE(video_track, nullptr);

  size_t cue_index = 0;
  const mkvparser::CuePoint* cue_point = cues->GetFirst();
  while (cue_point != nullptr) {
    const mkvparser::CuePoint::TrackPosition* const track_position =
        cue_point->Find(video_track);
    ASSERT_NE(track_position, nullptr);
    const mkvparser::BlockEntry* const block_entry =
        cues->GetBlock(cue_point, track_position);
    ASSERT_NE(block_entry, nullptr);
    const mkvparser::Block* const block = block_entry->GetBlock();
    ASSERT_NE(block, nullptr);
    EXPECT_TRUE(block->IsKey());
    EXPECT_EQ(static_cast<long long>(kVideoTrackNumber),
              block->GetTrackNumber());

    const mkvparser::Cluster* const block_cluster = block_entry->GetCluster();
    ASSERT_NE(block_cluster, nullptr);

    // CueTime is the Cluster timecode. Each cluster in this file opens on the
    // video keyframe, so cluster timecode, cue time and the resolved block's
    // absolute time are all the same value.
    const uint64_t raw_cue_time_ns =
        after.cue_points()[cue_index].time * after.timecode_scale();
    EXPECT_EQ(static_cast<long long>(raw_cue_time_ns),
              block_cluster->GetTime());
    EXPECT_EQ(static_cast<long long>(raw_cue_time_ns),
              block->GetTime(block_cluster));

    // The raw scanner's CueClusterPosition and the parser's cluster position
    // are the same segment-relative offset: two independent decoders agree.
    EXPECT_EQ(static_cast<long long>(
                  after.cue_points()[cue_index]
                      .track_positions.front()
                      .cluster_position),
              block_cluster->GetPosition());

    // The cue's CueClusterPosition also matches the muxer's in-memory value.
    const mkvmuxer::CuePoint* const muxer_cue =
        segment_.GetCues()->GetCueByIndex(static_cast<int32_t>(cue_index));
    ASSERT_NE(muxer_cue, nullptr);
    EXPECT_EQ(static_cast<long long>(muxer_cue->cluster_pos()),
              block_cluster->GetPosition());

    cue_point = cues->GetNext(cue_point);
    ++cue_index;
  }
  EXPECT_EQ(after.cue_points().size(), cue_index);

  remove(rewritten.c_str());
}

// Ensure forced clusters only result in cue points when they start on a
// keyframe.
TEST_F(MuxerTest, CuesWithForceCluster) {
  EXPECT_TRUE(SegmentInit(/*output_cues=*/true,
                          /*accurate_cluster_duration=*/false,
                          /*fixed_size_cluster_timecode=*/false));
  AddVideoTrack();
  AddAudioTrack();

  // Cluster 1 (starts on a keyframe).
  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0, true));
  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, kFrameLength, kAudioTrackNumber, 0, true));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));
  // Cluster 2 (does not start on a keyframe).
  segment_.ForceNewClusterOnNextFrame();
  for (int i = 3000000; i <= 4000000; i += 1000000) {
    EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kAudioTrackNumber,
                                  i, true));
  }
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                4000000, false));
  // Cluster 3 (non-forced, starts on a keyframe).
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                5000000, true));
  // Cluster 4 (no video).
  segment_.ForceNewClusterOnNextFrame();
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kAudioTrackNumber,
                                5500000, true));
  // Cluster 5 (starts on a keyframe).
  segment_.ForceNewClusterOnNextFrame();
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, true));
  segment_.Finalize();

  CloseWriter();

  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(filename_, &parser));
  mkvparser::Segment* segment = parser.segment;
  int64_t cues_offset = 0;
  ASSERT_TRUE(HasCuePoints(segment, &cues_offset));
  ASSERT_GT(cues_offset, 0);
  ASSERT_TRUE(ValidateCues(segment, parser.reader));

  // Ensure cues only refer to keyframes.
  const mkvparser::Cues* const cues = segment->GetCues();
  ASSERT_NE(cues, nullptr);
  ASSERT_TRUE(cues->DoneParsing());
  ASSERT_EQ(cues->GetCount(), 3);

  const mkvparser::CuePoint* cue_point = cues->GetFirst();
  ASSERT_NE(cue_point, nullptr);
  const mkvparser::Track* const track =
      segment->GetTracks()->GetTrackByIndex(0);
  ASSERT_NE(track, nullptr);
  do {
    const mkvparser::BlockEntry* block_entry =
        cues->GetBlock(cue_point, cue_point->Find(track));
    const mkvparser::Block* block = block_entry->GetBlock();
    ASSERT_NE(block, nullptr);
    ASSERT_TRUE(block->IsKey())
        << "Cue point at time " << cue_point->GetTime(segment)
        << " is not a keyframe";

    cue_point = cues->GetNext(cue_point);
  } while (cue_point != nullptr);
}

TEST_F(MuxerTest, MaxClusterSize) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  const uint64_t kMaxClusterSize = 20;
  segment_.set_max_cluster_size(kMaxClusterSize);
  EXPECT_EQ(kMaxClusterSize, segment_.max_cluster_size());
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, 1, kVideoTrackNumber, 0, false));
  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, 1, kVideoTrackNumber, 2000000, false));
  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, 1, kVideoTrackNumber, 4000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                8000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                9000000, false));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("max_cluster_size.webm"), filename_));
}

TEST_F(MuxerTest, MaxClusterDuration) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  const uint64_t kMaxClusterDuration = 4000000;
  segment_.set_max_cluster_duration(kMaxClusterDuration);

  EXPECT_EQ(kMaxClusterDuration, segment_.max_cluster_duration());
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                4000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                8000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                9000000, false));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("max_cluster_duration.webm"), filename_));
}

TEST_F(MuxerTest, SetCuesTrackNumber) {
  const uint64_t kTrackNumber = 10;
  EXPECT_TRUE(SegmentInit(true, false, false));
  const uint64_t vid_track =
      segment_.AddVideoTrack(kWidth, kHeight, kTrackNumber);
  EXPECT_EQ(kTrackNumber, vid_track);
  segment_.GetTrackByNumber(vid_track)->set_uid(kVideoTrackNumber);
  EXPECT_TRUE(segment_.CuesTrack(vid_track));

  EXPECT_EQ(vid_track, segment_.cues_track());
  EXPECT_TRUE(
      segment_.AddFrame(dummy_data_, kFrameLength, kTrackNumber, 0, true));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kTrackNumber,
                                2000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kTrackNumber,
                                4000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kTrackNumber,
                                6000000, true));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kTrackNumber,
                                8000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kTrackNumber,
                                9000000, false));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("set_cues_track_number.webm"), filename_));
}

TEST_F(MuxerTest, BlockWithDiscardPadding) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddAudioTrack();

  int timecode = 1000;
  // 12810000 == 0xc37710, should be 0-extended to avoid changing the sign.
  // The next two should be written as 1 byte.
  std::array<int, 3> values = {{12810000, 127, -128}};
  for (const std::int64_t discard_padding : values) {
    EXPECT_TRUE(segment_.AddFrameWithDiscardPadding(
        dummy_data_, kFrameLength, discard_padding, kAudioTrackNumber, timecode,
        true))
        << "discard_padding: " << discard_padding;
    timecode += 1000;
  }

  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("discard_padding.webm"), filename_));
}

TEST_F(MuxerTest, AccurateClusterDuration) {
  EXPECT_TRUE(SegmentInit(false, true, false));
  AddVideoTrack();

  Frame frame;
  frame.Init(dummy_data_, kFrameLength);
  frame.set_track_number(kVideoTrackNumber);
  frame.set_timestamp(0);
  frame.set_is_key(true);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.ForceNewClusterOnNextFrame();
  frame.set_timestamp(2000000);
  frame.set_is_key(false);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  frame.set_timestamp(4000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.ForceNewClusterOnNextFrame();
  frame.set_timestamp(6000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("accurate_cluster_duration.webm"),
                           filename_));
}

// Tests AccurateClusterDuration flag with the duration of the very last block
// of the file set explicitly.
TEST_F(MuxerTest, AccurateClusterDurationExplicitLastFrameDuration) {
  EXPECT_TRUE(SegmentInit(false, true, false));
  AddVideoTrack();

  Frame frame;
  frame.Init(dummy_data_, kFrameLength);
  frame.set_track_number(kVideoTrackNumber);
  frame.set_timestamp(0);
  frame.set_is_key(true);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.ForceNewClusterOnNextFrame();
  frame.set_timestamp(2000000);
  frame.set_is_key(false);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  frame.set_timestamp(4000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.ForceNewClusterOnNextFrame();
  frame.set_timestamp(6000000);
  frame.set_duration(2000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.Finalize();

  // SegmentInfo's duration is in timecode scale
  EXPECT_EQ(8, segment_.GetSegmentInfo()->duration());

  CloseWriter();

  EXPECT_TRUE(CompareFiles(
      GetTestFilePath("accurate_cluster_duration_last_frame.webm"), filename_));
}

TEST_F(MuxerTest, AccurateClusterDurationTwoTracks) {
  EXPECT_TRUE(SegmentInit(false, true, false));
  AddVideoTrack();
  AddAudioTrack();

  Frame video_frame;
  video_frame.Init(dummy_data_, kFrameLength);
  video_frame.set_track_number(kVideoTrackNumber);
  Frame audio_frame;
  audio_frame.Init(dummy_data_, kFrameLength);
  audio_frame.set_track_number(kAudioTrackNumber);
  std::array<std::uint64_t, 2> cluster_timestamps = {{0, 40000000}};
  for (const std::uint64_t cluster_timestamp : cluster_timestamps) {
    // Add video and audio frames with timestamp 0.
    video_frame.set_timestamp(cluster_timestamp);
    video_frame.set_is_key(true);
    EXPECT_TRUE(segment_.AddGenericFrame(&video_frame));
    audio_frame.set_timestamp(cluster_timestamp);
    audio_frame.set_is_key(true);
    EXPECT_TRUE(segment_.AddGenericFrame(&audio_frame));

    // Add 3 consecutive audio frames.
    std::array<std::uint64_t, 3> audio_timestamps = {
        {10000000, 20000000, 30000000}};
    for (const std::uint64_t audio_timestamp : audio_timestamps) {
      audio_frame.set_timestamp(cluster_timestamp + audio_timestamp);
      // Explicitly set duration for the very last audio frame.
      if (cluster_timestamp == 40000000 && audio_timestamp == 30000000) {
        audio_frame.set_duration(10000000);
      }
      EXPECT_TRUE(segment_.AddGenericFrame(&audio_frame));
    }

    // Add a video frame with timestamp 33ms.
    video_frame.set_is_key(false);
    // Explicitly set duration for the very last video frame.
    if (cluster_timestamp == 40000000) {
      video_frame.set_duration(7000000);
    }
    video_frame.set_timestamp(cluster_timestamp + 33000000);
    EXPECT_TRUE(segment_.AddGenericFrame(&video_frame));
    segment_.ForceNewClusterOnNextFrame();
  }
  segment_.Finalize();

  // SegmentInfo's duration is in timecode scale
  EXPECT_EQ(80, segment_.GetSegmentInfo()->duration());

  CloseWriter();

  EXPECT_TRUE(CompareFiles(
      GetTestFilePath("accurate_cluster_duration_two_tracks.webm"), filename_));
}

TEST_F(MuxerTest, AccurateClusterDurationWithoutFinalizingCluster) {
  EXPECT_TRUE(SegmentInit(false, true, false));
  AddVideoTrack();

  // Add a couple of frames and then bail out without finalizing the Segment
  // (and thereby not finalizing the Cluster). The expectation here is that
  // there shouldn't be any leaks. The test will fail under valgrind if there's
  // a leak.
  Frame video_frame;
  video_frame.Init(dummy_data_, kFrameLength);
  video_frame.set_track_number(kVideoTrackNumber);
  video_frame.set_timestamp(0);
  video_frame.set_is_key(true);
  EXPECT_TRUE(segment_.AddGenericFrame(&video_frame));
  video_frame.set_timestamp(33000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&video_frame));

  CloseWriter();
}

TEST_F(MuxerTest, UseFixedSizeClusterTimecode) {
  EXPECT_TRUE(SegmentInit(false, false, true));
  AddVideoTrack();

  Frame frame;
  frame.Init(dummy_data_, kFrameLength);
  frame.set_track_number(kVideoTrackNumber);
  frame.set_timestamp(0);
  frame.set_is_key(true);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.ForceNewClusterOnNextFrame();
  frame.set_timestamp(2000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.ForceNewClusterOnNextFrame();
  frame.set_timestamp(4000000);
  EXPECT_TRUE(segment_.AddGenericFrame(&frame));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("fixed_size_cluster_timecode.webm"),
                           filename_));
}

TEST_F(MuxerTest, DocTypeWebm) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  Track* const vid_track = segment_.GetTrackByNumber(kVideoTrackNumber);
  vid_track->set_codec_id(kVP9CodecId);
  AddDummyFrameAndFinalize(kVideoTrackNumber);
  EXPECT_TRUE(CompareFiles(GetTestFilePath("webm_doctype.webm"), filename_));
}

TEST_F(MuxerTest, DocTypeMatroska) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  Track* const vid_track = segment_.GetTrackByNumber(kVideoTrackNumber);
  vid_track->set_codec_id("V_SOMETHING_NOT_IN_WEBM");
  AddDummyFrameAndFinalize(kVideoTrackNumber);
  EXPECT_TRUE(CompareFiles(GetTestFilePath("matroska_doctype.mkv"), filename_));
}

TEST_F(MuxerTest, Colour) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  mkvmuxer::PrimaryChromaticity muxer_pc(.1, .2);
  mkvmuxer::MasteringMetadata muxer_mm;
  muxer_mm.set_luminance_min(30.0);
  muxer_mm.set_luminance_max(40.0);
  ASSERT_TRUE(
      muxer_mm.SetChromaticity(&muxer_pc, &muxer_pc, &muxer_pc, &muxer_pc));

  mkvmuxer::Colour muxer_colour;
  muxer_colour.set_matrix_coefficients(mkvmuxer::Colour::kGbr);
  muxer_colour.set_bits_per_channel(1);
  muxer_colour.set_chroma_subsampling_horz(2);
  muxer_colour.set_chroma_subsampling_vert(3);
  muxer_colour.set_cb_subsampling_horz(4);
  muxer_colour.set_cb_subsampling_vert(5);
  muxer_colour.set_chroma_siting_horz(mkvmuxer::Colour::kLeftCollocated);
  muxer_colour.set_chroma_siting_vert(mkvmuxer::Colour::kTopCollocated);
  muxer_colour.set_range(mkvmuxer::Colour::kFullRange);
  muxer_colour.set_transfer_characteristics(mkvmuxer::Colour::kLog);
  muxer_colour.set_primaries(mkvmuxer::Colour::kSmpteSt4281P);
  muxer_colour.set_max_cll(11);
  muxer_colour.set_max_fall(12);
  ASSERT_TRUE(muxer_colour.SetMasteringMetadata(muxer_mm));

  VideoTrack* const video_track =
      dynamic_cast<VideoTrack*>(segment_.GetTrackByNumber(kVideoTrackNumber));
  ASSERT_TRUE(video_track != nullptr);
  ASSERT_TRUE(video_track->SetColour(muxer_colour));
  ASSERT_NO_FATAL_FAILURE(AddDummyFrameAndFinalize(kVideoTrackNumber));

  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(filename_, &parser));

  const mkvparser::VideoTrack* const parser_track =
      static_cast<const mkvparser::VideoTrack*>(
          parser.segment->GetTracks()->GetTrackByIndex(0));
  const mkvparser::Colour* parser_colour = parser_track->GetColour();
  ASSERT_TRUE(parser_colour != nullptr);
  EXPECT_EQ(static_cast<long long>(muxer_colour.matrix_coefficients()),
            parser_colour->matrix_coefficients);
  EXPECT_EQ(static_cast<long long>(muxer_colour.bits_per_channel()),
            parser_colour->bits_per_channel);
  EXPECT_EQ(static_cast<long long>(muxer_colour.chroma_subsampling_horz()),
            parser_colour->chroma_subsampling_horz);
  EXPECT_EQ(static_cast<long long>(muxer_colour.chroma_subsampling_vert()),
            parser_colour->chroma_subsampling_vert);
  EXPECT_EQ(static_cast<long long>(muxer_colour.cb_subsampling_horz()),
            parser_colour->cb_subsampling_horz);
  EXPECT_EQ(static_cast<long long>(muxer_colour.cb_subsampling_vert()),
            parser_colour->cb_subsampling_vert);
  EXPECT_EQ(static_cast<long long>(muxer_colour.chroma_siting_horz()),
            parser_colour->chroma_siting_horz);
  EXPECT_EQ(static_cast<long long>(muxer_colour.chroma_siting_vert()),
            parser_colour->chroma_siting_vert);
  EXPECT_EQ(static_cast<long long>(muxer_colour.range()), parser_colour->range);
  EXPECT_EQ(static_cast<long long>(muxer_colour.transfer_characteristics()),
            parser_colour->transfer_characteristics);
  EXPECT_EQ(static_cast<long long>(muxer_colour.primaries()),
            parser_colour->primaries);
  EXPECT_EQ(static_cast<long long>(muxer_colour.max_cll()),
            parser_colour->max_cll);
  EXPECT_EQ(static_cast<long long>(muxer_colour.max_fall()),
            parser_colour->max_fall);

  const mkvparser::MasteringMetadata* const parser_mm =
      parser_colour->mastering_metadata;
  ASSERT_TRUE(parser_mm != nullptr);
  EXPECT_FLOAT_EQ(muxer_mm.luminance_min(), parser_mm->luminance_min);
  EXPECT_FLOAT_EQ(muxer_mm.luminance_max(), parser_mm->luminance_max);
  EXPECT_FLOAT_EQ(muxer_mm.r()->x(), parser_mm->r->x);
  EXPECT_FLOAT_EQ(muxer_mm.r()->y(), parser_mm->r->y);
  EXPECT_FLOAT_EQ(muxer_mm.g()->x(), parser_mm->g->x);
  EXPECT_FLOAT_EQ(muxer_mm.g()->y(), parser_mm->g->y);
  EXPECT_FLOAT_EQ(muxer_mm.b()->x(), parser_mm->b->x);
  EXPECT_FLOAT_EQ(muxer_mm.b()->y(), parser_mm->b->y);
  EXPECT_FLOAT_EQ(muxer_mm.white_point()->x(), parser_mm->white_point->x);
  EXPECT_FLOAT_EQ(muxer_mm.white_point()->y(), parser_mm->white_point->y);
  EXPECT_TRUE(CompareFiles(GetTestFilePath("colour.webm"), filename_));
}

TEST_F(MuxerTest, ColourPartial) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  mkvmuxer::Colour muxer_colour;
  muxer_colour.set_matrix_coefficients(
      mkvmuxer::Colour::kBt2020NonConstantLuminance);

  VideoTrack* const video_track =
      dynamic_cast<VideoTrack*>(segment_.GetTrackByNumber(kVideoTrackNumber));
  ASSERT_TRUE(video_track != nullptr);
  ASSERT_TRUE(video_track->SetColour(muxer_colour));
  ASSERT_NO_FATAL_FAILURE(AddDummyFrameAndFinalize(kVideoTrackNumber));

  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(filename_, &parser));

  const mkvparser::VideoTrack* const parser_track =
      static_cast<const mkvparser::VideoTrack*>(
          parser.segment->GetTracks()->GetTrackByIndex(0));
  const mkvparser::Colour* parser_colour = parser_track->GetColour();
  EXPECT_EQ(static_cast<long long>(muxer_colour.matrix_coefficients()),
            parser_colour->matrix_coefficients);
}

TEST_F(MuxerTest, Projection) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  mkvmuxer::Projection muxer_proj;
  muxer_proj.set_type(mkvmuxer::Projection::kRectangular);
  muxer_proj.set_pose_yaw(1);
  muxer_proj.set_pose_pitch(2);
  muxer_proj.set_pose_roll(3);
  const uint8_t muxer_proj_private[1] = {4};
  const uint64_t muxer_proj_private_length = 1;
  ASSERT_TRUE(muxer_proj.SetProjectionPrivate(&muxer_proj_private[0],
                                              muxer_proj_private_length));

  VideoTrack* const video_track =
      static_cast<VideoTrack*>(segment_.GetTrackByNumber(kVideoTrackNumber));
  ASSERT_TRUE(video_track != nullptr);
  ASSERT_TRUE(video_track->SetProjection(muxer_proj));
  ASSERT_NO_FATAL_FAILURE(AddDummyFrameAndFinalize(kVideoTrackNumber));

  MkvParser parser;
  ASSERT_TRUE(ParseMkvFileReleaseParser(filename_, &parser));

  const mkvparser::VideoTrack* const parser_track =
      static_cast<const mkvparser::VideoTrack*>(
          parser.segment->GetTracks()->GetTrackByIndex(0));

  const mkvparser::Projection* const parser_proj =
      parser_track->GetProjection();
  ASSERT_TRUE(parser_proj != nullptr);
  EXPECT_FLOAT_EQ(muxer_proj.pose_yaw(), parser_proj->pose_yaw);
  EXPECT_FLOAT_EQ(muxer_proj.pose_pitch(), parser_proj->pose_pitch);
  EXPECT_FLOAT_EQ(muxer_proj.pose_roll(), parser_proj->pose_roll);
  ASSERT_TRUE(parser_proj->private_data != nullptr);
  EXPECT_EQ(static_cast<size_t>(muxer_proj.private_data_length()),
            parser_proj->private_data_length);

  EXPECT_EQ(muxer_proj.private_data()[0], parser_proj->private_data[0]);
  typedef mkvparser::Projection::ProjectionType ParserProjType;
  EXPECT_EQ(static_cast<ParserProjType>(muxer_proj.type()), parser_proj->type);
  EXPECT_TRUE(CompareFiles(GetTestFilePath("projection.webm"), filename_));
}

TEST_F(MuxerTest, EstimateDuration) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  segment_.set_estimate_file_duration(true);
  AddVideoTrack();
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                4000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                6000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                8000000, false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                9000000, false));
  segment_.Finalize();

  CloseWriter();

  EXPECT_TRUE(
      CompareFiles(GetTestFilePath("estimate_duration.webm"), filename_));
}

TEST_F(MuxerTest, SetPixelWidthPixelHeight) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  VideoTrack* const video_track =
      static_cast<VideoTrack*>(segment_.GetTrackByNumber(kVideoTrackNumber));
  ASSERT_TRUE(video_track != nullptr);
  video_track->set_pixel_width(500);
  video_track->set_pixel_height(650);

  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));
  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber,
                                2000000, false));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("set_pixelwidth_pixelheight.webm"),
                           filename_));
}

TEST_F(MuxerTest, LongTagString) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();
  Tag* const tag = segment_.AddTag();
  // 160 needs two bytes when varint encoded.
  const std::string dummy_string(160, '0');
  tag->add_simple_tag("long_tag", dummy_string.c_str());

  EXPECT_TRUE(segment_.AddFrame(dummy_data_, kFrameLength, kVideoTrackNumber, 0,
                                false));

  segment_.Finalize();
  CloseWriter();

  EXPECT_TRUE(CompareFiles(GetTestFilePath("long_tag_string.webm"), filename_));
}

}  // namespace test
