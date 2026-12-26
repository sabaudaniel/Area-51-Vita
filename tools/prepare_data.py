#!/usr/bin/env python3
"""Prepares the Vita data folder from your own Area 51 disc. Needs Python 3.

  python prepare_data.py "Area 51 (USA).iso" [--ffmpeg ffmpeg.exe] [--lang 0]

  the .iso   your own Xbox (USA) disc image
  --ffmpeg   ffmpeg with Bink and libx264, for the cutscenes; found by itself if it is
             beside this script or on the PATH; without it the cutscenes are left out
  --lang     cutscene language: 0 English, 1 French, 2 German, 3 Italian, 4 Spanish
  --out      where the "data" folder is (default: beside the "setup" folder)

Afterwards, copy the "data" folder to ux0: on the Vita. About 6 GB of free space is needed.
"""
import argparse, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))

def tool(name, *args):
    if subprocess.run([sys.executable, '-I', os.path.join(HERE, name), *args]).returncode:
        sys.exit('%s failed, see the message above' % name)

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('iso')
    local = os.path.join(HERE, 'ffmpeg.exe')
    ap.add_argument('--ffmpeg', default=local if os.path.isfile(local) else shutil.which('ffmpeg'))
    ap.add_argument('--lang', default='0', choices=list('01234'))
    ap.add_argument('--out', default=os.path.dirname(HERE))
    ap.add_argument('--only-movies', default='', help=argparse.SUPPRESS)
    a = ap.parse_args()
    if not os.path.isfile(a.iso):
        sys.exit('not found: ' + a.iso)
    data = os.path.join(a.out, 'data', 'area51')
    game = os.path.join(data, 'game')
    if os.path.exists(os.path.join(game, 'BOOT.DFS')):
        sys.exit('already prepared. To start over, delete ' + game)
    movies = os.path.join(a.out, 'MOVIES_original')

    print('1/2 Xbox disc', flush=True)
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

    print('2/2 cutscenes (this takes a while)', flush=True)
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
