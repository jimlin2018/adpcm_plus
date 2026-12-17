# ADPCM 阶段 0（离线，2026-12-17）

## 结论

**纯离线、不丢包时，WGO2 原版 ADPCM（4 bit 和只放开 init 的 5 bit）在 17 段测试素材上都没有出现尖叫。** 只有在纯音素材上丢 1 个包时，出现了接近尖叫的窄带成分（2 / 20 个丢包位置）：输入是 3 kHz，输出出现 2.6 kHz 成分，持续 24–29 ms，电平 −18 dBFS。所以现场的尖叫很可能和丢包或编解码两端失步有关，而不是编码器本身不稳定。要确认还需要 Jim 提供尖叫片段。

1. **预测器确实会变得不稳定，但闭环把它掩盖了。** 在 tone_bursts（纯音突发）素材上，按 step-down 算出的新预测器 max|k| 达到 12.4（4 bit）和 1.39（5 bit），约 10 % 的采样时间里实际使用的插值预测器 |k| > 1。即使这样，无丢包输出照样跟得上输入（SNR 39 / 45 dB），因为 ADPCM 编码器在闭环里看到的是自己的重建信号。语音、音乐、哼唱、口哨这些素材上，max|k| ≤ 1.000（1.000 是复位时的默认预测器 1 − z⁻¹）。
2. **丢包后两端失步，恢复很慢。** 原版把丢掉的包解成 0，包头的 qsync 只能同步包络，预测器的状态无法恢复。按"误差降到 −40 dB 以下"计，恢复时间中位约 100–130 ms，p90 为 340–640 ms，最长 1.1–1.9 s；音乐素材单次丢包的恢复中位 0.7–0.9 s，最长 4.2 s。LC3plus 的恢复在 0–2.5 ms 内。接近满幅的信号丢一个包，误差峰值达到 ±2（满幅 × 2，即反相满幅爆音）。
3. **解码端的预测器更新一旦卡死，输出就会发散**（假设 A：解码端更新晚 300 个采样，start_sidechain 到 2 之后，每次更新都返回 −1，预测器停在 1 − z⁻¹）。结果是低频漂移，并被削波到满幅（语音 SNR 约 −17 dB）。这是低频轰鸣，不是窄带尖叫，但 WGO2 主循环是异步调用 update_predictor 的，固件里存在这条路径。
4. **5 bit 只放开 init 就能直接用。** 5 bit 的量化表本来就在参数表里。语音 segSNR 比 4 bit 高约 1.3 dB，齿音段的高频噪声低约 6 dB，尖叫和失步的表现与 4 bit 相同。码率 243 kbps（76 B / 2.5 ms，含 1 B 包头）。
5. **基线：** 两个 LC3plus 配置的 segSNR 和 SNR 都比 ADPCM 低，但这不能作为编解码器之间的结论：segSNR 只用来筛选参数，不同编解码器之间的比较以以后的 MUSHRA 盲听为准。两个 LC3plus 在齿音高频段的噪声比 ADPCM 高 10–18 dB（感知编码器的正常行为，听感要靠盲听判断）。
6. **ViSQOL 没装。** 需要用 bazel 源码编译，体积大，我没有装（见下方"需要 Jim 决定"）。

## 需要 Jim 提供 / 决定

| # | 事项 |
|---|---|
| 1 | **尖叫片段**（现场录到的原始输入，最好同时有 TX 输入和 RX 输出）。没有这些片段，无法确认尖叫是不是丢包 / 失步引起的。 |
| 2 | **PodMic 人声**（男女、近讲和远讲）和**笑声**：素材集里还缺。现在的人声用的是 VCTK，远讲用的是生成的房间脉冲响应（RIR）。 |
| 3 | **ViSQOL**：是否允许在 out/ 下用 bazel 编译 google/visqol（Apache-2.0，要下载 bazel 和依赖，约 1–2 GB）。如果不装，阶段 1 只用 segSNR、尖叫检测和 |k| 筛选参数。 |
| 4 | 阶段 1 方向（等子公司方案或 12-31 再定）：丢包后的处理方式（复位标志 + 定期复位、在包头带预测器状态，或者用 PLC 代替输出 0），以及给预测器加稳定性约束（|k| 截断或带宽扩展）。 |
| 5 | Voice Engine zip 里有使用期限条款（具体内容见汇报，不写进仓库）。需要 Jim 决定如何处理。 |

