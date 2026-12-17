#!/usr/bin/env python3
"""ADPCM on-board benchmark: test vectors + PC reference + host run.

Outputs (all in build/bench_gen/, gitignored):
  codec_if.c          snapshot of codec/codec_if.c at --commit (default HEAD), used by host AND target
  input.i16           test input, 48 kHz mono int16 (target feeds x << 16 as Q31, same as the PC)
  bits4.bin bits5.bin dec4.i32 dec5.i32   PC reference (bench/host/bench_ref.c)
  bench_vectors.c/.h  const arrays for the Zephyr image: input, bitstreams, per-packet CRC32 of decoded output
  host_ref.json       sizes, hashes, SNR per segment
  host_bench.txt      BENCH lines of the PC run of bench_run.c (must be PASS; x86 TSC timing)

Vectors (1.5 s = 600 packets of 120 samples):
  voice  0.75 s  most active 0.75 s of out/stage0/material/test/voice_f_close.wav (synthetic voice-like if missing)
  sweep  0.50 s  log sweep 50 Hz -> 20 kHz, -6 dBFS
  burst  0.25 s  2 kHz tone bursts, 20 ms on / 30 ms off, -1 dBFS, hard onsets

The confidential core is compiled from third_party/adpcm_core/ in place (never copied).
Run with a Python that has numpy (+ soundfile for the voice file), e.g. /home/jim/nr_training/.venv/bin/python.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
import zlib
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "third_party/adpcm_core"
FS = 48000
PKT = 120
SEGS = [("voice", 0.75), ("sweep", 0.50), ("burst", 0.25)]


def sh(cmd, **kw):
    return subprocess.run(cmd, check=True, timeout=600, **kw)


def voice(n: int) -> tuple[np.ndarray, str]:
    wav = ROOT / "out/stage0/material/test/voice_f_close.wav"
    try:
        import soundfile as sf
        x, fs = sf.read(str(wav), dtype="float64", always_2d=True)
        assert fs == FS
        x = x[:, 0]
        # most active window (RMS over n samples, 10 ms steps)
        c = np.concatenate([[0.0], np.cumsum(x * x)])
        starts = np.arange(0, len(x) - n, 480)
        e = c[starts + n] - c[starts]
        s = int(starts[int(np.argmax(e))])
        y = x[s:s + n]
        return y / (np.max(np.abs(y)) + 1e-12) * 10 ** (-3 / 20), f"{wav.name} @ {s / FS:.2f} s"
    except Exception as exc:  # synthetic voice-like: glottal pulses through 3 formant resonators, syllable envelope
        t = np.arange(n) / FS
        f0 = 140 + 30 * np.sin(2 * np.pi * 3 * t)
        ph = np.cumsum(f0 / FS)
        src = (np.diff(np.floor(ph), prepend=0) > 0).astype(float)
        y = src.copy()
        for fc, bw in ((700, 80), (1200, 100), (2600, 150)):
            r = np.exp(-np.pi * bw / FS)
            a1, a2 = -2 * r * np.cos(2 * np.pi * fc / FS), r * r
            o = np.zeros(n)
            for i in range(n):
                o[i] = y[i] - a1 * (o[i - 1] if i else 0) - a2 * (o[i - 2] if i > 1 else 0)
            y = o
        y *= 0.5 + 0.5 * np.sin(2 * np.pi * 4 * t) ** 2
        y += 0.01 * np.random.default_rng(1).standard_normal(n)
        return y / np.max(np.abs(y)) * 10 ** (-3 / 20), f"synthetic ({exc.__class__.__name__})"


def make_input() -> tuple[np.ndarray, list, str]:
    parts, starts, k = [], [], 0
    src = ""
    for name, secs in SEGS:
        n = int(round(secs * FS))
        assert n % PKT == 0
        t = np.arange(n) / FS
        if name == "voice":
            y, src = voice(n)
        elif name == "sweep":
            f0, f1 = 50.0, 20000.0
            ph = 2 * np.pi * f0 * secs / np.log(f1 / f0) * (np.exp(t / secs * np.log(f1 / f0)) - 1)
            y = 10 ** (-6 / 20) * np.sin(ph)
        else:
            on = (np.mod(t, 0.05) < 0.02).astype(float)
            y = 10 ** (-1 / 20) * np.sin(2 * np.pi * 2000 * t) * on
        parts.append(y)
        starts.append(k // PKT)
        k += n
    x = np.concatenate(parts)
    return np.clip(np.round(x * 32767), -32768, 32767).astype("<i2"), starts, src


def carr(name: str, ctype: str, vals, per_line: int, fmt) -> str:
    out = [f"const {ctype} {name}[{len(vals)}] = {{"]
    for i in range(0, len(vals), per_line):
        out.append("    " + ", ".join(fmt(v) for v in vals[i:i + per_line]) + ",")
    out.append("};\n")
    return "\n".join(out)


def snr(ref: np.ndarray, y: np.ndarray) -> float:
    e = np.sum((ref - y) ** 2)
    return float(10 * np.log10(np.sum(ref ** 2) / e)) if e > 0 else 999.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--commit", default="HEAD", help="commit to take codec/codec_if.c from")
    ap.add_argument("--out", default=str(ROOT / "build/bench_gen"))
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)

    for f in ("adpcm_fp.c", "il_fpmath_C_rode.c", "il_fft_dsp_fp.c"):
        if not (CORE / f).is_file():
            sys.exit(f"missing {CORE / f} (see README)")
    if subprocess.run(["git", "-C", str(ROOT), "check-ignore", "-q", "third_party/adpcm_core/adpcm_fp.c"]).returncode:
        sys.exit("third_party/adpcm_core is not gitignored: refusing")
    if subprocess.run(["git", "-C", str(ROOT), "check-ignore", "-q", str(out.relative_to(ROOT)) + "/x"]).returncode:
        sys.exit(f"{out} is not gitignored: refusing")

    # codec_if.c snapshot (our code), identical for host and target
    src = sh(["git", "-C", str(ROOT), "show", f"{a.commit}:codec/codec_if.c"], capture_output=True).stdout
    blob = sh(["git", "-C", str(ROOT), "rev-parse", f"{a.commit}:codec/codec_if.c"], capture_output=True,
              text=True).stdout.strip()
    (out / "codec_if.c").write_bytes(src)

    x, seg_start, vsrc = make_input()
    npkt = len(x) // PKT
    x.tofile(out / "input.i16")

    cf = ["-O2", "-std=gnu99", "-w", "-DTARGET_DSP=0", f"-I{CORE}"]
    core = [str(CORE / f) for f in ("adpcm_fp.c", "il_fpmath_C_rode.c", "il_fft_dsp_fp.c")]
    ref = out / "bench_ref"
    sh(["nice", "-n", "19", "gcc", *cf, "-o", str(ref), str(ROOT / "bench/host/bench_ref.c"),
        str(out / "codec_if.c"), *core, "-lm"])
    sh([str(ref), str(out / "input.i16"), str(out)])

    bits = {b: (out / f"bits{b}.bin").read_bytes() for b in (4, 5)}
    dec = {b: np.fromfile(out / f"dec{b}.i32", "<i4") for b in (4, 5)}
    nbytes = {b: 1 + (PKT * b + 7) // 8 for b in (4, 5)}
    crc = {b: [zlib.crc32(dec[b][k * PKT:(k + 1) * PKT].astype("<i4").tobytes()) for k in range(npkt)]
           for b in (4, 5)}
    h = hashlib.sha256(x.tobytes() + bits[4] + bits[5] + blob.encode()).hexdigest()[:12]

    hdr = f"""/* generated by tools/bench_gen.py, do not edit (gitignored) */
