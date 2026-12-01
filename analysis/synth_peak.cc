// Synthetic mechanism probe: crafts minimal VP9 uncompressed headers (accepted
// by the REAL Vp9HeaderParser) and drives the REAL vp9_parser::Vp9LevelStats
// with controlled (timestamp, frame) event sequences. Used to quantify how
// assigning one Block timestamp to all subframes of a superframe changes the
// sliding-window luma peak / CPB peak / level vs alternative time assignments
// for the SAME decoded frames. Analysis-only tool, not part of the build.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "common/vp9_header_parser.h"
#include "common/vp9_level_stats.h"

namespace {

struct BitWriter {
  std::vector<uint8_t> bytes;
  int nbits = 0;
  void Bit(int v) {
    if (nbits % 8 == 0) bytes.push_back(0);
    if (v) bytes.back() |= uint8_t(1 << (7 - (nbits & 7)));
    ++nbits;
  }
  void Lit(int v, int n) {
    for (int b = n - 1; b >= 0; --b) Bit((v >> b) & 1);
  }
  void Bytes(const uint8_t* p, int n) {
    for (int i = 0; i < n; ++i) Lit(p[i], 8);
  }
  // Pad to at least `total_len` bytes so parser.frame_size() can represent a
  // chosen compressed payload size (header bits live at the front).
  std::vector<uint8_t> Finish(size_t total_len) {
    while (bytes.size() < total_len) bytes.push_back(0);
    return bytes;
  }
};

// Key frame, profile 0, 4:2:0 8-bit, resolution WxH, errm=1, tiles left at
// parser default (segmentation enabled -> tile parser returns early).
std::vector<uint8_t> MakeKey(int W, int H, size_t compressed_len) {
  BitWriter bw;
  bw.Lit(2, 2);            // frame_marker = 2
  bw.Lit(0, 2);            // profile = 0
  bw.Bit(0);               // show_existing_frame
  bw.Bit(0);               // frame_type = KEY (key_ = !bit = 1)
  bw.Bit(1);               // show_frame = 1 (displayed)
  bw.Bit(1);               // error_resilient_mode
  const uint8_t sync[3] = {0x49, 0x83, 0x42};
  bw.Bytes(sync, 3);       // sync code
  bw.Lit(0, 3);            // color_space = BT_601
  bw.Bit(0);               // color_range = studio
  bw.Lit(W - 1, 16);       // width - 1
  bw.Lit(H - 1, 16);       // height - 1
  bw.Bit(0);               // display size not present
  // ParseFrameParallelMode skipped (errm=1)
  bw.Lit(0, 2);            // frame context index
  bw.Lit(0, 6);            // loop filter level
  bw.Lit(0, 3);            // sharpness
  bw.Bit(0);               // mode_ref_delta_enabled
  bw.Lit(0, 8);            // base_q
  bw.Bit(0);               // skip delta q y dc
  bw.Bit(0);               // skip delta q uv ac
  bw.Bit(0);               // skip delta q uv dc
  bw.Bit(1);               // segmentation_enabled (skip tile syntax)
  return bw.Finish(compressed_len);
}

// Inter frame. hidden=true -> show_frame=0 (parser altref()=1) and one
// intra_only bit (written 0 = inter). refresh mask as given. First
// "reference found" bit set so resolution is omitted (inherits key size on a
// reused parser). compressed_len sets parser.frame_size().
std::vector<uint8_t> MakeInter(bool hidden, uint8_t refresh_mask,
                               size_t compressed_len) {
  BitWriter bw;
  bw.Lit(2, 2);            // frame_marker
  bw.Lit(0, 2);           // profile 0
  bw.Bit(0);              // show_existing
  bw.Bit(1);              // frame_type = INTER (key_ = 0)
  bw.Bit(hidden ? 0 : 1); // show_frame: 0 => altref/hidden, 1 => shown
  bw.Bit(1);              // error_resilient_mode
  if (hidden) bw.Bit(0);  // intra_only = 0 (only read when altref)
  bw.Lit(refresh_mask, 8);  // refresh_frame_flags
  for (int i = 0; i < 3; ++i) {
    bw.Lit(0, 3);         // ref index
    bw.Bit(0);            // ref sign bias
  }
  bw.Bit(1);              // first "found previous reference" => no resolution
  return bw.Finish(compressed_len);
}

struct Event {
  int64_t t_ns;
  bool key;
  bool hidden;
  uint8_t refresh;
  size_t size;
  const char* label;
};

void RunScenario(const char* name, int W, int H, int64_t duration_ns,
                 const std::vector<Event>& events) {
  vp9_parser::Vp9HeaderParser parser;
  vp9_parser::Vp9LevelStats stats;
  stats.set_duration(duration_ns);
  stats.set_estimate_last_frame_duration(false);
  for (const Event& e : events) {
    std::vector<uint8_t> buf = e.key ? MakeKey(W, H, e.size)
                                    : MakeInter(e.hidden, e.refresh, e.size);
    bool ok = parser.ParseUncompressedHeader(buf.data(), buf.size());
    if (!ok) { printf("  [%s] parse failed for %s\n", name, e.label); return; }
    stats.AddFrame(parser, e.t_ns);
  }
  printf("SCENARIO %-28s WxH=%dx%d events=%zu | level=%d mlsr=%lld "
         "(=%.2f*P) mlps=%lld abr=%.2f mcs=%.1f cr=%.2f mad=%d mrf=%d\n",
         name, W, H, events.size(), (int)stats.GetLevel(),
         (long long)stats.GetMaxLumaSampleRate(),
         (double)stats.GetMaxLumaSampleRate() / (W * H),
         (long long)stats.GetMaxLumaPictureSize(),
         stats.GetAverageBitRate(), stats.GetMaxCpbSize(),
         stats.GetCompressionRatio(), stats.GetMinimumAltrefDistance(),
         stats.GetMaxReferenceFrames());
}

int64_t ms(int x) { return (int64_t)x * 1000000; }

}  // namespace

