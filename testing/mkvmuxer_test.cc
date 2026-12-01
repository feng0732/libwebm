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
#include <memory>
#include <new>
#include <ostream>
#include <string>

#include "gtest/gtest.h"

#include "common/file_util.h"
#include "common/libwebm_util.h"
#include "mkvmuxer/mkvwriter.h"
#include "mkvparser/mkvparser.h"
#include "mkvparser/mkvreader.h"
#include "testing/test_util.h"
#include "webm_parser/include/webm/callback.h"
#include "webm_parser/include/webm/dom_types.h"
#include "webm_parser/include/webm/file_reader.h"
#include "webm_parser/include/webm/webm_parser.h"

using mkvmuxer::AudioTrack;
using mkvmuxer::Chapter;
using mkvmuxer::Edition;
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

namespace {

// Callback that records every EditionEntry the webm_parser encounters,
// preserving the nested ChapterAtom tree verbatim.
class EditionCollector : public webm::Callback {
 public:
  webm::Status OnEditionEntry(
      const webm::ElementMetadata& /*metadata*/,
      const webm::EditionEntry& edition_entry) override {
    editions.push_back(edition_entry);
    return webm::Status(webm::Status::kOkCompleted);
  }

  std::vector<webm::EditionEntry> editions;
};

// Recursively checks that every ChapterAtom in |atoms| exposes the same
// tree through both parser APIs (legacy mkvparser and webm_parser) and
// that time ranges and displays agree.
void VerifyAtomTree(const mkvparser::Chapters::Atom* legacy_atom,
                    const webm::ChapterAtom& dom_atom) {
  ASSERT_TRUE(legacy_atom != NULL);
  EXPECT_EQ(legacy_atom->GetUID(), dom_atom.uid.value());
  EXPECT_TRUE(dom_atom.uid.is_present());
  EXPECT_TRUE(dom_atom.time_start.is_present());
  EXPECT_EQ(legacy_atom->GetStartTimecode(),
            static_cast<long long>(dom_atom.time_start.value()));

  if (dom_atom.time_end.is_present()) {
    EXPECT_EQ(legacy_atom->GetStopTimecode(),
              static_cast<long long>(dom_atom.time_end.value()));
  }

  ASSERT_EQ(legacy_atom->GetDisplayCount(),
            static_cast<int>(dom_atom.displays.size()));
  for (int i = 0; i < legacy_atom->GetDisplayCount(); ++i) {
    const mkvparser::Chapters::Display* const display =
        legacy_atom->GetDisplay(i);
    ASSERT_TRUE(display != NULL);
    ASSERT_LT(static_cast<std::size_t>(i), dom_atom.displays.size());
    const webm::ChapterDisplay& dom_display =
        dom_atom.displays[i].value();
    ASSERT_TRUE(dom_display.string.is_present());
    EXPECT_STREQ(display->GetString(), dom_display.string.value().c_str());
  }

  ASSERT_EQ(legacy_atom->GetChildCount(),
            static_cast<int>(dom_atom.atoms.size()));
  for (int i = 0; i < legacy_atom->GetChildCount(); ++i) {
    VerifyAtomTree(legacy_atom->GetChild(i), dom_atom.atoms[i].value());
  }
}

}  // namespace

