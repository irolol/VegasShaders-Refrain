"""Shader and health gate for a Vegas Shaders build (2026-11-28, upgraded 2026-12-05).

Compares two VegasShaders_*.log files (the previous build's and the new build's, same scene and settings) and fails when the new one has
a compile failure, a shader made again without a feature, a record that did not load, a [D3-FALLBACK] line, an INSTALL warning, an [ERROR],
a bindless/pipeline failure, or an OLD reflection shader hash that the old log did not have.
Optionally inspects the shader cache (<binary>.failed.hlsl) and DXVK's FalloutNV_d3d9.log.

usage: py -3.10 -I tools/log_gate.py <old.log> <new.log>
         [--old-cache <Cache dir>] [--new-cache <Cache dir>]
         [--strict] [--require-gpudriven] [--d3d9-log <FalloutNV_d3d9.log>]
exit 0 = passed; 1 = failed; 2 = bad arguments.
"""
import argparse
import os
import re
import sys

PATTERNS = [
    r"did not compile",
    r"\bX4505\b",
    r"error X\d{4}",
    r"made again without",
    r"did not load",
    r"compiled without it",
    r"deferred record only",
    r"\[D3-FALLBACK\]",
    r"out of temp registers",
    r"\bFAILED\b",
    r"failed to compile",
    r"INSTALL warning",
    r"Reflections shader files.*\bOLD\b",
    r"\[ERROR\]",
    r"DrawBindlessIndirectCount failed",
    r"buffer upload failed",
    r"could not be created",
    r"pipeline .* failed",
]
RX = re.compile("|".join(PATTERNS), re.I)

# Lines that match a pattern word but report zero failures.
IGNORE = re.compile(r"DEFERRED RENDERER [0-9]+ frames|[^0-9]0 did not load|[^0-9]0 failed", re.I)

D3D9_ERR_RX = re.compile(r"(?:^|\s)err:\s|\bVK_ERROR_|Validation Error", re.I)


def normalize(line):
    line = re.sub(r"^\[[^\]]*\]\s*", "", line.strip())
    line = re.sub(r"\(\s*\d+(\.\d+)? ms[^)]*\)", "", line)
    line = re.sub(r"\bf\d+\b", "f#", line)
    line = re.sub(r"0x[0-9A-Fa-f]+", "0x#", line)
    line = re.sub(r"\(known from an earlier start, or now\)", "", line)
    line = re.sub(r"known from an earlier start \(out of temp registers\): not compiled again", "(out of temp registers)", line)
    line = re.sub(r"this exact text did not compile at an earlier start \((X\d+)[^)]*\): not compiled again.*", r"did not compile (\1)", line)
    return re.sub(r"\s+", " ", line).strip()


def problems(path):
    out = {}
    prev = ""
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            if RX.search(raw) and not IGNORE.search(raw):
                n = normalize(raw)
                key = (prev + " -> " + n) if re.match(r"^error X\d+", n) else n
                out[key] = out.get(key, 0) + 1
            if not re.match(r"^\s*$", raw):
                prev = normalize(raw)[:160]
    return out


def failed_records(cache):
    found = set()
    for root, _, files in os.walk(cache):
        for fn in files:
            if fn.endswith(".failed.hlsl"):
                found.add(os.path.relpath(os.path.join(root, fn[:-len(".failed.hlsl")]), cache).replace("\\", "/"))
    return found


def summarize_health(new_log):
    dxvk_line = None
    refl_line = None
    gpu_init_line = None
    refl_cube_line = None
    install_warnings = []
    error_lines = []
    with open(new_log, encoding="utf-8", errors="replace") as f:
        for raw in f:
            s = raw.strip()
            if "DxvkLoader:" in s and "loaded" in s:
                dxvk_line = normalize(s)
            if "Reflections shader files" in s:
                refl_line = normalize(s)
            if "GpuDrivenWorld: initialized" in s:
                gpu_init_line = normalize(s)
            if "GpuDrivenWorld: ReflCube pass active" in s:
                refl_cube_line = normalize(s)
            if "INSTALL warning" in s:
                install_warnings.append(normalize(s))
            if "[ERROR]" in s:
                error_lines.append(normalize(s))
    return {
        "dxvk": dxvk_line,
        "refl_files": refl_line,
        "gpu_init": gpu_init_line,
        "refl_cube": refl_cube_line,
        "install_warnings": install_warnings,
        "errors": error_lines,
    }


