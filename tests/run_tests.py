"""PC tests for the VestigiumVersio engine. Run from the project folder:
python tests/run_tests.py   (needs numpy, scipy and MSYS2's MinGW64 g++)"""
import concurrent.futures as cf
import os
import pathlib
import subprocess
import sys
import tempfile

import numpy as np
from scipy.signal import fftconvolve

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import build_ir_bank as bib  # noqa: E402

GXX = pathlib.Path(os.environ.get("GXX", "C:/msys64/mingw64/bin/g++.exe"))
EXE = ROOT / "build" / "engine_cli.exe"
BANK = ROOT / "ir_bank.bin"
ENV = dict(os.environ, PATH=str(GXX.parent) + os.pathsep + os.environ["PATH"])
SR = 48000


def compile_cli():
    EXE.parent.mkdir(exist_ok=True)
    subprocess.run([str(GXX), "-std=c++17", "-O2", "-Wall", "-Wextra", "-static",
                    str(ROOT / "tests/engine_cli.cpp"), "-o", str(EXE)], check=True, env=ENV)


def run(x, ir, shape=0, ratio=1.0, decay=1.0, length=1.0, bloom=0.0, then=None):
    x = np.concatenate([x, np.zeros((-len(x) % 64, 2))])
    with tempfile.TemporaryDirectory() as d:
        a, b = pathlib.Path(d, "in"), pathlib.Path(d, "out")
        x.astype("<f4").tofile(a)
        cmd = [EXE, BANK, ir, shape, ratio, decay, length, bloom, a, b]
        cmd += list(then) if then else []
        r = subprocess.run([str(c) for c in cmd], check=True, env=ENV, capture_output=True)
        return np.fromfile(b, "<f4").reshape(-1, 2).astype(float), int(r.stdout)


def impulse(seconds):
    x = np.zeros((int(seconds * SR), 2))
    x[0] = 1
    return x


def err_db(got, want):
    return 10 * np.log10(np.sum((got - want) ** 2) / np.sum(want ** 2) + 1e-30)


def files():
    dirs = sorted((d for d in (ROOT / "IRs").iterdir() if d.is_dir()), key=lambda p: p.name.lower())
    return [f for d in dirs for f in sorted(d.glob("*.wav"), key=lambda p: p.name.lower())]


def t_matches_wav(i, path):
    """The impulse response equals the WAV, up to gain, coding noise and trimming."""
    h, _ = run(impulse(6.2), i)
    src, _, _ = bib.load(path)
    if src.shape[1] == 1:
        src = np.repeat(src, 2, axis=1)
    n = min(len(h), len(src))
    s, g = src[:n], h[:n]
    k = np.sum(g * s) / np.sum(s * s)
    e = err_db(g, k * s)
    # The part dropped by trimming (-46 dB) plus the fade in front of it
    return e < -30, f"{path.stem:24s} error {e:6.1f} dB"


def t_convolves(ir, kw):
    """Noise through the engine = numpy convolution with the impulse response."""
    rng = np.random.default_rng(ir)
    x = np.zeros((9 * SR, 2))
    x[:3 * SR] = rng.normal(0, 0.2, (3 * SR, 2))
    h, _ = run(impulse(6.2), ir, **kw)
    y, _ = run(x, ir, **kw)
    ref = np.stack([fftconvolve(x[:, c], h[:, c])[:len(y)] for c in (0, 1)], axis=1)
    m = min(len(y), len(ref))
    e = err_db(y[:m], ref[:m])
    return e < -90, f"ir {ir} {kw}: error {e:.1f} dB"


def t_shapes():
    ir = 14  # Synth space or whatever is there: only relations are checked
    dur = lambda h: np.flatnonzero(np.abs(h).max(1) > 1e-6)[-1] / SR
    res, ok = [], True
    g, _ = run(impulse(6.2), ir, shape=1, length=0.4)
    ok &= abs(dur(g) - 0.4) < 0.01
    res.append(f"gate 0.4 s ends {dur(g):.3f}")
    r, _ = run(impulse(6.2), ir, shape=2, length=1.0)
    f, _ = run(impulse(6.2), ir)
    n = 48000
    # The first quarter of the source (untouched by the fade) must be there mirrored
    a, b = r[:n][::-1][:n // 4], f[:n // 4]
    c = np.sum(a * b) / np.sqrt(np.sum(a * a) * np.sum(b * b))
    ok &= c > 0.9999 and abs(dur(r) - 1.0) < 0.01
    res.append(f"reverse correlation {c:.6f}")
    for kw in ({}, dict(ratio=2.0), dict(ratio=0.5), dict(decay=0.2), dict(decay=1.6),
               dict(shape=1, length=0.3), dict(shape=2, length=1.5), dict(bloom=1.0)):
        h, _ = run(impulse(6.2), ir, **kw)
        e = np.sum(h ** 2) / 2
        ok &= 0.7 < e < 1.4 and np.isfinite(h).all()
        res.append(f"energy {kw}: {e:.2f}")
    return ok, "\n      ".join(res)


def t_loudness(i, path):
    """Every setting has the same energy, for short IRs too."""
    worst = (0.0, {})
    for kw in ({}, dict(decay=0.08), dict(decay=0.2), dict(decay=0.5), dict(decay=1.6),
               dict(ratio=2.0), dict(ratio=0.5), dict(shape=1, length=0.08),
               dict(shape=2, length=0.15), dict(bloom=0.1)):
        h, _ = run(impulse(6.2), i, **kw)
        db = 10 * np.log10(np.sum(h ** 2) / 2 + 1e-30)
        worst = max(worst, (db, kw), key=lambda w: abs(w[0]))
    return abs(worst[0]) < 2.5, f"{path.stem:24s} worst {worst[0]:+5.1f} dB {worst[1]}"


def t_morph():
    """Changing the IR under a steady tone must not click."""
    t = np.arange(8 * SR) / SR
    x = np.repeat(0.3 * np.sin(2 * np.pi * 220 * t)[:, None], 2, axis=1)
    y, _ = run(x, 11, then=(23, 6 * SR // 64))
    # A click is broadband: look above 5 kHz, where the tone has nothing
    d = np.diff(y, n=6, axis=0)
    before = np.abs(d[int(5.5 * SR):int(5.98 * SR)]).max()
    during = np.abs(d[6 * SR:]).max()
    return during < 0.003, f"6th difference: steady {before:.2e}, during change {during:.2e}"


def main():
    compile_cli()
    fs = files()
    jobs = [("wav", t_matches_wav, (i, f)) for i, f in enumerate(fs)]
    jobs += [("conv", t_convolves, a) for a in [
        (0, {}), (11, {}), (13, {}), (20, dict(ratio=0.71)), (25, dict(ratio=1.37, decay=0.3)),
        (14, dict(shape=2, length=2.0)), (4, dict(shape=1, length=0.5)), (8, dict(bloom=0.8))]]
    jobs += [("loud", t_loudness, (i, f)) for i, f in enumerate(fs)]
    jobs += [("shape", t_shapes, ()), ("morph", t_morph, ())]
    bad = 0
    with cf.ThreadPoolExecutor(max(1, (os.cpu_count() or 4) // 2)) as ex:
        for (name, _, _), fut in [(j, ex.submit(j[1], *j[2])) for j in jobs]:
            try:
                ok, msg = fut.result()
            except Exception as e:  # report and carry on
                ok, msg = False, repr(e)
            bad += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {name:5s} {msg}")
    print("all passed" if not bad else f"{bad} FAILED")
    return bool(bad)


if __name__ == "__main__":
    sys.exit(main())
