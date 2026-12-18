# ADPCM 板上基准测试（nRF54H20 DK，app core）

日期：2026-12-17。状态：**镜像已构建，尚未烧录**。烧录命令被本机权限设置拦下（见第 6 节），所以第 5 节的板上结果表还是空的。

## 1. 目的
- 在 nRF54H20 的 app core（Cortex-M33）上测 ADPCM 编解码的真实开销。测 4 bit 和 5 bit 两种模式，分别测 encode、decode 和 predictor update。
- 指标是每个 120 样本包（48 kHz 下 2.5 ms）的 DWT 周期数，给出 avg 和 max。再换算成 320 MHz（H20）下的 CPU %，以及按 128 MHz 缩放的 CPU %（LM20 估计）。
- 在板上与 PC 参考做逐位比对，比 bitstream 和解码输出两项。
- 目标板按 Jim 的改动换成了 **nRF54H20 DK（PCA10175）**，不再是 TX A416CC。A416CC、dongle 881AED、C73C、CB23 和 PPK2 一律不碰。
- 本测试**不**把 ADPCM 移植进 WMP 产品固件。今后交给 RF 组 podmic_air 原型集成的是两样东西：codec 库（第三方 core 加 `codec/codec_if.c`），以及 `enc_packet` / `dec_packet` 包接口（120 样本、4/5 bit、1 字节头）。

## 2. 方法
### 2.1 代码与向量
- 用的是 `codec/codec_if.c` 在 HEAD（9fca996）的快照，blob 为 `a2348112b4cd`。`tools/bench_gen.py` 用 `git show` 把它取到 `build/bench_gen/codec_if.c`，PC 和板子编的是同一份文件。
  - 工作区里 codec_if.c 正被 stage 0 round 2 修改，本测试不受影响。
- 第三方 core 原地从 `third_party/adpcm_core/` 编译，不复制、不提交。CMake 和 bench_gen 会先检查该目录确实在 gitignore 里，否则拒绝构建。
- 测试向量共 1.5 s，即 600 包，由 `tools/bench_gen.py` 生成：

  | 段 | 包 | 内容 |
  |---|---|---|
  | voice | 0–299 | voice_f_close.wav 中能量最大的 0.75 s（从 3.20 s 起），峰值 -3 dBFS |
  | sweep | 300–499 | 50 Hz → 20 kHz 对数扫频，0.5 s，-6 dBFS |
  | burst | 500–599 | 2 kHz 猝发，20 ms 开 / 30 ms 关，-1 dBFS，硬起振，0.25 s |

- 输入为 int16；PC 和板子都以 `x << 16` 作为 Q31 送进编码器。
- 板上嵌入的数据：
  - 输入；
  - PC 的 4 bit 和 5 bit bitstream（全部字节）；
  - PC 解码输出的逐包 CRC32（完整解码输出放不进 392 KB，留在 PC 上，即 `build/bench_gen/dec4.i32` 和 `dec5.i32`）。
- 生成物都在 `build/bench_gen/`，已被 gitignore。

### 2.2 板上流程（`bench/src/bench_run.c`、`main.c`）
每个 bit 数跑 2 遍：第 0 遍用来预热，统计只取第 1 遍；第 0 遍的第 1 包单独报为 cold。
1. **encode**：新建 `wg_new(bits, 1)`，逐包调用 `wg_enc_packet`，结果与 PC bitstream 逐字节比较。
2. **decode**：新建 `wg_new(bits, 1)`，把 **PC 的 bitstream** 喂给 `wg_dec_packet`，输出的逐包 CRC32 与 PC 比较。解码因此不依赖编码结果。
3. **predictor update**：
   - 它不是独立调用。codec_if.c 在每个样本之后（`after_sample`）检查 `st.start_sidechain`，在 288 样本边界处**同步**调用 `adpcm_update_predictor()`，编码和解码两侧都如此。600 包里各有 250 次。
   - 原 WGO2 主循环是异步调用的，codec_if.c 里只在测试用的 `upd_delay` 中模拟这一点。
   - 为了单独计时又不改 codec_if.c 和 core，链接时加了 `-Wl,--wrap=adpcm_update_predictor`。每次调用经过 `bench/src/bench_wrap.c` 计时后再进入真实函数。
   - 报出的数字有这几组：
     - `upd_*`：每次 update 调用的周期；
     - `enc` / `dec`：整包周期，包含落在该包里的 update；
     - `*_noupd`：整包减去 update；
     - `*_pkt_with_upd`：只统计含 update 的包，即实际的最坏包。
4. **计时方式**：
   - 每包调用前后读 DWT CYCCNT，期间 `irq_lock`，并扣除空读开销。
   - 启动时用 DVFS 请求 320 MHz，与产品 cpu_freq.c 的做法相同。这个请求放在单独线程里，3 s 内没回应就按启动频率继续跑。
   - 跑测前后各用 CYCCNT 对 GRTC 计时 200 ms 量一次实际主频，报告中给出 `clk,when=boot/before/after`。
5. **输出**：全部结果先写入 RAM，再经 SEGGER RTT 通道 0 每 5 s 整份重发一次（`BENCH,begin`…`BENCH,end`），晚连上的 RTT 也收得到。用 `tools/bench_parse.py` 生成表格。

### 2.3 热点代码放在 RAM
- 用 `zephyr_code_relocate(... LOCATION APP_RAM0_TEXT_RODATA)` 把 codec_if.c、三个 core 文件和 bench_wrap.c 的 text 和 rodata（包括 FFT、cos 表、div/sqrt/log/exp 表）搬进 **cpuapp TCM**，地址 0x22000000，共约 29.3 KB。实测 `APP_RAM0` 占用 31512 / 32512 B（96.9 %），其余 2 KB 是 RTT。
  - 搬运在我们的 CMake 里完成，第三方源码不动。
  - 在 CMake 里传 `-DBENCH_RELOC=SRAM` 可改放到全局 RAM0x（经 cache），传 `NONE` 则留在 MRAM。
