"""UI composition check of the own generator (tests/ui_check.ps1 runs the pictures and calls this). numpy only, no vendor content.

  python tests/ui_check.py <case folder> --gens N [--hdr] [--w 1920 --h 1080]
  python tests/ui_check.py --pace <f5low.log>          shown / game rate from the log's "pace:" lines (XEFG_CUDA_PACELOG=1)
  python tests/ui_check.py --prof <f5low.log>          the last "GPU per run" line of a Prof=1 log: head ms, tail ms

A case folder holds one sub-folder per run of build\\repro_test.exe, each with the shown pictures s.k1.bin .. s.k<N+1>.bin of
one game frame (N generated pictures, then the game's own; tightly packed R8G8B8A8) and out.txt / f5low.log:
  clean   no UI at all, composition on in mode 1 (the plain interpolation of the HUD-less picture: the reference for modes 3, 4, 5)
  baked   the UI drawn into the picture, nothing tagged, composition off (the plain interpolation with the UI in it: reference for mode 2)
  m1 m2 m3 m4 m5   REPRO_UI=<mode>, premultiplied UI texture
  m3s m5s          the same with straight alpha (REPRO_UI_STRAIGHT=1)
  f_<name>         a required tag withheld: no generated pictures are expected, f_<name>/expect.txt holds the log text to find
  ui.ui.bin, ui_s.ui.bin   the UI texture as tagged (REPRO_UI_DUMP), premultiplied / straight

What is checked per generated picture k (position t = k / (N + 1) between the game's previous and own frame), as max abs difference in 8-bit codes:
  mode 1   bit for bit the "baked" run (UI composition on with mode 1 is plain interpolation)
  mode 3   whole picture = the UI over the interpolation of the HUD-less picture (clean): out = ui.rgb + clean * (1 - a)    <= 2 codes
  mode 5   the same                                                                                                       <= 3 codes
  mode 4   outside the UI (a == 0) = clean interpolation                                                                   <= 1 code
           on UI pixels = the game's back buffer (the UI is taken from it)                                                 <= 1 code
           (the UI pixels over a changing picture show the back buffer's picture instead of the interpolated one: reported as "behind
           the UI", not a failure; mode 4 has no alpha to undo it with)
  mode 2   UI pixels = smoothstep(10 a) mix of the back buffer and the interpolation of the baked picture                  <= 2 codes
           outside the UI = baked interpolation                                                                            <= 2 codes
  every mode: the game's own picture (the last one) equals the baked run's, bit for bit.
Exit code 0 = every check passed.
"""
import argparse
import re
import sys

import numpy as np


HDR = False


def load(folder, k, w, h):
    """A shown picture as float rgba in 8-bit codes (R10G10B10A2 for --hdr: the 10-bit fields scaled to 0..255)."""
    if HDR:
        v = np.fromfile(f"{folder}/s.k{k}.bin", np.uint32).reshape(h, w)
        px = np.stack([v & 1023, (v >> 10) & 1023, (v >> 20) & 1023, np.full_like(v, 1023)], -1).astype(np.float64)
        return px * (255.0 / 1023.0)
    return np.fromfile(f"{folder}/s.k{k}.bin", np.uint8).reshape(h, w, 4).astype(np.float64)


def smoothstep01(x):
    x = np.clip(x, 0.0, 1.0)
    return x * x * (3.0 - 2.0 * x)


