# libwebm VP9 隐藏帧（超帧子帧）与等级统计分析报告

- 分析日期：2026-12-01
- 代码快照：仓库 `task/311` 分支，HEAD `1f79514`（`mkvmuxer: fix UAF in Cluster::QueueOrWriteFrame`，单提交快照）
- 分析对象：超帧（VP9 superframe）解析代码 `webm_info.cc` / `common/libwebm_util.cc`，等级统计代码 `common/vp9_level_stats.{h,cc}`，VP9 头解析 `common/vp9_header_parser.{h,cc}`，以及随仓测试 `common/vp9_level_stats_test.cc`
- 实测样本：`testing/testdata/test_stereo_left_right.webm`（256×144，12.5 fps 显示网格，2.08 s）、`testing/testdata/bbb_480p_vp9_opus_1second.webm`（854×480，24 fps 网格，1.008 s，含 Opus 音轨）——两个文件都各含 2 个 VP9 超帧
- 方法：逐行静态分析 → 用**真实** `Vp9HeaderParser` + **真实** `Vp9LevelStats` 构建审计工具逐子帧落记录（`analysis/vp9_audit.cc`）→ 用独立 Python 脚本逐行复算窗口/队列/比特率规则（`analysis/recompute.py`）→ 用手工构造但被真实解析器接受的 VP9 头做合成场景实验（`analysis/synth_peak.cc`）→ 复跑上游单元测试
- 所有关键数字均有可复算产物，见 `analysis/` 目录与第 9 节命令。复算脚本与审计工具是本次分析新增的辅助文件，未修改任何 libwebm 源码。

---

## 1. 结论摘要

1. **生产工具路径在方向上正确地把隐藏帧计入了解码负载。** `webm_info` 会解析 VP9 超帧索引并把每个子帧交给 `Vp9LevelStats::AddFrame`；`show_frame=0`（代码中记为 `altref()`）的隐藏交替参考帧（AltRef/ARF）以**完整编码分辨率**进入亮度样本率窗口、以**真实子帧字节数**进入平均码率与 CPB 窗口、其 `refresh_frame_flags` 进入参考帧槽位统计。因此"显示帧率 = 解码工作量"的等号在当前工具路径里**没有**被直接使用——统计的最小单位是超帧切分后的解码子帧，而不是 Matroska Block 或显示帧。

2. **但所有子帧共享同一个 Block 时间戳，时间窗口是"容器时间戳窗"而不是"子帧解码时刻窗"。** 同一显示时刻（同一个 Block）打包的多个子帧在亮度窗口里被同时累加、同时进出窗口；峰值对超帧打包方式、窗口包含边界和时间网格相位敏感。代码用一个 1.5% 的固定 grace 只补偿单帧时间网格的整数量化，**不覆盖**多子帧同刻突发造成的峰值叠加。

3. **两个随仓样本的等级结论在所有记账口径下都稳健，不存在被隐藏帧掩盖的真实超限。**
   - `test_stereo_left_right.webm`：生产路径输出 **VP9 Level 1（枚举 10）**，`mlsr=552,960`（=15×36,864）、`abr=42.03 kbps`、`mcs=47.816 kbits`、`cr=131.56`、`mad=12`、`mrf=3`。所有指标相对 Level 1 限值均有充足余量（亮度项恰好压在"15 帧/窗"，但限值为 22.5 帧当量）。
   - `bbb_480p_vp9_opus_1second.webm`：生产路径输出 **VP9 Level 3（枚举 30）**，`mlsr=10,657,920`（=26×409,920）。绑定等级的是亮度样本率/图像尺寸：即便按"仅显示帧"口径 `mlsr=9,838,080`（=24P），仍高于 Level 2.1 的 9,216,000、落在 Level 3 区间，因此 **L3 是真实解码负载决定的结论，不依赖隐藏帧计数**。

4. **单元测试断言的数字与生产工具路径对同一文件的输出不一致，且测试路径本身有帧长统计缺陷。** `vp9_level_stats_test` 的 `ProcessTheFrames()` **不切超帧**，并且复用的 `data_len` 只在缓冲区扩容时更新（`vp9_level_stats_test.cc:92-95`），导致后续每个帧传给解析器/统计类的 `frame_size` 都是"历史最大 Block 长度"。复刻该测试路径得到：stereo 被计数的帧长总和 68,878 B，而真实 Block 载荷总和仅 10,940 B（**虚高 6.30×**）；bbb 为 56,089 B vs 10,104 B（**5.55×**）。这精确复现了测试期望值 `Level=11 / abr=264.032333 / mcs=147.136 / cr=19.267458 / mad=11`（stereo）和 `Level=30 / abr=447.093946 / mcs=118.464 / cr=241.176701 / mad=9`（bbb）。其中 stereo 测试断言的 **Level 1.1 完全由帧长虚高抬升的 ABR（264 > Level 1 的 200 kbps）造成**；用正确帧长走同一"块级不切分"路径 ABR 约 42 kbps，结论应为 Level 1，与 `webm_info` 一致。

5. **统计规则本身可以制造与真实超限无关的等级偏差。** 合成实验（真实统计类）表明：一个平均速率合规的 45 ms 等间隔流（22.22 fps，平均 819,200 samples/s < Level 1 限值 829,440），仅因 1 秒滑动窗的包含边界（23 帧横跨 990 ms）就得到 `mlsr=847,872`，超过 1.5% grace 后的比较阈值 841,881.6，亮度项会把等级抬到 Level 1.1（场景 F）。反过来，一个单 Block 打包 8 个全分辨率子帧的突发使 `mlsr=1,105,920=30P`、等级变 11（场景 C）：其中比常规网格多出的 7 个帧当量是**真实的解码工作**，而"30P"这一具体峰值计数里同时含有共享时间戳与窗口相位的**规则成分**。

6. **工具入口存在门控陷阱。** `webm_info -vp9_level -i <file>`（帮助文本 advertised 的用法）不会执行任何帧解析：等级统计流水线嵌套在 `-blocks`（`webm_info.cc:885`）与 `-codec_info`（`webm_info.cc:982`）两个输出开关之内。单独使用 `-vp9_level` 时输出 `VP9 Level:0` 与 `mlsr:0 ... cr:-nan ... mad:-1`，即 `LEVEL_UNKNOWN` 的全零状态，容易被误读为"该流是 Level 0"。必须使用 `-blocks -codec_info -vp9_level`（或 `-all`）才会得到第 3 节的数字。

7. **总判断：现有统计对仓内两个样本足以支持（且独立复算可验证）当前等级结论；但作为面向任意含超帧/AltRef/可变帧率/高色深流的 VP9 等级合规判定，证据链不充分。** 主要短板不是 `GetLevel()` 的合取判定逻辑（经逐路径核对，其 altref/CR 门槛锚定的是最终绑定等级行，逻辑自洽），而是输入统计的时间语义、窗口/grace 近似、CPB/CR/参考帧口径，以及"超帧解析无测试 + 测试桩帧长缺陷 + 工具开关门控"造成的验证分裂。第 8、9 节给出可复算关系与按优先级排列的修正建议。

---

## 2. 代码路径与数据流

### 2.1 生产工具路径（`webm_info`）

