#!/usr/bin/env python3
"""Run offline Metal regressions with an existing Linux Mesa 25.0.7 build.

Use a build with freedreno (e.g. tools/air/ci/mk-mesa.sh sp). Pick the
includes and defines from that tree but compile this checkout's AIR sources.
No GPU, shader corpus or modification of the Mesa build is needed.
"""
import json
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
air = here.parents[1] / 'mesa/metal/air'
build = Path(sys.argv[1]).resolve()
commands = json.loads((build / 'compile_commands.json').read_text())
cmd = shlex.split(next(e['command'] for e in commands if e['file'].endswith('/air_run.c')))
flags = cmd[1:cmd.index('-MD')]
flags += [i + '/freedreno' for i in flags if i.startswith('-I') and i.endswith('src')]
flags += ['-fdiagnostics-color=never']
frontend = [air / name for name in ('air_bitcode.c', 'air_finalize.c', 'air_layout.c',
                                    'air_module.c', 'air_to_nir.c', 'air_intrinsics.c')]
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'metal-host'
    subprocess.run([cmd[0], '-I' + str(air), *flags, '-O0', '-Wno-override-init', '-ffunction-sections',
                    '-fdata-sections', '-Wl,--gc-sections', '-o', exe, here / 'metal-host.c', *frontend,
                    '-Wl,--start-group', 'src/freedreno/fdl/libfreedreno_layout.a',
                    'src/gallium/auxiliary/libgallium.a', 'src/compiler/nir/libnir.a',
                    'src/compiler/libcompiler.a',
                    'src/util/libmesa_util.a', 'src/c11/impl/libmesa_util_c11.a', '-Wl,--end-group', '-lm', '-lz', '-lstdc++'],
                   cwd=build, check=True)
    sys.exit(subprocess.run([exe, *sys.argv[2:]], timeout=30).returncode)
