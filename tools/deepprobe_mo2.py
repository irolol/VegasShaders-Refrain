"""Performance probe live report -> cost per MO2 mod.

Reads one live-mode report folder written by Vegas Shaders' Help > Performance probe (VegasShaders-Logs\\DeepProbe_Live_<time>\\:
modules.csv, script_plugins.csv, spikes.csv, frames.csv) and an MO2 instance, works out which enabled MO2 mod supplies each DLL and
each .esp/.esm (the winning one in the profile's priority order; MO2's overwrite folder wins over all) and prints a table per MO2 mod.
Standard library only. See docs/TOOLS.md "Performance probe".

    py -3.10 -I tools\\deepprobe_mo2.py [<report folder>] --mo2 <MO2 folder> [--profile <name>] [--logs <folder>] [--top N] [--out file.txt]
    py -3.10 -I tools\\deepprobe_mo2.py --diff <runA> <runB> [--top N] [--out file.txt]

--mo2 may also come from the environment variable VS_MO2. Without --profile, MO2's selected profile (ModOrganizer.ini) is used.
Without a report folder, the newest DeepProbe_Live_* folder in --logs (default: <game folder from ModOrganizer.ini>\\VegasShaders-Logs)
is used.
"""
import argparse
import csv
import os
import re
import sys


def read_csv(path):
    if not os.path.isfile(path):
        return []
    with open(path, newline="", encoding="utf-8", errors="replace") as f:
        return list(csv.DictReader(line for line in f if not line.startswith("#")))