```
main()                                                 webm_info.cc:1142
  └─ 遍历 Segment 的 Cluster
       └─ OutputCluster()                               webm_info.cc:839
            └─ 仅当 options.output_blocks 时遍历 BlockEntry   :885
                 time_ns = block->GetTime(&cluster)     :912   ← Block 时间戳（ns）
                 for i in block->GetFrameCount():      :990   ← Matroska lacing/多帧
                   frame.Read(reader, data)
                   仅当 options.output_codec_info:     :982
                     PrintVP9Info(data, frame.len, time_ns,
                                 stats, parser, level_stats)  :1034
                          │
                          ├─ ParseSuperframeIndex(data,size,sizes,&count)  :704 → :669
                          └─ do {                                    :711-780
                               parser.ParseUncompressedHeader(data, frame_length)  :719
                               level_stats->AddFrame(*parser, time_ns)   :721  ★同一 time_ns
                               stats->window.push(time_ns); ++stats->frames        :738-739
                               altref/显示计数与最小 AltRef 距离          :741-753
                               打印 packed[i] / key / altref / size
                               if (count>0) { data += sizes[i]; size -= sizes[i]; } :776-777
                             } while (i < count)
  └─ level_stats.set_duration(segment->GetInfo()->GetDuration())  :1320
  └─ level_stats.GetLevel() / Get*() 打印              :1321-1332
```

要点：

- `Vp9LevelStats` 类本身**没有超帧概念**；它的契约是"每个已解析帧调用一次 `AddFrame`，`time_ns` 是该帧起始时间"（`vp9_level_stats.h:95-97`）。超帧切分是调用方 `webm_info` 的责任。
- 仓库里另有一个更严谨的超帧解析器 `libwebm::ParseVP9SuperFrameIndex`（`common/libwebm_util.cc:27-96`，返回 `Ranges` 并做子帧越界校验），但它只被 `m2ts/webm2pes.cc:443` 使用；**等级统计路径用的是 `webm_info.cc` 内的静态副本** `ParseSuperframeIndex`，两者解析的二进制格式相同，健壮性不同（见 3.2）。
- `Vp9LevelStats` 的唯一消费方是 `webm_info.cc`；单元测试通过自己的 walker 直接驱动它。

### 2.2 单元测试路径（`vp9_level_stats_test`）

`Vp9LevelStatsTests::ProcessTheFrames()`（`common/vp9_level_stats_test.cc:63-108`）遍历同样的 Cluster/Block，但：

- 对每个 `Block::Frame` 只调用一次 `parser_.ParseUncompressedHeader(&data[0], data_len)` 然后 `stats_.AddFrame(parser_, time_ns)`（`:97-98`），**不调用 `ParseSuperframeIndex`、不切子帧**。对超帧 Block，解析的是超帧第一个子帧（即隐藏 ARF）的头，`parser.frame_size()` 却被传入整个缓冲区长度。
- 缓冲区/长度复用存在缺陷（` :92-95`）：

  ```cpp
  std::vector<uint8_t> data;
  size_t data_len = 0;
  ...
  if (static_cast<size_t>(frame.len) > data.size()) {
    data.resize(frame.len);
    data_len = static_cast<size_t>(frame.len);   // 只有扩容时才更新
  }
  frame.Read(&reader, &data[0]);
  parser_.ParseUncompressedHeader(&data[0], data_len);  // 可能是历史最大长度
  stats_.AddFrame(parser_, time_ns);
  ```

  向量只增不缩；一旦遇到最大的超帧 Block（stereo 的 4598 B、bbb 的 3702 B），此后所有更小帧都以该历史最大长度作为 `frame_size` 进入统计。

### 2.3 VP9 头里"隐藏/显示"的判定

`Vp9HeaderParser::ParseUncompressedHeader`（`common/vp9_header_parser.cc:36-115`）按 VP9 非压缩头语法读位：

```cpp
show_existing_frame_ = ReadBit();        // :52
if (show_existing_frame_) return true;   // :53-54  ← 早返回，多数成员保持默认
key_    = !ReadBit();                    // :56  frame_type=0 → 关键帧
altref_ = !ReadBit();                    // :57  show_frame=0 → altref_=1（隐藏帧）
```

即本代码库的 `altref()` 实际等价于 VP9 语法的 **`show_frame == 0`（非显示帧，含交替参考帧）**；它不是通过编码器 ABI 的"altref 包"标志得到的。对本次两个样本，超帧内第一个子帧 `show_frame=0`（大体积 ARF），第二个子帧 `show_frame=1`（小体积显示帧），与 libvpx/WebM 常见的"ARF + 跟随显示帧"打包方式一致。

注意 `SetFrame()`（`:14-34`）重置了大部分字段但**不重置 `width_/height_/column_tiles_` 等**；同一 parser 跨帧复用时，VP9 中"分辨率未变则省略分辨率语法"的帧（` :100-112`，三个 reference 检查位中首个为 1 即 `found=true` 而跳过 `ParseFrameResolution`）会沿用上一帧解析出的尺寸——对本批恒定分辨率样本结果正确，但这是隐式依赖。

---

## 3. 超帧格式与实测计数（可复算）

### 3.1 格式规则（与两份解析器一致）

VP9 超帧把至多 8 个 VP9 帧顺序拼接，索引放在载荷尾部。`webm_info.cc:669-694` 的判定：

1. 末字节为 marker `M = data[data_sz-1]`；`(M & 0xE0) == 0xC0` 表示存在超帧索引。
2. 子帧数 `frames = (M & 0x07) + 1`（1–8）。
3. 每个长度字段字节数 `mag = ((M >> 3) & 0x03) + 1`（1–4）。
4. 索引区总长 `index_sz = 2 + mag*frames`：布局为 `[起始 marker（与末字节同值）][frames×mag 个小端长度][末尾 marker M]`。
5. 要求 `data_sz >= index_sz` 且 `data[data_sz-index_sz] == M`，然后从 `data_sz-index_sz+1` 起读各子帧长度；子帧数据区为 `data[0 .. data_sz-index_sz)`，各 `sizes[i]` 之和应等于 `data_sz-index_sz`。

`webm_info` 版与 `libwebm_util` 版的差异：后者校验"子帧长度不超过剩余数据"并通过 `error` 出参报告失败；前者在索引校验失败时令 `count=0`，于是外层把**整个 Block 载荷当作单个 VP9 帧**解析（`webm_info.cc:712`），且循环内仅有 `frame_length > size` 的粗检查（`:713-718`，注意此处 `size` 是随切分递减的剩余长度）。对本批文件两种解析器结论一致。

### 3.2 四个实测超帧的逐字节复核

| 文件 | Block# | Block 时间戳 | 末 marker | frames | mag | index_sz | 声明子帧长度 | 校验：Σ子帧 + index = Block 长度 |
|---|---:|---:|---:|---:|---:|---:|---|---|
| stereo | 2 | 160 ms | `0xC9` | 2 | 2 | 6 | `[1108, 21]` | 1129 + 6 = **1135** ✓（`testpath_stereo.txt` 中 block 2 `frame.len=1135`） |
| stereo | 14 | 1120 ms | `0xC9` | 2 | 2 | 6 | `[4080, 512]` | 4592 + 6 = **4598** ✓ |
| bbb | 1 | 49 ms | `0xC9` | 2 | 2 | 6 | `[750, 32]` | 782 + 6 = **788** ✓ |
| bbb | 11 | 465 ms | `0xC9` | 2 | 2 | 6 | `[3519, 177]` | 3696 + 6 = **3702** ✓ |

`0xC9` 的位含义：`1100 1001` → 前缀 `110`、`mag 字段=(0b10>>…)`：`((0xC9>>3)&0x3) = (0x19 & 0x3)=1` → mag=2；`(0xC9&0x7)=1` → frames=2。每个索引的 6 字节例如 stereo block 14 尾部为 `C9 F0 0F 00 02 C9`（长度 4080=`0x0FF0` 小端 `F0 0F`；512=`0x0200` 小端 `00 02`；首尾 marker）。

### 3.3 计数与时间窗口总表

