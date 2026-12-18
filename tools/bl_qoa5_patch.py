#!/usr/bin/env python3
"""Make QOA-5bit: a patched copy of the QOA reference header (third_party/qoa/qoa.h, never edited in place).
  python3 -I tools/bl_qoa5_patch.py SRC_QOA_H DST_QOA5_H
Run by tools/bl_build.sh (dst = out/build/bl/qoa5.h, gitignored). Every replacement must match exactly once.

QOA-5bit (not bitstream compatible with QOA; quality experiment only):
- slices stay 20 samples with one 4-bit scale factor (same scalefactor_tab, round(pow(s + 1, 2.75)));
- residual 5 bit = sign + 16 magnitudes; slice = 4 + 20 x 5 = 104 bit = 13 B (unsigned __int128 accumulator);
- the scaled residual v = qoa_div(r, sf) (rounds away from zero, as QOA) is clamped to -16..16 instead of -8..8;
- dequant magnitudes (x sf), extending QOA's 0.75 / 2.5 / 4.5 / 7 pattern (bin centres of |v|) to one bin per |v|:
      |v| = 1 -> 0.75 (bin (0, 1.5), as QOA),  |v| = k -> k for k = 2..15,  |v| = 16 (clamped) -> 16
  i.e. a uniform step of 1 sf over +-16 sf (QOA: step ~2 sf over +-8 sf), so for a given scale factor the step
  is about half of QOA's and the range doubles; the per-slice brute-force scale factor search is unchanged;
- index order as QOA: even = positive, odd = negative magnitude; v = 0 maps to index 0 (+0.75), as QOA;
- dequant_tab[s][q] = round_ties_away_from_zero(scalefactor_tab[s] * dqt[q]).
"""
from __future__ import annotations

import math
import re
import sys
from pathlib import Path

SF = [round((s + 1) ** 2.75) for s in range(16)]
MAG = [0.75] + [float(k) for k in range(2, 16)] + [16.0]


def rta(v: float) -> int:
    return int(math.copysign(math.floor(abs(v) + 0.5), v))


def tables() -> tuple[str, str]:
    q = []
    for v in range(-16, 17):
        if v == 0:
            q.append(0)
            continue
        k = 0 if abs(v) == 1 else abs(v) - 1
        q.append(2 * k + (1 if v < 0 else 0))
    quant = "static const int qoa_quant_tab[33] = {\n\t" + ", ".join(map(str, q)) + "\n};"
    dqt = []
    for m in MAG:
        dqt += [m, -m]
    rows = ["\t{" + ", ".join(str(rta(s * d)) for d in dqt) + "}," for s in SF]
    deq = "static const int qoa_dequant_tab[16][32] = {\n" + "\n".join(rows) + "\n};"
    return quant, deq


def main() -> int:
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    t = src.read_text()
    assert SF == [1, 7, 21, 45, 84, 138, 211, 304, 421, 562, 731, 928, 1157, 1419, 1715, 2048]
    quant, deq = tables()

    def sub(old: str, new: str, count: int = 1):
        nonlocal t
        k = t.count(old)
        if k != count:
            raise SystemExit(f"patch: expected {count} x {old!r}, found {k}")
        t = t.replace(old, new)

    def resub(pat: str, new: str):
        nonlocal t
        t2, k = re.subn(pat, lambda _m: new, t, flags=re.S)
        if k != 1:
            raise SystemExit(f"patch: regex {pat!r} matched {k} times")
        t = t2

    sub("#define QOA_FRAME_SIZE(channels, slices) \\\n\t(8 + QOA_LMS_LEN * 4 * channels + 8 * slices * channels)",
        "/* QOA-5bit patch: 13-byte slices (4 bit sf + 20 x 5 bit) */\n#define QOA_SLICE_BYTES 13\n"
        "typedef unsigned __int128 qoa_slice_acc_t;\n"
        "#define QOA_FRAME_SIZE(channels, slices) \\\n\t(8 + QOA_LMS_LEN * 4 * channels + QOA_SLICE_BYTES * slices * channels)")
    resub(r"static const int qoa_quant_tab\[17\] = \{.*?\};", quant)
    resub(r"static const int qoa_dequant_tab\[16\]\[8\] = \{.*?\};", deq)
    # encoder
    sub("qoa_uint64_t best_slice = 0;", "qoa_slice_acc_t best_slice = 0;")
    sub("qoa_uint64_t slice = scalefactor;", "qoa_slice_acc_t slice = scalefactor;")
    sub("int clamped = qoa_clamp(scaled, -8, 8);", "int clamped = qoa_clamp(scaled, -16, 16);")
    sub("int quantized = qoa_quant_tab[clamped + 8];", "int quantized = qoa_quant_tab[clamped + 16];")
    sub("slice = (slice << 3) | quantized;", "slice = (slice << 5) | quantized;")
    sub("best_slice <<= (QOA_SLICE_LEN - slice_len) * 3;", "best_slice <<= (QOA_SLICE_LEN - slice_len) * 5;")
    sub("qoa_write_u64(best_slice, bytes, &p);",
        "for (int b = QOA_SLICE_BYTES - 1; b >= 0; b--) { bytes[p++] = (unsigned char)(best_slice >> (8 * b)); }")
    sub("num_slices * 8 * qoa->channels;", "num_slices * QOA_SLICE_BYTES * qoa->channels;")
    sub("unsigned int max_total_slices = data_size / 8;", "unsigned int max_total_slices = data_size / QOA_SLICE_BYTES;")
    # decoder (slice left-aligned in 128 bit)
    sub("qoa_uint64_t slice = qoa_read_u64(bytes, &p);",
        "qoa_slice_acc_t slice = 0;\n\t\t\tfor (int b = 0; b < QOA_SLICE_BYTES; b++) { slice = (slice << 8) | bytes[p++]; }\n"
        "\t\t\tslice <<= 128 - 8 * QOA_SLICE_BYTES;")
    sub("int scalefactor = (slice >> 60) & 0xf;", "int scalefactor = (int)(slice >> 124) & 0xf;")
    sub("int quantized = (slice >> 61) & 0x7;", "int quantized = (int)(slice >> 123) & 0x1f;")
    sub("slice <<= 3;", "slice <<= 5;")
    t = ("/* PATCHED COPY made by tools/bl_qoa5_patch.py: QOA-5bit (5-bit residuals, 16 magnitudes"
         " 0.75, 2..15, 16 x sf; 13-byte slices). Not QOA bitstream compatible. */\n") + t
    dst.write_text(t)
    print(f"wrote {dst}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