def scan_d3d9_log(path):
    hits = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            if D3D9_ERR_RX.search(raw):
                hits.append(raw.strip())
    return hits


def parse_args(argv):
    ap = argparse.ArgumentParser(description="Compare VegasShaders logs and check build health.")
    ap.add_argument("old_log")
    ap.add_argument("new_log")
    ap.add_argument("--old-cache", dest="old_cache", default=None)
    ap.add_argument("--new-cache", dest="new_cache", default=None)
    ap.add_argument("--strict", action="store_true", help="Fail on any INSTALL warning, [ERROR], or OLD reflection shader hash in new_log")
    ap.add_argument("--require-gpudriven", action="store_true", help="Fail if GpuDrivenWorld: initialized is missing from new_log")
    ap.add_argument("--d3d9-log", dest="d3d9_log", default=None, help="Optional FalloutNV_d3d9.log path to check for DXVK/Vulkan errors")
    return ap.parse_args(argv)


def main(argv):
    try:
        args = parse_args(argv)
    except SystemExit as e:
        return int(e.code) if e.code else 2

    if not os.path.isfile(args.old_log) or not os.path.isfile(args.new_log):
        print(f"ERROR: missing log file ({args.old_log} or {args.new_log})", file=sys.stderr)
        return 2

    old, new = problems(args.old_log), problems(args.new_log)
    added = sorted(k for k in new if k not in old)
    gone = sorted(k for k in old if k not in new)
    bad = bool(added)
    print(f"old: {sum(old.values())} problem lines ({len(old)} kinds) | new: {sum(new.values())} ({len(new)} kinds)")
    for k in added:
        print("NEW   ", k)
    for k in gone:
        print("gone  ", k)

    if args.new_cache:
        nf = failed_records(args.new_cache)
        of = failed_records(args.old_cache) if args.old_cache else set()
        for r in sorted(nf - of):
            print("NEW failed record (cache):", r)
            bad = True
        for r in sorted(of - nf):
            print("gone failed record (cache):", r)

    health = summarize_health(args.new_log)
    print("HEALTH SUMMARY:")
    print("  DxvkLoader:", health["dxvk"] or "(not logged)")
    if health["refl_files"]:
        refl_status = "all this build's" if "all this build's" in health["refl_files"] else health["refl_files"]
    else:
        refl_status = "(not logged)"
    print("  Reflections shaders:", refl_status)
    print("  GpuDrivenWorld:", health["gpu_init"] or "(not initialized)")
    if health["refl_cube"]:
        print("  GpuDrivenWorld ReflCube:", health["refl_cube"])
    print(f"  INSTALL warnings: {len(health['install_warnings'])} | [ERROR] lines: {len(health['errors'])}")

    if args.strict:
        if health["install_warnings"]:
            print("STRICT FAIL: INSTALL warnings present in new log")
            for w in health["install_warnings"]:
                print(" ", w)
            bad = True
        if health["errors"]:
            print("STRICT FAIL: [ERROR] lines present in new log")
            for e in health["errors"]:
                print(" ", e)
            bad = True
        if health["refl_files"] and ("all this build's" not in health["refl_files"] or re.search(r"\bOLD\b", health["refl_files"])):
            print("STRICT FAIL: Reflections shader files not all this build's")
            bad = True

    if args.require_gpudriven and not health["gpu_init"]:
        print("FAIL: --require-gpudriven set, but GpuDrivenWorld: initialized not found in new log")
        bad = True

    if args.d3d9_log:
        if not os.path.isfile(args.d3d9_log):
            print(f"ERROR: d3d9 log not found: {args.d3d9_log}", file=sys.stderr)
            return 2
        d3_errs = scan_d3d9_log(args.d3d9_log)
        print(f"  DXVK d3d9 log errors: {len(d3_errs)}")
        for e in d3_errs[:10]:
            print(" ", e)
        if d3_errs:
            bad = True

    print("GATE:", "FAIL" if bad else "PASS")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