- 仍在 MRAM 里执行的只有 picolibc 的 `memset` / `memcpy`：每包一次 76 B 的 memset，外加 calloc 时的若干次。另有只在出错路径上才走到的 `puts` / `exit`，以及未调用的 `kmax_of` 用到的 double 运算辅助函数。
- 编码器/解码器状态在全局 RAM（cached）。codec_if.c 的 `wg_new` 会 calloc 约 270 KB，其中 256 KB 是 stage 0 的仪表数组 `upd_k[65536]`，不在音频路径上。集成时应去掉这一块，状态本身只有几 KB。
- 编译参数：`-O2 -DTARGET_DSP=0`，与 PC 版 `tools/build.sh` 相同。另外需要 `-include stdint.h`，因为 core 头文件依赖 glibc 间接引入 stdint，picolibc 不会。全局用 `CONFIG_SPEED_OPTIMIZATIONS`。

### 2.4 镜像
- 板型 `nrf54h20dk/nrf54h20/cpuapp`，**不用 sysbuild**。只出一个 app core 镜像：没有 MCUboot，没有 radio 镜像，也不生成 UICR/PERIPHCONF。
- `CONFIG_SOC_NRF54H20_CPURAD_ENABLE=n`，radio core 不会被启动。另外关掉了 BT、GPIO、I2C、REGULATOR、MFD、SERIAL 和 USB。
- 构建命令是 `bench/build_dk.sh`：nice 19，-j2，带 timeout，只读使用 `~/wmp_nrf_rel`（zephyr_2ea9eb8b 加各 module，不用 application/）。重复构建得到的 hex md5 完全相同。
- 产物：

  | 文件 | 大小 | md5 |
  |---|---|---|
  | `build/bench_dk/zephyr/zephyr.hex`（副本 `build/bench_dk_flash/adpcm_bench_v1.hex`） | 900316 B（bin 320052 B） | `0cace2d22fd735f45a003ede18702f0a` |
  | `build/bench_dk_flash/adpcm_bench_v1.elf` | — | `81afa60bd50fd751e2f8164c9b687511` |

  - hex 只覆盖 **0x0E030000–0x0E07E144** 这一段。IronSide SE 不带 MCUboot 时固定从 0x0E030000 启动 app core。
  - FLASH 用量 320052 B / 392 KB。
- RTT 控制块 `_SEGGER_RTT` 在 **0x22007A70**（TCM）。

## 3. PC 参考结果（`build/bench_gen/host_ref.json`、`host_bench.txt`）
- 同一份 `bench_run.c` 加同一套嵌入向量在 PC 上跑出 **PASS**：4/5 bit 的 bitstream 和解码 CRC 全部一致。这验证了比对逻辑本身。
- 参考质量（SNR，仅作参考）：

  | 段 | 4 bit | 5 bit |
  |---|---|---|
  | voice | 29.67 dB | 30.30 dB |
  | sweep | 34.88 dB | 42.20 dB |
  | burst | 13.21 dB | 11.31 dB |

  burst 段 5 bit 反而低于 4 bit，是硬起振的猝发所致，留给 stage 0 处理。
- x86 时间：Ryzen 4700U，TSC 1.996 GHz，单核，未关中断，因此 max 偏噪。这只是上板前的指示，**不能**直接换算成 M33 周期：

  | bits | encode 包 avg / max | encode 不含 update avg | update/次 avg / max | decode 包 avg / max | decode 不含 update avg |
  |---|---|---|---|---|---|
  | 4 | 26.7 / 47.7 us | 18.9 us | 18.7 / 28.9 us | 25.5 / 46.0 us | 17.7 us |
  | 5 | 27.5 / 47.3 us | 19.5 us | 19.1 / 27.0 us | 25.4 / 45.5 us | 17.5 us |

- 从中可以得出：
  - 一次 update 的开销大约等于一整包（120 样本）的逐样本编码。含 update 的包约为普通包的 2 倍，所以最坏包由 update 决定。
  - 4 bit 与 5 bit 的开销几乎一样。
- 板上粗估（**只是估计**）：M33 每包 15 万到 30 万周期，即 320 MHz 下约 19–38 %，128 MHz 下约 47–94 %。以板上实测为准。

## 4. 烧录方案（DK）
### 4.1 板子与现有固件（只读记录）
- J-Link OB 序列号 **1051169105**，PCA10175，nRF54H20 xxAA ENGC。FICR DEVICEID（0x0FFFE010/14）= `FC44B55F 0000EEA1`。
- 现有固件为 HENDRIX TX EETEST，USB 19f7:008a，bcdDevice 0x0008，iManufacturer "RODE"，serial A215EEA1FC44B55F。MRAM 中可读到的版本串：
  - 0x0E030000：MCUboot，"DE Hendrix MCUboot v2.3.0-dev-ce86ea3ff7b3"；
  - 0x0E040000 起：app，"Booting My Application v0.8.1119-release-a07b617701b8"，NCS v3.2.0-5dcc6bd39b0f，Zephyr v4.2.99-a57ad913cf4e；
  - radio 在 0x0E0E2000–0x0E0F2000；
  - PERIPHCONF 一带在 0x0E13F000–0x0E142000；
  - storage 在 0x0E1F4000。
- 已做只读备份：`build/bench_dk_flash/backup_mram_0E030000_1D0000.bin`，即 0x0E030000 起 1.9 MB，md5 `6f678f02ca4761b69e5367c6545ecb87`。
  - UICR（0x0FFF8000）用 AHB-AP 读不出来（"Could not read memory"），所以没备份。
  - 备份命令：`JLinkExe -USB 1051169105 -Device CORTEX-M33 -If SWD -Speed 4000 -JLinkScriptFile …/nohalt.JLinkScript -CommandFile build/bench_dk_flash/backup.jlink`（只有 savebin）。

### 4.2 每次烧录前的检查（`tools/bench_dk.py check`，只读）
1. 确认没有其他进程占用 J-Link：JLinkExe、GDB server、nrfutil program/reset 都算；VS Code 的 `nrfutil-device list --hotplug` 不算。
2. `nrfutil device list` 中能找到 1051169105，且型号为 PCA10175。
3. `JLinkExe -USB 1051169105 … mem32 0x0FFFE010 2` 读出 `FC44B55F 0000EEA1`。

- 任一项不符就不烧。
- 2026-12-17 16:37 已实跑一次，结果为 CHECK OK，日志在 `build/bench_dk_flash/check_*.log`：
  ```
  J-Link holders: none
  1051169105 / J-Link / Board version PCA10175
  JLinkExe -USB 1051169105 mem32 0x0FFFE010 2 -> 0FFFE010 = FC44B55F 0000EEA1
  CHECK OK: J-Link 1051169105, PCA10175, DEVICEID 0000EEA1 FC44B55F
  ```

