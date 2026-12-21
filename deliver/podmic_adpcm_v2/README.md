# podmic_adpcm v0.6：集成说明（帧格式 v2，144 样点 / 3 ms）

RØDE 自研前向自适应 ADPCM，48 kHz 单声道，每样点 5 bit。版本 `podmic_adpcm 0.6.0`。
版权：RODE proprietary。文件夹里没有第三方代码，也没有录音：vectors/ 下的信号都是 test/gen_signals.py 生成的合成信号。

| 帧格式 | 编译选项 | 每帧 | 每包 | 量化表 |
|---|---|---|---|---|
| **v2（默认）** | 不加，或 `-DADP_FRAME_NS=144` | 144 样点 = 3 ms | **96 B** | podmic_adpcm_tables_144.c，表版本 2 |
| v0（2.5 ms 选项） | `-DADP_FRAME_NS=120` | 120 样点 = 2.5 ms | 81 B | podmic_adpcm_tables_120.c，表版本 1 |

两种格式共用同一份代码和同一套 API，只是每帧样点数和包长不同（`ADP_FRAME_NS`、`ADP_PKT_BYTES`）。**两端必须用同一种格式编译。**

## 1. 文件

| 路径 | 内容 |
|---|---|
| include/podmic_adpcm.h | API、状态结构体、帧格式宏 |
| src/podmic_adpcm.c | 编解码器（float，不依赖 libm，不用 malloc，没有全局状态） |
| src/podmic_adpcm_tables_144.c / _120.c / .h | 量化表和固定配置（带版本号）。两个表文件都可以加进工程，只有和 `ADP_FRAME_NS` 对应的那个会生成符号 |
| test/adp_tool.c、test/Makefile | PC 工具 enc / dec / check；`make check` 同时检查两种格式 |
| test/gen_signals.py | 生成测试输入和丢包表 |
| vectors/in/ | 输入 wav（4 个合成信号，两种格式共用） |
| vectors/f144/、vectors/f120/ | 期望的包（`*.adp`，每包 ADP_PKT_BYTES 字节，首尾相接）、期望的解码输出（`*_dec.wav`）、丢包表 `v1_speechlike_loss.txt`（每行一包，1 = 丢）和对应的期望输出 `v1_speechlike_loss_dec.wav` |
| vectors/SHA256SUMS、MANIFEST.sha256 | 校验和 |

## 2. API（和 v0 一样，只是帧长变了）

```c
#include "podmic_adpcm.h"
static adp_enc_t enc;                 /* 144 帧时 1552 B */
static adp_dec_t dec[4];              /* 每路 604 B */

adp_enc_init(&enc);  for (i..4) adp_dec_init(&dec[i]);
adp_encode(&enc, pcm, pkt);           /* int16 pcm[ADP_FRAME_NS] -> pkt[ADP_PKT_BYTES]，满幅 ±32768 */
adp_decode(&dec[i], pkt, pcm);        /* 正常包 */
adp_decode(&dec[i], NULL, pcm);       /* 丢包（RS 解不出、超时）：传 NULL */
adp_enc_reset(&enc); adp_dec_reset(&dec[i]);   /* 重新配对、重连时调用 */
```

- 另有 float 版本 `adp_encode_f32 / adp_decode_f32`（满幅 ±1.0），码流完全一样。
- 实例之间相互独立，可以开任意多个。同一个实例只能在一个线程里调用。
- **丢包时必须调用 `adp_decode(..., NULL, ...)`**，不能跳过，否则时间轴和淡入淡出会错位。丢包后的处理：
  1. 先外推 144 样点，然后在 480 样点内淡出到静音；
  2. 下一个好包用 48 样点交叉淡入；
  3. 如果连续丢了 8 包（24 ms），解码器重新起步，并做 48 样点淡入。
- 每个包都能独立解码，没有同步包。
- **帧里没有版本号，也没有标志位**：96 B 全部用于编码。版本号由协议层负责。`adp_tables_version()` 只在库内部使用；如果协议层要做兼容检查，可以拿它当参考。
- 延时：除了一帧（3 ms）以外没有前瞻。

## 3. 编译（位精确的前提）

- **必须**加 `-ffp-contract=off`，**不要**用 `-ffast-math`。否则编译器会把乘加合并成 FMA，输出就和测试向量对不上。差别听不出来，但 check 会失败。
- nRF54 的 M33：`CONFIG_FPU=y`（硬浮点）。在 ARMv8-M 上，库会用 `vmaxnm/vminnm` 做限幅。如果要用纯 C，加 `-DADP_NO_ASM`，结果完全相同。
- `ADP_SF_SEARCH`：默认 0，即开环比例因子，这是定稿配置。1 是 ±1 步搜索，编码器慢 2 倍多，码流格式不变。