| 量 | stereo | bbb | 说明 |
|---|---:|---:|---|
| SegmentInfo Duration | 2,080,000,000 ns（2.08 s） | 1,008,000,000 ns（1.008 s） | `SegmentInfo::GetDuration()` 已乘 TimecodeScale（两文件均 1,000,000，即 1 ms 单位） |
| Track DefaultDuration | 80,000,000 ns（12.5 fps） | 41,666,666 ns（≈24 fps） | 显示槽位网格 |
| 视频 Block 数（显示槽位） | 26（时间戳 0,80,…,2000 ms，步长 80） | 24（7,49,90,…,965 ms，步长 ≈41.7） | 每 Block 一个显示时刻 |
| 超帧 Block 数 | 2（block 2、14） | 2（block 1、11） | 各含 2 子帧 |
| **AddFrame 调用数 = VP9 解码子帧数 N** | **28** | **26** | 审计 JSON `records` 长度 |
| 隐藏帧（`altref()=1`，show_frame=0） | 2（rec 2@160ms 1108B；rec 15@1120ms 4080B） | 2（rec 1@49ms 750B；rec 12@465ms 3519B） | 均为超帧第 0 子帧，且是大包 |
| 显示子帧（show_frame=1） | 26 | 24 | 含超帧内第 1 子帧（21/512 B；32/177 B） |
| 超帧索引尾字节（统计不计入） | 12 B | 12 B | 2×6 B |
| Σ 子帧 `sub_len`（= `total_compressed_size_` 输入） | **10,928 B** | **10,092 B** | 与工具 ABR 反算一致 |
| Σ Block::Frame 长度（含索引） | 10,940 B | 10,104 B | 测试路径 `frame.len` 之和 |
| **隐藏 ARF 字节占子帧载荷比** | **(1108+4080)/10928 = 47.5%** | **(750+3519)/10092 = 42.3%** | 近半压缩数据属于不显示的解码帧 |
| 子帧时间戳跨度 | 0–2000 ms（2.000 s） | 7–965 ms（0.958 s） | 全部子帧时间戳等于所属 Block |

工具自带的 `-frame_stats` 报告与上述计数互相印证：

- stereo：`Actual fps:13.4615` = 28 / 2.08；`Displayed fps:12.5` = 26 / 2.08；`Maximum Window:0.12-1.12 seconds Window fps:15`。
- bbb：`Actual fps:25.7937` = 26 / 1.008；`Displayed fps:23.8095` = 24 / 1.008；`Maximum Window:0-0.965 seconds Window fps:26`。

注意 `webm_info.cc:1298-1303` 的 fps 分母是 `GetDuration() / kNanosecondsPerSecond`，而 `kNanosecondsPerSecond` 在 `common/webm_constants.h:14` 是 `double 1e9`，所以是浮点除法（不是整数截断）。

---

## 4. 隐藏帧与显示帧分别进入哪些统计

### 4.1 亮度样本率（`max_luma_size_` → `GetMaxLumaSampleRate()`）

**代码规则**（`vp9_level_stats.cc:42-64`）：

```cpp
const int64_t luma_picture_size = width * height;        // 编码分辨率，不是 display_*
...
while (!luma_window_.empty() &&
       luma_window_.front().first <
           (time_ns - (kNanosecondsPerSecondi - 1))) {  // 淘汰 t < T-999,999,999
  current_luma_size_ -= luma_window_.front().second;
  luma_window_.pop();
}
current_luma_size_ += luma_picture_size;
luma_window_.push(std::make_pair(time_ns, luma_picture_size));
if (current_luma_size_ > max_luma_size_) {
  max_luma_size_ = current_luma_size_;
  max_luma_end_ns_ = luma_window_.back().first;
}
```

形式化：事件序列 `e_i=(t_i, P_i)`（每个子帧一个，`P_i=w_i·h_i`）。处理 `e_i` 后窗口保留 `W_i={j≤i : t_j ≥ t_i-999,999,999}`（队列按到达序；同超帧子帧 `t` 相同），`M_luma = max_i Σ_{j∈W_i} P_j`。`GetMaxLumaSampleRate()` 直接返回 `M_luma`（` :223`），与等级表 `max_luma_sample_rate`（samples/s）直接比较——**"每秒"靠窗口≈1 s 隐式成立，代码不做除法归一**。

隐藏帧与显示帧**无差别**地按各自 `P_i` 入窗（ARF 与显示帧同分辨率）；同一超帧的多个子帧以相同 `t` 同时入窗。

**实测峰值与窗口组成（独立复算与真实类输出逐位一致）：**

| 口径 | stereo `M_luma` | 峰值时刻/成员 | bbb `M_luma` | 峰值时刻/成员 |
|---|---:|---|---:|---|
| **生产路径：全部子帧、共享 Block 时间戳（工具实际值）** | **552,960 = 15.00 P**（P=36,864） | T=1120 ms；窗内 15 条：t=160…1120 ms 的 13 个显示槽位 + 两个隐藏 ARF（@160、@1120）；最旧 160 ms、最新 1120 ms，跨度 960 ms；淘汰 cutoff=120 ms | **10,657,920 = 26.00 P**（P=409,920） | T=965 ms；整段 26 子帧全部在窗（最旧 7 ms，cutoff=−35 ms），跨度 958 ms |
| 仅显示子帧（剔除 2 个 ARF） | 479,232 = 13.00 P | T=960 ms 处 13 条（0/80 ms 两个关键帧 + 160…960 十一个槽） | 9,838,080 = 24.00 P | T=965 ms，24 条 |
| 块级（每 Block 一次 AddFrame，即单元测试路径的亮度口径） | 479,232 = 13.00 P | 同上 | 9,838,080 = 24.00 P | 同上（**与测试期望的 mlsr 完全相等**） |
| 全时长平均（Σ全部子帧 P / Duration） | 103,2192/2.08 s → **496,246 样本/s** | — | 10,657,920/1.008 s → **10,573,333 样本/s** | — |
| 显示帧全时长平均 | 958,464/2.08 → **460,800 = 12.5 fps × P** | 与 DefaultDuration 精确一致 | 9,838,080/1.008 → **9,760,000 ≈ 23.81 fps × P** | 与 Displayed fps 一致 |

解读：

- stereo 生产峰值 15P 比显示/块级 13P 多 2 个帧当量（+15.38%），增量正好是落入同一峰值窗的两个隐藏 ARF（它们相距 960 ms，恰好同时被 `T=1120 ms` 的尾窗覆盖）。bbb 增量是整段 2 个 ARF（+8.33%）。
- 这正是头注释（`vp9_level_stats.h:172-178`）所述设计意图：等级表的亮度样本率要把 AltRef 开销算进去，参考公式 `MaxLumaSampleRate = (ExampleFrameRate + ExampleFrameRate/MinimumAltrefDistance) × MaxLumaPictureSize`。**把隐藏帧计入解码负载是正确且必要的**——ARF 是完整编码帧，解码器必须做熵解码与重建，而且实测 ARF 恰是体积最大的帧。
- 但 1.5% grace（`max_luma_sample_rate_grace_percent_=1.5`，`GetLevel` 中仅对亮度限值乘 `1.015`，`vp9_level_stats.cc:139-143`）只针对"单帧时间网格下滑动窗可能多抓帧"的整数相位问题（注释明说 levels 1–4 的 `ExampleFrameRate/MinAltrefDistance` 非整数）。它**没有**针对超帧共享时间戳的多子帧叠加：stereo 隐藏帧带来的窗口增量是 +15.4%，远超 grace；合成场景 F 显示纯网格相位偏差就可达 +2.22%（见第 6 节）。

### 4.2 压缩数据量：平均码率、CPB、压缩比

**(a) 累计压缩字节与平均码率。** `total_compressed_size_ += parser.frame_size()`（`:51`）。生产路径中 `parser.frame_size()` 是本次 `ParseUncompressedHeader` 传入的长度：超帧子帧为索引声明的 `sizes[i]`（`webm_info.cc:719` → `vp9_header_parser.cc:19`），非超帧为整个 Block 帧长。因此：

