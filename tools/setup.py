#!/usr/bin/env python3
"""Used by setup.cmd: tells the Xbox and the PS2 disc image apart and runs prepare_data.py."""
import os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from xiso_extract import find_partition  # noqa: E402

def kind(path):
    with open(path, 'rb') as f:
        f.seek(16 * 2048)
        if f.read(6)[1:] == b'CD001':
            f.seek(16 * 2048 + 8)
            if f.read(11) == b'PLAYSTATION':
                return 'ps2'
        try:
            find_partition(f)
            return 'xbox'
        except (SystemExit, Exception):
            return None

found = {}
for p in sys.argv[1:]:
    if p:
        k = kind(p) if os.path.isfile(p) else None
        if not k:
            sys.exit('not an Xbox or PS2 disc image: ' + p)
        found[k] = p
if 'xbox' not in found:
    sys.exit('The Xbox (USA) disc image is needed.')
cmd = [sys.executable, '-I', os.path.join(HERE, 'prepare_data.py'), found['xbox']]
if 'ps2' in found:
    cmd += ['--ps2', found['ps2']]
sys.exit(subprocess.run(cmd).returncode)
