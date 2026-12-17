#!/usr/bin/env python3
"""ADPCM stage 0 codecs: WGO2 ADPCM core via ctypes (packet interface) and liblc3 references.

All functions take / return float64 mono 48 kHz in [-1, 1).
WGO2: zero algorithmic delay, output sample-aligned with the input.
LC3: the codec delay is removed by a fixed lag measured once per config (cross-correlation on noise).
Build first: tools/build.sh (outputs in out/build/, gitignored).
"""
from __future__ import annotations

import ctypes as C
import subprocess
import tempfile
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
B = ROOT / "out/build"
PKT = 120
PKT_MAX = 76
_libs: dict = {}
LIBNAME = "libwgo2adpcm.so"      # "libwgo2adpcm_hr2.so": 2 extra bits coefficient headroom (diagnosis)
VP = C.c_void_p
TRACE_DT = np.dtype([("env", "<f4", PKT), ("idx", "<i2", PKT), ("pred", "<f4", PKT), ("shadow", "<f4", PKT),
                     ("qer", "<f4", PKT), ("dec", "<f4", PKT), ("cmax", "<f4", PKT), ("boundary", "u1", PKT)])


def lib(name: str | None = None):
    name = name or LIBNAME
    if name not in _libs:
        L = C.CDLL(str(B / name))
        L.wg_new.restype = C.c_void_p
        L.wg_new.argtypes = [C.c_int, C.c_int]
        for f in ("wg_free", "wg_force_reset"):
            getattr(L, f).argtypes = [C.c_void_p]
        L.wg_set_log.argtypes = [C.c_void_p, C.c_int]
        if hasattr(L, "wg_set_update_delay"):
            L.wg_set_update_delay.argtypes = [C.c_void_p, C.c_int]
        L.wg_packet_bytes.argtypes = [C.c_void_p]
        L.wg_enc_packet.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p]
        L.wg_dec_packet.argtypes = [C.c_void_p, C.c_void_p, C.c_void_p]
        L.wg_get_kint.argtypes = [C.c_void_p, C.c_void_p]
        L.wg_get_updates.argtypes = [C.c_void_p, C.c_void_p, C.c_int, C.POINTER(C.c_int)]
        L.wg_state.argtypes = [C.c_void_p, C.POINTER(C.c_int32), C.POINTER(C.c_int32)]
        if hasattr(L, "wg_set_param"):
            L.wg_set_param.argtypes = [VP, C.c_int, C.c_int]
            L.wg_set_trace.argtypes = [VP, C.c_int]
            L.wg_get_trace.argtypes = [VP, VP]
            L.wg_run_fw.argtypes = [C.c_int, VP, C.c_int, VP, VP, C.c_int, VP, VP, VP, VP]
            L.wg_bench.argtypes = [C.c_int, VP, C.c_int] + [C.POINTER(C.c_double)] * 3 + [C.POINTER(C.c_int)]
            assert L.wg_trace_bytes() == TRACE_DT.itemsize, "trace struct layout mismatch"
        _libs[name] = L
    return _libs[name]


class WGO2:
    """One encoder or decoder instance. enc_packet(in[120]) -> bytes; dec_packet(bytes or None) -> out[120]."""

    def __init__(self, nbits: int = 4, qsync_every_packet: bool = True, log: bool = False,
                 libname: str | None = None, params: dict | None = None, trace: bool = False):
        self.L = lib(libname)
        self.h = self.L.wg_new(nbits, int(qsync_every_packet))
        if not self.h:
            raise RuntimeError(f"wg_new({nbits}) failed")
        for k, v in (params or {}).items():
            if self.L.wg_set_param(self.h, {"nframes": 1, "alpha_filt": 2, "noiseshape_on": 3}[k], int(v)) != 0:
                raise ValueError(f"param {k}={v}")
        self.L.wg_set_log(self.h, int(log))
        self.L.wg_set_trace(self.h, int(trace)) if trace else None
        self._tr = np.zeros(1, TRACE_DT)
        self.nbytes = self.L.wg_packet_bytes(self.h)
        self._i = np.zeros(PKT, np.int32)
        self._o = np.zeros(PKT, np.int32)
        self._b = np.zeros(PKT_MAX, np.uint8)
        self._k = np.zeros(PKT, np.float32)

    def __del__(self):
        if getattr(self, "h", None):
            self.L.wg_free(self.h)
            self.h = None

    def enc_packet(self, x_q31: np.ndarray) -> bytes:
        self._i[:] = x_q31
        n = self.L.wg_enc_packet(self.h, self._i.ctypes.data, self._b.ctypes.data)
        return self._b[:n].tobytes()

    def dec_packet(self, pkt: bytes | None) -> np.ndarray:
        if pkt is None:
            self.L.wg_dec_packet(self.h, None, self._o.ctypes.data)
        else:
            self._b[:] = 0
            self._b[:len(pkt)] = np.frombuffer(pkt, np.uint8)
            self.L.wg_dec_packet(self.h, self._b.ctypes.data, self._o.ctypes.data)
        return self._o.copy()

    def kint(self) -> tuple[np.ndarray, int]:
        ov = self.L.wg_get_kint(self.h, self._k.ctypes.data)
        return self._k.copy(), ov

    def updates(self) -> tuple[np.ndarray, int]:
        buf = np.zeros(65536, np.float32)
        e = C.c_int(0)
        n = self.L.wg_get_updates(self.h, buf.ctypes.data, len(buf), C.byref(e))
        return buf[:n].copy(), e.value

    def trace(self) -> np.ndarray:
        self.L.wg_get_trace(self.h, self._tr.ctypes.data)
        return self._tr[0].copy()

    def force_reset(self):
        self.L.wg_force_reset(self.h)


