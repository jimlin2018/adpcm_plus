# podmic_adpcm_lm20_cycles：podmic_adpcm 0.9.0 在 nRF54LM20 上的最坏帧周期测试

用途：在 LM20（cpuapp，Cortex-M33，128 MHz，RRAM 缓存打开）上，用 DWT 周期计数器逐帧测量 0.9.0 编解码器的周期数，找出最坏帧，并和预算对比（1 编 + 4 解每帧 ≤ 150,000 周期）。

- 库：`../podmic_adpcm_v0.9/include`、`../podmic_adpcm_v0.9/src`，就是同一分支里交付的 0.9.0（144 样点，87 B，编解码器版本 0x83），不另外复制。
- 编译选项和 PodMic Air 集成一致（`samples/podmic_air/common/air_common.cmake`）：`-O2 -ffp-contract=off`。码表按库的默认放在 RAM，代码从 RRAM 执行（经缓存）。
- 本目录只有源码：没有 wav / zip / hex / elf / bin / adp。PCM 数据是 C 数组（`src/cyc_data.c`），只含合成信号。
- 不用射频、BT、USB、PMIC、I2C、GPIO。

## 每帧测什么

每帧的负载就是预算假设的负载：1 路编码 + 4 路解码。每个计时调用都关中断；输入帧在调用前先拷进 RAM。

| 项 | 内容 |
|---|---|
| `enc` | `adp_enc_push`（3 × 48 样点）+ `adp_enc_finish` |
| `fin` | 只算 `adp_enc_finish`（帧最后一个样点之后的关键路径，决定编码提前量） |
| `dec4` | 4 个解码器实例各解一次刚编出来的好包 |
| `total` | `enc` + `dec4`，和 150 k 预算比较 |

每段信号跑两种模式：

- `normal`：库按设备上的方式运行。
- `forced`：每次 `adp_enc_finish` 之前，把求根种子改成一个让所有修复级都失败的值（和 bench_podmic_lm20 的 `fin_main_forced` 相同）。这样每帧都走第 1–3 级修复和网格搜索，是编码器数据相关路径的上限。主机上整段素材里最坏的一帧（VCTK 语音里走网格搜索的一帧，不能放进仓库）和这个上限基本一样。

每种模式跑 3 遍，每遍都重新初始化编解码器：

- 第 1 遍为 `cold`：代码和数据第一次被访问，包含缓存未命中；
- 第 2、3 遍合起来为 `warm`。

结果可信性检查：

- **CRC**：每遍的包和解码输出（第 4 个解码器）的 CRC-32 都和 PC 上用同一份库算出的值（`src/cyc_ref.c`）比较，不一致时报告 `FAIL`，这时周期数不可信。
- **合理性**（任何一项不过，结论就是 `INVALID`，不会给出 `WITHIN` / `OVER`）：
  - 启动时 DWT 周期计数器（CYCCNT）必须在 30 秒内开始走，否则 `CYC,invalid,reason=cyccnt_not_advancing`；
  - 实测核心时钟（运行前、后各测一次）必须在 128 MHz ± 4 % 之内（`core_clock_out_of_range`；DK 实测 127.4 MHz）；
  - 每段、每种模式：CYCCNT 的增量必须等于「实测时钟 × 墙钟时间（系统定时器 GRTC，不依赖 DWT）」± 3 %（`cyccnt_vs_wall_clock`），测量途中调试器断开、计数器停走或暂停都会被发现；
  - 每帧：`total` 在 30,000–1,000,000 之间、`dec4` ≥ 20,000、`fin` ≥ 10,000 且 `enc` ≥ `fin`（全 0 的计数一定不过）。

## 重要：DWT 只在调试器保持连接时计数

nRF54LM20 上 DWT 周期计数器只有在调试器连着（调试域上电）时才走。**整个测量过程中 J-Link 必须一直连着**：烧录工具烧完会断开，所以烧完之后要在 30 秒内重新连上 J-Link（JLinkExe / JLinkRTTLogger / RTT Viewer 都可以），并一直保持到读完报告。没连上时程序会打印 `CYC,wait,cyccnt_stopped,...`，30 秒后仍不走就照样跑完，但报告结论是 `INVALID`。

