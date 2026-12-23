#!/usr/bin/env python3
"""Local 4-scene bench canary runner for Vegas Shaders on F:\\NVR-bench.

Runs selected vanilla scenes via F:\\NVR-bench\\work\\bench\\deep-roadmap\\multirun\\run_slot.sh,
checks log_gate.py (--strict, optional --require-gpudriven) and shot_health.py,
and prints a concise pass/fail summary table.

Usage:
  py -3.10 -I tools/bench_canary.py [--tree VS-main] [--list install-check] [--only v-saloon,v-water1] [--dry-run]
"""
import argparse, glob, os, re, shlex, subprocess, sys, time

GIT_BASH = r"E:\Git\bin\bash.exe"
BENCH_WORK = r"F:\NVR-bench\work"
RUN_SLOT_SH = "bench/deep-roadmap/multirun/run_slot.sh"
DEFAULT_SNAPSHOT = "snap-mo2-20261120-2257"
DEFAULT_SCENES = ["v-saloon", "v-water1", "v-reflection1", "v-strip-night"]
MO2_LIVE_TOML = r"E:\Mod Organizer 2 (Archive)-6194-2-1-5 (1)\overwrite\NVSE\Plugins\VegasShaders.toml"
MO2_FALLBACK_TOML = r"E:\Mod Organizer 2 (Archive)-6194-2-1-5 (1)\mods\VegasShaders-1.1.0\NVSE\Plugins\VegasShaders.toml"
TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))


def pick_run_toml(explicit):
    if explicit:
        return explicit
    for p in (MO2_LIVE_TOML, MO2_FALLBACK_TOML):
        if os.path.isfile(p):
            return p
    return ""


def parse_result(output):
    wall = "-"
    run_dir = ""
    shots_dir = ""
    gate_line = ""
    shot_line = ""
    verdict = "FAIL"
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


def run_one(scene, args, run_toml):
    tag = f"canary-{int(time.time())}-{scene}"
    env_vars = [
        f"LOCKTAG={tag}",
        f"SLOT={args.slot}",
        "SLOT_NO_RETRY=1",
        f"SNAPSHOT={args.snapshot}",
        f"STRICT_GATE={1 if args.strict else 0}",
        f"REQUIRE_GPUDRIVEN={1 if args.require_gpudriven else 0}",
    ]
    if run_toml:
        env_vars.append(f"RUN_TOML={shlex.quote(run_toml.replace(chr(92), '/'))}")
    if args.extra_dir:
        env_vars.append(f"SLOT_EXTRA={shlex.quote(args.extra_dir.replace(chr(92), '/'))}")
    label = f"canary-{scene}"
    sh_cmd = (
        "cd /f/NVR-bench/work && "
        + " ".join(env_vars)
        + f" sh {RUN_SLOT_SH} {scene} {args.list} {label} {args.tree}"
    )
    if args.dry_run:
        print(f"[DRY-RUN] {GIT_BASH} -c \"{sh_cmd}\"")
        return {"scene": scene, "verdict": "DRY-RUN", "wall": "-", "gate": "-", "shots": "-", "run_dir": "-"}

    r = subprocess.run([GIT_BASH, "-c", sh_cmd], capture_output=True, text=True)
    combined = (r.stdout or "") + "\n" + (r.stderr or "")
    verdict, wall, run_dir, shots_dir, gate_line, shot_line = parse_result(combined)
    if r.returncode != 0 and verdict == "PASS":
        verdict = f"FAIL (rc={r.returncode})"

    if not gate_line and run_dir and os.path.isdir(run_dir):
        logs = sorted(glob.glob(os.path.join(run_dir, "VegasShaders_*.log")))
        if logs:
            cmd = [sys.executable, "-I", os.path.join(TOOLS_DIR, "log_gate.py"), logs[-1], logs[-1], "--strict"]
            if args.require_gpudriven:
                cmd.append("--require-gpudriven")
            d3d = os.path.join(run_dir, "FalloutNV_d3d9.log")
            if os.path.isfile(d3d):
                cmd += ["--d3d9-log", d3d]
            gr = subprocess.run(cmd, capture_output=True, text=True)
            gate_line = next((l for l in gr.stdout.splitlines() if l.startswith("GATE:")), f"rc={gr.returncode}")
    if not shot_line and shots_dir and os.path.isdir(shots_dir):
        sr = subprocess.run([sys.executable, "-I", os.path.join(TOOLS_DIR, "shot_health.py"), shots_dir], capture_output=True, text=True)
        shot_line = next((l for l in sr.stdout.splitlines() if l.startswith(("SHOTS:", "HEALTH:"))), f"rc={sr.returncode}")

    return {
        "scene": scene,
        "verdict": verdict,
        "wall": wall,
        "gate": gate_line or "-",
        "shots": shot_line or "-",
        "run_dir": run_dir or "-",
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tree", default="VS-main", help="Staged tree under F:\\NVR-bench\\work (default: VS-main)")
    ap.add_argument("--list", default="install-check", help="Shot list name without .txt (default: install-check)")
    ap.add_argument("--only", default="", help="Comma-separated scene subset")
    ap.add_argument("--slot", default="auto", help="Bench slot (default: auto)")
    ap.add_argument("--snapshot", default=DEFAULT_SNAPSHOT)
    ap.add_argument("--run-toml", default="")
    ap.add_argument("--extra", default="", help="Extra profile name (fov, pbr, fov+pbr) or directory path")
    ap.add_argument("--no-strict", dest="strict", action="store_false", default=True)
    ap.add_argument("--no-require-gpudriven", dest="require_gpudriven", action="store_false", default=True)
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    scenes = [s.strip() for s in a.only.split(",") if s.strip()] if a.only else list(DEFAULT_SCENES)
    run_toml = pick_run_toml(a.run_toml)
    a.extra_dir = ""
    if a.extra:
        prof = os.path.join(r"F:\NVR-bench\work\bench\extra-profiles", a.extra)
        a.extra_dir = prof if os.path.isdir(prof) else a.extra

    rows = [run_one(sc, a, run_toml) for sc in scenes]
    print("\n=== bench_canary summary ===")
    any_fail = False
    for r in rows:
        if r["verdict"] not in ("PASS", "DRY-RUN"):
            any_fail = True
        print(f"  {r['scene']:15s} | {r['wall']:6s} | {r['verdict']} | {r['gate']} | {r['shots']} | {r['run_dir']}")
    return 1 if any_fail else 0


if __name__ == "__main__":
    sys.exit(main())
