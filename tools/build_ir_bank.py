#!/usr/bin/env python3
"""Convert IRs/<Category>/<Name>.wav into one binary bank for VestigiumVersio.

Usage: python tools/build_ir_bank.py [IRs] [ir_bank.bin]

Each IR is resampled to 48 kHz, stripped of leading silence and trimmed at the
end. The trim threshold is the same for every IR and is picked automatically so
that the bank fits in flash. Needs numpy and scipy.

Bank layout (little endian). vv_bank.h reads it; keep the two in sync.
  header   : 'VIR1', u32 category count, u32 IR count, u32 total bytes
  category : u32 first IR, u32 IR count, char name[24]
  IR       : u32 data offset, u32 length, u32 channels, u32 head length,
             u32 energy offset, u32 energy count, f32 rt60, u32 0, char name[32]
  data     : per channel: int16 head[head], then blocks of 33 bytes
             (u8 exponent e, int8 q[32]); sample = q / 127 * 2^(-e/2)
  energy   : f32 per 1024 samples, summed squares averaged over channels
"""
import pathlib
import struct
import sys
from math import gcd

import numpy as np
from scipy.signal import resample_poly

SR = 48000
MAX_LEN = 286720            # longest IR the engine convolves (vv_conv.h kMaxIr)
HEAD = 4096                 # samples kept as 16 bit; the rest is 8-bit block float
SHORT = 24000               # IRs up to this length are 16 bit throughout
BLOCK = 32
EBLOCK = 1024
# The Daisy bootloader (v6.4) can write 7680 KB of app. The first 128 KB are for
# code. Must match IRBANK in vestigium_qspi.lds.
BUDGET = (7680 - 128) * 1024