- 统计的是**全部解码子帧的压缩字节（含隐藏 ARF）**，方向正确（码率是编码流的实际数据量，与是否显示无关）。
- 超帧索引尾字节（每超帧 6 B）不属于任何子帧，**被排除**在 `total_compressed_size_` 之外（两文件各少计 12 B，影响 <0.12%）；Matroska/EBML 开销本来就不计（正确）。
- `GetAverageBitRate()`（`:233-247`）：分母优先用 `set_duration()` 的值（`webm_info` 总是设置为 SegmentInfo Duration）；否则用 `end_ns_-start_ns_`；当 `estimate_last_frame_duration_`（默认 true）且未设 duration 或 duration ≤ 首尾时间差时，按 `(end-start)/1e9/(displayed_frames-1)` 补一个末帧间隔。换算 `/125` 即 B/s → kbps（1 kbps=1000 bit/s，1 B=8 bit ⇒ B/s /125 = kbps）。

| ABR 口径 | stereo | bbb |
|---|---:|---:|
| **工具生产路径（子帧字节 / Segment Duration）** | **42.030769 kbps**（10,928 B / 2.08 s） | **80.095238 kbps**（10,092 B / 1.008 s） |
| 若用 Block 帧长（含 12 B 索引） | 42.0769 | 80.1905 |
| 单元测试路径（stale `data_len` 计数 68,878 / 56,089 B，未设 duration + 末帧估计，分母 2.08696 s） | **264.032333**（测试期望 264.03233333333333） | **447.093946**（测试期望 447.09394572025053） |
| 单元测试 `SetDuration` 用 2.08 s | 264.915385（测试期望 264.9153846153846） | — |

`webm_info` 路径下两文件的 Segment Duration 都严格大于 `end-start`（stereo 2.08 > 2.00；bbb 1.008 > 0.958），所以末帧估计**不触发**；测试路径因为不设 duration 才触发。

**(b) CPB（`cpb_window_` → `GetMaxCpbSize()`）。** 代码（`:67-79`）：

```cpp
while (cpb_window_.size() > 3) {          // 只保留最近 4 个 AddFrame 条目
  current_cpb_size_ -= cpb_window_.front().second;
  cpb_window_.pop();
}
cpb_window_.push(std::make_pair(time_ns, parser.frame_size()));
current_cpb_size_ += parser.frame_size();
if (current_cpb_size_ > max_cpb_size_) { ...记录 start/end 时间... }
```

即"**任意连续 4 个解码单元（子帧）的压缩字节和**"，淘汰**纯按条目数、不按时间**；队列里虽存了 `time_ns`，但只用于在刷新最大值时记录 `max_cpb_start/end_ns_`，不参与窗口裁剪。`GetMaxCpbSize()` 返回 `max_cpb_size_/125.0`（kbits，`:249`）。

实测最大值窗口（独立复算命中真实类输出 47.816 / 33.328 kbits）：

- stereo `max_cpb_size_=5,977 B = 47.816 kbits`，获胜 4 子帧为 **rec15 ARF 4080 B @1120ms（隐藏）→ rec16 同包显示帧 512 B @1120ms → rec17 691 B @1200ms → rec18 694 B @1280ms**。
- bbb `max_cpb_size_=4,166 B = 33.328 kbits`，获胜窗口为 **rec12 ARF 3519 B @465ms（隐藏）→ rec13 同包显示帧 177 B @465ms → rec14 205 B @507ms → rec15 265 B @549ms**。

两个样本的 CPB 峰值都由"大 ARF + 同包小显示帧 + 后续两帧"构成——超帧突发在**解码序**上连续，4 单元窗口能正确把突发捆在一起；但它与等级表 `max_cpb_size` 列（VP9 假设参考解码器的 CPB 缓冲容量，单位 kbits，配有时间/缓冲满度模型）不是同一个量：这里是固定 4 帧字节和的代理（24 fps 下 4 帧≈167 ms 的数据累积）。仅显示口径的 4 帧代理分别只有 22.20 / 14.05 kbits（剔除 ARF 后窗口移位）。两样本 CPB 都远低于 Level 1 行的 400 kbits 限值（stereo 47.8 约为限值的 12%，bbb 33.3 约为 8%），不影响等级。

**(c) 压缩比（`GetCompressionRatio()`）。**（`:99-103, 251-254`）

```cpp
} else {                       // parser.altref()==0，即 show_frame=1 的显示帧
  ++frames_since_last_altref;
  ++displayed_frames;
  // TODO: Add support for other color formats. Currently assuming 420.
  total_uncompressed_bits_ += (luma_picture_size * parser.bit_depth() * 3) / 2;
}
...
return total_uncompressed_bits_ / static_cast<double>(total_compressed_size_ * 8);
```

口径是 **"显示帧的未压缩位（按 YUV 4:2:0、解析到的 bit_depth）÷ 全部子帧压缩位（含隐藏 ARF）"**。实测：

| CR 口径 | stereo | bbb |
|---|---:|---:|
| 工具当前口径（26 / 24 个显示帧的原始位；分母含全部 28 / 26 子帧字节） | **131.5608**（工具 131.560761） | **1462.2592**（工具 1462.259215） |
| 若分子改为全部子帧（含 2 个 ARF） | 141.6808 | 1584.1141 |
| 单元测试路径（分母被 stale 长度放大） | 19.267458（测试期望） | 241.176701（测试期望） |

该不对称使代码的 CR **偏小**（分母含隐藏压缩数据、分子不含隐藏原始样本），因此 CR 门槛是偏保守的；但它硬编码 4:2:0 采样（`*3/2`），对 profile 1/3 的 4:2:2/4:4:4 或高色深流会算错未压缩位（`bit_depth` 对 profile≥2 可为 10/12，色度采样却仍按 420）。

**(d) `show_existing_frame` 口径漏洞。** 若某子帧 `show_existing_frame=1`，解析器在 `vp9_header_parser.cc:53-54` 早返回：`altref_=0`、`width/height=0`、`refresh_frame_flags=0`。于是 `AddFrame` 把它当作**显示帧**（`displayed_frames++`）、亮度加 0、未压缩位加 0、压缩字节照常累加、参考 OR 不变。语义上 show-existing 帧是"直接显示某个已存参考帧、不产生新解码"，当前统计既未把它计为新解码负载（亮度 0 合理）又把它计入显示帧数（影响末帧估计分母）。两个样本均无此类子帧（审计 `show_existing` 全为 0）。

### 4.3 参考帧统计（`frames_refreshed_` → `GetMaxReferenceFrames()`）

**代码规则**（`:106-118`）：关键帧把累计器清零；非关键帧执行

```cpp
frames_refreshed_ |= parser.refresh_frame_flags();   // 8 位参考槽刷新掩码
int ref_frame_count = frames_refreshed_ & 1;
for (int i = 1; i < 8; ++i) ref_frame_count += (frames_refreshed_ >> i) & 1;
if (ref_frame_count > max_frames_refreshed_) max_frames_refreshed_ = ref_frame_count;
```

即统计"**自上一个关键帧以来，被任一帧 `refresh_frame_flags` 刷新过的参考槽位并集的 popcount**"（单调累积，取最大值≈最终并集大小）。每个子帧的头都会解析 refresh 掩码——隐藏 ARF 走非 key 分支（`vp9_header_parser.cc:94`），所以**隐藏帧写入的参考槽确实进入统计**，这对 AltRef 流尤其关键（ARF 的作用就是刷新 golden/altref 槽供后续显示帧引用）。

实测位轨迹（审计 JSON 的 `refresh_flags`）：