### 4.3 烧录命令（未执行）
```
cd ~/adpcm_plus
. ~/nr_training/out/board_rec_2026-12-08/ncs_env.sh
python3 tools/bench_dk.py flash build/bench_dk_flash/adpcm_bench_v1.hex
```
- 脚本先确认 hex 只落在 0x0E030000 加 392 KB 范围内，再跑 4.2 的检查，然后执行：
  ```
  nrfutil device program --serial-number 1051169105 --family nrf54h --core application \
      --firmware build/bench_dk_flash/adpcm_bench_v1.hex \
      --options chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,verify=VERIFY_READ,reset=RESET_NONE
  nrfutil device reset --serial-number 1051169105 --family nrf54h
  ```
- **写入范围只有 MRAM 0x0E030000–0x0E07E144**（约 312 KB）：
  - 只擦写这段，不做 chip/full erase，不 recover；
  - 不写 BICR、UICR、PERIPHCONF，不写 radio 区，不动 secure domain / IronSide。
  - 注意：nrfutil 默认是 ERASE_ALL，所以必须显式带上 `chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE`。
- 烧录后的影响：
  - EETEST 的 MCUboot（0x0E030000）和 app 前约 250 KB 会被覆盖，旧固件随之失效。
  - 旧的 radio 镜像和 PERIPHCONF 还留在 MRAM，但 radio core 不会被启动，保持空闲。
  - 如需恢复，可把备份 bin 从 0x0E030000 写回。按 Jim 的指示，测完不恢复，benchmark 留在 DK 上。
- 日志写到 `build/bench_dk_flash/flash_*.log`，内容包括 md5、范围、检查输出和命令输出。
- 烧录或复位失败时就停下记录，不做 recover / erase / 任何修补，等 Jim。

### 4.4 读结果（只读，不停核）
```
python3 tools/bench_dk.py rtt build/bench_dk_flash/adpcm_bench_v1.elf 40 build/bench_dk_flash/rtt_v1.log
python3 tools/bench_parse.py build/bench_dk_flash/rtt_v1.log --md build/bench_dk_flash/result_v1.md
```
RTT 由 JLinkGDBServerCLExe 以 `-nohalt` 方式读取，结束时按 PID 停掉 server。

### 4.5 风险
- **PERIPHCONF / UICR 不是本镜像生成的**，而是 EETEST（hendrix 板定义）留下的。
  - 本镜像若自己生成，会多出 21 条 GPIO/IRQ 相关条目。这些主要对应 DK 的 LED、按键和 UART 引脚，本测试都不用。
  - 系统定时器只轮询 GRTC 计数，主流程不依赖中断，DVFS 请求也有超时兜底。
  - 万一镜像起不来，正规做法是用 sysbuild 一起写 DK 自己的 UICR 和 PERIPHCONF。这要写 UICR，**需要 Jim 另行决定**。
- 如果 DVFS 请求失败，会按启动主频跑。报告里有实测主频，CPU % 以实测为准，同时给出按 320 MHz 换算的数字。

## 5. 板上结果（待烧录后填写）
| bits | 操作 | n | avg 周期 | max 周期 | avg % @320 | max % @320 | avg % @128 | max % @128 |
|---|---|---|---|---|---|---|---|---|
| 4 | encode（整包，含 update） | 600 | | | | | | |
| 4 | encode（不含 update） | 600 | | | | | | |
| 4 | predictor update（编码侧，每次） | 250 | | | | | | |
| 4 | decode（整包，含 update） | 600 | | | | | | |
| 4 | decode（不含 update） | 600 | | | | | | |
| 4 | predictor update（解码侧，每次） | 250 | | | | | | |
| 5 | encode（整包，含 update） | 600 | | | | | | |
| 5 | encode（不含 update） | 600 | | | | | | |
| 5 | predictor update（编码侧，每次） | 250 | | | | | | |
| 5 | decode（整包，含 update） | 600 | | | | | | |
| 5 | decode（不含 update） | 600 | | | | | | |
| 5 | predictor update（解码侧，每次） | 250 | | | | | | |

- 预算：2.5 ms/包，320 MHz 下为 800000 周期，128 MHz 下为 320000 周期。
- 128 MHz 一栏只是把周期数原样缩放，**没有计入** LM20 的 flash 等待周期和 cache 差异。
- 实测主频：boot ___ MHz，测前 ___ MHz，测后 ___ MHz；DVFS rc ___。

| bits | bitstream 不一致字节 / 包 | 解码不一致包（CRC） | 第一个不一致 |
|---|---|---|---|
| 4 | | | |
| 5 | | | |

## 6. 本次未完成的事
- 烧录（4.3）被本机 Claude Code 权限设置拦下，原因是 "Destructive or Unwanted Actions"，因此一条写命令都没执行。
- 板子仍跑 EETEST，没有改动。之前只做过只读操作：check 和 MRAM 备份。
- 若要放行，需要 Jim 本人执行 4.3 的命令，或在权限设置里允许这条 nrfutil 命令。

## 7. 文件
- `bench/CMakeLists.txt`、`prj.conf`、`build_dk.sh`、`src/{main.c,bench_run.c,bench_wrap.c,bench.h}`、`host/{bench_ref.c,bench_host.c}`
- `tools/bench_gen.py`（向量、PC 参考、PC 跑测）、`tools/bench_parse.py`（生成表格）、`tools/bench_dk.py`（检查、烧录、RTT）
- 生成物（gitignored）：`build/bench_gen/`、`build/bench_dk/`、`build/bench_dk_flash/`

## 板上实测结果（2026-12-18，H20 DK）

**结论：逐位比对通过；但计算量远超预估，按现在的原版算法，LM20（128 MHz）跑不动，H20 上单端也接近满载。**

### 刷写记录
| 版本 | 镜像 md5 | 命令 | 刷前核对 | 结果 |
|---|---|---|---|---|
| v1 | 0cace2d22fd735f45a003ede18702f0a | `python3 tools/bench_dk.py flash build/bench_dk_flash/adpcm_bench_v1.hex`（nrfutil program --core application，ERASE_RANGES_TOUCHED_BY_FIRMWARE，VERIFY_READ） | J-Link 1051169105，PCA10175，FICR 0000EEA1 FC44B55F，OK | 刷写 OK，逐位比对 PASS。DWT CYCCNT 要调试器连上才走，大部分周期数为 0，作废 |
| v2 | a3222edab0f2e347f942d68addcd8bc3 | 同上，adpcm_bench_v2.hex | 同上，OK | 刷写 OK。启动后等 CYCCNT 真正走起来再测。**以下数据来自 v2** |

