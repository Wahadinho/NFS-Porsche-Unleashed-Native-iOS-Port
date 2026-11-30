"""Image loading shared by discover.py / gen.py.

NFS_PATCH_OVERLAY=<file>: byte ranges (u32 addr, u32 len, bytes) applied to the image first
  (the in-memory patches nfs5.dll makes to nfs5.exe, extracted by the runtime).
NFS_RELOCS=<json>: relocation slots from synth_relocs.py for images shipped without relocations.
"""
import os, json, struct


def mapped_image(pe):
    img = bytearray(pe.get_memory_mapped_image())
    ov = os.environ.get('NFS_PATCH_OVERLAY')
    if ov:
        base = pe.OPTIONAL_HEADER.ImageBase
        d = open(ov, 'rb').read(); i = 0
        while i < len(d):
            addr, n = struct.unpack_from('<II', d, i); i += 8
            img[addr - base:addr - base + n] = d[i:i + n]; i += n
    return bytes(img)


def reloc_slots(pe):
    rf = os.environ.get('NFS_RELOCS')
    if rf:
        return set(json.load(open(rf))['relocs'])
    base = pe.OPTIONAL_HEADER.ImageBase
    out = set()
    for blk in getattr(pe, 'DIRECTORY_ENTRY_BASERELOC', []):
        for e in blk.entries:
            if e.type == 3:
                out.add(base + e.rva)
    return out