- stereo：最后一个关键帧是 rec1（@80 ms；rec0@0 也是 key，触发两次清零）。此后 rec2 隐藏 ARF 掩码 `0b00000100`（bit2，AltRef 槽）→ 累计 `0x04`；rec3 同包显示帧 `0b00000001`（bit0，Last 槽）→ `0x05`（popcount 2）；rec14 独立帧 `0x04`；rec15 第二个隐藏 ARF `0b00000010`（bit1，Golden 槽）→ 累计 `0x07`（popcount **3**）；rec27 掩码 `0x02`。`mrf=3`（工具与测试一致）。
- bbb：rec1 隐藏 ARF `0x04`、rec2 显示帧 `0x01` → `0x05`；rec11（@424ms 独立帧）`0x04`；rec12 隐藏 ARF `0x02` → `0x07`；rec22 `0x02`。`mrf=3`。

局限：这是"曾被刷新的槽位并集"的**上界**，不是任一时刻解码器必须驻留的参考帧数（VP9 每帧只引用 3 个参考，槽位刷新后内容仍有效但实际活跃集合由引用关系决定）；它也不区分隐藏/显示帧的引用。等级表 `max_ref_frames` 列在低等级为 8、Level 4.1 为 6、Level 5 及以上为 4（`vp9_level_stats.cc:20-34`，该列是 VP9 等级表的一部分）。由于 8 位掩码 popcount 恒 ≤8 且表首行限值就是 8，`GetLevel()` 中参考帧循环**永远在第 0 行（Level 1）通过**；两样本 `mrf=3` 不参与抬级。

### 4.4 最小 AltRef 距离（`minimum_altref_distance`）

`AddFrame` 中按 AddFrame 顺序计数：遇到 `altref()` 帧时，`delta = frames_since_last_altref`（两个 ARF 之间的**非 altref 帧计数**），取最小；随后清零（`:87-95`）。

- 生产子帧序列：stereo `mad=12`（两个隐藏 ARF rec2@160 与 rec15@1120 之间有 12 个非 ARF 子帧：同包显示子帧 rec3 + 11 个独立槽位帧）；bbb `mad=10`（rec1 与 rec12 之间：同包显示 rec2 + 9 个独立帧）。与工具输出 `mad:12 / mad:10` 一致。
- 块级测试路径把每个超帧 Block 只解析第一个子帧（ARF），同包显示子帧根本不进序列，于是 stereo `mad=11`、bbb `mad=9`——与测试断言一致。**差 1 完全来自"同一显示时刻的第二个子帧"是否被计数**。
- 边界：全片只有 0 或 1 个 ARF 时 `minimum_altref_distance` 保持 `INT_MAX`，getter 返回 `-1`（`:258-263`），`GetLevel()` 的 `mad < 表行限值` 判定（` :213`）恒真 → 返回 `LEVEL_UNKNOWN`（合成场景 E/F 验证了这一点：无第二个 ARF 时 `level=0`）。这是代码有意的保守行为（无法证明 AltRef 间距满足等级）。

---

## 5. `GetLevel()` 判定与"当前等级结论"的形成

`GetLevel()`（`vp9_level_stats.cc:126-221`）对 8 个指标各自从 Level 1 行向上扫描，取第一个满足限值的行作为该指标的最严等级，再取所有指标的最高枚举值 `max_level`：

| 指标 | 比较列 | 特殊规则 | stereo 最严行 | bbb 最严行 |
|---|---|---|---|---|
| 亮度样本率 | `max_luma_sample_rate` | 限值 ×(1+1.5%) grace（`:139-143`） | 行0 L1（552,960 ≤ 841,881.6） | 行4 L3（10,657,920×… 仍 > 行3 L2.1 的 9,216,000×1.015=9,354,240；≤ 行4 20,736,000） |
| 亮度图像尺寸 | `max_luma_picture_size` | — | 行0 L1（36,864 = 限值） | 行4 L3（409,920 > 行3 245,760；≤ 552,960） |
| 亮度边长 | `max_luma_picture_breadth` | — | 行0（256 ≤ 512） | 行2 L2（854 ≤ 960） |
| 平均码率 | `average_bitrate` | kbps | 行0（42.03 ≤ 200） | 行0（80.10 ≤ 200） |
| 最大 CPB | `max_cpb_size` | 仅检查 `max_cpb_size>0` 的行；5.2+ 该列为 0 跳过 | 行0（47.8 ≤ 400） | 行0（33.3 ≤ 400） |
| 列瓦片数 | `max_tiles` | — | 行0（1 ≤ 1） | 行2（2 ≤ 行2 限值 2） |
| 最大参考帧 | `max_ref_frames` | mrf≤8 ⇒ 恒在 行0 通过 | 行0（3 ≤ 8） | 行0（3 ≤ 8） |
| AltRef 最小距离 | `min_altref_distance` | 最终门槛：`mad < 绑定行限值` → UNKNOWN（`:213-214`） | 绑定行=行0，要求 ≥4；12 ✓ | 绑定行=行4，要求 ≥4；10 ✓ |
| 压缩比 | `compression_ratio` | 最终门槛：`cr < 绑定行限值` → UNKNOWN（`:218-219`） | 行0 要求 ≥2；131.6 ✓ | 行4 要求 ≥4；1462 ✓ |

对 `level_index` 的控制流我做了逐路径核对：每个扫描循环只在"本行等级枚举严格大于当前 `max_level`"时才更新 `level_index`（如 `:144-146`）；因此循环结束时 `level_index` 指向**最终绑定最高等级的那一行**（等级枚举与表行一一对应、单调递增），末尾 AltRef/CR 门槛检查的就是被各指标共同逼出的目标等级行。stereo 绑定行是 0、bbb 绑定行是 4（独立 Python 忠实复刻得到同样的 gate 行与 `level=10/30`，见 `analysis/recompute_output.txt`）。**这部分合取逻辑自洽，不是误判来源。**

需要注意的可对账性问题：工具打印的 `mlsr` 是**未经 grace 的原始 `max_luma_size_`**，而等级判定用的是 ×1.015 后的阈值；外部复算者若直接用打印值对比表中限值，在边界附近会得到与 `GetLevel()` 不同的结论（合成场景 F 即如此）。grace 百分比虽有 setter（`set_max_luma_sample_rate_grace_percent`），但 `webm_info` 从未调用，始终是硬编码 1.5%。

---

## 6. 同一显示时刻多个子帧对峰值负载的影响（合成实验）

为把"共享时间戳的多子帧"效应与真实流细节隔离，`analysis/synth_peak.cc` 用 `BitWriter` 构造**能被真实 `Vp9HeaderParser` 成功解析**的最小 VP9 头（marker/profile/sync code/分辨率/refresh 掩码/引用位均按语法布置），驱动**真实的** `Vp9LevelStats`。分辨率统一 256×144（P=36,864，恰为 Level 1 的 `max_luma_picture_size`）。运行结果（`analysis/synth_output.txt`）：

