#!/usr/bin/env python3
"""Own ADPCM step 1: floating-point reference model (harness). The per-sample model lives in
codec_ref/ref_core.c (double precision, our own code, nothing from third_party/); this module holds the
parameters, the packet loop with loss, and the quantizer / envelope training.
Build: tools/build.sh (out/build/libref.so).
"""
from __future__ import annotations

import ctypes as C
import json
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / "out/build/libref.so"
PKT = 120
_L = None


class Par(C.Structure):
    _fields_ = [("mode", C.c_int), ("order", C.c_int), ("block", C.c_int), ("offset", C.c_int),
                ("lambda_", C.c_double), ("lagwin_hz", C.c_double), ("wnc_db", C.c_double), ("gamma_bw", C.c_double),
                ("kmax_ok", C.c_double), ("interp_step", C.c_int), ("interp_len", C.c_int),
                ("pg_lo_db", C.c_double), ("pg_hi_db", C.c_double), ("pg_tau", C.c_double), ("pg_rate", C.c_double),
                ("lev", C.c_double * 16), ("thr", C.c_double * 15), ("jay", C.c_double * 16),
                ("env_min_log2", C.c_double), ("env_max_log2", C.c_double),
                ("nf_on", C.c_int), ("nf_order", C.c_int),
                ("nf_g1", C.c_double), ("nf_g2", C.c_double), ("nf_tilt", C.c_double), ("nf_clip", C.c_double),
                ("hpf_hz", C.c_double), ("lms_mu", C.c_double), ("lms_leak", C.c_double),
                ("conceal_full", C.c_int), ("fade_len", C.c_int), ("xfade_len", C.c_int), ("mute_after", C.c_int),
                ("fadein_len", C.c_int), ("wait_updates", C.c_int),
                ("g7_leak", C.c_double), ("g7_td", C.c_int), ("g7_dual", C.c_int),
                ("g7_td_thr", C.c_double), ("g7_tr_rel", C.c_double), ("g7_td_g", C.c_double),
                ("g7_env_leak", C.c_double), ("g7_env_c", C.c_double), ("g7_idle_log2", C.c_double)]


def lib():
    global _L
    if _L is None:
        L = C.CDLL(str(LIB))
        L.rc_new.restype = C.c_void_p
        L.rc_new.argtypes = [C.POINTER(Par), C.c_int]
        L.rc_free.argtypes = [C.c_void_p]
        L.rc_enc_packet.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p]
        L.rc_dec_packet.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p]
        L.rc_stats.argtypes = [C.c_void_p, C.c_void_p]
        L.rc_set_ulog.argtypes = [C.c_void_p, C.c_void_p, C.c_long]
        L.rc_ulog_n.restype = C.c_long
        L.rc_ulog_n.argtypes = [C.c_void_p]
        assert L.rc_par_bytes() == C.sizeof(Par), "rc_par_t layout mismatch"
        _L = L
    return _L


def default_params() -> dict:
    lev = (np.arange(16) + 0.5) / 8.0
    return {
        "mode": 0, "order": 16, "block": 240, "offset": 0, "lambda_": 0.5, "lagwin_hz": 60.0, "wnc_db": -40.0,
        "gamma_bw": 0.99, "kmax_ok": 0.999, "interp_step": 0, "interp_len": 240,
        "pg_lo_db": 0.0, "pg_hi_db": 6.0, "pg_tau": 96.0, "pg_rate": 1.0 / 96,
        "lev": lev.tolist(), "thr": ((lev[1:] + lev[:-1]) / 2).tolist(),
        "jay": jayant(1.3, 0.25).tolist(),
        "env_min_log2": -17.0, "env_max_log2": 1.0,
        "nf_on": 0, "nf_order": 16, "nf_g1": 0.92, "nf_g2": 0.6, "nf_tilt": 0.0, "nf_clip": 0.0,
        "hpf_hz": 20.0, "lms_mu": 1.0 / 2048, "lms_leak": 1.0 / 4096,
        "conceal_full": 120, "fade_len": 480, "xfade_len": 48, "mute_after": 8, "fadein_len": 240, "wait_updates": 2,
        # G.726-style mechanisms (off by default): see codec_ref/ref_core.c and docs/adpcm_own_step1.md
        "g7_leak": 0.0, "g7_td": 0, "g7_dual": 0, "g7_td_thr": -0.71875, "g7_tr_rel": 0.16, "g7_td_g": 1.0,
        "g7_env_leak": 0.0, "g7_env_c": -8.0, "g7_idle_log2": -15.0,
    }


