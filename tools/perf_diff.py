"""Compare Vegas Shaders GPU/CPU/DXVK PROFILE sections between two bench runs (2026-12-05).

Parses GPU PROFILE, CPU PROFILE, and DXVK PROFILE lines from two VegasShaders_*.log files, computes
per-pass medians (skipping the first warmup window when >= 2 windows are recorded), optionally slices
to frames between two shot slugs, and checks neutral control passes for background GPU contention.

usage: py -3.10 -I tools/perf_diff.py <logA> <logB> [--after-shot <slug>] [--before-shot <slug>]
         [--filter <substr>] [--min-delta <ms>] [--max-rows <N>] [--json]
exit 0 = completed; 2 = bad arguments or no matching profile lines.
"""
import argparse
import json
import os
import re
import statistics
import sys

SHOT_RX = re.compile(r"SETTING SHOTS\b.*?:\s+shot\s+'([^']+)'\s+captured at frame\s+(\d+)")
GPU_RX = re.compile(
    r"^\[[^\]]+\s+f(\d+)\]\s+GPU PROFILE\s+(.+?)\s+avg\s+([0-9.]+)\s+ms\b.*?\bp50\s+([0-9.]+)"
)
CPU_RX = re.compile(
    r"^\[[^\]]+\s+f(\d+)\]\s+CPU PROFILE\s+(.+?)\s+avg\s+([0-9.]+)\s+ms\b"
)
DXVK_RX = re.compile(
    r"^\[[^\]]+\s+f(\d+)\]\s+DXVK PROFILE frame\s+([0-9.]+)\s+ms\b"
    r"(?:.*?outside D3D9\s+([0-9.]+),\s*inside D3D9\s+([0-9.]+)\s*=\s*DXVK work\s+([0-9.]+))?"
    r"(?:.*?DXVK thread busy\s+([0-9.]+))?"
    r"(?:.*?GPU busy\s+([0-9.]+))?"
    r"(?:.*?draws\s+([0-9.]+),\s*render passes\s+([0-9.]+),\s*barriers\s+([0-9.]+),\s*submits\s+([0-9.]+))?"
)

CONTROL_PASSES = (
    "Depth combine",
    "Skin scattering",
    "Sky dither",
    "Bloom",
    "TAA",
    "FSR",
    "DLSS",
    "Post chain (CPU)",
)


def parse_log(path, after_shot=None, before_shot=None):
    lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    shot_frames = {}
    for ln in lines:
        m = SHOT_RX.search(ln)
        if m:
            shot_frames[m.group(1)] = int(m.group(2))

    min_f = shot_frames.get(after_shot, -1) if after_shot else -1
    max_f = shot_frames.get(before_shot, 10**9) if before_shot else 10**9

    gpu_avg = {}
    gpu_p50 = {}
    cpu_avg = {}
    dxvk = {
        "frame_ms": [],
        "outside_d3d9_ms": [],
        "inside_d3d9_ms": [],
        "dxvk_work_ms": [],
        "dxvk_thread_ms": [],
        "gpu_busy_ms": [],
        "draws": [],
        "render_passes": [],
        "barriers": [],
        "submits": [],
    }

    for ln in lines:
        m = GPU_RX.match(ln)
        if m:
            f = int(m.group(1))
            if min_f <= f <= max_f:
                name = m.group(2).strip()
                gpu_avg.setdefault(name, []).append(float(m.group(3)))
                gpu_p50.setdefault(name, []).append(float(m.group(4)))
            continue

        m = CPU_RX.match(ln)
        if m:
            f = int(m.group(1))
            if min_f <= f <= max_f:
                name = m.group(2).strip()
                cpu_avg.setdefault(name, []).append(float(m.group(3)))
            continue

        m = DXVK_RX.match(ln)
        if m:
            f = int(m.group(1))
            if min_f <= f <= max_f:
                dxvk["frame_ms"].append(float(m.group(2)))
                if m.group(3):
                    dxvk["outside_d3d9_ms"].append(float(m.group(3)))
                    dxvk["inside_d3d9_ms"].append(float(m.group(4)))
                    dxvk["dxvk_work_ms"].append(float(m.group(5)))
                if m.group(6):
                    dxvk["dxvk_thread_ms"].append(float(m.group(6)))
                if m.group(7):
                    dxvk["gpu_busy_ms"].append(float(m.group(7)))
                if m.group(8):
                    dxvk["draws"].append(float(m.group(8)))
                    dxvk["render_passes"].append(float(m.group(9)))
                    dxvk["barriers"].append(float(m.group(10)))
                    dxvk["submits"].append(float(m.group(11)))

    def agg_map(raw_map):
        out = {}
        for k, vals in raw_map.items():
            trimmed = vals[1:] if len(vals) >= 2 else vals
            out[k] = statistics.median(trimmed) if trimmed else None
        return out

    dxvk_med = {}
    for k, vals in dxvk.items():
        if vals:
            trimmed = vals[1:] if len(vals) >= 2 else vals
            dxvk_med[k] = statistics.median(trimmed)

    return {
        "shots": shot_frames,
        "gpu_avg": agg_map(gpu_avg),
        "gpu_p50": agg_map(gpu_p50),
        "cpu_avg": agg_map(cpu_avg),
        "dxvk": dxvk_med,
    }