实测主频 319.0 MHz（DVFS 请求返回 −2，但启动就在 320 MHz）。热点代码在 TCM（RAM）里执行。600 包（语音 300、扫频 200、tone burst 100）。

### 周期数（每包 120 个采样；预算 2.5 ms = 319 MHz 下 797,727 周期 / 128 MHz 下 320,000 周期）
| bit | 操作 | 平均周期 | 最大周期 | 平均 % @319 | 最大 % @319 | 平均 % @128 | 最大 % @128 |
|---|---|---|---|---|---|---|---|
| 4 | 编码（含落在本包的预测器更新） | 499,208 | 735,691 | 62.6 | 92.2 | 156.0 | 229.9 |
| 4 | 编码，不含更新 | 334,723 | 339,988 | 42.0 | 42.6 | 104.6 | 106.2 |
| 4 | 预测器更新（每次） | 394,766 | 396,941 | 49.5 | 49.8 | 123.4 | 124.0 |
| 4 | 解码（含更新） | 500,162 | 782,323 | 62.7 | 98.1 | 156.3 | 244.5 |
| 4 | 解码，不含更新 | 335,675 | 392,521 | 42.1 | 49.2 | 104.9 | 122.7 |
| 5 | 编码（含更新） | 505,230 | 748,038 | 63.3 | 93.8 | 157.9 | 233.8 |
| 5 | 编码，不含更新 | 340,736 | 352,553 | 42.7 | 44.2 | 106.5 | 110.2 |
| 5 | 预测器更新（每次） | 394,787 | 396,901 | 49.5 | 49.8 | 123.4 | 124.0 |
| 5 | 解码（含更新） | 510,988 | 775,824 | 64.1 | 97.3 | 159.7 | 242.4 |
| 5 | 解码，不含更新 | 346,493 | 410,798 | 43.4 | 51.5 | 108.3 | 128.4 |

128 MHz 一栏是按周期数直接折算，没有算 LM20 的存储等待和 cache 差别，以后用 LM20 DK 实测。

- 每个采样约 2,800 周期（不含更新），更新每次约 39.5 万周期（每 288 个采样一次，同步执行，落在哪一包哪一包就多 ~49 %）。
- 平均下来单端约 200 MHz（319 MHz 的 63 %）。之前按主机指令数估的「一端 30–36 MHz」**低估了约 6 倍**，以实测为准。
- 5 bit 只比 4 bit 多约 1–2 %。

### 逐位比对
| bit | 码流 | 解码输出 |
|---|---|---|
| 4 | 36,600 字节，0 错 | 72,000 采样，0 包错 |
| 5 | 45,600 字节，0 错 | 72,000 采样，0 包错 |

### 对阶段 1 的含义（只列方向，不改算法）
- 不优化的话，LM20 上编码或解码任何一端都放不下；H20 上一端平均 63 %、最坏 98 %，也没有余量。
- 必须做：预测器更新拆分到多个包里分摊（或降频）、逐采样系数插值（80 次乘法）简化、40 抽头预测用 M33 DSP 指令（SMLAD 等）。这些属于阶段 1，等子公司方案或 12-31 再定。

## 解码器 ARM 优化（2026-12-18，H20 DK，`bench_dec/`）

### 结论
1. **16 位历史 + SMLALD 不合格，不采用。** PC 上对 17 个阶段 0 测试片段，加上合成单音和对数扫频，分别跑 12 阶和 16 阶，共 50 组。Q15 历史解码器与 Q31 历史解码器的输出差：
   - 最好的一组是 −71.9 dB，最差的一组是 +19.2 dB，**没有一组低于 −80 dB**；
   - 只把历史换成 Q15、系数不变（B−C），最差也有 +19.2 dB；
   - 零激励极限环 5–131 LSB（Q31 路径 ≤ 0.002 LSB）；
   - 高频单音、口哨和 tone burst 上，啸叫检测器对 Q15 路径报了 58 次，对 Q31 路径报 0 次；
   - 改成向零截断（`-DKQD_TRUNC0`）也不行：最差 +13.3 dB，极限环 172 LSB，啸叫 93 次。
   
   **第 2 步的定点参考也必须用 Q31 历史 + Q27 系数（SMLAL，64 位累加）**，不要用 Q15 历史。
2. **优化后的 Q31 解码器（arm_mram）**，单个实例，每包 120 样本，MHz 按 48 kHz、400 包/秒折算：

   | 阶数 | 平均周期/包 | 平均 MHz | 最坏周期/包 | 最坏 MHz |
   |---|---|---|---|---|
   | 16 | 16,393 | 6.56 | 18,410 | 7.36 |
   | 12 | 13,800 | 5.52 | 15,315 | 6.13 |

   - 换算成主频占用：16 阶平均占 319 MHz 的 2.05 %、128 MHz 的 5.12 %，最坏占 128 MHz 的 5.75 %。
   - 丢包外推每包 12.2k 周期（最坏 13.0k），比正常包轻，最坏包都出现在正常包。
   - 与第 1 轮的前向解码模型相比，16 阶从 24.4k 降到 16.4k 周期/包（−33 %），12 阶从约 19.2k 降到 13.8k（−28 %）。
3. **总预算（1 编码 + 4 解码，128 MHz 下 40–50 MHz 算合格）：**
   - 4 个 16 阶解码器平均 26.2 MHz，4 个同时出最坏包时 29.4 MHz。
   - 编码器在第 1 轮实测 46 MHz（16 阶，未优化），总计 72 MHz，**现在不合格**。
   - 如果编码器做到第 1 轮估计的 12–16 MHz，总计 38–42 MHz，**合格**。
   - 换个角度：要让总量不超过 50 MHz，编码器在 16 阶下平均不能超过 23.8 MHz（按最坏不超过 20.6 MHz）；12 阶下平均不能超过 27.9 MHz。
   - **5 MHz/解码器（拉伸目标）**：12 阶平均 5.52 MHz，差 10 %；16 阶差 31 %。第 7 节列出两项可以达到的改动，都要 Jim 定。
