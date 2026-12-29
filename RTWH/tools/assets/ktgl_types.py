#!/usr/bin/env python3
"""KTGL type/property registry helpers (reads tools/assets/ref/kidstypeinfodb.yml).

The YAML is the KTGL class/property database shipped in the open-source RDBExplorer
project (MIT, see ref/RDBExplorer_LICENSE.txt). Property hashes match WILD HEARTS
kidsobjdb column IDs and .kidsrender node property IDs (verified against both).

Usage:
  python ktgl_types.py prop 0x72db7ebd 0x05d92acc ...
  python ktgl_types.py type "TypeInfo::RenderNode::3D::View"
  python ktgl_types.py find View
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_YML = HERE / "ref" / "kidstypeinfodb.yml"

_PROP_RE = re.compile(
    r"-\s+ArrayLength:\s*(\d+)\s*\n\s+Type:\s*(\w+)\s*\n\s+Name:\s*\n\s+LocalName:\s*([^\n]*)\n"
    r"(?:\s+FullName:\s*[^\n]*\n)?\s*Hash:\s*0x([0-9A-Fa-f]+)"
)


def load_property_map(path: Path = DEFAULT_YML) -> dict[int, dict]:
    text = Path(path).read_text(encoding="utf-8-sig")
    out: dict[int, dict] = {}
    for m in _PROP_RE.finditer(text):
        arr, typ, local, h = m.groups()
        out.setdefault(int(h, 16), {"name": local.strip(), "type": typ, "array_len": int(arr), "hash": int(h, 16)})
    return out


def load_types(path: Path = DEFAULT_YML) -> dict[str, dict]:
    text = Path(path).read_text(encoding="utf-8-sig")
    lines = text.splitlines()
    types: dict[str, dict] = {}
    i = 0
    n = len(lines)
    # top-level type entries start with "- Name:" or "- &oNN" + "  Name:"
    while i < n:
        line = lines[i]
        if re.match(r"^-\s+(Name:|&\w+\s*$)", line):
            j = i + 1
            while j < n and not re.match(r"^-\s+", lines[j]):
                j += 1
            block = "\n".join(lines[i:j])
            full = re.search(r"^\s+FullName:\s*(.*)$", block, re.M)
            local = re.search(r"^\s+LocalName:\s*(.*)$", block, re.M)
            th = re.search(r"^\s+Hash:\s*0x([0-9A-Fa-f]+)", block, re.M)
            props = []
            for m in _PROP_RE.finditer(block):
                arr, typ, plocal, ph = m.groups()
                props.append({"name": plocal.strip(), "type": typ, "array_len": int(arr), "hash": int(ph, 16)})
            if full and full.group(1).strip():
                types[full.group(1).strip()] = {
                    "full_name": full.group(1).strip(),
                    "local_name": local.group(1).strip() if local else "",
                    "hash": int(th.group(1), 16) if th else None,
                    "properties": props,
                }
            i = j
        else:
            i += 1
    return types


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--yml", type=Path, default=DEFAULT_YML)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("prop")
    p.add_argument("hashes", nargs="+")
    t = sub.add_parser("type")
    t.add_argument("name")
    f = sub.add_parser("find")
    f.add_argument("regex")
    args = ap.parse_args()
    if args.cmd == "prop":
        pm = load_property_map(args.yml)
        for h in args.hashes:
            v = pm.get(int(h, 16))
            print(f"{int(h, 16):08x}: {v}" if v else f"{int(h, 16):08x}: <unknown>")
    elif args.cmd == "type":
        types = load_types(args.yml)
        v = types.get(args.name)
        if not v:
            for k in types:
                if args.name.lower() in k.lower():
                    print("candidate:", k)
            return 1
        print(f"{v['full_name']} (hash {v['hash']:#010x}, {len(v['properties'])} props)")
        for pr in v["properties"]:
            print(f"  {pr['hash']:08x}  {pr['name']:48s} {pr['type']:10s} x{pr['array_len']}")
    elif args.cmd == "find":
        types = load_types(args.yml)
        rx = re.compile(args.regex, re.I)
        for k, v in types.items():
            if rx.search(k):
                print(f"{v['hash']:08x} {k} ({len(v['properties'])} props)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
