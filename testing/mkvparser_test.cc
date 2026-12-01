// Copyright (c) 2016 The WebM project authors. All Rights Reserved.
//
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file in the root of the source
// tree. An additional intellectual property rights grant can be found
// in the file PATENTS.  All contributing project authors may
// be found in the AUTHORS file in the root of the source tree.
#include "mkvparser/mkvparser.h"

#include <array>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "common/file_util.h"
#include "common/hdr_util.h"
#include "common/webmids.h"
#include "mkvparser/mkvreader.h"
#include "testing/test_util.h"

using mkvparser::AudioTrack;
using mkvparser::Block;
using mkvparser::BlockEntry;
using mkvparser::BlockGroup;
using mkvparser::Cluster;
using mkvparser::CuePoint;
using mkvparser::Cues;
using mkvparser::MkvReader;
using mkvparser::Segment;
using mkvparser::SegmentInfo;
using mkvparser::Track;
using mkvparser::Tracks;
using mkvparser::VideoTrack;

namespace test {

// Base class containing boiler plate stuff.
class ParserTest : public testing::Test {
 public:
  ParserTest() : is_reader_open_(false), segment_(NULL) {
    memset(dummy_data_, -1, kFrameLength);
    memset(gold_frame_, 0, kFrameLength);
  }

  virtual ~ParserTest() {
    CloseReader();
    if (segment_ != NULL) {
      delete segment_;
      segment_ = NULL;
    }
  }

  void CloseReader() {
    if (is_reader_open_) {
      reader_.Close();
    }
    is_reader_open_ = false;
  }

  bool CreateAndLoadSegment(const std::string& filename,
                            int expected_doc_type_ver) {
    filename_ = GetTestFilePath(filename);
    if (reader_.Open(filename_.c_str())) {
      return false;
    }
    is_reader_open_ = true;
    pos_ = 0;
    mkvparser::EBMLHeader ebml_header;
    ebml_header.Parse(&reader_, pos_);
    EXPECT_EQ(1, ebml_header.m_version);
    EXPECT_EQ(1, ebml_header.m_readVersion);
    EXPECT_STREQ("webm", ebml_header.m_docType);
    EXPECT_EQ(expected_doc_type_ver, ebml_header.m_docTypeVersion);
    EXPECT_EQ(2, ebml_header.m_docTypeReadVersion);

    if (mkvparser::Segment::CreateInstance(&reader_, pos_, segment_)) {
      return false;
    }
    return !HasFailure() && segment_->Load() >= 0;
  }

  bool CreateAndLoadSegment(const std::string& filename) {
    return CreateAndLoadSegment(filename, 4);
  }

  void CreateSegmentNoHeaderChecks(const std::string& filename) {
    filename_ = GetTestFilePath(filename);
    ASSERT_NE(0u, filename_.length());
    ASSERT_EQ(0, reader_.Open(filename_.c_str()));
    mkvparser::EBMLHeader ebml_header;
    ASSERT_EQ(0, ebml_header.Parse(&reader_, pos_));
    ASSERT_EQ(0, mkvparser::Segment::CreateInstance(&reader_, pos_, segment_));
  }

  void CompareBlockContents(const Cluster* const cluster,
                            const Block* const block, std::uint64_t timestamp,
                            int track_number, bool is_key, int frame_count) {
    ASSERT_TRUE(block != NULL);
    EXPECT_EQ(track_number, block->GetTrackNumber());
    EXPECT_EQ(static_cast<long long>(timestamp), block->GetTime(cluster));
    EXPECT_EQ(is_key, block->IsKey());
    EXPECT_EQ(frame_count, block->GetFrameCount());
    const Block::Frame& frame = block->GetFrame(0);
    EXPECT_EQ(kFrameLength, frame.len);
    std::memset(dummy_data_, -1, kFrameLength);
    frame.Read(&reader_, dummy_data_);
    EXPECT_EQ(0, std::memcmp(gold_frame_, dummy_data_, kFrameLength));
  }

  void CompareCuePointContents(const Track* const track,
                               const CuePoint* const cue_point,
                               std::uint64_t timestamp, int track_number,
                               std::uint64_t pos) {
    ASSERT_TRUE(cue_point != NULL);
    EXPECT_EQ(static_cast<long long>(timestamp), cue_point->GetTime(segment_));
    const CuePoint::TrackPosition* const track_position =
        cue_point->Find(track);
    EXPECT_EQ(track_number, track_position->m_track);
    EXPECT_EQ(static_cast<long long>(pos), track_position->m_pos);
  }

