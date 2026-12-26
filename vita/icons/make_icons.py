#!/usr/bin/env python3
"""Makes VITA.DFS and VITA.000 in this folder: the button icons that go into the VPK.

    python3 vita/icons/make_icons.py

All icons are drawn here from plain shapes, in the look of a PS2 pad: dark buttons, coloured symbols.
No game art and no other images are used. Every icon is a 32x32 FMT_32_ARGB_8888 XBMP: the game draws
button icons at a fixed size on screen, and the save icon at its own size. Needs only Python 3.
"""
import math, os, struct, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
from dfs_extract import HDR, MAGIC  # noqa: E402

XBOX_PATH = "C:\\GAMEDATA\\A51\\RELEASE\\XBOX\\"    # the game looks its files up under this path

N = 32                                       # icon size in pixels
S = 8                                        # samples per pixel and axis, for smooth edges
W, DARK = (255, 255, 255), (30, 34, 36)
BLUE, RED, PINK, GREEN = (110, 160, 240), (235, 72, 72), (232, 130, 190), (60, 196, 140)

# Shapes: functions of a point, negative inside
def circ(cx, cy, r): return lambda x, y: math.hypot(x-cx, y-cy) - r
def box(x0, y0, x1, y1, r=0):
    cx, cy, w, h = (x0+x1)/2, (y0+y1)/2, (x1-x0)/2-r, (y1-y0)/2-r
    def f(x, y):
        a, b = abs(x-cx)-w, abs(y-cy)-h
        return math.hypot(max(a, 0), max(b, 0)) + min(max(a, b), 0) - r
    return f
def line(pts, t, close=False):
    q = list(pts) + ([pts[0]] if close else [])
    def f(x, y):
        best = 99
        for (ax, ay), (bx, by) in zip(q, q[1:]):
            dx, dy = bx-ax, by-ay
            k = max(0, min(1, ((x-ax)*dx+(y-ay)*dy)/(dx*dx+dy*dy)))
            best = min(best, math.hypot(x-ax-k*dx, y-ay-k*dy))
        return best - t/2
    return f
def poly(*p):
    def f(x, y):
        inside = False
        for (ax, ay), (bx, by) in zip(p, p[1:]+p[:1]):
            if (ay > y) != (by > y) and x < (bx-ax)*(y-ay)/(by-ay)+ax: inside = not inside
        return -1 if inside else 1
    return f

def render(layers, w, h):
    px = bytearray()
    for py in range(h):
        for pxx in range(w):
            c = [0, 0, 0]; n = 0
            for a in range(S):
                for b in range(S):
                    x, y, col = pxx+(b+.5)/S, py+(a+.5)/S, None
                    for f, v in layers:
                        if f(x, y) <= 0: col = v
                    if col:
                        if callable(col): col = col(x, y)
                        n += 1
                        for i in range(3): c[i] += col[i]
            px += bytes([min(255, round(v/n)) for v in c] + [round(n*255/S/S)]) if n else b'\0\0\0\0'
    return bytes(px)


# The icons: layers of (shape, colour), the later ones on top
def ring(f,t): return lambda x,y: abs(f(x,y))-t/2
def mix(a,b,t): t=max(0,min(1,t)); return tuple(p+(q-p)*t for p,q in zip(a,b))
def lit(a,b): return lambda x,y: mix(a,b,(x*.45+y)/42)          # light from the upper left
RIM=lit((190,190,196),(34,34,38)); FACE=lit((92,92,98),(36,36,40)); EDGE=(14,14,16); INK=(226,226,230)
disc=[(circ(16,16,15.8),EDGE),(circ(16,16,14.8),RIM),(circ(16,16,13.3),FACE)]
stick=[(circ(16,16,15.8),EDGE),(circ(16,16,14.8),lit((120,120,126),(44,44,48))),(circ(16,16,12.6),lit((52,52,56),(84,84,90)))]
plate=[(box(.4,2.6,31.6,29.4,4),EDGE),(box(1.4,3.6,30.6,28.4,3.2),RIM),(box(2.8,5,29.2,27,2.2),FACE)]
G={'L':[[(0,0),(0,1),(1,1)]],'R':[[(0,1),(0,0),(.72,0),(1,.13),(1,.42),(.72,.55),(0,.55)],[(.5,.55),(1,1)]],
 '1':[[(.1,.2),(.5,0),(.5,1)],[(.05,1),(.95,1)]],'2':[[(0,.14),(.2,0),(.8,0),(1,.15),(1,.38),(0,1),(1,1)]],
 '3':[[(0,0),(.8,0),(1,.14),(1,.36),(.8,.48),(.35,.48)],[(.8,.48),(1,.62),(1,.86),(.8,1),(0,1)]]}
