#!/usr/bin/env python3
"""The Metal front-end check's report and gate, from the text the two halves of the run wrote:
  --check DIR   check.sh's MC_OUT (corpus reports of the tree and the base, the NIR diff, debug ir3, reader check)
  --sweep DIR   sweep.sh's MC_OUT (the sweep over every function, kernelref)
Writes OUT/report.md (everything, every failure class with counts and examples), OUT/summary.md (the gates and the
headline numbers: $GITHUB_STEP_SUMMARY) and OUT/gate.txt (PASS|FAIL <tab> gate <tab> detail). With --gate the exit
status is 1 when a gate failed or a half that was asked for (--require check,sweep) left nothing.

The gates (.github/workflows/metal-check.yml):
  lost       no function the base revision translates is lost by the tree (the corpus report)
  nir        the NIR and interface of every function both translate are identical (nirdiff.txt), no air2nir run died
             on the tree -- but for a function whose line in nir-changes.tsv the commits checked add (a deliberate
             change of its translation)
  ir3        the debug ir3_compiler compiles every function the tree gained
  reader     upstream's reader check passes against the tree's reader
  simd32     (W10 P3.5) with boot-arg metal_simd32=1's model (HAKIOS_AIR_SIMD32=1) the tree loses no function it
             translates without it, no air2nir run dies with it only, and the debug ir3_compiler compiles every
             function it changes or gains (one failing without it too is listed, not counted); what it changes is
             informational (section 3b: the functions, the instructions with it and without)
  phone      (2026-12-22) with the phone's translation switches (metal_ptr_slots, metal_split_locals, metal_simd32: on
             by default there, off in the corpus report) the tree loses no function the base translates, changes no
             NIR or interface but nir-changes.tsv's, no air2nir run dies on the tree only, and the debug ir3_compiler
             compiles every function the tree gains with them (section 3c, with why the rest does not translate there)
  samplers   (2026-12-22) tools/air/inline_sampler.sh passes: the fixture's four inline samplers decoded as their words
             say, seven words Apple's encoder does not write refused (section 3d, with the corpus's words)
  sweep      no function died in the sweep but of a renderer limit known-limits.tsv lists, or as
             known-failures.tsv lists that function (a front-end bug found and not yet fixed)
  kernelref  no kernel differs from LLVM's answer -- where that varies with the order of the threads, from every
             answer of kernelref's 16 schedules and from the range they span; for kernelchecks.py's kernels, beyond
             fast math or from what their math says -- and none died but of a listed limit, or is listed so
             (known-failures.tsv, an allowlist that takes a new line only with the owner's OK)
  vfmt       (2026-12-19) air_metal_test --vertex-formats passes: 8- and 16-bit integer vertex formats reach a float
             member widened as Metal widens them (UChar2 into a float2 is 0..255), the pairs Metal refuses are refused
usage: report.py [--check DIR] [--sweep DIR] --out DIR [--require check,sweep] [--gate]"""
import argparse
import collections
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def lines(path):
    if not path or not os.path.exists(path):
        return None
    with open(path, errors='replace') as f:
        return [l.rstrip('\n') for l in f]


def read(path):
    ls = lines(path)
    return None if ls is None else '\n'.join(ls)


def limits():
    out = []
    for l in lines(os.path.join(HERE, 'known-limits.tsv')) or []:
        if not l.strip() or l.startswith('#'):
            continue
        r, cls, rx, why = (l.split('\t') + ['', '', '', ''])[:4]
        out.append((r, cls, re.compile(rx), why))
    return out


LIMITS = limits()


def known_failures():
    """known-failures.tsv: {(kind, library, function): (class, note)}"""
    out = {}
    for l in lines(os.path.join(HERE, 'known-failures.tsv')) or []:
        if not l.strip() or l.startswith('#'):
            continue
        kind, lib, fn, cls, note = (l.split('\t') + [''] * 5)[:5]
        out[(kind, lib, fn)] = (cls, note)
    return out


KNOWN = known_failures()


def limit_of(msg, renderer):
    for r, cls, rx, _ in LIMITS:
        if r in ('*', renderer) and rx.search(msg):
            return cls
    return None


def norm_death(msg):
    m = re.sub(r'^(making|running), rc \d+( \(signal \d+\))?: ', '', msg)
    m = re.sub(r'\S*mesa-[0-9.]+/src/|\S*\.\./src/|\S*/src/(?=(gallium|compiler|freedreno|util|mesa)/)', '', m)
    m = re.sub(r'^(softpipesweep|kernelrun|air2nir|ir3_compiler): ', '', m)
    m = re.sub(r':\d+:', ':', m)
    m = re.sub(r'0x[0-9a-fA-F]+', 'N', m)
    m = re.sub(r'(?<![A-Za-z_])\d+(?![A-Za-z_])', 'N', m)
    return m[:150]


def norm_reason(msg):
    m = re.sub(r"'[^']*'|\"[^\"]*\"", "'..'", msg)
    m = re.sub(r'0x[0-9a-fA-F]+', 'N', m)
    m = re.sub(r'(?<![A-Za-z_.])\d+(?![A-Za-z_])', 'N', m)
    return m[:110]


def table(rows, head):
    out = ['| ' + ' | '.join(head) + ' |', '|' + '---|' * len(head)]
    for r in rows:
        out.append('| ' + ' | '.join(str(x).replace('|', '\\|') for x in r) + ' |')
    return out


def classes(items, key, n=25, ex=3):
    """[(class, count, examples)] from (label, message) items, most common first"""
    count, examples = collections.Counter(), collections.defaultdict(list)
    for label, msg in items:
        k = key(msg)
        count[k] += 1
        if len(examples[k]) < ex:
            examples[k].append(label)
    return [(k, c, examples[k]) for k, c in count.most_common(n)], len(count)


def class_lines(cl, total_classes, what):
    out = []
    if not cl:
        return ['(none)']
    out += table([(c, '`%s`' % k, '; '.join('`%s`' % e for e in ex)) for k, c, ex in cl],
                 ['count', what, 'examples'])
    if total_classes > len(cl):
        out.append('(%d more classes in the part reports)' % (total_classes - len(cl)))
    return out


# --- the SIMD-group audit (W10 P3.1) -------------------------------------------------------------------------------