## 做了什么

- **代码（3a）：** 从 dsp_wgo2（HEAD 3fbbd51）只读 clone，把 lib/Rode_Adpcm/ 的 6 个文件拷到 third_party/adpcm_core/（已在 .gitignore 中，见 README）。用 `TARGET_DSP=0` 编成 out/build/libwgo2adpcm.so，用 Python ctypes 调用。第三方代码一个字节都没有改，也没有提交。
- **接口（3g）：** codec/codec_if.c 实现 `enc_packet(in[120], out[76])` / `dec_packet(in[76] 或 NULL, out[120])`。包头 1 B：bit7 = 复位标志（编码器复位后的第一包置 1），bit0–6 = qsync（每包都发）。数据按 LSB 优先打包：5 bit 为 75 B，4 bit 为 60 B。丢包（NULL）沿用原版行为：解出 0，包络冻结。预测器在每 288 个采样的边界处同步更新。编码端和解码端的预测器逐采样比对一致（enc_dec_k_equal = True）。
- **5 bit：** 用 4 bit 调用 `adpcm_init_tables`，然后把 nbits 改成 5 并复位，算法其余部分不动。
- **指标（3d）：** 见 tools/metrics.py，包括：
  - segSNR：20 ms 帧，每帧限幅在 [−10, 35] dB，只统计 ≥ −50 dBFS 的帧；
  - 齿音段噪声谱：10 ms 帧，4 kHz 以上能量占 50 % 以上；
  - 尖叫检测：输出比输入高 10 dB 以上，是窄带峰（比 ±16 bin 的中位数高 10 dB 以上），高于 −70 dBFS，并持续超过 20 ms。用注入的正弦验证过：12.5 / 18 ms 的不报，25 / 40 / 100 ms 的都报；
  - max|k|：对每次新算出的预测器和逐采样实际使用的插值预测器，用 step-down 求反射系数。
- **丢包（3e）：** 随机丢包率 0.1 / 0.5 / 1 %，其中约一半丢包是连丢 2–4 包；全部测试素材拼接起来跑，3 个种子。恢复时间 = 与不丢包的解码结果相比，误差（2.5 ms 窗）低于 −40 dB 并保持 10 ms 所需的时间。表中"未恢复*"包含下一次丢包先到、来不及恢复的情况，1 % 丢包率时大多属于这一类。LC3plus 用 liblc3 自带的 PLC（`decode(NULL)`）。
- **基线（3f）：**
  - LC3plus 用liblc3（google/liblc3 @ 48bbd3e，Apache-2.0，放在 third_party/liblc3/，见 README）。codec/lc3_ref.c 是驱动程序；"LTPF 关"是在构建目录里给 lc3.c 打补丁，让编码器每帧都关闭 LTPF（如果不关，128k / 2.5 ms 下 LTPF 是可以激活的）。
  - HR 96k 10 ms = 每帧 120 B，与 WMP 的 render_mclt 默认配置相同。
- **素材（3c）：** 由 tools/make_set.py 生成，48 kHz，测试集和训练集分开（训练集用另外 4 个 VCTK 说话人和另一组随机种子）。来源只有 VCTK、生成信号、MUSAN 中标为 PD 的文件和 RØDE 自己的录音，不含 DEMAND。

### 测试素材