def text(s,x,y,w,h,gap,t):
    o=[]
    for c in s:
        o+=[line([(x+a*w,y+b*h) for a,b in st],t) for st in G[c]]; x+=w+gap
    return lambda X,Y:min(f(X,Y) for f in o)
B='UI_BUTTONSPS2_'; o={}
o[B+'X']=disc+[(line([(10.6,10.6),(21.4,21.4)],2.5),BLUE),(line([(21.4,10.6),(10.6,21.4)],2.5),BLUE)]
o[B+'CIRCLE']=disc+[(ring(circ(16,16,6.7),2.5),RED)]
o[B+'SQUARE']=disc+[(line([(10.3,10.3),(21.7,10.3),(21.7,21.7),(10.3,21.7)],2.4,True),PINK)]
o[B+'TRIANGLE']=disc+[(line([(16,8.4),(23,20.4),(9,20.4)],2.4,True),GREEN)]
for n in('L1','R1','L2','R2'): o[B+n]=plate+[(text(n,7.4,10.4,6.4,11.2,4.4,2.5),INK)]
for k,n in(('STICKL','L3'),('STICKR','R3')): o[B+k]=stick+[(text(n,8.6,11,5.6,10,3.6,2.3),INK)]
for k,n in(('L','L'),('R','R')): o['UI_VITA_'+k]=plate+[(text(n,12,10,8,12,0,2.8),INK)]
U=[((10.6,.8),(21.4,.8),(21.4,9.6),(16,15),(10.6,9.6))]; arm={'U':U[0],'D':tuple((x,32-y) for x,y in U[0])}
arm['L']=tuple((y,x) for x,y in arm['U']); arm['R']=tuple((y,x) for x,y in arm['D'])
def shrink(p,k): cx=sum(a for a,_ in p)/5; cy=sum(b for _,b in p)/5; return tuple((cx+(a-cx)*k,cy+(b-cy)*k) for a,b in p)
for k,on in(('UP','U'),('DOWN','D'),('LEFT','L'),('RIGHT','R'),('UPDOWN','UD'),('LEFTRIGHT','LR')):
    l=[]
    for a,p in arm.items():
        l+=[(poly(*p),lit((150,150,156),(60,60,64))),(poly(*shrink(p,.8)),(244,244,248) if a in on else lit((84,84,90),(48,48,52)))]
    o[B+'DIRECTIONAL'+k]=l
F={'S':[[(1,0),(0,0),(0,.5),(1,.5),(1,1),(0,1)]],'T':[[(0,0),(1,0)],[(.5,0),(.5,1)]],'A':[[(0,1),(0,.3),(.5,0),(1,.3),(1,1)],[(0,.62),(1,.62)]]}
G.update(F); tri=[(8,16.5),(8,29),(25,22.7)]
o[B+'START']=[(text('START',2.6,3.2,4.1,8.2,1.65,1.5),INK),(poly(*tri),lit((130,130,136),(70,70,76))),(line(tri,1.5,True),lit((210,210,214),(110,110,116)))]
P=lit((190,190,196),(110,110,116)); SCR=lit((70,70,76),(36,36,40))
for k,c in(('TL',(8.6,13.6)),('TR',(23.4,13.6)),('BL',(8.6,18.4)),('BR',(23.4,18.4))):
    o['UI_VITA_TOUCH_'+k]=[(box(0,5,32,27,4),P),(box(2,7,30,25,2.4),SCR),(circ(*c,4.2),(244,244,248))]
o['UI_PS2_AUTOSAVE']=[(poly((5,2),(22,2),(28,8),(28,30),(5,30)), W), (poly((7.5,4.5),(21,4.5),(25.5,9),(25.5,27.5),(7.5,27.5)), DARK),
        (box(9.8,6,12.2,12), W), (box(13.8,6,16.2,12), W), (box(17.8,6,20.2,12), W),
        (line([(16.5,14.5),(16.5,22)], 3), W), (poly((11,19.5),(22,19.5),(16.5,25.5)), W)]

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
    files = []
    for name, layers in sorted(o.items()):
        rgba = render(layers, N, N)
        bgra = b''.join(bytes((rgba[i+2], rgba[i+1], rgba[i], rgba[i+3])) for i in range(0, len(rgba), 4))
        files.append((name, '.XBMP', struct.pack('<8i', len(bgra), 0, N, N, N, 3, 0, 3) + bgra))
    write_dfs(HERE, files)
    print('%d icons -> %s' % (len(files), HERE))

if __name__ == '__main__':
    main()
