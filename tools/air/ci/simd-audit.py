#!/usr/bin/env python3
"""The SIMD-group audit of the corpus (W10 P3.1): for every function that uses a SIMD-group or quad-group feature --
an air.simd_* / air.quad_* / air.simdgroup* operation, or an argument such as [[thread_index_in_simdgroup]] -- which
operations it calls, whether it READS the SIMD-group's width (air.get_simd_width, air.get_simdgroup_size,
air.get_thread_execution_width, [[threads_per_simdgroup]], [[simdgroups_per_threadgroup]]), and the signs of a width
of 32 WRITTEN INTO it. Metal does not fix the width (MSL: "the SIMD-group size is device dependent"), but every Apple
GPU's is 32, and this GPU's is 64 or 128 (ir3: threadsize_base 64, doubled per variant); a kernel that has 32 built in
is wrong here as it is (air_intrinsics.c, "SIMD groups and quads").

The signs, found by following the thread's own numbers through the module (a value made from a thread position, an
index in the threadgroup or the SIMD-group, the SIMD-group's index -- through arithmetic, conversions, selects, phis,
and into the internal functions they are passed to; not through memory):
  tid&31       a thread index masked to 5 bits: a lane of a 32-wide group computed by hand
  tid>>5       a thread index divided by 32 (lshr 5, udiv 32): a 32-wide group's index computed by hand
  tid%32       ... urem 32
  sg*32        the SIMD-group's index times 32 (shl 5, mul 32): the group's first thread
  lane~32      a lane compared with 31 / 32 or masked with 31
  delta16      a shuffle by 16 (simd_shuffle_xor / _down / _up): the first step of a 32-lane tree
  lane31       simd_broadcast / simd_shuffle of lane 31 (the last of 32)
  mask32       a SIMD-group vote (ballot / active mask) masked to or compared with 32 bits
  matrix       simdgroup_matrix: Apple's 8x8 matrices are spread over 32 lanes, two elements each -- the MPS kernels
               load and store them by lane (thread_index_in_simdgroup) on that layout, so it is 32 by definition
A sign is a sign, not a proof (a 32-wide tile can be a tile); read with "reads the width" beside it.

usage: simd-audit.py LIBS CORPUS > OUT.tsv
  LIBS a library a line (fetch-corpus.sh's libs.txt). One line a function, tab-separated: LIBRARY (below CORPUS)
  FUNCTION TYPE OPS (op:count,...) ARGS (the SIMD-group arguments it uses) WIDTH (what of the width it reads, or -)
  SIGNS (sign:count,..., or -). Needs llvm-dis (LLVM_BIN / PATH; tools/air/ci/env.sh). report.py reads it."""
import collections
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
import metallib  # noqa: E402  (tools/metallib.py)

# the cheap filter over the bitcode's string table, before any disassembly
FILTER = re.compile(rb'air\.(simd_|quad_|simdgroup|get_simd_width|get_thread_execution_width|get_simdgroup_size|'
                    rb'wait_simdgroup_events|get_null_simdgroup_event|is_null_simdgroup_event|threads_per_simdgroup|'
                    rb'thread_index_in_simdgroup|simdgroups_per_threadgroup|thread_index_in_quadgroup|quadgroup|'
                    rb'thread_execution_width)')
OP = re.compile(r'@air\.((?:simd_|quad_)\w+|simdgroup(?:\.barrier|_matrix_8x8_\w+|_async_copy_\w+)|get_simd_width|'
                r'get_thread_execution_width|get_simdgroup_size|wait_simdgroup_events|get_null_simdgroup_event|'
                r'is_null_simdgroup_event)\b')
WIDTH_OPS = {'get_simd_width', 'get_thread_execution_width', 'get_simdgroup_size'}
SIMD_ARGS = ('air.thread_index_in_simdgroup', 'air.simdgroup_index_in_threadgroup', 'air.threads_per_simdgroup',
             'air.simdgroups_per_threadgroup', 'air.thread_index_in_quadgroup', 'air.quadgroup_index_in_threadgroup',
             'air.quadgroups_per_threadgroup', 'air.thread_execution_width')
WIDTH_ARGS = {'air.threads_per_simdgroup', 'air.simdgroups_per_threadgroup', 'air.thread_execution_width'}
# the thread's own numbers: T a thread position or index, L a lane, G the SIMD-group's index
SEED = {'air.thread_position_in_threadgroup': 'T', 'air.thread_index_in_threadgroup': 'T',
        'air.thread_position_in_grid': 'T', 'air.thread_index_in_simdgroup': 'L',
        'air.simdgroup_index_in_threadgroup': 'G'}
DEFINE = re.compile(r'^define [^@]*@("?)([^"(]+)\1\((.*)\)[^{]*\{\s*$')
INST = re.compile(r'^\s+(%[-\w.$]+) = (.*)$')
LOCAL = re.compile(r'%[-\w.$]+')


