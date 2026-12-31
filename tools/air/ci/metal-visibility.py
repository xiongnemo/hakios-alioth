#!/usr/bin/env python3
"""Run the driver's actual visibility methods against a fake Mesa query queue on Linux."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = (here.parents[2] / 'devices/redmi-k40/overlays/userland/src/alioth_metal.m').read_text()


def between(start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    (root / 'query.inc').write_text(between('@interface AliothMetalQuery :', '@end') + '@end\n')
    (root / 'steps.inc').write_text(between('- (void)aliothQueryStep:', '/*\n * (the K40\'s, 11-16) -setBytes:'))
    (root / 'setter.inc').write_text(between('- (void)setVisibilityResultMode:', '- (void)setVertexAmplificationCount:'))
    (root / 'end.inc').write_text(between('/* (the K40\'s, 11-16) a visibility query still on',
                                          'if (!_ended && !_drew && (_clears'))
    (root / 'state.inc').write_text(between('id _visibility;', 'unsigned _colorCount;'))
    inc = subprocess.check_output(['gcc', '-print-file-name=include'], text=True).strip()
    subprocess.run(['clang', '-fobjc-runtime=gcc', '-idirafter', inc, '-I', root, '-Wall', '-Werror',
                    here / 'metal-visibility.m', '-l:libobjc.so.4', '-o', root / 'test'], check=True)
    raise SystemExit(subprocess.run([root / 'test'], timeout=15).returncode)