def pct_str(a, b):
    if a is None or b is None or abs(a) < 1e-6:
        return "   n/a"
    p = ((b - a) / a) * 100.0
    return f"{p:+6.1f}%"


def check_contention(a_data, b_data):
    shifts = []
    for key in CONTROL_PASSES:
        va = a_data["gpu_avg"].get(key)
        if va is None:
            va = a_data["cpu_avg"].get(key)
        vb = b_data["gpu_avg"].get(key)
        if vb is None:
            vb = b_data["cpu_avg"].get(key)
        if va is None or vb is None or va <= 0.0:
            continue
        delta = vb - va
        pct = (delta / va) * 100.0
        if abs(pct) > 10.0 and abs(delta) > 0.05:
            shifts.append((key, va, vb, delta, pct))
    pos = [s for s in shifts if s[3] > 0.0]
    neg = [s for s in shifts if s[3] < 0.0]
    if len(pos) >= 3:
        return pos
    if len(neg) >= 3:
        return neg
    return []


def print_table(title, rows, cols):
    print(f"\n=== {title} ===")
    if not rows:
        print("(none)")
        return
    print(" | ".join(c[0].ljust(c[1]) for c in cols))
    print("-+-".join("-" * c[1] for c in cols))
    for r in rows:
        print(" | ".join(str(val).ljust(c[1]) if idx == 0 else str(val).rjust(c[1]) for idx, (c, val) in enumerate(zip(cols, r))))


