#!/usr/bin/env python3
import os
from pathlib import Path
import subprocess
import tempfile
root=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='audio-fifo-') as tmp:
    binary=Path(tmp)/('test.exe' if os.name=='nt' else 'test')
    subprocess.run([os.environ.get('CC','cc'),'-std=gnu17','-O2','-UNDEBUG',
        str(root/'tests/test_audio_fifo.c'),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True,timeout=120)
