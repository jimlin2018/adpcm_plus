# adpcm_plus

5 bit / 48 kHz ADPCM for the PodMic Air TX (LM20): 240 kbps, zero algorithmic delay, one packet per 2.5 ms
(120 samples), 5 bit in both directions. This repo holds the evaluation harness: the packet interface,
the metrics, the material-set generator, reference codecs and the reports. It holds no codec core.

- Stage 0 (offline baselines and diagnosis): [docs/adpcm_stage0.md](docs/adpcm_stage0.md)
- Stage 1 (algorithm changes) waits for the subsidiary's design, or for a decision on 2026-12-31.

## Layout

| Path | What | In git |
|---|---|---|
| `codec/codec_if.c` | packet interface `enc_packet(in[120], out[76])` / `dec_packet(in[76] or NULL, out[120])` with a 1 B header (bit 7 = reset flag, bit 0-6 = qsync), plus instrumentation (step-down max \|k\|, overload) | yes |
| `codec/lc3_ref.c` | liblc3 driver for the LC3plus reference baselines | yes |
| `tools/` | `build.sh`, Python ctypes wrapper (`wgcodecs.py`), metrics, material set, run scripts | yes |
| `docs/` | reports | yes |
| `third_party/adpcm_core/` | WGO2 ADPCM core (confidential) | **no**, local only |
| `third_party/liblc3/` | liblc3 (Apache-2.0) | no, fetched |
| `data/` | local corpora (VCTK, MUSAN PD music, RØDE recordings) | no |
| `out/` | builds, material, results, listening packs | no |

## Third-party pieces: where to get them and where to put them

### 1. WGO2 ADPCM core (confidential, local only)

- **Source:** RØDE repo `freedmanelectronics/dsp_wgo2`, commit `3fbbd51` ("Merge branch 'agc' into main"), directory `lib/Rode_Adpcm/`.
- **Status:** a third-party vendor's proprietary, confidential code. RØDE may use it. It must never be committed or pushed to any repo; `.gitignore` excludes `third_party/`.
- **Put these six files** in `third_party/adpcm_core/`: `adpcm_fp.c`, `adpcm_fp.h`, `il_fpmath_C_rode.c`, `il_fpmath_C_rode.h`, `il_fft_dsp_fp.c`, `il_fft_dsp_fp.h`.

```
git clone --depth 1 git@github.com:freedmanelectronics/dsp_wgo2.git out/dsp_wgo2   # read-only clone, outside git
git -C out/dsp_wgo2 log -1 --format=%h                                             # expect 3fbbd51
mkdir -p third_party/adpcm_core
cp out/dsp_wgo2/lib/Rode_Adpcm/{adpcm_fp,il_fpmath_C_rode,il_fft_dsp_fp}.[ch] third_party/adpcm_core/
```

- **How we use it:** the core is built unmodified with `-DTARGET_DSP=0` (PC simulation). The 5 bit mode is enabled in our wrapper (`codec_if.c`: init as 4 bit, then set `nbits = 5` and reset), because the core's `adpcm_init_tables` accepts 3 and 4 bit only. The 5 bit tables are already in the core.

### 2. liblc3 (reference codecs only)

- **Upstream:** https://github.com/google/liblc3, licence Apache-2.0, commit `48bbd3eacd36e99a57317a0a4867002e0b09e183` (2025-01-29, "Rename lc3 python package to lc3py, and bump version to 1.1.2").
- **Patches:** the NR training repo carries this commit plus a RØDE patch (an NR hook in the encoder), which is not needed here. The plain upstream commit gives bit-identical output for both reference configurations.
- **LTPF off:** `build.sh` makes a patched copy of `lc3.c` in `out/build/lc3src/` so that the encoder disables LTPF every frame.

```
git clone https://github.com/google/liblc3.git third_party/liblc3
git -C third_party/liblc3 checkout 48bbd3eacd36e99a57317a0a4867002e0b09e183
```

Reference configurations: LC3plus 128 kbps 2.5 ms with LTPF off (40 B per frame), and LC3plus HR 96 kbps 10 ms (120 B per frame, as in the WMP host model).

### 3. ViSQOL (optional metric)

- **Upstream:** https://github.com/google/visqol, licence Apache-2.0, commit `a1598b143e73441b19d7ca054f55cd8f920565bf`. Built with bazel 5.3.2 (via bazelisk) under `out/visqol/` (`bazel build //:visqol -c opt`); copy `bazel-bin/visqol` and `model/` into `out/visqol/bin/`.

### 4. Data (`data/`, only for `tools/make_set.py`)

Allowed sources only: RØDE own recordings, PD/CC0, generated signals, and VCTK. No DEMAND.

| Path | Source |
|---|---|
| `data/vctk/wav48_silence_trimmed/`, `data/vctk/txt/` | VCTK 0.92 (CC BY 4.0), https://datashare.ed.ac.uk/handle/10283/3443 |
| `data/music_pd/test.wav` | MUSAN `music/fma/music-fma-0118.wav` (Public Domain mark; MUSAN is 16 kHz) |
| `data/music_pd/train.wav` | MUSAN `music/fma/music-fma-0120.wav` (Public Domain mark) |
| `data/rode/OFFICE.wav` | RØDE own office recording (48 kHz) |
| `data/rode/office1.mp3` | RØDE own field recording office1 (evaluation only) |

## Build and run

Needs gcc, Python 3.10, numpy, scipy and soundfile. CPU only. Run everything with `nice -n 19`.

```
tools/build.sh                                   # out/build/libwgo2adpcm.so, lc3_ref, lc3_ref_noltpf
python3 tools/make_set.py out/stage0/material    # 48 kHz material, test / train split
python3 -I tools/run_stage0.py out/stage0/material out/stage0/run2
python3 -I tools/stage0_extra.py out/stage0/material out/stage0/extra1
python3 -I tools/summarize.py out/stage0/run2 out/stage0/extra1
# round 2 (diagnosis)
python3 -I tools/diag_boo.py out/stage0r2/boo                # sweep noise, per 2 ms, diagnostic variants
python3 -I tools/diag_squeal.py out/stage0r2/squeal          # sweep + loss / qsync-loss squeal search
python3 -I tools/visqol_scores.py out/stage0/run2            # needs out/visqol/bin (see docs)
python3 -I tools/make_pack.py out/stage0/run2 out/adpcm_stage0_r2_listen.zip
python3 -I tools/summarize_r2.py out/stage0r2/boo out/stage0r2/squeal out/stage0/run2
valgrind --tool=callgrind out/build/bench_main 4 <q31 int32 file>   # compute profile
```

Every script refuses to write into an output directory that already exists.

Rules: never commit `third_party/`, `out/`, `data/`, audio, zips, built libraries or keys. Push only after Jim says so.