def main(argv):
    ap = argparse.ArgumentParser(description="Compare VegasShaders GPU/CPU/DXVK profile metrics between two logs.")
    ap.add_argument("log_a")
    ap.add_argument("log_b")
    ap.add_argument("--after-shot", default=None, help="Only include profile samples at or after this shot slug")
    ap.add_argument("--before-shot", default=None, help="Only include profile samples at or before this shot slug")
    ap.add_argument("--filter", default=None, help="Case-insensitive substring filter on pass name")
    ap.add_argument("--min-delta", type=float, default=0.0, help="Minimum |delta ms| to include in GPU/CPU tables")
    ap.add_argument("--max-rows", type=int, default=40, help="Max rows per GPU/CPU table")
    ap.add_argument("--json", action="store_true", help="Output structured JSON")
    args = ap.parse_args(argv)

    if not os.path.isfile(args.log_a) or not os.path.isfile(args.log_b):
        print("ERROR: missing log file", file=sys.stderr)
        return 2

    a_data = parse_log(args.log_a, args.after_shot, args.before_shot)
    b_data = parse_log(args.log_b, args.after_shot, args.before_shot)

    if not a_data["gpu_avg"] and not a_data["cpu_avg"] and not a_data["dxvk"]:
        print("ERROR: no GPU/CPU/DXVK PROFILE lines found in logA", file=sys.stderr)
        return 2
    if not b_data["gpu_avg"] and not b_data["cpu_avg"] and not b_data["dxvk"]:
        print("ERROR: no GPU/CPU/DXVK PROFILE lines found in logB", file=sys.stderr)
        return 2

    contention = check_contention(a_data, b_data)

    if args.json:
        print(json.dumps({
            "logA": args.log_a,
            "logB": args.log_b,
            "dxvkA": a_data["dxvk"],
            "dxvkB": b_data["dxvk"],
            "gpuA": a_data["gpu_avg"],
            "gpuB": b_data["gpu_avg"],
            "cpuA": a_data["cpu_avg"],
            "cpuB": b_data["cpu_avg"],
            "contention_warning": contention,
        }, indent=2))
        return 0

    flt = args.filter.lower() if args.filter else None

    dxvk_keys = [
        ("frame_ms", "DXVK frame (ms)", ".2f"),
        ("outside_d3d9_ms", "Outside D3D9 (ms)", ".2f"),
        ("inside_d3d9_ms", "Inside D3D9 (ms)", ".2f"),
        ("dxvk_work_ms", "DXVK work (ms)", ".2f"),
        ("dxvk_thread_ms", "DXVK thread busy (ms)", ".2f"),
        ("gpu_busy_ms", "GPU busy (ms)", ".2f"),
        ("draws", "Draws / frame", ".0f"),
        ("render_passes", "Render passes / frame", ".0f"),
        ("barriers", "Barriers / frame", ".0f"),
        ("submits", "Submits / frame", ".1f"),
    ]
    dxvk_rows = []
    for k, label, fmt in dxvk_keys:
        va = a_data["dxvk"].get(k)
        vb = b_data["dxvk"].get(k)
        if va is None and vb is None:
            continue
        sa = f"{va:{fmt}}" if va is not None else "n/a"
        sb = f"{vb:{fmt}}" if vb is not None else "n/a"
        d = (vb - va) if (va is not None and vb is not None) else None
        sd = f"{d:+{fmt}}" if d is not None else "n/a"
        dxvk_rows.append((label, sa, sb, sd, pct_str(va, vb)))
    print_table("DXVK Frame Summary", dxvk_rows, [("Metric", 22), ("Run A", 9), ("Run B", 9), ("Delta", 9), ("Delta%", 7)])

    def build_pass_rows(map_a, map_b, p50_a=None, p50_b=None):
        names = sorted(set(map_a.keys()) | set(map_b.keys()))
        items = []
        for n in names:
            if flt and flt not in n.lower():
                continue
            va = map_a.get(n)
            vb = map_b.get(n)
            d = (vb - va) if (va is not None and vb is not None) else ((vb or 0.0) - (va or 0.0))
            if abs(d) < args.min_delta:
                continue
            items.append((abs(d), n, va, vb, d))
        items.sort(key=lambda x: (-x[0], x[1]))
        rows = []
        for _, n, va, vb, d in items[:args.max_rows]:
            sa = f"{va:.4f}" if va is not None else "n/a"
            sb = f"{vb:.4f}" if vb is not None else "n/a"
            sd = f"{d:+.4f}"
            if p50_a is not None:
                pa = p50_a.get(n)
                pb = p50_b.get(n)
                spa = f"{pa:.4f}" if pa is not None else "n/a"
                spb = f"{pb:.4f}" if pb is not None else "n/a"
                rows.append((n[:40], sa, sb, sd, pct_str(va, vb), spa, spb))
            else:
                rows.append((n[:40], sa, sb, sd, pct_str(va, vb)))
        return rows

    gpu_rows = build_pass_rows(a_data["gpu_avg"], b_data["gpu_avg"], a_data["gpu_p50"], b_data["gpu_p50"])
    print_table(
        "GPU Pass Diff (sorted by |delta|)",
        gpu_rows,
        [("Pass", 40), ("A avg", 8), ("B avg", 8), ("Delta", 9), ("Delta%", 7), ("A p50", 8), ("B p50", 8)],
    )

    cpu_rows = build_pass_rows(a_data["cpu_avg"], b_data["cpu_avg"])
    print_table(
        "CPU Pass Diff (sorted by |delta|)",
        cpu_rows,
        [("Section", 40), ("A avg", 8), ("B avg", 8), ("Delta", 9), ("Delta%", 7)],
    )

    if contention:
        print("\nCONTENTION WARNING: neutral passes shifted together; re-run alone!")
        for name, va, vb, d, pct in contention:
            print(f"  {name}: {va:.4f} -> {vb:.4f} ms ({d:+.4f} ms, {pct:+.1f}%)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