| 素材 | 秒 | 来源 | 许可 |
|---|---|---|---|
| voice_f_close | 8.0 | VCTK p225 mic1 | VCTK CC BY 4.0 |
| voice_f_far | 8.0 | VCTK p228 mic1 * generated RIR (RT60 0.5 s) | VCTK CC BY 4.0 + generated |
| voice_m_close | 8.0 | VCTK p226 mic1 | VCTK CC BY 4.0 |
| voice_m_far | 8.0 | VCTK p232 mic1 * generated RIR (RT60 0.5 s) | VCTK CC BY 4.0 + generated |
| sibilant | 10.0 | VCTK sibilant-rich sentences | VCTK CC BY 4.0 |
| plosive | 10.0 | VCTK plosive-rich sentences | VCTK CC BY 4.0 |
| hum | 6.0 | generated (glottal source, nasal formants) | generated |
| whistle | 6.0 | generated (sine 1-2.8 kHz, vibrato, breath) | generated |
| long_vowel | 7.5 | generated (formant vowels a/i/u 2.5 s each) | generated |
| quiet_room | 6.0 | generated pink noise -70 dBFS RMS | generated |
| music_band | 8.0 | generated band (tools/train/live_data.band) | generated |
| music_pd | 8.0 | corpora/x/musan/musan/music/fma/music-fma-0118.wav | MUSAN PD |
| sweep | 8.0 | generated log sweep 20 Hz-20 kHz -6 dBFS | generated |
| near_fullscale | 9.0 | generated sweep -0.3 dBFS + VCTK speech peak -0.1 dBFS + 1 kHz -0.1 dBFS | generated + VCTK |
| tone_bursts | 6.0 | generated 300/1k/3k/7k/12k Hz bursts -12 dBFS | generated |
| office1 | 20.0 | data/field_2026-12/office1.mp3 ch0 0-20 s (mp3-coded) | RODE own (eval only) |
| office_rode | 15.0 | data/in/OFFICE.wav 0-15 s | RODE own |

music_pd 的源文件是 16 kHz，8 kHz 以上没有内容。office1 是 mp3 编码过的现场录音，只用于评估。

## 试听文件（不进 git）

| 路径 | 内容 |
|---|---|
| out/stage0/material/test/ | 原始输入 |
| out/stage0/run2/wav/&lt;基线&gt;/ | 4 个基线、17 段素材的无丢包解码 |
| out/stage0/run2/loss/&lt;基线&gt;/all_clips_loss1pct.wav | 全部素材拼接，1 % 丢包（种子 1）；输入为 loss/all_clips_input.wav |
| out/stage0/extra1/A_late_update_{4,5}bit/ | 假设 A：解码端更新卡死 |
| out/stage0/extra1/B_tone_bursts_4bit_loss_*.wav | 假设 B：单个丢包后出现窄带成分的两个例子（约 2.44 s 和 2.71 s） |

## 复现

```
tools/build.sh                       # 需要 third_party/adpcm_core/ 和 third_party/liblc3/（gitignore）
python3 tools/make_set.py out/stage0/material
python3 -I tools/run_stage0.py out/stage0/material out/stage0/run2
python3 -I tools/stage0_extra.py out/stage0/material out/stage0/extra1
python3 -I tools/summarize.py out/stage0/run2 out/stage0/extra1
```

脚本发现输出目录已存在时会拒绝运行。run1（material v1）因为 sibilant 和 plosive 选到了同一组句子，已作废；run2 用的是修正后的素材（现在由 make_set.py 生成到 out/stage0/material，与 run2 用的素材逐采样一致）。

## 还没做

- ViSQOL（等 Jim 决定）。
- PodMic 人声、笑声、尖叫片段（等 Jim 提供）。
- 固件特有的路径没有模拟：WGO2 解码端按 enc_index 每 288 个采样才收一次 qsync，而且 qsync 可能丢（0xFFFF 时用本地值）；左右声道各有一个解码器。
- 训练集只生成了，还没有用到（阶段 1 调参时用）。
- 逐采样计算开销没有测：阶段 0 只做离线测试，不上板。