TEST_F(MuxerTest, NestedChaptersRoundTripBothParsers) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  // Build a two-level chapter tree in the default edition.
  Chapter* const parent = segment_.AddChapter();
  ASSERT_TRUE(parent != NULL);
  parent->set_time(segment_, 0, 1000000000);  // 0 s .. 1 s
  ASSERT_TRUE(parent->add_string("Parent", "eng", NULL));
  parent->set_uid(10);

  Chapter* const child1 = parent->AddSubChapter();
  ASSERT_TRUE(child1 != NULL);
  child1->set_time(segment_, 0, 400000000);  // 0 s .. 0.4 s
  ASSERT_TRUE(child1->add_string("Child 1", "eng", NULL));
  child1->set_uid(11);

  Chapter* const child2 = parent->AddSubChapter();
  ASSERT_TRUE(child2 != NULL);
  child2->set_time(segment_, 500000000, 1000000000);  // 0.5 s .. 1 s
  ASSERT_TRUE(child2->add_string("Child 2", "fra", NULL));
  child2->set_uid(12);

  // A grandchild to exercise deeper nesting.
  Chapter* const grandchild =
      child2->AddSubChapter();
  ASSERT_TRUE(grandchild != NULL);
  grandchild->set_time(segment_, 600000000, 900000000);
  ASSERT_TRUE(grandchild->add_string("Grandchild", "eng", NULL));
  grandchild->set_uid(13);

  AddDummyFrameAndFinalize(kVideoTrackNumber);
  CloseWriter();

  // The legacy parser must expose the nested tree.
  MkvParser legacy;
  ASSERT_TRUE(ParseMkvFileReleaseParser(filename_, &legacy));
  const mkvparser::Chapters* const legacy_chapters =
      legacy.segment->GetChapters();
  ASSERT_TRUE(legacy_chapters != NULL);
  ASSERT_EQ(1, legacy_chapters->GetEditionCount());
  const mkvparser::Chapters::Edition* const legacy_edition =
      legacy_chapters->GetEdition(0);
  ASSERT_TRUE(legacy_edition != NULL);
  ASSERT_EQ(1, legacy_edition->GetAtomCount());
  const mkvparser::Chapters::Atom* const legacy_parent =
      legacy_edition->GetAtom(0);
  ASSERT_TRUE(legacy_parent != NULL);
  EXPECT_EQ(2, legacy_parent->GetChildCount());
  const mkvparser::Chapters::Atom* const legacy_child2 =
      legacy_parent->GetChild(1);
  ASSERT_TRUE(legacy_child2 != NULL);
  ASSERT_EQ(1, legacy_child2->GetChildCount());
  EXPECT_EQ(13ULL, legacy_child2->GetChild(0)->GetUID());

  // The webm_parser must see the identical tree and edition membership.
  FILE* const dom_file = std::fopen(filename_.c_str(), "rb");
  ASSERT_TRUE(dom_file != NULL);
  webm::FileReader reader(dom_file);
  webm::WebmParser dom_parser;
  EditionCollector collector;
  webm::Status status(webm::Status::kOkPartial);
  while (status.code == webm::Status::kOkPartial) {
    status = dom_parser.Feed(&collector, &reader);
  }
  ASSERT_EQ(static_cast<std::int32_t>(webm::Status::kOkCompleted), status.code);
  ASSERT_EQ(1u, collector.editions.size());
  const webm::EditionEntry& dom_edition = collector.editions[0];
  ASSERT_EQ(1u, dom_edition.atoms.size());
  VerifyAtomTree(legacy_parent, dom_edition.atoms[0].value());
}

TEST_F(MuxerTest, MultipleEditions) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  // Default edition (created implicitly by the first AddChapter).
  Chapter* const chapter_v1 = segment_.AddChapter();
  ASSERT_TRUE(chapter_v1 != NULL);
  chapter_v1->set_time(segment_, 0, 1000000000);
  ASSERT_TRUE(chapter_v1->add_string("Version 1", "eng", NULL));
  chapter_v1->set_uid(20);

  // A second, explicit edition with its own chapter version.
  Edition* const edition2 = segment_.AddEdition();
  ASSERT_TRUE(edition2 != NULL);
  Chapter* const chapter_v2 = edition2->AddChapter();
  ASSERT_TRUE(chapter_v2 != NULL);
  chapter_v2->set_time(segment_, 0, 500000000);
  ASSERT_TRUE(chapter_v2->add_string("Version 2 A", "eng", NULL));
  chapter_v2->set_uid(21);
  Chapter* const chapter_v2b =
      edition2->AddChapter();
  ASSERT_TRUE(chapter_v2b != NULL);
  chapter_v2b->set_time(segment_, 500000000, 1000000000);
  ASSERT_TRUE(chapter_v2b->add_string("Version 2 B", "eng", NULL));
  chapter_v2b->set_uid(22);

  EXPECT_EQ(2, segment_.GetChapters()->GetEditionCount());
  EXPECT_EQ(3, segment_.GetChapters()->Count());

  AddDummyFrameAndFinalize(kVideoTrackNumber);
  CloseWriter();

  // Both parsers must report two editions with their own chapter sets.
  MkvParser legacy;
  ASSERT_TRUE(ParseMkvFileReleaseParser(filename_, &legacy));
  const mkvparser::Chapters* const legacy_chapters =
      legacy.segment->GetChapters();
  ASSERT_TRUE(legacy_chapters != NULL);
  ASSERT_EQ(2, legacy_chapters->GetEditionCount());
  EXPECT_EQ(1, legacy_chapters->GetEdition(0)->GetAtomCount());
  EXPECT_EQ(2, legacy_chapters->GetEdition(1)->GetAtomCount());
  EXPECT_EQ(20ULL, legacy_chapters->GetEdition(0)->GetAtom(0)->GetUID());
  EXPECT_EQ(21ULL, legacy_chapters->GetEdition(1)->GetAtom(0)->GetUID());

  FILE* const dom_file2 = std::fopen(filename_.c_str(), "rb");
  ASSERT_TRUE(dom_file2 != NULL);
  webm::FileReader dom_file_reader(dom_file2);
  webm::WebmParser dom_parser;
  EditionCollector collector;
  webm::Status status(webm::Status::kOkPartial);
  while (status.code == webm::Status::kOkPartial) {
    status = dom_parser.Feed(&collector, &dom_file_reader);
  }
  ASSERT_EQ(static_cast<std::int32_t>(webm::Status::kOkCompleted), status.code);
  ASSERT_EQ(2u, collector.editions.size());
  EXPECT_EQ(1u, collector.editions[0].atoms.size());
  EXPECT_EQ(2u, collector.editions[1].atoms.size());
  EXPECT_EQ(21ULL, collector.editions[1].atoms[0].value().uid.value());
}

