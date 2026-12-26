#!/usr/bin/env python3
"""Used by setup.cmd: checks that the file is an Xbox disc image and runs prepare_data.py."""
import os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from xiso_extract import find_partition  # noqa: E402

def is_xbox(path):
    if not os.path.isfile(path):
        return False
    with open(path, 'rb') as f:
        try:
            find_partition(f)
            return True
        except (SystemExit, Exception):
            return False

if len(sys.argv) != 2:
    sys.exit('Drag one file onto setup.cmd: your Xbox (USA) disc image.')
if not is_xbox(sys.argv[1]):
    sys.exit('not an Xbox disc image: ' + sys.argv[1])
sys.exit(subprocess.run([sys.executable, '-I', os.path.join(HERE, 'prepare_data.py'), sys.argv[1]]).returncode)
