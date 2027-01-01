#!/usr/bin/env python3
"""Device buffers and metal_isam_ssbo=1 from AIR to the command stream, on a Linux Mesa 25.0.7 build with freedreno.

The build needs tools/mesa/metal/fd6-write-before-isam.patch and ir3-without-isam.patch (tools/air/ci/mk-mesa.sh sp has
them) and its libhakios.air.so made once, whose link line gives the libraries. This checkout's AIR sources are compiled
here, with the fixtures of tools/air (llvm-as, or LLVM_AS). No GPU, and nothing in the build is changed.
usage: isam-host.py BUILD
"""
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
air = here.parents[1] / 'mesa/metal/air'
fixtures = here.parent
build = Path(sys.argv[1]).resolve()
commands = json.loads((build / 'compile_commands.json').read_text())
cmd = shlex.split(next(e['command'] for e in commands if e['file'].endswith('/air_metal.c')))
flags = [f for f in cmd[1:cmd.index('-MD')] if not f.startswith('-O')] + ['-O1', '-fdiagnostics-color=never']
source = next(i[2:] for i in flags if i.startswith('-I') and i.endswith('src/freedreno') and i.startswith('-I..'))
flags += [f'-I{air}', f'-I{source}/../gallium/drivers/freedreno', '-Isrc/freedreno/isa', f'-I{source}/isa']

library = 'src/gallium/drivers/freedreno/libhakios.air.so'
link = shlex.split(subprocess.run(['ninja', '-t', 'commands', library], cwd=build, check=True, capture_output=True,
                                  text=True).stdout.splitlines()[-1])
# what the library is linked from, without the front end, which is compiled here. (isam-host.c's drm functions are found
# before libdrm's.)
libraries = [a for a in link[1:] if a.endswith(('.a', '.so')) and not a.endswith('/libair.a') and a != library or
             a.startswith(('-l', '-L', '-pthread', '-Wl,--')) and a != '-Wl,--no-undefined']
frontend = [air / n for n in ('air_bitcode.c', 'air_finalize.c', 'air_intrinsics.c', 'air_layout.c', 'air_module.c',
                              'air_serialize.c', 'air_to_nir.c')]



def reads_of(name, body):
    """isam_read.ll with one read-only buffer of uints, t, and BODY between the thread's place, %xy, and its sum, %s."""
    text = (fixtures / 'isam_read.ll').read_text()
    head = text[text.index('source_filename'):text.index('declare void')]
    meta = text[text.index('!air.version'):]
    words = next(l for l in meta.splitlines() if l.startswith('!5 = '))
    image = next(l for l in meta.splitlines() if l.startswith('!8 = ')).replace('!8 = !{i32 3', '!6 = !{i32 1')
    place = next(l for l in meta.splitlines() if l.startswith('!10 = ')).replace('!10 = !{i32 5', '!7 = !{i32 2')
    meta = meta[:meta.index('!4 = ')].replace('@isam_read,', f'@{name},')
    return f'''{head}declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
define void @{name}(ptr addrspace(1) %t, ptr addrspace(1) %out, <2 x i32> %gid) {{
entry:
  %x = extractelement <2 x i32> %gid, i32 0
  %y = extractelement <2 x i32> %gid, i32 1
  %x7 = mul i32 %x, 7
  %y13 = mul i32 %y, 13
  %xy = add i32 %x7, %y13
{body}
  %v = insertelement <4 x i32> zeroinitializer, i32 %s, i32 0
  tail call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x i32> %v, i32 0, i32 0)
  ret void
}}
{meta}!4 = !{{!5, !6, !7}}
{words}
{image}
{place}
'''


def each(count, width, step, mask):
    """COUNT loads of WIDTH uints, STEP numbers apart (or anywhere in 4096, with MASK), added up"""
    kind = 'i32' if width == 1 else f'<{width} x i32>'
    lines, total = [], '0'
    for k in range(count):
        lines += [f'  %q{k} = add i32 %xy, {k * step}',
                  f'  %m{k} = and i32 %q{k}, 4095' if mask else f'  %m{k} = add i32 %q{k}, 0',
                  f'  %i{k} = zext i32 %m{k} to i64',
                  f'  %g{k} = getelementptr inbounds {kind}, ptr addrspace(1) %t, i64 %i{k}',
                  f'  %w{k} = load {kind}, ptr addrspace(1) %g{k}, align {4 * width}']
        for c in range(width):
            lines += [f'  %c{k}_{c} = ' + (f'add i32 %w{k}, 0' if width == 1 else f'extractelement {kind} %w{k}, i32 {c}'),
                      f'  %a{k}_{c} = add i32 {total}, %c{k}_{c}']
            total = f'%a{k}_{c}'
    return '\n'.join(lines + [f'  %s = add i32 {total}, 0'])