## 详细结果

### 无丢包：每段 segSNR / SNR (dB)

| 素材 | WGO2 4 bit | WGO2 5 bit | LC3plus 128k 2.5 ms | LC3plus HR 96k 10 ms |
|---|---|---|---|---|
| hum | 35.0 / 44.1 | 35.0 / 45.9 | 35.0 / 52.1 | 35.0 / 51.3 |
| long_vowel | 34.9 / 39.5 | 35.0 / 43.3 | 32.7 / 33.6 | 31.4 / 32.0 |
| music_band | 26.5 / 25.8 | 32.0 / 32.0 | 18.1 / 17.1 | 17.6 / 16.7 |
| music_pd | 34.9 / 38.7 | 34.9 / 42.0 | 34.5 / 36.2 | 34.7 / 36.9 |
| near_fullscale | 33.9 / 44.6 | 34.4 / 45.4 | 32.5 / 36.3 | 32.7 / 45.0 |
| office1 | 34.4 / 38.1 | 34.7 / 40.4 | 33.3 / 31.9 | 33.4 / 33.1 |
| office_rode | 31.0 / 36.6 | 33.5 / 42.4 | 24.7 / 26.8 | 25.2 / 27.8 |
| plosive | 32.9 / 36.9 | 33.8 / 39.4 | 29.7 / 32.7 | 30.4 / 32.3 |
| quiet_room | — / 21.6 | — / 27.7 | — / 11.7 | — / 11.0 |
| sibilant | 31.4 / 34.8 | 33.3 / 40.3 | 27.1 / 25.4 | 27.8 / 25.7 |
| sweep | 35.0 / 52.1 | 35.0 / 58.5 | 34.8 / 30.1 | 35.0 / 58.5 |
| tone_bursts | 34.8 / 39.3 | 34.9 / 45.1 | 35.0 / 67.0 | 35.0 / 81.2 |
| voice_f_close | 30.8 / 34.9 | 32.8 / 39.9 | 27.1 / 24.7 | 27.3 / 25.0 |
| voice_f_far | 34.2 / 40.8 | 34.8 / 46.0 | 32.1 / 32.9 | 31.8 / 32.4 |
| voice_m_close | 31.9 / 37.8 | 33.8 / 42.6 | 27.2 / 29.6 | 27.4 / 29.7 |
| voice_m_far | 34.1 / 41.6 | 34.9 / 47.8 | 31.5 / 33.3 | 31.2 / 33.2 |
| whistle | 34.9 / 42.7 | 34.9 / 44.2 | 35.0 / 40.4 | 35.0 / 45.3 |

### 汇总

| 基线 | 码率 kbps | 帧/包 | 编解码延时 (帧缓冲 + 算法) | 语音 segSNR 均值 | 全部 SNR 中位 | 尖叫事件 (无丢包) |
|---|---|---|---|---|---|---|
| WGO2 4 bit | 195 | 2.5 ms | 0 + 2.5 ms 打包 = 2.5 ms | 32.6 | 38.7 | 0 |
| WGO2 5 bit | 243 | 2.5 ms | 0 + 2.5 ms 打包 = 2.5 ms | 33.9 | 42.6 | 0 |
| LC3plus 128k 2.5 ms | 128 | 2.5 ms | 2.5 ms 帧 + 2.5 ms (liblc3 实测 120 smp) = 5 ms | 29.1 | 32.7 | 0 |
| LC3plus HR 96k 10 ms | 96 | 10 ms | 10 ms 帧 + 2.5 ms (实测 120 smp) = 12.5 ms | 29.3 | 32.4 | 0 |

### 齿音段噪声 / 信号 (dB，sibilant 素材)