Zephyr CMake：
```cmake
target_sources(app PRIVATE podmic_adpcm/src/podmic_adpcm.c
               podmic_adpcm/src/podmic_adpcm_tables_144.c podmic_adpcm/src/podmic_adpcm_tables_120.c)
target_include_directories(app PRIVATE podmic_adpcm/include podmic_adpcm/src)
set_source_files_properties(podmic_adpcm/src/podmic_adpcm.c podmic_adpcm/src/podmic_adpcm_tables_144.c
    podmic_adpcm/src/podmic_adpcm_tables_120.c PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-O2")
# 2.5 ms 选项：target_compile_definitions(app PRIVATE ADP_FRAME_NS=120)
```
M33 上（-O2）代码约 9.5 KB，表约 5 KB；RAM 只有调用方分配的状态结构体，再加每次调用约 3 KB 的栈。

## 4. 码流 v2（96 B = 768 bit，各字段低位在前）

| 字节 | 内容 |
|---|---|
| 0–5（48 bit） | 3 × 5 bit 比例因子（log2，步长 0.5）；33 bit LSF，12 维，各维比特数 4,4,3,3,3,3,3,3,2,2,2,1 |
| 6–95 | 144 × 5 bit 残差（1 bit 符号 + 4 bit 幅度），每 5 字节放 8 个样点 |

和 v0（81 B）相比的差别：
- 去掉了标志位，省下的 1 bit 给了 LSF（第 11 维从 1 bit 变成 2 bit）；
- 比例因子按 3 × 48 样点分段（v0 是 3 × 40）；
- LPC 分析窗口是 288 样点（上一帧加当前帧），上升段 248 点、下降段 40 点，下降段和 v0 一样长；
- 量化表在 144 帧长下重新训练过。

## 5. 质量：144 对比 120

用 double 精度参考模型测，7 段测试素材（语音 4 段、办公室、音乐、扫频）取平均：

| | 包长 | SNR | ViSQOL | 1 % 丢包 SNR | 1 % 丢包 ViSQOL | 单次丢包恢复（中位 / p90） |
|---|---|---|---|---|---|---|
| 120（v0） | 81 B | 41.3 dB | 4.664 | 20.2 dB | 4.640 | 3.0 / 6.5 ms |
| **144（v2）** | 96 B | **42.2 dB** | **4.667** | 19.3 dB | 4.639 | 3.8 / 6.9 ms |

- 不丢包时，144 的 SNR 高 0.9 dB，ViSQOL 持平。
- 丢包率同样是 1 % 时，144 每次丢 3 ms（120 是 2.5 ms），所以 SNR 低 0.9 dB，ViSQOL 持平。

## 6. 测试和位精确

- PC 上运行 `cd test && make check`，应输出 8 个 PASS（两种格式 × 4 个信号）。逐字节比较包，逐样点比较解码输出，包括带丢包的那组。
- 在 nRF54H20 DK 的 app 核（M33，硬浮点）上也验证过：200 帧的编码逐字节相同，解码（含 14 个丢包）逐样点相同，144 和 120 都是如此。
- 和 double 参考模型比较：
  - 解码器在同一组包上，144 是 91–102 dB，120 是 91–106 dB，要求是 ≤ −80 dB；
  - 编码器的 SNR 和参考相差 −0.03 到 +0.09 dB，要求是 ±0.1 dB。

## 7. CPU（v0.6 实测，**还没达标，优化在继续**）

nRF54H20 DK 的 app 核，M33 跑 320 MHz，实测周期数：

| 项 | 144：周期/帧 | 144：MHz（333 帧/s） | 120：周期/帧 | 120：MHz（400 帧/s） |
|---|---|---|---|---|
| 编码 | 114 k | 38.0 | 101 k | 40.3 |
| 解码，好包 | 28.9 k | 9.6 | 25.7 k | 10.3 |
| 解码，丢包 | 16.2 k | 5.4 | 13.9 k | 5.6 |
| **1 编 + 4 解** | 230 k | **76.5** | 203 k | 81.3 |

- 目标（按 144 折算）：编码 ≤ 54 k 周期（18 MHz），解码 ≤ 24 k（8 MHz），1 编 + 4 解 ≤ 50 MHz。
- 后续版本只优化速度，API 和码流格式不变。如果输出比特有变化，会连同新的测试向量一起交付。
- **建议：dongle 先接解码器**。4 路解码目前约 38 MHz。TX 端的编码器等优化版本出来再接。