# System Check's metal.read.price, price_device
LOOP = '''  br label %l
l:
  %k = phi i32 [ 0, %entry ], [ %k1, %l ]
  %a = phi i32 [ 0, %entry ], [ %s, %l ]
  %k37 = mul i32 %k, 37
  %q = add i32 %xy, %k37
  %m = and i32 %q, 4095
  %i = zext i32 %m to i64
  %g = getelementptr inbounds i32, ptr addrspace(1) %t, i64 %i
  %w = load i32, ptr addrspace(1) %g, align 4
  %s = add i32 %w, %a
  %k1 = add i32 %k, 1
  %c = icmp eq i32 %k1, 64
  br i1 %c, label %e, label %l
e:'''

with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    exe = tmp / 'isam-host'
    built = subprocess.run([cmd[0], f'-I{air}', *flags, '-Wno-override-init', '-Wno-discarded-qualifiers',
                            '-o', exe, here / 'isam-host.c', *frontend, *libraries, '-lm', '-lstdc++',
                            '-Wl,--build-id=sha1'], cwd=build)
    if built.returncode:
        sys.exit('isam-host.py: not built')
    texts = {n: (fixtures / f'{n}.ll').read_text()
             for n in ('isam_read', 'isam_read_fs', 'isam_read_vs', 'isam_write', 'isam_write_fs', 'bytes_wide')}
    texts.update(isam_loop=reads_of('isam_loop', LOOP),
                 isam_few=reads_of('isam_few', each(8, 1, 37, True)),
                 isam_rows=reads_of('isam_rows', each(4, 1, 1, False)),
                 isam_waves=reads_of('isam_waves', each(36, 1, 37, True)),
                 isam_spill=reads_of('isam_spill', each(64, 2, 37, True)))
    # the same kernel with its input at the last texture there is
    texts['isam_full'] = texts['isam_read'].replace('!"air.texture", !"air.location_index", i32 1,',
                                                    '!"air.texture", !"air.location_index", i32 30,')
    assert texts['isam_full'] != texts['isam_read']
    for name, text in texts.items():
        subprocess.run([os.environ.get('LLVM_AS', 'llvm-as'), '-o', tmp / f'{name}.bc', '-'], input=text, text=True,
                       check=True)
    # Twice over one cache directory: a translation or a shader kept for one setting and taken for the other shows as
    # the wrong instructions in the second round.
    rc = 0
    programs = {}
    cache = tmp / 'cache'
    for debug in ('', 'gmem', ''):
        for switch in ('0', '1'):
            env = {k: v for k, v in os.environ.items() if not k.startswith(('HAKIOS_', 'IR3_', 'FD_', 'RWA_', 'MESA_'))}
            env.update(HAKIOS_METAL_ISAM_SSBO=switch, MESA_SHADER_CACHE_DIR=str(cache), FD_MESA_DEBUG=debug)
            r = subprocess.run([exe, tmp], env=env, timeout=600, stdout=subprocess.PIPE, text=True)
            print(r.stdout, end='', flush=True)
            rc |= r.returncode
            for line in r.stdout.splitlines():
                if line.startswith('program '):
                    name, crc = line.split(':')[0].split()[1:]
                    programs.setdefault((name, switch), set()).add(crc)
    # one program each, and where isam is not worth it the one the switch is not in
    for name in sorted({n for n, _ in programs}):
        off, on = programs[name, '0'], programs[name, '1']
        if len(off) != 1 or len(on) != 1 or (off == on) != (name in ('isam_rows', 'isam_waves', 'isam_spill')):
            print(f'FAIL {name}: {off} with the switch off, {on} with it on')
            rc = 1
    kept = [f for f in cache.glob('hakios-air-*/*')]
    print(f'isam-host.py: {len(kept)} translations kept of {len(texts)} modules')
    # (none at all in a build without a shader cache)
    sys.exit(rc != 0 or len(kept) not in (0, 2 * len(texts)))