int main() {
  const int W = 256, H = 144;
  const int P = W * H;  // 36864 == LEVEL_1 max luma picture size
  const size_t SMALL = 32;   // tiny compressed frames (CR stays huge)
  const size_t ARF_BIG = 1200;

  // ---- Scenario A: mirror of test_stereo_left_right structure ----
  // 26 display slots on an 80 ms grid (0..2000 ms). Slots at 160 and 1120 ms
  // are superframe Blocks carrying [hidden full-P ARF (big)][shown small],
  // BOTH stamped with the slot time (current webm_info behavior).
  {
    std::vector<Event> ev;
    for (int k = 0; k < 26; ++k) {
      int t = k * 80;
      bool sf = (k == 2 || k == 14);
      if (k == 0 || k == 1)
        ev.push_back({ms(t), true, false, 0, 41, "key"});
      else if (sf) {
        ev.push_back({ms(t), false, true, 0x04, ARF_BIG, "ARF-in-SF"});
        ev.push_back({ms(t), false, false, 0x01, SMALL, "shown-in-SF"});
      } else {
        uint8_t ref = (k == 13 || k == 25) ? 0x02 : 0x01;
        ev.push_back({ms(t), false, false, ref, SMALL, "shown"});
      }
    }
    RunScenario("A shared-ts superframes (stereo-like)", W, H, ms(2080), ev);
  }

  // ---- Scenario B: the SAME 28 frames/sizes/masks as A, but the two hidden
  //      ARFs are stamped at their decode-ahead slot (one 80 ms cadence
  //      earlier) with distinct timestamps; arrival order stays non-decreasing.
  {
    std::vector<Event> ordered;
    ordered.push_back({ms(0), true, false, 0, 41, "key0"});
    ordered.push_back({ms(80), true, false, 0, 40, "key1"});
    ordered.push_back({ms(80), false, true, 0x04, ARF_BIG, "ARF1 moved to 80"});
    ordered.push_back({ms(160), false, false, 0x01, SMALL, "slot2 shown"});
    for (int k = 3; k <= 13; ++k)
      ordered.push_back({ms(k * 80), false, false,
                         (k == 13) ? 0x02 : 0x01, SMALL, "shown"});
    ordered.push_back({ms(1040), false, true, 0x02, ARF_BIG, "ARF2 moved to 1040"});
    ordered.push_back({ms(1120), false, false, 0x01, SMALL, "slot14 shown"});
    for (int k = 15; k <= 25; ++k)
      ordered.push_back({ms(k * 80), false, false, (k == 25) ? 0x02 : 0x01,
                         SMALL, "shown"});
    RunScenario("B same frames, ARFs decode-ahead ts", W, H, ms(2080), ordered);
  }

  // ---- Scenario C: adversarial single superframe with 8 full-P subframes
  //      at one timestamp, on a 22 fps displayed grid (22*P = 811008 <= L1
  //      luma limit 829440; grace limit 841881.6). A second lone hidden ARF
  //      at k=10 keeps the altref-distance gate well-defined. ----
  {
    std::vector<Event> ev;
    const int step_ms = 45;  // ~22.2 fps
    for (int k = 0; k < 45; ++k) {  // ~2.0 s of display slots
      int t = k * step_ms;
      if (k == 0) { ev.push_back({ms(t), true, false, 0, 200, "key"}); continue; }
      if (k == 10) { ev.push_back({ms(t), false, true, 0x04, ARF_BIG, "lone ARF"}); continue; }
      if (k == 22) {
        // one Block at t=990ms packs 8 full-resolution subframes (max count)
        for (int j = 0; j < 8; ++j)
          ev.push_back({ms(t), false, (j == 0), (uint8_t)(0x01 << (j % 8)),
                        j == 0 ? 2000 : 600, "burst-sub"});
      } else {
        ev.push_back({ms(t), false, false, 0x01, SMALL, "shown"});
      }
    }
    RunScenario("C 8-subframe burst @990ms shared ts", W, H, ms(2025), ev);
  }

  // ---- Scenario D: identical 8 burst frames but timestamps spread across
  //      the slot interval (back-to-back decode times 1 ms apart) ----
  {
    std::vector<Event> ev;
    const int step_ms = 45;
    for (int k = 0; k < 45; ++k) {
      int t = k * step_ms;
      if (k == 0) { ev.push_back({ms(t), true, false, 0, 200, "key"}); continue; }
      if (k == 10) { ev.push_back({ms(t), false, true, 0x04, ARF_BIG, "lone ARF"}); continue; }
      if (k == 22) {
        for (int j = 0; j < 8; ++j)
          ev.push_back({ms(t + j), false, (j == 0),
                        (uint8_t)(0x01 << (j % 8)), j == 0 ? 2000 : 600,
                        "burst-sub spread"});
      } else {
        ev.push_back({ms(t), false, false, 0x01, SMALL, "shown"});
      }
    }
    RunScenario("D same 8 burst frames +1ms spread", W, H, ms(2025), ev);
  }

  // ---- Scenario E: threshold boundary phase: 23 single frames at 40 ms
  //      spacing inside a peak window vs 22 (L1 grace boundary demo) ----
  {
    std::vector<Event> ev;
    for (int k = 0; k < 50; ++k) {
      int t = k * 40;  // 25 fps
      if (k == 0) ev.push_back({ms(t), true, false, 0, 200, "key"});
      else ev.push_back({ms(t), false, false, 0x01, SMALL, "shown"});
    }
    RunScenario("E 25fps single frames (phase boundary)", W, H, ms(2000), ev);
  }

  // ---- Scenario F: plain 45 ms grid (~22.22 fps average = 819,200 samples/s
  //      at P=36864, below LEVEL_1 limit 829,440), no bursts. Shows the
  //      inclusive 1 s window catching 23 frames (990 ms span) -> phase
  //      over-count vs the 1.5% grace (threshold 841,882). ----
  {
    std::vector<Event> ev;
    for (int k = 0; k < 50; ++k) {
      int t = k * 45;
      if (k == 0) ev.push_back({ms(t), true, false, 0, 200, "key"});
      else ev.push_back({ms(t), false, false, 0x01, SMALL, "shown"});
    }
    RunScenario("F plain 22.2fps 45ms grid (phase only)", W, H, ms(2250), ev);
  }

  return 0;
}
