#!/usr/bin/env python3
"""RenderScale < 1.0 regression bench runner for Vegas Shaders on F:\\NVR-bench.

Generates a temporary TOML overriding `[Shaders.TAA.FSR] RenderScale` (preserving all other
settings from `--run-toml` or live MO2), runs selected scenes via `run_slot.sh`, and enforces
`log_gate.py --strict` and `shot_health.py` (seam, NaN/Inf, black frame checks).

Usage:
  py -3.10 -I tools/bench_renderscale.py [--tree VS-audit-p13] [--scales 0.67] [--only v-saloon,v-water1,v-strip-night]
"""
import argparse
import glob
import os
import re
import shlex
import subprocess
import sys
import time

GIT_BASH = r"E:\Git\bin\bash.exe"
RUN_SLOT_SH = "bench/deep-roadmap/multirun/run_slot.sh"
DEFAULT_SNAPSHOT = "snap-mo2-20261120-2257"
DEFAULT_SCENES = ["v-saloon", "v-water1", "v-strip-night"]
MO2_LIVE_TOML = r"E:\Mod Organizer 2 (Archive)-6194-2-1-5 (1)\overwrite\NVSE\Plugins\VegasShaders.toml"
MO2_FALLBACK_TOML = r"E:\Mod Organizer 2 (Archive)-6194-2-1-5 (1)\mods\VegasShaders-1.1.0\NVSE\Plugins\VegasShaders.toml"
TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
SCRATCH_DIR = r"F:\VS-scratch"


def pick_run_toml(explicit: str) -> str:
    if explicit:
        return explicit
    for p in (MO2_LIVE_TOML, MO2_FALLBACK_TOML):
        if os.path.isfile(p):
            return p
    return ""


def make_renderscale_toml(base_toml: str, scale: float) -> str:
    os.makedirs(SCRATCH_DIR, exist_ok=True)
    text = open(base_toml, encoding="utf-8", errors="replace").read() if base_toml else ""
    lines = text.splitlines(keepends=True)
    out: list[str] = []
    sec = None
    wrote_key = False
    wrote_enabled = False
    found_sec = False
    for line in lines:
        m_sec = re.match(r"^\s*\[([^\]]+)\]", line)
        if m_sec:
            if sec == "Shaders.TAA.FSR":
                if not wrote_enabled:
                    out.append("Enabled = true\n")
                    wrote_enabled = True
                if not wrote_key:
                    out.append(f"RenderScale = {scale:.2f}\n")
                    wrote_key = True
            sec = m_sec.group(1).strip()
            if sec == "Shaders.TAA.FSR":
                found_sec = True
            out.append(line)
            continue
        if sec == "Shaders.TAA.FSR" and re.match(r"^\s*Enabled\s*=", line):
            out.append("Enabled = true\n")
            wrote_enabled = True
            continue
        if sec == "Shaders.TAA.FSR" and re.match(r"^\s*RenderScale\s*=", line):
            out.append(f"RenderScale = {scale:.2f}\n")
            wrote_key = True
            continue
        out.append(line)
    if not found_sec:
        out.append(f"\n[Shaders.TAA.FSR]\nEnabled = true\nRenderScale = {scale:.2f}\n")
    elif sec == "Shaders.TAA.FSR":
        if not wrote_enabled:
            out.append("Enabled = true\n")
        if not wrote_key:
            out.append(f"RenderScale = {scale:.2f}\n")
    out_path = os.path.join(SCRATCH_DIR, f"bench-renderscale-{int(round(scale * 100))}.toml")
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.writelines(out)
    return out_path


def parse_result(output: str):
    wall, run_dir, shots_dir, gate_line, shot_line, verdict = "-", "", "", "", "", "FAIL"
    for line in output.splitlines():
        m_w = re.search(r"WALL:\s*(\d+\s*s)", line)
        if m_w:
            wall = m_w.group(1)
        if line.startswith("GATE:"):
            gate_line = line
        elif line.startswith(("SHOTS:", "HEALTH:")):
            shot_line = line
        elif line.startswith("RESULT:"):
            if "RESULT: FAILED" in line or "RESULT: WAIT" in line:
                verdict = line
            else:
                parts = line.split()
                if len(parts) >= 3:
                    run_dir, shots_dir = parts[1], parts[2]
                verdict = "PASS"
    return verdict, wall, run_dir, shots_dir, gate_line, shot_line


