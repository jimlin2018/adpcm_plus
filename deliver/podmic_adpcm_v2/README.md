# podmic_adpcm v0.7.3：集成说明（帧格式 v2，144 样点 / 3 ms）

RØDE 自研前向自适应 ADPCM，48 kHz 单声道，每样点 5 bit。版本 `podmic_adpcm 0.7.3`。

> **从 0.7.2 升级：编码输出、解码输出都和 0.7.2 逐位相同，0.7.2 的测试向量继续有效（本包里的 vectors/ 就是同一套）。** 0.7.3 只修了一个问题：gcc 15 在 -O2/-O3 下会把 0.7.2 的编码器编错（第 8 节）。**从 0.7.3 起，gcc 15 不需要任何额外的编译选项**（只要求第 3 节的 `-ffp-contract=off`），不要再加 `-fno-ipa-cp` 之类的绕过选项。用 gcc 15 编 0.7.2 的必须升级；用 gcc 11 / 14 或 clang 19 编出来的 0.7.2 是对的（已验证），升级只是为了统一版本。
>
> **从 0.6.0 升级：码流格式和 API 不变（只新增了接口），但编码输出和解码输出都变了，测试向量要整套换成这一版的。** 两端必须同时升级到 0.7.x。0.6 的编码器和 0.7.x 的解码器混用也能解码，但会有轻微失配，不再位精确。变更说明见第 8 节。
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
| src/podmic_adpcm.c | 编解码器（float，不依赖 libm，不用 malloc，没有全局状态；唯一的静态变量是 `adp_version()` 的 64 B 字符串缓冲） |
| src/podmic_adpcm_tables_144.c / _120.c / .h | 量化表和固定配置（带版本号）。两个表文件都可以加进工程，只有和 `ADP_FRAME_NS` 对应的那个会生成符号 |
| test/adp_tool.c、test/Makefile | PC 工具 enc / dec / check；`make check` 同时检查两种格式 |
| test/gen_signals.py | 生成测试输入和丢包表 |
| vectors/in/ | 输入 wav（4 个合成信号，两种格式共用） |
| vectors/f144/、vectors/f120/ | 期望的包（`*.adp`，每包 ADP_PKT_BYTES 字节，首尾相接）、期望的解码输出（`*_dec.wav`）、丢包表 `v1_speechlike_loss.txt`（每行一包，1 = 丢）和对应的期望输出 `v1_speechlike_loss_dec.wav` |
| vectors/SHA256SUMS、MANIFEST.sha256 | 校验和 |

## 2. API

```c
#include "podmic_adpcm.h"
static adp_enc_t enc;                 /* 144 帧时 2844 B（120 帧时 2460 B） */
static adp_dec_t dec[4];              /* 每路 604 B */

adp_enc_init(&enc);  for (i..4) adp_dec_init(&dec[i]);
adp_encode(&enc, pcm, pkt);           /* int16 pcm[ADP_FRAME_NS] -> pkt[ADP_PKT_BYTES]，满幅 ±32768 */
adp_decode(&dec[i], pkt, pcm);        /* 正常包 */
adp_decode(&dec[i], NULL, pcm);       /* 丢包（RS 解不出、超时）：传 NULL */
adp_enc_reset(&enc); adp_dec_reset(&dec[i]);   /* 重新配对、重连时调用 */
```

- 另有 float 版本 `adp_encode_f32 / adp_decode_f32`（满幅 ±1.0），码流完全一样。
- **0.7 新增：分段编码，缩短编码延时。** 编码器的一部分工作（加窗、自相关）可以在攒帧期间边收样点边做，帧结束后只剩关键路径：
  ```c
  adp_enc_push(&enc, pcm, n);          /* 任意 n 个样点（int16），一帧内可以调用多次；返回实际收下的样点数 */
  adp_enc_push_f32(&enc, x, n);        /* float 版本 */
  int r = adp_enc_finish(&enc, pkt);   /* 收满 ADP_FRAME_NS 个样点后调用，输出一包；没收满返回 -1 */
  ```
  输出和 `adp_encode` 逐字节相同（`adp_encode` 内部就是 push 整帧再 finish）。一帧收满后多送的样点不会被收下（返回值小于 n），先调用 finish 再送。不要在同一个实例上混用：一帧没收满时调用 `adp_encode` 会丢掉已经 push 的样点。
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
- 除此之外不需要别的选项：gcc 11 / 14 / 15 和 clang 19 在 -O2、-O3、-Os 下输出都逐位相同（`make check-all` 检查）。`-fno-strict-aliasing` 加不加都可以。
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
M33 上（-O2）代码约 13 KB，表约 5 KB；RAM 只有调用方分配的状态结构体，再加每次调用约 3 KB 的栈。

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

- PC 上运行 `cd test && make check`：先用 `$(CC) $(CFLAGS)` 编一次，应输出 8 个 PASS（两种格式 × 4 个信号）。逐字节比较包（整帧接口和分段接口各一次），逐样点比较解码输出，包括带丢包的那组。
- 然后 `make check-all`（`make check` 会自动接着跑）用 gcc 和 clang 各编 -O2 / -O3 / -Os 六个版本，逐个做同样的检查，最后一行是 `check-all: N PASS, M SKIP, 0 FAIL`。没装的编译器记为 SKIP，任何不一致都会失败。要换编译器：`make check-all CHECK_CFG="gcc-15:-O2 clang-19:-Os"`。
- 0.7.3 已在以下组合全部通过：gcc 15.2.0、gcc 14.4.0、gcc 11.4.0（-O2 / -O3 / -Os），clang 19.1.7（-O2 / -O3 / -Os）；gcc 15 的 ASan + UBSan、clang 的 UBSan、MSan 都干净。
- 在 nRF54H20 DK 的 app 核（M33，硬浮点）上也验证过：200 帧的编码逐字节相同，解码（含 14 个丢包）逐样点相同，144 和 120 都是如此。
- 和 double 参考模型比较（0.7.2，0.7.3 输出相同）：
  - 解码器在同一组包上（2 % 丢包）的误差：144 为 −90.6 到 −100.3 dB，120 为 −94.5 到 −108.4 dB，要求 ≤ −80 dB；
  - 编码器按 7 段素材逐段比较：分段 SNR 和 fwSNRseg 与参考相差都在 ±0.1 dB 以内（实测最大 0.02 dB），ViSQOL 不低于参考 0.005 以上（实测最差 −0.0016）。