SIGN_WORDS = {
    'tid&31': 'a thread index & 31', 'tid>>5': 'a thread index / 32', 'tid%32': 'a thread index % 32',
    'sg*32': 'SIMD-group index * 32', 'lane~32': 'a lane against 31 / 32', 'delta16': 'a shuffle by 16',
    'lane31': 'lane 31 read', 'mask32': 'a vote masked to 32 bits', 'matrix': 'simdgroup_matrix (32 lanes by definition)'}


def simd_audit(rows, tree_fns, headline):
    """report lines for simd-audit.tsv (LIBRARY FUNCTION TYPE OPS ARGS WIDTH SIGNS a line), with each function's
    translation (the tree's corpus report); a headline for summary.md appended to HEADLINE"""
    fns = []
    for l in rows:
        c = l.split('\t')
        if len(c) < 7:
            continue
        ops = dict((o.rsplit(':', 1)[0], int(o.rsplit(':', 1)[1])) for o in c[3].split(',') if ':' in o)
        signs = dict((s.rsplit(':', 1)[0], int(s.rsplit(':', 1)[1])) for s in c[6].split(',') if ':' in s)
        tr = tree_fns.get((c[0], c[1]), {})
        fns.append(dict(lib=c[0], fn=c[1], type=c[2], ops=ops, args=c[4], width=c[5], signs=signs,
                        ok=tr.get('translate') == 'ok', error=tr.get('error', '')))
    reads = [f for f in fns if f['width'] != '-']
    hard = [f for f in fns if f['signs']]
    hard_only = [f for f in hard if f['width'] == '-']
    n_ok = sum(1 for f in fns if f['ok'])
    out = ['## 4a. SIMD-group functions (simd-audit.py; informational)', '',
           'This GPU\'s SIMD-group is 64 or 128 lanes (ir3), Apple\'s 32; a translated function\'s SIMD-group is the '
           'implementation\'s (air_intrinsics.c). %d functions use a SIMD-group or quad-group feature, %d of them '
           'translated; **%d read the width** (get_simd_width / get_simdgroup_size / [[threads_per_simdgroup]] / '
           '[[simdgroups_per_threadgroup]]); **%d show signs of a width of 32 written in**, %d of them without reading '
           'it.' % (len(fns), n_ok, len(reads), len(hard), len(hard_only)), '']
    headline.append('SIMD-group audit: %d functions use SIMD-group features (%d translated); %d read the width, %d show '
                    'signs of a hard-coded 32 (%d without reading the width).' % (
                        len(fns), n_ok, len(reads), len(hard), len(hard_only)))
    by_op = collections.defaultdict(lambda: [0, 0, 0])
    for f in fns:
        for o in f['ops']:
            by_op[o][0] += 1
            by_op[o][1] += f['ok']
            by_op[o][2] += f['ops'][o]
    out += table(sorted(((o, v[0], v[1], v[2]) for o, v in by_op.items()), key=lambda r: (-r[1], r[0])),
                 ['operation', 'functions', 'translated', 'call sites'])
    out.append('')
    by_sign = collections.defaultdict(lambda: [0, 0, 0])
    for f in hard:
        for s in f['signs']:
            by_sign[s][0] += 1
            by_sign[s][1] += f['width'] == '-'
            by_sign[s][2] += f['ok']
    out += table(sorted(((s, SIGN_WORDS.get(s, s), v[0], v[1], v[2]) for s, v in by_sign.items()),
                        key=lambda r: -r[2]), ['sign', 'what', 'functions', 'not reading the width', 'translated'])
    out.append('')
    out.append('### Signs of a width of 32, function by function (a sign is not a proof: read the width column beside it)')
    out.append('')
    groups = collections.OrderedDict()
    for f in sorted(hard, key=lambda f: (f['lib'], f['fn'])):
        k = (f['lib'], tuple(sorted(f['ops'])), f['width'], tuple(sorted(f['signs'])))
        groups.setdefault(k, []).append(f)
    rows_ = []
    for (lib, ops, width, signs), fs in groups.items():
        names = ', '.join('`%s`' % f['fn'] for f in fs[:3]) + (' and %d more' % (len(fs) - 3) if len(fs) > 3 else '')
        rows_.append(('/'.join(lib.split('/')[-2:]), names, '%d / %d' % (sum(f['ok'] for f in fs),
                                                                                       len(fs)),
                      ', '.join('%s:%d' % (s, fs[0]['signs'][s]) for s in signs), width,
                      ', '.join(ops)[:120]))
    out += table(rows_[:80], ['library', 'functions', 'translated', 'signs', 'reads the width', 'operations'])
    if len(rows_) > 80:
        out.append('(%d more groups in simd-audit.tsv)' % (len(rows_) - 80))
    out.append('')
    bad = [f for f in fns if not f['ok']]
    out.append('### Not translated: %d' % len(bad))
    out.append('')
    out += table([('/'.join(f['lib'].split('/')[-2:]), '`%s`' % f['fn'], f['type'],
                   (f['error'] or 'not in the corpus report')[:160]) for f in bad[:60]],
                 ['library', 'function', 'type', 'why (the tree\'s corpus report)'])
    out.append('')
    return out


# --- the corpus report -------------------------------------------------------------------------------------------

def corpus(path):
    """{(library, function): {field: value}} and the libraries whose air2nir run failed"""
    fns, failed = {}, []
    for l in lines(path) or []:
        c = l.split('\t')
        if len(c) < 2:
            continue
        f = {}
        for kv in c[1:]:
            k, _, v = kv.partition('=')
            f.setdefault(k, v)
        if 'air2nir' in f:
            failed.append((c[0], f['air2nir']))
            continue
        fns[(c[0], f.get('module', ''))] = f
    return fns, failed


# --- (W10 P3.5) boot-arg metal_simd32=1 against the switch off -------------------------------------------------------

def ir3_rows(path):
    """{(library, function): (rc, message, stats)} of an ir3-debug.sh table"""
    out = {}
    for l in lines(path) or []:
        c = l.split('\t') + [''] * 6
        if l:
            out[(c[1], c[2])] = (c[0], c[4], c[5])
    return out


def instr(stats):
    m = re.match(r'(\d+) instr', stats or '')
    return int(m.group(1)) if m else None


