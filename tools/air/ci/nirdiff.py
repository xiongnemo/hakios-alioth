#!/usr/bin/env python3
"""nirdiff.sh's comparison: DIR/a (the base revision's air2nir) against DIR/b (the tree's), library by library
(DIR/libs.tsv: INDEX <tab> PATH), every nir_print_shader block keyed by (name, n-th of that name), every --interface
block by (entry, n-th). Prints DIFFERS / LOST / RUNFAIL lines, then one summary line:
    nirdiff: identical=N differ=N gained=N lost=N runfail=N
usage: nirdiff.py DIR CORPUS"""
import collections
import os
import sys

D, CORPUS = sys.argv[1], sys.argv[2]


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


same = differ = gained = lost = runfail = 0
for row in open(os.path.join(D, 'libs.tsv'), errors='replace'):
    i, lib = row.rstrip('\n').split('\t', 1)
    key = os.path.relpath(lib, CORPUS)
    for side in 'ab':
        rc = os.path.join(D, side, i + '.rc')
        if os.path.exists(rc):
            runfail += 1
            print('RUNFAIL %s %s: air2nir %s' % ('base' if side == 'a' else 'tree', key,
                                                 ' '.join(open(rc).read().split())))
    for ext in ('nir', 'iface'):
        a = blocks(os.path.join(D, 'a', i + '.' + ext))
        b = blocks(os.path.join(D, 'b', i + '.' + ext))
        for k in sorted(set(a) | set(b)):
            name = k[0] + ('' if k[1] == 1 else ' #%d' % k[1])
            if k in a and k in b:
                if a[k] == b[k]:
                    same += 1
                else:
                    differ += 1
                    print('DIFFERS %s\t%s' % (key, name))
            elif k in b:
                gained += 1
            else:
                lost += 1
                print('LOST    %s\t%s' % (key, name))
print('nirdiff: identical=%d differ=%d gained=%d lost=%d runfail=%d' % (same, differ, gained, lost, runfail))