 protected:
  MkvReader reader_;
  bool is_reader_open_;
  Segment* segment_;
  std::string filename_;
  long long pos_;
  std::uint8_t dummy_data_[kFrameLength];
  std::uint8_t gold_frame_[kFrameLength];
};

TEST_F(ParserTest, SegmentInfo) {
  ASSERT_TRUE(CreateAndLoadSegment("segment_info.webm"));
  const SegmentInfo* const info = segment_->GetInfo();
  EXPECT_EQ(kTimeCodeScale, info->GetTimeCodeScale());
  EXPECT_STREQ(kAppString, info->GetMuxingAppAsUTF8());
  EXPECT_STREQ(kAppString, info->GetWritingAppAsUTF8());
}

TEST_F(ParserTest, TrackEntries) {
  ASSERT_TRUE(CreateAndLoadSegment("tracks.webm"));
  const Tracks* const tracks = segment_->GetTracks();
  const unsigned int kTracksCount = 2;
  EXPECT_EQ(kTracksCount, tracks->GetTracksCount());
  for (int i = 0; i < 2; ++i) {
    const Track* const track = tracks->GetTrackByIndex(i);
    ASSERT_TRUE(track != NULL);
    EXPECT_STREQ(kTrackName, track->GetNameAsUTF8());
    if (track->GetType() == Track::kVideo) {
      const VideoTrack* const video_track =
          dynamic_cast<const VideoTrack*>(track);
      EXPECT_EQ(kWidth, static_cast<int>(video_track->GetWidth()));
      EXPECT_EQ(kHeight, static_cast<int>(video_track->GetHeight()));
      EXPECT_STREQ(kVP8CodecId, video_track->GetCodecId());
      EXPECT_DOUBLE_EQ(kVideoFrameRate, video_track->GetFrameRate());
      const unsigned int kTrackUid = 1;
      EXPECT_EQ(kTrackUid, video_track->GetUid());
    } else if (track->GetType() == Track::kAudio) {
      const AudioTrack* const audio_track =
          dynamic_cast<const AudioTrack*>(track);
      EXPECT_EQ(kSampleRate, audio_track->GetSamplingRate());
      EXPECT_EQ(kChannels, audio_track->GetChannels());
      EXPECT_EQ(kBitDepth, audio_track->GetBitDepth());
      EXPECT_STREQ(kVorbisCodecId, audio_track->GetCodecId());
      const unsigned int kTrackUid = 2;
      EXPECT_EQ(kTrackUid, audio_track->GetUid());
    }
  }
}

TEST_F(ParserTest, SimpleBlock) {
  ASSERT_TRUE(CreateAndLoadSegment("simple_block.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  // Get the cluster
  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  // Get the first block
  const BlockEntry* block_entry;
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  CompareBlockContents(cluster, block_entry->GetBlock(), 0, kVideoTrackNumber,
                       false, 1);

  // Get the second block
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  CompareBlockContents(cluster, block_entry->GetBlock(), 2000000,
                       kVideoTrackNumber, false, 1);

  // End of Stream
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  ASSERT_EQ(NULL, block_entry);
  cluster = segment_->GetNext(cluster);
  EXPECT_TRUE(cluster->EOS());
}

TEST_F(ParserTest, MultipleClusters) {
  ASSERT_TRUE(CreateAndLoadSegment("force_new_cluster.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  // Get the first cluster
  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  // Get the first block
  const BlockEntry* block_entry;
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  CompareBlockContents(cluster, block_entry->GetBlock(), 0, kVideoTrackNumber,
                       false, 1);

  // Get the second cluster
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  EXPECT_EQ(NULL, block_entry);
  cluster = segment_->GetNext(cluster);
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  // Get the second block
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  CompareBlockContents(cluster, block_entry->GetBlock(), 2000000,
                       kVideoTrackNumber, false, 1);

  // Get the third block
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  CompareBlockContents(cluster, block_entry->GetBlock(), 4000000,
                       kVideoTrackNumber, false, 1);

  // Get the third cluster
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  EXPECT_EQ(NULL, block_entry);
  cluster = segment_->GetNext(cluster);
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  // Get the fourth block
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  CompareBlockContents(cluster, block_entry->GetBlock(), 6000000,
                       kVideoTrackNumber, false, 1);

  // End of Stream
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  EXPECT_EQ(NULL, block_entry);
  cluster = segment_->GetNext(cluster);
  EXPECT_TRUE(cluster->EOS());
}

TEST_F(ParserTest, BlockGroup) {
  ASSERT_TRUE(CreateAndLoadSegment("metadata_block.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  // Get the cluster
  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  // Get the first block
  const BlockEntry* block_entry;
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  EXPECT_EQ(BlockEntry::Kind::kBlockGroup, block_entry->GetKind());
  const BlockGroup* block_group = static_cast<const BlockGroup*>(block_entry);
  EXPECT_EQ(2, block_group->GetDurationTimeCode());
  CompareBlockContents(cluster, block_group->GetBlock(), 0,
                       kMetadataTrackNumber, true, 1);

  // Get the second block
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());
  EXPECT_EQ(BlockEntry::Kind::kBlockGroup, block_entry->GetKind());
  block_group = static_cast<const BlockGroup*>(block_entry);
  EXPECT_EQ(6, block_group->GetDurationTimeCode());
  CompareBlockContents(cluster, block_group->GetBlock(), 2000000,
                       kMetadataTrackNumber, true, 1);

  // End of Stream
  EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  EXPECT_EQ(NULL, block_entry);
  cluster = segment_->GetNext(cluster);
  EXPECT_TRUE(cluster->EOS());
}

TEST_F(ParserTest, BlockAdditions) {
  ASSERT_TRUE(CreateAndLoadSegment("block_with_additional.webm"));

  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  const BlockEntry* block_entry;
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(block_entry != NULL);
    EXPECT_FALSE(block_entry->EOS());
    EXPECT_EQ(BlockEntry::Kind::kBlockGroup, block_entry->GetKind());
    const Block* const block = block_entry->GetBlock();
    ASSERT_TRUE(block != NULL);
    ASSERT_EQ(1, block->GetAdditionCount());
    const Block::Addition* const addition = block->GetAddition(0);
    ASSERT_TRUE(addition != NULL);
    EXPECT_EQ(1, addition->id);
    ASSERT_EQ(kFrameLength, addition->len);
    EXPECT_EQ(0, std::memcmp(gold_frame_, addition->data, kFrameLength));
    // Out of range indices are rejected.
    EXPECT_TRUE(block->GetAddition(-1) == NULL);
    EXPECT_TRUE(block->GetAddition(1) == NULL);
    EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  }
  EXPECT_TRUE(block_entry == NULL);
}

TEST_F(ParserTest, BlockWithoutAdditions) {
  ASSERT_TRUE(CreateAndLoadSegment("metadata_block.webm"));

  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  const BlockEntry* block_entry;
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  const Block* const block = block_entry->GetBlock();
  ASSERT_TRUE(block != NULL);
  EXPECT_EQ(0, block->GetAdditionCount());
  EXPECT_TRUE(block->GetAddition(0) == NULL);
}

// In-memory IMkvReader for feeding hand-built elements to the parser.
class BufferReader : public mkvparser::IMkvReader {
 public:
  explicit BufferReader(const std::vector<unsigned char>& data) : data_(data) {}

  int Read(long long pos, long len, unsigned char* buf) override {
    if (pos < 0 || len < 0 ||
        pos + len > static_cast<long long>(data_.size())) {
      return -1;
    }
    if (len > 0)
      std::memcpy(buf, &data_[static_cast<size_t>(pos)], len);
    return 0;
  }

  int Length(long long* total, long long* available) override {
    if (total != NULL)
      *total = static_cast<long long>(data_.size());
    if (available != NULL)
      *available = static_cast<long long>(data_.size());
    return 0;
  }

 private:
  const std::vector<unsigned char> data_;
};

// Encodes an element with a one-byte ID and a one-byte size.
std::vector<unsigned char> Element(unsigned char id,
                                   const std::vector<unsigned char>& payload) {
  std::vector<unsigned char> element;
  element.push_back(id);
  element.push_back(static_cast<unsigned char>(0x80 | payload.size()));
  element.insert(element.end(), payload.begin(), payload.end());
  return element;
}

std::vector<unsigned char> Concat(
    const std::vector<std::vector<unsigned char> >& elements) {
  std::vector<unsigned char> out;
  for (size_t i = 0; i < elements.size(); ++i)
    out.insert(out.end(), elements[i].begin(), elements[i].end());
  return out;
}

const unsigned char kBlockMore = 0xA6;
const unsigned char kBlockAddID = 0xEE;
const unsigned char kBlockAdditional = 0xA5;

long ParseAdditions(const std::vector<unsigned char>& data, Block* block) {
  BufferReader reader(data);
  return block->ParseAdditions(&reader, 0, data.size());
}

TEST(BlockAdditionsTest, ParsesMultipleBlockMore) {
  const std::vector<unsigned char> data = Concat({
      Element(kBlockMore, Concat({Element(kBlockAddID, {4}),
                                  Element(kBlockAdditional, {1, 2, 3})})),
      // BlockAddID 128 must not be sign-extended.
      Element(kBlockMore, Concat({Element(kBlockAddID, {0x80}),
                                  Element(kBlockAdditional, {9})})),
      // BlockAddID omitted: defaults to 1.
      Element(kBlockMore, Element(kBlockAdditional, {7, 8})),
  });
  Block block(0, 0, 0);
  ASSERT_EQ(0, ParseAdditions(data, &block));
  ASSERT_EQ(3, block.GetAdditionCount());

  const Block::Addition* addition = block.GetAddition(0);
  ASSERT_TRUE(addition != NULL);
  EXPECT_EQ(4, addition->id);
  ASSERT_EQ(3, addition->len);
  EXPECT_EQ(0, std::memcmp("\x01\x02\x03", addition->data, 3));

  addition = block.GetAddition(1);
  ASSERT_TRUE(addition != NULL);
  EXPECT_EQ(128, addition->id);
  ASSERT_EQ(1, addition->len);
  EXPECT_EQ(9, addition->data[0]);

  addition = block.GetAddition(2);
  ASSERT_TRUE(addition != NULL);
  EXPECT_EQ(1, addition->id);
  ASSERT_EQ(2, addition->len);
  EXPECT_EQ(0, std::memcmp("\x07\x08", addition->data, 2));
}

TEST(BlockAdditionsTest, InvalidArguments) {
  const std::vector<unsigned char> data =
      Element(kBlockMore, Element(kBlockAdditional, {1}));
  BufferReader reader(data);
  Block block(0, 0, 0);
  EXPECT_EQ(mkvparser::E_PARSE_FAILED, block.ParseAdditions(NULL, 0, 1));
  EXPECT_EQ(mkvparser::E_PARSE_FAILED, block.ParseAdditions(&reader, -1, 1));
  EXPECT_EQ(mkvparser::E_PARSE_FAILED, block.ParseAdditions(&reader, 0, -1));
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            block.ParseAdditions(&reader, LLONG_MAX, 1));
  EXPECT_EQ(0, block.ParseAdditions(&reader, 0, 0));
  EXPECT_EQ(0, block.GetAdditionCount());

  // A second successful parse is rejected rather than leaking the first.
  ASSERT_EQ(0, block.ParseAdditions(&reader, 0, data.size()));
  EXPECT_EQ(1, block.GetAdditionCount());
  EXPECT_EQ(mkvparser::E_PARSE_FAILED,
            block.ParseAdditions(&reader, 0, data.size()));
  EXPECT_EQ(1, block.GetAdditionCount());
}

TEST(BlockAdditionsTest, MalformedBlockMore) {
  const std::vector<std::vector<unsigned char> > malformed = {
      // BlockAddID 0 is not allowed.
      Element(kBlockMore, Concat({Element(kBlockAddID, {0}),
                                  Element(kBlockAdditional, {1})})),
      // Duplicate BlockAddID.
      Element(kBlockMore,
              Concat({Element(kBlockAddID, {4}), Element(kBlockAddID, {4}),
                      Element(kBlockAdditional, {1})})),
      // Missing BlockAdditional.
      Element(kBlockMore, Element(kBlockAddID, {4})),
      // Empty BlockAdditional.
      Element(kBlockMore, Element(kBlockAdditional, {})),
      // Duplicate BlockAdditional.
      Element(kBlockMore, Concat({Element(kBlockAdditional, {1}),
                                  Element(kBlockAdditional, {2})})),
      // Child header truncated at the end of BlockMore.
      Element(kBlockMore,
              Concat({Element(kBlockAdditional, {1}), {kBlockAddID}})),
      // Child payload runs past the end of BlockMore.
      Element(kBlockMore, {kBlockAdditional, 0x85, 1}),
      // BlockMore runs past the end of BlockAdditions.
      {kBlockMore, 0x85, kBlockAdditional, 0x81, 1},
  };
  for (size_t i = 0; i < malformed.size(); ++i) {
    // Prefix a valid BlockMore so that a payload is already allocated when
    // the malformed one fails; the destructor must still release it.
    const std::vector<unsigned char> data = Concat(
        {Element(kBlockMore, Element(kBlockAdditional, {1})), malformed[i]});
    Block block(0, 0, 0);
    EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID, ParseAdditions(data, &block))
        << "case " << i;
  }
}

TEST_F(ParserTest, Cues) {
  ASSERT_TRUE(CreateAndLoadSegment("output_cues.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  const Track* const track = segment_->GetTracks()->GetTrackByIndex(0);
  const Cues* const cues = segment_->GetCues();
  ASSERT_TRUE(cues != NULL);
  while (!cues->DoneParsing()) {
    cues->LoadCuePoint();
  }
  EXPECT_EQ(3, cues->GetCount());

  // Get first Cue Point
  const CuePoint* cue_point = cues->GetFirst();
  CompareCuePointContents(track, cue_point, 0, kVideoTrackNumber, 206);

  // Get second Cue Point
  cue_point = cues->GetNext(cue_point);
  CompareCuePointContents(track, cue_point, 6000000, kVideoTrackNumber, 269);

  // Get third (also last) Cue Point
  cue_point = cues->GetNext(cue_point);
  const CuePoint* last_cue_point = cues->GetLast();
  EXPECT_TRUE(cue_point == last_cue_point);
  CompareCuePointContents(track, cue_point, 4000000, kVideoTrackNumber, 269);

  EXPECT_TRUE(ValidateCues(segment_, &reader_));
}

TEST_F(ParserTest, CuesBeforeClusters) {
  ASSERT_TRUE(CreateAndLoadSegment("cues_before_clusters.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  const Track* const track = segment_->GetTracks()->GetTrackByIndex(0);
  const Cues* const cues = segment_->GetCues();
  ASSERT_TRUE(cues != NULL);
  while (!cues->DoneParsing()) {
    cues->LoadCuePoint();
  }
  EXPECT_EQ(2, cues->GetCount());

  // Get first Cue Point
  const CuePoint* cue_point = cues->GetFirst();
  CompareCuePointContents(track, cue_point, 0, kVideoTrackNumber, 238);

  // Get second (also last) Cue Point
  cue_point = cues->GetNext(cue_point);
  const CuePoint* last_cue_point = cues->GetLast();
  EXPECT_TRUE(cue_point == last_cue_point);
  CompareCuePointContents(track, cue_point, 6000000, kVideoTrackNumber, 301);

  EXPECT_TRUE(ValidateCues(segment_, &reader_));
}

TEST_F(ParserTest, CuesTrackNumber) {
  ASSERT_TRUE(CreateAndLoadSegment("set_cues_track_number.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  const Track* const track = segment_->GetTracks()->GetTrackByIndex(0);
  const Cues* const cues = segment_->GetCues();
  ASSERT_TRUE(cues != NULL);
  while (!cues->DoneParsing()) {
    cues->LoadCuePoint();
  }
  EXPECT_EQ(2, cues->GetCount());

  // Get first Cue Point
  const CuePoint* cue_point = cues->GetFirst();
  CompareCuePointContents(track, cue_point, 0, 10, 206);

  // Get second (also last) Cue Point
  cue_point = cues->GetNext(cue_point);
  const CuePoint* last_cue_point = cues->GetLast();
  EXPECT_TRUE(cue_point == last_cue_point);
  CompareCuePointContents(track, cue_point, 6000000, 10, 269);

  EXPECT_TRUE(ValidateCues(segment_, &reader_));
}

TEST_F(ParserTest, Opus) {
  ASSERT_TRUE(CreateAndLoadSegment("bbb_480p_vp9_opus_1second.webm", 4));
  const unsigned int kTracksCount = 2;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  // --------------------------------------------------------------------------
  // Track Header validation.
  const Tracks* const tracks = segment_->GetTracks();
  EXPECT_EQ(kTracksCount, tracks->GetTracksCount());
  for (int i = 0; i < 2; ++i) {
    const Track* const track = tracks->GetTrackByIndex(i);
    ASSERT_TRUE(track != NULL);

    EXPECT_EQ(NULL, track->GetNameAsUTF8());
    EXPECT_STREQ("und", track->GetLanguage());
    EXPECT_EQ(i + 1, track->GetNumber());
    EXPECT_FALSE(track->GetLacing());

    if (track->GetType() == Track::kVideo) {
      const VideoTrack* const video_track =
          dynamic_cast<const VideoTrack*>(track);
      EXPECT_EQ(854, static_cast<int>(video_track->GetWidth()));
      EXPECT_EQ(480, static_cast<int>(video_track->GetHeight()));
      EXPECT_STREQ(kVP9CodecId, video_track->GetCodecId());
      EXPECT_DOUBLE_EQ(0., video_track->GetFrameRate());
      EXPECT_EQ(41666666,
                static_cast<int>(video_track->GetDefaultDuration()));  // 24.000
      const unsigned int kVideoUid = kVideoTrackNumber;
      EXPECT_EQ(kVideoUid, video_track->GetUid());
      const unsigned int kCodecDelay = 0;
      EXPECT_EQ(kCodecDelay, video_track->GetCodecDelay());
      const unsigned int kSeekPreRoll = 0;
      EXPECT_EQ(kSeekPreRoll, video_track->GetSeekPreRoll());

      size_t video_codec_private_size;
      EXPECT_EQ(NULL, video_track->GetCodecPrivate(video_codec_private_size));
      const unsigned int kPrivateSize = 0;
      EXPECT_EQ(kPrivateSize, video_codec_private_size);
    } else if (track->GetType() == Track::kAudio) {
      const AudioTrack* const audio_track =
          dynamic_cast<const AudioTrack*>(track);
      EXPECT_EQ(48000, audio_track->GetSamplingRate());
      EXPECT_EQ(6, audio_track->GetChannels());
      EXPECT_EQ(32, audio_track->GetBitDepth());
      EXPECT_STREQ(kOpusCodecId, audio_track->GetCodecId());
      EXPECT_EQ(kAudioTrackNumber, static_cast<int>(audio_track->GetUid()));
      const unsigned int kDefaultDuration = 0;
      EXPECT_EQ(kDefaultDuration, audio_track->GetDefaultDuration());
      EXPECT_EQ(kOpusCodecDelay, audio_track->GetCodecDelay());
      EXPECT_EQ(kOpusSeekPreroll, audio_track->GetSeekPreRoll());

      size_t audio_codec_private_size;
      EXPECT_TRUE(audio_track->GetCodecPrivate(audio_codec_private_size) !=
                  NULL);
      EXPECT_GE(audio_codec_private_size, kOpusPrivateDataSizeMinimum);
    }
  }

  // --------------------------------------------------------------------------
  // Parse the file to do block-level validation.
  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());

  for (; cluster != NULL && !cluster->EOS();
       cluster = segment_->GetNext(cluster)) {
    // Get the first block
    const BlockEntry* block_entry;
    EXPECT_EQ(0, cluster->GetFirst(block_entry));
    ASSERT_TRUE(block_entry != NULL);
    EXPECT_FALSE(block_entry->EOS());

    while (block_entry != NULL && !block_entry->EOS()) {
      const Block* const block = block_entry->GetBlock();
      ASSERT_TRUE(block != NULL);
      EXPECT_FALSE(block->IsInvisible());
      EXPECT_EQ(Block::kLacingNone, block->GetLacing());

      const std::uint32_t track_number =
          static_cast<std::uint32_t>(block->GetTrackNumber());
      const Track* const track = tracks->GetTrackByNumber(track_number);
      ASSERT_TRUE(track != NULL);
      EXPECT_EQ(track->GetNumber(), block->GetTrackNumber());
      const unsigned int kContentEncodingCount = 0;
      EXPECT_EQ(kContentEncodingCount,
                track->GetContentEncodingCount());  // no encryption

      const std::int64_t track_type = track->GetType();
      EXPECT_TRUE(track_type == Track::kVideo || track_type == Track::kAudio);
      if (track_type == Track::kVideo) {
        EXPECT_EQ(BlockEntry::kBlockSimple, block_entry->GetKind());
        EXPECT_EQ(0, block->GetDiscardPadding());
      } else {
        EXPECT_TRUE(block->IsKey());
        const std::int64_t kLastAudioTimecode = 1001;
        const std::int64_t timecode = block->GetTimeCode(cluster);
        // Only the final Opus block should have discard padding.
        if (timecode == kLastAudioTimecode) {
          EXPECT_EQ(BlockEntry::kBlockGroup, block_entry->GetKind());
          EXPECT_EQ(13500000, block->GetDiscardPadding());
        } else {
          EXPECT_EQ(BlockEntry::kBlockSimple, block_entry->GetKind());
          EXPECT_EQ(0, block->GetDiscardPadding());
        }
      }

      const int frame_count = block->GetFrameCount();
      const Block::Frame& frame = block->GetFrame(0);
      EXPECT_EQ(1, frame_count);
      EXPECT_GT(frame.len, 0);

      EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
    }
  }

  ASSERT_TRUE(cluster != NULL);
  EXPECT_TRUE(cluster->EOS());
}

TEST_F(ParserTest, DiscardPadding) {
  // Test an artificial file with some extreme DiscardPadding values.
  const std::string file = "discard_padding.webm";
  ASSERT_TRUE(CreateAndLoadSegment(file, 4));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  // --------------------------------------------------------------------------
  // Track Header validation.
  const Tracks* const tracks = segment_->GetTracks();
  EXPECT_EQ(kTracksCount, tracks->GetTracksCount());
  const Track* const track = tracks->GetTrackByIndex(0);
  ASSERT_TRUE(track != NULL);

  EXPECT_STREQ(NULL, track->GetNameAsUTF8());
  EXPECT_EQ(NULL, track->GetLanguage());
  EXPECT_EQ(kAudioTrackNumber, track->GetNumber());
  EXPECT_TRUE(track->GetLacing());

  EXPECT_EQ(Track::kAudio, track->GetType());
  const AudioTrack* const audio_track = dynamic_cast<const AudioTrack*>(track);
  EXPECT_EQ(30, audio_track->GetSamplingRate());
  EXPECT_EQ(2, audio_track->GetChannels());
  EXPECT_STREQ(kOpusCodecId, audio_track->GetCodecId());
  EXPECT_EQ(kAudioTrackNumber, static_cast<int>(audio_track->GetUid()));
  const unsigned int kDefaultDuration = 0;
  EXPECT_EQ(kDefaultDuration, audio_track->GetDefaultDuration());
  const unsigned int kCodecDelay = 0;
  EXPECT_EQ(kCodecDelay, audio_track->GetCodecDelay());
  const unsigned int kSeekPreRoll = 0;
  EXPECT_EQ(kSeekPreRoll, audio_track->GetSeekPreRoll());

  size_t audio_codec_private_size;
  EXPECT_EQ(NULL, audio_track->GetCodecPrivate(audio_codec_private_size));
  const unsigned int kPrivateSize = 0;
  EXPECT_EQ(kPrivateSize, audio_codec_private_size);

  // --------------------------------------------------------------------------
  // Parse the file to do block-level validation.
  const Cluster* cluster = segment_->GetFirst();
  ASSERT_TRUE(cluster != NULL);
  EXPECT_FALSE(cluster->EOS());
  const unsigned int kSegmentCount = 1;
  EXPECT_EQ(kSegmentCount, segment_->GetCount());

  // Get the first block
  const BlockEntry* block_entry;
  EXPECT_EQ(0, cluster->GetFirst(block_entry));
  ASSERT_TRUE(block_entry != NULL);
  EXPECT_FALSE(block_entry->EOS());

  const std::array<int, 3> discard_padding = {{12810000, 127, -128}};
  int index = 0;
  while (block_entry != NULL && !block_entry->EOS()) {
    const Block* const block = block_entry->GetBlock();
    ASSERT_TRUE(block != NULL);
    EXPECT_FALSE(block->IsInvisible());
    EXPECT_EQ(Block::kLacingNone, block->GetLacing());

    const std::uint32_t track_number =
        static_cast<std::uint32_t>(block->GetTrackNumber());
    const Track* const track = tracks->GetTrackByNumber(track_number);
    ASSERT_TRUE(track != NULL);
    EXPECT_EQ(track->GetNumber(), block->GetTrackNumber());
    const unsigned int kContentEncodingCount = 0;
    EXPECT_EQ(kContentEncodingCount,
              track->GetContentEncodingCount());  // no encryption

    const std::int64_t track_type = track->GetType();
    EXPECT_EQ(Track::kAudio, track_type);
    EXPECT_TRUE(block->IsKey());

    // All blocks have DiscardPadding.
    EXPECT_EQ(BlockEntry::kBlockGroup, block_entry->GetKind());
    ASSERT_LT(index, static_cast<int>(discard_padding.size()));
    EXPECT_EQ(discard_padding[index], block->GetDiscardPadding());
    ++index;

    const int frame_count = block->GetFrameCount();
    const Block::Frame& frame = block->GetFrame(0);
    EXPECT_EQ(1, frame_count);
    EXPECT_GT(frame.len, 0);

    EXPECT_EQ(0, cluster->GetNext(block_entry, block_entry));
  }

  cluster = segment_->GetNext(cluster);
  ASSERT_TRUE(cluster != NULL);
  EXPECT_TRUE(cluster->EOS());
}

TEST_F(ParserTest, StereoModeParsedCorrectly) {
  ASSERT_TRUE(CreateAndLoadSegment("test_stereo_left_right.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());

  const VideoTrack* const video_track = dynamic_cast<const VideoTrack*>(
      segment_->GetTracks()->GetTrackByIndex(0));

  EXPECT_EQ(1, video_track->GetStereoMode());
  EXPECT_EQ(256, video_track->GetWidth());
  EXPECT_EQ(144, video_track->GetHeight());
  EXPECT_EQ(128, video_track->GetDisplayWidth());
  EXPECT_EQ(144, video_track->GetDisplayHeight());
}

TEST_F(ParserTest, CanParseColour) {
  ASSERT_TRUE(CreateAndLoadSegment("colour.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());
  const VideoTrack* const video_track = dynamic_cast<const VideoTrack*>(
      segment_->GetTracks()->GetTrackByIndex(0));

  const mkvparser::Colour* const colour = video_track->GetColour();
  ASSERT_TRUE(colour != nullptr);
  EXPECT_EQ(0u, colour->matrix_coefficients);
  EXPECT_EQ(1u, colour->bits_per_channel);
  EXPECT_EQ(2u, colour->chroma_subsampling_horz);
  EXPECT_EQ(3u, colour->chroma_subsampling_vert);
  EXPECT_EQ(4u, colour->cb_subsampling_horz);
  EXPECT_EQ(5u, colour->cb_subsampling_vert);
  EXPECT_EQ(1u, colour->chroma_siting_horz);
  EXPECT_EQ(1u, colour->chroma_siting_vert);
  EXPECT_EQ(2u, colour->range);
  EXPECT_EQ(9u, colour->transfer_characteristics);
  EXPECT_EQ(10u, colour->primaries);
  EXPECT_EQ(11u, colour->max_cll);
  EXPECT_EQ(12u, colour->max_fall);

  const mkvparser::MasteringMetadata* const mm =
      video_track->GetColour()->mastering_metadata;
  ASSERT_TRUE(mm != nullptr);
  ASSERT_TRUE(mm->r != nullptr);
  ASSERT_TRUE(mm->g != nullptr);
  ASSERT_TRUE(mm->b != nullptr);
  ASSERT_TRUE(mm->white_point != nullptr);
  EXPECT_FLOAT_EQ(.1, mm->r->x);
  EXPECT_FLOAT_EQ(.2, mm->r->y);
  EXPECT_FLOAT_EQ(.1, mm->g->x);
  EXPECT_FLOAT_EQ(.2, mm->g->y);
  EXPECT_FLOAT_EQ(.1, mm->b->x);
  EXPECT_FLOAT_EQ(.2, mm->b->y);
  EXPECT_FLOAT_EQ(.1, mm->white_point->x);
  EXPECT_FLOAT_EQ(.2, mm->white_point->y);
  EXPECT_FLOAT_EQ(30.0, mm->luminance_min);
  EXPECT_FLOAT_EQ(40.0, mm->luminance_max);
}

TEST_F(ParserTest, CanParseProjection) {
  ASSERT_TRUE(CreateAndLoadSegment("projection.webm"));
  const unsigned int kTracksCount = 1;
  EXPECT_EQ(kTracksCount, segment_->GetTracks()->GetTracksCount());
  const VideoTrack* const video_track =
      static_cast<const VideoTrack*>(segment_->GetTracks()->GetTrackByIndex(0));

  const mkvparser::Projection* const projection = video_track->GetProjection();
  ASSERT_TRUE(projection != nullptr);
  EXPECT_EQ(mkvparser::Projection::kRectangular, projection->type);
  EXPECT_FLOAT_EQ(1, projection->pose_yaw);
  EXPECT_FLOAT_EQ(2, projection->pose_pitch);
  EXPECT_FLOAT_EQ(3, projection->pose_roll);
  EXPECT_EQ(1u, projection->private_data_length);
  ASSERT_TRUE(projection->private_data != nullptr);
  EXPECT_EQ(4u, projection->private_data[0]);
}

TEST_F(ParserTest, Vp9CodecLevelTest) {
  const int kCodecPrivateLength = 3;
  const uint8_t good_codec_private_level[kCodecPrivateLength] = {2, 1, 11};
  libwebm::Vp9CodecFeatures features;
  EXPECT_TRUE(libwebm::ParseVpxCodecPrivate(&good_codec_private_level[0],
                                            kCodecPrivateLength, &features));
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.profile);
  EXPECT_EQ(11, features.level);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.bit_depth);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent,
            features.chroma_subsampling);
}

TEST_F(ParserTest, Vp9CodecProfileTest) {
  const int kCodecPrivateLength = 3;
  const uint8_t good_codec_private_profile[kCodecPrivateLength] = {1, 1, 1};
  libwebm::Vp9CodecFeatures features;
  EXPECT_TRUE(libwebm::ParseVpxCodecPrivate(&good_codec_private_profile[0],
                                            kCodecPrivateLength, &features));
  EXPECT_EQ(1, features.profile);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.level);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.bit_depth);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent,
            features.chroma_subsampling);
}

TEST_F(ParserTest, Vp9CodecBitDepthTest) {
  const int kCodecPrivateLength = 3;
  const uint8_t good_codec_private_profile[kCodecPrivateLength] = {3, 1, 8};
  libwebm::Vp9CodecFeatures features;
  EXPECT_TRUE(libwebm::ParseVpxCodecPrivate(&good_codec_private_profile[0],
                                            kCodecPrivateLength, &features));
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.profile);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.level);
  EXPECT_EQ(8, features.bit_depth);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent,
            features.chroma_subsampling);
}

TEST_F(ParserTest, Vp9CodecChromaSubsamplingTest) {
  const int kCodecPrivateLength = 3;
  const uint8_t good_codec_private_profile[kCodecPrivateLength] = {4, 1, 0};
  libwebm::Vp9CodecFeatures features;
  EXPECT_TRUE(libwebm::ParseVpxCodecPrivate(&good_codec_private_profile[0],
                                            kCodecPrivateLength, &features));
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.profile);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.level);
  EXPECT_EQ(libwebm::Vp9CodecFeatures::kValueNotPresent, features.bit_depth);
  EXPECT_EQ(0, features.chroma_subsampling);
}

TEST_F(ParserTest, Vp9CodecProfileLevelTest) {
  const int kCodecPrivateLength = 6;
  const uint8_t codec_private[kCodecPrivateLength] = {1, 1, 1, 2, 1, 11};
  libwebm::Vp9CodecFeatures features;
  EXPECT_TRUE(libwebm::ParseVpxCodecPrivate(&codec_private[0],
                                            kCodecPrivateLength, &features));
  EXPECT_EQ(1, features.profile);
  EXPECT_EQ(11, features.level);
}

TEST_F(ParserTest, Vp9CodecAllTest) {
  const int kCodecPrivateLength = 12;

  // Note not all combinations are valid, but ParseVpxCodecPrivate() is only
  // strict about the ranges of the values.
  for (uint8_t profile = 0; profile <= 3; ++profile) {
    for (uint8_t bitdepth = 8; bitdepth <= 12; bitdepth += 2) {
      for (uint8_t chroma_subsampling = 0; chroma_subsampling <= 3;
           ++chroma_subsampling) {
        const uint8_t codec_private[kCodecPrivateLength] = {
            1, 1, profile, 2, 1, 11, 3, 1, bitdepth, 4, 1, chroma_subsampling};
        for (int length = 3; length <= kCodecPrivateLength; length += 3) {
          libwebm::Vp9CodecFeatures features;
          EXPECT_TRUE(libwebm::ParseVpxCodecPrivate(&codec_private[0], length,
                                                    &features));
          EXPECT_EQ(profile, features.profile);
          if (length > 3) {
            EXPECT_EQ(11, features.level);
          }
          if (length > 6) {
            EXPECT_EQ(bitdepth, features.bit_depth);
          }
          if (length > 9) {
            EXPECT_EQ(chroma_subsampling, features.chroma_subsampling);
          }
        }
      }
    }
  }
}

TEST_F(ParserTest, Vp9CodecPrivateBadTest) {
  const int kCodecPrivateLength = 3;
  libwebm::Vp9CodecFeatures features;
  // Test invalid codec private data; all of these should return false.
  const uint8_t bad_codec_private[kCodecPrivateLength] = {0, 0, 0};
  EXPECT_FALSE(
      libwebm::ParseVpxCodecPrivate(NULL, kCodecPrivateLength, &features));
  EXPECT_FALSE(
      libwebm::ParseVpxCodecPrivate(&bad_codec_private[0], 0, &features));
  EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&bad_codec_private[0],
                                             kCodecPrivateLength, &features));
  const uint8_t good_codec_private_level[kCodecPrivateLength] = {2, 1, 11};

  // Test parse of codec private chunks, but lie about length.
  EXPECT_FALSE(
      libwebm::ParseVpxCodecPrivate(&bad_codec_private[0], 0, &features));
  EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&good_codec_private_level[0], 0,
                                             &features));
  EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&good_codec_private_level[0],
                                             kCodecPrivateLength, NULL));

  const uint8_t invalid_profile[kCodecPrivateLength] = {1, 1, 4};
  EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&invalid_profile[0],
                                             kCodecPrivateLength, &features));

  for (const uint8_t level : {5, 12, 63}) {
    const uint8_t invalid_level[kCodecPrivateLength] = {2, 1, level};
    EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&invalid_level[0],
                                               kCodecPrivateLength, &features))
        << "level: " << static_cast<int>(level);
  }

  const uint8_t invalid_bitdepth[kCodecPrivateLength] = {3, 1, 9};
  EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&invalid_bitdepth[0],
                                             kCodecPrivateLength, &features));

  const uint8_t invalid_chroma_subsampling[kCodecPrivateLength] = {4, 1, 4};
  EXPECT_FALSE(libwebm::ParseVpxCodecPrivate(&invalid_chroma_subsampling[0],
                                             kCodecPrivateLength, &features));
}