| 场景 | 事件设计（同一批解码帧） | 真实类输出 | 说明 |
|---|---|---|---|
| **A** | 复刻 stereo 结构：26 个 80 ms 显示槽；槽 2@160 与槽 14@1120 各为 2 子帧超帧 `[隐藏 ARF 1200B/0x04][显示 32B/0x01]` 且**共享槽时间戳**；另有两个 key | `level=10, mlsr=552,960=15.00P, mcs=10.5, mad=12, mrf=3` | 与真实 stereo 审计值**完全相同**（mlsr/mad/mrf），证明手工头与审计链正确复现了机制 |
| **B** | 与 A **完全相同的 28 帧/尺寸/掩码**，仅把两个 ARF 的时间戳前移一个 80 ms 槽（ARF1@80、ARF2@1040，按到达序排列） | `level=10, mlsr=552,960=15.00P, mad=12, mrf=3` | 峰值窗口迁移到 T=1040（@0 key 被淘汰，@80 的 key+ARF 与 @1040 两帧等 15 条）；在 ARF 间距≈960 ms 的对称相位下，±1 槽位移不改变峰值计数——峰值主要由网格密度与"窗内额外子帧数"决定 |
| **C** | 45 ms 网格（≈22.22 fps）45 槽；k=10 放一个孤立隐藏 ARF（保证 mad 可判）；**k=22@990 ms 单个 Block 打包 8 个全 P 子帧**（超帧上限）共享时间戳，掩码遍历 8 个槽 | `level=11, mlsr=1,105,920=30.00P, mcs=30.4 kbits, mad=11, mrf=8` | 无突发时该网格窗峰为 23P（见 F）；8 子帧块把"1 个槽位事件"换成 8 个，**净增 7 个帧当量**（+258,048 样本），越过 L1 grace 线 841,881.6，亮度项把等级抬到 L1.1 |
| **D** | 与 C 相同的 8 个突发子帧，但时间戳改为 `990+j` ms（每个错开 1 ms） | `level=11, mlsr=1,105,920=30.00P`（与 C 完全相同） | 1 ms 的簇内铺开相对 1 s 窗口可忽略；决定计数的是簇所在的 1 s 区间与网格重叠，而非簇内排列 |
| **E** | 50 帧 40 ms 网格（25 fps）全显示、无 ARF | `level=0(UNKNOWN), mlsr=921,600=25P, mad=-1` | 对照：25 fps×P 与公式一致；无第二个 ARF 时 AltRef 门槛判 UNKNOWN |
| **F** | 50 帧 45 ms 网格（22.22 fps，**无隐藏帧、无突发**） | `mlsr=847,872=23P`（`level=0` 仅因无 ARF 触发 UNKNOWN；亮度项本身已越 L1 grace 线） | 长程平均 22.222 fps×P = **819,200 < L1 限值 829,440**；但滑窗抓到 23 帧（首尾跨 22×45=990 ms），23P=847,872 > grace 阈值 829,440×1.015=**841,881.6**（需要 23/22.5−1=2.22% 容差，而 grace 只有 1.5%） |

机制归纳：

1. **峰值负载的真实成分**：超帧里的每个子帧都是解码器必须按序解码的独立 VP9 帧（隐藏 ARF 往往是高码率大帧并刷新参考槽）。C 中 8 子帧突发意味着解码器在同一时间附近要完成 8 个全分辨率帧的解码，这是**真实的解码吞吐量峰值**；统计把它们全部计入 `mlsr/CPB/mrf` 是对的。
2. **统计规则的成分**：
   - 所有子帧共用 Block 的**显示时刻**时间戳，而 VP9 超帧本身不携带子帧时间、WebM Block 也只有一个时间戳；ARF 的实际解码时刻通常早于其支撑的显示帧（编码器前瞻），当前代码无法表达这一点。窗口因此是"按容器槽位归集"的窗，不是解码调度窗。
   - 窗口采用 `t ≥ T-999,999,999` 的包含边界并取所有窗的最大值，对非整数帧率会在某些窗多抓一个相位帧（F：平均合规却读出 23P）。
   - 窗口值是原始样本计数、不按实际跨度归一；对短于 1 s 的片段（bbb 时间戳跨度仅 0.958 s）峰值就是全片总和。
   - grace 固定 1.5% 且只加在亮度项，吸收不了 2.22% 的相位差，更吸收不了 +8%~+15%（真实样本）乃至 +30%（合成 C）的打包叠加。
3. **"同一显示时刻多个子帧"对峰值的定量影响**：在固定显示网格上，一个含 `k` 个子帧的超帧 Block 在其落入的每个 1 s 窗中贡献 `k·P` 而非普通槽位的 `1·P`；相对块级口径净增 `(k-1)·P`。真实样本 k=2 且两个超帧的额外 ARF 同处峰值窗 → stereo +2P（13P→15P）、bbb +2P（24P→26P）；合成 C 的 k=8 → 相对网格基线净增 7P。CPB 侧同理，获胜 4 单元窗直接包含整包大 ARF（真实两样本的 CPB 最大值都来自这种包）。

---

## 7. 真实超限与统计规则偏差的区分

判定原则：**真实解码负载 = 子帧数量 × 各自编码分辨率样本 + 各自压缩字节 + 实际参考槽写入**，这部分由真实码流决定；**统计规则偏差 = 把这些真实事件归集到时间窗、选择窗口边界/宽度、用代理指标对比等级表时引入的计数差异**。

### 7.1 对两个随仓样本的裁决

| 结论 | 裁决 | 依据 |
|---|---|---|
| stereo 生产工具输出 **Level 1** | **真实、稳健，无超限** | 正确口径下全部指标远低于/等于 L1 限值：mlsr 552,960 ≤ 829,440（含 grace 比较）；mlps 36,864 = L1 限值（恰好等于，满足 `<=`）；breadth 256 ≤ 512；ABR 42.0 ≤ 200；CPB 47.8 ≤ 400；tiles 1 = 1；mrf 3 ≤ 8；mad 12 ≥ 4；CR 131.6 ≥ 2。切换到仅显示/块级口径 mlsr 降到 479,232，等级仍为 L1 |
| stereo 单元测试断言 **Level 1.1** | **统计/测试路径偏差，不是流的等级** | 该路径不切超帧且 `data_len` 滞留历史最大值，帧长计数虚高 6.30×，ABR 264.03 越过 L1 的 200 kbps 而落入 L1.1 的 800 kbps 行；CPB/CR 期望值同为长度虚高产物。用正确帧长复刻块级路径 ABR≈42.08 kbps，GetLevel 回到 10（本次 `testpath_audit` 之外可用 `vp9_audit` 的生产路径佐证；`testpath_audit` 精确复现了测试的 11） |
| bbb 工具/测试均输出 **Level 3** | **真实等级，对隐藏帧口径稳健** | 绑定项 mlps=409,920（>L2.1 的 245,760，≤L3 的 552,960）与 mlsr：生产 10.66M、仅显示 9.84M，二者都 > L2.1 亮度限值 9.216M（grace 后 9.354M）且 < L3 20.736M；其余指标落在更低行；mad=10 ≥ 绑定行 L3 要求 4、CR≈1462 ≥ 4。测试路径 ABR 虽虚高到 447，但仍 ≤ L1.1 的 800，未改变被亮度决定的 L3 |
| 合成 C 的 **Level 1.1** | **含真实峰值抬升，也含规则计数成分** | 8 个全分辨率子帧同刻是真实的 8 帧解码突发（相对 22.2fps 基线净增 7 帧当量），越过 L1 亮度线是合理的峰值预警；但 30P 的窗计数受共享戳/相位影响，且 L1.1 亮度限值高达 75P，该流距 L1.1 实际余量极大——说明当前判定对"是否跨级"在低等级边界附近偏敏感 |
| 合成 F 的亮度项越线（→L1.1） | **纯统计规则偏差** | 无隐藏帧、无突发；长程平均 819,200 < L1 限值 829,440，越线仅因滑窗相位多抓 1 帧（23P）而 grace 1.5% 不足以覆盖 2.22% |
| `webm_info -vp9_level` 单独运行输出 `Level:0` | **工具门控缺陷造成的"假未知"** | 统计流水线位于 `-blocks`/`-codec_info` 之后；不开启时 `Vp9LevelStats` 无任何 AddFrame，GetLevel 中 mad=-1 触发 UNKNOWN。这不是码流属性 |

### 7.2 偏差来源清单（方向与影响）

