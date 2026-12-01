#!/bin/bash
# Reproduce every number cited in libwebm-vp9-hidden-frames.md.
# Run from the repository root:  bash analysis/reproduce.sh
# Requires: g++, python3 (stdlib only), and the existing build/ tree
# (build/webm_info is built by `ninja -C build webm_info`).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
AN="$ROOT/analysis"
TD="$ROOT/testing/testdata"
CXX="${CXX:-g++}"

echo "== [1/5] build webm_info =="
ninja -C "$ROOT/build" webm_info >/dev/null

echo "== [2/5] build audit harnesses (real Vp9HeaderParser + Vp9LevelStats) =="
$CXX -std=c++11 -O2 -I"$ROOT" -I"$ROOT/webm_parser/include" \
  "$AN/vp9_audit.cc" "$ROOT/common/vp9_header_parser.cc" \
  "$ROOT/common/vp9_level_stats.cc" "$ROOT/build/libwebm.a" -lpthread \
  -o "$AN/vp9_audit"
$CXX -std=c++11 -O2 -I"$ROOT" -I"$ROOT/webm_parser/include" \
  "$AN/testpath_audit.cc" "$ROOT/common/vp9_header_parser.cc" \
  "$ROOT/common/vp9_level_stats.cc" "$ROOT/build/libwebm.a" -lpthread \
  -o "$AN/testpath_audit"
$CXX -std=c++11 -O2 -I"$ROOT" \
  "$AN/synth_peak.cc" "$ROOT/common/vp9_header_parser.cc" \
  "$ROOT/common/vp9_level_stats.cc" -o "$AN/synth_peak"

echo "== [3/5] run production-path audit (superframe split, shared block ts) =="
"$AN/vp9_audit" "$TD/test_stereo_left_right.webm" > "$AN/stereo_audit.json"
"$AN/vp9_audit" "$TD/bbb_480p_vp9_opus_1second.webm" > "$AN/bbb_audit.json"
"$AN/testpath_audit" "$TD/test_stereo_left_right.webm" > "$AN/testpath_stereo.txt"
"$AN/testpath_audit" "$TD/bbb_480p_vp9_opus_1second.webm" > "$AN/testpath_bbb.txt"
"$AN/synth_peak" > "$AN/synth_output.txt"

echo "== [4/5] independent Python replay of the window/CPB/bitrate rules =="
python3 -I "$AN/recompute.py" "$AN/stereo_audit.json" "$AN/bbb_audit.json" \
  > "$AN/recompute_output.txt"
grep -E "^  -> level|max_luma_size_|max_cpb_size_|ABR current|CR current|min distance|max popcount" \
  "$AN/recompute_output.txt"

echo "== [5/5] upstream unit tests (expect 3 + 4 passed) =="
LIBWEBM_TEST_DATA_PATH="$TD" "$ROOT/build/vp9_level_stats_tests" 2>&1 | tail -2
LIBWEBM_TEST_DATA_PATH="$TD" "$ROOT/build/vp9_header_parser_tests" 2>&1 | tail -2

echo "Done. Evidence in $AN (see recompute_output.txt, synth_output.txt,"
echo "testpath_*.txt, webm_info_*.txt)."