TEST_F(ParserTest, InvalidTruncatedChapterString) {
  ASSERT_NO_FATAL_FAILURE(CreateSegmentNoHeaderChecks(
      "invalid/chapters_truncated_chapter_string.mkv"));
  EXPECT_EQ(mkvparser::E_PARSE_FAILED, segment_->Load());
}

TEST_F(ParserTest, InvalidTruncatedChapterString2) {
  ASSERT_NO_FATAL_FAILURE(CreateSegmentNoHeaderChecks(
      "invalid/chapters_truncated_chapter_string_2.mkv"));
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID, segment_->Load());
}

TEST_F(ParserTest, InvalidFixedLacingSize) {
  ASSERT_NO_FATAL_FAILURE(
      CreateSegmentNoHeaderChecks("invalid/fixed_lacing_bad_lace_size.mkv"));
  ASSERT_EQ(0, segment_->Load());
  const mkvparser::BlockEntry* block_entry = NULL;
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            segment_->GetFirst()->GetFirst(block_entry));
}

TEST_F(ParserTest, InvalidBlockEndsBeyondCluster) {
  ASSERT_NO_FATAL_FAILURE(
      CreateSegmentNoHeaderChecks("invalid/block_ends_beyond_cluster.mkv"));
  ASSERT_EQ(0, segment_->Load());
  const mkvparser::BlockEntry* block_entry = NULL;
  EXPECT_EQ(0, segment_->GetFirst()->GetFirst(block_entry));
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            segment_->GetFirst()->GetNext(block_entry, block_entry));
}