def mo2_ini_value(mo2, key):
    """A [General] value of ModOrganizer.ini, with MO2's @ByteArray(...) wrapper removed."""
    path = os.path.join(mo2, "ModOrganizer.ini")
    if not os.path.isfile(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith(key + "="):
                value = line.split("=", 1)[1].strip()
                m = re.match(r"@ByteArray\((.*)\)$", value)
                value = m.group(1) if m else value
                return value.replace("\\\\", "\\").replace("/", "\\")
    return None


def enabled_mods(mo2, profile):
    """Enabled mods, lowest priority first (modlist.txt lists the highest priority first)."""
    path = os.path.join(mo2, "profiles", profile, "modlist.txt")
    mods = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\r\n")
            if line.startswith("+"):
                mods.append(line[1:])
    mods.reverse()
    return mods


class ModIndex:
    def __init__(self, mo2, profile):
        self.root = os.path.join(mo2, "mods")
        self.overwrite = os.path.join(mo2, "overwrite")
        self.mods = enabled_mods(mo2, profile)
        self.cache = {}

    def owner(self, rel_paths):
        """Highest-priority enabled mod that has any of rel_paths; the overwrite folder wins over all."""
        key = tuple(p.lower() for p in rel_paths)
        if key in self.cache:
            return self.cache[key]
        hit = None
        if any(os.path.exists(os.path.join(self.overwrite, rel)) for rel in rel_paths):
            hit = "(MO2 overwrite)"
        else:
            for mod in reversed(self.mods):
                base = os.path.join(self.root, mod)
                if any(os.path.exists(os.path.join(base, rel)) for rel in rel_paths):
                    hit = mod
                    break
        self.cache[key] = hit
        return hit

    def for_module(self, name, path):
        low = path.lower()
        marker = os.path.join(self.root, "").lower()
        if low.startswith(marker):			# the real path inside the mods folder
            return path[len(marker):].split("\\", 1)[0]
        if "\\windows\\" in low:
            return None
        rel = None
        m = re.search(r"\\data\\(.*)$", path, re.IGNORECASE)	# the game's virtual path: Data\NVSE\Plugins\x.dll and the like
        if m:
            rel = m.group(1)
        candidates = [os.path.join("NVSE", "Plugins", name), name, os.path.join("root", name)]
        if rel:
            candidates.insert(0, rel)
        return self.owner(candidates)

    def for_plugin(self, name):
        if not name or name.startswith("[") or name.startswith("("):
            return None
        return self.owner([name])


def f(x, default=0.0):
    try:
        return float(x)
    except (TypeError, ValueError):
        return default


def newest_session(logs):
    if not logs or not os.path.isdir(logs):
        return None
    dirs = [os.path.join(logs, d) for d in os.listdir(logs) if d.startswith("DeepProbe_Live_") and os.path.isdir(os.path.join(logs, d))]
    return max(dirs, key=os.path.getmtime) if dirs else None


ENGINE_ROLES = ("Game", "OS / CRT", "Windows", "Driver / DXVK", "Trampolines / JIT")


def parse_report_txt(path):
    """Parse key metrics and tables from a DeepProbe_<ts>.txt or DeepProbe_Live_<ts>\\report.txt."""
    data = {
        "metrics": {},
        "gpu_passes": {},
        "spv_passes": {},
        "shader_gpu": {},
        "dlls": {},
        "script_mods": {},
    }
    if not os.path.isfile(path):
        return data
    with open(path, encoding="utf-8", errors="replace") as fp:
        lines = [l.rstrip("\r\n") for l in fp]
    section = ""
    sub = ""
    for line in lines:
        if line.startswith("--- ") and line.endswith("-"):
            section = line
            sub = ""
            continue
        m = re.search(r"avg ([\d.]+) fps \(([\d.]+) ms\) \| p50 ([\d.]+) ms \| p95 ([\d.]+) ms \| p99 ([\d.]+) ms \| max ([\d.]+) ms", line)
        if m:
            data["metrics"].update({
                "avg_fps": f(m.group(1)), "avg_ms": f(m.group(2)),
                "p50_ms": f(m.group(3)), "p95_ms": f(m.group(4)), "p99_ms": f(m.group(5)), "max_ms": f(m.group(6)),
            })
            continue
        m = re.search(r"Game Update ([\d.]+) ms \| Game Render CPU ([\d.]+) ms \| Present/Wait ([\d.]+) ms \| Vegas Shaders GPU ~?([\d.]+) ms", line)
        if m:
            data["metrics"].update({
                "update_ms": f(m.group(1)), "render_cpu_ms": f(m.group(2)),
                "present_ms": f(m.group(3)), "vs_gpu_ms": f(m.group(4)),
            })
            continue
        m = re.search(r"DXVK Profile : GPU busy ([\d.]+) ms .* \| CS busy ([\d.]+) ms \| D3D9 API ([\d.]+) ms", line)
        if m:
            data["metrics"].update({"gpu_busy_ms": f(m.group(1)), "cs_busy_ms": f(m.group(2)), "dxvk_api_ms": f(m.group(3))})
            continue
        m = re.search(r"DXVK Counts  : draws ([\d.]+)/f \| render passes ([\d.]+)/f \| barriers ([\d.]+)/f", line)
        if m:
            data["metrics"].update({"draws": f(m.group(1)), "render_passes": f(m.group(2)), "barriers": f(m.group(3))})
            continue

        if "5. VEGAS SHADERS GPU" in section:
            if line.strip().startswith("Top EffectChain Steps"):
                sub = "vscpu"
                continue
            if not sub and not line.startswith("Pass ") and line.strip():
                # Fixed-width table: Name(34) ms/f AvgRun p50 p90 Max Samples Zero (or older: Name Avg Max Samples)
                parts = line.rsplit(None, 7)
                if len(parts) == 8 and parts[1].replace(".", "", 1).isdigit():
                    data["gpu_passes"][parts[0].strip()] = f(parts[1])
                else:
                    parts4 = line.rsplit(None, 3)
                    if len(parts4) == 4 and parts4[1].replace(".", "", 1).isdigit():
                        data["gpu_passes"][parts4[0].strip()] = f(parts4[1])
        elif "5b. SHADERS" in section:
            s = line.strip()
            if s.startswith("GPU Time by "):
                sub = "shgpu"; continue
            if s.startswith("Vulkan Compute / Pass Shaders"):
                sub = "spv"; continue
            if s.startswith("Top Individual Game Shaders"):
                sub = "game"; continue
            if sub == "shgpu" and not s.startswith("Context ") and s:
                parts = s.rsplit(None, 4)
                if len(parts) == 5 and parts[2].replace(".", "", 1).isdigit():
                    key = parts[0].strip() + " (" + parts[1].strip() + ")"
                    data["shader_gpu"][key] = f(parts[2])
            elif sub == "spv" and not s.startswith(".spv ") and s:
                parts = s.rsplit(None, 6)
                if len(parts) == 7 and parts[1].replace(".", "", 1).isdigit():
                    data["spv_passes"][parts[0].strip()] = f(parts[1])
        elif "3. LOADED DLLs" in section:
            if "Driver / DXVK CPU" in line:
                sub = "drv"; continue
            if not sub and line.strip() and not line.startswith(" ") and not line.startswith("Module "):
                cols = re.split(r"\s{2,}", line.strip())
                # WaitPct / Near ms vary, parse numeric tokens carefully
                m_own = re.match(r"^(.{1,28}?)\s+(?:Game|Vegas Shaders|NVSE Plugin|DLL / Overlay|Driver / DXVK|Windows|OS / CRT|Trampolines / JIT)\s+([\d.]+)\s+[\d.]+%\s+([\d.]+)", line)
                if m_own:
                    data["dlls"][m_own.group(1).strip()] = (f(m_own.group(2)), f(m_own.group(3)))
        elif "4. SCRIPTS BY ESP/ESM" in section:
            if line.strip().startswith("Top Individual Scripts"):
                sub = "indiv"; continue
            if not sub and line.strip() and not line.startswith("Mod (.esp") and not line.startswith("Total Script"):
                parts = line.rsplit(None, 4)
                if len(parts) == 5 and parts[1].replace(".", "", 1).isdigit():
                    data["script_mods"][parts[0].strip()] = f(parts[1])
    return data


def load_run_data(target):
    """Load a DeepProbe report file or DeepProbe_Live_* directory into a uniform dict."""
    if os.path.isdir(target):
        rep = os.path.join(target, "report.txt")
        data = parse_report_txt(rep)
        gp_rows = read_csv(os.path.join(target, "gpu_passes.csv"))
        if gp_rows:
            data["gpu_passes"] = {}
            data["spv_passes"] = {}
            for r in gp_rows:
                name = r.get("pass", "")
                val = f(r.get("ms_per_frame"))
                if name.startswith("[SPV] "):
                    data["spv_passes"][name[6:]] = val
                else:
                    data["gpu_passes"][name] = val
        sh_rows = read_csv(os.path.join(target, "shaders.csv"))
        if sh_rows:
            data["shader_gpu"] = {}
            for r in sh_rows:
                if r.get("kind") == "timeline":
                    key = f"{r.get('context', '?')}/{r.get('name', '?')} ({r.get('owner', '?')})"
                    data["shader_gpu"][key] = f(r.get("avg_ms_per_frame"))
        mod_rows = read_csv(os.path.join(target, "modules.csv"))
        if mod_rows:
            data["dlls"] = {r["name"]: (f(r.get("own_ms_per_frame")), f(r.get("near_ms_per_frame"))) for r in mod_rows if "name" in r}
        sp_rows = read_csv(os.path.join(target, "script_plugins.csv"))
        if sp_rows:
            data["script_mods"] = {r["plugin"]: f(r.get("self_ms_per_frame")) for r in sp_rows if "plugin" in r}
        return data
    return parse_report_txt(target)


def run_diff(path_a, path_b, top_n, out_path):
    if not os.path.exists(path_a) or not os.path.exists(path_b):
        sys.exit(f"Missing diff input: {path_a if not os.path.exists(path_a) else path_b}")
    a = load_run_data(path_a)
    b = load_run_data(path_b)
    lines = []
    p = lines.append
    p(f"A: {path_a}")
    p(f"B: {path_b}")
    p("")
    p("HEADLINE METRICS (B - A)")
    metric_order = [
        ("avg_ms", "Frame avg (ms)"), ("avg_fps", "FPS"), ("p50_ms", "p50 (ms)"),
        ("p95_ms", "p95 (ms)"), ("p99_ms", "p99 (ms)"),
        ("update_ms", "Game Update (ms)"), ("render_cpu_ms", "Render CPU (ms)"),
        ("present_ms", "Present/Wait (ms)"), ("vs_gpu_ms", "VS GPU (ms/f)"),
        ("gpu_busy_ms", "DXVK GPU busy (ms)"), ("cs_busy_ms", "DXVK CS busy (ms)"),
        ("draws", "DXVK draws/f"), ("barriers", "DXVK barriers/f"),
    ]
    for k, label in metric_order:
        if k in a["metrics"] or k in b["metrics"]:
            va, vb = a["metrics"].get(k, 0.0), b["metrics"].get(k, 0.0)
            p(f"  {label:<22} A={va:8.2f}  B={vb:8.2f}  delta={vb - va:+8.2f}")

    def diff_map(title, ma, mb, unit="ms/f"):
        keys = sorted(set(ma) | set(mb))
        rows = []
        for k in keys:
            va, vb = ma.get(k, 0.0), mb.get(k, 0.0)
            if abs(vb - va) >= 0.002 or max(va, vb) >= 0.05:
                rows.append((k, va, vb, vb - va))
        rows.sort(key=lambda r: abs(r[3]), reverse=True)
        if not rows:
            return
        p("")
        p(f"{title} (sorted by |delta|, top {top_n})")
        p(f"  {'Item':<46} {'A':>8} {'B':>8} {'Delta':>9}  {unit}")
        for k, va, vb, d in rows[:top_n]:
            p(f"  {k[:46]:<46} {va:8.3f} {vb:8.3f} {d:+9.3f}")

    diff_map("GPU PASSES", a["gpu_passes"], b["gpu_passes"])
    diff_map("VULKAN .SPV PASSES", a["spv_passes"], b["spv_passes"])
    diff_map("SHADER GPU TIMELINE", a["shader_gpu"], b["shader_gpu"])
    dll_a = {k: v[0] for k, v in a["dlls"].items()}
    dll_b = {k: v[0] for k, v in b["dlls"].items()}
    diff_map("DLL OWN CPU TIME", dll_a, dll_b)
    diff_map("SCRIPT MODS SELF CPU", a["script_mods"], b["script_mods"])

    text = "\n".join(lines)
    print(text)
    if out_path:
        with open(out_path, "w", encoding="utf-8") as fo:
            fo.write(text + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session", nargs="?")
    ap.add_argument("--diff", nargs=2, metavar=("RUN_A", "RUN_B"), help="Compare two DeepProbe report files or DeepProbe_Live_* folders")
    ap.add_argument("--mo2", default=os.environ.get("VS_MO2"))
    ap.add_argument("--profile")
    ap.add_argument("--logs")
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--out")
    a = ap.parse_args()

    if a.diff:
        run_diff(a.diff[0], a.diff[1], a.top, a.out)
        return

    if not a.mo2 or not os.path.isdir(a.mo2):
        sys.exit("Give the MO2 folder with --mo2 (or the VS_MO2 environment variable).")
    profile = a.profile or mo2_ini_value(a.mo2, "selected_profile")
    if not profile:
        sys.exit("No --profile given and none selected in ModOrganizer.ini.")
    logs = a.logs
    if not logs:
        game = mo2_ini_value(a.mo2, "gamePath")
        logs = os.path.join(game, "VegasShaders-Logs") if game else None
    session = a.session or newest_session(logs)
    if not session or not os.path.isdir(session):
        sys.exit("No report folder given or found (DeepProbe_Live_* in %s)." % logs)
    idx = ModIndex(a.mo2, profile)

    modules = read_csv(os.path.join(session, "modules.csv"))
    script_plugins = read_csv(os.path.join(session, "script_plugins.csv"))
    spikes = read_csv(os.path.join(session, "spikes.csv"))
    frames = read_csv(os.path.join(session, "frames.csv"))

    agg = {}

    def row(mod):
        return agg.setdefault(mod, {"near": 0.0, "own": 0.0, "script": 0.0, "parts": set(), "spikes": 0})

    other = {}
    dll_owner = {}
    for m in modules:
        name, role = m["name"], m["role"]
        near, own = f(m["near_ms_per_frame"]), f(m["own_ms_per_frame"])
        if role in ENGINE_ROLES:
            other[f"{name} [{role}]"] = other.get(f"{name} [{role}]", 0.0) + near
            continue
        owner = m.get("mo2_mod") or idx.for_module(name, m.get("path", ""))
        dll_owner[name.lower()] = owner or name
        r = row(owner or name)
        r["near"] += near
        r["own"] += own
        r["parts"].add(name)
    for s in script_plugins:
        owner = idx.for_plugin(s["plugin"])
        r = row(owner or s["plugin"])
        r["script"] += f(s["self_ms_per_frame"])
        r["parts"].add(s["plugin"])
    for s in spikes:
        top = (s.get("top_near_dlls") or "").split(";")[0].strip()
        name = top.rsplit(" ", 1)[0] if top else ""
        if name.lower() in dll_owner:
            row(dll_owner[name.lower()])["spikes"] += 1

    out = []
    p = out.append
    p(f"Report folder: {session}")
    p(f"MO2: {a.mo2} (profile {profile})")
    ms_list = sorted(f(x["ms"]) for x in frames if not (int(f(x.get("flags"), 0)) & 2)) if frames else []
    if ms_list:
        avg = sum(ms_list) / len(ms_list)
        p(f"{len(ms_list)} frames (loading left out), avg {avg:.2f} ms ({1000 / avg:.1f} fps), "
          f"99% {ms_list[int(0.99 * (len(ms_list) - 1))]:.2f} ms, {len(spikes)} spikes kept")
    p("")
    p(f"TOP {a.top} MO2 MODS BY MAIN-THREAD COST")
    p("  near = sampled share x mean frame time, engine work a DLL's hooks call included (heuristic); own = the DLL's own code;")
    p("  script = exact script time per frame; spikes = kept spike frames whose top near DLL is this mod's.")
    p(f"  {'MO2 mod':<52} {'near':>8} {'own':>8} {'script':>8} {'spikes':>6}  files")
    ranked = sorted(agg.items(), key=lambda kv: max(kv[1]["near"], kv[1]["script"]), reverse=True)
    for name, r in ranked[: a.top]:
        parts = ", ".join(sorted(r["parts"]))[:70]
        p(f"  {name[:52]:<52} {r['near']:8.3f} {r['own']:8.3f} {r['script']:8.3f} {r['spikes']:6d}  {parts}")
    p("")
    p("NOT CHARGED TO ANY MOD (near ms/frame)")
    for name, ms in sorted(other.items(), key=lambda kv: kv[1], reverse=True)[:10]:
        p(f"  {name[:70]:<70} {ms:8.3f}")
    text = "\n".join(out)
    print(text)
    if a.out:
        with open(a.out, "w", encoding="utf-8") as fo:
            fo.write(text + "\n")


if __name__ == "__main__":
    main()
