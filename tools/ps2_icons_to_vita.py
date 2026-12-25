#!/usr/bin/env python3
"""Build VITA.DFS / VITA.000: the PS2 button prompts and PS2 UI icons, converted
for the Vita build (which loads the Xbox data set).

    python -I ps2_icons_to_vita.py <PS2 PRELOAD.DFS> <out_dir> [--png <png_dir>]

Why: the Vita reports itself as a PS2 pad, so the UI asks for UI_ButtonsPS2_*.xbmp
and UI_PS2_*.xbmp (ui_manager.cpp). Those exist only in the PS2 PRELOAD archive,
in the PS2 form: 8-bit palettized (FMT_P8_ABGR_8888), the palette in the GS's
CSM1 order (FLAG_PS2_CLUT_SWIZZLED) and alpha 0..128 (the GS's 1.0 is 0x80).

This writes each one as a plain FMT_32_ARGB_8888 XBMP (the form the Xbox fonts
use: flags VALID|DATA_OWNED, no mips), and packs them into a one-part DFS whose
entries use the Xbox archive's path, so the game finds them by the same names.
Nothing here is committed: the output is game data, built from the user's disc.

XBMP header (x_bitmap_io.cpp, io_buffer): eight s32, DataSize, ClutSize, Width,
Height, PW, Flags, NMips, Format; then DataSize bytes of pixels, then the clut.
"""

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dfs_extract import Dfs, HDR, MAGIC  # noqa: E402

FMT_32_ARGB_8888 = 3
FMT_P8_ABGR_8888 = 39
FLAG_VALID = 1 << 0
FLAG_DATA_OWNED = 1 << 1
FLAG_PS2_CLUT_SWIZZLED = 1 << 8

XBOX_PATH = "C:\\GAMEDATA\\A51\\RELEASE\\XBOX\\"
WANTED = ("UI_BUTTONSPS2_", "UI_PS2_")


def csm1(i):
    """GS CSM1 palette order: in each 32-entry block, entries 8-15 and 16-23
    are swapped."""
    return (i & ~0x18) | ((i & 0x08) << 1) | ((i & 0x10) >> 1)


def convert(raw, name):
    ds, cs, w, h, pw, flags, nmips, fmt = struct.unpack_from("<8i", raw, 0)
    if fmt != FMT_P8_ABGR_8888 or cs != 1024 or nmips != 0 or ds != pw * h:
        sys.exit("%s: unexpected form (fmt %d, clut %d, mips %d, %dx%d pw %d)"
                 % (name, fmt, cs, nmips, w, h, pw))
    pix = raw[32:32 + ds]
    clut = raw[32 + ds:32 + ds + cs]
    swz = bool(flags & FLAG_PS2_CLUT_SWIZZLED)
    pal = []
    for i in range(256):
        j = csm1(i) if swz else i
        r, g, b, a = clut[4 * j:4 * j + 4]  # P8_ABGR: a little-endian u32, bytes R,G,B,A
        a = min(255, (a * 255 + 64) // 128)  # GS alpha 0..128 -> 0..255
        pal.append((r, g, b, a))
    out = bytearray()
    for y in range(h):
        for x in range(w):
            r, g, b, a = pal[pix[y * pw + x]]
            out += bytes((b, g, r, a))  # ARGB_8888: a little-endian u32, bytes B,G,R,A
    hdr = struct.pack("<8i", len(out), 0, w, h, w, FLAG_VALID | FLAG_DATA_OWNED, 0, FMT_32_ARGB_8888)
    return hdr + bytes(out), (w, h, pal, pix, pw)


def write_png(path, w, h, rgba):
    import zlib
    rows = b"".join(b"\0" + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))

    def chunk(t, d):
        c = t + d
        return struct.pack(">I", len(d)) + c + struct.pack(">I", zlib.crc32(c) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def write_dfs(out_dir, files):
    """files: list of (STEM, EXT, data). One part (VITA.000), no checksums
    (io_device.cpp checks them only when pChecksums is set)."""
    strings = bytearray()
    offs = {}

    def s(text):
        if text not in offs:
            offs[text] = len(strings)
            strings.extend(text.encode("latin-1") + b"\0")
        return offs[text]
    s("")
    entries, blob = [], bytearray()
    for stem, ext, data in files:
        entries.append((s(stem), s(""), s(XBOX_PATH), s(ext), len(blob), len(data)))
        blob += data
        blob += b"\0" * (-len(blob) % 16)
    # io_request.cpp asserts that DFS reads are whole 32 KB blocks (the unit
    # the original archives are checksummed in), so the part is padded to one.
    blob += b"\0" * (-len(blob) % 32768)
    n = len(entries)
    o_sub = HDR.size
    o_files = o_sub + 8
    o_str = o_files + 24 * n
    hdr = HDR.pack(MAGIC, 3, 0, 2048, 0x0F000000, n, 1, len(strings), o_sub, o_files, 0, o_str)
    head = hdr + struct.pack("<II", len(blob), 0)
    for e in entries:
        head += struct.pack("<6I", *e)
    head += bytes(strings)
    head += b"\0" * (-len(head) % 2048)
    with open(os.path.join(out_dir, "VITA.DFS"), "wb") as f:
        f.write(head)
    with open(os.path.join(out_dir, "VITA.000"), "wb") as f:
        f.write(blob)


def main():
    args = sys.argv[1:]
    png_dir = None
    if "--png" in args:
        i = args.index("--png")
        png_dir = args[i + 1]
        del args[i:i + 2]
    if len(args) != 2:
        sys.exit(__doc__)
    src, out_dir = args
    os.makedirs(out_dir, exist_ok=True)
    if png_dir:
        os.makedirs(png_dir, exist_ok=True)
    d = Dfs(src)
    files = []
    for name, off, length in d.files:
        base = name.replace("\\", "/").split("/")[-1].upper()
        if not base.startswith(WANTED) or not base.endswith(".XBMP"):
            continue
        xbmp, (w, h, pal, pix, pw) = convert(d.read(off, length), base)
        stem, ext = os.path.splitext(base)
        files.append((stem, ext, xbmp))
        if png_dir:
            rgba = bytearray()
            for y in range(h):
                for x in range(w):
                    rgba += bytes(pal[pix[y * pw + x]])
            write_png(os.path.join(png_dir, stem + ".png"), w, h, bytes(rgba))
    if not files:
        sys.exit("no UI_ButtonsPS2_* / UI_PS2_* bitmaps in %s" % src)
    write_dfs(out_dir, files)
    print("VITA.DFS: %d bitmaps -> %s" % (len(files), out_dir))


if __name__ == "__main__":
    main()