def llvm_dis():
    for d in (os.environ.get('LLVM_BIN') or '', '/usr/lib/llvm-20/bin', '/usr/lib/llvm-19/bin', '/usr/lib/llvm-18/bin'):
        if d and os.path.exists(os.path.join(d, 'llvm-dis')):
            return os.path.join(d, 'llvm-dis')
    return 'llvm-dis'


def split_top(s):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '<[{(':
            depth += 1
        elif ch in '>]})':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur.strip())
            cur = ''
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def functions(ll):
    """{name: (param names, [instruction lines])}"""
    out, cur = {}, None
    for line in ll.splitlines():
        m = DEFINE.match(line)
        if m:
            params = [p.split()[-1] if p.split() and p.split()[-1].startswith('%') else None
                      for p in split_top(m.group(3))]
            cur = (params, [])
            out[m.group(2)] = cur
            continue
        if cur is not None:
            if line.startswith('}'):
                cur = None
            else:
                cur[1].append(line)
    return out


def entry_args(ll, name):
    """{parameter index: (kind, unused)} of the entry function's metadata"""
    node = None
    for ep in re.findall(r'^!air\.(?:kernel|vertex|fragment|visible|extern) = !\{([^}]*)\}', ll, re.M):
        for ref in re.findall(r'!(\d+)', ep):
            m = re.search(r'^!%s = !\{ptr @"?%s"?, !(\d+), !(\d+)' % (ref, re.escape(name)), ll, re.M)
            if m:
                node = m
    out = {}
    if not node:
        return out
    lst = re.search(r'^!%s = !\{([^}]*)\}' % node.group(2), ll, re.M)
    for r in re.findall(r'!(\d+)', lst.group(1) if lst else ''):
        line = re.search(r'^!%s = !\{(.*)\}$' % r, ll, re.M)
        if not line:
            continue
        k = re.match(r'\s*i32 (\d+), !"([^"]+)"', line.group(1))
        if k:
            out[int(k.group(1))] = (k.group(2), '"air.arg_unused"' in line.group(1))
    return out


def const_int(tok):
    tok = tok.strip()
    m = re.match(r'^(?:i\d+ )?(-?\d+)$', tok)
    return int(m.group(1)) if m else None


CALLEE = re.compile(r'\bcall [^@]*@"?([\w.$]+)"?\(')


def reachable(fns, name):
    """the module's functions NAME calls, itself included (a stitchable library module carries the whole library:
    Core Image's 270 extern functions each come with its stdlib's every function)"""
    seen, todo = set(), [name]
    while todo:
        f = todo.pop()
        if f in seen or f not in fns:
            continue
        seen.add(f)
        for line in fns[f][1]:
            todo += [c for c in CALLEE.findall(line) if c in fns]
    return seen


