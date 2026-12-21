# podmic_adpcm v0：集成说明（给射频分支 feature/podmic-air-adpcm）

> 已被 deliver/podmic_adpcm_v2 取代（v0.6：帧格式 v2，144 样点；120 样点用 -DADP_FRAME_NS=120）。这个文件夹保留到 v0.5.0 为止的 120 样点版本。

RØDE 自研前向自适应 ADPCM。48 kHz 单声道，每包 2.5 ms：**120 样点 → 81 B**。
版本：`podmic_adpcm 0.1.0 tables 1`（量化表 `fwdF_o12_r2`：12 阶，γ 0.98，噪声反馈 γ1 0.75 / γ2 0.6 / tilt 0.25，无高通）。
版权：RODE proprietary。文件夹里没有第三方代码，也没有录音（vectors/ 下都是脚本合成的信号）。

## 1. 文件

| 路径 | 内容 |
|---|---|
| include/podmic_adpcm.h | 全部 API 和状态结构体 |
| src/podmic_adpcm.c | 编解码器（float，不依赖 libm，不用 malloc，没有全局状态） |
| src/podmic_adpcm_tables.c / .h | 量化表、窗、噪声反馈参数，带版本号（`adp_tables_version()` = 1） |
| test/adp_tool.c, test/Makefile | PC 工具：enc / dec / check；`make check` 逐字节核对测试向量 |
| test/gen_signals.py | 测试输入的生成脚本（合成信号） |
| vectors/ | `*.wav` 输入 → `*.adp` 期望包（81 B 连续存放）→ `*_dec.wav` 期望解码；`v1_speechlike_loss.txt`（每行一包，1 = 丢）→ `v1_speechlike_loss_dec.wav` |
| MANIFEST.sha256 | 所有文件的校验和 |

## 2. API（对应射频分支的 air_codec 接口）

```c
#include "podmic_adpcm.h"
static adp_enc_t enc;                 /* 1684 B */
static adp_dec_t dec[4];              /* 每路 716 B，dongle 上 4 路各一个 */

adp_enc_init(&enc);  for (i..4) adp_dec_init(&dec[i]);

adp_encode(&enc, pcm120, pkt81);      /* int16 输入，满幅 ±32768 */
adp_decode(&dec[i], pkt81, pcm120);   /* 正常包 */
adp_decode(&dec[i], NULL,  pcm120);   /* 丢包（RS 解不出 / 超时）：传 NULL */
adp_enc_reset(&enc); adp_dec_reset(&dec[i]);   /* 重新配对 / 重连时 */
```

- 也有 float 版本 `adp_encode_f32 / adp_decode_f32`（满幅 ±1.0），码流完全一样。
- 每个实例相互独立，可以开任意多个。单个实例不是线程安全的：同一个实例只能在一个线程里调用。
- 丢包：前 120 样点外推，之后 480 样点淡出到静音；下一个好包用 48 样点交叉淡入。连续丢 8 包后，解码器重新起步，带 48 样点淡入。**丢包时一定要调用 `adp_decode(..., NULL, ...)`**，不要跳过，否则时间轴和淡入淡出会错位。
- 每个包都能独立解码（帧内 LSF，标志位恒为 1）。不需要额外的同步包。
- 延时：除了 2.5 ms 包长没有额外前瞻。编码器内部是 240 点分析窗，用的是上一包和当前包。

## 3. 编译（位精确的前提）

- **必须** `-ffp-contract=off`，**不要** `-ffast-math`。否则 FMA 会合并乘加，码流和测试向量对不上（解码误差约 −98 dB，听不出来，但 check 会失败）。
- nRF54 的 M33 核：`CONFIG_FPU=y`（硬浮点 fpv5-sp-d16）。没开 FPU 也能跑，但会慢很多。
- 可选宏 `ADP_SF_SEARCH`：1（默认，测试向量就是用它生成的）= 比例因子 ±1 步合成分析搜索；0 = 只做开环，编码器省约 45 % CPU，离线 ViSQOL 低 0.004。码流格式和解码器不变，0 生成的包照样能解码，只是和测试向量不再逐字节相同。

Zephyr CMake 片段：
```cmake
target_sources(app PRIVATE podmic_adpcm/src/podmic_adpcm.c podmic_adpcm/src/podmic_adpcm_tables.c)
target_include_directories(app PRIVATE podmic_adpcm/include podmic_adpcm/src)
set_source_files_properties(podmic_adpcm/src/podmic_adpcm.c podmic_adpcm/src/podmic_adpcm_tables.c
    PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-O2")
```

代码约 6.5 KB，表约 3.3 KB（M33，-O2，RAM 只有调用方的状态结构体）。和 LC3plus 的 123 KB 相比，H20 radio 核的 FLASH 可以省出很多。

## 4. 码流（81 B = 648 bit，MSB 在前）

1 bit 标志（恒 1）| 3 × 5 bit 比例因子（log2，步长 0.5）| 32 bit LSF（12 维，各维比特 4,4,3,3,3,3,3,3,2,2,1,1）| 120 × 5 bit 残差（1 符号 + 4 幅度）。
量化表版本只要变了，码流就不兼容。两端要用同一个 `adp_tables_version()`，建议在配对或握手信息里带上这个版本号。

## 5. 测试

PC：`cd test && make check` → 4 个信号都应输出 PASS（包逐字节相同，解码逐样点相同，带丢包的那组也一样）。
已在 PC 的 gcc -O0 / -O2 / -O3 -march=native / -Os / -m32 上都验证过逐位一致。也在 nRF54H20 DK 的 app 核（M33，硬浮点）上验证过：200 包编码逐字节相同，解码（含 14 个丢包）逐样点相同。

和 double 精度离线参考比较：解码器 96–112 dB（同一组包）。编码器在极少数临界判决处会选到另一个码字，但 SNR 和参考相差不超过 ±0.1 dB。

## 6. CPU（v0 实测，**还没达标，正在优化**）

nRF54H20 DK app 核 M33，320 MHz 实测周期，折算为每秒 400 包：

| 项 | 周期/包 | MHz |
|---|---|---|
| 解码（好包） | 69 k（最大 89 k） | 27.6 |
| 解码（丢包） | 20 k | 8.1 |
| 编码（ADP_SF_SEARCH=1） | 449 k | 180 |
| 编码（ADP_SF_SEARCH=0） | 246 k | 98 |
| 1 编 + 4 解 | 725 k / 522 k | 290 / 209 |

目标是 1 编 + 4 解 ≤ 50 MHz。v0 先用来把链路跑通。后续版本只做速度优化，API 和码流不变；如果输出比特有变化，会连同新的测试向量一起交付。L15 上的数字后补。

## 7. 和射频时隙的关系（需要 Jim 决定，见总览文档）

81 B 加上 hdr 4、MIC 4、RS(n,k) 校验，约 107 B，在 4M 下约 214 µs 空中时间。按现在的 2.5 ms / 11 时隙表排不下 10 个话音时隙：G 84.4 µs 时只能放 7 个。占位编解码阶段可以先用较少的时隙跑通；最终方案（时隙数 / 5 ms 轮 / 3 bit 51 B 包）等 Jim 定。库本身不会随这个决定改变，除非改包长。
