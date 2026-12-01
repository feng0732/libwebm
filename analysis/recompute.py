#!/usr/bin/env python3
"""Recompute libwebm VP9 level statistics from vp9_audit JSON records.

This script independently replays the exact queue/window arithmetic of
common/vp9_level_stats.cc AddFrame() and reports the counts and time-window
relationships behind every headline number. It also evaluates alternative
accounting conventions so the report can separate real decode load from
timestamp/window rule artifacts.

Run:  python3 -I recompute.py stereo_audit.json [bbb_audit.json ...]
(use -I because the JSON inputs are parsed data, per the workspace untrusted
data guidance; the script only uses the stdlib.)
"""
import json
import sys
from collections import deque

NS_PER_S = 1_000_000_000
WINDOW_KEEP = NS_PER_S - 1  # code evicts while front.t < T - (1e9 - 1)

# Vp9LevelStats::Vp9LevelTable, copied verbatim from common/vp9_level_stats.cc
# (level enum value, luma_sample_rate, luma_picture_size, breadth,
#  avg_bitrate_kbps, cpb_kbits, compression_ratio, max_tiles,
#  min_altref_distance, max_ref_frames)
TABLE = [
    (10, 829440,     36864,    512,  200,   400, 2,  1,  4, 8),
    (11, 2764800,    73728,    768,  800,  1000, 2,  1,  4, 8),
    (20, 4608000,   122880,    960, 1800,  1500, 2,  2,  4, 8),
    (21, 9216000,   245760,   1344, 3600,  2800, 4,  2,  4, 8),
    (30, 20736000,   552960,   2048, 7200,  6000, 4,  4,  4, 8),
    (31, 36864000,   983040,   2752,12000, 10000, 4,  4,  4, 8),
    (40, 83558400,  2228224,   4160,18000, 16000, 4,  4,  4, 8),
    (41,160432128,  2228224,   4160,30000, 18000, 4,  4,  5, 6),
    (50,311951360,  8912896,   8384,60000, 36000, 6,  8,  6, 4),
    (51,588251136,  8912896,   8384,120000,46000, 8,  8, 10, 4),
    (52,1176502272, 8912896,   8384,180000,    0, 8,  8, 10, 4),
    (60,1176502272,35651584,  16832,180000,    0, 8, 16, 10, 4),
    (61,2353004544,35651584,  16832,240000,    0, 8, 16, 10, 4),
    (62,4706009088,35651584,  16832,480000,    0, 8, 16, 16, 4),
]
GRACE = 1.015


def replay_luma(records, key=lambda r: r['t_ns'], size=lambda r: r['width'] * r['height']):
    """Exact replica of the luma_window_ sliding sum in AddFrame."""
    win = deque()  # (t, size, rec)
    cur = 0
    best = -1
    best_at = None
    best_members = None
    trace = []
    for r in records:
        t, s = key(r), size(r)
        cutoff = t - WINDOW_KEEP
        while win and win[0][0] < cutoff:
            cur -= win[0][1]
            win.popleft()
        cur += s
        win.append((t, s, r['rec']))
        if cur > best:
            best = cur
            best_at = t
            best_members = list(win)
        trace.append((r['rec'], t, cur, len(win)))
    return best, best_at, best_members, trace


def replay_cpb(records, size=lambda r: r['sub_len']):
    """Exact replica of cpb_window_: keep last 4 AddFrame entries, sum sizes."""
    win = deque()
    cur = 0
    best = -1
    best_members = None
    for r in records:
        while len(win) > 3:
            cur -= win[0][1]
            win.popleft()
        s = size(r)
        win.append((r['t_ns'], s, r['rec']))
        cur += s
        if cur > best:
            best = cur
            best_members = list(win)
    return best, best_members


def altref_distance(records, hidden_field='altref_field'):
    """Replica of the altref distance counter over AddFrame order."""
    since = 0
    first = True
    min_d = None
    at = None
    seq = []
    for r in records:
        if r[hidden_field]:
            if not first:
                d = since
                if min_d is None or d < min_d:
                    min_d, at = d, r['t_ns']
            first = False
            since = 0
            seq.append((r['rec'], 'ALTREF', 0))
        else:
            since += 1
            seq.append((r['rec'], 'shown', since))
    return min_d, at, seq


