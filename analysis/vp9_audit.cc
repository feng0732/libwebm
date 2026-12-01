// Analysis harness for libwebm VP9 hidden-frame / superframe study.
//
// Walks a WebM exactly like webm_info.cc (clusters -> blocks -> Block::Frame
// -> ParseSuperframeIndex -> one Vp9HeaderParser::ParseUncompressedHeader per
// subframe -> Vp9LevelStats::AddFrame with the BLOCK timestamp for every
// subframe). Emits one JSON record per decoded VP9 subframe plus the authoritative
// Vp9LevelStats results for the production (superframe-split) accounting path.
//
// This file is analysis-only tooling; it is not part of the libwebm build.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "common/vp9_header_parser.h"
#include "common/vp9_level_stats.h"
#include "mkvparser/mkvparser.h"
#include "mkvparser/mkvreader.h"

namespace {

// Exact copy of webm_info.cc::ParseSuperframeIndex (the code under analysis).
// Returns number of subframes; sizes[] filled when a valid index is found.
int ParseSuperframeIndex(const uint8_t* data, size_t data_sz,
                         uint32_t sizes[8]) {
  if (data_sz < 1) return 0;
  const uint8_t marker = data[data_sz - 1];
  int count = 0;
  if ((marker & 0xe0) == 0xc0) {
    const int frames = (marker & 0x7) + 1;
    const int mag = ((marker >> 3) & 0x3) + 1;
    const size_t index_sz = 2 + mag * frames;
    if (data_sz >= index_sz && data[data_sz - index_sz] == marker) {
      const uint8_t* x = data + data_sz - index_sz + 1;
      for (int i = 0; i < frames; ++i) {
        uint32_t this_sz = 0;
        for (int j = 0; j < mag; ++j) this_sz |= (*x++) << (j * 8);
        sizes[i] = this_sz;
      }
      count = frames;
    }
  }
  return count;
}

// Minimal bit peek to detect show_existing_frame before the parser returns
// early (Vp9HeaderParser does not expose that flag).
int PeekShowExisting(const uint8_t* d, size_t n) {
  auto bit = [&](size_t off) -> int {
    size_t bo = off >> 3;
    if (bo >= n) return 0;
    return (d[bo] >> (7 - (off & 7))) & 1;
  };
  size_t off = 2;  // frame_marker
  int prof0 = bit(off++);
  int prof1 = bit(off++);
  int profile = prof0 | (prof1 << 1);
  if (profile == 3) off++;  // extra profile bit
  return bit(off);          // show_existing_frame
}

std::string JsonEscape(const std::string& s) { return s; }

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: vp9_audit <file.webm> [duration_ns]\n");
    return 2;
  }
  const char* path = argv[1];
  mkvparser::MkvReader reader;
  if (reader.Open(path)) {
    fprintf(stderr, "cannot open %s\n", path);
    return 1;
  }
  long long pos = 0;
  mkvparser::EBMLHeader eh;
  if (eh.Parse(&reader, pos) < 0) {
    fprintf(stderr, "EBML parse failed\n");
    return 1;
  }
  mkvparser::Segment* seg_raw = nullptr;
  if (mkvparser::Segment::CreateInstance(&reader, pos, seg_raw)) {
    fprintf(stderr, "Segment create failed\n");
    return 1;
  }
  std::unique_ptr<mkvparser::Segment> seg(seg_raw);
  if (seg->Load() < 0) {
    fprintf(stderr, "Segment load failed\n");
    return 1;
  }
  const mkvparser::Tracks* tracks = seg->GetTracks();
  const int64_t info_duration_ns = seg->GetInfo()->GetDuration();
  const int64_t explicit_duration_ns = (argc >= 3) ? strtoll(argv[2], nullptr, 10)
                                                   : info_duration_ns;

  vp9_parser::Vp9HeaderParser parser;
  vp9_parser::Vp9LevelStats stats;  // production path: split + shared block ts
  stats.set_duration(explicit_duration_ns);

  uint64_t rec_index = 0;
  int block_index = 0;
  printf("{\"meta\":{\"file\":\"%s\",\"info_duration_ns\":%lld,"
         "\"used_duration_ns\":%lld},\"records\":[\n",
         path, (long long)info_duration_ns, (long long)explicit_duration_ns);

  const mkvparser::Cluster* cluster = seg->GetFirst();
  while (cluster != nullptr && !cluster->EOS()) {
    const mkvparser::BlockEntry* be = nullptr;
    if (cluster->GetFirst(be)) break;
    while (be != nullptr && !be->EOS()) {
      const mkvparser::Block* block = be->GetBlock();
      if (!block) break;
      const unsigned long tnum = (unsigned long)block->GetTrackNumber();
      const mkvparser::Track* track = tracks->GetTrackByNumber(tnum);
      if (track && track->GetType() == mkvparser::Track::kVideo &&
          std::string(track->GetCodecId()) == "V_VP9") {
        const int64_t t_ns = block->GetTime(cluster);
        const int frame_count = block->GetFrameCount();
        for (int fi = 0; fi < frame_count; ++fi) {
          const mkvparser::Block::Frame& fr = block->GetFrame(fi);
          std::vector<uint8_t> buf(fr.len);
          if (fr.Read(&reader, buf.data()) < 0) {
            fprintf(stderr, "frame read failed\n");
            continue;
          }
          const uint8_t* data = buf.data();
          size_t sz = (size_t)fr.len;
          uint32_t sizes[8] = {0, 0, 0, 0, 0, 0, 0, 0};
          int sf_count = ParseSuperframeIndex(data, sz, sizes);
          const uint8_t marker = sz ? data[sz - 1] : 0;
          const int mag = ((marker >> 3) & 0x3) + 1;
          const size_t index_sz = sf_count > 0 ? (size_t)(2 + mag * sf_count) : 0;
          const int sub_n = sf_count > 0 ? sf_count : 1;
          const uint8_t* p = data;
          size_t rem = sz;
          for (int si = 0; si < sub_n; ++si) {
            const size_t sub_len = (sf_count > 0) ? sizes[si] : sz;
            const int show_existing = PeekShowExisting(p, sub_len);
            const bool ok = parser.ParseUncompressedHeader(p, sub_len);
            stats.AddFrame(parser, t_ns);
            if (rec_index) printf(",\n");
            printf("  {\"rec\":%llu,\"block\":%d,\"mf\":%d,\"sf\":%d,"
                   "\"sub\":%d,\"subcount\":%d,\"t_ns\":%lld,"
                   "\"block_frame_len\":%zd,\"sub_len\":%zu,"
                   "\"sf_index_bytes\":%zu,\"marker\":%d,"
                   "\"parse_ok\":%d,\"show_existing\":%d,"
                   "\"width\":%d,\"height\":%d,\"key\":%d,"
                   "\"show_frame_flag\":%d,\"altref_field\":%d,"
                   "\"refresh_flags\":%d,\"col_tiles\":%d,"
                   "\"bit_depth\":%d}",
                   (unsigned long long)rec_index, block_index, fi, sf_count,
                   si, sub_n, (long long)t_ns, sz, sub_len, index_sz,
                   (int)marker, ok ? 1 : 0, show_existing,
                   parser.width(), parser.height(), parser.key(),
                   parser.altref() ? 0 : 1, parser.altref(),
                   parser.refresh_frame_flags(), parser.column_tiles(),
                   parser.bit_depth());
            ++rec_index;
            if (sf_count > 0) {
              p += sub_len;
              rem -= sub_len;
            }
          }
        }
        ++block_index;
      }
      if (cluster->GetNext(be, be)) break;
    }
    cluster = seg->GetNext(cluster);
  }
  printf("\n],\"stats\":{\"level\":%d,\"mlsr\":%lld,\"mlps\":%lld,"
         "\"mlpb\":%lld,\"abr_kbps\":%f,\"mcs_kbits\":%f,"
         "\"cr\":%f,\"mct\":%d,\"mad\":%d,\"mrf\":%d}}\n",
         (int)stats.GetLevel(), (long long)stats.GetMaxLumaSampleRate(),
         (long long)stats.GetMaxLumaPictureSize(),
         (long long)stats.GetMaxLumaPictureBreadth(),
         stats.GetAverageBitRate(), stats.GetMaxCpbSize(),
         stats.GetCompressionRatio(), stats.GetMaxColumnTiles(),
         stats.GetMinimumAltrefDistance(), stats.GetMaxReferenceFrames());
  return 0;
}
