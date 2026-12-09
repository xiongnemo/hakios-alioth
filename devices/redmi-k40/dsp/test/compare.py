#!/usr/bin/env python3
"""The DSP's byte comparison: isp_hvx_test's sections (qemu-hexagon) against isp_ref's (camera_isp.c on the computer,
and on arm64 with its NEON road when given). Exact for the unpack, the add and cases A-D; case E (float gains on the
computer's side) within 2 codes. Prints a table (and appends it to $GITHUB_STEP_SUMMARY); exit 1 on any failure.
usage: compare.py DSP.bin REF.bin [REF_ARM64.bin]"""
import os
import struct
import sys


def sections(path):
    data = open(path, 'rb').read()
    out, i = {}, 0
    while i < len(data):
        magic, name, n = struct.unpack_from('<8s20sI', data, i)
        if magic[:5] != b'HKSEC':
            raise SystemExit(f'{path}: not a section at {i}')
        i += 32
        out[name.rstrip(b'\0').decode()] = data[i:i + n]
        i += n
    return out


def diff(a, b):
    if len(a) != len(b):
        return None, None
    n = sum(1 for x, y in zip(a, b) if x != y)
    m = max((abs(x - y) for x, y in zip(a, b)), default=0) if n else 0
    return n, m


def main():
    dsp = sections(sys.argv[1])
    refs = [('x86', sections(sys.argv[2]))]
    if len(sys.argv) > 3:
        refs.append(('arm64', sections(sys.argv[3])))
    rows, bad = [], 0

    def row(what, a, b, tol=0):
        nonlocal bad
        n, m = diff(a, b)
        if n is None:
            ok, text = False, f'length {len(a)} vs {len(b)}'
        else:
            ok = m <= tol
            text = 'identical' if n == 0 else f'{n} of {len(a)} bytes differ, at most by {m}'
        bad += not ok
        rows.append((what, len(a), text, 'ok' if ok else 'FAIL'))

    ref = refs[0][1]
    row('add.skel vs add.ref', dsp['add.skel'], ref['add.ref'])
    for v in ('hvx', 'scalar', 'skel'):
        row(f'unpack.{v} vs camera_isp.c unpack_line', dsp[f'unpack.{v}'], ref['unpack.ref'])
    for name in sorted(k for k in dsp if k.count('.') == 2 and k[0] in 'ABCDE'):
        case, plane, variant = name.split('.')
        row(f'{name} vs camera_isp.c ({refs[0][0]})', dsp[name], ref[f'{case}.{plane}.ref'], 2 if case == 'E' else 0)
    for label, other in refs[1:]:
        for k in sorted(k for k in ref if k.endswith('.ref') and k[0] in 'ABCDE'):
            row(f'camera_isp.c x86 vs {label}: {k}', ref[k], other[k], 2 if k[0] == 'E' else 0)
    info = struct.unpack_from('<IIIIiIIIQQII', dsp['info.skel'])
    magic, version, arch, hvx_bytes, lock, mode = info[:6]
    ok = magic == 0x534b4448 and version == 1 and arch == 66 and hvx_bytes == 128 and lock == 0 and mode == 1
    bad += not ok
    rows.append(('info.skel (hello)', 56, f'magic {magic:#x} v{version} arch v{arch} HVX {hvx_bytes}B lock {lock} mode {mode}',
                 'ok' if ok else 'FAIL'))
    text = ['| check | bytes | result | |', '|---|---|---|---|']
    text += [f'| {a} | {b} | {c} | {d} |' for a, b, c, d in rows]
    text.append(f'\n{len(rows) - bad} of {len(rows)} checks pass')
    print('\n'.join(text))
    summary = os.environ.get('GITHUB_STEP_SUMMARY')
    if summary:
        with open(summary, 'a') as f:
            f.write('## DSP ISP kernels vs camera_isp.c\n\n' + '\n'.join(text) + '\n')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
