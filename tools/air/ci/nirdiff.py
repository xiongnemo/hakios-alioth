#!/usr/bin/env python3
"""nirdiff.sh's comparison: DIR/a (the base revision's air2nir) against DIR/b (the tree's), library by library
(DIR/libs.tsv: INDEX <tab> PATH), every nir_print_shader block keyed by (name, n-th of that name), every --interface
block by (entry, n-th). Prints DIFFERS / LOST / RUNFAIL / UNCOMPARED / FIXED lines, then one summary line:
    nirdiff: identical=N differ=N gained=N lost=N runfail=N uncompared=N fixed=N
FIXED (12-09): a library on which the base's air2nir died and the tree's does not -- a front-end fix. What the base
printed before it died is compared as everywhere else, except its LAST block, which the death may have cut short
(stdout is a file, buffered): that one is identical when the tree's begins with it.
(W10 P3.5) NIRDIFF_IGNORE=REGEX: lines matching it are left out of the comparison -- check.sh's metal_simd32 part
passes '^simd_width=', the interface line every kernel gains with the switch on -- and the summary line ends with
ignored=N, the blocks that differed in such lines alone.
usage: nirdiff.py DIR CORPUS"""
import collections
import os
import re
import sys

D, CORPUS = sys.argv[1], sys.argv[2]
IGNORE = re.compile(os.environ['NIRDIFF_IGNORE']) if os.environ.get('NIRDIFF_IGNORE') else None
ignored = 0


def kept(text):
    return ''.join(l for l in text.splitlines(True) if not IGNORE.match(l)) if IGNORE else text


def blocks(path):
    out, cur, key, seen = {}, [], None, collections.Counter()

    def flush():
        if key is not None:
            out[key] = ''.join(cur)
    if not os.path.exists(path):
        return out
    for line in open(path, errors='replace'):
        if line.startswith('shader: ') or line.startswith('entry='):
            flush()
            cur, key = [line], None
            if line.startswith('entry='):
                name = 'interface ' + line.split('\t')[0][6:].strip()
                seen[name] += 1
                key = (name, seen[name])
            continue
        if key is None and line.startswith('name: '):
            name = line[6:].strip()
            seen[name] += 1
            key = (name, seen[name])
        cur.append(line)
    flush()
    return out


same = differ = gained = lost = runfail = uncompared = fixed = 0
for row in open(os.path.join(D, 'libs.tsv'), errors='replace'):
    i, lib = row.rstrip('\n').split('\t', 1)
    key = os.path.relpath(lib, CORPUS)
    # an air2nir run that died: on the tree's side, a failure (RUNFAIL); on both sides the same way, the base's
    # own crash (UNCOMPARED: what both printed before it is still compared); on the base's side only, FIXED
    rcs = {}
    for side in 'ab':
        rc = os.path.join(D, side, i + '.rc')
        if os.path.exists(rc):
            rcs[side] = ' '.join(open(rc).read().split())
    cut = False
    if 'b' in rcs and rcs.get('a') == rcs['b']:
        uncompared += 1
        print('UNCOMPARED %s: air2nir %s on both sides' % (key, rcs['b']))
    elif 'b' in rcs:
        runfail += 1
        print('RUNFAIL %s: base %s, tree %s' % (key, rcs.get('a', 'ok'), rcs.get('b', 'ok')))
    elif rcs:
        fixed += 1
        cut = True
        print('FIXED %s: base %s, tree ok' % (key, rcs['a']))
    for ext in ('nir', 'iface'):
        a = blocks(os.path.join(D, 'a', i + '.' + ext))
        b = blocks(os.path.join(D, 'b', i + '.' + ext))
        last = list(a)[-1] if cut and a else None
        for k in sorted(set(a) | set(b)):
            name = k[0] + ('' if k[1] == 1 else ' #%d' % k[1])
            if k in a and k in b:
                if a[k] == b[k] or (k == last and b[k].startswith(a[k])):
                    same += 1
                elif IGNORE and kept(a[k]) == kept(b[k]):
                    same += 1
                    ignored += 1
                else:
                    differ += 1
                    print('DIFFERS %s\t%s' % (key, name))
            elif k in b:
                gained += 1
            else:
                lost += 1
                print('LOST    %s\t%s' % (key, name))
print('nirdiff: identical=%d differ=%d gained=%d lost=%d runfail=%d uncompared=%d fixed=%d%s'
      % (same, differ, gained, lost, runfail, uncompared, fixed, ' ignored=%d' % ignored if IGNORE else ''))