TEST_F(ParserTest, InvalidBlockGroupBlockEndsBlockGroup) {
  ASSERT_NO_FATAL_FAILURE(CreateSegmentNoHeaderChecks(
      "invalid/blockgroup_block_ends_beyond_blockgroup.mkv"));
  ASSERT_EQ(0, segment_->Load());
  const mkvparser::BlockEntry* block_entry = NULL;
  EXPECT_EQ(0, segment_->GetFirst()->GetFirst(block_entry));
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            segment_->GetFirst()->GetNext(block_entry, block_entry));
}

TEST_F(ParserTest, InvalidProjectionFloatOverflow) {
  ASSERT_NO_FATAL_FAILURE(
      CreateSegmentNoHeaderChecks("invalid/projection_float_overflow.webm"));
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID, segment_->Load());
}

TEST_F(ParserTest, InvalidPrimaryChromaticityParseFail) {
  ASSERT_NO_FATAL_FAILURE(CreateSegmentNoHeaderChecks(
      "invalid/primarychromaticity_fieldtoolarge.webm"));
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID, segment_->Load());
}

// ---------------------------------------------------------------------------
// WebM encryption frame partitioning (Block::ParsePartitions()).
//
// A minimal, but valid, WebM file is synthesised in memory so frame framing
// can be controlled exactly. The writer helpers below mirror the EBML encoding
// produced by libwebm's own muxer.

