#!/usr/bin/env python3
"""Generate kgtl_knowledge.inl: compact KGTL asset knowledge embedded in dxgi.dll.

Inputs (build machine only, never shipped as raw data):
  RTWH/profiles/kgtl/shader_hashes.json      curated pass roles (VS/PS lists)
  RTWH/profiles/kgtl/live_shader_roles.json  merged live FNV64 shader -> role map (runs 4/5/6)
  RTWH/tools/assets/ref/kidstypeinfodb.yml   render-node type schema/names

Outputs C++ arrays:
  - KGTL render-node types (type hash -> "3D::View" etc.)
  - role enum + names
  - gfx pair rules (role VS/PS lists cross-product, exact pairs)
  - gfx PS-only fallback rules (e.g. skinned shadow variants with unlisted VS)
  - live PS / CS hash -> role tables (FNV-1a 64 of shader bytecode)
  - texture-stage semantics + GBuffer channel names
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "RTWH" / "tools" / "assets"))
import ktgl_types  # noqa: E402

LIVE_ROLE_REMAP = {
    "deferred_lighting": "clustered_deferred_lighting",
    "deferred_ambient_lighting": "deferred_ambient_lighting",
    "gbuffer_material": "opaque_gbuffer_mrt",
    "terrain_gbuffer_mrt": "terrain_gbuffer_mrt",
    "snow_terrain_gbuffer_mrt": "snow_terrain_gbuffer_mrt",
    "snow_cover_gbuffer_edit": "snow_cover_gbuffer_edit",
    "forward_lit_material": "forward_lit_material",
    "water_gbuffer_material": "water_gbuffer",
    "fog_composite": "volumetric_fog_composite",
    "fog_composite_simple": "volumetric_fog_composite",
    "volfog_scene_composite": "volfog_scene_composite",
    "half_gbuffer_prep": "half_gbuffer_occlusion_prep",
    "decal_gbuffer_edit": "decal_gbuffer_edit",
    "post_lit_composite": "post_lit_composite",
    "post_scene_color": "post_scene_color",
    "volfog_light_injection_cs": "volfog_light_injection_cs",
}

# Texture-stage type ids observed in .kts tables and G1M material texture refs.
TEXSTAGE_MEANINGS = {
    1: "albedo",
    2: "reflectance_roughness",
    3: "normal_height",
    5: "occlusion",
    30: "material_mask",
    49: "material_mask_mask",
    41: "extra_layer_air",
}
GBUFFER_CHANNELS = ["D1", "NS", "RS", "TN", "AB", "EM", "OP", "DecalAB", "EditRS", "EditAB", "Albedo", "Specular", "Velocity"]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=ROOT / "build" / "proxy" / "kgtl_knowledge.inl")
    ap.add_argument("--profiles", type=Path, default=ROOT / "RTWH" / "profiles" / "kgtl")
    ap.add_argument("--selftest", action="store_true", help="print role lookup checks instead of writing")
    args = ap.parse_args()

    sh = json.loads((args.profiles / "shader_hashes.json").read_text(encoding="utf-8"))
    lv = json.loads((args.profiles / "live_shader_roles.json").read_text(encoding="utf-8"))

    roles: set[str] = set()
    gfx_pairs: list[tuple[int, int, str]] = []
    gfx_ps_fallback: dict[int, str] = {}

    def add_role(name: str) -> str:
        roles.add(name)
        return name

    for r in sh["roles"]:
        name = add_role(r["name"])
        vsl = [int(x, 16) for x in r.get("vs", [])]
        psl = [int(x, 16) for x in r.get("ps", [])]
        if vsl and psl:
            for vs in vsl:
                for ps in psl:
                    gfx_pairs.append((vs, ps, name))
        elif vsl:
            for vs in vsl:
                gfx_pairs.append((vs, 0, name))
        if psl:
            for ps in psl:
                gfx_ps_fallback.setdefault(ps, name)

    live_ps: dict[int, str] = {}
    live_cs: dict[int, str] = {}
    for h, info in lv.get("shaders", {}).items():
        mapped = LIVE_ROLE_REMAP.get(info.get("role", ""))
        if not mapped:
            continue
        hh = int(h, 16)
        if info.get("stage") == "ps":
            live_ps[hh] = add_role(mapped)
        elif info.get("stage") == "cs":
            live_cs[hh] = add_role(mapped)
        # vs/hs/ds are not role-mapped (terrain VS/HS/DS are pipeline details, not pass roles)

    # dedupe gfx pairs by (vs, ps) keeping first role
    seen_pairs = {}
    for vs, ps, name in gfx_pairs:
        seen_pairs.setdefault((vs, ps), name)
    gfx_pairs = [(vs, ps, n) for (vs, ps), n in seen_pairs.items()]

    # render node types from yml
    types = ktgl_types.load_types(ROOT / "RTWH" / "tools" / "assets" / "ref" / "kidstypeinfodb.yml")
    rn_types: list[tuple[int, str]] = []
    for full, t in types.items():
        if "TypeInfo::RenderNode" in full and t["hash"] is not None:
            short = full.replace("TypeInfo::RenderNode::", "").replace("TypeInfo::RenderNode", "").strip(":") or "RenderNode"
            rn_types.append((t["hash"], short))
    rn_types.sort()

    role_names = ["unknown"] + sorted(roles)
    rid = {n: i for i, n in enumerate(role_names)}

    if args.selftest:
        # check a few known pairs/PS/CS against expected roles
        def lookup_gfx(vs: int, ps: int):
            for a, b, n in gfx_pairs:
                if a == vs and b == ps:
                    return n
            if ps in gfx_ps_fallback:
                return gfx_ps_fallback[ps]
            if ps in live_ps:
                return live_ps[ps]
            return "unknown"
        checks = [
            ((0x6E77527A5090AF61, 0x95E232E309DA5E12), "opaque_gbuffer_mrt"),
            ((0x935187B4E52E7C88, 0xC0581EAF4F2CA1B0), "clustered_deferred_lighting"),
            ((0x935187B4E52E7C88, 0xFCF05505E21F9319), "clustered_deferred_lighting"),
            ((0xDC2B19A21B9AB9C4, 0x88847E97FCD938F8), "sun_shadow_alpha_depth"),
            ((0x556590033A32E118, 0x59D2E934C31537F0), "sun_shadow_alpha_depth"),
            ((0x81EB92192DB5C27F, 0), "sun_shadow_depth"),
            ((0x0000000000000000, 0x816AC9A943AB3464), "snow_cover_gbuffer_edit"),
        ]
        bad = 0
        for (vs, ps), want in checks:
            got = lookup_gfx(vs, ps)
            print(f"gfx {vs:016x}/{ps:016x} -> {got} (want {want}) {'OK' if got == want else 'FAIL'}")
            bad += got != want
        print("cs volfog", live_cs.get(0x306F6D4933E96167), "want volfog_light_injection_cs")
        print(f"roles={len(role_names)} gfx_pairs={len(gfx_pairs)} ps_fallback={len(gfx_ps_fallback)} live_ps={len(live_ps)} live_cs={len(live_cs)} render_types={len(rn_types)}")
        return 1 if bad else 0

    L = []
    L.append("// Generated by tools/build/gen_kgtl_knowledge.py. Do not edit.")
    L.append("// Derived KGTL knowledge tables: shader role hashes + render-node schema + semantics.")
    L.append(f"// roles={len(role_names)} gfx_pairs={len(gfx_pairs)} ps_fallback={len(gfx_ps_fallback)} live_ps={len(live_ps)} live_cs={len(live_cs)} render_types={len(rn_types)}")
    L.append("enum KgRole : uint8_t {")
    for i, n in enumerate(role_names):
        L.append(f"    KG_ROLE_{n.upper() if n != 'unknown' else 'UNKNOWN'} = {i},")
    L.append("};")
    L.append("static const char* const kKgRoleNames[] = {")
    for n in role_names:
        L.append(f'    "{n}",')
    L.append("};")
    L.append("struct KgGfxPairRole { uint64_t vs; uint64_t ps; uint8_t role; };")
    L.append("static const KgGfxPairRole kKgGfxPairRoles[] = {")
    for vs, ps, n in sorted(gfx_pairs):
        L.append(f"    {{ 0x{vs:016x}ULL, 0x{ps:016x}ULL, KG_ROLE_{n.upper()} }},")
    L.append("};")
    L.append("struct KgHashRole { uint64_t hash; uint8_t role; };")
    L.append("static const KgHashRole kKgGfxPsRoles[] = {")
    for h, n in sorted(gfx_ps_fallback.items()):
        L.append(f"    {{ 0x{h:016x}ULL, KG_ROLE_{n.upper()} }},")
    L.append("};")
    L.append("static const KgHashRole kKgPsRoles[] = {")
    for h, n in sorted(live_ps.items()):
        L.append(f"    {{ 0x{h:016x}ULL, KG_ROLE_{n.upper()} }},")
    L.append("};")
    L.append("static const KgHashRole kKgCsRoles[] = {")
    for h, n in sorted(live_cs.items()):
        L.append(f"    {{ 0x{h:016x}ULL, KG_ROLE_{n.upper()} }},")
    L.append("};")
    L.append("struct KgRenderNodeType { uint32_t hash; const char* name; };")
    L.append("static const KgRenderNodeType kKgRenderNodeTypes[] = {")
    for h, n in rn_types:
        L.append(f'    {{ 0x{h:08x}u, "{n}" }},')
    L.append("};")
    L.append("struct KgTexStageMeaning { uint16_t type; const char* name; };")
    L.append("static const KgTexStageMeaning kKgTexStageMeanings[] = {")
    for k, v in sorted(TEXSTAGE_MEANINGS.items()):
        L.append(f'    {{ {k}, "{v}" }},')
    L.append("};")
    L.append("static const char* const kKgGbufferChannels[] = { " + ", ".join(f'"{c}"' for c in GBUFFER_CHANNELS) + " };")
    L.append("")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text("\n".join(L), encoding="utf-8")
    print(f"wrote {args.out} ({args.out.stat().st_size} bytes): roles={len(role_names)} gfx_pairs={len(gfx_pairs)} ps_fallback={len(gfx_ps_fallback)} live_ps={len(live_ps)} live_cs={len(live_cs)} render_types={len(rn_types)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
