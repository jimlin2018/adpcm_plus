#!/usr/bin/env python3
"""Own ADPCM step 1b: FORWARD-adaptive floating-point reference model (harness). The model lives in
codec_ref/fwd_core.c (double precision, our own code). Same run() interface as ref_codec.py, so
ref_eval.py can evaluate it (--codec fwd). Training (train split only):
  fwd_codec.py train MATERIAL_DIR OUT_JSON [key=value ...]
LSF: per-coefficient mean, MA-1 factor beta, per-coefficient Lloyd-Max tables for the prediction residual;
residual quantizer: Lloyd-Max; fine adaptation (Jayant inside a subblock) and sf_bias: small grid.
"""
from __future__ import annotations

import ctypes as C
import json
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
import os
# frame format: ADP_PKT=144 selects the v2 build (codec_ref/fwd_core.c -DPKT=144 -DFLAG_BITS=0, tools/build.sh)
PKT = int(os.environ.get("ADP_PKT", "120"))
LIB = ROOT / ("out/build/libfwd.so" if PKT == 120 else f"out/build/libfwd{PKT}.so")
NMAX = 24
LSFQ = 64
_L = None


class Par(C.Structure):
    _fields_ = [("order", C.c_int), ("lagwin_hz", C.c_double), ("wnc_db", C.c_double), ("gamma_bw", C.c_double),
                ("win_rise", C.c_int), ("nsub", C.c_int), ("lsf_bits", C.c_int * NMAX), ("lsf_mean", C.c_double * NMAX),
                ("lsf_beta", C.c_double), ("lsf_tab", (C.c_double * LSFQ) * NMAX), ("lsf_min_gap", C.c_double),
                ("sf_len", C.c_int), ("sf_bits", C.c_int), ("sf_min_log2", C.c_double), ("sf_step", C.c_double),
                ("sf_search", C.c_int), ("sf_bias", C.c_double),
                ("lev", C.c_double * 16), ("thr", C.c_double * 15), ("jay", C.c_double * 16), ("fine_clamp", C.c_double),
                ("nf_on", C.c_int), ("nf_order", C.c_int), ("nf_g1", C.c_double), ("nf_g2", C.c_double), ("nf_tilt", C.c_double),
                ("hpf_hz", C.c_double),
                ("conceal_full", C.c_int), ("fade_len", C.c_int), ("xfade_len", C.c_int), ("mute_after", C.c_int),
                ("fadein_len", C.c_int), ("lsf_quant", C.c_int), ("lsf_pred", C.c_int), ("intra_n", C.c_int),
                ("lsf_tab_intra", (C.c_double * LSFQ) * NMAX), ("dd_delay", C.c_int), ("dd_paths", C.c_int)]


META_KEYS = {"train_log", "note", "jayant_alpha", "jayant_theta", "codec", "train_lsf_mse", "train_lsf_mse_intra"}


def lib():
    global _L
    if _L is None:
        L = C.CDLL(str(LIB))
        L.fp_new.restype = C.c_void_p
        L.fp_new.argtypes = [C.POINTER(Par), C.c_int]
        L.fp_free.argtypes = [C.c_void_p]
        L.fp_enc_packet.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p]
        L.fp_dec_packet.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p]
        L.fp_stats.argtypes = [C.c_void_p, C.c_void_p]
        L.fp_set_logs.argtypes = [C.c_void_p, C.c_void_p, C.c_long, C.c_void_p, C.c_long]
        L.fp_lsflog_n.restype = C.c_long
        L.fp_lsflog_n.argtypes = [C.c_void_p]
        L.fp_ulog_n.restype = C.c_long
        L.fp_ulog_n.argtypes = [C.c_void_p]
        L.fp_packet_bytes.argtypes = [C.POINTER(Par)]
        L.fp_set_qlog.argtypes = [C.c_void_p, C.c_void_p, C.c_long]
        L.fp_qlog_n.restype = C.c_long
        L.fp_qlog_n.argtypes = [C.c_void_p]
        assert L.fp_par_bytes() == C.sizeof(Par), "fp_par_t layout mismatch"
        _L = L
    return _L