def read_wav(path):
    raw = path.read_bytes()
    if raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
        raise ValueError("not a RIFF/WAVE file")
    pos, fmt, data = 12, None, None
    while pos + 8 <= len(raw):
        tag, size = raw[pos:pos + 4], struct.unpack_from("<I", raw, pos + 4)[0]
        if tag == b"fmt ":
            fmt = raw[pos + 8:pos + 8 + size]
        elif tag == b"data":
            data = raw[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    if fmt is None or data is None:
        raise ValueError("missing fmt or data chunk")
    kind, ch, sr, _, align, bits = struct.unpack_from("<HHIIHH", fmt)
    if kind == 0xFFFE:
        kind = struct.unpack_from("<H", fmt, 24)[0]
    data = data[:len(data) // align * align]
    if kind == 3 and bits in (32, 64):
        x = np.frombuffer(data, "<f%d" % (bits // 8)).astype(np.float64)
    elif kind == 1 and bits == 16:
        x = np.frombuffer(data, "<i2") / 32768.0
    elif kind == 1 and bits == 24:
        b = np.frombuffer(data, np.uint8).reshape(-1, 3).astype(np.int32)
        x = ((b[:, 0] << 8 | b[:, 1] << 16 | b[:, 2] << 24) >> 8) / 8388608.0
    elif kind == 1 and bits == 32:
        x = np.frombuffer(data, "<i4") / 2147483648.0
    else:
        raise ValueError(f"unsupported format {kind}, {bits} bit")
    x = x.reshape(-1, ch)
    if ch > 2:
        raise ValueError(f"{ch} channels; only mono and stereo are supported")
    if not np.isfinite(x).all() or not np.abs(x).max() > 0:
        raise ValueError("silent or contains NaN/inf")
    return x, sr


def load(path):
    x, sr = read_wav(path)
    if sr != SR:
        g = gcd(sr, SR)
        x = resample_poly(x, SR // g, sr // g, axis=0)
    level = np.abs(x).max(axis=1)
    x = x[np.argmax(level > level.max() * 10 ** (-70 / 20)):]
    x = x / np.abs(x).max()
    e = (x ** 2).mean(axis=1)
    left = np.cumsum(e[::-1])[::-1]
    db = 10 * np.log10(np.maximum(left / left[0], 1e-20))
    # Decay time from the -5..-35 dB part of the energy decay curve
    i5, i35 = np.argmax(db < -5), np.argmax(db < -35)
    if i35 <= i5:
        i5, i35 = 0, len(x)
    slope = np.polyfit(np.arange(i5, i35) / SR, db[i5:i35], 1)[0]
    return x, db, float(np.clip(-60 / min(slope, -1e-3), 0.02, 60.0))


def trimmed_length(db, thr):
    below = np.argmax(db < thr)
    n = min(int(below) if below else len(db), MAX_LEN)
    return (n + BLOCK - 1) // BLOCK * BLOCK


def head_length(n):
    return n if n <= SHORT else HEAD


def stored_bytes(n, ch):
    h = head_length(n)
    return ch * (2 * h + (n - h) // BLOCK * (BLOCK + 1)) + 4 * ((n + EBLOCK - 1) // EBLOCK) + 8


def encode(x):
    out = bytearray()
    h = head_length(len(x))
    for c in range(x.shape[1]):
        out += np.clip(np.round(x[:h, c] * 32767), -32767, 32767).astype("<i2").tobytes()
        blk = x[h:, c].reshape(-1, BLOCK)
        if len(blk):
            peak = np.maximum(np.abs(blk).max(axis=1), 1e-9)
            e = np.clip(np.floor(-2 * np.log2(peak)), 0, 63).astype(np.uint8)
            q = np.round(blk * 127 * 2.0 ** (e[:, None] / 2.0))
            rows = np.empty((len(blk), BLOCK + 1), np.uint8)
            rows[:, 0] = e
            rows[:, 1:] = np.clip(q, -127, 127).astype(np.int8).view(np.uint8)
            out += rows.tobytes()
    return bytes(out), h


def name_field(s, size):
    return s.encode("ascii", "replace")[:size - 1].ljust(size, b"\0")


def main():
    src = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "IRs")
    dst = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else "ir_bank.bin")
    cats = []
    for d in sorted((p for p in src.iterdir() if p.is_dir()), key=lambda p: p.name.lower()):
        files = sorted((f for f in d.iterdir() if f.suffix.lower() == ".wav"),
                       key=lambda p: p.name.lower())
        irs = []
        for f in files:
            try:
                irs.append((f.stem, *load(f)))
            except ValueError as err:
                sys.exit(f"error: {f}: {err}")
        if irs:
            cats.append((d.name, irs))
    if not cats:
        sys.exit(f"error: no WAV files found in {src}/<Category>/")
    flat = [ir for _, irs in cats for ir in irs]
    table = 16 + 32 * len(cats) + 64 * len(flat)

    def total(thr):
        return table + sum(stored_bytes(trimmed_length(db, thr), x.shape[1])
                           for _, x, db, _ in flat)

    lo, hi = -60.0, -20.0
    if total(hi) > BUDGET:
        sys.exit("error: too many IRs, the bank does not fit even with heavy trimming")
    if total(lo) <= BUDGET:
        hi = lo
    while hi - lo > 0.05:
        mid = (lo + hi) / 2
        lo, hi = (mid, hi) if total(mid) > BUDGET else (lo, mid)

    body, records = bytearray(), []
    print(f"tails trimmed at {hi:.1f} dB")
    print(f"{'IR':44s}{'source s':>9s}{'stored s':>9s}{'RT60 s':>8s}")
    for cat, irs in cats:
        for name, x, db, rt in irs:
            n = trimmed_length(db, hi)
            y = np.zeros((n, x.shape[1]))
            m = min(n, len(x))
            y[:m] = x[:m]
            if n < len(x):          # cut by us: fade the last 10 % (at most 0.25 s)
                f = min(n // 10, SR // 4)
                y[n - f:] *= (0.5 + 0.5 * np.cos(np.linspace(0, np.pi, f)))[:, None]
            data, head = encode(y)
            energy = [float((y[i:i + EBLOCK] ** 2).mean(axis=1).sum())
                      for i in range(0, n, EBLOCK)]
            off = table + len(body)
            body += data + b"\0" * (-len(data) % 4)
            eoff = table + len(body)
            body += np.array(energy, "<f4").tobytes()
            records.append(struct.pack("<6IfI", off, n, x.shape[1], head, eoff,
                                       len(energy), rt, 0) + name_field(name, 32))
            print(f"{cat + '/' + name:44s}{len(x) / SR:9.2f}{n / SR:9.2f}{rt:8.2f}")
    head = struct.pack("<4s3I", b"VIR1", len(cats), len(flat), table + len(body))
    first = 0
    for cat, irs in cats:
        head += struct.pack("<2I", first, len(irs)) + name_field(cat, 24)
        first += len(irs)
    blob = head + b"".join(records) + bytes(body)
    assert len(head) + 64 * len(flat) == table and len(blob) <= BUDGET
    dst.write_bytes(blob)
    print(f"{dst}: {len(flat)} IRs, {len(blob) / 1024:.0f} KB of {BUDGET // 1024} KB")


if __name__ == "__main__":
    main()
