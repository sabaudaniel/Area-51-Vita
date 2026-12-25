"""Convert the disc's Bink movies to H.264 + AAC for the Vita's hardware decoder
(Support/MoviePlayer/movieplayer_vita.cpp).

  python -I tools/convert_movies.py --ffmpeg <ffmpeg.exe> --src <disc>/MOVIES --out <folder>
         [--lang 0] [--jobs 6] [--only CinemaIntro,Midway]

Reads the *_640x480_30.bik set (the 25 fps files are the same movies for PAL televisions)
and writes <Name>.mp4. Copy them to ux0:data/area51/movies/.
A movie has five stereo tracks, one per language, in the game's order (x_locale.hpp):
0 English, 1 French, 2 German, 3 Italian, 4 Spanish. The Vita file holds one of them.
The movies are game data: keep them out of the repository.
"""
import argparse, concurrent.futures, glob, os, struct, subprocess, sys

SUFFIX = '_640x480_30.bik'

def bik_info(path):
    d = open(path, 'rb').read(44)
    if d[:3] != b'BIK': sys.exit('not a Bink file: ' + path)
    n = struct.unpack('<10I', d[4:44])
    return n[1], n[9]                               # frames, sound tracks

def convert(a, src):
    name = os.path.basename(src)[:-len(SUFFIX)]
    frames, tracks = bik_info(src)
    dst = os.path.join(a.out, name + '.mp4')
    tmp = dst + '.part'
    cmd = [a.ffmpeg, '-v', 'error', '-y', '-i', src, '-map', '0:v:0']
    if tracks:
        cmd += ['-map', '0:a:%d' % min(a.lang, tracks - 1), '-c:a', 'aac', '-b:a', '192k', '-ar', '48000', '-ac', '2']
    cmd += ['-c:v', 'libx264', '-preset', 'slow', '-crf', '17', '-maxrate', '6M', '-bufsize', '6M',
            '-profile:v', 'main', '-level', '3.1', '-refs', '3', '-bf', '2', '-g', '30', '-pix_fmt', 'yuv420p',
            '-colorspace', 'smpte170m', '-color_primaries', 'smpte170m', '-color_trc', 'smpte170m', '-color_range', 'tv',
            '-threads', '4', '-movflags', '+faststart', '-f', 'mp4', tmp]
    r = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if r.returncode or r.stderr.strip():
        return name, 'FAILED: ' + r.stderr.strip()[-300:]
    # Decode the result: every frame there, no decoder error.
    r = subprocess.run([a.ffmpeg, '-v', 'error', '-stats', '-i', tmp, '-map', '0', '-fps_mode', 'passthrough', '-f', 'null', '-'],
                       stdin=subprocess.DEVNULL, capture_output=True, text=True)
    out = r.stderr.replace('\r', '\n').strip().split('\n')
    got = [l for l in out if l.startswith('frame=')]
    n = int(got[-1].split('=')[1].split()[0]) if got else 0
    bad = [l for l in out if l.strip() and not l.startswith('frame=')]
    if r.returncode or bad or n != frames:
        return name, 'FAILED: %d of %d frames %s' % (n, frames, ' '.join(bad)[-200:])
    os.replace(tmp, dst)
    return name, 'ok, %d frames, sound %s, %.1f MB' % (n, 'track %d' % a.lang if tracks else 'none', os.path.getsize(dst) / 1e6)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ffmpeg', default='ffmpeg')
    ap.add_argument('--src', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--lang', type=int, default=0, choices=range(5))
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    a = ap.parse_args()
    only = [n.lower() for n in a.only.split(',') if n]
    src = [f for f in sorted(glob.glob(os.path.join(a.src, '*' + SUFFIX)))
           if not only or os.path.basename(f)[:-len(SUFFIX)].lower() in only]
    if not src: sys.exit('no *%s in %s' % (SUFFIX, a.src))
    os.makedirs(a.out, exist_ok=True)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for name, text in pool.map(lambda f: convert(a, f), src):
            print('%-20s %s' % (name, text), flush=True)
            failed += text.startswith('FAILED')
    print('%d converted, %d failed' % (len(src) - failed, failed))
    sys.exit(1 if failed else 0)

if __name__ == '__main__':
    main()