def to_q31(x: np.ndarray) -> np.ndarray:
    return np.clip(np.round(np.asarray(x, np.float64) * 2147483648.0), -2147483648, 2147483647).astype(np.int32)


def from_q31(q: np.ndarray) -> np.ndarray:
    return q.astype(np.float64) / 2147483648.0


def wgo2(x: np.ndarray, nbits: int, loss: np.ndarray | None = None, log: bool = False,
         qsync_every_packet: bool = True, upd_delay_dec: int = 0) -> dict:
    """Encode/decode x through the packet interface.
    loss: bool per packet (True = lost). Returns y (lossy-channel decode), y0 (lossless decode)
    and, if log, encoder/decoder max|k| traces and overload counts."""
    n = len(x)
    npk = -(-n // PKT)
    xq = to_q31(np.pad(x, (0, npk * PKT - n)))
    enc = WGO2(nbits, qsync_every_packet, log)
    dec = WGO2(nbits, qsync_every_packet, log)
    if upd_delay_dec:
        dec.L.wg_set_update_delay(dec.h, upd_delay_dec)
    dec0 = WGO2(nbits, qsync_every_packet, False) if loss is not None else None
    y = np.zeros(npk * PKT, np.int32)
    y0 = np.zeros(npk * PKT, np.int32) if loss is not None else None
    ke = np.zeros(npk * PKT, np.float32) if log else None
    kd = np.zeros(npk * PKT, np.float32) if log else None
    ov = np.zeros(npk, np.int32) if log else None
    for p in range(npk):
        s = slice(p * PKT, (p + 1) * PKT)
        b = enc.enc_packet(xq[s])
        if log:
            ke[s], ov[p] = enc.kint()
        lost = loss is not None and bool(loss[p])
        y[s] = dec.dec_packet(None if lost else b)
        if log:
            kd[s], _ = dec.kint()
        if dec0 is not None:
            y0[s] = dec0.dec_packet(b)
    out = {"y": from_q31(y)[:n], "bytes": enc.nbytes}
    if loss is not None:
        out["y0"] = from_q31(y0)[:n]
    if log:
        ue, ee = enc.updates()
        ud, ed = dec.updates()
        out.update(k_enc=ke[:n], k_dec=kd[:n], overload=ov, upd_enc=ue, upd_dec=ud, upd_err=(ee, ed))
    return out


def wgo2_trace(x: np.ndarray, nbits: int, libname: str | None = None, params: dict | None = None) -> dict:
    """Lossless packet-interface run with the per-sample encoder trace (env, idx, pred, shadow, qer, dec, cmax,
    boundary) and per-sample max|k|. y is the decoder output (includes the noiseshape post filter if on)."""
    n = len(x)
    npk = -(-n // PKT)
    xq = to_q31(np.pad(x, (0, npk * PKT - n)))
    enc = WGO2(nbits, True, True, libname, params, trace=True)
    dec = WGO2(nbits, True, False, libname, params)
    y = np.zeros(npk * PKT, np.int32)
    tr = {k: np.zeros(npk * PKT, TRACE_DT[k].base) for k in TRACE_DT.names}
    k = np.zeros(npk * PKT, np.float32)
    for p in range(npk):
        s = slice(p * PKT, (p + 1) * PKT)
        b = enc.enc_packet(xq[s])
        t = enc.trace()
        for f in TRACE_DT.names:
            tr[f][s] = t[f]
        k[s], _ = enc.kint()
        y[s] = dec.dec_packet(b)
    out = {f: v[:n] for f, v in tr.items()}
    out["y"] = from_q31(y)[:n]
    out["k"] = k[:n]
    out["upd_k"], _ = enc.updates()
    out["coef_shift"] = enc.L.wg_coef_shift()
    return out


def wgo2_fw(x: np.ndarray, nbits: int, pkt_lost: np.ndarray | None = None, qs_lost: np.ndarray | None = None,
            klog: bool = True) -> dict:
    """Firmware-like transport (qsync every 288 samples, sent separately, may be lost). See codec_if.c wg_run_fw."""
    L = lib()
    n = len(x)
    xq = to_q31(x)
    y = np.zeros(n, np.int32); y0 = np.zeros(n, np.int32)
    ke = np.zeros(n, np.float32) if klog else None
    kd = np.zeros(n, np.float32) if klog else None
    pl = None if pkt_lost is None else np.ascontiguousarray(pkt_lost, np.uint8)
    ql = None if qs_lost is None else np.ascontiguousarray(qs_lost, np.uint8)
    nq = L.wg_run_fw(nbits, xq.ctypes.data, n, None if pl is None else pl.ctypes.data,
                     None if ql is None else ql.ctypes.data, 0 if ql is None else len(ql),
                     y.ctypes.data, y0.ctypes.data, None if ke is None else ke.ctypes.data,
                     None if kd is None else kd.ctypes.data)
    return {"y": from_q31(y), "y0": from_q31(y0), "k_enc": ke, "k_dec": kd, "nqs": nq}


def wgo2_bench(x: np.ndarray, nbits: int) -> dict:
    L = lib()
    xq = to_q31(x)
    a, b, c = C.c_double(), C.c_double(), C.c_double()
    nu = C.c_int()
    L.wg_bench(nbits, xq.ctypes.data, len(xq), C.byref(a), C.byref(b), C.byref(c), C.byref(nu))
    return {"ns_enc": a.value, "ns_dec": b.value, "ns_upd": c.value, "n_upd": nu.value}


# ---------------- LC3 references ----------------
LC3_CFG = {
    # name: (hr, dt_us, bytes, noltpf)
    "lc3plus_128k_2.5ms_noltpf": (0, 2500, 40, True),
    "lc3plus_hr_96k_10ms": (1, 10000, 120, False),
}
_lag: dict = {}


def _lc3_raw(x: np.ndarray, cfg, loss: np.ndarray | None = None) -> np.ndarray:
    hr, dt, nb, noltpf = cfg
    exe = B / ("lc3_ref_noltpf" if noltpf else "lc3_ref")
    with tempfile.TemporaryDirectory() as t:
        t = Path(t)
        np.asarray(x, np.float32).tofile(t / "i.f32")
        cmd = [str(exe), str(hr), str(dt), str(nb), str(t / "i.f32"), str(t / "o.f32")]
        if loss is not None:
            (t / "l.txt").write_text("\n".join(str(int(v)) for v in loss) + "\n")
            cmd.append(str(t / "l.txt"))
        subprocess.run(["nice", "-n", "19"] + cmd, check=True, capture_output=True, timeout=600)
        return np.fromfile(t / "o.f32", np.float32).astype(np.float64)


def lc3_lag(name: str) -> int:
    if name not in _lag:
        rng = np.random.default_rng(1)
        x = rng.standard_normal(48000) * 0.05
        y = _lc3_raw(x, LC3_CFG[name])
        c = [np.dot(x[:40000], y[l:l + 40000]) for l in range(0, 2000)]
        _lag[name] = int(np.argmax(c))
    return _lag[name]


def lc3(x: np.ndarray, name: str, loss: np.ndarray | None = None) -> dict:
    """loss: bool per LC3 frame. Returns y aligned to x."""
    lag = lc3_lag(name)
    n = len(x)
    xx = np.pad(x, (0, lag + 960))
    y = _lc3_raw(xx, LC3_CFG[name], loss)[lag:lag + n]
    hr, dt, nb, _ = LC3_CFG[name]
    return {"y": np.pad(y, (0, n - len(y))), "bytes": nb, "lag": lag, "frame": dt * 48 // 1000}
