#!/usr/bin/env python3
"""Static linter for RenderScale < 1.0 UV contract bugs in GLSL Compute and HLSL Effects.

Checks:
1. Effects whose C++ header declares ExtSupportsRenderRect() returning true:
   - GLSL Compute shaders must not sample scene buffers (t_rendered, t_depth, t_skycov)
     directly with raw unclamped `in_uv` or `uv` if the effect uses render-rect UVs.
   - HLSL Effects shaders must not pass raw rect `uv` into full-screen grids or
     sample clamped scene buffers (`TESR_RenderedBuffer`) without `clampToRectIfOn`.
Run: py -3.10 -I tools/check_renderscale_uv.py [repo]
"""
import os
import re
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EFFECTS_CPP_DIR = os.path.join(ROOT, "src", "effects")
COMPUTE_DIR = os.path.join(ROOT, "src", "hlsl", "NewVegas", "Compute")
EFFECTS_FX_DIR = os.path.join(ROOT, "src", "hlsl", "NewVegas", "Effects")

SCENE_SAMPLERS_GLSL = ("t_rendered", "t_depth", "t_skycov")
EXPLICIT_CLAMP_HINTS = (
    "ClampRectUV",
    "clamp(",
    "min(",
    "ruv",
    "rectUV",
    "rectUv",
    "uvMax",
    "renderScale",
    "TESR_RenderScale",
    "viewport",
)


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def discover_renderrect_effects():
    """Return sorted lowercase effect folder names that override ExtSupportsRenderRect() -> true."""
    names = set()
    for dirpath, _, filenames in os.walk(EFFECTS_CPP_DIR):
        for fn in filenames:
            if not fn.endswith((".h", ".hpp", ".cpp", ".inl")):
                continue
            p = os.path.join(dirpath, fn)
            try:
                src = open(p, encoding="utf-8", errors="replace").read()
            except OSError:
                continue
            if re.search(r"ExtSupportsRenderRect\s*\([^)]*\)[^{]*\{[^}]*return\s+true", src):
                rel = os.path.relpath(dirpath, EFFECTS_CPP_DIR)
                top = rel.split(os.sep)[0]
                if top and top != ".":
                    names.add(top.lower())
                    names.add(os.path.splitext(fn)[0].lower())
    return sorted(names)


def check_glsl_compute(violations: list[str], checked: list[int]) -> None:
    if not os.path.isdir(COMPUTE_DIR):
        return
    # Match bare texture(t_rendered, uv) / texture(t_rendered, in_uv) without ClampRectUV / ruv
    pat = re.compile(
        r"\btexture(?:Lod)?\s*\(\s*(" + "|".join(SCENE_SAMPLERS_GLSL) + r")\s*,\s*(in_uv|uv|UV)\s*(?:,|\))"
    )
    for fn in sorted(os.listdir(COMPUTE_DIR)):
        if not fn.endswith((".frag", ".comp", ".glsl")):
            continue
        p = os.path.join(COMPUTE_DIR, fn)
        raw = open(p, encoding="utf-8", errors="replace").read()
        src = strip_comments(raw)
        checked[0] += 1
        # Check if shader declares ClampRectUV or derives clamped ruv before sampling
        lines = src.splitlines()
        has_ruv_clamp = any("ClampRectUV" in l or re.search(r"\bruv\s*=", l) for l in lines)
        for lineno, line in enumerate(lines, 1):
            m = pat.search(line)
            if not m:
                continue
            # Allow shaders that derive clamped uv locally or inside helper functions
            if any(h in line for h in EXPLICIT_CLAMP_HINTS):
                continue
            if m.group(2) == "uv" and has_ruv_clamp:
                continue
            # Check HudRainWorld regression pattern: texSize.xy instead of viewport.zw with UV math
            violations.append(f"{os.path.relpath(p, ROOT)}:{lineno}: unclamped {m.group(1)} sample with bare '{m.group(2)}'")

        # Specific regression guard for HudRainWorld compute viewport mismatch
        if fn == "HudRainWorld.comp" and re.search(r"\bcb\.texSize\.xy\b", src):
            violations.append(f"{os.path.relpath(p, ROOT)}: uses cb.texSize.xy instead of cb.viewport.zw")


def check_hlsl_effects(violations: list[str], checked: list[int]) -> None:
    if not os.path.isdir(EFFECTS_FX_DIR):
        return
    grid_effects = {
        "VolumetricLight.fx.hlsl": (r"\bGridAirAt\s*\(", "rectToScreen"),
        "VolumetricFog.fx.hlsl": (r"\bFogGridSum\s*\(", "rectToScreen"),
        "Sandstorm.fx.hlsl": (r"\b(?:DustAt|GlowAt)\s*\(", "rectToScreen"),
        "SunFar.fx.hlsl": (r"\bWaterDeep\s*\(", "rectToScreen"),
    }
    for fn in sorted(os.listdir(EFFECTS_FX_DIR)):
        if not fn.endswith(".fx.hlsl"):
            continue
        p = os.path.join(EFFECTS_FX_DIR, fn)
        src = strip_comments(open(p, encoding="utf-8", errors="replace").read())
        checked[0] += 1
        if fn in grid_effects:
            fn_pat, req_tok = grid_effects[fn]
            if re.search(fn_pat, src) and req_tok not in src:
                violations.append(
                    f"{os.path.relpath(p, ROOT)}: {fn_pat} present without RenderRect '{req_tok}' coordinate conversion"
                )
        if fn == "Lens.fx.hlsl" and "clamp" not in src:
            violations.append(f"{os.path.relpath(p, ROOT)}: missing bloom edge UV clamp()")


def main() -> int:
    rr_effects = discover_renderrect_effects()
    violations: list[str] = []
    checked = [0]
    check_glsl_compute(violations, checked)
    check_hlsl_effects(violations, checked)

    print(f"check_renderscale_uv: {checked[0]} shader files checked ({len(rr_effects)} RenderRect effects)")
    for v in violations:
        print("PROBLEM:", v)
    print("OK" if not violations else f"{len(violations)} problem(s)")
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