TEST_F(MuxerTest, InvalidChapterRelationshipsAreNotWritten) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  // Duplicate UIDs across editions violate the Matroska uniqueness rule.
  Chapter* const a = segment_.AddChapter();
  ASSERT_TRUE(a != NULL);
  a->set_time(segment_, 0, 1000000000);
  a->set_uid(30);
  Edition* const edition2 = segment_.AddEdition();
  ASSERT_TRUE(edition2 != NULL);
  Chapter* const b = edition2->AddChapter();
  ASSERT_TRUE(b != NULL);
  b->set_time(segment_, 0, 1000000000);
  b->set_uid(30);  // same UID as |a|

  EXPECT_FALSE(segment_.Finalize());
}

TEST_F(MuxerTest, InvalidNestedChapterTimeRangeIsNotWritten) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  Chapter* const parent = segment_.AddChapter();
  ASSERT_TRUE(parent != NULL);
  parent->set_time(segment_, 100000000, 900000000);  // 0.1 s .. 0.9 s
  parent->set_uid(40);

  // The child extends beyond the parent's range: illegal containment.
  Chapter* const child = parent->AddSubChapter();
  ASSERT_TRUE(child != NULL);
  child->set_time(segment_, 0, 1000000000);  // 0 s .. 1 s
  child->set_uid(41);

  EXPECT_FALSE(segment_.Finalize());
}

TEST_F(MuxerTest, OverlappingSiblingChaptersAreNotWritten) {
  EXPECT_TRUE(SegmentInit(false, false, false));
  AddVideoTrack();

  Chapter* const first = segment_.AddChapter();
  ASSERT_TRUE(first != NULL);
  first->set_time(segment_, 0, 600000000);  // 0 s .. 0.6 s
  first->set_uid(50);

  Chapter* const second = segment_.AddChapter();
  ASSERT_TRUE(second != NULL);
  second->set_time(segment_, 500000000, 1000000000);  // overlaps |first|
  second->set_uid(51);

  EXPECT_FALSE(segment_.Finalize());
}

TEST_F(MuxerTest, ChapterDepthLimit) {
  EXPECT_TRUE(SegmentInit(false, false, false));

  Chapter* chapter = segment_.AddChapter();
  ASSERT_TRUE(chapter != NULL);
  Chapter* deepest = chapter;
  for (int depth = 0; depth < Chapter::kMaxChapterDepth; ++depth) {
    deepest = deepest->AddSubChapter();
    ASSERT_TRUE(deepest != NULL) << "depth " << depth;
  }
  // One more level must be rejected instead of overflowing the
  // Matroska nesting limit.
  EXPECT_TRUE(deepest->AddSubChapter() == NULL);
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