def ref_or(records):
    acc = 0
    best_pop = 0
    best_acc = 0
    per_key = []
    for r in records:
        if r['key'] == 1:
            acc = 0
        else:
            acc |= r['refresh_flags']
            pop = bin(acc).count('1')
            if pop > best_pop:
                best_pop, best_acc = pop, acc
        per_key.append((r['rec'], r['key'], r['refresh_flags'], acc, bin(acc).count('1')))
    return best_pop, best_acc, per_key


def level_decision(mlsr, mlps, mlpb, abr, cpb_kb, cr, mct, mad, mrf):
    """Faithful replica of Vp9LevelStats::GetLevel() control flow, including
    the guarded level_index updates (level_index moves only when a metric's
    tightest row raises max_level) and the CPB scan that skips rows with
    max_cpb_size == 0."""
    level_index = 0
    max_level = 0  # LEVEL_UNKNOWN

    def scan(val, col, grace=False):
        nonlocal level_index, max_level
        for i, row in enumerate(TABLE):
            limit = row[col] * (GRACE if grace else 1.0)
            if val <= limit:
                if max_level < row[0]:
                    max_level = row[0]
                    level_index = i
                return
        # no row passes: the C++ loop simply ends without touching state

    scan(mlsr, 1, grace=True)
    scan(mlps, 2)
    scan(mlpb, 3)
    scan(abr, 4)
    # CPB loop: only rows with a defined (>0) CPB limit are eligible; the
    # first eligible row that passes breaks the scan.
    for i, row in enumerate(TABLE):
        if row[5] > 0 and cpb_kb <= row[5]:
            if max_level < row[0]:
                max_level = row[0]
                level_index = i
            break
    scan(mct, 7)
    scan(mrf, 9)  # table[0].max_ref_frames == 8 and mrf <= 8 -> always row 0
    gate_row = TABLE[level_index]
    if mad is not None and mad < gate_row[8]:
        return 0, level_index, f"UNKNOWN(altref<{gate_row[8]} at row {level_index})"
    if cr < gate_row[6]:
        return 0, level_index, f"UNKNOWN(cr<{gate_row[6]} at row {level_index})"
    return max_level, level_index, f"ok (gate row idx={level_index}, " \
                                   f"mad_req={gate_row[8]}, cr_req={gate_row[6]})"


def fmt_ns(ns):
    return f"{ns/1e9:.6f}s"