4. **H20 上：代码放 MRAM（带 I-cache），并且编译时加 `-fno-schedule-insns`。**
   - 代码放 TCM（APP_RAM0）反而慢 12–13 %：16 阶 18.3k 对 16.4k 周期/包。
   - 不加 `-fno-schedule-insns`（GCC 默认调度）：MRAM 上慢 18 %，TCM 上慢 19 %。
   - -O3 没有收益。
   - 纯 C 路径（KQ_FORCE_C）慢 32 %。
5. **逐位一致：** 6 个变体在 DK 上全部与 PC 逐位一致，包括：
   - 8 项解码器测试；
   - 真实码流的 Q31 / Q15 路径、16 阶 / 12 阶解码，每种 4 次；
   - 一次出两点与一次出一点的合成比对。

### 1. 精度验证（PC，`tools/kernels_decprec.py`、`kernels/test/kq_decprec.c`）

**编码器模型。** 用我们自己的简单前向编码器模型（不读 codec_ref/），与解码器 A 闭环运行。参数如下：
- 每包 120 样本；每子块 40 样本，一个比例因子；
- 12 阶或 16 阶 LPC，换成 LSF 后按子块插值；
- 5 bit 残差，用暂代的量化表 `kq_qtab_placeholder`。

**比较的四个解码器（都吃同一码流）：**

| 代号 | 历史 | 系数 | 累加 |
|---|---|---|---|
| A | Q31 | Q27 | SMLAL，64 位 |
| B | Q15 | Q12 | SMLALD，64 位 |
| C | Q31 | Q12 | 用来单独看系数精度的影响 |
| F | double | double | — |

**判据：**
- B−A < −80 dB，按整段算，也按最差 20 ms 段算，都以信号功率为参考；
- 零激励极限环：任一时刻把激励清零跑 2000 样本，记录最后 1000 样本的最大绝对值；
- 片段末尾 1 s 静音里的残留；
- 啸叫用 `tools/metrics.squeal`。

**材料：**
- `out/stage0/material/test` 下全部 17 个片段；
- 合成单音：100 Hz、1 kHz、5 kHz、15 kHz（−6 dBFS），1 kHz（−40 dBFS），440 Hz（−70 dBFS）；
- 对数扫频：−3 dBFS 和 −40 dBFS；
- 每个片段后面加 1 s 静音。

**结果节选**（舍入到最近；完整表见 `build/kdec/decprec.md`，截断变体见 `build/kdec_trunc/decprec.md`）：

| 片段 | 阶 | B−A 整段 dB | B−A 最差 20 ms dB | B−C（只换 Q15 历史）dB | 零激励极限环 B（LSB） | 静音尾 B（LSB） | 啸叫 A/B |
|---|---|---|---|---|---|---|---|
| voice_f_close | 16 | −30.1 | −16.3 | −49.4 | 95 | 5 | 0/0 |
| voice_m_close | 16 | −27.3 | −18.7 | −49.8 | 83 | 0 | 0/0 |
| voice_f_far | 16 | −28.8 | −12.2 | −42.5 | 75 | 3 | 0/0 |
| near_fullscale | 16 | −18.7 | +3.4 | −24.8 | 81 | 25 | 0/0 |
| sweep | 16 | −28.0 | −16.1 | −53.5 | 117 | 1 | 0/0 |
| sweep_log_−3dB | 16 | −27.7 | +7.5 | −42.2 | 89 | 2 | 0/0 |
| sweep_log_−40dB | 16 | −17.9 | −10.5 | −18.4 | 96 | 2 | 0/0 |
| tone_1000Hz_−6dB | 16 | −20.8 | −20.7 | −49.6 | 30 | 24 | 0/0 |
| tone_15000Hz_−6dB | 16 | −20.2 | +0.2 | −51.2 | 28 | 2 | 0/24 |
| tone_1000Hz_−40dB | 16 | −6.0 | −5.0 | −8.6 | 93 | 23 | 0/0 |
| tone_440Hz_−70dB | 16 | +19.2 | —* | +19.2 | 94 | 94 | 0/1 |
| whistle | 12 | −30.4 | −26.6 | −46.6 | 37 | 31 | 0/6 |
| tone_bursts | 12 | −24.7 | −21.4 | −42.2 | 105 | 69 | 0/5 |

\* 信号太弱，没有达到 20 ms 段的计算门限。

全部 50 组的汇总：

| 变体 | B−A 最好 / 最差 dB | B−C 最好 / 最差 dB | 极限环 B 最大（LSB） | 啸叫 B 合计 | Q31 路径（A）极限环 / 啸叫 |
|---|---|---|---|---|---|
| 舍入（默认） | −71.9 / +19.2 | −90.9 / +19.2 | 131 | 58 | ≤ 0.002 LSB / 0 |
| 向零截断（`-DKQD_TRUNC0`） | −74.1 / +13.3 | −83.6 / +13.4 | 172 | 93 | ≤ 0.002 LSB / 0 |

**为什么 Q15 不行：**
- 前向自适应合成滤波器的极点常常紧贴单位圆（尖峰共振），对系数和历史的微小差别都极其敏感。连 A 对 double 解码器 F 也只有 −15 到 −40 dB，所以编码器和解码器之间必须逐位一致。
- Q15 历史每个采样都引入 ±0.5 LSB 的舍入噪声，再被尖峰共振放大到几十个 LSB，于是出现极限环和啸叫。
- 低电平信号（−40 dBFS、−70 dBFS）上，这个噪声和信号本身一样大。
- 换成截断只是改变偏置的方向，问题不会消失。

**LSF→LPC 的精度（32 位，Q20 多项式，SMMULR）**：与 double 比较，1995 组随机 LSF（最小间距 64，约 47 Hz）：
- 系数最大误差 1.7e−3（−55 dB）；
- 平均谱失真 0.021 dB，最大 2.1 dB；有 1 组超过 2 dB，没有超过 4 dB 的。超过 1 dB 的 5 组都是间距约 47 Hz 的近乎不稳定的共振。
- 另有 5 组的 |a| ≥ 16，超出 Q27 范围。这种情况下 `lsf_to_lpc` 返回 1，解码器保留上一组预测器，并计入 `n_range`。真实码流里 n_range = 0。

### 2. 实现（`kernels/kq_dec.c`，只做与最终参数无关的部分）
- **合成 FIR：**
  - 12 阶和 16 阶共用一条代码：系数反序，补零到 16 抽头。
  - 线性历史：每个样本只存一次，每个子块末尾搬 16 个值。
  - **一次出两点**：y[i+1] 只有最新一个抽头依赖 y[i]，所以 y[i+1] 的另外 15 个抽头和 y[i] 一起算，共用每一次历史和系数的读取。这与一次出一点逐位一致（64 位和与求和顺序无关），速度快 23 %（2,786 对 3,600 周期/子块）。
