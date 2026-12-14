#!/usr/bin/env python3
"""The DSP's byte comparison: isp_hvx_test's sections (qemu-hexagon) against isp_ref's (camera_isp.c on the computer,
and on arm64 with its NEON road when given). Exact for the unpack, the add and cases A-D; case E (float gains on the
computer's side) within 2 codes; PREVIEW2's cases (F on; P6.4) within 2 codes per plane (Y, Cb, Cr), its roads among
themselves exact. Prints a table (and appends it to $GITHUB_STEP_SUMMARY); exit 1 on any failure.
usage: compare.py DSP.bin REF.bin [REF_ARM64.bin]"""
import os
import re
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
    if a == b:
        return 0, 0
    d = [abs(x - y) for x, y in zip(a, b) if x != y]
    return len(d), max(d)


P2_ROADS = ('plain gathers', 'plain C', 'skel', '4 lanes', '256K VTCM', '4 calls')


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
    # PREVIEW2 (P6.4): the DSP's whole preview road (fixed point) vs camera_isp.c's float road, per plane, within 2
    # codes; and its other roads (plain gathers, plain C, the skel, 4 lanes, 256 KB of VTCM, 4 calls) = its vector road
    prec = []
    for case in sorted(k.split('.')[0] for k in dsp if k.endswith('.y.p2')):
        y, uv = dsp[f'{case}.y.p2'], dsp[f'{case}.uv.p2']
        desc = ref[f'{case}.desc'].decode() if f'{case}.desc' in ref else ''
        for label, r in refs:
            if f'{case}.y.ref' not in r:
                rows.append((f'{case} PREVIEW2 ({label})', 0, 'no reference', 'FAIL'))
                bad += 1
                continue
            ruv = r[f'{case}.uv.ref']
            res, ok = [], True
            for plane, a, b in (('Y', y, r[f'{case}.y.ref']), ('Cb', uv[0::2], ruv[0::2]), ('Cr', uv[1::2], ruv[1::2])):
                n, m = diff(a, b)
                ok = ok and n is not None and m <= 2
                res.append((plane, n, m, len(a)))
            bad += not ok
            prec.append((case, label, desc, res))
            rows.append((f'{case} PREVIEW2 vs camera_isp.c ({label})', len(y) + len(uv),
                         '; '.join(f'{p} max {m}, {n} differ' if n is not None else f'{p} length' for p, n, m, _ in res),
                         'ok' if ok else 'FAIL'))
        check = struct.unpack('<8I', dsp[f'{case}.p2check'])
        ok = not any(check)
        bad += not ok
        text = ('identical: ' + ', '.join(P2_ROADS) if ok else
                '; '.join(f'{name} {n} bytes differ' for name, n in zip(P2_ROADS, check) if n) +
                (f'; {check[6]} bytes written past the lines' if check[6] else '') + (f'; {check[7]} roads failed' if check[7] else ''))
        rows.append((f'{case} PREVIEW2 roads = its vector road', len(y) + len(uv), text, 'ok' if ok else 'FAIL'))
        for label, other in refs[1:]:
            for k in (f'{case}.y.ref', f'{case}.uv.ref'):
                row(f'camera_isp.c x86 vs {label}: {k}', ref[k], other[k], 2)
    # (P6.4 S1) the kernel's self-test picture: its checksum here must be the one hkdsp_abi.h gives the kernel
    abi = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'hkdsp_abi.h')).read()
    m = re.search(r'#define HKDSP_SELFTEST_SUM\s+(0x[0-9a-fA-F]+)u', abi)
    want = int(m.group(1), 16) if m else None
    got = struct.unpack('<I', dsp['selftest.sum'])[0] if 'selftest.sum' in dsp else None
    ok = got is not None and got == want
    bad += not ok
    text = f'{got:#010x}' if got is not None else 'none'
    if not ok:
        text += f' -- hkdsp_abi.h HKDSP_SELFTEST_SUM says {want:#010x}' if want is not None else ' -- no HKDSP_SELFTEST_SUM'
    rows.append(('S1 self-test picture (cdsp_selftest=1): checksum, the phone must say the same', 4, text, 'ok' if ok else 'FAIL'))
    info = struct.unpack_from('<IIIIiIIIQQII', dsp['info.skel'])
    magic, version, arch, hvx_bytes, lock, mode = info[:6]
    ok = magic == 0x534b4448 and version == 2 and arch == 66 and hvx_bytes == 128 and lock == 0 and mode == 1
    bad += not ok
    rows.append(('info.skel (hello)', 56, f'magic {magic:#x} v{version} arch v{arch} HVX {hvx_bytes}B lock {lock} mode {mode}',
                 'ok' if ok else 'FAIL'))
    text = ['| check | bytes | result | |', '|---|---|---|---|']
    text += [f'| {a} | {b} | {c} | {d} |' for a, b, c, d in rows]
    text.append(f'\n{len(rows) - bad} of {len(rows)} checks pass')
    if prec:
        text += ['', '### PREVIEW2 precision: max abs diff per plane vs camera_isp.c (bytes differing, % of the plane)', '',
                 '| case | picture | ref | Y | Cb | Cr |', '|---|---|---|---|---|---|']
        for case, label, desc, res in prec:
            cells = [f'{m} ({n}, {100.0 * n / l:.2f} %)' if n is not None else 'length' for _, n, m, l in res]
            text.append(f'| {case} | {desc} | {label} | ' + ' | '.join(cells) + ' |')
    print('\n'.join(text))
    summary = os.environ.get('GITHUB_STEP_SUMMARY')
    if summary:
        with open(summary, 'a') as f:
            f.write('## DSP ISP kernels vs camera_isp.c\n\n' + '\n'.join(text) + '\n')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
