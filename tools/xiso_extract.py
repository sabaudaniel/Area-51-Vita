#!/usr/bin/env python3
"""Extract an Xbox (XDVDFS) disc image to a folder.

    python -I xiso_extract.py <image.iso> <out_dir> [--only default.xbe]

Handles both a bare XISO and a full Redump dump (video partition first): the
game partition is found by probing the known partition offsets for the
"MICROSOFT*XBOX*MEDIA" volume descriptor.
"""
import os
import struct
import sys

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
# bare XISO, Redump XGD1 (2002-era games like this one), XGD2, XGD3
PARTITION_OFFSETS = (0, 0x18300000, 0x02080000, 0x0FD90000)
ATTR_DIR = 0x10


def find_partition(f):
    for off in PARTITION_OFFSETS:
        f.seek(off + 32 * SECTOR)
        hdr = f.read(SECTOR)
        if hdr[:20] == MAGIC and hdr[0x7EC:0x7EC + 20] == MAGIC:
            root_sector, root_size = struct.unpack_from("<II", hdr, 20)
            return off, root_sector, root_size
    sys.exit("No XDVDFS volume descriptor found -- not an Xbox disc image?")


def walk_dir(f, base, sector, size, prefix):
    """Yield (relative path, is_dir, start_sector, size) for one directory.

    A directory is a binary tree of entries; each entry's left/right fields are
    offsets in 4-byte units from the start of the directory (0 = no child)."""
    if size == 0:
        return
    f.seek(base + sector * SECTOR)
    data = f.read(size)
    seen = set()
    stack = [0]
    while stack:
        off = stack.pop()
        if off in seen or off * 4 + 14 > len(data):
            continue
        seen.add(off)
        left, right, start, length, attr, nlen = struct.unpack_from("<HHIIBB", data, off * 4)
        if left == 0xFFFF and right == 0xFFFF:  # sector padding
            continue
        name = data[off * 4 + 14: off * 4 + 14 + nlen].decode("latin-1")
        if left:
            stack.append(left)
        if right:
            stack.append(right)
        path = prefix + name
        if attr & ATTR_DIR:
            yield path, True, start, length
            yield from walk_dir(f, base, start, length, path + "/")
        else:
            yield path, False, start, length


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    only = None
    if "--only" in sys.argv:
        only = sys.argv[sys.argv.index("--only") + 1].lower()
        args = [a for a in args if a.lower() != only]
    if len(args) != 2:
        sys.exit(__doc__)
    image, out = args
    with open(image, "rb") as f:
        base, root_sector, root_size = find_partition(f)
        print("XDVDFS partition at 0x%X" % base)
        files = total = 0
        for path, is_dir, start, length in walk_dir(f, base, root_sector, root_size, ""):
            if only and path.lower() != only:
                continue
            dst = os.path.join(out, *path.split("/"))
            if is_dir:
                os.makedirs(dst, exist_ok=True)
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            f.seek(base + start * SECTOR)
            remaining = length
            with open(dst, "wb") as o:
                while remaining:
                    chunk = f.read(min(remaining, 8 << 20))
                    if not chunk:
                        sys.exit("Image truncated while reading " + path)
                    o.write(chunk)
                    remaining -= len(chunk)
            files += 1
            total += length
        print("%d files, %.1f MiB" % (files, total / 1048576.0))


if __name__ == "__main__":
    main()