def simd32_section(C, t_ok, tree_failed, gates, headline):
    """report lines for check.sh's metal_simd32 part (corpus-simd32.txt, nirdiff-simd32.txt, ir3-simd32-on/off.tsv):
    the tree with the model against the tree without, function by function; its gate appended to GATES"""
    R = ['## 3b. Boot-arg metal_simd32=1 (off by default): the tree with Metal\'s 32-lane model against the tree '
         'without it', '']
    s_fns, s_failed = corpus(os.path.join(C, 'corpus-simd32.txt'))
    s_failed = [f for f in s_failed if f[0] not in {g[0] for g in tree_failed}]   # (died with it only)
    nd = lines(os.path.join(C, 'nirdiff-simd32.txt'))
    if not s_fns or nd is None:
        gates.append((False, 'simd32', 'no corpus-simd32.txt / nirdiff-simd32.txt'))
        return R + ['(no metal_simd32 part in this run)', '']
    s_ok = {k for k, f in s_fns.items() if f.get('translate') == 'ok'}
    lost, gained = sorted(t_ok - s_ok), sorted(s_ok - t_ok)
    m = re.search(r'identical=(\d+) differ=(\d+) gained=(\d+) lost=(\d+) runfail=(\d+)', nd[-1] if nd else '')
    same, differ, _, nlost, runfail = map(int, m.groups()) if m else (0, 0, 0, 0, 0)
    ig = re.search(r'ignored=(\d+)', nd[-1] if nd else '')
    changed = sorted({(l.split('\t')[0][len('DIFFERS '):], re.sub(r' #\d+$', '', l.split('\t', 1)[1])
                       .replace('interface ', '', 1)) for l in nd[:-1] if l.startswith('DIFFERS ') and '\t' in l})
    R.append('translated: off %d, **on %d**; gained %d, **LOST %d**; NIR + interface blocks: %d identical, %d differ '
             '(%d functions), %d only off, air2nir deaths with it only: %d' % (
                 len(t_ok), len(s_ok), len(gained), len(lost), same, differ, len(changed), nlost, runfail))
    if ig:
        R.append('')
        R.append('kernels whose interface gains `simd_width=32` (threadExecutionWidth 32) and nothing else: %s of %d '
                 'kernels translated' % (ig.group(1), sum(1 for f in s_fns.values() if f.get('translate') == 'ok' and
                                                          f.get('stage') == 'kernel')))
    R.append('')
    for k in lost[:20]:
        R.append('- LOST with it `%s` `%s`' % k)
    for k in gained[:20]:
        R.append('- gained with it `%s` `%s`' % k)
    on, off = ir3_rows(os.path.join(C, 'ir3-simd32-on.tsv')), ir3_rows(os.path.join(C, 'ir3-simd32-off.tsv'))
    bad = sorted(k for k, v in on.items() if v[0] != '0' and off.get(k, ('1',))[0] == '0')
    both = sorted(k for k, v in on.items() if v[0] != '0' and off.get(k, ('0',))[0] != '0' and k not in bad)
    R.append('')
    R.append('Debug ir3 (Adreno 650) over the %d functions it changes or gains: %d compiled with it, **%d fail with it '
             'only**, %d fail without it too' % (len(on), sum(1 for v in on.values() if v[0] == '0'), len(bad),
                                                   len(both)))
    for k in bad[:20]:
        R.append('- rc %s `%s` `%s`: %s' % (on[k][0], k[0], k[1], on[k][1]))
    rows, deltas = [], []
    for k in on:
        a, b = instr(off.get(k, ('', '', ''))[2]), instr(on[k][2])
        if a is not None and b is not None:
            deltas.append(b - a)
        rows.append((-abs(b - a) if a is not None and b is not None else 0, k,
                     ('`%s`' % os.path.basename(os.path.dirname(k[0]) or k[0]), '`%s`' % k[1],
                      off.get(k, ('', '', '-'))[2] or '-', on[k][2] or '-',
                      '%+d' % (b - a) if a is not None and b is not None else '-')))
    rows = [r[2] for r in sorted(rows)]   # (the biggest changes first)
    if deltas:
        deltas.sort()
        R.append('')
        R.append('instructions, with it minus without (the last variant ir3 printed): median %+d, range %+d .. %+d '
                 'over %d functions' % (deltas[len(deltas) // 2], deltas[0], deltas[-1], len(deltas)))
    R.append('')
    R += table(rows[:120], ['library', 'function', 'debug ir3 off', 'debug ir3 with metal_simd32=1', 'instr'])
    if len(rows) > 120:
        R.append('(%d more in ir3-simd32-on.tsv)' % (len(rows) - 120))
    R.append('')
    # what each operation costs (simd32-cost.py: a kernel an operation, minus the baseline kernel "-")
    cost = [l.split('\t') for l in lines(os.path.join(C, 'simd32-cost.tsv')) or [] if l.count('\t') == 4]
    base = next((c for c in cost if c[0] == '-'), None)
    if base and base[1].isdigit() and base[2].isdigit():
        R.append('### Each SIMD-group function in the debug ir3 (simd32-cost.py: its kernel minus a kernel without one; '
                 'static instructions, and loops: a loop runs once per distinct lane distance or per lane)')
        R.append('')
        d = lambda x, b: '%+d' % (int(x) - int(b)) if x.isdigit() else '-'  # noqa: E731
        extra = lambda c: '%+d' % ((int(c[2]) - int(base[2])) - (int(c[1]) - int(base[1]))) \
            if c[1].isdigit() and c[2].isdigit() else '-'  # noqa: E731
        R += table([('`%s`' % c[0], d(c[1], base[1]), d(c[2], base[2]), extra(c), c[3], c[4])
                    for c in cost if c[0] != '-'],
                   ['operation', 'off', 'metal_simd32=1', 'extra', 'loops off', 'loops on'])
        R.append('')
    headline.append('metal_simd32=1 (off by default): %d functions changed, %d gained, %d lost; debug ir3 %d fail '
                    'with it only%s' % (len(changed), len(gained), len(lost), len(bad),
                                        '; instructions median %+d' % deltas[len(deltas) // 2] if deltas else ''))
    gates.append((not lost and not nlost and not runfail and not bad and not s_failed, 'simd32',
                  'metal_simd32=1: %d changed, %d gained, %d lost (%d NIR blocks only off), %d air2nir deaths, %d '
                  'debug ir3 failures with it only' % (len(changed), len(gained), len(lost), nlost,
                                                        runfail + len(s_failed), len(bad))))
    return R


# --- (2026-12-22) the phone's translation switches, inline samplers ----------------------------------------------

def nir_diff_key(l):
    """a nirdiff DIFFERS line's (library, function); the interface block's too"""
    if not l.startswith('DIFFERS '):
        return None
    key, _, name = l[len('DIFFERS '):].partition('\t')
    name = re.sub(r' #\d+$', '', name)
    return key, name[len('interface '):] if name.startswith('interface ') else name


def phone_section(C, gates, headline):
    """report lines for check.sh's phone part (corpus-phone.txt, corpus-phone-base.txt, nirdiff-phone.txt): the tree
    against the base with the switches alioth_metal.m turns on by default; its gate appended to GATES"""
    R = ['## 3c. The phone\'s translation switches (metal_ptr_slots, metal_split_locals, metal_simd32: on by default '
         'there, off in section 1): the tree against the base', '']
    t_fns, t_failed = corpus(os.path.join(C, 'corpus-phone.txt'))
    b_fns, b_failed = corpus(os.path.join(C, 'corpus-phone-base.txt'))
    nd = lines(os.path.join(C, 'nirdiff-phone.txt'))
    if not t_fns or not b_fns or nd is None:
        gates.append((False, 'phone', 'no corpus-phone.txt / corpus-phone-base.txt / nirdiff-phone.txt'))
        return R + ['(no phone part in this run)', '']
    ok = lambda fns: {k for k, f in fns.items() if f.get('translate') == 'ok'}  # noqa: E731
    t_ok, b_ok = ok(t_fns), ok(b_fns)
    lost, gained = sorted(b_ok - t_ok), sorted(t_ok - b_ok)
    died = [f for f in t_failed if f[0] not in {g[0] for g in b_failed}]   # (air2nir died on the tree only)
    m = re.search(r'identical=(\d+) differ=(\d+) gained=(\d+) lost=(\d+) runfail=(\d+)', nd[-1] if nd else '')
    same, differ, _, nlost, runfail = map(int, m.groups()) if m else (0, 0, 0, 0, 0)
    allowed = set()
    for l in lines(os.path.join(C, 'nir-changes.txt')) or []:
        c = l.split('\t')
        if len(c) >= 2 and c[0] and not c[0].startswith('#'):
            allowed.add((c[0], c[1]))
    dl = [l for l in nd[:-1] if nir_diff_key(l) in allowed]
    ig = lines(os.path.join(C, 'ir3-phone-gained.tsv'))
    ibad = [l.split('\t') for l in ig or [] if l and not l.startswith('0\t')]
    R.append('translated: tree **%d**, base %d; gained %d, **LOST %d**; NIR + interface blocks: %d identical, **%d '
             'differ** (%d of them deliberate: nir-changes.tsv), %d only in the base; air2nir deaths on the tree '
             'only: %d; debug ir3 with them over the gained: %s' % (
                 len(t_ok), len(b_ok), len(gained), len(lost), same, differ, len(dl), nlost, runfail + len(died),
                 '%d of %d failed' % (len(ibad), len(ig)) if ig is not None else 'not run'))
    R.append('')
    for b in ibad[:30]:
        R.append('- debug ir3 rc %s `%s` `%s`: %s' % (b[0], b[1], b[2], b[4] if len(b) > 4 else ''))
    for k in lost[:30]:
        R.append('- LOST `%s` `%s`' % k)
    for k in gained[:30]:
        R.append('- gained `%s` `%s`' % k)
    for l in nd[:-1][:40]:
        R.append('- `%s`%s' % (l, ' -- deliberate (nir-changes.tsv)' if l in dl else ''))
    R.append('')
    errs = [('%s:%s' % k, f.get('error', '?')) for k, f in t_fns.items() if f.get('translate') == 'fail']
    cl, n = classes(errs, norm_reason, 30)
    R.append('### Why the rest does not translate with them (the tree), by class')
    R.append('')
    R += class_lines(cl, n, 'air2nir error')
    R.append('')
    headline.append('phone switches (metal_ptr_slots, metal_split_locals, metal_simd32): translated tree %d, base %d; '
                    'gained %d, lost %d' % (len(t_ok), len(b_ok), len(gained), len(lost)))
    gates.append((not lost and not nlost and not runfail and not died and differ - len(dl) == 0 and not ibad and
                  (ig is not None or not gained), 'phone',
                  'with the phone\'s switches: LOST %d of the base\'s %d translated (gained %d); %d NIR blocks '
                  'differ%s, %d only in the base, %d tree-only air2nir deaths; debug ir3 %s' % (
                      len(lost), len(b_ok), len(gained), differ - len(dl),
                      ' (+%d deliberate)' % len(dl) if dl else '', nlost, runfail + len(died),
                      '%d of the %d gained failed' % (len(ibad), len(ig)) if ig is not None else 'not run')))
    return R


def sampler_section(C, gates):
    """report lines for check.sh's inline sampler part (inline-sampler.txt, samplers-corpus.txt); its gate appended"""
    R = ['## 3d. Inline samplers (tools/air/inline_sampler.sh; the corpus\'s words as the tree decodes them)', '']
    t = lines(os.path.join(C, 'inline-sampler.txt'))
    if t is None:
        gates.append((False, 'samplers', 'no inline-sampler.txt'))
        return R + ['(no inline sampler part in this run)', '']
    rc = next((l for l in reversed(t) if l.startswith('inline_sampler.sh rc ')), 'inline_sampler.sh rc ?')
    said = next((l for l in t if l.startswith('inline_sampler.sh:') or l.startswith('FAIL')), rc)
    R += ['    ' + l for l in t[-14:]]
    R.append('')
    words, malformed = [], 0
    for l in lines(os.path.join(C, 'samplers-corpus.txt')) or []:
        count, _, rest = l.strip().partition(' ')
        if count.isdigit():
            f = dict(kv.partition('=')[::2] for kv in rest.split('\t'))
            if not rest.startswith('word=') or len(f) != 11:
                malformed += int(count)   # (a line cut into by another: check.sh's census)
                continue
            words.append((int(count), f))
    # a word whose meaning the 2026-12-22 decode changed: code 0 with an opaque border, or a LOD bias (two words)
    moved = [(n, f) for n, f in words if 'border' in f.get('address', '') or f.get('bias', '0x0000') != '0x0000']
    R.append('the corpus: %d inline samplers, %d distinct words; %d of them (%d samplers) an address code 0 with an '
             'opaque border or a LOD bias; %d lines not read (malformed)' % (
                 sum(n for n, _ in words), len(words), len(moved), sum(n for n, _ in moved), malformed))
    R.append('')
    R += table([(n, '`%s`' % f.get('word', '?'), f.get('address', '?'), f.get('filter', '?'), f.get('coord', '?'),
                 f.get('border', '?'), f.get('bias', '?')) for n, f in words[:20]],
               ['samplers', 'word', 'address', 'filter', 'coord', 'border', 'bias'])
    R.append('')
    gates.append((rc == 'inline_sampler.sh rc 0', 'samplers', '%s; the corpus: %d inline samplers in %d words, %d '
                  'words with an opaque border or a bias%s' % (said[:150], sum(n for n, _ in words), len(words),
                                                              len(moved), ', %d malformed' % malformed if malformed
                                                              else '')))
    return R


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--check')
    ap.add_argument('--sweep')
    ap.add_argument('--out', required=True)
    ap.add_argument('--require', default='')
    ap.add_argument('--gate', action='store_true')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    gates = []      # (ok, name, detail)
    R = []          # report.md
    S = []          # summary.md
    headline = []   # summary.md lines under the gates (informational)
    C = a.check if a.check and os.path.exists(os.path.join(a.check, 'tree.txt')) else None
    W = a.sweep if a.sweep and os.path.exists(os.path.join(a.sweep, 'sweep', 'libs.tsv')) else None
    for part, d in (('check', C), ('sweep', W)):
        if part in a.require.split(',') and not d:
            gates.append((False, part, 'the %s half of the run left no report' % part))
    tree = (read(os.path.join(C or W or '', 'tree.txt')) or '?').split(' ', 1)
    R.append('# Metal front-end host check')
    R.append('')
    R.append('tree `%s` %s' % (tree[0][:12], tree[1] if len(tree) > 1 else ''))
    phone = set()
    for d in (C, W):
        for l in (lines(os.path.join(d, 'libs-phone.txt')) if d else None) or []:
            phone.add(l)
    tree_fns = {}

    # --- check -----------------------------------------------------------------------------------------------------
    if C:
        base = (read(os.path.join(C, 'base.txt')) or '?').split(' ', 1)
        R.append('base `%s` %s' % (base[0][:12], base[1] if len(base) > 1 else ''))
        R.append('')
        tree_fns, tree_failed = corpus(os.path.join(C, 'corpus-tree.txt'))
        base_fns, base_failed = corpus(os.path.join(C, 'corpus-base.txt'))
        libs = sorted({k[0] for k in tree_fns} | {k[0] for k in base_fns})
        ok = lambda fns, k: fns.get(k, {}).get('translate') == 'ok'  # noqa: E731
        t_ok = {k for k in tree_fns if ok(tree_fns, k)}
        b_ok = {k for k in base_fns if ok(base_fns, k)}
        gained, lost = sorted(t_ok - b_ok), sorted(b_ok - t_ok)
        ph = {k for k in t_ok if k[0] in phone}
        R.append('## 1. Translation: the corpus report (air2nir --report), tree against base')
        R.append('')
        R.append('%d libraries, %d functions; translated: tree **%d**, base %d; gained %d, **LOST %d**; '
                 'the phone image + Flutter part (the PC\'s 117 libraries until 12-09, 3628 translated then): %d '
                 'libraries, %d translated' % (len(libs), len(tree_fns), len(t_ok), len(b_ok), len(gained), len(lost),
                                               len({l for l in libs if l in phone}), len(ph)))
        R.append('')
        stages = collections.Counter((f.get('stage', '?'), f.get('translate', '?')) for f in tree_fns.values())
        R += table(sorted((s, stages[(s, 'ok')], stages[(s, 'fail')]) for s in {s for s, _ in stages}),
                   ['stage', 'translated', 'not'])
        R.append('')
        R.append('reader=fail: %d; air2nir runs that died: tree %d %s, base %d' % (
            sum(1 for f in tree_fns.values() if f.get('reader') == 'fail'), len(tree_failed),
            ' '.join('`%s` (%s)' % x for x in tree_failed[:5]), len(base_failed)))
        for k in lost[:50]:
            R.append('- LOST `%s` `%s`' % k)
        for k in gained[:50]:
            R.append('- gained `%s` `%s`' % k)
        R.append('')
        errs = [('%s:%s' % k, f.get('error', '?')) for k, f in tree_fns.items() if f.get('translate') == 'fail']
        cl, n = classes(errs, norm_reason, 30)
        R.append('### Why the rest does not translate (the tree), by class')
        R.append('')
        R += class_lines(cl, n, 'air2nir error')
        R.append('')
        # (2026-12-22) every function constant 0, as a pipeline's specialisation (check.sh's corpus-fc0.txt)
        z_fns, _ = corpus(os.path.join(C, 'corpus-fc0.txt'))
        if z_fns:
            z_ok = {k for k, f in z_fns.items() if f.get('translate') == 'ok'}
            fcl = {k for k, f in tree_fns.items() if f.get('translate') == 'fail' and
                   'computes from function constants' in f.get('error', '')}
            R.append('With every function constant 0, as a pipeline\'s specialisation (AIR_FC=, informational): '
                     'translated %d (%+d against the above); of the %d refused above for a resource index the static '
                     'initializers compute from function constants, %d translate' % (
                         len(z_ok), len(z_ok) - len(t_ok), len(fcl), len(fcl & z_ok)))
            headline.append('every function constant 0, specialised (AIR_FC=): %d translated; %d of the %d refused for '
                            'a computed resource index translate' % (len(z_ok), len(fcl & z_ok), len(fcl)))
            zerr = [('%s:%s' % k, z_fns[k].get('error', '?')) for k in sorted(fcl - z_ok) if k in z_fns]
            zc, zn = classes(zerr, norm_reason, 8)
            if zc:
                R.append('')
                R += class_lines(zc, zn, 'air2nir error with every constant 0 (of those)')
            R.append('')
        gates.append((not lost, 'lost', 'LOST %d of the base\'s %d translated (gained %d)' % (len(lost), len(b_ok), len(gained))))

        R.append('## 2. NIR: every function both translate, base against tree')
        R.append('')
        nd = lines(os.path.join(C, 'nirdiff.txt'))
        if nd is None:
            gates.append((False, 'nir', 'no nirdiff.txt'))
        else:
            m = re.search(r'identical=(\d+) differ=(\d+) gained=(\d+) lost=(\d+) runfail=(\d+) uncompared=(\d+)'
                          r'(?: fixed=(\d+))?', nd[-1] if nd else '')
            # (12-09) the deliberate changes: nir-changes.tsv's lines the commits checked ADD (check.sh writes them
            # to nir-changes.txt) -- a function there may differ from the base; every other difference fails
            allowed = set()
            for l in lines(os.path.join(C, 'nir-changes.txt')) or []:
                c = l.split('\t')
                if len(c) >= 2 and c[0] and not c[0].startswith('#'):
                    allowed.add((c[0], c[1]))

            def diff_key(l):
                """a DIFFERS line's (library, function); the interface block's too"""
                if not l.startswith('DIFFERS '):
                    return None
                key, _, name = l[len('DIFFERS '):].partition('\t')
                name = re.sub(r' #\d+$', '', name)
                return key, name[len('interface '):] if name.startswith('interface ') else name
            dl = [l for l in nd[:-1] if diff_key(l) in allowed]
            if not m:
                gates.append((False, 'nir', 'nirdiff.txt has no summary'))
            else:
                same, differ, gain, lo, rf, unc = map(int, m.groups()[:6])
                fx = int(m.group(7) or 0)
                R.append('shader + interface blocks: %d identical, **%d differ** (%d of them deliberate: nir-changes.tsv), '
                         '%d only in the tree, **%d only in the base**; air2nir runs that died on the tree only: **%d**; '
                         'libraries where both died the same way (compared as far as both printed): %d; where only the '
                         'base died (a fix; compared as far as the base printed): %d'
                         % (same, differ, len(dl), gain, lo, rf, unc, fx))
                gates.append((differ - len(dl) == 0 and lo == 0 and rf == 0, 'nir',
                              '%d identical, %d differ%s, %d only in the base, %d tree-only air2nir deaths '
                              '(%d libraries where base and tree die alike%s)'
                              % (same, differ - len(dl), ' (+%d deliberate, nir-changes.tsv)' % len(dl) if dl else '',
                                 lo, rf, unc, ', %d where only the base died' % fx if fx else '')))
            for l in nd[:-1][:60]:
                R.append('- `%s`%s' % (l, ' -- deliberate (nir-changes.tsv)' if l in dl else ''))
            for k in sorted(allowed - {diff_key(l) for l in dl}):
                R.append('- nir-changes.tsv adds `%s:%s`, whose NIR does not differ from the base\'s (only in the '
                         'tree, or the same)' % k)
        R.append('')

        R.append('## 3. Debug ir3_compiler (assertions, NIR validation), Adreno 650')
        R.append('')
        ig = lines(os.path.join(C, 'ir3-gained.tsv'))
        if ig is None:
            gates.append((False, 'ir3', 'no ir3-gained.tsv'))
        else:
            bad = [l.split('\t') for l in ig if l and not l.startswith('0\t')]
            R.append('over the %d gained: %d failed' % (len(ig), len(bad)))
            for b in bad[:40]:
                R.append('- rc %s `%s` `%s`: %s' % (b[0], b[1], b[2], b[4] if len(b) > 4 else ''))
            gates.append((not bad, 'ir3', '%d of the %d gained failed' % (len(bad), len(ig))))
            # (W10 P3.3) what each gained function's variant came to (ir3-debug.sh's last column)
            for g in [l.split('\t') for l in ig if l][:40]:
                if len(g) > 5 and g[5]:
                    R.append('- `%s` `%s`: %s (%s s)' % (os.path.basename(os.path.dirname(g[1])), g[2], g[5], g[3]))
        ia = lines(os.path.join(C, 'ir3-all.tsv'))
        if ia is not None:
            rows = [l.split('\t') for l in ia if l]
            badall = [r for r in rows if r[0] != '0']
            secs = sum(int(r[3]) for r in rows if len(r) > 3 and r[3].isdigit())
            R.append('')
            R.append('over every translated function (informational; %s): %d compiled, %d failed, %d of %d run '
                     '(%d s of compile time)' % (' '.join(lines(os.path.join(C, 'ir3-all.rc')) or ['-']),
                                                 len(rows) - len(badall), len(badall), len(rows), len(t_ok), secs))
            R.append('')
            cl, n = classes([('%s:%s' % (r[1], r[2]), 'rc %s: %s' % (r[0], r[4] if len(r) > 4 else ''))
                             for r in badall], norm_death, 25)
            R += class_lines(cl, n, 'failure')
        R.append('')

        R += simd32_section(C, t_ok, tree_failed, gates, headline)
        R += phone_section(C, gates, headline)
        R += sampler_section(C, gates)

        R.append('## 4. Reader check (upstream readercheck.c, ASan + UBSan)')
        R.append('')
        rc = lines(os.path.join(C, 'readercheck.txt')) or []
        R += ['    ' + l for l in rc[-12:]]
        R.append('')
        m = [l for l in rc if l.startswith('readercheck exit ')]
        gates.append((bool(m) and m[-1] == 'readercheck exit 0', 'reader', m[-1] if m else 'no result'))

        sa = lines(os.path.join(C, 'simd-audit.tsv'))
        if sa is not None:
            R += simd_audit(sa, tree_fns, headline)

    # --- sweep -----------------------------------------------------------------------------------------------------
    if W:
        sw = os.path.join(W, 'sweep')
        rows = []    # (set, library, outcome, stage, entry, why, renderer)
        for l in lines(os.path.join(sw, 'libs.tsv')):
            c = l.split('\t')
            for r in lines(os.path.join(sw, c[0] + '.tsv')) or []:
                f = (r.split('\t') + [''] * 5)[:5]
                rows.append(('corpus', c[1]) + tuple(f))
        for r in lines(os.path.join(sw, 'ca.tsv')) or []:
            f = (r.split('\t') + [''] * 5)[:5]
            rows.append(('ca', 'QuartzCore default.pipelinelib') + tuple(f))
        rows = [r[:6] + (r[6] or 'softpipe',) for r in rows]
        pc674 = lambda r: r[0] == 'ca' or r[1].startswith(('flutter/', 'public/')) or \
            r[1].endswith('QuartzCore.framework/default.metallib')  # noqa: E731
        OUT = ('ran', 'notrun', 'refused', 'DIED', 'TIMEOUT', 'made')

        def counts(sel):
            c = collections.Counter(r[2] for r in sel)
            return [len(sel)] + [c[o] for o in OUT[:5]]
        head = ['functions', 'ran', 'made, not run', 'refused', 'DIED', 'timed out']
        R.append('## 5. The sweep: every function made into a pipeline and run once (softpipe; llvmpipe for subgroup code)')
        R.append('')
        R.append(' '.join(lines(os.path.join(sw, 'manifest.txt')) or []))
        R.append('')
        aa = [l.split('\t') for l in lines(os.path.join(sw, 'air2nir-assert.tsv')) or [] if l]
        R.append('The tree\'s air2nir built with assertions (build-sp) printing the NIR of every library: died on %d '
                 '(a front-end assertion the release corpus report does not make; informational):' % len(aa))
        R.append('')
        for c in aa[:30]:
            c = (c + [''] * 5)[:5]
            R.append('- `%s` rc %s, %s: `%s`' % (c[1], c[2], c[3], c[4]))
        R.append('')
        sets = [('everything', rows),
                ('the corpus (every metallib)', [r for r in rows if r[0] == 'corpus']),
                ('CoreAnimation\'s 451 specialised modules', [r for r in rows if r[0] == 'ca']),
                ('the PC\'s 674 set until 12-09 (CA, QuartzCore, alioth-tests, Flutter)', [r for r in rows if pc674(r)]),
                ('the phone image + Flutter libraries', [r for r in rows if r[0] == 'corpus' and r[1] in phone]),
                ('on softpipe', [r for r in rows if r[6] == 'softpipe']),
                ('on llvmpipe', [r for r in rows if r[6] == 'llvmpipe'])]
        if tree_fns:
            t = lambda r: tree_fns.get((r[1], r[4]), {}).get('translate')  # noqa: E731
            sets.insert(2, ('... that air2nir translates (corpus report: translate=ok)',
                            [r for r in rows if r[0] == 'corpus' and t(r) == 'ok']))
            sets.insert(3, ('... that air2nir does not translate', [r for r in rows if r[0] == 'corpus' and t(r) == 'fail']))
        R += table([[name] + counts(sel) for name, sel in sets], ['set'] + head)
        R.append('')
        deaths = [r for r in rows if r[2] == 'DIED']
        known = [(r, limit_of(r[5], r[6])) for r in deaths]
        listed = [r for r, k in known if not k and ('sweep', r[1], r[4]) in KNOWN]
        other = [r for r, k in known if not k and ('sweep', r[1], r[4]) not in KNOWN]
        R.append('### Deaths by class (%d: %d of a listed renderer limit, %d listed front-end failures, %d OTHER)'
                 % (len(deaths), len(deaths) - len(other) - len(listed), len(listed), len(other)))
        R.append('')
        for r in listed:
            R.append('- listed in known-failures.tsv (%s): `%s:%s` [%s, %s]: `%s`' % (
                KNOWN[('sweep', r[1], r[4])][0], r[1], r[4], r[3], r[6], r[5][:200]))
        stale = [k for k in KNOWN if k[0] == 'sweep' and not any(r[1] == k[1] and r[4] == k[2] for r in deaths)]
        for k in stale:
            R.append('- known-failures.tsv lists `%s:%s`, which no longer dies (%s): the line can go' % (k[1], k[2], next(
                (r[2] for r in rows if r[1] == k[1] and r[4] == k[2]), 'not in the sweep')))
        R.append('')
        kc = collections.Counter(k for _, k in known if k)
        for k, n in kc.most_common():
            ex = [r for r, kk in known if kk == k][:3]
            R.append('- %d x listed limit **%s** (e.g. %s)' % (n, k, '; '.join('`%s:%s`' % (r[1], r[4]) for r in ex)))
        R.append('')
        cl, n = classes([('%s:%s [%s, %s]' % (r[1], r[4], r[3], r[6]), r[5]) for r in other], norm_death, 40)
        R.append('OTHER deaths (the gate), by message:')
        R.append('')
        R += class_lines(cl, n, 'death')
        R.append('')
        gates.append((not other, 'sweep', '%d functions: %d ran, %d DIED (%d of listed renderer limits, %d listed front-end '
                      'failures, %d OTHER), %d timed out; llvmpipe %d ran of %d'
                      % (len(rows), sum(1 for r in rows if r[2] == 'ran'), len(deaths), len(deaths) - len(other) - len(listed),
                         len(listed), len(other), sum(1 for r in rows if r[2] == 'TIMEOUT'),
                         sum(1 for r in rows if r[2] == 'ran' and r[6] == 'llvmpipe'),
                         sum(1 for r in rows if r[6] == 'llvmpipe'))))
        for title, outcome, sel in (
                ('Refused (rwa_*_create said no) -- translated by air2nir', 'refused',
                 lambda r: not tree_fns or tree_fns.get((r[1], r[4]), {}).get('translate') != 'fail'),
                ('Refused -- not translated by air2nir either', 'refused',
                 lambda r: tree_fns and tree_fns.get((r[1], r[4]), {}).get('translate') == 'fail'),
                ('Made but not run (an input the bench could not make)', 'notrun', lambda r: True),
                ('Timed out', 'TIMEOUT', lambda r: True)):
            its = [('%s:%s [%s]' % (r[1], r[4], r[3]), r[5]) for r in rows if r[2] == outcome and sel(r)]
            cl, n = classes(its, norm_reason, 30)
            R.append('### %s: %d' % (title, len(its)))
            R.append('')
            R += class_lines(cl, n, 'reason')
            R.append('')

        R.append('## 6. kernelref: kernels on softpipe against LLVM on this processor')
        R.append('')
        ks = lines(os.path.join(W, 'kernelref-suite.txt')) or []
        R += ['    ' + l for l in ks[-20:]]
        R.append('')
        m = re.search(r'kernelref: (\d+) pass, (\d+) FAIL, (\d+) died', ks[-1] if ks else '')
        suite_ok = bool(m) and m.group(2) == '0' and m.group(3) == '0'
        kc_rows = [l.split('\t') for l in lines(os.path.join(W, 'kernelref-corpus.tsv')) or [] if l]
        kcount = collections.Counter(r[0] for r in kc_rows)
        text = lambda r: r[3] if len(r) > 3 else ''  # noqa: E731
        checked = [r for r in kc_rows if 'checked by kernelchecks.py' in text(r)]
        varies = [r for r in kc_rows if r[0] == 'PASS' and "the CPU's answer varies" in text(r)]
        R.append('every kernel of the corpus (%d), default inputs, floats within 1e-5 (fast math): %d PASS, %d FAIL, '
                 '%d DIED, %d REFUSED, %d SKIP, %d VACUOUS (the inputs made it write nothing), %d NOTRUN (an input the '
                 'library refused); %d checked by their own math instead (kernelchecks.py: realistic inputs, their '
                 'dispatch, properties), %d passed against the set of the CPU\'s answers (it varies with the order of '
                 'the threads: 16 schedules)' % (
                     len(kc_rows), kcount['PASS'], kcount['FAIL'], kcount['DIED'], kcount['REFUSED'], kcount['SKIP'],
                     kcount['VACUOUS'], kcount['NOTRUN'], len(checked), len(varies)))
        R.append('')
        R.append('known-failures.tsv lists %s.' % (
            '%d kernelref kernels' % sum(1 for k in KNOWN if k[0] == 'kernelref') if any(k[0] == 'kernelref' for k in KNOWN)
            else 'no kernelref kernel (an empty allowlist: a new line needs the owner\'s OK)'))
        R.append('')
        klisted = lambda r: ('kernelref', r[1], r[2]) in KNOWN  # noqa: E731
        kfail = [r for r in kc_rows if r[0] == 'FAIL' and not klisted(r)]
        kfail_listed = [r for r in kc_rows if r[0] == 'FAIL' and klisted(r)]
        kdied = [r for r in kc_rows if r[0] == 'DIED']
        kdied_other = [r for r in kdied if not limit_of(r[3] if len(r) > 3 else '', 'softpipe') and not klisted(r)]
        for r in kfail[:40]:
            R.append('- FAIL `%s:%s`: %s' % (r[1], r[2], r[3][:300] if len(r) > 3 else ''))
        for r in kfail_listed:
            R.append('- FAIL, listed in known-failures.tsv (%s): `%s:%s`: %s' % (
                KNOWN[('kernelref', r[1], r[2])][0], r[1], r[2], r[3][-200:] if len(r) > 3 else ''))
        for k in KNOWN:
            if k[0] == 'kernelref' and not any(r[1] == k[1] and r[2] == k[2] and r[0] in ('FAIL', 'DIED') for r in kc_rows):
                R.append('- known-failures.tsv lists `%s:%s`, which no longer fails: the line can go' % (k[1], k[2]))
        for r in kdied[:40]:
            R.append('- DIED `%s:%s`: %s' % (r[1], r[2], r[3][:300] if len(r) > 3 else ''))
        R.append('')
        passed = [r for r in kc_rows if r[0] == 'PASS']
        R.append('PASS (%d): %s%s' % (len(passed), ', '.join('`%s:%s`' % (os.path.basename(r[1]), r[2]) for r in passed[:60]),
                                      ' ...' if len(passed) > 60 else ''))
        R.append('')
        R.append('### Checked by their own math (tools/air/kernelchecks.py): %d' % len(checked))
        R.append('')
        for r in checked:
            R.append('- %s `%s:%s`:' % (r[0], r[1], r[2]))
            for part in text(r).split(': ', 1)[-1].split(' || '):
                R.append('  - %s' % part[:600])
        R.append('')
        R.append('### Passed against the set of the CPU\'s answers (the order of the threads changes it): %d' % len(varies))
        R.append('')
        for r in varies:
            m = re.search(r"softpipe's answer is [^;|]*\(the CPU's answer varies: [^)]*\)", text(r))
            R.append('- `%s:%s`: %s' % (r[1], r[2], m.group(0) if m else text(r)[-300:]))
        R.append('')
        for title, v in (('Skipped (no exact CPU reference, or an input the harness cannot make)', 'SKIP'),
                         ('Refused by the library', 'REFUSED'), ('Not run (the library refused an input)', 'NOTRUN'),
                         ('Vacuous (nothing written with these inputs)', 'VACUOUS')):
            cl, n = classes([('%s:%s' % (r[1], r[2]), r[3] if len(r) > 3 else '') for r in kc_rows if r[0] == v],
                            norm_reason, 30)
            R.append('### %s: %d' % (title, kcount[v]))
            R.append('')
            R += class_lines(cl, n, 'reason')
            R.append('')
        gates.append((suite_ok and not kfail and not kdied_other and bool(ks), 'kernelref',
                      'suite: %s; corpus: %d PASS (%d checked by their own math, %d against the CPU\'s varying answers), '
                      '%d FAIL (%d listed), %d DIED (%d of listed limits)' % (
                          ks[-1] if ks else 'no result', kcount['PASS'],
                          sum(1 for r in checked if r[0] == 'PASS'), len(varies), kcount['FAIL'], len(kfail_listed),
                          len(kdied), len(kdied) - len(kdied_other))))

        # (2026-12-19, issue #11) integer vertex formats into floating-point members (air_metal_test --vertex-formats)
        R.append('## 7. Vertex formats: integer formats into floating-point members, as Metal converts them')
        R.append('')
        vf = lines(os.path.join(W, 'vertex-formats.txt')) or []
        R += ['    ' + l for l in vf[-24:]]
        R.append('')
        vline = next((l for l in reversed(vf) if 'vertex-formats: ' in l), '')
        vm = re.search(r'vertex-formats: (\d+) of (\d+) served cases right, (\d+) of (\d+) refused by name: PASS', vline)
        gates.append((bool(vm) and vm.group(1) == vm.group(2) and vm.group(3) == vm.group(4), 'vfmt',
                      vline.split('air_metal_test: ', 1)[-1][:160] if vline else
                      (vf[-1][:160] if vf else 'no vertex-formats.txt')))

    # --- gates -----------------------------------------------------------------------------------------------------
    S.append('## Metal front-end host check: %s' % ('PASS' if all(g[0] for g in gates) else 'FAIL'))
    S.append('')
    S.append('tree `%s`%s' % (tree[0][:12], ', base `%s`' % base[0][:12] if C else ''))
    S.append('')
    S += table([('PASS' if ok else '**FAIL**', name, detail) for ok, name, detail in gates], ['', 'gate', ''])
    S.append('')
    for h in headline:
        S.append(h)
        S.append('')
    S.append('The whole report (every class with counts and examples) is the run\'s metal-check-report artifact.')
    with open(os.path.join(a.out, 'summary.md'), 'w') as f:
        f.write('\n'.join(S) + '\n')
    with open(os.path.join(a.out, 'report.md'), 'w') as f:
        f.write('\n'.join(S + [''] + R) + '\n')
    with open(os.path.join(a.out, 'gate.txt'), 'w') as f:
        for ok, name, detail in gates:
            f.write('%s\t%s\t%s\n' % ('PASS' if ok else 'FAIL', name, detail))
    print('\n'.join(S))
    return 1 if a.gate and not all(g[0] for g in gates) else 0


if __name__ == '__main__':
    sys.exit(main())
