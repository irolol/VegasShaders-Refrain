#!/usr/bin/env python3
"""Static and optional offline-compile checker for Shader Model 3.0 headroom and define caps.

Checks:
1. All key SM 3.0 shader records fit inside kMaxEntries = 126 defines under DXVK profiles.
2. With `--compile`, invokes `build/template-compile/template_compile.exe --flow` on:
   - Default DXVK profile: SLS2000.pso, SLS2012.pso, SLS2035.pso, SLS2045.pso, PAR2000.pso, SLS2092.pso, WATER000.pso, WATER001.pso
   - Interior DXVK profile (--record interior): SLS2034.pso, SLS2035.pso, SLS2036.pso
   Asserts 0 compilation failures / 0 X4505 register overflows and prints instruction slot counts.

Run: py -3.10 -I tools/check_sm3_headroom.py [--compile] [--exe path]
"""
import argparse
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS_DIR = os.path.join(ROOT, "tests")
sys.path.insert(0, TESTS_DIR)
import template_defines as td  # noqa: E402

SHADERS_DIR = os.path.join(ROOT, "src", "hlsl", "NewVegas", "Shaders")
DEFAULT_EXE = os.path.join(ROOT, "build", "template-compile", "template_compile.exe")

# (label, record_name, mode, template_file_override_or_None, extra_defines)
MATRIX = [
    ("dxvk/SLS2000.pso", "SLS2000.pso", "default", None, []),
    ("dxvk/SLS2012.pso", "SLS2012.pso", "default", None, []),
    ("dxvk/SLS2035.pso", "SLS2035.pso", "default", None, []),
    ("dxvk/SLS2045.pso", "SLS2045.pso", "default", None, []),
    ("dxvk/PAR2000.pso", "PAR2000.pso", "default", None, []),
    ("dxvk/PAR2013.pso", "PAR2013.pso", "default", None, []),
    ("dxvk/PAR2021.pso", "PAR2021.pso", "default", None, []),
    ("dxvk/SKIN2007.pso", "SKIN2007.pso", "default", None, []),
    ("dxvk-interior/SLS2034.pso", "SLS2034.pso", "interior", None, []),
    ("dxvk-interior/SLS2035.pso", "SLS2035.pso", "interior", None, []),
    ("dxvk-interior/SLS2036.pso", "SLS2036.pso", "interior", None, []),
    ("dxvk/SLS2092.pso", None, "default", "TerrainTemplate.hlsl", ["PS", "TEX_COUNT=1"]),
    ("dxvk/WATER000.pso", None, "default", "WATER000.pso.hlsl", []),
    ("dxvk/WATER001.pso", None, "default", "WATER001.pso.hlsl", []),
]


def build_defines_for(settings, opt, rec_map, name, mode, extra):
    if name is not None:
        _, template, pairs, _ = rec_map[name]
        ov = td.overrides_for(mode, settings) if mode != "default" else ()
        d = td.build(settings, pairs, ov, opt)
        return template + ".hlsl", d.items, d.dropped
    # TerrainTemplate / standalone shader record: append global defines after template defines
    ov = ()
    dummy_pairs = []
    for item in extra:
        k, _, v = item.partition("=")
        dummy_pairs.append((k, v))
    d = td.build(settings, dummy_pairs, ov, opt)
    return None, d.items, d.dropped


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--compile", action="store_true", help="Compile all matrix shaders via template_compile.exe --flow")
    ap.add_argument("--exe", default=DEFAULT_EXE)
    args = ap.parse_args()

    s = td.Settings([], [])
    rec_map = {r[0]: r for r in td.records()}

    class Opt:
        reversed_depth = 1
        rt = 0
        runtime = "dxvk"
        native_manylamps = False
        dev = False
        displace_objects = False

    opt = Opt()
    violations: list[str] = []
    batch_lines: list[str] = []
    records_info: list[tuple[str, int]] = []

    for label, name, mode, tmpl_override, extra in MATRIX:
        tmpl_name, items, dropped = build_defines_for(s, opt, rec_map, name, mode, extra)
        tmpl_file = tmpl_override or tmpl_name
        src_path = os.path.join(SHADERS_DIR, tmpl_file)
        if not os.path.isfile(src_path):
            violations.append(f"{label}: missing shader source {src_path}")
            continue
        if dropped:
            violations.append(f"{label}: dropped defines past CAP={td.CAP}: {dropped}")
        if len(items) > td.CAP:
            violations.append(f"{label}: define count {len(items)} exceeds CAP={td.CAP}")
        records_info.append((label, len(items)))
        words = " ".join(f"{k}={v}" if v else k for k, v in items)
        batch_lines.append(f"{label}\tps_3_0\t{src_path}\t-\t{words}")

    print(f"check_sm3_headroom: {len(records_info)} records checked (CAP={td.CAP})")
    for label, n_def in records_info:
        print(f"  {label:28s} defines={n_def}/{td.CAP}")

    if args.compile:
        if not os.path.isfile(args.exe):
            violations.append(f"missing compiler binary {args.exe} (build tests/template_compile.vcxproj first)")
        else:
            os.makedirs(r"F:\VS-scratch", exist_ok=True)
            batch_path = r"F:\VS-scratch\sm3_headroom.batch.txt"
            with open(batch_path, "w", encoding="utf-8") as f:
                f.write("\n".join(batch_lines) + "\n")
            res = subprocess.run([args.exe, "--flow", "--batch", batch_path], capture_output=True, text=True)
            out = (res.stdout or "") + (res.stderr or "")
            for line in out.splitlines():
                if not line.strip():
                    continue
                print(" ", line)
                if " FAILED " in line or line.startswith("FAILED"):
                    violations.append(line.strip())
            if res.returncode != 0 and not any("FAILED" in v for v in violations):
                violations.append(f"template_compile exited with {res.returncode}")

    for v in violations:
        print("PROBLEM:", v)
    print("OK" if not violations else f"{len(violations)} problem(s)")
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