| # | 来源 | 对统计的影响方向 | 本分析中的量化证据 |
|---|---|---|---|
| 1 | 超帧子帧共享 Block 时间戳 | 把同包多帧锁进同一时间窗，倾向**放大窗口峰值的时间集中度**；相对解码器真实调度（ARF 常提前解码）方向不确定 | 真实样本 mlsr 生产 vs 显示口径 +15.4%（stereo）/+8.3%（bbb）；合成 A/B/C/D |
| 2 | 滑动窗包含边界 `t ≥ T-999,999,999` + 取 max | 非整数帧率下某些窗多抓一个相位帧，**高估**峰值速率 | 场景 F：均值合规仍读出 23P，超 grace 线 |
| 3 | 1.5% grace 仅作用 mlsr 且硬编码、输出不体现 | 补偿不足（相位需 2.22%）且使打印值与判定阈值不可直接对账 | F 阈值 841,881.6 vs 实测 847,872 |
| 4 | 窗口值不归一化实际跨度；<1 s 片段整段入窗 | 短片段 `mlsr`≈全片样本数；与时长归一值略有差异 | bbb 窗值 10,657,920 vs /1.008 s 均值 10,573,333（+0.8%） |
| 5 | CPB 用"最近 4 个 AddFrame 字节和"计数队列，非时间 CPB 模型 | 语义不同；超帧使 4 窗跨包边界，但保持解码序，作为代理基本合理；可能与等级表 CPB 列不可直接对应 | 获胜窗均为 ARF+同包显示+2 邻帧；47.816/33.328 kbits，远低于限值 |
| 6 | CR 分子仅显示帧、硬编码 4:2:0 8-bit | CR 偏小→CR 门槛更易判 UNKNOWN（保守）；高色深/4:4:4 下原始位错误 | stereo CR 131.56 vs 全帧 141.68；bbb 1462 vs 1584 |
| 7 | 参考帧指标 = key 后 refresh 掩码 OR 的 popcount | 是"曾刷新槽位并集"上界，可能高于真实同时驻留数；但隐藏 ARF 掩码被正确计入 | mrf=3（两样本），OR=0x07 |
| 8 | `show_existing_frame` 早返回按显示帧、零尺寸 | 显示计数/末帧估计口径有洞；不产生亮度/参考负载 | 本批样本未出现 |
| 9 | 单元测试 walker 不切超帧 + `data_len` 滞留 | 测试数字与生产路径/真实流脱节；ABR/CPB/CR 被帧长膨胀主导 | 帧长计数 ×6.30/×5.55；精确复现全部测试断言 |
| 10 | `-vp9_level` 统计依赖 `-blocks -codec_info` | 单用该开关得到全零/NaN/Level 0，误导使用者 | 第 1 节第 6 点的四条命令对照 |
| 11 | `webm_info` 版超帧解析器失败即静默按单帧处理 | 畸形/伪装索引可能把超帧当一个大帧，`frame_size` 与头解析错位 | 代码路径 `webm_info.cc:674-693,704,712`；`libwebm_util.cc` 有更严格实现可复用 |

---

## 8. 这些统计是否足以支持当前等级结论

**对仓内两个样本：足以支持 `webm_info -blocks -codec_info -vp9_level` 输出的当前等级（stereo=10/L1、bbb=30/L3）。** 理由：

- 每个进入等级判定的原始量都可用 `analysis/vp9_audit` 的逐子帧记录 + `analysis/recompute.py` 独立复算，且与真实 `Vp9LevelStats` 的 Get* 输出逐位一致（`recompute_output.txt`）；合成实验用真实解析器/统计类验证了窗口机制。
- 结论对"隐藏帧是否计入"这一核心口径切换不敏感于**等级**：stereo 在生产口径（15P）、仅显示口径（13P）、块级口径（13P）下都落在 Level 1；bbb 在生产口径（26P→L3）与仅显示口径（24P→仍 > L2.1 亮度线）下都至少是 Level 3，且 L3 的图像尺寸条件独立成立。
- 所有门槛（AltRef 距离、压缩比）在绑定等级行上都有数量级余量；`GetLevel()` 的取最严等级 + 合取门槛逻辑经控制流核对自洽。

**但有两个"当前等级结论"需要纠正认知：**

1. 单元测试 `Vp9LevelStatsTests.VideoOnlyFile` 断言的 `Level=11`（及 264/147/19.27/11 等数字）**不是该文件在正确超帧/帧长口径下的等级**，而是测试 walker 两个缺陷（不切超帧、`data_len` 滞留）的产物；测试目前 3/3 通过，是因为期望值本身被这些缺陷"锁定"。这意味着 CI 绿灯并不能证明超帧场景下的等级统计正确——超帧切分代码 `PrintVP9Info` 没有任何带断言的测试覆盖。
2. 只运行 `webm_info -vp9_level` 得到的 `Level:0` 是"未统计"而非"等级未知的流判定"；当前 CLI 没有把这一状态与真实 `LEVEL_UNKNOWN`（如 AltRef/CR 门槛失败）区分开。

**作为通用 VP9 等级分析器（目标是"反映解码负载"而非仅两个测试片段）：现有统计尚不充分**，差距集中在：

- **时间语义缺失**：等级表的亮度样本率/CPB 是解码侧的时间吞吐约束，而代码用容器 Block 显示时间戳归集全部子帧；超帧子帧没有独立时间，ARF 可能提前解码。峰值在打包/相位下的可复算性差（同一工作量可有不同 mlsr，见场景 B/F）。
- **近似代理未显式化**：CPB 的"4 帧和"、CR 的显示帧分子+4:2:0 假设、参考帧 OR 并集、1.5% 硬编码 grace，都与 VP9 等级表的规范定义存在口径差；工具只输出单一数字，不输出中间窗口/绑定行/比较阈值，外部无法审计。
- **验证与入口分裂**：生产路径的超帧切分无单元测试；测试路径与工具路径是两套 walker；等级计算被输出开关门控。

### 建议的改进（按优先级；本次仅出报告，未改源码）

- **P0（正确性/可信度）**
  1. 修复 `vp9_level_stats_test.cc:92-95`：每次读取后令 `data_len = frame.len`（或直接用 `frame.len` 作为解析长度），消除历史最大长度滞留。
  2. 把 `webm_info.cc` 的超帧切分逻辑下沉到 `common/`（可直接复用/对齐 `libwebm::ParseVP9SuperFrameIndex` 的 `Ranges` + 错误校验版本），让 `webm_info` 与单元测试共用同一"Block → 子帧"迭代器；新增端到端测试：构造含 `[ARF+显示]` 超帧的 WebM（或对 `PrintVP9Info` 等价流程），断言子帧数、`GetMaxLumaSampleRate` 窗口峰值、CPB 获胜窗、`mad` 与手工计数一致；并把两个随仓样本的**生产路径**数字（552,960/42.0308/47.816/131.56/12/3 → Level 10；10,657,920/80.0952/33.328/1462.26/10/3 → Level 30）固化为新的期望。
  3. 让 `-vp9_level` 独立工作：将视频块遍历与 `Vp9LevelStats` 采集从 `output_blocks/output_codec_info` 输出开关中解耦（统计始终运行，文本打印受开关控制），或在 `-vp9_level` 未带 `-blocks -codec_info` 时给出明确提示；避免 `Level:0` 全零输出。
- **P1（解码负载保真）**
  4. 为子帧引入可解释的解码时间归集：至少同时报告两套亮度峰值——(a) 现有"Block 时间戳窗"（可复现、向后兼容）；(b) "解码序帧计数窗/全时长归一率"，并对超帧内 k 个子帧提供可选的子间隔分配（如按 `DefaultDuration/k` 或紧接 Block 时刻）。窗口比较改用明确的 1 s 区间定义并按跨度归一；把 grace 改为有依据的相位容差或对同刻簇单独处理。
  5. CPB 要么实现基于时间的缓冲满度模型，要么在输出/文档中明确标注"连续 4 解码单元字节和"代理并同时给出时间窗码率；CR 分子改为全部解码帧的未压缩位（保留显示口径作为对照），并按 `parser` 的 `bit_depth/subsampling/color_space` 计算（去掉 4:2:0 硬编码）。
