#!/usr/bin/env python3
"""Third-party ADPCM baselines via ctypes: Sun G.723 40 kbit/s, adpcm-xq (IMA, 4 / 5 bit), QOA (3 bit) and
QOA-5bit. Build first: tools/bl_build.sh (out/build/bl/, gitignored). All run directly at 48 kHz mono,
16-bit PCM in and out, zero algorithmic delay beyond the 120-sample packet (output sample-aligned).

run(name, x, loss=None) -> {"y": decode over the lossy channel, "y0": lossless decode (only if loss given),
                            "bytes_per_pkt": average bytes per 120 samples, "period": block / frame length}
x: float64 in [-1, 1). loss: bool per 120-sample packet (True = lost; see the loss notes per codec in codec/bl_*.c).
The encoding of the last signal is cached, so repeated loss runs on the same input encode only once.
"""
from __future__ import annotations

import ctypes as C
import hashlib
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
B = ROOT / "out/build/bl"
PKT = 120
VP = C.c_void_p

# name: (library, extra int args for bl_encode, extra int args for bl_decode, period for the beat test, note)
CODECS = {
    "g723_40": ("libbl_g723.so", (), (), PKT, "Sun G.723 40 kbit/s, 5 bit, 75 B / 120 samples, no header"),
    "xq5_d3": ("libbl_xq.so", (5, 3, 1), (5,), PKT, "adpcm-xq IMA 5 bit, look-ahead 3, dynamic noise shaping"),
    "xq5_d8": ("libbl_xq.so", (5, 8, 1), (5,), PKT, "adpcm-xq IMA 5 bit, look-ahead 8, dynamic noise shaping"),
    "xq4_d3": ("libbl_xq.so", (4, 3, 1), (4,), PKT, "adpcm-xq IMA 4 bit, look-ahead 3, dynamic noise shaping"),
    "xq4_d8": ("libbl_xq.so", (4, 8, 1), (4,), PKT, "adpcm-xq IMA 4 bit, look-ahead 8, dynamic noise shaping"),
    "qoa_f5120": ("libbl_qoa.so", (5120,), (5120,), 5120, "QOA reference, native 5120-sample frames"),
    "qoa_f120": ("libbl_qoa.so", (120,), (120,), 120, "QOA reference, 120-sample frames (header every packet)"),
    "qoa5_f5120": ("libbl_qoa5.so", (5120,), (5120,), 5120, "QOA-5bit (patched), native 5120-sample frames"),
    "qoa5_f120": ("libbl_qoa5.so", (120,), (120,), 120, "QOA-5bit (patched), 120-sample frames"),
}
_libs: dict = {}
_cache: dict = {}


def lib(name: str):
    if name not in _libs:
        L = C.CDLL(str(B / name))
        L.bl_encode.restype = C.c_long
        L.bl_decode.restype = None
        if hasattr(L, "bl_selftest"):
            L.bl_selftest.argtypes = [VP, C.c_int, C.c_int]
        _libs[name] = L
    return _libs[name]


def to_i16(x: np.ndarray) -> np.ndarray:
    return np.clip(np.round(np.asarray(x, np.float64) * 32768.0), -32768, 32767).astype(np.int16)


def encode(name: str, x: np.ndarray) -> tuple[np.ndarray, int, np.ndarray]:
    libname, ea, _, _, _ = CODECS[name]
    xi = np.ascontiguousarray(to_i16(x))
    key = (name, hashlib.sha1(xi.tobytes()).hexdigest())
    if key in _cache:
        return _cache[key]
    L = lib(libname)
    cap = (len(xi) // PKT + 2) * 200 + 6000
    buf = np.zeros(cap, np.uint8)
    args = [C.c_int(v) for v in ea]
    nb = L.bl_encode(xi.ctypes.data_as(VP), C.c_int(len(xi)), buf.ctypes.data_as(VP), C.c_long(cap), *args)
    if nb < 0:
        raise RuntimeError(f"{name}: bl_encode failed")
    _cache.clear()
    _cache[key] = (buf, int(nb), xi)
    return _cache[key]


def decode(name: str, buf: np.ndarray, nb: int, n: int, loss: np.ndarray | None) -> np.ndarray:
    libname, _, da, _, _ = CODECS[name]
    L = lib(libname)
    y = np.zeros(n, np.int16)
    lp = None
    if loss is not None:
        lp = np.ascontiguousarray(np.asarray(loss, np.uint8))
        assert len(lp) >= -(-n // PKT)
    L.bl_decode(buf.ctypes.data_as(VP), C.c_long(nb), C.c_int(n), None if lp is None else lp.ctypes.data_as(VP),
                y.ctypes.data_as(VP), *[C.c_int(v) for v in da])
    return y.astype(np.float64) / 32768.0


def run(name: str, x: np.ndarray, loss: np.ndarray | None = None) -> dict:
    n = len(x)
    buf, nb, _ = encode(name, x)
    out = {"y": decode(name, buf, nb, n, loss), "bytes_per_pkt": nb / n * PKT, "period": CODECS[name][3]}
    if loss is not None:
        out["y0"] = decode(name, buf, nb, n, None)
    return out


def packet_bytes(name: str) -> float:
    """Bytes per 120 samples: exact for the fixed-size packets, long-run average for QOA 5120 frames."""
    return {"g723_40": 75.0, "xq5_d3": 80.0, "xq5_d8": 80.0, "xq4_d3": 64.0, "xq4_d8": 64.0,
            "qoa_f5120": (24 + 256 * 8) / 5120 * PKT, "qoa_f120": 24 + 6 * 8.0,
            "qoa5_f5120": (24 + 256 * 13) / 5120 * PKT, "qoa5_f120": 24 + 6 * 13.0}[name]


def selftest(name: str, x: np.ndarray) -> int:
    """QOA only: our per-slice decoder vs the library's qoa_decode_frame (mismatching samples)."""
    libname, ea, _, _, _ = CODECS[name]
    xi = np.ascontiguousarray(to_i16(x))
    return int(lib(libname).bl_selftest(xi.ctypes.data_as(VP), len(xi), ea[0]))
