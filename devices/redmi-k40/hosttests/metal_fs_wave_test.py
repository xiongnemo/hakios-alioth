"""Compare actual SP/HLSQ fd6 packets from the two K40 Metal builds."""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MESA = HERE.parents[2] / 'tools' / 'mesa'
FD = 'src/gallium/drivers/freedreno/a6xx/fd6_program.cc'
IR = 'src/freedreno/ir3/ir3_shader.c'
FILES = [FD, FD[:-2] + 'h', IR, IR[:-1] + 'h']
PATCH = 'fd6-wave.patch'


def check(ok, msg):
    if not ok:
        raise SystemExit(msg)


def compare(old, now, policy):
    gpu, words, read, mode = old[:4]
    expected = old.copy()
    eligible = gpu == 650 and mode not in (1, 2, 3, 4, 5, 6)
    if policy > 3:
        change = eligible and mode not in (7, 8, 9) and words <= policy
    else:
        change = eligible and bool(policy & (1 if read else 2))
    seen = []
    i = 4
    while i < len(old):
        header = old[i]
        kind = header >> 28
        check(kind in (4, 7), 'unexpected PM4 packet')
        count = header & (127 if kind == 4 else 0x3fff)
        if kind == 4:
            reg = (header >> 8) & 0x3ffff
            for r, bit in ((0xa980, 1 << 20), (0xb980, 1)):
                if reg <= r < reg + count:
                    j = i + 1 + r - reg
                    check(bool(old[j] & bit) == (mode != 1), 'unexpected original width')
                    seen.append(r)
                    if change:
                        expected[j] &= ~bit
        i += count + 1
    check(i == len(old), 'truncated PM4')
    if gpu == 650 and mode not in (5, 6):
        check(seen == [0xa980, 0xb980], 'missing SP or HLSQ')
    check(now == expected, f'policy {policy} mismatch at {old[:4]}')
    return change


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path, help='existing Mesa 25.0.7 host build with Freedreno')
    parser.add_argument('archive', type=Path, help='mesa-25.0.7.tar.xz')
    args = parser.parse_args()
    build = args.build.resolve()
    db = json.loads((build / 'compile_commands.json').read_text())

    def command(unit):
        row = next(r for r in db if r['file'].endswith('/' + unit))
        cc = shlex.split(row['command'])
        cc = cc[:cc.index('-MD')]
        check('-o' not in cc and '-MF' not in cc, 'unexpected output option')
        return cc + ['-O1', '-Werror', '-fdiagnostics-color=never', '-ffunction-sections', '-fdata-sections'], \
            (build / row['file']).resolve().parent

    cc, host_dir = command(FD)
    ir_cc, ir_dir = command(IR)
    run = subprocess.run
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        run(['tar', '-xf', args.archive, '--strip-components=1', '-C', tmp,
             *('mesa-25.0.7/' + f for f in FILES)], check=True)
        for f in ('fd6_const.h', 'fd6_emit.h'):
            ((tmp / FD).parent / f).write_bytes((host_dir / f).read_bytes())
        stock = {f: (tmp / f).read_bytes() for f in FILES}
        metal = (HERE.parent / 'overlays/userland/src/alioth_metal.m').read_text()
        start = metal.index('static unsigned\nalioth_fs_wave_arg(')
        arg = metal[start:metal.index('\n}', start) + 2]
        patches = [p for p in sorted(MESA.glob('*.patch')) if p.name != 'air-ir3.patch']
        patches += sorted((MESA / 'metal').glob('*.patch'))
        check(any(p.name == PATCH for p in patches), 'missing wave patch')

        def compile_writer(trial):
            for f, content in stock.items():
                (tmp / f).write_bytes(content)
            for path in patches:
                if not trial and path.name == PATCH:
                    continue
                for hunk in re.split(r'(?m)(?=^--- a/)', path.read_text()):
                    if any(hunk.startswith('--- a/' + f) for f in FILES):
                        run(['patch', '-s', '-F0', '-p1', '--batch'], input=hunk,
                            text=True, cwd=tmp, check=True)
            pre = ['-I' + str(ir_dir), '-include', str(tmp / FILES[3])]
            text = arg + '\n'
            if trial:
                src = (tmp / IR).read_text()
                start = src.index('static bool\nhakios_fs_wave_safe(')
                text += src[start:src.index('\n}', start) + 2] + '\n'
                run(ir_cc + pre + ['-fsyntax-only', str(tmp / IR)], cwd=build, check=True)
            (tmp / 'test_wave.h').write_text(text)
            run(cc + pre + ['-I' + d, '-I' + str((tmp / FD).parent), '-I' + str(host_dir),
                            '-DWAVE_TRIAL=' + str(int(trial)), str(HERE / 'metal_fs_wave_test.cpp'),
                            '-Wl,--gc-sections', '-Wl,--start-group', 'src/compiler/nir/libnir.a',
                            'src/compiler/libcompiler.a', 'src/util/libmesa_util.a',
                            'src/util/blake3/libblake3.a', '-Wl,--end-group',
                            '-lm', '-lz', '-pthread', '-ldl', '-o', str(tmp / 'test')], cwd=build, check=True)

        def packets(setting):
            env = {'PATH': os.environ['PATH']}
            if setting is not None:
                env['HAKIOS_FD_FS_WAVE'] = setting
            out = run([tmp / 'test'], env=env, text=True, capture_output=True)
            check(out.returncode == 0, f'{setting}: exit {out.returncode} {out.stderr[:500]}')
            rows = [list(map(int, l.split())) for l in out.stdout.splitlines()]
            check(len(rows) == 540, 'expected 540 packet groups')
            notices = [l for l in out.stderr.splitlines() if 'fd-fs-wave:' in l]
            return rows, notices

        compile_writer(False)
        base, _ = packets(None)
        compile_writer(True)
        for option in (None, '0', '03', '1x', '100000'):
            check(packets(option) == (base, []), 'disabled or invalid setting changed the stream or logged')
        for policy in (1, 2, 3, 4, 255, 256, 257, 896, 65535, 99999):
            streams, msgs = packets(str(policy))
            count = sum(compare(old, now, policy) for old, now in zip(base, streams))
            check((count > 0) == (policy != 4) and 1 <= len(msgs) <= 4, 'missing hits or unbounded logging')
            print(f'policy {policy}: {count}/540 pairs narrowed. Only SP bit 20 and HLSQ bit 0 differ.')
        print('PASS 14 argument checks, 11 NIR shapes, 5 disabled settings and 10 active policies')


if __name__ == '__main__':
    main()
