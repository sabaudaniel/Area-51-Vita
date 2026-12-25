#!/usr/bin/env python3
"""List or extract an Area 51 DFS archive (NAME.DFS + NAME.000, NAME.001, ...).

    python -I dfs_extract.py <NAME.DFS> list [substring]
    python -I dfs_extract.py <NAME.DFS> extract <out_dir> [substring ...]

Format (xCore/Entropy/IOManager/io_dfs.hpp, version 3, little-endian):
  header: Magic 'XDFS', Version, Checksum, SectorSize, SplitSize, nFiles,
          nSubFiles, StringsLength, then four u32 offsets from the header start:
          SubFileTable, Files, Checksums, Strings.
  subfile entry: u32 Offset, u32 ChecksumIndex. Offset is where that part
          ENDS in the concatenated data (dfsTool/dfs.cpp walks it that way).
  file entry: u32 Name1, Name2, Path, Ext (string-table offsets), u32
          DataOffset (into the concatenated parts), u32 Length.
  name = Path + Name1 + Name2 + Ext (io_dfs.cpp, dfs_BuildFileName).
"""
import os
import struct
import sys

HDR = struct.Struct("<IiIiIiii IIII")
MAGIC = 0x58444653  # 'XDFS' as a little-endian multichar constant


def safe_relpath(name):
    """Archive names are absolute build-machine paths
    ('C:/GAMEDATA/A51/RELEASE/PS2/FOO.XBMP'). Keep only what follows the
    RELEASE/<platform>/ root, drop any drive or leading slash, and refuse '..',
    so an entry can never be written outside the output folder."""
    parts = [p for p in name.replace("\\", "/").split("/") if p not in ("", ".")]
    if parts and parts[0].endswith(":"):
        parts = parts[1:]
    upper = [p.upper() for p in parts]
    if "RELEASE" in upper:
        i = upper.index("RELEASE")
        parts = parts[i + 2:]  # skip RELEASE/<platform>
    if not parts or ".." in parts:
        sys.exit("refusing unsafe archive path: %r" % name)
    return "/".join(parts)


def cstr(buf, off):
    end = buf.index(b"\0", off)
    return buf[off:end].decode("latin-1")


class Dfs:
    def __init__(self, path):
        self.path = path
        raw = open(path, "rb").read()
        (magic, version, _crc, self.sector, self.split, nfiles, nsub, slen,
         o_sub, o_files, _o_crc, o_str) = HDR.unpack_from(raw, 0)
        if magic != MAGIC or version != 3:
            sys.exit("%s: not a v3 DFS (magic 0x%08X, version %d)" % (path, magic, version))
        self.part_ends = [struct.unpack_from("<II", raw, o_sub + 8 * i)[0] for i in range(nsub)]
        strings = raw[o_str:o_str + slen]
        self.files = []
        for i in range(nfiles):
            n1, n2, p, e, data, length = struct.unpack_from("<6I", raw, o_files + 24 * i)
            name = cstr(strings, p) + cstr(strings, n1) + cstr(strings, n2) + cstr(strings, e)
            self.files.append((name.replace("\\", "/"), data, length))
        stem = os.path.splitext(path)[0]
        self.parts = ["%s.%03d" % (stem, i) for i in range(nsub)]

    def read(self, offset, length):
        out = bytearray()
        while length:
            i = next(k for k, end in enumerate(self.part_ends) if offset < end)
            start = self.part_ends[i - 1] if i else 0
            n = min(length, self.part_ends[i] - offset)
            with open(self.parts[i], "rb") as f:
                f.seek(offset - start)
                chunk = f.read(n)
            if len(chunk) != n:
                sys.exit("%s is shorter than its DFS header says" % self.parts[i])
            out += chunk
            offset += n
            length -= n
        return bytes(out)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    d = Dfs(sys.argv[1])
    cmd = sys.argv[2]
    if cmd == "list":
        sub = sys.argv[3].lower() if len(sys.argv) > 3 else ""
        for name, off, length in d.files:
            if sub in name.lower():
                print("%10d  %s" % (length, name))
        print("# %d files, %d parts, sector %d" % (len(d.files), len(d.parts), d.sector),
              file=sys.stderr)
    elif cmd == "extract":
        out = sys.argv[3]
        subs = [s.lower() for s in sys.argv[4:]]
        n = 0
        for name, off, length in d.files:
            if subs and not any(s in name.lower() for s in subs):
                continue
            dst = os.path.join(out, *safe_relpath(name).split("/"))
            if not os.path.abspath(dst).startswith(os.path.abspath(out) + os.sep):
                sys.exit("refusing to write outside %s: %s" % (out, dst))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "wb") as f:
                f.write(d.read(off, length))
            n += 1
        print("extracted %d files" % n)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
