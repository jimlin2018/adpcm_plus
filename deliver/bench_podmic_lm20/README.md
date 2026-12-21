# bench_podmic_lm20：podmic_adpcm（0.7.3）在 nRF54LM20 DK 上的周期测试

用途：在 nRF54LM20 DK（cpuapp，Cortex-M33，128 MHz）上实测 podmic_adpcm 的编码 / 解码周期，
同时做位精确检查（和 PC 参考输出逐字节、逐样点比较）。只有 RØDE 自己的代码；不用射频、BT、PMIC、GPIO。

- lib/：podmic_adpcm 库（与 adpcm_plus 里 deliver/podmic_adpcm_v2 的 include/src 完全相同；0.7.3，编码和解码输出都和 0.6.0 不同，内嵌的测试数据 pv_data_*.c 和 0.7.2 相同；0.7.3 只修了 gcc 15 -O2/-O3 编错编码器的问题，输出与 0.7.2 逐位相同）
- src/：测试程序（main.c、pbench.c、pprof.c 分段计时、pinst_ol.c ±1 搜索编码器、pmicro.c 指令微测试、
  pv_data_144.c / pv_data_120.c：200 帧测试信号 + 期望包 + 期望解码输出，含 14 个丢包）

## 编译

本地已验证的环境：NCS v3.4.0（lts），Zephyr 4.4.0（2ea9eb8b），Zephyr SDK GCC。
三个组合都已编过，没有警告（FLASH 约 270 KB，RAM 约 79 KB）。

```sh
# 144 样点（3 ms，默认）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_144

# 120 样点（2.5 ms）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_120 -- -DFRAME=120

# 控制台用 RTT、不用 UART（可选）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_144_rtt -- -DEXTRA_CONF_FILE=rtt.conf
```

如果工作区默认用 sysbuild 且出问题，加上 `--no-sysbuild`。不要改编译选项：库需要
`-ffp-contract=off`，并且不能用 `-ffast-math`（CMakeLists.txt 已经设好）。否则位精确检查会 FAIL。

## 烧录和读数

```sh
west flash -d build_lm20_144      # 只烧应用核，不需要擦整片
```

- UART：DK 的 J-Link VCOM，115200 8N1。RTT 版本用 JLinkRTTViewer / JLinkRTTLogger。
- 程序上电后先等 DWT 周期计数器开始计数，然后跑一遍（几秒），把报告存在 RAM 里，
  之后**每 5 秒重复打印一次**（每份夹在 `BENCH,begin,seq=…` 和 `BENCH,end,seq=…,status=PASS/FAIL` 之间），终端晚连上也能看到完整报告。
- 计时的时候关中断，每次计一个调用。
- 时钟用开机时钟，不调 DVFS（DVFS 只在 nRF54H20 上调）。

## 输出内容（全部是 `BENCH,` 开头的行）

| 行 | 含义 |
|---|---|
| `BENCH,hdr,board=…,soc=…` | 板子 / SoC / Zephyr 版本 |
| `BENCH,clk,when=…,hz=…` | 用系统定时器校准出来的实际核心时钟（应约 128000000） |
| `BENCH,lib,podmic_adpcm 0.7.3 frame 144 tables 2,…` | 库版本、帧长、状态大小 |
| `BENCH,exact,…,PASS` | 位精确检查：编码包、无丢包解码、有丢包解码全部一致才是 PASS |
| `BENCH,cyc,enc_openloop,…avg=…,max=…,mhz_avg=…` | 默认编码器，每帧周期数，以及按 48 kHz 帧率折算的 MHz |
| `BENCH,cyc,dec_good / dec_lost` | 解码一个好包 / 一个丢包（隐藏） |
| `BENCH,cyc,1enc_openloop+4dec` | 1 路编码 + 4 路解码合计 |
| `BENCH,cyc,enc_abs / 1enc_abs+4dec` | ±1 搜索编码器（编译选项，只作参考） |
| `BENCH,cyc,split_push_first_chunk / split_push_other_chunk` | 拆分编码：adp_enc_push 每次送 1/3 帧（48 样点）的周期；每帧第一次 push 还要算上一帧那一半窗 |
| `BENCH,cyc,split_push_per_frame` | 每帧 push 合计（攒帧期间算，不在关键路径上） |
| `BENCH,cyc,split_finish` | adp_enc_finish：帧的最后一个样点之后到包出来的周期数（关键路径，直接加在延时上） |
| `BENCH,exact_split,…,PASS` | 拆分编码的包和整帧编码逐位一致 |
| `BENCH,prof,rram,enc / dec,<阶段>,<周期>` | 每个阶段每帧的平均周期 |
| `BENCH,micro,rram,…` | 单条指令序列的微测试（看浮点依赖链、RRAM 取指的代价） |
| `BENCH,end,…,status=PASS` | 一份报告结束；FAIL 表示位精确检查没过，周期数不可信，请一并发回 |

## 请发回

把一份完整的报告（从 `BENCH,begin` 到 `BENCH,end`）原样发回。144 和 120 各一份更好，
只能跑一个就跑 144。

nRF54H20 DK 上 0.7.3 的参考值（与 0.7.2 相同）（144 样点，每帧周期数，库代码在 RAM）：编码 86.6k，adp_enc_finish 63.6k，adp_enc_push 每帧合计 20.0k，好包解码 22.7k。0.6.0 在 LM20 上的实测是编码 91.7k、解码 23.7k。
LM20 的代码从 RRAM 执行，周期数可能和 H20 不同，这正是要测的。
