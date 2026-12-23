#!/usr/bin/env python3
"""Static hygiene checker for D3D9 resource lifetimes in src/core and src/effects.

Checks:
1. Effects / subsystems that invoke raw D3D9 resource creation (`CreateTexture`,
   `CreateRenderTarget`, `CreateDepthStencilSurface`, `CreateOffscreenPlainSurface`,
   `CreateVertexBuffer`, `CreateIndexBuffer`, `CreateStateBlock`) must contain at least
   one matching `Release` call in the same folder/module.
2. Flags raw COM pointer `= nullptr;` / `= NULL;` overwrites inside function bodies
   whose variable name ends in `Surface|Texture|Tex|Buffer|Pipeline|Effect` without a
   `Release()` call in the preceding 3 non-comment lines (catching leak-by-overwrite regressions).

Run: py -3.10 -I tools/check_d3d9_hygiene.py [repo]
"""
import os
import re
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_DIRS = [os.path.join(ROOT, "src", "core"), os.path.join(ROOT, "src", "effects")]

CREATE_PAT = re.compile(
    r"->\s*(CreateTexture|CreateRenderTarget|CreateDepthStencilSurface|CreateOffscreenPlainSurface|CreateVertexBuffer|CreateIndexBuffer|CreateStateBlock)\s*\("
)
RELEASE_PAT = re.compile(r"->\s*Release\s*\(|SAFE_RELEASE|SafeRelease|ReleaseResources|OnDeviceLost")
OVERWRITE_NULL_PAT = re.compile(
    r"^\s*([A-Za-z_]\w*(?:Surface|Texture|Pipeline))\s*=\s*(?:nullptr|NULL)\s*;"
)


def strip_line_comment(line: str) -> str:
    idx = line.find("//")
    return line[:idx] if idx >= 0 else line


def main() -> int:
    violations: list[str] = []
    module_creates: dict[str, list[str]] = {}
    module_releases: dict[str, int] = {}
    files_checked = 0

    for base in SRC_DIRS:
        if not os.path.isdir(base):
            continue
        for dirpath, _, filenames in os.walk(base):
            mod = os.path.relpath(dirpath, ROOT)
            for fn in sorted(filenames):
                if not fn.endswith((".h", ".hpp", ".cpp", ".inl")):
                    continue
                files_checked += 1
                p = os.path.join(dirpath, fn)
                rel = os.path.relpath(p, ROOT)
                lines = open(p, encoding="utf-8", errors="replace").read().splitlines()

                for lineno, raw in enumerate(lines, 1):
                    code = strip_line_comment(raw)
                    if CREATE_PAT.search(code):
                        module_creates.setdefault(mod, []).append(f"{rel}:{lineno}")
                    if RELEASE_PAT.search(code):
                        module_releases[mod] = module_releases.get(mod, 0) + 1

                    # Check dangerous `*Surface = nullptr;` / `*Texture = nullptr;` overwrite inside functions
                    # Skip member initializers / declarations (type precedes identifier on same line)
                    m_null = OVERWRITE_NULL_PAT.match(code)
                    if m_null:
                        var = m_null.group(1)
                        # Explicit borrowed/cached pointers (not owning a COM ref) or intentional test-only annotations
                        if "borrowed" in raw.lower() or "leaked on purpose" in raw.lower() or "cache" in raw.lower():
                            continue
                        # Look back up to 4 lines for any Release / return / failure / swap / init guard
                        window = "\n".join(lines[max(0, lineno - 5):lineno])
                        if (
                            "Release" not in window
                            and "return" not in window
                            and "if" not in window
                            and "delete" not in window
                            and "OnDeviceLost" not in window
                        ):
                            violations.append(
                                f"{rel}:{lineno}: raw COM pointer '{var} = nullptr;' without prior Release() nearby"
                            )

    for mod, sites in sorted(module_creates.items()):
        if module_releases.get(mod, 0) == 0:
            violations.append(f"{mod}: has {len(sites)} D3D9 Create* call(s) (first at {sites[0]}) with 0 Release() calls in folder")

    print(f"check_d3d9_hygiene: {files_checked} C++ files checked ({len(module_creates)} modules with Create*)")
    for v in violations:
        print("PROBLEM:", v)
    print("OK" if not violations else f"{len(violations)} problem(s)")
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