## 信号段（`src/cyc_data.c`）

全部是合成信号。每段 64 帧（192 ms）。

挑选方法：在主机上用 callgrind 对整段素材做逐帧统计（1 编 + 4 解的指令数，42 个文件），找出每段素材最贵的一帧；信号段从这一帧之前 40 帧开始截取，让编码器状态先稳定下来。主机复核结果：截取后第 40 帧的指令数和整段素材里那一帧相同（差别 ≤ 0.03 k）。

| clip | 来源 | 源素材起始帧 | 主机：该帧指令数（normal） | 主机：段内最大（forced） |
|---|---|---|---|---|
| sweep | 合成对数扫频 20 Hz–20 kHz，−6 dBFS | 97 | 111.42 k（帧 137） | 126.59 k |
| whistle | 合成口哨（1–2.8 kHz 正弦 + 颤音 + 气声） | 958 | 116.55 k（帧 998） | 126.37 k |
| whistle_b | 同上，另一段 | 708 | 116.55 k（帧 748） | 126.40 k |
| v4_tones | 合成音调（测试向量输入 v4） | 360 | 116.69 k（帧 400） | 126.35 k |
| tone_bursts | 合成 300 / 1k / 3k / 7k / 12k Hz 猝发音，−12 dBFS | 1160 | 113.48 k（帧 1200） | 126.36 k |
| music_band | 合成乐队（tools/gen_music.band） | 775 | 116.49 k（帧 815） | 126.38 k |

主机参考（x86-64 gcc -O2，指令数，1 编 + 4 解每帧，不含主机第 0 帧的动态链接开销）：

- 42 个文件平均约 111.1 k；
- normal 模式最坏帧：合成信号 116.7 k（v4_tones 第 400 帧），全部素材 125.8 k（VCTK 语音，网格搜索帧，不在本测试里）；
- forced 上限 126.6 k。
- 最贵的帧都是 A→LSF 求根需要修复的帧（多 2.7 k 到 15 k）；音调帧、LSF 插值和 n3t 本身不贵（sweep 每帧几乎恒定）。
- 按 0.9.0 的 LM20 估计（147 k 对应主机 111.1 k，比例约 1.32）折算：平均约 147 k，normal 最坏约 154 k，forced 约 167 k。
- 这只是估计，以本测试的实测为准。

## 编译

本地验证过的环境：`/home/jim/wmp_nrf_rel` 工作区（Zephyr 2ea9eb8b，NCS toolchain fbf7391cab），两个板子都编译通过，没有库警告。

| 板子 | FLASH | RAM |
|---|---|---|
| nrf54lm20dk/nrf54lm20b/cpuapp | 176 KB | 60 KB |
| hendrix_rxlm/nrf54lm20a/cpuapp | 178 KB | 61 KB |

两种板子的时钟都是 128 MHz（板子默认），缓存都是 `CONFIG_CACHE_MANAGEMENT=y` + `CONFIG_EXTERNAL_CACHE=y`（板子默认），和 LM20 dongle 固件一样。控制台用 SEGGER RTT（dongle 没有 UART 控制台）。

```sh
cd /home/jim/wmp_nrf_rel          # west 工作区；hendrix_rxlm 板子来自 application/（wmp_nrf 模块）
APP=<仓库>/deliver/podmic_adpcm_lm20_cycles

# LM20 dongle（hendrix_rxlm，SWD 走 USB-C 的 A2/A3，需要专用转接线）
west build -p always --no-sysbuild -b hendrix_rxlm/nrf54lm20a/cpuapp -d build_lm20cyc_rxlm $APP

# 或 nRF54LM20 DK（PodMic Air 的 LM20 Tx 原型用的就是 DK）
west build -p always --no-sysbuild -b nrf54lm20dk/nrf54lm20b/cpuapp -d build_lm20cyc_dk $APP

# 可选：库用 -O3 编，比较用
west build -p always --no-sysbuild -b hendrix_rxlm/nrf54lm20a/cpuapp -d build_lm20cyc_rxlm_o3 $APP -- -DLIB_OPT=-O3
```

