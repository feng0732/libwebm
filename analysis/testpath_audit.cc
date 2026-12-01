// Replicates common/vp9_level_stats_test.cc::Vp9LevelStatsTests::ProcessTheFrames()
// verbatim (including its reused `data` vector and `data_len` updated only on
// resize) so we can observe the frame_size() values actually fed to
// Vp9LevelStats::AddFrame on the block-level (no superframe split) path.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "common/vp9_header_parser.h"
#include "common/vp9_level_stats.h"
#include "mkvparser/mkvparser.h"
#include "mkvparser/mkvreader.h"

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  mkvparser::MkvReader reader;
  if (reader.Open(argv[1])) { fprintf(stderr, "open failed\n"); return 1; }
  long long pos = 0;
  mkvparser::EBMLHeader ebml_header;
  ebml_header.Parse(&reader, pos);
  mkvparser::Segment* temp;
  if (mkvparser::Segment::CreateInstance(&reader, pos, temp)) return 1;
  std::unique_ptr<mkvparser::Segment> segment(temp);
  if (segment->Load() < 0) return 1;
  const mkvparser::Tracks* tracks = segment->GetTracks();

  std::vector<uint8_t> data;
  size_t data_len = 0;
  vp9_parser::Vp9HeaderParser parser;
  vp9_parser::Vp9LevelStats stats_;  // no set_duration -> uses end-start + estimate

  const mkvparser::Cluster* cluster = segment->GetFirst();
  int block_idx = 0;
  while ((cluster != nullptr) && !cluster->EOS()) {
    const mkvparser::BlockEntry* block_entry;
    if (cluster->GetFirst(block_entry)) return 1;
    while ((block_entry != nullptr) && !block_entry->EOS()) {
      const mkvparser::Block* const block = block_entry->GetBlock();
      const long long trackNum = block->GetTrackNumber();
      const mkvparser::Track* parser_track =
          tracks->GetTrackByNumber(static_cast<unsigned long>(trackNum));
      if (parser_track && parser_track->GetType() == mkvparser::Track::kVideo) {
        const int frame_count = block->GetFrameCount();
        const long long time_ns = block->GetTime(cluster);
        for (int i = 0; i < frame_count; ++i) {
          const mkvparser::Block::Frame& frame = block->GetFrame(i);
          // ---- verbatim from the unit test ----
          if (static_cast<size_t>(frame.len) > data.size()) {
            data.resize(frame.len);
            data_len = static_cast<size_t>(frame.len);
          }
          // --------------------------------------
          if (frame.Read(&reader, &data[0])) { fprintf(stderr, "read fail\n"); return 1; }
          parser.ParseUncompressedHeader(&data[0], data_len);
          stats_.AddFrame(parser, time_ns);
          printf("block=%2d t_ms=%7.1f frame.len=%5d data.size=%5zu "
                 "data_len(passed)=%5zu parser.frame_size=%5zu altref=%d "
                 "w=%d h=%d key=%d refresh=0x%02x\n",
                 block_idx, time_ns / 1e6, frame.len, data.size(), data_len,
                 (size_t)parser.frame_size(), parser.altref(), parser.width(),
                 parser.height(), parser.key(), parser.refresh_frame_flags());
        }
        ++block_idx;
      }
      if (cluster->GetNext(block_entry, block_entry)) return 1;
    }
    cluster = segment->GetNext(cluster);
  }
  printf("\nTEST-PATH STATS: level=%d mlsr=%lld mlps=%lld abr=%.6f "
         "mcs=%.6f cr=%.6f mad=%d mrf=%d\n",
         (int)stats_.GetLevel(), (long long)stats_.GetMaxLumaSampleRate(),
         (long long)stats_.GetMaxLumaPictureSize(), stats_.GetAverageBitRate(),
         stats_.GetMaxCpbSize(), stats_.GetCompressionRatio(),
         stats_.GetMinimumAltrefDistance(), stats_.GetMaxReferenceFrames());
  return 0;
}
