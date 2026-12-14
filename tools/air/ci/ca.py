#!/usr/bin/env python3
"""CoreAnimation's 451 specialised Metal functions, from QuartzCore's default.pipelinelib (iOS 16.5 20F66), as a
softpipesweep.sh manifest: each module cut out of default.pipelinelib/functions (a 0x0B17C0DE wrapper each, in
file order) into OUTDIR/fnNNN.bc, and one line a function on stdout:
    OUTDIR/fnNNN.bc <tab> vertex|fragment <tab> ENTRY <tab> MTLPixelFormat,... (the colour attachments)
The colour formats are those of a precompiled pipeline that names the function (pipelines.desc), this panel's
BGRA8 (80) first; a function no pipeline names gets fc_attachment_count BGRA8 attachments.

pipelines.desc, as read off the file (no Apple header): a u32 count of 11 header words; four TABLES, each a u32
COUNT then COUNT u32 offsets relative to the table start --
  0x54     451 specialised function names   ("com.apple.coreanimation.frag.A2Xghfc"); entry = 4 u32 + NUL string
  0x7ab8  1079 pipeline names
  0x14d2c  451 function descriptors         base function (the module's entry point) + its function constants
  0x107d50 1079 pipeline descriptors        vertex/fragment function names + colour attachments
a descriptor object is a u8 FIELD COUNT then fields (u8 tag, u8 length, value), a string or sub-table at the offset
some field names. The modules of default.pipelinelib/functions are the specialised functions in table 0 order.
usage: ca.py PIPELINELIB_DIR OUTDIR
       ca.py PIPELINELIB_DIR OUTDIR PIPELINE...   the modules written as above, then one line a named pipeline
                                                  (e.g. PBGRABsovXm_TimgA2Xhf_Isrc): tools/air/cadraws.c's
                                                  VERTEX.bc:ENTRY:FRAGMENT.bc:ENTRY"""
import collections
import os
import re
import struct
import sys

PL, OUT, PIPES = sys.argv[1], sys.argv[2], sys.argv[3:]
data = open(os.path.join(PL, 'pipelines.desc'), 'rb').read()


def table(at):
    n = struct.unpack_from('<I', data, at)[0]
    return [at + o for o in struct.unpack_from('<%dI' % n, data, at + 4)]


def cstr(at):
    return data[at:data.index(b'\0', at)].decode('ascii', 'replace')


def fields(at):
    n, p, out = data[at], at + 1, collections.OrderedDict()
    for _ in range(n):
        tag, ln = data[p], data[p + 1]
        out[tag] = data[p + 2:p + 2 + ln]
        p += 2 + ln
    return out


def u32(b):
    return int.from_bytes(b[:4].ljust(4, b'\0'), 'little')


def name_entry(at):
    return cstr(at + 16)


DT = {3: 'float', 16: 'half', 29: 'int', 33: 'uint', 37: 'short', 41: 'ushort', 45: 'char', 49: 'uchar',
      51: 'uchar3', 50: 'uchar2', 52: 'uchar4', 53: 'bool', 4: 'float2', 6: 'float4'}


def value_str(dt, v):
    dt = DT.get(dt, 'dt%d' % dt)
    if dt in ('bool', 'uchar', 'char'):
        return str(v[0])
    if dt.startswith('uchar'):
        return ','.join(str(b) for b in v)
    if dt in ('ushort', 'short'):
        return str(int.from_bytes(v[:2], 'little'))
    if dt == 'float':
        return '%g' % struct.unpack('<f', v[:4])[0]
    return v.hex()


fn_names = [name_entry(a) for a in table(0x54)]
functions = []
for at in table(0x14d2c):
    f = fields(at)
    base = name_entry(at + u32(f[0]))
    consts = {}
    for c in table(at + u32(f[1])):
        cf = fields(c)
        consts[cstr(c + u32(cf[1]))] = value_str(u32(cf[2]), cf[3])
    functions.append((base, consts))
formats = {}
for at in table(0x107d50):
    f = fields(at)
    frag = name_entry(at + u32(f[2])) if 2 in f else None
    desc = []
    if 8 in f:
        for a in table(at + u32(f[8])):
            desc.append('[%s]' % ','.join('%d:%d' % (t, u32(v)) for t, v in fields(a).items()))
    # (an attachment of exactly an index and a format, as the PC's sweep took them: 12-09 metal-softpipe-check.sh)
    atts = [int(m) for m in re.findall(r'\[0:\d+,1:(\d+)\]', ' '.join(desc))]
    if frag and atts and all(x < 500 for x in atts):
        cur = formats.get(frag)
        if cur is None or (atts[0] == 80 and cur[0] != 80):
            formats[frag] = atts

blob = open(os.path.join(PL, 'functions'), 'rb').read()
magic, pos, mods = struct.pack('<I', 0x0B17C0DE), 0, []
while (i := blob.find(magic, pos)) >= 0:
    _, _, off, size, _ = struct.unpack_from('<5I', blob, i)
    mods.append(blob[i:i + off + size])
    pos = i + 4
if len(mods) != len(fn_names):
    sys.exit('ca.py: %d modules in functions, %d function names in pipelines.desc' % (len(mods), len(fn_names)))
os.makedirs(OUT, exist_ok=True)
for i in range(len(fn_names)):
    with open(os.path.join(OUT, 'fn%03d.bc' % i), 'wb') as fp:
        fp.write(mods[i])
if PIPES:
    # (2026-12-15, ca-fastdraw) the named precompiled pipelines as tools/air/cadraws.c's specs, one a line:
    # VERTEX.bc:ENTRY:FRAGMENT.bc:ENTRY (the modules just written, each with its module's entry point)
    pnames = [name_entry(at) for at in table(0x7ab8)]
    for want in PIPES:
        if want not in pnames:
            sys.exit('ca.py: no pipeline %s' % want)
        f = fields(table(0x107d50)[pnames.index(want)])
        spec = []
        for tag in (1, 2):
            fi = fn_names.index(name_entry(table(0x107d50)[pnames.index(want)] + u32(f[tag])))
            spec += [os.path.join(OUT, 'fn%03d.bc' % fi), functions[fi][0]]
        print(':'.join(spec))
    sys.exit(0)
for i, name in enumerate(fn_names):
    path = os.path.join(OUT, 'fn%03d.bc' % i)
    base, consts = functions[i]
    stage = 'vertex' if '.vert.' in name else 'fragment' if '.frag.' in name else 'kernel'
    m = re.match(r'\d+', consts.get('fc_attachment_count', ''))
    n = int(m.group(0)) if m else 1
    fmt = formats.get(name) or [80] * max(n, 1)
    print('%s\t%s\t%s\t%s' % (path, stage, base, ','.join(map(str, fmt))))
print('ca.py: %d modules, %d with a pipeline\'s formats' % (len(fn_names), sum(1 for n in fn_names if n in formats)),
      file=sys.stderr)