def analyze(path):
    d = json.load(open(path))
    recs = d['records']
    meta = d['meta']
    print("#" * 104)
    print(f"# {meta['file']}")
    print(f"# SegmentInfo Duration = {meta['info_duration_ns']} ns "
          f"({meta['info_duration_ns']/1e9:.3f} s); stats duration used = "
          f"{meta['used_duration_ns']/1e9:.3f} s")
    blocks = sorted(set(r['block'] for r in recs))
    sf_blocks = sorted(set(r['block'] for r in recs if r['sf'] > 0))
    n_sub = len(recs)
    n_hidden = sum(1 for r in recs if r['altref_field'] == 1)
    n_show = n_sub - n_hidden
    n_sf = sum(1 for r in recs if r['sub'] == 0 and r['sf'] > 0)
    idx_bytes = sum(r['sf_index_bytes'] for r in recs if r['sub'] == 0)
    payload_sub = sum(r['sub_len'] for r in recs)
    payload_block = sum(r['block_frame_len'] for r in recs if r['sub'] == 0)
    t0, t1 = recs[0]['t_ns'], recs[-1]['t_ns']
    print(f"# Matroska video blocks={len(blocks)}  superframe blocks={len(sf_blocks)} "
          f"at blocks {sf_blocks}")
    print(f"# VP9 subframes(AddFrame calls)={n_sub}  hidden(show_frame=0/altref)={n_hidden} "
          f" displayed(show_frame=1)={n_show}  superframe indices={n_sf}")
    print(f"# timestamp span of subframes: {fmt_ns(t0)} .. {fmt_ns(t1)} "
          f"(span {(t1-t0)/1e9:.3f} s)")
    print(f"# compressed bytes: sum(subframe sizes)={payload_sub}  "
          f"sum(Block::Frame lengths)={payload_block}  "
          f"superframe-index trailer bytes excluded from stats={idx_bytes}")

    # --- Current production rule: all subframes, shared block timestamp ---
    best, best_at, members, trace = replay_luma(recs)
    print("\n== Luma sample-rate window (CURRENT webm_info path: every subframe, "
          "block timestamp) ==")
    print(f"  max_luma_size_ = {best} samples  (parser/GetMaxLumaSampleRate reports {d['stats']['mlsr']})")
    print(f"  peak reached at T={fmt_ns(best_at)}; window retained {len(members)} entries:")
    print("    rec  t(ms)  WxH      samples   kind")
    for t, s, rid in members:
        r = recs[rid]
        kind = "HIDDEN altref" if r['altref_field'] else "displayed"
        print(f"    {rid:>3} {t/1e6:>7.1f} {r['width']}x{r['height']:<5} {s:>9}  {kind} "
              f"(block {r['block']}, sub {r['sub']}/{r['subcount']})")
    oldest = members[0][0]
    print(f"  window time relationship: oldest={fmt_ns(oldest)} newest={fmt_ns(best_at)} "
          f"span={(best_at-oldest)/1e9:.6f} s; eviction cutoff at peak T-999999999 = "
          f"{fmt_ns(best_at-WINDOW_KEEP)} (entries with t < cutoff evicted)")

    # --- Display-only convention ---
    disp = [r for r in recs if r['altref_field'] == 0]
    b_disp, at_disp, mem_disp, _ = replay_luma(disp)
    print(f"\n== Alternative: displayed subframes only (exclude {n_hidden} hidden ARFs) ==")
    print(f"  peak = {b_disp} samples = {b_disp/recs[0]['width']/recs[0]['height']:.2f} "
          f"x picture size; peak at {fmt_ns(at_disp)}; entries={len(mem_disp)}")

    # --- Block-level convention (one AddFrame per Matroska block, first subframe) ---
    block_recs = []
    seen = set()
    for r in recs:
        if r['block'] not in seen:
            seen.add(r['block'])
            block_recs.append(r)
    b_blk, at_blk, mem_blk, _ = replay_luma(block_recs)
    print(f"== Alternative: block-level (one entry per Block, as the unit-test "
          f"walker calls AddFrame) ==")
    print(f"  peak = {b_blk} samples = {b_blk/recs[0]['width']/recs[0]['height']:.2f} "
          f"x picture size; peak at {fmt_ns(at_blk)}; entries={len(mem_blk)}")

    # --- Whole-stream average decode luma rate ---
    pic = recs[0]['width'] * recs[0]['height']
    dur_s = meta['used_duration_ns'] / NS_PER_S
    print(f"\n== Whole-stream averages (pic size {pic}) ==")
    print(f"  all subframes luma samples total = {n_sub*pic} over duration {dur_s:.3f}s "
          f"-> {n_sub*pic/dur_s:,.0f} samples/s")
    print(f"  displayed only luma total        = {n_show*pic} over duration {dur_s:.3f}s "
          f"-> {n_show*pic/dur_s:,.0f} samples/s")
    print(f"  timestamp span {((t1-t0)/NS_PER_S):.3f}s: all -> {n_sub*pic/((t1-t0)/NS_PER_S):,.0f}"
          f" samples/s; displayed -> {n_show*pic/((t1-t0)/NS_PER_S):,.0f}")

    # --- CPB ---
    cpb_best, cpb_mem = replay_cpb(recs)
    print("\n== CPB window (CURRENT: queue of last 4 AddFrame subframes, count-based) ==")
    print(f"  max_cpb_size_ = {cpb_best} bytes -> {cpb_best/125:.3f} kbits "
          f"(tool reports {d['stats']['mcs_kbits']})")
    print("  winning 4-subframe window:")
    for t, s, rid in cpb_mem:
        r = recs[rid]
        print(f"    rec {rid:>3} t={t/1e6:>7.1f}ms sub_len={s:>5} "
              f"altref={r['altref_field']} block={r['block']} sub={r['sub']}")
    cpb_disp, cpb_mem_disp = replay_cpb(disp)
    print(f"  display-only 4-frame CPB proxy = {cpb_disp/125:.3f} kbits")

    # --- Bitrate / CR ---
    abr = payload_sub / dur_s / 125.0
    u_all = sum(r['width']*r['height']*r['bit_depth']*3//2 for r in recs)
    u_disp = sum(r['width']*r['height']*r['bit_depth']*3//2 for r in disp)
    cr_cur = u_disp / (payload_sub * 8)
    cr_all = u_all / (payload_sub * 8)
    print("\n== Average bitrate / compression ratio ==")
    print(f"  total_compressed_size_ (sum sub_len) = {payload_sub} B")
    print(f"  ABR current = {payload_sub}/{dur_s:.3f}/125 = {abr:.4f} kbps "
          f"(tool reports {d['stats']['abr_kbps']})")
    abr_block = payload_block / dur_s / 125.0
    print(f"  ABR if Block::Frame lengths used (incl. index trailers) = {abr_block:.4f} kbps")
    print(f"  uncompressed bits: displayed-only numerator (current code) = {u_disp:,} "
          f"({n_show} frames YUV420 8-bit)")
    print(f"  uncompressed bits: all subframes numerator              = {u_all:,} "
          f"({n_sub} frames)")
    print(f"  CR current (U_displayed / C_all*8) = {cr_cur:.4f} (tool {d['stats']['cr']:.6f})")
    print(f"  CR all-frames (U_all / C_all*8)     = {cr_all:.4f}")

    # --- Altref distance ---
    mad, at, _ = altref_distance(recs)
    mad_blk, at_blk, _ = altref_distance(block_recs)
    print("\n== Altref distance ==")
    print(f"  production subframe sequence: min distance={mad} at {fmt_ns(at)} "
          f"(tool mad={d['stats']['mad']})")
    print(f"  block-level sequence (unit-test path): min distance={mad_blk} "
          f"at {fmt_ns(at_blk)} (test expects 11 for stereo / 9 for bbb)")

    # --- Ref frames ---
    mrf, acc, pk = ref_or(recs)
    print(f"\n== Reference-frame accumulator ==")
    print(f"  max popcount(OR refresh_frame_flags since key) = {mrf} "
          f"(acc=0b{acc:08b}, tool mrf={d['stats']['mrf']})")

    # --- Level decision ---
    lvl, li, note = level_decision(d['stats']['mlsr'], d['stats']['mlps'],
                                   d['stats']['mlpb'], abr, cpb_best/125,
                                   cr_cur, d['stats']['mct'], mad, mrf)
    print("\n== GetLevel() replica (production numbers) ==")
    print(f"  -> level enum {lvl} ({note}); tool GetLevel={d['stats']['level']}")
    # per-metric tightest rows
    def tightest(val, col, grace=False):
        for i, row in enumerate(TABLE):
            lim = row[col] * (GRACE if grace else 1.0)
            if val <= lim:
                return row[0], i, row[col]
        return None, len(TABLE)-1, TABLE[-1][col]
    for name, val, col, g in [("mlsr", d['stats']['mlsr'], 1, True),
                              ("mlps", d['stats']['mlps'], 2, False),
                              ("mlpb", d['stats']['mlpb'], 3, False),
                              ("abr", abr, 4, False),
                              ("cpb", cpb_best/125, 5, False),
                              ("tiles", d['stats']['mct'], 7, False),
                              ("mrf", mrf, 9, False)]:
        lv, i, lim = tightest(val, col, g)
        print(f"  {name:6}={val:>14,.3f}  tightest row idx={i:2} level={lv} limit={lim:,.0f}"
              f"{' (x1.015 grace)' if g else ''}")
    lv_cr, i_cr, _ = tightest(cr_cur, 6)
    lv_ad, i_ad, _ = tightest(mad, 8)
    print(f"  cr={cr_cur:.2f} tightest row level={lv_cr} (table col); "
          f"mad={mad} tightest row level={lv_ad}")
    return d


if __name__ == "__main__":
    for p in sys.argv[1:]:
        analyze(p)
