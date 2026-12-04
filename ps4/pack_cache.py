#!/usr/bin/env python3
"""The PC's shader cache (xlate/, spirv/) as one file for the package: runtime/nvn/vulkan/shaders.c pack_read.
"SWPK0001", u32 count, u32 0, entries {u64 FNV-1a of the name ("xlate/<id>/<file>"), u64 offset, u32 size, u32 0}
sorted by hash, then the files."""
import os, struct, sys

def fnv(s):
    h = 0xcbf29ce484222325
    for c in s.encode():
        h = ((h ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h

root, out = sys.argv[1], sys.argv[2]
files = []
for sub in ("xlate", "spirv"):
    for d, _, names in os.walk(os.path.join(root, sub)):
        for n in names:
            p = os.path.join(d, n)
            files.append((fnv(os.path.relpath(p, root).replace(os.sep, "/")), p))
files.sort()
assert len({h for h, _ in files}) == len(files), "name hash collision"
off = 16 + 24 * len(files)
ents = []
for h, p in files:
    n = os.path.getsize(p)
    ents.append(struct.pack("<QQII", h, off, n, 0))
    off += n
with open(out, "wb") as f:
    f.write(b"SWPK0001" + struct.pack("<II", len(files), 0) + b"".join(ents))
    for _, p in files:
        with open(p, "rb") as g:
            f.write(g.read())
print(f"shader cache: {len(files)} files, {off >> 20} MB -> {out}")