注意事项：

- hendrix_rxlm 板子需要 application/ 当前检出的分支里有 `boards/rode/hendrix_rxlm`（feature/rxlm-dongle-board 有）。
- 本目录的 `Kconfig` 声明了 hendrix_rxlm 板子默认值里用到的几个 RODE_* 符号（声明它们的 wmp_nrf 模块不参与本测试的编译，没有这些声明 Kconfig 会报 “defined without a type” 并中止）。测试本身不用它们。
- 一定要加 `--no-sysbuild`：本测试是不带 MCUboot 的单个镜像。`boards/hendrix_rxlm_nrf54lm20a_cpuapp.overlay` 去掉了 slot0 的 code-partition，镜像从 RRAM 起始地址链接。
- 不要改编译选项（`-ffp-contract=off`、不能用 `-ffast-math`），否则 CRC 检查会 FAIL。

## 烧录和读数

```sh
west flash -d build_lm20cyc_rxlm        # 或 build_lm20cyc_dk；不需要整片擦除，不要动 UICR / BICR
```

烧完后 30 秒内连上 J-Link 并保持连接（见上节）。读报告有两种办法：

### 办法 1：RTT

RTT 控制块 `_SEGGER_RTT` 的地址要明确告诉 JLinkRTTLogger（自动搜索在 LM20 上可能找不到）。地址从 .elf 里查：

```sh
arm-zephyr-eabi-nm build_lm20cyc_rxlm/zephyr/zephyr.elf | grep -E ' (_SEGGER_RTT|cyc_rep)$'
# 本次编译（两个板子相同）：20000470 B _SEGGER_RTT
JLinkRTTLogger -Device nRF54LM20A_M33 -If SWD -Speed 4000 -RTTAddress 0x20000470 -RTTChannel 0 lm20cyc_rtt.txt
```

报告里的 `CYC,addr` 行也会给出这两个地址（不过要先读到报告才看得到）。也可以用 JLinkRTTViewer（device nRF54LM20A_M33，SWD，4000 kHz，RTT control block 选 Address 并填上面的地址）。

### 办法 2：直接读 RAM（不依赖 RTT，推荐）

报告文本同时放在一个固定的、有名字的 RAM 缓冲区 `cyc_rep`（`.bss`，0x8018 = 32,792 字节）里：

| 偏移 | 长度 | 内容 |
|---|---|---|
| 0 | 12 | magic `CYCREPORT1`（后补 0） |
| 12 | 4 | status（小端 u32）：0 还在跑，1 PASS，2 FAIL（CRC 不一致），3 INVALID |
| 16 | 4 | len：文本字节数 |
| 20 | 4 | seq：RTT 重复打印的次数（只说明程序还活着） |
| 24 | 32768 | 文本，前 len 字节有效，格式与 RTT 输出完全相同（`CYC,` 开头的行） |

地址用上面的 `nm` 命令查（本次编译：hendrix_rxlm `0x20001B50`，DK `0x20001A18`，**每次重新编译都要重查**）。读的命令（`-USB` 后面填 J-Link 序列号；`sleep` 让测试先跑完，J-Link 在这期间一直连着）：

```sh
cat > dump.jlink <<'EOF'
sleep 20000
savebin lm20cyc_report.bin 0x20001B50 0x8018
exit
EOF
JLinkExe -USB <J-Link 序列号> -Device nRF54LM20A_M33 -If SWD -Speed 4000 -AutoConnect 1 -NoGui 1 -CommandFile dump.jlink
python3 -c "import struct,sys; b=open('lm20cyc_report.bin','rb').read(); m,s,n,q=b[:12],*struct.unpack('<3I',b[12:24]); print(m, 'status', s, 'len', n, file=sys.stderr); sys.stdout.write(b[24:24+n].decode())" > lm20cyc_report.txt
```

