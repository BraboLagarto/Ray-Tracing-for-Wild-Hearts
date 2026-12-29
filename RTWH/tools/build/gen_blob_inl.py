#!/usr/bin/env python3
"""Generate a C++ static byte array include from a binary blob."""
import sys
from pathlib import Path

if len(sys.argv) != 4:
    raise SystemExit("usage: gen_blob_inl.py <input.bin> <symbol> <output.inl>")
src, symbol, dst = Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3])
data = src.read_bytes()
rows = []
for i in range(0, len(data), 16):
    rows.append("    " + ", ".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",")
text = (
    f"// Generated from {src.name} ({len(data)} bytes). Do not edit.\n"
    f"static const unsigned char {symbol}[] = {{\n" + "\n".join(rows) + "\n};\n"
    f"static const size_t {symbol}Size = {len(data)};\n"
)
dst.write_text(text, encoding="utf-8")
print(f"wrote {dst} ({len(data)} bytes)")