namespace encryption {

typedef std::uint8_t byte;
typedef std::vector<byte> Bytes;

// Encodes a value as an EBML variable-length unsigned integer. Unknown sizes
// are written with all value bits set.
Bytes EncodeVarUInt(std::uint64_t value, bool unknown_size) {
  long length = 1;
  while (length < 8) {
    const std::uint64_t max = (1ULL << (7 * length)) - 1;
    if (unknown_size ? false : value < max)
      break;
    ++length;
  }
  const std::uint64_t marker = 1ULL << (7 * length);
  const std::uint64_t encoded = unknown_size ? (marker - 1) : (value | marker);
  Bytes out;
  for (long i = length - 1; i >= 0; --i)
    out.push_back(static_cast<byte>((encoded >> (8 * i)) & 0xFF));
  return out;
}

// Encodes an EBML ID exactly as it is laid out in the file (leading marker bit
// present).
Bytes EncodeId(std::uint32_t id) {
  Bytes out;
  if (id <= 0xFF) {
    out.push_back(static_cast<byte>(id));
  } else if (id <= 0xFFFF) {
    out.push_back(static_cast<byte>((id >> 8) & 0xFF));
    out.push_back(static_cast<byte>(id & 0xFF));
  } else if (id <= 0xFFFFFF) {
    out.push_back(static_cast<byte>((id >> 16) & 0xFF));
    out.push_back(static_cast<byte>((id >> 8) & 0xFF));
    out.push_back(static_cast<byte>(id & 0xFF));
  } else {
    out.push_back(static_cast<byte>((id >> 24) & 0xFF));
    out.push_back(static_cast<byte>((id >> 16) & 0xFF));
    out.push_back(static_cast<byte>((id >> 8) & 0xFF));
    out.push_back(static_cast<byte>(id & 0xFF));
  }
  return out;
}

void Append(Bytes* dst, const Bytes& src) {
  dst->insert(dst->end(), src.begin(), src.end());
}

// Appends |id| sized |payload| as an EBML element.
void Element(Bytes* out, std::uint32_t id, const Bytes& payload) {
  Append(out, EncodeId(id));
  Append(out, EncodeVarUInt(payload.size(), false));
  Append(out, payload);
}

// Encodes an unsigned integer using the minimum number of bytes (which is how
// the EBML writer emits integer elements; the length is not carried).
Bytes EncodeUIntValue(std::uint64_t value) {
  unsigned char buf[8];
  int n = 1;
  for (int i = 0; i < 8; ++i) {
    buf[7 - i] = static_cast<byte>((value >> (8 * i)) & 0xFF);
    if ((value >> (8 * i)) & 0xFF)
      n = i + 1;
  }
  return Bytes(buf + 8 - n, buf + 8);
}

// Appends an unsigned integer element.
void UInt(Bytes* out, std::uint32_t id, std::uint64_t value) {
  Element(out, id, EncodeUIntValue(value));
}

// Appends a float64 element.
void Float(Bytes* out, std::uint32_t id, double value) {
  Bytes v(8);
  std::memcpy(v.data(), &value, 8);
  Element(out, id, v);
}

// Appends a binary element.
void Binary(Bytes* out, std::uint32_t id, const Bytes& data) {
  Element(out, id, data);
}

// Appends a UTF-8 string element.
void Str(Bytes* out, std::uint32_t id, const std::string& s) {
  Bytes v(s.begin(), s.end());
  Element(out, id, v);
}

// Appends a master element whose payload is produced by |fn|.
template <typename F>
void Master(Bytes* out, std::uint32_t id, F fn) {
  Bytes payload;
  fn(&payload);
  Element(out, id, payload);
}

Bytes BuildSegment(const Bytes& info, const Bytes& tracks,
                   const Bytes& clusters) {
  Bytes segment;
  Append(&segment, info);
  Append(&segment, tracks);
  Append(&segment, clusters);
  // A trailing empty Cluster keeps the block-bearing cluster from being the
  // final bytes of the file, which the parser treats specially.
  Bytes empty_cluster;
  Element(&empty_cluster, libwebm::kMkvCluster, Bytes());
  Append(&segment, empty_cluster);

  Bytes file;
  // EBML header.
  Master(&file, libwebm::kMkvEBML, [](Bytes* h) {
    UInt(h, libwebm::kMkvEBMLVersion, 1);
    UInt(h, libwebm::kMkvEBMLReadVersion, 1);
    UInt(h, libwebm::kMkvEBMLMaxIDLength, 4);
    UInt(h, libwebm::kMkvEBMLMaxSizeLength, 8);
    Str(h, libwebm::kMkvDocType, "webm");
    UInt(h, libwebm::kMkvDocTypeVersion, 4);
    UInt(h, libwebm::kMkvDocTypeReadVersion, 2);
  });

  // Segment with known size.
  Append(&file, EncodeId(libwebm::kMkvSegment));
  Append(&file, EncodeVarUInt(segment.size(), false));
  Append(&file, segment);
  return file;
}

Bytes BuildInfo() {
  Bytes info;
  Master(&info, libwebm::kMkvInfo, [](Bytes* i) {
    UInt(i, libwebm::kMkvTimecodeScale, 1000000);
    Float(i, libwebm::kMkvDuration, 1.0);
    Str(i, libwebm::kMkvMuxingApp, "test");
    Str(i, libwebm::kMkvWritingApp, "test");
  });
  return info;
}

// |encryption| selects whether the video track declares AES-CTR content
// encryption. When true a ContentEncodings element with a WebM AES-CTR
// ContentEncoding is written.
Bytes BuildTracks(bool encryption) {
  Bytes tracks;
  Master(&tracks, libwebm::kMkvTracks, [encryption](Bytes* entries) {
    Master(entries, libwebm::kMkvTrackEntry, [encryption](Bytes* t) {
      UInt(t, libwebm::kMkvTrackNumber, 1);
      UInt(t, libwebm::kMkvTrackUID, 1);
      UInt(t, libwebm::kMkvTrackType, 1);  // video
      UInt(t, libwebm::kMkvFlagLacing, 0);
      Str(t, libwebm::kMkvCodecID, "V_VP9");
      Master(t, libwebm::kMkvVideo, [](Bytes* v) {
        UInt(v, libwebm::kMkvPixelWidth, 320);
        UInt(v, libwebm::kMkvPixelHeight, 180);
      });
      if (encryption) {
        Master(t, libwebm::kMkvContentEncodings, [](Bytes* e) {
          Master(e, libwebm::kMkvContentEncoding, [](Bytes* ce) {
            UInt(ce, libwebm::kMkvContentEncodingOrder, 0);
            UInt(ce, libwebm::kMkvContentEncodingScope, 1);
            UInt(ce, libwebm::kMkvContentEncodingType, 1);  // encryption
            Master(ce, libwebm::kMkvContentEncryption, [](Bytes* enc) {
              UInt(enc, libwebm::kMkvContentEncAlgo, 5);  // AES
              Bytes key_id;
              key_id.push_back(0x00);
              key_id.push_back(0x11);
              key_id.push_back(0x22);
              key_id.push_back(0x33);
              Binary(enc, libwebm::kMkvContentEncKeyID, key_id);
              Master(enc, libwebm::kMkvContentEncAESSettings, [](Bytes* aes) {
                UInt(aes, libwebm::kMkvAESSettingsCipherMode, 1);  // AES-CTR
              });
            });
          });
        });
      }
    });
  });
  return tracks;
}

// Builds a cluster (timecode 0) holding a single SimpleBlock for track 1 whose
// frame payload is |frame|. |lacing| selects the block lacing mode.
Bytes BuildCluster(const Bytes& frame, int lacing) {
  Bytes simple_block;
  // Track number 1 as a one-byte EBML vint (0x80 | 1), a signed 16-bit
  // timecode (0), and the flags byte (keyframe bit plus lacing bits).
  simple_block.push_back(0x81);
  simple_block.push_back(0);
  simple_block.push_back(0);
  // Flags: keyframe bit plus the lacing bits.
  simple_block.push_back(static_cast<byte>(0x80 | (lacing << 1)));
  Append(&simple_block, frame);

  Bytes cluster;
  Master(&cluster, libwebm::kMkvCluster, [&simple_block](Bytes* c) {
    UInt(c, libwebm::kMkvTimecode, 0);
    Element(c, libwebm::kMkvSimpleBlock, simple_block);
  });
  return cluster;
}

// Builds an EBML-laced SimpleBlock payload carrying |frame| repeated
// |frame_count| times. Frame sizes are equal, so the size deltas are zero.
Bytes LacedFrame(const Bytes& frame, int frame_count) {
  Bytes block;
  block.push_back(0x81);  // track number 1 (EBML vint)
  block.push_back(0);  // timecode high
  block.push_back(0);  // timecode low
  // Flags: keyframe + EBML lacing (3).
  block.push_back(static_cast<byte>(0x80 | (3 << 1)));
  // Number of frames minus one.
  block.push_back(static_cast<byte>(frame_count - 1));
  // First frame size as an unsigned integer, followed by the deltas of the
  // next frame_count - 2 frames. The first size field's byte length sets the
  // width used by the deltas; with equal frame sizes the deltas are zero.
  const Bytes first_size = EncodeVarUInt(frame.size(), false);
  const long width = static_cast<long>(first_size.size());
  Append(&block, first_size);
  // Signed delta is read as an unsigned vint value minus bias
  // (2^(7*width - 1) - 1), so a zero delta is encoded as marker|bias.
  const std::uint64_t bias = (1ULL << (7 * width - 1)) - 1;
  const std::uint64_t zero_delta = (1ULL << (7 * width)) | bias;
  for (int i = 1; i < frame_count - 1; ++i) {
    for (long b = width - 1; b >= 0; --b)
      block.push_back(static_cast<byte>((zero_delta >> (8 * b)) & 0xFF));
  }
  for (int i = 0; i < frame_count; ++i)
    Append(&block, frame);
  return block;
}

Bytes BuildLacedCluster(const Bytes& frame, int frame_count) {
  const Bytes simple_block = LacedFrame(frame, frame_count);
  Bytes cluster;
  Master(&cluster, libwebm::kMkvCluster, [&simple_block](Bytes* c) {
    UInt(c, libwebm::kMkvTimecode, 0);
    Element(c, libwebm::kMkvSimpleBlock, simple_block);
  });
  return cluster;
}

// Signal byte values.
const byte kEncryptedBit = 0x01;
const byte kPartitionedBit = 0x02;

Bytes SignalByte(byte value) {
  Bytes b;
  b.push_back(value);
  return b;
}

Bytes Iv(std::uint64_t iv) {
  Bytes b(8);
  for (int i = 7; i >= 0; --i) {
    b[7 - i] = static_cast<byte>((iv >> (8 * i)) & 0xFF);
  }
  return b;
}

void AppendPartitionOffset(Bytes* b, std::uint32_t offset) {
  b->push_back(static_cast<byte>((offset >> 24) & 0xFF));
  b->push_back(static_cast<byte>((offset >> 16) & 0xFF));
  b->push_back(static_cast<byte>((offset >> 8) & 0xFF));
  b->push_back(static_cast<byte>(offset & 0xFF));
}

// Builds a partitioned encrypted frame: signal byte, IV, partition count and
// offset table followed by |payload|.
Bytes PartitionedFrame(const Bytes& payload,
                       const std::vector<std::uint32_t>& offsets) {
  Bytes frame;
  Append(&frame, SignalByte(kEncryptedBit | kPartitionedBit));
  Append(&frame, Iv(0x0102030405060708ULL));
  frame.push_back(static_cast<byte>(offsets.size()));
  for (std::size_t i = 0; i < offsets.size(); ++i)
    AppendPartitionOffset(&frame, offsets[i]);
  Append(&frame, payload);
  return frame;
}

// Builds a whole-frame encrypted (unpartitioned) frame.
Bytes WholeEncryptedFrame(const Bytes& payload) {
  Bytes frame;
  Append(&frame, SignalByte(kEncryptedBit));
  Append(&frame, Iv(0x0102030405060708ULL));
  Append(&frame, payload);
  return frame;
}

}  // namespace encryption