`savebin` 只读内存，不停 CPU、不复位。status 为 0 说明还没跑完，过几秒再读一次。读完退出 JLinkExe 之后计数器会停，但报告已经完整（status ≠ 0）。

运行过程：

1. 程序上电后，先等 DWT 周期计数器开始计数，再测实际核心时钟。
2. 然后跑完全部测试（6 段 × 2 种模式 × 3 遍 × 64 帧），约 4–5 秒。
3. 报告存在 RAM 缓冲区 `cyc_rep` 里，之后**每 5 秒在 RTT 上重复打印一份**（夹在 `CYC,begin,seq=…` 和 `CYC,end,seq=…,status=PASS/FAIL/INVALID` 之间）。终端晚连上也能收到完整报告。

**dongle 上的注意：** 这个镜像从 RRAM 地址 0 开始，会覆盖 dongle 原来的 MCUboot 和应用。测完要重新烧 dongle 的正常固件（RxLM 的 sysbuild merged hex）。

## 输出格式（全部是 `CYC,` 开头的行，逗号分隔）

| 行 | 含义 |
|---|---|
| `CYC,hdr,board=…,soc=…,zephyr=…,lib=podmic_adpcm 0.9.0,frame=144,pkt=87,lib_opt=-O2,cache_mgmt=1,external_cache=1` | 板子、库版本、编译选项、缓存配置 |
| `CYC,addr,cyc_rep=0x…,size=…,segger_rtt=0x…` | 报告缓冲区和 RTT 控制块的地址 |
| `CYC,clk,when=before/after,hz=…` | 用系统定时器校准出来的实际核心时钟（应约 128000000，±4 % 之外为 INVALID） |
| `CYC,rate,clip=…,mode=…,cyccnt=…,wall_us=…,expect=…` | 这一段这一模式的 CYCCNT 增量和按墙钟时间算出的预期值（相差 > 3 % 为 INVALID） |
| `CYC,invalid,…,reason=…` | 某项合理性检查没过（最多列 20 条） |
| `CYC,clip_info,clip=…,src=…,src_frame0=…,frames=64` | 信号段来源，以及它在源素材里的起始帧 |
| `CYC,check,clip=…,mode=normal/forced,pkt_crc=…,dec_crc=…,PASS/FAIL` | 包和解码输出的 CRC 与 PC 参考值是否一致（3 遍都要一致） |
| `CYC,clip=…,mode=…,pass=cold/warm,what=enc/fin/dec4/total,n=…,mean=…,p99=…,max=…,max_frame=…,src_frame=…` | 每帧周期数的平均、p99（最近秩）、最大值。`max_frame` 是最大值所在帧在段内的序号（0–63），`src_frame` 是它在源素材里的帧号。cold 的 n = 64，warm 的 n = 128 |
| `CYC,worst,mode=normal/forced,frames=all/excl_frame0,what=total,cyc=…,clip=…,max_frame=…,src_frame=…,pass=…,budget=150000,WITHIN/OVER/INVALID` | 所有信号段、所有遍中 1 编 + 4 解的最坏帧（4 行：normal / forced 各一行包含第 0 帧、一行不含第 0 帧；第 0 帧是 4 个解码器的启动帧），与 150 k 预算比较。任何检查不过时为 `INVALID` |
| `CYC,status,PASS/FAIL/INVALID,crc_fail=…,invalid=…` | 总结论：INVALID（合理性检查没过）优先于 FAIL（CRC 不一致） |

请把完整的一份报告（从 `CYC,begin` 到 `CYC,end`）原样发回，dongle 和 DK 能各测一份更好；如果方便，再加一份 `-DLIB_OPT=-O3`。

## 重新生成数据

只有改了库或改了信号段时才需要：

```sh
python3 tools/gen_cyc_data.py <adpcm_plus>/out/noise08/clips <adpcm_plus>/out/stage0/material/train
```

脚本会写 `src/cyc_data.c`；同时在 PC 上用 gcc 编译 `src/cyc_core.c` 和库，算出参考 CRC 写进 `src/cyc_ref.c`。需要 numpy 和 soundfile。