def run_one(scene: str, scale: float, scale_toml: str, args) -> dict:
    tag = f"rscale-{int(round(scale * 100))}-{int(time.time())}-{scene}"
    env_vars = [
        f"LOCKTAG={tag}",
        f"SLOT={args.slot}",
        "SLOT_NO_RETRY=1",
        f"SNAPSHOT={args.snapshot}",
        f"STRICT_GATE={1 if args.strict else 0}",
        f"REQUIRE_GPUDRIVEN={1 if args.require_gpudriven else 0}",
        f"RUN_TOML={shlex.quote(scale_toml.replace(chr(92), '/'))}",
    ]
    label = f"rscale{int(round(scale * 100))}-{scene}"
    sh_cmd = (
        "cd /f/NVR-bench/work && "
        + " ".join(env_vars)
        + f" sh {RUN_SLOT_SH} {scene} {args.list} {label} {args.tree}"
    )
    if args.dry_run:
        print(f"[DRY-RUN] {GIT_BASH} -c \"{sh_cmd}\"")
        return {"scene": scene, "scale": scale, "verdict": "DRY-RUN", "wall": "-", "gate": "-", "shots": "-", "run_dir": "-", "shots_dir": "-"}

    r = subprocess.run([GIT_BASH, "-c", sh_cmd], capture_output=True, text=True)
    combined = (r.stdout or "") + "\n" + (r.stderr or "")
    verdict, wall, run_dir, shots_dir, gate_line, shot_line = parse_result(combined)
    if r.returncode != 0 and verdict == "PASS":
        verdict = f"FAIL (rc={r.returncode})"

    if not gate_line and run_dir and os.path.isdir(run_dir):
        logs = sorted(glob.glob(os.path.join(run_dir, "VegasShaders_*.log")))
        if logs:
            cmd = [sys.executable, "-I", os.path.join(TOOLS_DIR, "log_gate.py"), logs[-1], logs[-1]]
            if args.strict:
                cmd.append("--strict")
            if args.require_gpudriven:
                cmd.append("--require-gpudriven")
            d3d = os.path.join(run_dir, "FalloutNV_d3d9.log")
            if os.path.isfile(d3d):
                cmd += ["--d3d9-log", d3d]
            gr = subprocess.run(cmd, capture_output=True, text=True)
            gate_line = next((l for l in gr.stdout.splitlines() if l.startswith("GATE:")), f"rc={gr.returncode}")
            if gr.returncode != 0 and verdict == "PASS":
                verdict = "FAIL (log_gate)"
    if not shot_line and shots_dir and os.path.isdir(shots_dir):
        sr = subprocess.run([sys.executable, "-I", os.path.join(TOOLS_DIR, "shot_health.py"), shots_dir], capture_output=True, text=True)
        shot_line = next((l for l in sr.stdout.splitlines() if l.startswith(("SHOTS:", "HEALTH:"))), f"rc={sr.returncode}")
        if sr.returncode != 0 and verdict == "PASS":
            verdict = "FAIL (shot_health)"

    return {
        "scene": scene,
        "scale": scale,
        "verdict": verdict,
        "wall": wall,
        "gate": gate_line or "-",
        "shots": shot_line or "-",
        "run_dir": run_dir or "-",
        "shots_dir": shots_dir or "-",
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tree", default="VS-main", help="Staged tree under F:\\NVR-bench\\work")
    ap.add_argument("--list", default="install-check", help="Shot list name without .txt")
    ap.add_argument("--only", default="", help="Comma-separated scene subset")
    ap.add_argument("--scales", default="0.67", help="Comma-separated RenderScale values (e.g. 0.67 or 0.50,0.67)")
    ap.add_argument("--slot", default="auto")
    ap.add_argument("--snapshot", default=DEFAULT_SNAPSHOT)
    ap.add_argument("--run-toml", default="")
    ap.add_argument("--no-strict", dest="strict", action="store_false", default=True)
    ap.add_argument("--no-require-gpudriven", dest="require_gpudriven", action="store_false", default=True)
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    scenes = [s.strip() for s in a.only.split(",") if s.strip()] if a.only else list(DEFAULT_SCENES)
    scales = [float(x.strip()) for x in a.scales.split(",") if x.strip()]
    base_toml = pick_run_toml(a.run_toml)

    rows = []
    for sc_val in scales:
        scale_toml = make_renderscale_toml(base_toml, sc_val)
        for scene in scenes:
            rows.append(run_one(scene, sc_val, scale_toml, a))

    print("\n=== bench_renderscale summary ===")
    any_fail = False
    for r in rows:
        if r["verdict"] not in ("PASS", "DRY-RUN"):
            any_fail = True
        print(
            f"  scale={r['scale']:.2f} | {r['scene']:15s} | {r['wall']:6s} | {r['verdict']} | "
            f"{r['gate']} | {r['shots']} | shots={r['shots_dir']}"
        )
    return 1 if any_fail else 0


if __name__ == "__main__":
    sys.exit(main())