using encryption::Append;
using encryption::Bytes;
using encryption::Iv;
using encryption::kEncryptedBit;
using encryption::kPartitionedBit;
using encryption::SignalByte;

// Base fixture that writes a synthesised WebM file and loads it with the
// parser. Subclasses configure |encryption_| before calling LoadSegment().
class EncryptionTest : public ParserTest {
 protected:
  EncryptionTest() : encryption_(true) {}

  ~EncryptionTest() override {
    if (!filename_.empty())
      std::remove(filename_.c_str());
  }

  // Writes |clusters| with the configured track encryption to a temporary file
  // and loads it. Returns true on success.
  bool LoadSegment(const encryption::Bytes& clusters) {
    const encryption::Bytes file = encryption::BuildSegment(
        encryption::BuildInfo(), encryption::BuildTracks(encryption_),
        clusters);
    filename_ = libwebm::GetTempFileName();
    FILE* f = std::fopen(filename_.c_str(), "wb");
    if (f == NULL)
      return false;
    const bool wrote =
        std::fwrite(file.data(), 1, file.size(), f) == file.size();
    std::fclose(f);
    if (!wrote)
      return false;

    if (reader_.Open(filename_.c_str()))
      return false;
    is_reader_open_ = true;
    pos_ = 0;
    mkvparser::EBMLHeader ebml_header;
    if (ebml_header.Parse(&reader_, pos_) < 0)
      return false;
    if (mkvparser::Segment::CreateInstance(&reader_, pos_, segment_))
      return false;
    return segment_->Load() >= 0;
  }

