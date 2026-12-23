"""Validate bench PNG screenshots for black/whiteout frames and sky-per-shot.json fairness (2026-12-05).

usage: py -3.10 -I tools/shot_health.py <shots_dir_A> [<shots_dir_B>] [--max-hour-diff 0.05]
exit 0 = all shots healthy (and fair if two runs compared); 1 = BLACK/WHITEOUT/UNFAIR found; 2 = bad arguments.
"""
import argparse
import glob
import json
import os
import re
import sys

import numpy as np
from PIL import Image


def slug_from_png(fn):
    base = os.path.splitext(os.path.basename(fn))[0]
    m = re.match(r"^NeonSelfTest_\d{2}-\d{2}-\d{2}_(?:ab_)?\d+_(.+)$", base)
    return m.group(1) if m else base


def check_dir(shots_dir):
    pngs = sorted(glob.glob(os.path.join(shots_dir, "*.png")))
    results = {}
    any_bad = False
    print(f"\n=== Shot Health: {shots_dir} ({len(pngs)} PNGs) ===")
    if not pngs:
        print("FAIL: no PNG files found")
        return results, True
    for p in pngs:
        img = np.asarray(Image.open(p).convert("RGB"), dtype=np.float32)
        h, w = img.shape[:2]
        luma = 0.2126 * img[:, :, 0] + 0.7152 * img[:, :, 1] + 0.0722 * img[:, :, 2]
        mean_l = float(luma.mean())
        mn = float(luma.min())
        mx = float(luma.max())
        white_frac = float(np.mean(np.all(img >= 254.0, axis=2)))
        status = "OK"
        if mean_l < 2.0:
            status = "BLACK"
            any_bad = True
        elif mean_l > 250.0 or white_frac > 0.50:
            status = "WHITEOUT"
            any_bad = True
        slug = slug_from_png(p)
        results[slug] = (os.path.basename(p), w, h, mean_l, mn, mx, status)
        print(f"  [{status:8s}] {os.path.basename(p)} ({w}x{h}) luma mean={mean_l:6.2f} min={mn:5.1f} max={mx:5.1f}")
    return results, any_bad


def load_sky(shots_dir):
    p = os.path.join(shots_dir, "sky-per-shot.json")
    if not os.path.isfile(p):
        return {}
    data = json.load(open(p, encoding="utf-8"))
    if isinstance(data, dict) and "shots" in data:
        rows = data["shots"]
    elif isinstance(data, list):
        rows = data
    else:
        return {}
    return {r.get("shot"): r for r in rows if isinstance(r, dict) and r.get("shot")}


def main(argv):
    ap = argparse.ArgumentParser(description="Check bench screenshot luma health and weather/hour fairness.")
    ap.add_argument("shots_a")
    ap.add_argument("shots_b", nargs="?", default=None)
    ap.add_argument("--max-hour-diff", type=float, default=0.05)
    args = ap.parse_args(argv)

    if not os.path.isdir(args.shots_a) or (args.shots_b and not os.path.isdir(args.shots_b)):
        print("ERROR: shots folder does not exist", file=sys.stderr)
        return 2

    _, bad_a = check_dir(args.shots_a)
    bad_b = False
    unfair = False

    if args.shots_b:
        _, bad_b = check_dir(args.shots_b)
        sky_a = load_sky(args.shots_a)
        sky_b = load_sky(args.shots_b)
        print("\n=== Sky Fairness (A vs B) ===")
        if not sky_a or not sky_b:
            print("  (sky-per-shot.json missing in one or both folders)")
        else:
            common = [s for s in sky_a if s in sky_b]
            for s in common:
                ra, rb = sky_a[s], sky_b[s]
                wa, wb = ra.get("weather"), rb.get("weather")
                ha, hb = ra.get("hour"), rb.get("hour")
                dh = abs(float(ha) - float(hb)) if (ha is not None and hb is not None) else 0.0
                fair = (wa == wb) and (dh <= args.max_hour_diff)
                tag = "FAIR" if fair else "UNFAIR"
                if not fair:
                    unfair = True
                print(f"  [{tag:6s}] {s}: A=({wa}, {ha}) vs B=({wb}, {hb}) dh={dh:.3f}")

    failed = bad_a or bad_b or unfair
    print("\nHEALTH:", "FAIL" if failed else "PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
