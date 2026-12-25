#!/usr/bin/env python3
"""Prepares the Vita data folder from your own Area 51 discs. Needs Python 3.

  python prepare_data.py "Area 51 (USA).iso" [--ps2 "Area 51 PS2.iso"] [--ffmpeg ffmpeg.exe] [--lang 0]

  the .iso   your own Xbox (USA) disc image
  --ps2      your own PS2 (USA) disc image, or PRELOAD.DFS from it (PRELOAD.000 beside it),
             for the PlayStation button icons; without it those icons are blank
  --ffmpeg   ffmpeg with Bink and libx264, for the cutscenes; found by itself if it is
             beside this script or on the PATH; without it the cutscenes are left out
  --lang     cutscene language: 0 English, 1 French, 2 German, 3 Italian, 4 Spanish
  --out      where the "data" folder is (default: beside the "setup" folder)

Afterwards, copy the "data" folder to ux0: on the Vita. About 6 GB of free space is needed.
"""
import argparse, os, shutil, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SECTOR = 2048

def tool(name, *args):
    if subprocess.run([sys.executable, '-I', os.path.join(HERE, name), *args]).returncode:
        sys.exit('%s failed, see the message above' % name)

def ps2_files(iso, names, out):
    """Copy files from the root folder of a PS2 disc image (ISO 9660)."""
    with open(iso, 'rb') as f:
        f.seek(16 * SECTOR)
        pvd = f.read(SECTOR)
        if pvd[1:6] != b'CD001':
            sys.exit('not a PS2 disc image: ' + iso)
        lba, size = struct.unpack_from('<I4xI', pvd, 156 + 2)
        f.seek(lba * SECTOR)
        root = f.read(size)
        found, i = {}, 0
        while i < len(root):
            n = root[i]
            if n == 0:                                  # records do not cross sectors
                i = (i // SECTOR + 1) * SECTOR
                continue
            lba, size = struct.unpack_from('<I4xI', root, i + 2)
            name = root[i + 33:i + 33 + root[i + 32]].decode('latin-1').split(';')[0].upper()
            found[name] = (lba, size)
            i += n
        for name in names:
            if name not in found:
                sys.exit('%s is not on the disc: is this the PS2 (USA) disc of Area 51?' % name)
            lba, size = found[name]
            f.seek(lba * SECTOR)
            with open(os.path.join(out, name), 'wb') as g:
                while size:
                    d = f.read(min(size, 1 << 20))
                    if not d:
                        sys.exit('the PS2 disc image is cut short')
                    g.write(d)
                    size -= len(d)

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('iso')
    ap.add_argument('--ps2')
    local = os.path.join(HERE, 'ffmpeg.exe')
    ap.add_argument('--ffmpeg', default=local if os.path.isfile(local) else shutil.which('ffmpeg'))
    ap.add_argument('--lang', default='0', choices=list('01234'))
    ap.add_argument('--out', default=os.path.dirname(HERE))
    ap.add_argument('--only-movies', default='', help=argparse.SUPPRESS)
    a = ap.parse_args()
    for f in (a.iso, a.ps2):
        if f and not os.path.isfile(f):
            sys.exit('not found: ' + f)
    data = os.path.join(a.out, 'data', 'area51')
    game = os.path.join(data, 'game')
    if os.path.exists(os.path.join(game, 'BOOT.DFS')):
        sys.exit('already prepared. To start over, delete ' + game)
    movies = os.path.join(a.out, 'MOVIES_original')

    print('1/3 Xbox disc', flush=True)
    os.makedirs(game, exist_ok=True)
    tool('xiso_extract.py', a.iso, game)
    for f in os.listdir(game):                       # Xbox programs: not used on the Vita
        if f.lower().endswith(('.xbe', '.xbx')):
            os.remove(os.path.join(game, f))
    for need in ('BOOT.DFS', 'COMMON.DFS', 'PRELOAD.DFS', 'STRINGS.DFS', 'AUDIO', 'LEVELS'):
        if not os.path.exists(os.path.join(game, need)):
            sys.exit('%s is missing: is this the Xbox (USA) disc of Area 51?' % need)
    if os.path.isdir(os.path.join(game, 'MOVIES')) and not os.path.exists(movies):
        shutil.move(os.path.join(game, 'MOVIES'), movies)

    print('2/3 PlayStation button icons', flush=True)
    if not a.ps2:
        print('    no PS2 disc given: the button icons will be blank')
    elif a.ps2.lower().endswith('.dfs'):
        tool('ps2_icons_to_vita.py', a.ps2, game)
    else:
        with tempfile.TemporaryDirectory(dir=a.out) as tmp:
            ps2_files(a.ps2, ('PRELOAD.DFS', 'PRELOAD.000'), tmp)
            tool('ps2_icons_to_vita.py', os.path.join(tmp, 'PRELOAD.DFS'), game)

    print('3/3 cutscenes (this takes a while)', flush=True)
    if a.ffmpeg:
        only = ['--only', a.only_movies] if a.only_movies else []
        tool('convert_movies.py', '--ffmpeg', a.ffmpeg, '--src', movies,
             '--out', os.path.join(data, 'movies'), '--lang', a.lang, *only)
        shutil.rmtree(movies)
    else:
        print('    ffmpeg was not found: the cutscenes are left out. The originals are in ' + movies)
    print('\nDone. Copy the "data" folder in %s to ux0: on your Vita.' % a.out)

if __name__ == '__main__':
    main()