| 基线 | 4-8k | 8-12k | 12-16k | 16-20k |
|---|---|---|---|---|
| WGO2 4 bit | -25.2 | -25.3 | -20.7 | -15.5 |
| WGO2 5 bit | -31.3 | -31.7 | -27.4 | -22.0 |
| LC3plus 128k 2.5 ms | -14.7 | -11.7 | -7.9 | -3.9 |
| LC3plus HR 96k 10 ms | -14.1 | -11.9 | -8.2 | -5.0 |

### WGO2 预测器 max|k| (step-down) 与量化器过载

| 素材 | 4 bit 更新 max|k| | 4 bit 插值 >1 占比 | 4 bit 过载 % | 5 bit 更新 max|k| | 5 bit 插值 >1 占比 | 5 bit 过载 % |
|---|---|---|---|---|---|---|
| hum | 0.994 | 0.00 % | 0.56 | 0.994 | 0.00 % | 0.49 |
| long_vowel | 0.995 | 0.00 % | 0.55 | 0.995 | 0.00 % | 0.47 |
| music_band | 0.993 | 0.00 % | 0.30 | 0.994 | 0.00 % | 0.19 |
| music_pd | 0.993 | 0.00 % | 0.44 | 0.993 | 0.00 % | 0.23 |
| near_fullscale | 0.995 | 0.01 % | 0.27 | 0.995 | 0.00 % | 0.12 |
| office1 | 1.000 | 0.00 % | 0.43 | 1.000 | 0.00 % | 0.23 |
| office_rode | 0.994 | 0.00 % | 0.33 | 0.994 | 0.00 % | 0.17 |
| plosive | 1.000 | 0.00 % | 0.43 | 1.000 | 0.00 % | 0.25 |
| quiet_room | 0.921 | 0.00 % | 0.51 | 0.920 | 0.00 % | 0.23 |
| sibilant | 1.000 | 0.00 % | 0.43 | 1.000 | 0.00 % | 0.25 |
| sweep | 0.995 | 0.00 % | 0.21 | 0.995 | 0.00 % | 0.01 |
| tone_bursts | 12.383 | 10.05 % | 0.17 | 1.387 | 10.12 % | 0.04 |
| voice_f_close | 1.000 | 0.00 % | 0.43 | 1.000 | 0.00 % | 0.25 |
| voice_f_far | 0.994 | 0.00 % | 0.43 | 0.994 | 0.00 % | 0.22 |
| voice_m_close | 1.000 | 0.00 % | 0.43 | 1.000 | 0.00 % | 0.24 |
| voice_m_far | 0.994 | 0.00 % | 0.43 | 0.994 | 0.00 % | 0.21 |
| whistle | 1.000 | 0.27 % | 0.30 | 1.000 | 0.04 % | 0.12 |

### 丢包恢复 (全部测试素材拼接，3 个种子；恢复 = 与无丢包解码相比误差 < −40 dB 并保持 10 ms)

| 基线 | 丢包率 | 事件数 | 未恢复* | 中位 ms | p90 ms | 最大 ms | 尖叫事件 |
|---|---|---|---|---|---|---|---|
| WGO2 4 bit | 0.1 % | 123 | 16 | 125.0 | 533.0 | 1365.0 | 0 |
| WGO2 4 bit | 0.5 % | 638 | 193 | 122.5 | 376.0 | 1910.0 | 0 |
| WGO2 4 bit | 1.0 % | 1246 | 543 | 102.5 | 342.5 | 1117.5 | 0 |
| WGO2 5 bit | 0.1 % | 123 | 15 | 132.5 | 639.7 | 1315.0 | 0 |
| WGO2 5 bit | 0.5 % | 638 | 182 | 115.0 | 383.8 | 1705.0 | 0 |
| WGO2 5 bit | 1.0 % | 1246 | 536 | 102.5 | 342.8 | 1120.0 | 0 |
| LC3plus 128k 2.5 ms | 0.1 % | 123 | 0 | 0.0 | 0.0 | 0.0 | 0 |
| LC3plus 128k 2.5 ms | 0.5 % | 638 | 10 | 0.0 | 0.0 | 0.0 | 0 |
| LC3plus 128k 2.5 ms | 1.0 % | 1246 | 39 | 0.0 | 0.0 | 0.0 | 0 |
| LC3plus HR 96k 10 ms | 0.1 % | 26 | 0 | 2.5 | 2.5 | 2.5 | 0 |
| LC3plus HR 96k 10 ms | 0.5 % | 157 | 0 | 2.5 | 2.5 | 2.5 | 1 |
| LC3plus HR 96k 10 ms | 1.0 % | 317 | 5 | 2.5 | 2.5 | 2.5 | 0 |