def jayant(alpha: float, theta: float, top: float | None = None) -> np.ndarray:
    m = np.arange(16)
    j = alpha * (m / 15.0 - theta)
    if top is not None:
        j[15] = top
    return j


def default_bits(order: int) -> list:
    if order == 16:
        return [3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1]  # 32
    if order == 12:
        return [4, 4, 3, 3, 3, 3, 3, 3, 2, 2, 1, 1]  # 32
    raise ValueError(order)


def default_params(order: int = 16) -> dict:
    lev = (np.arange(16) + 0.5) / 8.0
    bits = default_bits(order)
    mean = (np.arange(1, order + 1) / (order + 1) * np.pi).tolist()
    tab = []
    for b in bits:
        n = 1 << b
        tab.append(((np.arange(n) - (n - 1) / 2) * 0.12 / max(1, n / 4)).tolist())
    return {
        "codec": "fwd", "order": order, "lagwin_hz": 60.0, "wnc_db": -40.0, "gamma_bw": 0.99, "win_rise": 200, "nsub": 3,
        "lsf_bits": bits, "lsf_mean": mean, "lsf_beta": 0.5, "lsf_tab": tab, "lsf_min_gap": 0.01,
        "sf_len": 40, "sf_bits": 5, "sf_min_log2": -16.0, "sf_step": 0.5, "sf_search": 1, "sf_bias": 0.0,
        "lev": lev.tolist(), "thr": ((lev[1:] + lev[:-1]) / 2).tolist(), "jay": jayant(0.3, 0.3).tolist(), "fine_clamp": 1.0,
        "nf_on": 0, "nf_order": order, "nf_g1": 0.92, "nf_g2": 0.6, "nf_tilt": 0.0, "hpf_hz": 20.0,
        "conceal_full": 120, "fade_len": 480, "xfade_len": 48, "mute_after": 8, "fadein_len": 48, "lsf_quant": 1,
        "lsf_pred": 0, "intra_n": 0, "lsf_tab_intra": [[(j - 2 ** b / 2 + 0.5) * 0.3 / 2 ** b for j in range(2 ** b)] for b in bits],
        "dd_delay": 0, "dd_paths": 1,
    }


def make_par(d: dict) -> Par:
    p = Par()
    names = {f[0] for f in Par._fields_}
    for k, v in d.items():
        if k not in names:
            if k in META_KEYS:
                continue
            raise KeyError(f"unknown codec parameter {k!r}")
        if k in ("lsf_tab", "lsf_tab_intra"):
            arr = getattr(p, k)
            for i, row in enumerate(v):
                for j, x in enumerate(row):
                    arr[i][j] = float(x)
        elif k in ("lev", "thr", "jay", "lsf_mean"):
            arr = getattr(p, k)
            for i, x in enumerate(v):
                arr[i] = float(x)
        elif k == "lsf_bits":
            for i, x in enumerate(v):
                p.lsf_bits[i] = int(x)
        else:
            setattr(p, k, v)
    return p


def packet_bytes(par: dict) -> int:
    return lib().fp_packet_bytes(C.byref(make_par(par)))


