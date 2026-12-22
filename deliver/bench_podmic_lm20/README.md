# bench_podmic_lm20：podmic_adpcm（0.9.0）在 nRF54LM20 DK 上的周期测试

用途：在 nRF54LM20 DK（cpuapp，Cortex-M33，128 MHz）上实测 podmic_adpcm 的编码 / 解码周期，
同时做位精确检查（和 PC 参考输出逐字节、逐样点比较）。只有 RØDE 自己的代码；不用射频、BT、PMIC、GPIO。

- lib/：podmic_adpcm 库，与 adpcm_plus 里 deliver/podmic_adpcm_v2 的 include/src 完全相同。0.9.0（144 帧格式，包长 96 → **87 B**，4.5 bit/样点，和 0.8.x / 0.7.x 不兼容，协议头编解码器版本号 0x83，收发两端必须同时升级）：残差改为两个样点一组 9 bit（23 × 22 级组合码），tilt 0.25，音调整形设置变弱。pv_data_144.c 按 0.9.0 的向量重新生成（输入信号和 14 个丢包的位置不变，期望包（87 B）和期望解码输出是新的；和 nRF54H20 DK 上已通过位精确检查的数据逐项相同）。120 和 0.8.0 / 0.7.4 逐位相同，pv_data_120.c 没变。
- src/：测试程序（main.c、pbench.c、pprof.c 分段计时、pinst_ol.c ±1 搜索编码器、pmicro.c 指令微测试、
  pv_data_144.c / pv_data_120.c：200 帧测试信号 + 期望包 + 期望解码输出，含 14 个丢包）

## 编译

本地已验证的环境：NCS v3.4.0（lts），Zephyr 4.4.0（2ea9eb8b），Zephyr SDK GCC。
0.9.0 的三个组合（144 -O2、144 -O3、120 -O2）都已编过（nrf54lm20dk/nrf54lm20b/cpuapp，--no-sysbuild），库没有警告。144 -O2：FLASH 约 292 KB，RAM 约 98 KB（其中码表 3.6 KB）；-O3 的 FLASH 约 328 KB；120 -O2：FLASH 约 258 KB。

```sh
# 144 样点（3 ms，默认）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_144

# 120 样点（2.5 ms）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_120 -- -DFRAME=120

# 144 样点，库用 -O3 编（0.7.4 起推荐，输出和 -O2 逐位相同）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_144_o3 -- -DLIB_OPT=-O3

# 控制台用 RTT、不用 UART（可选）
west build -p always -b nrf54lm20dk/nrf54lm20b/cpuapp bench_podmic_lm20 -d build_lm20_144_rtt -- -DEXTRA_CONF_FILE=rtt.conf
```

如果工作区默认用 sysbuild 且出问题，加上 `--no-sysbuild`。除了 `-DLIB_OPT=-O3` 不要改编译选项：库需要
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
| `BENCH,lib,podmic_adpcm 0.9.0 frame 144 tables 5,…` | 库版本、帧长、状态大小 |
| `BENCH,exact,…,PASS` | 位精确检查：编码包、无丢包解码、有丢包解码全部一致才是 PASS |
| `BENCH,cyc,enc_openloop,…avg=…,max=…,mhz_avg=…` | 默认编码器，每帧周期数，以及按 48 kHz 帧率折算的 MHz |
| `BENCH,cyc,dec_good / dec_lost` | 解码一个好包 / 一个丢包（隐藏） |
| `BENCH,cyc,1enc_openloop+4dec` | 1 路编码 + 4 路解码合计 |
| `BENCH,cyc,enc_abs / 1enc_abs+4dec` | ±1 搜索编码器（编译选项，只作参考） |
| `BENCH,cyc,split_push_first_chunk / split_push_other_chunk` | 拆分编码：adp_enc_push 每次送 1/3 帧（48 样点）的周期；每帧第一次 push 还要算上一帧那一半窗 |
| `BENCH,cyc,split_push_per_frame` | 每帧 push 合计（攒帧期间算，不在关键路径上） |
| `BENCH,cyc,split_finish` | adp_enc_finish：帧的最后一个样点之后到包出来的周期数（关键路径，直接加在延时上） |
| `BENCH,exact_split,…,PASS` | 拆分编码的包和整帧编码逐位一致 |
| `BENCH,fin_main,n=600,p50=…,p90=…,p99=…,max=…,frame0=…` 和 `BENCH,fin_main,max_at,…` | **adp_enc_finish 的分布**（正式库，3 遍 × 200 帧），以及最大值出在哪一帧。TX 的编码提前量按这里的最大值定 |
| `BENCH,fin_main_forced,…` | 强制最坏路径：每帧都让 LSF 求根的各级修复失败，最后走网格搜索（实际约十万帧一次），给出最坏情况的上限 |
| `BENCH,fin,…`、`BENCH,fin,topN,…`、`BENCH,fin,repair_frames=…`、`BENCH,fin_forced,…` | 同样的统计在打点副本上再跑一遍：最慢 8 帧各阶段的周期（ac / lev / a2lsf / quant）、需要修复区间的帧数、走网格的帧数 |
| `BENCH,prof,rram,enc / dec,<阶段>,<周期>` | 每个阶段每帧的平均周期 |
| `BENCH,micro,rram,…` | 单条指令序列的微测试（看浮点依赖链、RRAM 取指的代价） |
| `BENCH,end,…,status=PASS` | 一份报告结束；FAIL 表示位精确检查没过，周期数不可信，请一并发回 |

## 请发回

把完整的报告（从 `BENCH,begin` 到 `BENCH,end`）原样发回。顺序：
1. 144，-O2（默认）；
2. 144，-O3（`-DLIB_OPT=-O3`）；
3. 能跑的话再加 120。

nRF54H20 DK 上 0.9.0 的参考值（144 样点，每帧周期数，库代码在 TCM、码表在 RAM，-O2；括号里是 0.8.0）：
- 编码 88.0 k（87.5 k）；adp_enc_push 每帧合计 21.1 k；好包解码 18.9 k（18.2 k），丢包 15.8 k；1 编 + 4 解 163.5 k，最大 196.4 k（160.1 k）。
- adp_enc_finish：p50 65.6 k，p99 65.9 k，最大 66.2 k（65.4 k / 65.7 k / 66.0 k）；强制最坏路径 86.6 k（85.8 k）。
- 位精确检查 PASS（整帧和拆分编码、解码、丢包解码）。
- 120 和 0.8.0 相同：1 编 + 4 解 156.4 k，finish p50 57.4 k。

按射频组 0.7.2 的 LM20 / H20 比例（约 0.90）估算，0.9.0 在 LM20 上 144 的 1 编 + 4 解约 147 k，finish 最大约 60 k（128 MHz 上约 0.47 ms），以本包实测为准。TX 编码提前量按 0.6–0.65 ms 设计（含理论最坏路径的余量，见库 README 第 7 节）。

LM20 上 0.7.2 的实测（射频组）：1 编 + 4 解 159.6 k（最大 181.7 k），finish 平均 60.6 k、最大 71.5 k，好包解码 20.1 k。目标：1 编 + 4 解 ≤ 150 k。
LM20 的代码从 RRAM 执行，码表在 RAM，周期数和 H20 不同，这正是要测的。