def audit(ll, name):
    """(ops Counter, simd args, width reads, signs Counter) of one module whose entry is NAME"""
    fns = functions(ll)
    keep = reachable(fns, name)
    fns = {k: v for k, v in fns.items() if k in keep}
    # the calls of the functions the entry reaches (OP takes the name without its type suffix)
    ops = collections.Counter()
    for params, body in fns.values():
        for line in body:
            for m in OP.finditer(line):
                ops[m.group(1)] += 1
    args = entry_args(ll, name)
    used = sorted({k for k, unused in args.values() if k in SIMD_ARGS and not unused})
    width = sorted({o for o in ops if o in WIDTH_OPS} | {a for a in used if a in WIDTH_ARGS})
    taint = {}          # (function, %value) -> set of 'T' / 'L' / 'G'
    if name in fns:
        params = fns[name][0]
        for i, (k, unused) in args.items():
            if k in SEED and not unused and i < len(params) and params[i]:
                taint[(name, params[i])] = {SEED[k]}
    signs = collections.Counter()
    seen_signs = set()

    def tags(fn, toks):
        out = set()
        for t in toks:
            out |= taint.get((fn, t), set())
        return out
    changed = True
    rounds = 0
    while changed and rounds < 12:
        changed, rounds = False, rounds + 1
        for fn, (params, body) in fns.items():
            for line in body:
                m = INST.match(line)
                rest = m.group(2) if m else line.strip()
                res = m.group(1) if m else None
                op = rest.split(' ', 1)[0]
                if op in ('load', 'store', 'alloca', 'getelementptr', 'atomicrmw', 'cmpxchg'):
                    continue
                if op in ('call', 'tail', 'notail', 'musttail'):
                    cm = re.search(r'@"?([\w.$]+)"?\((.*)\)', rest)
                    if not cm:
                        continue
                    callee, cargs = cm.group(1), split_top(cm.group(2))
                    if callee in fns:      # an internal function: its parameters take the arguments' tags
                        for i, a in enumerate(cargs):
                            toks = LOCAL.findall(a.split()[-1]) if a.split() else []
                            t = tags(fn, toks)
                            ps = fns[callee][0]
                            if t and i < len(ps) and ps[i] and not t <= taint.get((callee, ps[i]), set()):
                                taint.setdefault((callee, ps[i]), set()).update(t)
                                changed = True
                        continue
                    if not callee.startswith('air.convert') or not res:
                        continue
                if not res:
                    continue
                t = tags(fn, LOCAL.findall(rest))
                if t and not t <= taint.get((fn, res), set()):
                    taint.setdefault((fn, res), set()).update(t)
                    changed = True

    def sign(kind, where):
        if (kind, where) not in seen_signs:
            seen_signs.add((kind, where))
            signs[kind] += 1
    ballots = set()
    for fn, (params, body) in fns.items():
        for n, line in enumerate(body):
            m = INST.match(line)
            rest = m.group(2) if m else line.strip()
            res = m.group(1) if m else None
            where = (fn, n)
            if res and re.search(r'@air\.(simd_ballot|simd_active_threads_mask)', rest):
                ballots.add((fn, res))
            bm = re.match(r'(and|lshr|ashr|udiv|sdiv|urem|srem|shl|mul|icmp \w+) (?:nuw |nsw |exact )*(\S+) (.*)$',
                          rest)
            if bm:
                opn, ops2 = bm.group(1), split_top(bm.group(3))
                if len(ops2) == 2:
                    a, b = ops2
                    ta, tb = taint.get((fn, a.split()[-1] if a.split() else ''), set()), \
                        taint.get((fn, b.split()[-1] if b.split() else ''), set())
                    ca, cb = const_int(a), const_int(b)
                    tv, cv = (ta, cb) if cb is not None else (tb, ca)
                    if tv and cv is not None:
                        if opn == 'and' and cv == 31:
                            sign('lane~32' if tv == {'L'} else 'tid&31', where)
                        elif opn in ('lshr', 'ashr') and cv == 5 and tv & {'T', 'L'}:
                            sign('tid>>5', where)
                        elif opn in ('udiv', 'sdiv') and cv == 32 and tv & {'T', 'L'}:
                            sign('tid>>5', where)
                        elif opn in ('urem', 'srem') and cv == 32 and tv & {'T', 'L'}:
                            sign('tid%32', where)
                        elif ((opn == 'shl' and cv == 5) or (opn == 'mul' and cv == 32)) and 'G' in tv:
                            sign('sg*32', where)
                        elif opn.startswith('icmp') and cv in (31, 32) and 'L' in tv:
                            sign('lane~32', where)
                    for side in (a, b):
                        tok = side.split()[-1] if side.split() else ''
                        other = b if side is a else a
                        if (fn, tok) in ballots and const_int(other) in (4294967295, 0xFFFFFFFF):
                            sign('mask32', where)
            cm = re.search(r'@air\.(simd_shuffle_xor|simd_shuffle_down|simd_shuffle_up|simd_broadcast|simd_shuffle)'
                           r'[\w.]*\((.*)\)', rest)
            if cm and not rest.startswith('declare'):
                cargs = split_top(cm.group(2))
                c = const_int(cargs[-1].split()[-1]) if cargs and cargs[-1].split() else None
                if cm.group(1) in ('simd_shuffle_xor', 'simd_shuffle_down', 'simd_shuffle_up') and c == 16:
                    sign('delta16', where)
                elif cm.group(1) in ('simd_broadcast', 'simd_shuffle') and c == 31:
                    sign('lane31', where)
    if any(o.startswith('simdgroup_matrix') for o in ops):
        signs['matrix'] += 1
    return ops, used, width, signs


def main():
    libs, corpus = sys.argv[1], sys.argv[2]
    dis = llvm_dis()
    n_fn = n_hit = 0
    with tempfile.TemporaryDirectory(prefix='simd-audit-') as tmp:
        bc_path = os.path.join(tmp, 'm.bc')
        for lib in (l.rstrip('\n') for l in open(libs, errors='replace') if l.strip()):
            key = os.path.relpath(lib, corpus)
            try:
                b, header, funcs = metallib.parse(lib)
            except Exception:  # noqa: BLE001 -- a library the container parser refuses: the corpus report says so
                continue
            for f in funcs:
                if 'name' not in f or 'offt' not in f:
                    continue
                n_fn += 1
                bc, _ = metallib.bitcode_of(b, header, f)
                if not FILTER.search(bc):
                    continue
                with open(bc_path, 'wb') as fp:
                    fp.write(bc)
                r = subprocess.run([dis, '-o', '-', bc_path], capture_output=True, text=True, errors='replace')
                if r.returncode:
                    print('%s\t%s\t%s\t-\t-\t-\tllvm-dis failed' % (key, f['name'], f.get('type', '?')))
                    continue
                ops, used, width, signs = audit(r.stdout, f['name'])
                if not ops and not used:
                    continue
                n_hit += 1
                print('\t'.join([key, f['name'], f.get('type', '?'),
                                 ','.join('%s:%d' % kv for kv in sorted(ops.items())) or '-',
                                 ','.join(a[4:] for a in used) or '-',
                                 ','.join(w.replace('air.', '') for w in width) or '-',
                                 ','.join('%s:%d' % kv for kv in sorted(signs.items())) or '-']))
    print('simd-audit.py: %d functions, %d use a SIMD-group feature' % (n_fn, n_hit), file=sys.stderr)


if __name__ == '__main__':
    main()