class Codec:
    def __init__(self, par: dict, is_enc: bool):
        self.L = lib()
        self.p = make_par(par)
        self.h = self.L.fp_new(C.byref(self.p), int(is_enc))
        if not self.h:
            raise ValueError("fp_new failed")
        self.nb = self.L.fp_packet_bytes(C.byref(self.p))
        self._b = np.zeros(self.nb + 8, np.uint8)
        self._o = np.zeros(PKT)

    def __del__(self):
        if getattr(self, "h", None):
            self.L.fp_free(self.h)

    def enc(self, x: np.ndarray) -> bytes:
        xx = np.ascontiguousarray(x, np.float64)
        self._b[:] = 0
        self.L.fp_enc_packet(self.h, xx.ctypes.data, self._b.ctypes.data)
        return self._b[:self.nb].tobytes()

    def dec(self, b: bytes | None) -> np.ndarray:
        if b is None:
            self.L.fp_dec_packet(self.h, None, self._o.ctypes.data)
        else:
            bb = np.zeros(self.nb + 8, np.uint8)
            bb[:self.nb] = np.frombuffer(b, np.uint8)
            self.L.fp_dec_packet(self.h, bb.ctypes.data, self._o.ctypes.data)
        return self._o.copy()

    def stats(self) -> dict:
        o = np.zeros(5)
        self.L.fp_stats(self.h, o.ctypes.data)
        d = dict(zip(["kmax", "n_pkt", "lsf_fail", "overload", "sd_db"], o.tolist()))
        # keys used by ref_eval.py
        d.update({"kmax_upd": d["kmax"], "upd_fail": d["lsf_fail"], "upd_n": d["n_pkt"], "gmin": 1.0})
        return d