def pace(path):
    """Shown and game rate over the second half of the frames: the "pace: t=<ms> frame=F k=a/b" lines."""
    rows = []
    for line in open(path, errors="replace"):
        m = re.search(r"pace: t=([\d.]+) frame=(\d+) k=(\d+)/(\d+)", line)
        if m:
            rows.append((float(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))))
    if len(rows) < 20:
        return None
    frames = sorted({r[1] for r in rows})
    keep = set(frames[len(frames) // 2:])
    sel = [r for r in rows if r[1] in keep]
    span = (sel[-1][0] - sel[0][0]) / 1000.0
    firsts = [r[0] for r in sel if r[2] == 1]
    app_fps = (len(firsts) - 1) / ((firsts[-1] - firsts[0]) / 1000.0)
    gaps = np.diff([r[0] for r in sel])
    return dict(shown_fps=(len(sel) - 1) / span, app_fps=app_fps, gap_ms_mean=gaps.mean(), gap_ms_p95=float(np.percentile(gaps, 95)),
                gap_ms_max=gaps.max(), per_frame=sel[0][3])


def prof(path):
    last = None
    for line in open(path, errors="replace"):
        m = re.search(r"prof: GPU per run, head ([\d.]+) ms \(x(\d+)\), tail ([\d.]+) ms \(x(\d+)\)", line)
        if m:
            last = (float(m.group(1)), float(m.group(3)))
    return last


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("case", nargs="?")
    ap.add_argument("--gens", type=int, default=2)
    ap.add_argument("--w", type=int, default=1920)
    ap.add_argument("--h", type=int, default=1080)
    ap.add_argument("--hdr", action="store_true", help="the pictures are R10G10B10A2 (REPRO_HDR=1); the UI texture stays R8G8B8A8")
    ap.add_argument("--pace")
    ap.add_argument("--prof")
    a = ap.parse_args()
    if a.pace:
        r = pace(a.pace)
        print("no pace lines" if not r else " ".join(f"{k}={v:.2f}" for k, v in r.items()))
        return 0 if r else 1
    if a.prof:
        r = prof(a.prof)
        print("no prof line" if not r else f"head {r[0]:.2f} tail {r[1]:.2f}")
        return 0 if r else 1

    global HDR
    HDR = a.hdr
    W, H, N, d = a.w, a.h, a.gens, a.case
    fails = 0

    def check(name, got, limit, note=""):
        nonlocal fails
        ok = got <= limit
        fails += not ok
        print(f"    {name:<46s} max {got:6.2f} (limit {limit:g}) {'ok' if ok else 'FAIL'} {note}")

    ui = np.fromfile(f"{d}/ui.ui.bin", np.uint8).reshape(H, W, 4).astype(np.float64)
    uis = np.fromfile(f"{d}/ui_s.ui.bin", np.uint8).reshape(H, W, 4).astype(np.float64)
    alpha = ui[..., 3] / 255.0
    none, inui = alpha == 0, alpha > 0
    print(f"UI pixels {int(inui.sum())} of {W * H}, {N} generated pictures per game frame")
    real_baked = load(f"{d}/baked", N + 1, W, H)
    for run in ("m1", "m2", "m3", "m4", "m5", "m3s", "m5s"):
        print(f"  {run}")
        mode = int(run[1])
        straight = run.endswith("s")
        u = uis if straight else ui
        # the UI colour as premultiplied rgb, whichever way the texture holds it
        pm = (uis[..., :3] * alpha[..., None]) if straight else ui[..., :3]
        real = load(f"{d}/{run}", N + 1, W, H)
        check("the game's own picture = baked run's", np.abs(real - real_baked).max(), 0)
        for k in range(1, N + 1):
            g = load(f"{d}/{run}", k, W, H)[..., :3]
            c = load(f"{d}/clean", k, W, H)[..., :3]
            b = load(f"{d}/baked", k, W, H)[..., :3]
            t = f"t={k}/{N + 1}"
            if mode == 1:
                check(f"{t} = baked interpolation", np.abs(g - b).max(), 0)
            elif mode in (3, 5):
                e = pm + c * (1 - alpha[..., None])
                check(f"{t} whole picture vs UI over clean", np.abs(g - e).max(), 2 if mode == 3 else 3)
                check(f"{t} outside the UI vs clean", np.abs(g - c)[none].max(), 1, "(no tint)")
            elif mode == 4:
                check(f"{t} outside the UI vs clean", np.abs(g - c)[none].max(), 1, "(no tint)")
                check(f"{t} UI pixels vs back buffer", np.abs(g - real[..., :3])[inui].max(), 1)
                e = pm + c * (1 - alpha[..., None])
                err = np.abs(g - e).max(axis=-1)
                print(f"    {t} behind the UI (vs UI over clean): max {err[inui].max():.1f}, {(err[inui] > 2).sum()} px over 2 codes of {int(inui.sum())}")
            elif mode == 2:
                s = smoothstep01(10.0 * alpha)[..., None]
                e = b * (1 - s) + real[..., :3] * s
                check(f"{t} whole picture vs back buffer mix", np.abs(g - e).max(), 2)
                check(f"{t} outside the UI vs baked", np.abs(g - b)[none].max(), 2)
    print("FAIL" if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