## 7. CPU（v0.7.3 实测，与 0.7.2 相同）

nRF54H20 DK 的 app 核，M33 跑 320 MHz，库代码放在 RAM，实测平均周期数：

| 项 | 144：周期/帧 | 144：MHz（333 帧/s） | 120：周期/帧 | 120：MHz（400 帧/s） |
|---|---|---|---|---|
| 编码（整帧调用） | 86.6 k | 28.9 | 73.6 k | 29.4 |
| 其中帧结束后的 `adp_enc_finish` | 63.6 k | — | 56.1 k | — |
| 其中攒帧期间的 `adp_enc_push`（每帧合计） | 20.0 k | — | 17.1 k | — |
| 解码，好包 | 22.7 k | 7.6 | 19.8 k | 7.9 |
| 解码，丢包 | 15.7 k | 5.2 | 13.3 k | 5.3 |
| **1 编 + 4 解** | 177 k | **59.1** | 153 k | 61.1 |

- 0.6.0 是 230 k 周期 / 76.5 MHz（144）。
- nRF54LM20 每个周期比 H20 快约 20 %（射频组用 0.6 实测：编码 91.7 k 对 113.6 k）。按 0.81 折算，144 帧 1 编 + 4 解约 144 k 周期，达到 ≤ 150 k 的目标；`adp_enc_finish` 约 51 k 周期，在 128 MHz 下约 0.40 ms。以 LM20 实测为准（另附 LM20 测试包）。
- 编码延时：用分段接口时，帧结束到出包只需 `adp_enc_finish` 的时间；用 `adp_encode` 则是整帧的编码时间。

## 8. 变更说明

**0.7.3**（编码输出、解码输出、测试向量都和 0.7.2 逐位相同）
- 规避 gcc 15 的错误编译：gcc 15.2 在 -O2 / -O3 下，过程间常量传播（IPA-CP）根据 `ac_range` 传给 `ac_block5` 的实参 `i0 < 8 ? 8 : i0`，错误地推出 i0 恒等于 8。于是帧内第二段起的自相关从 i = 8 重新累加，滞后 8–12 被重复计算，第 1 帧起编码包几乎全错（整帧接口和分段接口都错，解码器不受影响）。最小复现程序和我们的代码无关，gcc 14 和 clang 不出错，`-fno-strict-aliasing` 无效，`-fno-ipa-cp` 有效。现在改为把 i0 原样传入，起点 max(i0, k) 在块函数里面计算，不再依赖编译器选项。
- `lsf_poly` 里负数左移（`b[0] << (QC-30)`，C11 未定义行为，UBSan 报告）改为乘法，结果不变。
- `make check` 增加多编译器、多优化级别检查（`check-all`）；test/adp_tool.c 释放内存（ASan 泄漏检查干净）。
- nRF54H20 DK（arm-zephyr-eabi-gcc 14.3.0，-O2）上 144 和 120 都逐位一致，周期数不变。

**0.7.2**（解码输出变化，测试向量更新）
- 子块的 LPC 系数改为在 LPC 域插值：最后一个子块用本帧 LSF 换算的 A(z)，前两个子块在上一帧最后一个子块的 A(z) 和它之间线性插值。每帧只做一次 LSF→LPC（原来 3 次），解码每帧少约 6 k 周期。
- 质量（double 参考模型，7 段素材，144）：ViSQOL 最差 −0.0007（不丢包）和 −0.0035（1 % 丢包）；分段 SNR、fwSNRseg 差别在 ±0.04 dB 以内；单次丢包恢复（每段 100 次）中位数和 p90 不变。
- **120（2.5 ms 备选格式）的例外：** 其他各项都达标，只有扫频素材在 1 % 丢包下的 ViSQOL 例外。5 个丢包种子的差值是 −0.032、−0.001、+0.002、+0.001、−0.002，平均 −0.0064，超过 0.005 的门限；超标只来自一个种子里的一次丢包。产品用的是 144，按例外处理。单次丢包恢复，120 帧长下也有一项例外：扫频素材的 p90 在 100 个事件时从 15.25 ms 变成 17.5 ms，换一批丢包位置用 200 个事件复测，基线也是 17.5 ms，两者相同；扫频的平均恢复时间长 0.26 ms（100 个事件：8.13 → 8.33 ms；200 个事件：8.23 → 8.49 ms）。144 帧长用 200 个事件时，中位数和 p90 都和基线相同（5.0 / 20.0 ms），平均只长 0.07 ms。其余 6 段素材两种帧长都不变。**以后启用 120 时要复查这两项。**

**0.7.1**（编码输出变化，解码输出不变）
- 编码器提速：残差环路改写（一次两个样点，预测直接用输入的开环预测，不再保存重建历史）；LSF 求根以上一帧的根为初值，在 cos 域里搜索。
- 定点 LSF→LPC 的 64 位乘法改写，结果逐位不变。

**0.7.0**（输出和 0.6.0 逐位相同）
- 新增分段编码接口 `adp_enc_push / adp_enc_push_f32 / adp_enc_finish`；自相关按块累加。