def run(x: np.ndarray, par: dict, loss: np.ndarray | None = None) -> dict:
    n = len(x)
    npk = -(-n // PKT)
    xx = np.pad(np.asarray(x, np.float64), (0, npk * PKT - n))
    e = Codec(par, True)
    d = Codec(par, False)
    d0 = Codec(par, False) if loss is not None else None
    y = np.zeros(npk * PKT)
    y0 = np.zeros(npk * PKT) if loss is not None else None
    for p in range(npk):
        s = slice(p * PKT, (p + 1) * PKT)
        b = e.enc(xx[s])
        y[s] = d.dec(None if (loss is not None and loss[p]) else b)
        if d0 is not None:
            y0[s] = d0.dec(b)
    out = {"y": y[:n], "enc": e.stats(), "dec": d.stats(), "bytes": e.nb}
    if y0 is not None:
        out["y0"] = y0[:n]
    return out


def collect(xs: list, par: dict) -> tuple[np.ndarray, np.ndarray]:
    """(LSF vectors [npk, order] unquantized analysis, u = d/env)"""
    L = lib()
    ls, us = [], []
    for x in xs:
        npk = len(x) // PKT
        e = Codec(par, True)
        lb = np.zeros(npk * par["order"])
        ub = np.zeros(npk * PKT)
        L.fp_set_logs(e.h, lb.ctypes.data, len(lb), ub.ctypes.data, len(ub))
        for p in range(npk):
            e.enc(x[p * PKT:(p + 1) * PKT])
        ls.append(lb[:L.fp_lsflog_n(e.h)].reshape(-1, par["order"]).copy())
        us.append(ub[:L.fp_ulog_n(e.h)].copy())
        L.fp_set_logs(e.h, None, 0, None, 0)
    return np.concatenate(ls), np.concatenate(us)


def lloyd_1d(v: np.ndarray, n: int, iters: int = 80) -> np.ndarray:
    c = np.quantile(v, (np.arange(n) + 0.5) / n)
    for _ in range(iters):
        t = (c[1:] + c[:-1]) / 2
        b = np.searchsorted(t, v)
        new = np.array([v[b == i].mean() if np.any(b == i) else c[i] for i in range(n)])
        if np.allclose(new, c, atol=1e-9):
            break
        c = np.sort(new)
    return c


def train_lsf(L: np.ndarray, par: dict, beta_grid=(0.0, 0.3, 0.5, 0.7), mode: int | None = None) -> dict:
    """mean, beta, tables for the inter-frame predicted LSF (mode 0 MA-1 on the quantized residual, mode 1 AR
    leaky toward the mean), closed loop over the training LSF sequence (3 passes per beta, keep the lowest
    MSE), plus intra tables (residual vs the mean)"""
    mode = par.get("lsf_pred", 0) if mode is None else mode
    mean = L.mean(0)
    best = None
    for beta in beta_grid:
        tabs = None
        for it in range(3):
            rq_prev = np.zeros(L.shape[1])
            lq_prev = mean.copy()
            res = np.zeros_like(L)
            err = 0.0
            for t in range(len(L)):
                pv = mean + beta * (rq_prev if mode == 0 else lq_prev - mean)
                r = L[t] - pv
                res[t] = r
                if tabs is None:
                    rq = r
                else:
                    rq = np.array([tabs[i][np.argmin(np.abs(tabs[i] - r[i]))] for i in range(len(r))])
                    err += np.sum((r - rq) ** 2)
                rq_prev = rq
                lq_prev = pv + rq
            tabs = [lloyd_1d(res[:, i], 1 << par["lsf_bits"][i]) for i in range(L.shape[1])]
        if best is None or err < best[0]:
            best = (err, beta, tabs)
    err, beta, tabs = best
    tin = [lloyd_1d(L[:, i] - mean[i], 1 << par["lsf_bits"][i]) for i in range(L.shape[1])]
    ein = float(np.mean(np.sum([(L[:, i] - mean[i] - tin[i][np.argmin(np.abs(tin[i][None, :] - (L[:, i] - mean[i])[:, None]), 1)]) ** 2
                                for i in range(L.shape[1])], 0)))
    pad = lambda ts: [list(t) + [0.0] * (LSFQ - len(t)) for t in ts]
    return {"lsf_mean": mean.tolist(), "lsf_beta": beta, "lsf_tab": pad(tabs), "lsf_tab_intra": pad(tin), "lsf_pred": mode,
            "train_lsf_mse": err / len(L), "train_lsf_mse_intra": ein}


def seg(x, y):
    sys.path.insert(0, str(ROOT / "tools"))
    import metrics as M
    return M.segsnr(x[960:], y[960:])


def train(material: Path, out: Path, over: dict) -> int:
    import soundfile as sf
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    xs = [sf.read(f)[0] for f in sorted((material / "train").glob("*.wav"))]
    par = default_params(int(over.get("order", 16)))
    par.update(over)
    if "lsf_bits" not in over:
        par["lsf_bits"] = default_bits(par["order"])
    log = []
    # 1) LSF statistics from unquantized analysis
    Ls, _ = collect(xs, {**par, "lsf_quant": 0})
    par.update(train_lsf(Ls, par))
    log.append(f"lsf beta {par['lsf_beta']} mse {par['train_lsf_mse']:.5f}")
    print(log[-1], flush=True)

    def score(p):
        return float(np.nanmean([seg(x, run(x, p)["y"]) for x in xs]))
    for rnd in range(2):
        _, u = collect(xs, par)
        lev, thr = __import__("ref_codec").lloyd_max(u, np.array(par["lev"]))
        par["lev"], par["thr"] = lev.tolist(), thr.tolist()
        s0 = score(par)
        grid = []
        for al in (0.0, 0.15, 0.3, 0.5):
            for th in (0.2, 0.35, 0.5):
                for bias in (-0.5, 0.0, 0.5):
                    p = dict(par, jay=jayant(al, th).tolist(), sf_bias=bias)
                    grid.append((score(p), al, th, bias))
        grid.sort(reverse=True)
        sc, al, th, bias = grid[0]
        par["jay"], par["sf_bias"] = jayant(al, th).tolist(), bias
        par["jayant_alpha"], par["jayant_theta"] = al, th
        log.append(f"round {rnd}: lloyd {s0:.2f} -> alpha {al} theta {th} bias {bias}: {sc:.2f}; top3 {grid[:3]}")
        print(log[-1], flush=True)
    par["train_log"] = log
    out.write_text(json.dumps(par, indent=1))
    return 0


def load_params(path: Path) -> dict:
    d = json.loads(Path(path).read_text())
    base = default_params(int(d.get("order", 16)))
    base.update(d)
    return base


if __name__ == "__main__":
    sys.path.insert(0, str(ROOT / "tools"))
    if len(sys.argv) >= 4 and sys.argv[1] == "train":
        kv = {}
        for a in sys.argv[4:]:
            k, v = a.split("=", 1)
            kv[k] = json.loads(v)
        sys.exit(train(Path(sys.argv[2]), Path(sys.argv[3]), kv))
    print(__doc__)
    sys.exit(1)
