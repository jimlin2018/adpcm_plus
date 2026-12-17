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