- **LSF→LPC：** 每子块先做整数 LSF 插值，再展开 Q20 多项式（SMMULR）。|a| ≥ 16 时拒收，保留上一组预测器。
- **反量化：** 每个子块先由比例因子算出 32 项残差表（Q31，饱和），逐样本只查表并做 QADD 饱和加。
- **丢包外推：**
  - 激励置零，用上一包最后一个子块的系数继续预测；
  - 每个新输出乘 γ = 0.998（Q15），也就是历史按 γ 衰减；
  - 丢失 2.5 ms 后加线性淡出，再过 10 ms（600 样本）到零；
  - 收到第一个好包时不做 LSF 插值（上一组 LSF 直接取当前组）。
  
  γ 和淡出长度都是暂代值，放在结构体里，可以改。
- 编码器（延迟判决、LSF 预测、噪声反馈）按要求没有动。

### 3. H20 实测（nRF54H20 DK，app core，实测 319.4 MHz）

**测试方法：**
- 码流：voice_f_close 的前 400 包，由我们自己的编码器模型产生，16 阶。
- 丢包图样：每 37 包丢 1 包，第 200–205 包连丢 6 包（超过淡出时长），第 300–301 包连丢 2 包。
- 同一组包也按 12 阶解码（只取前 12 个 LSF），用来测 12 阶。
- 计时：每包读 DWT 周期，计时时关中断。
- "warm" 指同一段码流刚解过一遍；"after others" 指其他变体刚跑完，cache 里是它们的代码。最坏值取两者中较大的。

**变体与结果（每包周期；MHz @48k = 周期/包 × 400）：**

| 变体 | 代码位置 | 编译 | 路径 | 阶 | 正常包 avg | 正常包 max | 丢包 avg | 丢包 max | 全部 avg | 最坏包 | MHz avg | MHz 最坏 | % @319 avg | % @128 avg | % @128 最坏 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **arm_mram** | MRAM | -O2 -fno-schedule-insns | q31 | 16 | 16,601 | 18,410 | 12,218 | 13,028 | 16,393 | 18,410 | **6.56** | **7.36** | 2.05 | 5.12 | 5.75 |
| **arm_mram** | MRAM | 同上 | q31 | 12 | 13,875 | 15,315 | 12,298 | 13,027 | 13,800 | 15,315 | **5.52** | **6.13** | 1.73 | 4.31 | 4.79 |
| arm_mram | MRAM | 同上 | q15 | 16 | 14,763 | 15,955 | 8,767 | 9,902 | 14,478 | 15,955 | 5.79 | 6.38 | 1.81 | 4.52 | 4.99 |
| arm_mram | MRAM | 同上 | q15 | 12 | 12,030 | 13,570 | 8,720 | 9,902 | 11,873 | 13,570 | 4.75 | 5.43 | 1.49 | 3.71 | 4.24 |
| arm_mram_sched | MRAM | -O2（GCC 默认调度） | q31 | 16 | 19,716 | 21,974 | 13,178 | 13,756 | 19,405 | 21,974 | 7.76 | 8.79 | 2.43 | 6.06 | 6.87 |
| arm_mram_sched | MRAM | 同上 | q31 | 12 | 17,021 | 18,594 | 13,125 | 13,731 | 16,836 | 18,594 | 6.73 | 7.44 | 2.11 | 5.26 | 5.81 |
| arm_mram_o3 | MRAM | -O3 -fno-schedule-insns | q31 | 16 | 16,670 | 18,877 | 12,474 | 13,028 | 16,470 | 18,877 | 6.59 | 7.55 | 2.06 | 5.15 | 5.90 |
| arm_mram_o3 | MRAM | 同上 | q31 | 12 | 14,040 | 15,579 | 12,269 | 13,027 | 13,956 | 15,579 | 5.58 | 6.23 | 1.75 | 4.36 | 4.87 |
| arm_tcm | TCM（APP_RAM0） | -O2 -fno-schedule-insns | q31 | 16 | 18,525 | 19,016 | 14,379 | 15,255 | 18,328 | 19,016 | 7.33 | 7.61 | 2.30 | 5.73 | 5.94 |
| arm_tcm | TCM | 同上 | q31 | 12 | 15,676 | 17,028 | 14,370 | 15,255 | 15,614 | 17,028 | 6.25 | 6.81 | 1.96 | 4.88 | 5.32 |
| arm_tcm | TCM | 同上 | q15 | 16 | 15,798 | 16,121 | 9,642 | 10,969 | 15,506 | 16,121 | 6.20 | 6.45 | 1.94 | 4.85 | 5.04 |
| arm_tcm_sched | TCM | -O2（GCC 默认调度） | q31 | 16 | 22,186 | 22,616 | 15,789 | 16,223 | 21,882 | 22,616 | 8.75 | 9.05 | 2.74 | 6.84 | 7.07 |
| arm_tcm_sched | TCM | 同上 | q31 | 12 | 19,342 | 20,634 | 15,789 | 16,223 | 19,173 | 20,634 | 7.67 | 8.25 | 2.40 | 5.99 | 6.45 |
| c_mram | MRAM | C 孪生，-O2 -fno-schedule-insns | q31 | 16 | 22,023 | 24,337 | 13,706 | 14,819 | 21,628 | 24,337 | 8.65 | 9.73 | 2.71 | 6.76 | 7.61 |
| c_mram | MRAM | 同上 | q31 | 12 | 18,980 | 20,840 | 13,704 | 14,819 | 18,729 | 20,840 | 7.49 | 8.34 | 2.35 | 5.85 | 6.51 |
| c_mram | MRAM | 同上 | q15 | 16 | 29,711 | 31,607 | 22,415 | 23,725 | 29,364 | 31,607 | 11.75 | 12.64 | 3.68 | 9.18 | 9.88 |

完整表（包括所有变体的 q15 路径）由 `python3 tools/kernels_dec_parse.py build/kdec_dk_flash/rtt_v3.txt` 生成。

**各部分（每次调用的周期，avg / max，16 阶码流，正常包）：**

