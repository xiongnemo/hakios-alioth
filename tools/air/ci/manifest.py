#!/usr/bin/env python3
"""The sweep's manifests (tools/air/softpipesweep.sh) for every function of the corpus that is a pipeline stage
(vertex, fragment, kernel), and which software renderer runs it:

  llvmpipe  a function whose NIR uses a subgroup (Metal: SIMD-group / quad-group) operation -- TGSI, and so softpipe,
            has none of them: load_subgroup_*, ballot, vote, shuffle, quad_*, reduce, scans, elect, read_invocation;
            the NIR is the tree's air2nir's (NIRDIR/INDEX.nir, sweep.sh); a function air2nir printed no NIR for is
            decided by its AIR instead (a call of air.simd_* / air.quad_*, or a [[thread_index_in_simdgroup]]-like
            argument: the strings are in the bitcode)
  softpipe  everything else

  manifest.py LIBS CORPUS OUTDIR [NIRDIR]
      LIBS: a library a line. Writes OUTDIR/bc/INDEX/NNNNN.bc (each function's module), OUTDIR/m/INDEX.tsv
      (FILE.bc <tab> STAGE <tab> ENTRY <tab> <tab> RENDERER) and OUTDIR/libs.tsv (INDEX <tab> LIBRARY below CORPUS
      <tab> stages <tab> llvmpipe-by-NIR <tab> llvmpipe-by-AIR <tab> other functions (visible, extern, ...))
  manifest.py --renderer IN.tsv
      a manifest of .bc files (ca.py's) with the renderer column added by the AIR rule, on stdout
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
import metallib  # noqa: E402  (tools/metallib.py)

NIR_SUBGROUP = re.compile(r'@(load_subgroup_\w+|load_num_subgroups|ballot\w*|inverse_ballot|read_invocation\w*|'
                          r'read_first_invocation|elect|vote_\w+|shuffle\w*|rotate|quad_\w+|reduce|inclusive_scan|'
                          r'exclusive_scan|first_invocation|last_invocation)\b')
AIR_SUBGROUP = re.compile(rb'air\.(simd_|quad_)|simdgroup|quadgroup')
STAGES = ('vertex', 'fragment', 'kernel')


def nir_users(path):
    """{function name: True if its NIR uses a subgroup operation}"""
    out, name, hit = {}, None, False
    if not path or not os.path.exists(path):
        return out
    for line in open(path, errors='replace'):
        if line.startswith('shader: '):
            if name is not None:
                out[name] = out.get(name, False) or hit
            name, hit = None, False
            continue
        if name is None and line.startswith('name: '):
            name = line[6:].strip()
            continue
        if not hit and '@' in line and NIR_SUBGROUP.search(line):
            hit = True
    if name is not None:
        out[name] = out.get(name, False) or hit
    return out


def renderer_by_air(bc):
    return 'llvmpipe' if AIR_SUBGROUP.search(bc) else 'softpipe'


def main():
    if sys.argv[1] == '--renderer':
        for line in open(sys.argv[2]):
            c = line.rstrip('\n').split('\t')
            while len(c) < 4:
                c.append('')
            with open(c[0], 'rb') as fp:
                c[4:] = [renderer_by_air(fp.read())]
            print('\t'.join(c))
        return
    libs, corpus, out = sys.argv[1], sys.argv[2], sys.argv[3]
    nirdir = sys.argv[4] if len(sys.argv) > 4 else None
    os.makedirs(os.path.join(out, 'm'), exist_ok=True)
    total = by_nir = by_air = 0
    with open(os.path.join(out, 'libs.tsv'), 'w') as index:
        for i, lib in enumerate((l.rstrip('\n') for l in open(libs, errors='replace') if l.strip()), 1):
            key = os.path.relpath(lib, corpus)
            try:
                b, header, funcs = metallib.parse(lib)
            except Exception as e:  # noqa: BLE001 -- a library the container parser refuses is named, not fatal
                index.write('%d\t%s\t0\t0\t0\t0\tunreadable: %s\n' % (i, key, str(e)[:100]))
                open(os.path.join(out, 'm', '%d.tsv' % i), 'w').close()
                continue
            nir = nir_users(os.path.join(nirdir, '%d.nir' % i) if nirdir else None)
            bcdir = os.path.join(out, 'bc', str(i))
            os.makedirs(bcdir, exist_ok=True)
            n = nn = na = other = 0
            with open(os.path.join(out, 'm', '%d.tsv' % i), 'w') as m:
                for k, f in enumerate(funcs):
                    if f.get('type') not in STAGES or 'name' not in f or 'offt' not in f:
                        other += 1
                        continue
                    bc, _ = metallib.bitcode_of(b, header, f)
                    path = os.path.join(bcdir, '%05d.bc' % k)
                    with open(path, 'wb') as fp:
                        fp.write(bc)
                    if f['name'] in nir:
                        r = 'llvmpipe' if nir[f['name']] else 'softpipe'
                        nn += r == 'llvmpipe'
                    else:
                        r = renderer_by_air(bc)
                        na += r == 'llvmpipe'
                    m.write('%s\t%s\t%s\t\t%s\n' % (path, f['type'], f['name'], r))
                    n += 1
            index.write('%d\t%s\t%d\t%d\t%d\t%d\n' % (i, key, n, nn, na, other))
            total, by_nir, by_air = total + n, by_nir + nn, by_air + na
    print('manifest.py: %d functions that are pipeline stages; llvmpipe for %d (%d by their NIR, %d by their AIR)'
          % (total, by_nir + by_air, by_nir, by_air))


if __name__ == '__main__':
    main()