- **P2（完备性/可审计）**
  6. 参考帧统计改为跟踪每帧 3 个实际引用槽与当前有效槽集合；正确处理 `show_existing_frame`（计入显示但不新增解码负载）。
  7. `webm_info -vp9_level` 输出每个指标的最严等级行、grace 后比较阈值与最终绑定行，使打印值可直接对账 `GetLevel()`；区分"未采集（Level 0）"与"采集后不满足（UNKNOWN）"。
  8. 在 README/帮助中说明：VP9 等级统计以超帧切分后的子帧（含隐藏 AltRef）为解码负载单位，时间戳取自所属 Block。

---

## 9. 可复算实验附录

### 9.1 一键复现

```bash
cd /srv/fb2/feng0732/0311-libwebm-9-29885d32
bash analysis/reproduce.sh
```

脚本会：构建 `build/webm_info`；编译三个审计/合成工具（链接 `build/libwebm.a` 与 `common/vp9_*.cc`）；对两个样本生成逐子帧 JSON 与测试路径复刻；运行 Python 复算；运行 `vp9_level_stats_tests`（需 `LIBWEBM_TEST_DATA_PATH`，脚本已设置，期望 3 passed）与 `vp9_header_parser_tests`（4 passed）。

手工等价命令：

```bash
# 生产工具路径（注意必须带 -blocks -codec_info，否则等级统计不执行）
build/webm_info -blocks -codec_info -vp9_level -frame_stats \
  -noebml_header -notracks -nosegment_info \
  -i testing/testdata/test_stereo_left_right.webm
build/webm_info -blocks -codec_info -vp9_level -frame_stats \
  -noebml_header -notracks -nosegment_info \
  -i testing/testdata/bbb_480p_vp9_opus_1second.webm

# 独立复算（Python 仅用标准库；-I 隔离环境）
python3 -I analysis/recompute.py \
  analysis/stereo_audit.json analysis/bbb_audit.json | tee analysis/recompute_output.txt

# 上游单测（必须指定测试数据目录）
LIBWEBM_TEST_DATA_PATH=$PWD/testing/testdata build/vp9_level_stats_tests
LIBWEBM_TEST_DATA_PATH=$PWD/testing/testdata build/vp9_header_parser_tests
```

### 9.2 四方数字对照（stereo；bbb 同理见 `recompute_output.txt`）

| 指标 | `webm_info` 生产路径 | `analysis/vp9_audit`（真实类） | `recompute.py` 独立复算 | 单元测试断言（块级+缺陷桩） |
|---|---:|---:|---:|---:|
| Level | 10 | 10 | 10（gate 行 0） | **11** |
| mlsr | 552,960 | 552,960 | 552,960（15P，T=1120ms） | 479,232（13P） |
| mlps | 36,864 | 36,864 | 36,864 | 36,864 |
| ABR kbps | 42.0308 | 42.030769 | 42.0308 | 264.032333 |
| mcs kbits | 47.816 | 47.816 | 47.816（5,977 B） | 147.136（18,392 B=4×4598） |
| CR | 131.561 | 131.560761 | 131.5608 | 19.267458 |
| mad | 12 | 12 | 12 | 11 |
| mrf | 3 | 3 | 3（OR=0x07） | 3 |

bbb 对照：生产/复算 `Level=30, mlsr=10,657,920, abr=80.095238, mcs=33.328, cr=1462.2592, mad=10, mrf=3`；测试断言 `Level=30, mlsr=9,838,080, abr=447.093946, mcs=118.464, cr=241.176701, mad=9, mrf=3`。

### 9.3 分析产物清单（`analysis/`，本次新增，未纳入 git）

| 文件 | 内容 |
|---|---|
| `vp9_audit.cc` / `vp9_audit` | 复刻 `webm_info` 超帧切分 + 真实统计类，输出逐子帧 JSON 与权威 Get* 结果 |
| `stereo_audit.json` / `bbb_audit.json` | 28 / 26 条逐子帧记录（时间戳、子帧长、marker/索引、w/h、key、show/altref、refresh 掩码、瓦片、位深）+ 统计摘要 |
| `testpath_audit.cc` / `testpath_audit` / `testpath_stereo.txt` / `testpath_bbb.txt` | 逐行复刻单元测试 walker（含 stale `data_len`），逐块记录被计入的 `frame_size`，证明 6.30×/5.55× 膨胀并精确复现测试期望值 |
| `recompute.py` / `recompute_output.txt` | 独立 Python 重放 luma 滑窗、CPB 4 帧队列、ABR/CR、AltRef 距离、参考 OR 与 `GetLevel` 控制流 |
| `synth_peak.cc` / `synth_peak` / `synth_output.txt` | 真实解析器+统计类的合成场景 A–F（共享戳突发、时间移位、8 子帧簇、相位边界） |
| `webm_info_stereo.txt` / `webm_info_bbb.txt` | 工具 `-blocks -codec_info -vp9_level -frame_stats` 完整原始输出 |
| `reproduce.sh` | 一键重建/复算/跑测试 |

### 9.4 关键代码位置索引

| 主题 | 位置 |
|---|---|
| 超帧索引解析（工具内副本） | `webm_info.cc:669-694` |
| 超帧切分循环与共享时间戳 AddFrame | `webm_info.cc:704, 711-780`（AddFrame 在 `:721`） |
| 帧采集受输出开关门控 | `webm_info.cc:885`（`output_blocks`）、`:982`（`output_codec_info`）、调用在 `:1034` |
| Block 时间戳 | `webm_info.cc:912` |
| 等级结果输出与 set_duration | `webm_info.cc:1319-1333`（`:1320`） |
| 通用超帧解析（带校验，m2ts 使用） | `common/libwebm_util.cc:27-96`；调用 `m2ts/webm2pes.cc:443-450` |
| 等级表（14 级） | `common/vp9_level_stats.cc:19-34` |
| AddFrame 全流程 | `common/vp9_level_stats.cc:36-124` |
| 亮度滑窗 | `common/vp9_level_stats.cc:53-64`；grace 说明 `common/vp9_level_stats.h:172-178` |
| CPB 4 帧队列 | `common/vp9_level_stats.cc:67-84` |
| 隐藏帧分支/显示计数/未压缩位 | `common/vp9_level_stats.cc:87-103` |
| 参考帧 OR 统计 | `common/vp9_level_stats.cc:106-118` |
| GetLevel 与 grace/门槛 | `common/vp9_level_stats.cc:126-221`（grace `:139-143`；AltRef/CR UNKNOWN `:213-219`） |
| ABR / CPB / CR 换算 | `common/vp9_level_stats.cc:233-254` |
| show_frame→altref 位映射与 show_existing 早返回 | `common/vp9_header_parser.cc:52-57` |
| 测试 walker（不切超帧 + data_len 滞留） | `common/vp9_level_stats_test.cc:90-99`（缺陷在 `:92-95`） |

---

## 10. 参考

- VP9 等级表与等级定义（代码内引用）：<http://www.webmproject.org/vp9/profiles/> ；VP9 等级页 <https://www.webmproject.org/vp9/levels/>（本次环境网络受限未能抓取正文，表值以仓库 `common/vp9_level_stats.cc:19-34` 为准，该表与公开 VP9 Level 表一致）。
- 上游同文件镜像（用于核对代码版本）：[common/vp9_level_stats.cc — platform/external/libwebm — Git at Google](https://android.googlesource.com/platform/external/libwebm/+/9aa0fe0eb56e8eee13f191a5d2aa393d9291f6ca/common/vp9_level_stats.cc)
- 超帧格式参照 libvpx `vp9/vp9_dx_iface.c`（代码注释 `webm_info.cc:668` 标明）。

*本报告所有数值均可由第 9 节命令从仓库快照与随仓测试数据复算；分析过程未对 libwebm 源码做任何修改，新增内容仅限 `analysis/` 辅助工具与本报告。*