| 变体 | lsf_to_lpc 12 阶 | lsf_to_lpc 16 阶 | sub_coef 16 阶（插值 + LSF→LPC + 反序） | deq_table | synth32（一次两点，40 样本） | synth32_1（一次一点） | synth16 |
|---|---|---|---|---|---|---|---|
| arm_mram | 1,033 / 1,115 | 1,486 / 1,621 | 2,061 / 2,281 | 592 / 761 | 2,786 / 3,015 | 3,600 / 3,672 | 2,056 / 2,276 |
| arm_mram_sched | 1,055 / 1,160 | 1,472 / 1,755 | 2,066 / 2,373 | 649 / 728 | 3,834 / 4,084 | 3,648 / 3,951 | 2,744 / 3,160 |
| arm_mram_o3 | 1,122 / 1,331 | 1,513 / 1,593 | 2,069 / 2,342 | 576 / 739 | 2,820 / 3,062 | 3,710 / 4,212 | 2,064 / 2,393 |
| arm_tcm | 1,054 / 1,135 | 1,508 / 1,567 | 2,157 / 2,222 | 587 / 589 | 3,337 / 3,358 | 3,943 / 3,947 | 2,314 / 2,319 |
| arm_tcm_sched | 1,080 / 1,162 | 1,548 / 1,611 | 2,182 / 2,248 | 629 / 631 | 4,485 / 4,504 | 4,383 / 4,387 | 3,138 / 3,143 |
| c_mram | 1,117 / 1,201 | 1,612 / 1,676 | 2,268 / 2,479 | 717 / 1,057 | 4,274 / 4,430 | 4,075 / 4,229 | 6,712 / 7,458 |

**16 阶正常包的构成**（arm_mram，每包 3 个子块）：
- 合成 3 × 2,786 = 8.4k，占 50 %；
- sub_coef 3 × 2,061 = 6.2k，占 37 %；
- deq_table 3 × 592 = 1.8k，占 11 %；
- 其余为调用开销。

SMLALD（synth16）只比 Q31 一次两点的 synth32 快 26 %，整包只快 12 %，精度却不合格，所以放弃它的代价不大。

**H20 的发现：**
- **MRAM（带 I-cache）比 TCM 快约 11 %**（TCM 慢 12–13 %），与第 1 轮内核测试一致。
  - TCM 的周期数非常稳定（max 比 avg 高约 4 %）；MRAM 因为 cache，max 比 avg 高约 12 %。
  - 解码器不需要搬进 TCM。
- **`-fno-schedule-insns` 必须加。**
  - GCC 的 sched1 把读取提到内联汇编 MAC 前面，结果寄存器溢出。一次两点的 synth32 受害最重：3,834 对 2,786，慢 38 %；默认调度下它甚至比一次一点的版本还慢。
  - 整包慢 18 %（MRAM）或 19 %（TCM）。
  - 建议对整个编解码源文件都加这个选项。
- **-O3 没有收益**（整包 +0.5 %），用 -O2。
- **ARM DSP 内联汇编比纯 C 快 24 %**（Q31 路径，16 阶：16.4k 对 21.6k）。
  - Q15 路径的 C 版本很慢（29.4k），因为 C 里没有 SMLALD。
  - 所有 C 孪生的结果都与 ARM 版逐位一致。
- **开机后第一次解码慢 2.3 倍（一次性）。**
  - 现象：开机后第一次解码这段码流时，arm_mram 的 16 阶平均 38.1k 周期/包，之后每一轮都是 16.6k。
  - 原因：慢在第一次读 MRAM 里的码流常量（约 62 KB）。只烧录后复位与只复位（不烧录）两种情况都能复现，其他变体随后读同一码流时不再变慢。
  - 粗算：每条 32 B cache 行第一次读要多约 4,000 周期，约 13 µs。
  - 对产品的含义：收到的包在 RAM 里，不受影响；但解码用到的常量表（cos、pow2、量化表）也在 MRAM 里，**初始化时应先完整读一遍预热，或者复制到 RAM**。原因还没有查清。
- **不能在全局 RAM（RAM0x，0x2f000000）里执行代码。**
  - v1 用 `zephyr_code_relocate LOCATION RAM` 把一个变体放到那里，第一次调用就停住了：Zephyr 的 MPU 把 RAM0x 中 `.ramfunc` 以外的部分设成不可执行。
  - v2 起去掉了这个变体。如果以后要从 RAM0x 执行，需要放进 `.ramfunc` 或改 MPU 配置。

### 4. LM20 的注意事项（RRAM，128 MHz，未实测）
- 以上周期数都在 H20 上测得：代码在 MRAM 并经 I-cache，主频 319 MHz。**128 MHz 一栏只是按周期数折算**，没有计入 LM20 的 RRAM 等待周期，也没有计入它的 cache 大小或有无。
- 在 H20 上 MRAM 加 cache 比 TCM 快，这个结论**不能直接搬到 LM20**：
  - RRAM 的读等待和 cache 结构都不同；
  - 如果 LM20 的 cache 小或命中率低，热循环可能要放进 RAM 执行，并重新确认 MPU 的执行权限（H20 的 RAM0x 默认不可执行）。
- `-fno-schedule-insns` 与 GCC 版本有关（这里是 Zephyr SDK GCC 14.3）。在 LM20 的工具链上要再查一次溢出（看 objdump 中热循环里的栈访问）。
- "第一次读 MRAM 常量慢"是 H20 上观察到的现象，LM20 的 RRAM 要单独测。
- 在 LM20 上，16 阶单个解码器按折算最坏占 5.8 %，4 个占 23 %（不含存储等待）。**最后以 LM20 DK 实测为准。**

### 5. 总预算：1 编码 + 4 解码（目标：128 MHz 下合计 40–50 MHz）

| 项目 | 16 阶 MHz | 12 阶 MHz | 来源 |
|---|---|---|---|
| 解码 ×4，平均 | 26.2 | 22.1 | 本节，arm_mram，q31 |
| 解码 ×4，4 路同时出最坏包 | 29.4 | 24.5 | 本节 |
| 编码，第 1 轮实测（未优化） | 46 | 38 | `docs/adpcm_kernels.md` 第 7 节 |
| 编码，第 1 轮做完优化后的估计 | 12–16 | 12–16 | 同上，第 8 节 |
| **合计，用实测的编码器** | **72** | **60** | 不合格 |
| **合计，用估计的编码器** | **38–42** | **34–38** | 合格（低于 50；最坏包时 41–45 / 36–40） |
| 合计 50 MHz 时，编码器可用的余量 | 23.8（最坏时 20.6） | 27.9（最坏时 25.5） | |