  // Returns the first block of the first cluster, or NULL on failure.
  const Block* FirstBlock() {
    const Cluster* const cluster = segment_->GetFirst();
    if (cluster == NULL || cluster->EOS())
      return NULL;
    const BlockEntry* entry = NULL;
    if (cluster->GetFirst(entry) != 0 || entry == NULL || entry->EOS())
      return NULL;
    return entry->GetBlock();
  }

  const Track* FirstTrack() {
    const Tracks* const tracks = segment_->GetTracks();
    if (tracks == NULL)
      return NULL;
    return tracks->GetTrackByIndex(0);
  }

  bool encryption_;
};

TEST_F(EncryptionTest, UnencryptedTrackIsNotSupported) {
  encryption_ = false;
  const encryption::Bytes payload = {{0xAA, 0xBB, 0xCC, 0xDD}};
  const encryption::Bytes frame = encryption::WholeEncryptedFrame(payload);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  EXPECT_FALSE(track->IsWebMEncrypted());

  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  EXPECT_EQ(mkvparser::E_ENCRYPTION_NOT_SUPPORTED,
            block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_TRUE(info.partitions.empty());
}

TEST_F(EncryptionTest, WholeFrameEncrypted) {
  const encryption::Bytes payload = {{0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02}};
  const encryption::Bytes frame = encryption::WholeEncryptedFrame(payload);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  EXPECT_TRUE(track->IsWebMEncrypted());

  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  EXPECT_EQ(1, block->GetFrameCount());
  const Block::Frame& f = block->GetFrame(0);
  EXPECT_EQ(static_cast<long>(frame.size()), f.len);

  Block::EncryptedFrameInfo info;
  ASSERT_EQ(0, block->ParsePartitions(&reader_, *track, f, &info));

  EXPECT_TRUE(info.encrypted);
  EXPECT_FALSE(info.partitioned);
  EXPECT_EQ(static_cast<long long>(f.pos), info.frame_pos);
  EXPECT_EQ(f.len, info.frame_len);
  EXPECT_EQ(mkvparser::kFrameSignalByteSize, info.iv_offset);
  EXPECT_EQ(mkvparser::kFrameIvSize, info.iv_len);
  const unsigned char expected_iv[8] = {0x01, 0x02, 0x03, 0x04,
                                        0x05, 0x06, 0x07, 0x08};
  EXPECT_EQ(0, std::memcmp(expected_iv, info.iv, 8));
  EXPECT_EQ(-1, info.partition_table_offset);
  EXPECT_EQ(0, info.partition_table_len);
  EXPECT_EQ(0, info.partition_count);

  // Payload is everything after the signal byte and IV.
  const long payload_offset =
      mkvparser::kFrameSignalByteSize + mkvparser::kFrameIvSize;
  EXPECT_EQ(f.pos + payload_offset, info.payload_offset);
  EXPECT_EQ(static_cast<long long>(payload.size()), info.payload_len);

  ASSERT_EQ(1u, info.partitions.size());
  EXPECT_EQ(0, info.partitions[0].offset);
  EXPECT_EQ(static_cast<long>(payload.size()), info.partitions[0].len);
  EXPECT_TRUE(info.partitions[0].encrypted);
}

TEST_F(EncryptionTest, SubSamplePartitioned) {
  // 24 byte payload, four partitions => five alternating sections:
  //   clear[0,4) cipher[4,8) clear[8,16) cipher[16,20) clear[20,24)
  const std::vector<std::uint8_t> raw = {0,  1,  2,  3,  4,  5,  6,  7,
                                         8,  9,  10, 11, 12, 13, 14, 15,
                                         16, 17, 18, 19, 20, 21, 22, 23};
  const encryption::Bytes payload(raw.begin(), raw.end());
  const encryption::Bytes frame =
      encryption::PartitionedFrame(payload, {4, 8, 16, 20});
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  ASSERT_EQ(0, block->ParsePartitions(&reader_, *track, f, &info));

  EXPECT_TRUE(info.encrypted);
  EXPECT_TRUE(info.partitioned);
  EXPECT_EQ(4, info.partition_count);
  EXPECT_EQ(4 * mkvparser::kFramePartitionOffsetSize, info.partition_table_len);
  EXPECT_EQ(static_cast<long>(1 + 8 + 1 + 4 * 4),
            info.partition_table_offset + info.partition_table_len);
  EXPECT_EQ(static_cast<long long>(raw.size()), info.payload_len);

  // Five sections, none empty.
  ASSERT_EQ(5u, info.partitions.size());
  EXPECT_EQ(0, info.partitions[0].offset);
  EXPECT_EQ(4, info.partitions[0].len);
  EXPECT_FALSE(info.partitions[0].encrypted);

  EXPECT_EQ(4, info.partitions[1].offset);
  EXPECT_EQ(4, info.partitions[1].len);
  EXPECT_TRUE(info.partitions[1].encrypted);

  EXPECT_EQ(8, info.partitions[2].offset);
  EXPECT_EQ(8, info.partitions[2].len);
  EXPECT_FALSE(info.partitions[2].encrypted);

  EXPECT_EQ(16, info.partitions[3].offset);
  EXPECT_EQ(4, info.partitions[3].len);
  EXPECT_TRUE(info.partitions[3].encrypted);

  EXPECT_EQ(20, info.partitions[4].offset);
  EXPECT_EQ(4, info.partitions[4].len);
  EXPECT_FALSE(info.partitions[4].encrypted);

  // The ranges tile the payload without gaps or overlap and never exceed it.
  long expected_offset = 0;
  for (std::size_t i = 0; i < info.partitions.size(); ++i) {
    EXPECT_EQ(expected_offset, info.partitions[i].offset);
    expected_offset += info.partitions[i].len;
  }
  EXPECT_EQ(static_cast<long>(raw.size()), expected_offset);
}

TEST_F(EncryptionTest, SinglePartitionOffsetSplitsPayload) {
  const encryption::Bytes payload = {{1, 2, 3, 4, 5, 6, 7, 8}};
  // A single partition boundary yields a clear section followed by a cipher
  // section that extends to the end of the payload.
  const encryption::Bytes frame = encryption::PartitionedFrame(payload, {3});
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  ASSERT_EQ(0, block->ParsePartitions(&reader_, *track, f, &info));
  ASSERT_EQ(2u, info.partitions.size());
  EXPECT_FALSE(info.partitions[0].encrypted);
  EXPECT_EQ(0, info.partitions[0].offset);
  EXPECT_EQ(3, info.partitions[0].len);
  EXPECT_TRUE(info.partitions[1].encrypted);
  EXPECT_EQ(3, info.partitions[1].offset);
  EXPECT_EQ(5, info.partitions[1].len);
}

TEST_F(EncryptionTest, ClearFrameCarriesSignalByte) {
  // Signal byte present but the frame itself is not encrypted. The signal byte
  // is framing; the rest is clear media.
  encryption::Bytes clear_frame = encryption::SignalByte(0);
  clear_frame.push_back(0x10);
  clear_frame.push_back(0x20);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(clear_frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  ASSERT_EQ(0, block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_FALSE(info.encrypted);
  EXPECT_FALSE(info.partitioned);
  EXPECT_EQ(-1, info.iv_offset);
  EXPECT_EQ(0, info.iv_len);
  EXPECT_EQ(2, info.payload_len);
  ASSERT_EQ(1u, info.partitions.size());
  EXPECT_EQ(0, info.partitions[0].offset);
  EXPECT_EQ(2, info.partitions[0].len);
  EXPECT_FALSE(info.partitions[0].encrypted);
}

TEST_F(EncryptionTest, TrailingPartitionOffsetTilesToEnd) {
  // The last section always extends to the end of the payload, regardless of
  // the last partition offset.
  const std::vector<std::uint8_t> raw(10, 0x42);
  const encryption::Bytes payload(raw.begin(), raw.end());
  const encryption::Bytes frame = encryption::PartitionedFrame(payload, {2, 6});
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  ASSERT_EQ(0, block->ParsePartitions(&reader_, *track, f, &info));
  // clear[0,2) cipher[2,6) clear[6,10)
  ASSERT_EQ(3u, info.partitions.size());
  EXPECT_FALSE(info.partitions[0].encrypted);
  EXPECT_EQ(2, info.partitions[0].len);
  EXPECT_TRUE(info.partitions[1].encrypted);
  EXPECT_EQ(4, info.partitions[1].len);
  EXPECT_FALSE(info.partitions[2].encrypted);
  EXPECT_EQ(4, info.partitions[2].len);
}

TEST_F(EncryptionTest, OffsetsExtendingBeyondPayloadRejected) {
  const std::vector<std::uint8_t> raw(8, 0);
  const encryption::Bytes payload(raw.begin(), raw.end());
  const encryption::Bytes frame = encryption::PartitionedFrame(payload, {10});
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_TRUE(info.partitions.empty());
}

TEST_F(EncryptionTest, DecreasingOffsetsRejected) {
  const std::vector<std::uint8_t> raw(8, 0);
  const encryption::Bytes payload(raw.begin(), raw.end());
  const encryption::Bytes frame = encryption::PartitionedFrame(payload, {5, 3});
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_TRUE(info.partitions.empty());
}

TEST_F(EncryptionTest, TruncatedIvRejected) {
  // Signal byte advertises encryption but there are fewer than 8 bytes for
  // the IV.
  const encryption::Bytes frame = encryption::SignalByte(kEncryptedBit);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_TRUE(info.partitions.empty());
}

TEST_F(EncryptionTest, PartitionTableOverrunsFrameRejected) {
  // Two partition offsets are declared but only one fits before the payload.
  const std::vector<std::uint8_t> raw = {0, 0};
  const encryption::Bytes payload(raw.begin(), raw.end());
  encryption::Bytes frame;
  Append(&frame, encryption::SignalByte(kEncryptedBit | kPartitionedBit));
  Append(&frame, encryption::Iv(0));
  frame.push_back(2);  // two partitions
  encryption::AppendPartitionOffset(&frame, 0);  // only one offset
  encryption::Append(&frame, payload);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_TRUE(info.partitions.empty());
}

TEST_F(EncryptionTest, ZeroPartitionCountRejected) {
  encryption::Bytes frame;
  Append(&frame, encryption::SignalByte(kEncryptedBit | kPartitionedBit));
  Append(&frame, encryption::Iv(0));
  frame.push_back(0);  // zero partitions
  frame.push_back(0x01);  // payload
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  Block::EncryptedFrameInfo info;
  EXPECT_EQ(mkvparser::E_FILE_FORMAT_INVALID,
            block->ParsePartitions(&reader_, *track, f, &info));
  EXPECT_TRUE(info.partitions.empty());
}

TEST_F(EncryptionTest, LacedBlockEachFrameParsedIndependently) {
  // An EBML-laced block holding three encrypted frames. Each frame carries its
  // own signal byte/IV framing and must be partitioned independently.
  const std::vector<std::uint8_t> raw(12, 0x33);
  const encryption::Bytes payload(raw.begin(), raw.end());
  const encryption::Bytes frame = encryption::PartitionedFrame(payload, {3, 8});
  const int kFrameCount = 3;
  ASSERT_TRUE(LoadSegment(encryption::BuildLacedCluster(frame, kFrameCount)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  EXPECT_TRUE(track->IsWebMEncrypted());

  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  EXPECT_EQ(kFrameCount, block->GetFrameCount());

  for (int i = 0; i < kFrameCount; ++i) {
    const Block::Frame& f = block->GetFrame(i);
    EXPECT_EQ(static_cast<long>(frame.size()), f.len);

    Block::EncryptedFrameInfo info;
    ASSERT_EQ(0, block->ParsePartitions(&reader_, *track, f, &info))
        << "frame " << i;
    EXPECT_EQ(static_cast<long long>(f.pos), info.frame_pos);
    EXPECT_EQ(2, info.partition_count);
    EXPECT_EQ(static_cast<long long>(raw.size()), info.payload_len);
    // clear[0,3) cipher[3,8) clear[8,12)
    ASSERT_EQ(3u, info.partitions.size());
    EXPECT_FALSE(info.partitions[0].encrypted);
    EXPECT_EQ(3, info.partitions[0].len);
    EXPECT_TRUE(info.partitions[1].encrypted);
    EXPECT_EQ(5, info.partitions[1].len);
    EXPECT_FALSE(info.partitions[2].encrypted);
    EXPECT_EQ(4, info.partitions[2].len);
  }
}

TEST_F(EncryptionTest, RawFrameApiPreserved) {
  // The low-level frame read must still return the raw payload including the
  // container framing, so existing unencrypted media reading is unaffected.
  const encryption::Bytes payload = {{0x11, 0x22, 0x33, 0x44}};
  const encryption::Bytes frame = encryption::WholeEncryptedFrame(payload);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);
  ASSERT_EQ(static_cast<long>(frame.size()), f.len);

  std::vector<unsigned char> raw(frame.size());
  ASSERT_EQ(0, f.Read(&reader_, raw.data()));
  EXPECT_EQ(frame, raw);
}

TEST_F(EncryptionTest, NullArgumentsRejected) {
  const encryption::Bytes payload = {{0x01}};
  const encryption::Bytes frame = encryption::WholeEncryptedFrame(payload);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);
  const Block::Frame& f = block->GetFrame(0);

  EXPECT_EQ(mkvparser::E_PARSE_FAILED,
            block->ParsePartitions(NULL, *track, f, NULL));
}

TEST_F(EncryptionTest, ForeignFrameRejected) {
  const encryption::Bytes payload = {{0x01}};
  const encryption::Bytes frame = encryption::WholeEncryptedFrame(payload);
  ASSERT_TRUE(LoadSegment(encryption::BuildCluster(frame, 0)));

  const Track* const track = FirstTrack();
  ASSERT_NE(nullptr, track);
  const Block* const block = FirstBlock();
  ASSERT_NE(nullptr, block);

  Block::Frame foreign;
  foreign.pos = 0;
  foreign.len = 8;
  EXPECT_EQ(mkvparser::E_PARSE_FAILED,
            block->ParsePartitions(&reader_, *track, foreign, NULL));
}

}  // namespace test