#ifndef BENCH_VECTORS_H
#define BENCH_VECTORS_H
#include <stdint.h>
#define BV_NPKT {npkt}
#define BV_NSEG {len(SEGS)}
#define BV_BYTES4 {nbytes[4]}
#define BV_BYTES5 {nbytes[5]}
#define BV_CODEC_BLOB "{blob[:12]}"
#define BV_GEN_ID "{h}"
extern const int16_t bv_input[BV_NPKT * 120];
extern const uint8_t bv_bits4[BV_NPKT * BV_BYTES4];
extern const uint8_t bv_bits5[BV_NPKT * BV_BYTES5];
extern const uint32_t bv_crc4[BV_NPKT];
extern const uint32_t bv_crc5[BV_NPKT];
extern const char *const bv_seg_name[BV_NSEG];
extern const int bv_seg_start[BV_NSEG];
#endif
"""
    (out / "bench_vectors.h").write_text(hdr)
    body = ['/* generated by tools/bench_gen.py, do not edit (gitignored) */', '#include "bench_vectors.h"', ""]
    body.append("const char *const bv_seg_name[BV_NSEG] = {" + ", ".join(f'"{n}"' for n, _ in SEGS) + "};")
    body.append("const int bv_seg_start[BV_NSEG] = {" + ", ".join(map(str, seg_start)) + "};\n")
    body.append(carr("bv_input", "int16_t", x.tolist(), 16, str))
    for b in (4, 5):
        body.append(carr(f"bv_bits{b}", "uint8_t", list(bits[b]), 24, lambda v: f"0x{v:02x}"))
        body.append(carr(f"bv_crc{b}", "uint32_t", crc[b], 8, lambda v: f"0x{v:08x}u"))
    (out / "bench_vectors.c").write_text("\n".join(body))

    # quality numbers (reference only; the benchmark is about cycles and bit-exactness)
    xf = x.astype(np.float64) / 32768.0
    info = {"codec_if_commit": a.commit, "codec_if_blob": blob, "gen_id": h, "npkt": npkt, "packet": PKT,
            "voice_source": vsrc, "segments": [], "bitstream_sha256": {}, "decoded_sha256": {}}
    for b in (4, 5):
        info["bitstream_sha256"][b] = hashlib.sha256(bits[b]).hexdigest()
        info["decoded_sha256"][b] = hashlib.sha256(dec[b].tobytes()).hexdigest()
    for i, (name, secs) in enumerate(SEGS):
        s0 = seg_start[i] * PKT
        s1 = s0 + int(round(secs * FS))
        row = {"name": name, "first_pkt": seg_start[i], "secs": secs}
        for b in (4, 5):
            row[f"snr{b}_db"] = round(snr(xf[s0:s1], dec[b][s0:s1] / 2147483648.0), 2)
        info["segments"].append(row)

    # host run of bench_run.c with the embedded vectors (PASS required) + x86 timing
    hb = out / "bench_host"
    sh(["nice", "-n", "19", "gcc", *cf, f"-I{out}", f"-I{ROOT / 'bench/src'}", "-Wl,--wrap=adpcm_update_predictor",
        "-o", str(hb), str(ROOT / "bench/host/bench_host.c"), str(ROOT / "bench/src/bench_run.c"),
        str(ROOT / "bench/src/bench_wrap.c"),
        str(out / "bench_vectors.c"), str(out / "codec_if.c"), *core, "-lm"])
    tsc = tsc_rate()
    r = subprocess.run(["taskset", "-c", "2", str(hb)], capture_output=True, text=True, timeout=600)
    (out / "host_bench.txt").write_text(r.stdout)
    info["host_bench_rc"] = r.returncode
    info["host_tsc_hz"] = tsc
    (out / "host_ref.json").write_text(json.dumps(info, indent=1))
    print(json.dumps({k: info[k] for k in ("codec_if_blob", "gen_id", "npkt", "voice_source", "segments",
                                           "host_bench_rc", "host_tsc_hz")}, indent=1))
    print(r.stdout.splitlines()[-1] if r.stdout else r.stderr)
    return 0 if r.returncode == 0 else 1


def tsc_rate() -> float:
    """TSC ticks per second, measured against perf_counter over 0.5 s."""
    code = r"""
#include <x86intrin.h>
#include <stdio.h>
#include <time.h>
int main(void){struct timespec a,b;clock_gettime(CLOCK_MONOTONIC,&a);unsigned long long t0=__rdtsc();
do{clock_gettime(CLOCK_MONOTONIC,&b);}while((b.tv_sec-a.tv_sec)*1e9+(b.tv_nsec-a.tv_nsec)<5e8);
unsigned long long t1=__rdtsc();printf("%f\n",(t1-t0)/((b.tv_sec-a.tv_sec)+(b.tv_nsec-a.tv_nsec)*1e-9));return 0;}
"""
    d = ROOT / "build/bench_gen"
    (d / "tsc.c").write_text(code)
    sh(["gcc", "-O2", "-o", str(d / "tsc"), str(d / "tsc.c")])
    return float(sh([str(d / "tsc")], capture_output=True, text=True).stdout)


if __name__ == "__main__":
    sys.exit(main())