### 6. 逐位一致（PC 对 DK）
- **PC 上**：`kernels/test/run_host.sh` 在 -O0、-O2、-O3 下编译，并开 UBSan。8 项解码器测试的 CRC 三个优化级别一致，写入 `build/kernels/kqd_golden.h`。
- **码流 CRC**：16 阶来自 `tools/kernels_decprec.py`（`build/kdec/kdec_stream.c`）；12 阶来自 `bench_dec/host_ref.sh`（PC 上的 C 路径，写入 `build/kernels/kqd_stream12.h`）。
- **C 孪生**：每个内联汇编原语（SMLAL、SMLALD、SSAT、QADD、SMMULR 等）都有 C 孪生（`KQ_FORCE_C`）。第 1 轮的 31 项原语测试仍然有效；解码器测试在 C 路径和 ARM 路径上 CRC 相同。

| 变体 | 解码器测试 8 项 | 码流 q31 16 阶 | q31 12 阶 | q15 16 阶 | q15 12 阶 | 一次两点 = 一次一点 |
|---|---|---|---|---|---|---|
| arm_mram | 8/8 | fef46d9b，4/4 | ba1d12de，4/4 | ac0a49e7，4/4 | 6f04a9f2，4/4 | 1143 个子块，0 差 |
| arm_mram_sched | 8/8 | 4/4 | 4/4 | 4/4 | 4/4 | 0 差 |
| arm_mram_o3 | 8/8 | 4/4 | 4/4 | 4/4 | 4/4 | 0 差 |
| arm_tcm | 8/8 | 4/4 | 4/4 | 4/4 | 4/4 | 0 差 |
| arm_tcm_sched | 8/8 | 4/4 | 4/4 | 4/4 | 4/4 | 0 差 |
| c_mram | 8/8 | 4/4 | 4/4 | 4/4 | 4/4 | 0 差 |
| PC（x86，C 路径） | 8/8 | fef46d9b | ba1d12de | ac0a49e7 | 6f04a9f2 | 0 差 |

"4/4" 指 2 轮 × 2 遍，每次都与 PC 的 CRC 相同。v3 的报告状态为 PASS，bad = 0。

### 7. 要 Jim 定的事
1. **Q15 历史 + SMLALD 放弃，第 2 步的定点参考用 Q31 历史 + Q27 系数**（本节建议）。
2. **要不要冲 5 MHz/解码器。** 下面两项都会改变算法定义，必须在第 1 步参数确定之前定，并且编码器要同步：
   - (a) 每包只做 1 次 LSF→LPC（当前组），子块 0、1 在 LPC 域插值或直接沿用。估计 16 阶每包省 3–4k 周期，到约 13k，即 5.1 MHz。
   - (b) 12 阶。12 阶现在平均 5.52 MHz，加上 (a) 约 4.6 MHz。
3. **丢包参数（γ = 0.998，2.5 ms 后 10 ms 淡出）是暂代值**，要按听感定。外推的计算量（约 12k 周期/包）不影响最坏包。
4. **编码器优化**按第 1 轮第 8 节做到 12–16 MHz 以后，总预算合格。编码器等第 1 步定了再做（本次按要求没有动）。

### 8. 刷写记录（本节）
每次刷写前都运行 `tools/bench_dk.py check`，核对 J-Link 1051169105、PCA10175、FICR 0000EEA1 FC44B55F。只刷 app core：nrfutil 加 `--core application`，参数为 ERASE_RANGES_TOUCHED_BY_FIRMWARE 和 VERIFY_READ，然后复位。没有做 recover、erase-all，没有写 BICR/UICR，没有碰 secure domain，radio core 不启动。

| 版本 | hex md5 | elf md5 | 命令 | 核对 | 结果 |
|---|---|---|---|---|---|
| kq_dec_v1 | 9460399b886e2436d56de36eb6bff093 | 75c396b5730e2888aecdd8b81f821f60 | `python3 tools/bench_dk.py flash build/kdec_dk_flash/kq_dec_v1.hex` | OK | 刷写 OK。只打印出报告头，在 RAM0x 变体处停住（MPU 设为不可执行），作废 |
| kq_dec_v2 | bc7769f04df6bae6bfb5d7ae9143e68f | 94eaaad4ef7b6f2fa1e3f89be8cdd592 | `python3 tools/bench_dk.py flash build/kdec_dk_flash/kq_dec_v2.hex` | OK | PASS，bad = 0。发现开机后第一次解码偏慢 |
| kq_dec_v3 | 1baf181447d47d1573139c9a55d1b6ad | 87d46582df6f18de13b8a23c8d657a54 | `python3 tools/bench_dk.py flash build/kdec_dk_flash/kq_dec_v3.hex` | OK | PASS，bad = 0。码流解码跑 2 轮；**本节数据取自 v3**。之后只复位（`nrfutil device reset --serial-number 1051169105 --family nrf54h`）又跑了一次，结果相同 |

**DK 上最后留下的镜像是 kq_dec_v3。** RTT 记录：`build/kdec_dk_flash/rtt_v{1,2,3}.txt`、`rtt_v3_reset.txt`。

### 9. 文件与复现
- `kernels/kq_dec.h`、`kernels/kq_dec.c`：解码器核心（Q31 和 Q15 两条路径，ARM 和 C 共用一份源码）。
- `kernels/kq_dec_suite.c`：8 项测试。
- `kernels/test/kq_dec_test.c`、`kernels/test/kq_dec_c.c`：PC 单元测试，包括 LSF→LPC 与 double 的比较和丢包淡出检查。
- `kernels/test/run_host.sh`：已加入解码器测试。
- `kernels/test/kq_decprec.c`、`tools/kernels_decprec.py`：精度研究，并生成 DK 用的码流。
- `bench_dec/`：Zephyr 应用。`build_dk.sh` 构建，`host_ref.sh` 生成 PC 参考。
- `tools/kernels_dec_parse.py`：从 RTT 记录生成表格。

复现顺序：
1. `kernels/test/run_host.sh`
2. `python tools/kernels_decprec.py`（需要 numpy、scipy、soundfile）
3. `bench_dec/host_ref.sh`
4. `bench_dec/build_dk.sh`
5. 先 `tools/bench_dk.py check`，再 `flash`、`rtt`
6. `tools/kernels_dec_parse.py`