def jayant(alpha: float, theta: float) -> np.ndarray:
    """log2 envelope change per magnitude index m = 0..15: alpha * (m/15 - theta); top level = +1 (doubling)"""
    j = alpha * (np.arange(16) / 15.0 - theta)
    j[15] = 1.0
    return j


META_KEYS = {"train_log", "jayant_alpha", "jayant_theta", "note"}


def make_par(d: dict) -> Par:
    p = Par()
    names = {f[0] for f in Par._fields_}
    if "lambda" in d:  # accept the plain name as well
        d = dict(d); d["lambda_"] = d.pop("lambda")
    for k, v in d.items():
        if k not in names:
            if k in META_KEYS:
                continue
            raise KeyError(f"unknown codec parameter {k!r}")
        if k in ("lev", "thr", "jay"):
            arr = getattr(p, k)
            for i, x in enumerate(v):
                arr[i] = float(x)
        else:
            setattr(p, k, v)
    return p


class Codec:
    def __init__(self, par: dict, is_enc: bool):
        self.L = lib()
        self.par = make_par(par)
        self.h = self.L.rc_new(C.byref(self.par), int(is_enc))
        if not self.h:
            raise RuntimeError("rc_new failed")
        self._i = np.zeros(PKT, np.float64)
        self._o = np.zeros(PKT, np.float64)
        self._b = np.zeros(76, np.uint8)

    def __del__(self):
        if getattr(self, "h", None):
            self.L.rc_free(self.h)
            self.h = None

    def enc(self, x):
        self._i[:] = x
        self.L.rc_enc_packet(self.h, self._i.ctypes.data, self._b.ctypes.data)
        return self._b.tobytes()

    def dec(self, b):
        if b is None:
            self.L.rc_dec_packet(self.h, None, self._o.ctypes.data)
        else:
            self._b[:] = np.frombuffer(b, np.uint8)
            self.L.rc_dec_packet(self.h, self._b.ctypes.data, self._o.ctypes.data)
        return self._o.copy()

    def stats(self) -> dict:
        o = np.zeros(11)
        self.L.rc_stats(self.h, o.ctypes.data)
        return dict(zip(["kmax_upd", "kmax_raw", "upd_n", "upd_fail", "upd_unstable", "overload", "gmin", "g", "e",
                         "n_td", "n_tr"], o.tolist()))


def run(x: np.ndarray, par: dict, loss: np.ndarray | None = None, warm: bool = True) -> dict:
    """Encode/decode x. warm: the decoder output is compared from the first sample (the cold-start mute of
    the decoder is bypassed by also returning y_enc = the encoder's own reconstruction). Returns y (decoder),
    y0 (lossless decoder), stats. Decoder cold start mutes ~2 updates (10 ms): metrics should skip it."""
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
    out = {"y": y[:n], "enc": e.stats(), "dec": d.stats()}
    if y0 is not None:
        out["y0"] = y0[:n]
    return out


def collect_u(xs: list, par: dict) -> np.ndarray:
    L = lib()
    us = []
    for x in xs:
        npk = len(x) // PKT
        e = Codec(par, True)
        buf = np.zeros(npk * PKT)
        L.rc_set_ulog(e.h, buf.ctypes.data, len(buf))
        for p in range(npk):
            e.enc(x[p * PKT:(p + 1) * PKT])
        us.append(buf[:L.rc_ulog_n(e.h)].copy())
        L.rc_set_ulog(e.h, None, 0)
    return np.concatenate(us)


def lloyd_max(u: np.ndarray, lev0: np.ndarray, iters: int = 60) -> tuple[np.ndarray, np.ndarray]:
    """16 magnitude levels for symmetric 32-level quantizer without zero level, trained on |u|"""
    a = np.abs(u)
    a = a[np.isfinite(a)]
    lev = np.sort(np.asarray(lev0, float))
    for _ in range(iters):
        thr = (lev[1:] + lev[:-1]) / 2
        b = np.searchsorted(thr, a)
        new = np.array([a[b == i].mean() if np.any(b == i) else lev[i] for i in range(16)])
        if np.allclose(new, lev, rtol=1e-6, atol=1e-9):
            break
        lev = np.sort(new)
    return lev, (lev[1:] + lev[:-1]) / 2


def save_params(par: dict, path: Path):
    path.write_text(json.dumps(par, indent=1))


def load_params(path: Path) -> dict:
    d = default_params()
    d.update(json.loads(Path(path).read_text()))
    return d  # extra keys (training log etc.) are ignored by make_par