### 假设 A：解码端预测器更新晚 > 288 采样 (更新卡死)

| 素材/位数 | SNR dB | 输出峰值 | 尖叫事件 |
|---|---|---|---|
| voice_f_close/4bit | -17.4 | 1.000 | 0 |
| voice_f_close/5bit | -17.9 | 1.000 | 0 |
| voice_m_close/4bit | -16.6 | 1.000 | 0 |
| voice_m_close/5bit | -16.9 | 1.000 | 0 |
| sibilant/4bit | -16.8 | 1.000 | 0 |
| sibilant/5bit | -16.8 | 1.000 | 0 |
| whistle/4bit | -2.8 | 0.322 | 0 |
| whistle/5bit | -2.2 | 0.302 | 0 |
| tone_bursts/4bit | -11.6 | 1.000 | 0 |
| tone_bursts/5bit | -2.4 | 0.348 | 0 |
| music_band/4bit | -13.5 | 1.000 | 0 |
| music_band/5bit | -13.5 | 1.000 | 0 |
| near_fullscale/4bit | -1.2 | 1.000 | 0 |
| near_fullscale/5bit | -0.8 | 1.000 | 0 |
| office1/4bit | -17.9 | 1.000 | 0 |
| office1/5bit | -17.4 | 1.000 | 0 |

### 假设 B：单个丢包 (每段 20 个位置)

| 素材/位数 | 丢包后误差峰值 (输入峰值) | 恢复中位 ms | 恢复最大 ms | 5 s 内未恢复 | 尖叫事件 |
|---|---|---|---|---|---|
| voice_f_close/4bit | 0.268 (0.615) | 130.0 | 460.0 | 0 | 0 |
| voice_f_close/5bit | 0.271 (0.615) | 128.8 | 397.5 | 0 | 0 |
| voice_m_close/4bit | 0.169 (0.836) | 188.8 | 615.0 | 0 | 0 |
| voice_m_close/5bit | 0.171 (0.836) | 161.2 | 585.0 | 0 | 0 |
| sibilant/4bit | 0.215 (0.638) | 91.2 | 465.0 | 0 | 0 |
| sibilant/5bit | 0.216 (0.638) | 132.5 | 370.0 | 0 | 0 |
| whistle/4bit | 0.360 (0.166) | 42.5 | 137.5 | 0 | 0 |
| whistle/5bit | 0.249 (0.166) | 31.2 | 227.5 | 0 | 0 |
| tone_bursts/4bit | 0.541 (0.251) | 56.2 | 552.5 | 0 | 2 |
| tone_bursts/5bit | 0.299 (0.251) | 23.8 | 552.5 | 0 | 2 |
| music_band/4bit | 0.222 (0.623) | 900.0 | 3215.0 | 0 | 0 |
| music_band/5bit | 0.223 (0.623) | 681.2 | 4217.5 | 2 | 0 |
| near_fullscale/4bit | 1.987 (0.989) | 103.8 | 402.5 | 0 | 0 |
| near_fullscale/5bit | 1.986 (0.989) | 125.0 | 310.0 | 0 | 0 |
| office1/4bit | 0.458 (0.678) | 128.8 | 507.5 | 0 | 0 |
| office1/5bit | 0.457 (0.678) | 120.0 | 567.5 | 0 | 0 |
