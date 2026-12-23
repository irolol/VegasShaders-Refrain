#!/usr/bin/env python3
"""Static linter for Vulkan compute/fragment push-constant ABI & binding tables.

Checks:
1. Parses `layout(push_constant) uniform Push { ... }` blocks in `src/hlsl/NewVegas/Compute/`,
   computes std430 size in bytes, and fails if any block exceeds 256 bytes.
2. Parses `NVR_EXT_BINDING_DESC ...[] = { ... };` arrays across C++ sources and verifies no
   duplicate `(set, binding)` pairs appear inside the same binding table.
3. Cross-checks C++ `static_assert(sizeof(...) == N)` push-constant declarations where the
   comment references a `.comp` / `.frag` / `.glsl` shader name against the GLSL Push size.

Run: py -3.10 -I tools/check_vulkan_abi.py [repo]
"""
import os
import re
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
COMPUTE_DIR = os.path.join(ROOT, "src", "hlsl", "NewVegas", "Compute")
SRC_DIR = os.path.join(ROOT, "src")

# std430 type -> (size_bytes, align_bytes)
STD430 = {
    "float": (4, 4),
    "int": (4, 4),
    "uint": (4, 4),
    "bool": (4, 4),
    "vec2": (8, 8),
    "ivec2": (8, 8),
    "uvec2": (8, 8),
    "bvec2": (8, 8),
    "vec3": (12, 16),
    "ivec3": (12, 16),
    "uvec3": (12, 16),
    "vec4": (16, 16),
    "ivec4": (16, 16),
    "uvec4": (16, 16),
    "mat2": (16, 8),
    "mat3": (48, 16),
    "mat4": (64, 16),
    "mat4x3": (48, 16),
    "mat3x4": (48, 16),
}


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def align_up(offset: int, align: int) -> int:
    return (offset + align - 1) // align * align


def eval_std430_push(body: str) -> tuple[int, list[str]]:
    unknown: list[str] = []
    offset = 0
    for stmt in body.split(";"):
        stmt = stmt.strip()
        if not stmt:
            continue
        # Remove layout qualifiers if any
        stmt = re.sub(r"\blayout\s*\([^)]*\)\s*", "", stmt).strip()
        # Handle multi-declarator fields: float a, b, c;
        parts = stmt.split(None, 1)
        if len(parts) != 2:
            continue
        ty, decls = parts
        if ty not in STD430:
            unknown.append(ty)
            continue
        base_sz, base_align = STD430[ty]
        for decl in decls.split(","):
            decl = decl.strip()
            if not decl:
                continue
            m_arr = re.search(r"\[(\d+)\]\s*$", decl)
            if m_arr:
                count = int(m_arr.group(1))
                stride = align_up(base_sz, max(base_align, 4))
                offset = align_up(offset, max(base_align, 4)) + stride * count
            else:
                offset = align_up(offset, base_align) + base_sz
    return offset, unknown


def check_glsl_push(violations: list[str]) -> dict[str, int]:
    push_sizes: dict[str, int] = {}
    pat = re.compile(r"layout\s*\(\s*push_constant[^)]*\)\s*uniform\s+\w+\s*\{(.*?)\}", re.S)
    for dirpath, dirnames, filenames in os.walk(COMPUTE_DIR):
        dirnames[:] = [d for d in sorted(dirnames) if d.lower() not in {"ffx", "fsr31"}]
        for fn in sorted(filenames):
            if not fn.endswith((".frag", ".comp", ".glsl", ".vert")):
                continue
            p = os.path.join(dirpath, fn)
            src = strip_comments(open(p, encoding="utf-8", errors="replace").read())
            m = pat.search(src)
            if not m:
                continue
            sz, unknown = eval_std430_push(m.group(1))
            if unknown:
                continue
            push_sizes[fn] = sz
            rel = os.path.relpath(p, ROOT)
            if sz > 256:
                violations.append(f"{rel}: push_constant size {sz} bytes exceeds 256-byte limit")
    return push_sizes


def check_cpp_bindings_and_asserts(push_sizes: dict[str, int], violations: list[str]) -> tuple[int, int]:
    tables_checked = 0
    asserts_checked = 0
    tbl_pat = re.compile(r"\bNVR_EXT_BINDING_DESC\s+(\w+)\s*\[\s*\d*\s*\]\s*=\s*\{(.*?)\};", re.S)
    row_pat = re.compile(r"\{\s*(\d+)\s*,\s*(\d+)\s*,\s*(NVR_EXT_BIND_[A-Z0-9_]+)")
    sa_pat = re.compile(r'static_assert\s*\(\s*sizeof\s*\(\s*(\w+)\s*\)\s*==\s*(\d+)\s*,\s*"([^"]+)"\s*\)')

    for dirpath, _, filenames in os.walk(SRC_DIR):
        for fn in sorted(filenames):
            if not fn.endswith((".h", ".hpp", ".cpp", ".inl")):
                continue
            p = os.path.join(dirpath, fn)
            raw = open(p, encoding="utf-8", errors="replace").read()
            rel = os.path.relpath(p, ROOT)

            for m in tbl_pat.finditer(raw):
                tables_checked += 1
                name = m.group(1)
                seen: set[tuple[int, int]] = set()
                for rm in row_pat.finditer(m.group(2)):
                    btype = rm.group(3)
                    if btype == "NVR_EXT_BIND_SAMPLER":
                        continue  # samplers bind at push-constant offsets via PushOffset
                    key = (int(rm.group(1)), int(rm.group(2)))
                    if key in seen:
                        violations.append(f"{rel}: {name} has duplicate (set={key[0]}, binding={key[1]}) entry")
                    seen.add(key)

            for am in sa_pat.finditer(raw):
                struct_name = am.group(1)
                cpp_sz = int(am.group(2))
                msg = am.group(3)
                if not re.search(r"\bpush\b|Push", struct_name + " " + msg):
                    continue
                m_sh = re.search(r"([A-Za-z0-9_]+\.(?:comp|frag|glsl|vert))\b", msg)
                if m_sh and m_sh.group(1) in push_sizes:
                    asserts_checked += 1
                    glsl_sz = push_sizes[m_sh.group(1)]
                    if cpp_sz != glsl_sz:
                        violations.append(
                            f"{rel}: {struct_name} sizeof={cpp_sz} vs {m_sh.group(1)} GLSL std430 Push={glsl_sz} bytes"
                        )
    return tables_checked, asserts_checked


def main() -> int:
    violations: list[str] = []
    push_sizes = check_glsl_push(violations)
    tables_checked, asserts_checked = check_cpp_bindings_and_asserts(push_sizes, violations)
    print(
        f"check_vulkan_abi: {len(push_sizes)} GLSL push blocks, "
        f"{tables_checked} binding tables, {asserts_checked} C++/GLSL size asserts checked"
    )
    for v in violations:
        print("PROBLEM:", v)
    print("OK" if not violations else f"{len(violations)} problem(s)")
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
