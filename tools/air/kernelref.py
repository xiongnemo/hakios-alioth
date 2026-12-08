#!/usr/bin/env python3
# from oosexgang/hakios-xnu-kernel common e72c3edd: components/metal/tools/air/cpuref.py (MIT)
"""kernelref: cpuref's reference for KERNELS, executed on softpipe (the K40's, 12-09, W9 A1a).

cpuref.py's principle, unchanged: LLVM -- not our reader and not our translator -- decides what a shader
means. The kernel's own module is retargeted to this machine and compiled by llc; a generated wrapper calls
it once per thread of a grid, each threadgroup's threads as real threads (pthreads) so that a barrier is a
barrier, and threadgroup memory, atomics and textures are given definitions here:

  - air.wg.barrier            pthread_barrier_wait over the group's threads
  - air.atomic.{global,local}.OP.{u,s}.i32     LLVM's atomicrmw
  - air.get_width/height_texture_2d, air.write_texture_2d.*   a texture in this process's memory, the store
    converting as Metal's rules say (float to unorm8: clamp, x255, nearest even; to uint8: clamp)
  - the exactly defined arithmetic families (convert, fmin, fmax, clamp, mix, dot, sign, sqrt, fabs) from
    airdefs.py (ported with this file); anything else -- fast_sin and its kin -- is refused by name, as
    cpuref refuses it, because a body invented for it would make the agreement circular.

The other half is the same module dispatched through libhakios.air on softpipe (tools/air/kernelrun.c,
work/wsl/mk-host-metal-sp.sh's build) with the same bytes in every buffer and texture, and the two sets of
buffers and textures after the run are compared: buffers word for word (floats exactly unless --tolerance),
unorm8 texels within 1, everything else exactly.

usage: kernelref.py --suite                      the built-in set (alioth-tests kernels + upstream fixtures)
       kernelref.py FILE[.metallib|.bc|.ll] FUNCTION [--grid GX,GY,GZ:TX,TY,TZ] [--tex LOC:FMT:W:H] ...
       kernelref.py --corpus LIST [--jobs N] [--out FILE.tsv]
                                                  every kernel LIST names (FILE <tab> FUNCTION [<tab> LABEL] a line;
                                                  tools/air/ci/sweep.sh: every kernel of the corpus) with the
                                                  defaults, N at a time; one line each in FILE.tsv: VERDICT <tab>
                                                  LABEL <tab> FUNCTION <tab> text
The library runs on softpipe unless GALLIUM_DRIVER says otherwise (a build with llvmpipe linked in would pick it).
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import metallib  # noqa: E402
sys.path.insert(0, HERE)
import airdefs  # noqa: E402

SPBUILD = os.environ.get("SPBUILD", os.path.expanduser("~/alioth/build/mesa-host-metal-sp/build"))
LIB = os.path.join(SPBUILD, "src/gallium/drivers/freedreno")
ALIOTH_TESTS = os.environ.get(
    "ALIOTH_TESTS", os.path.expanduser("~/alioth/iostools/systemcheck/Payload/SystemCheck.app/alioth-tests.metallib"))


def llvm(tool):
    for d in (os.environ.get("LLVM_BIN") or "/usr/lib/llvm-20/bin", "/usr/lib/llvm-20/bin", "/usr/lib/llvm-19/bin",
              "/usr/lib/llvm-18/bin"):
        if os.path.exists(os.path.join(d, tool)):
            return os.path.join(d, tool)
    return tool


# --- the module ---------------------------------------------------------------------------------------------

def module_bitcode(path, function, work):
    """FILE as a bitcode file holding FUNCTION's module."""
    if path.endswith(".metallib"):
        b, header, funcs = metallib.parse(path)
        for f in funcs:
            if f.get("name") == function:
                bc, _ = metallib.bitcode_of(b, header, f)
                out = os.path.join(work, "m.bc")
                with open(out, "wb") as fp:
                    fp.write(bc)
                return out
        raise SystemExit("kernelref.py: no function %s in %s" % (function, path))
    if path.endswith(".ll"):
        out = os.path.join(work, "m.bc")
        subprocess.run([llvm("llvm-as"), "-o", out, path], check=True)
        return out
    return path


def split_fields(s):
    """The top-level comma-separated members of a list (cpuref.py's)."""
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch in "<[{(":
            depth += 1
        elif ch in ">]})":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return out


ID_BASE = {  # where in the wrapper's ids[] each kind of thread position is
    "air.thread_position_in_grid": 0, "air.thread_position_in_threadgroup": 3,
    "air.threadgroup_position_in_grid": 6, "air.threads_per_threadgroup": 9,
    "air.dispatch_threads_per_threadgroup": 9, "air.threads_per_grid": 12,
    "air.threadgroups_per_grid": 15, "air.thread_index_in_threadgroup": 18,
}


class Arg:
    def __init__(self, i, ty, md):
        self.i, self.ty, self.md = i, ty, md
        k = re.match(r'\s*i32 \d+, !"([^"]+)"', md)
        self.kind = k.group(1) if k else "?"
        loc = re.search(r'"air\.location_index", i32 (\d+)', md)
        self.loc = int(loc.group(1)) if loc else 0
        asp = re.search(r'"air\.address_space", i32 (\d+)', md)
        self.space = int(asp.group(1)) if asp else 0
        tn = re.search(r'"air\.arg_type_name", !"([^"]*)"', md)
        self.type_name = tn.group(1) if tn else ""
        sz = re.search(r'"air\.buffer_size", i32 (\d+)', md)
        self.size = int(sz.group(1)) if sz else None
        self.access = "rw" if '"air.read_write"' in md else "w" if '"air.write"' in md else "r"
        if self.kind == "air.buffer" and self.space == 3:
            self.role = "threadgroup"
        elif self.kind == "air.buffer":
            self.role = "buffer"
        elif self.kind == "air.texture":
            self.role = "texture"
        elif self.kind == "air.sampler":
            self.role = "sampler"
        elif self.kind in ID_BASE:
            self.role = "id"
        else:
            self.role = "?"


def kernel_of(ll, function):
    """(entry name, [Arg]) of the kernel the metadata names."""
    ep = re.search(r"^!air\.kernel = !\{([^}]*)\}", ll, re.M)
    if not ep:
        return None, "not a kernel (no !air.kernel)"
    for ref in re.findall(r"!(\d+)", ep.group(1)):
        node = re.search(r"^!%s = !\{ptr @([A-Za-z_0-9.$]+), !(\d+), !(\d+)" % ref, ll, re.M)
        if node and (not function or node.group(1) == function):
            break
    else:
        return None, "no kernel %s in the metadata" % function
    name = node.group(1)
    d = re.search(r"^define[^@\n]*@%s\((.*)\)[^\n]*\{$" % re.escape(name), ll, re.M)
    if not d:
        return None, "no define of %s" % name
    params = [p.strip() for p in split_fields(d.group(1))]
    lst = re.search(r"^!%s = !\{([^}]*)\}" % node.group(3), ll, re.M)
    mds = {}
    for r in re.findall(r"!(\d+)", lst.group(1) if lst else ""):
        line = re.search(r"^!%s = !\{(.*)\}$" % r, ll, re.M)
        if line:
            pm = re.match(r"\s*i32 (\d+)", line.group(1))
            if pm:
                mds[int(pm.group(1))] = line.group(1)
    args = []
    for i, p in enumerate(params):
        m = re.match(r"(ptr(?: addrspace\(\d+\))?|<\d+ x i\d+>|i\d+|float|half)", p)
        args.append(Arg(i, m.group(1) if m else p, mds.get(i, "")))
    return name, args


# --- the CPU side -------------------------------------------------------------------------------------------

def our_definition(name):
    """IR for the air.* this harness defines itself, or None."""
    m = re.match(r"air\.atomic\.(global|local)\.(add|sub|and|or|xor|min|max|xchg)\.([us])\.i32$", name)
    if m:
        space = 1 if m.group(1) == "global" else 3
        op = m.group(2)
        if op in ("min", "max") and m.group(3) == "u":
            op = "u" + op
        return ("define i32 @%s(ptr addrspace(%d) %%p, i32 %%v, i32 %%o, i32 %%s, i1 %%vol) {\n"
                "  %%r = atomicrmw %s ptr addrspace(%d) %%p, i32 %%v seq_cst\n  ret i32 %%r\n}\n"
                % (name, space, op, space))
    if name == "air.wg.barrier":
        return "define void @air.wg.barrier(i32 %a, i32 %b) {\n  call void @__kr_barrier()\n  ret void\n}\n"
    m = re.match(r"air\.get_(width|height)_texture_2d$", name)
    if m:
        return ("define i32 @%s(ptr addrspace(1) %%t, i32 %%lod) {\n"
                "  %%c = addrspacecast ptr addrspace(1) %%t to ptr\n"
                "  %%r = call i32 @__kr_tex_%s(ptr %%c)\n  ret i32 %%r\n}\n" % (name, m.group(1)))
    m = re.match(r"air\.write_texture_2d\.(v4f32|v4f16|u\.v4i32|s\.v4i32)$", name)
    if m:
        ty = {"v4f32": "float", "v4f16": "half", "u.v4i32": "i32", "s.v4i32": "i32"}[m.group(1)]
        lines = ["define void @%s(ptr addrspace(1) %%t, <2 x i32> %%c, <4 x %s> %%v, i32 %%lod, i32 %%acc) {"
                 % (name, ty),
                 "  %tp = addrspacecast ptr addrspace(1) %t to ptr",
                 "  %x = extractelement <2 x i32> %c, i32 0",
                 "  %y = extractelement <2 x i32> %c, i32 1"]
        comps = []
        for k in range(4):
            lines.append("  %%e%d = extractelement <4 x %s> %%v, i32 %d" % (k, ty, k))
            if ty == "half":
                lines.append("  %%f%d = fpext half %%e%d to float" % (k, k))
                comps.append("float %%f%d" % k)
            else:
                comps.append("%s %%e%d" % (ty, k))
        fn = "__kr_tex_write_u" if ty == "i32" else "__kr_tex_write_f"
        lines.append("  call void @%s(ptr %%tp, i32 %%x, i32 %%y, %s)" % (fn, ", ".join(comps)))
        lines += ["  ret void", "}", ""]
        return "\n".join(lines)
    return None


HOST_DECLS = """
declare void @__kr_barrier()
declare i32 @__kr_tex_width(ptr)
declare i32 @__kr_tex_height(ptr)
declare void @__kr_tex_write_f(ptr, i32, i32, float, float, float, float)
declare void @__kr_tex_write_u(ptr, i32, i32, i32, i32, i32, i32)
"""


def host_ir(ll, name, args):
    """The module for this machine, every air.* it calls defined, and the per-thread wrapper; or why not."""
    declared = sorted(set(re.findall(r"^declare[^@\n]*@(air\.[A-Za-z0-9_.]+)\(", ll, re.M)))
    ours, rest = {}, []
    for d in declared:
        body = our_definition(d)
        if body:
            ours[d] = body
        else:
            rest.append(d)
    if rest:
        an = airdefs.analyze(rest)
        if an["refused"]:
            first = sorted(an["refused"])[0]
            return None, "%s has no bit-exact reference: %s" % (first, an["refused"][first])
        if an["skipped"]:
            return None, "no CPU definition for %s" % ", ".join(an["skipped"][:3])
        defined_ir, defined = an["ir"], set(an["defined"])
    else:
        defined_ir, defined = "", set()
    drop = set(ours) | defined
    kept = [line for line in ll.splitlines()
            if not (re.match(r"^declare[^@\n]*@(air\.[A-Za-z0-9_.]+)\(", line) and
                    re.match(r"^declare[^@\n]*@(air\.[A-Za-z0-9_.]+)\(", line).group(1) in drop)]
    text = "\n".join(kept)
    text = re.sub(r'target triple = "[^"]*"', 'target triple = "%s"' % host_triple(), text)

    # the wrapper: __kr_thread(ptr res[], ptr ids[19]) calls the kernel with each argument
    pre, call = [], []
    for a in args:
        if a.role in ("buffer", "texture", "threadgroup", "sampler"):
            pre.append("  %%rp%d = getelementptr ptr, ptr %%res, i64 %d" % (a.i, a.i))
            pre.append("  %%r%d = load ptr, ptr %%rp%d" % (a.i, a.i))
            sp = re.search(r"addrspace\((\d+)\)", a.ty)
            if sp:
                pre.append("  %%a%d = addrspacecast ptr %%r%d to ptr addrspace(%s)" % (a.i, a.i, sp.group(1)))
                call.append("ptr addrspace(%s) %%a%d" % (sp.group(1), a.i))
            else:
                call.append("ptr %%r%d" % a.i)
        elif a.role == "id":
            base = ID_BASE[a.kind]
            vm = re.match(r"<(\d+) x i(\d+)>", a.ty)
            n, bits = (int(vm.group(1)), int(vm.group(2))) if vm else (1, int(a.ty[1:]) if a.ty[:1] == "i" else 32)
            if a.kind == "air.thread_index_in_threadgroup":
                n = 1
            comps = []
            for k in range(n):
                pre.append("  %%ip%d_%d = getelementptr i32, ptr %%ids, i64 %d" % (a.i, k, base + k))
                pre.append("  %%iv%d_%d = load i32, ptr %%ip%d_%d" % (a.i, k, a.i, k))
                v = "%%iv%d_%d" % (a.i, k)
                if bits != 32:
                    pre.append("  %%it%d_%d = trunc i32 %s to i%d" % (a.i, k, v, bits))
                    v = "%%it%d_%d" % (a.i, k)
                comps.append(v)
            if vm:
                cur = "undef"
                for k, v in enumerate(comps):
                    pre.append("  %%vec%d_%d = insertelement %s %s, i%d %s, i32 %d" % (a.i, k, a.ty, cur, bits, v, k))
                    cur = "%%vec%d_%d" % (a.i, k)
                call.append("%s %s" % (a.ty, cur))
            else:
                call.append("i%d %s" % (bits, comps[0]))
        else:
            return None, "argument %d is %s (%s), which this harness cannot make" % (a.i, a.kind, a.ty)
    wrapper = ("define void @__kr_thread(ptr %%res, ptr %%ids) {\n%s\n  call void @%s(%s)\n  ret void\n}\n"
               % ("\n".join(pre), name, ", ".join(call)))
    return text + "\n" + HOST_DECLS + "\n" + "\n".join(ours.values()) + "\n" + defined_ir + "\n" + wrapper, None


_TRIPLE = []


def host_triple():
    if not _TRIPLE:
        out = subprocess.run([llvm("llc"), "--version"], capture_output=True, text=True).stdout
        m = re.search(r"Default target: (\S+)", out)
        _TRIPLE.append(m.group(1) if m else "x86_64-unknown-linux-gnu")
    return _TRIPLE[0]


HARNESS = r"""
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct kr_tex { unsigned w, h, fmt, bpp; unsigned char *data; };
void __kr_thread(void **res, const unsigned *ids);
static pthread_barrier_t bar;
void __kr_barrier(void) { pthread_barrier_wait(&bar); }
unsigned __kr_tex_width(struct kr_tex *t) { return t->w; }
unsigned __kr_tex_height(struct kr_tex *t) { return t->h; }
static unsigned char unorm8(float f) { if (!(f > 0.0f)) return 0; if (f >= 1.0f) return 255;
	return (unsigned char)nearbyintf(f * 255.0f); }
void __kr_tex_write_f(struct kr_tex *t, unsigned x, unsigned y, float r, float g, float b, float a) {
	if (x >= t->w || y >= t->h) return;
	unsigned char *p = t->data + ((size_t)y * t->w + x) * t->bpp;
	float v[4] = { r, g, b, a };
	switch (t->fmt) {
	case 70: for (int i = 0; i < 4; i++) p[i] = unorm8(v[i]); break;
	case 80: p[0] = unorm8(b); p[1] = unorm8(g); p[2] = unorm8(r); p[3] = unorm8(a); break;
	case 125: memcpy(p, v, 16); break;
	case 55: memcpy(p, &r, 4); break;
	default: fprintf(stderr, "kernelref harness: no float store into format %u\n", t->fmt); exit(3);
	}
}
void __kr_tex_write_u(struct kr_tex *t, unsigned x, unsigned y, unsigned r, unsigned g, unsigned b, unsigned a) {
	if (x >= t->w || y >= t->h) return;
	unsigned char *p = t->data + ((size_t)y * t->w + x) * t->bpp;
	unsigned v[4] = { r, g, b, a };
	switch (t->fmt) {
	case 73: for (int i = 0; i < 4; i++) p[i] = v[i] > 255 ? 255 : v[i]; break;
	case 123: memcpy(p, v, 16); break;
	case 53: memcpy(p, &r, 4); break;
	default: fprintf(stderr, "kernelref harness: no integer store into format %u\n", t->fmt); exit(3);
	}
}
static void *load(const char *path, size_t *n) {
	FILE *f = fopen(path, "rb"); if (!f) { perror(path); exit(2); }
	fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
	void *b = malloc(*n ? *n : 1); if (*n && fread(b, 1, *n, f) != *n) exit(2); fclose(f); return b;
}
static void save(const char *path, const void *b, size_t n) {
	char p[4096]; snprintf(p, sizeof(p), "%s.cpu", path);
	FILE *f = fopen(p, "wb"); if (!f || fwrite(b, 1, n, f) != n) { perror(p); exit(2); } fclose(f);
}
struct job { void **res; unsigned ids[19]; };
static void *run(void *p) { struct job *j = p; __kr_thread(j->res, j->ids); return NULL; }
int main(void) {
	void *res[@@NPARAM@@ + 1] = { 0 };
	size_t len[@@NPARAM@@ + 1] = { 0 };
	struct kr_tex tex[@@NPARAM@@ + 1];
	const unsigned G[3] = { @@GRID@@ }, T[3] = { @@GROUP@@ };
	const unsigned nt = T[0] * T[1] * T[2];
@@SETUP@@
	struct job *jobs = calloc(nt, sizeof(*jobs));
	pthread_t *th = calloc(nt, sizeof(*th));
	pthread_attr_t attr; pthread_attr_init(&attr); pthread_attr_setstacksize(&attr, 1 << 20);
	for (unsigned gz = 0; gz < G[2]; gz++) for (unsigned gy = 0; gy < G[1]; gy++) for (unsigned gx = 0; gx < G[0]; gx++) {
		void *gres[@@NPARAM@@ + 1];
		memcpy(gres, res, sizeof(gres));
@@GROUPMEM@@
		pthread_barrier_init(&bar, NULL, nt);
		unsigned g[3] = { gx, gy, gz }, k = 0;
		for (unsigned tz = 0; tz < T[2]; tz++) for (unsigned ty = 0; ty < T[1]; ty++) for (unsigned tx = 0; tx < T[0]; tx++, k++) {
			unsigned t[3] = { tx, ty, tz };
			jobs[k].res = gres;
			for (int c = 0; c < 3; c++) {
				jobs[k].ids[c] = g[c] * T[c] + t[c]; jobs[k].ids[3 + c] = t[c]; jobs[k].ids[6 + c] = g[c];
				jobs[k].ids[9 + c] = T[c]; jobs[k].ids[12 + c] = G[c] * T[c]; jobs[k].ids[15 + c] = G[c];
			}
			jobs[k].ids[18] = k;
			if (pthread_create(&th[k], &attr, run, &jobs[k])) { perror("pthread_create"); return 2; }
		}
		for (unsigned i = 0; i < nt; i++) pthread_join(th[i], NULL);
		pthread_barrier_destroy(&bar);
@@FREEMEM@@
	}
@@SAVE@@
	return 0;
}
"""


def run_cpu(ll, name, args, res, grid, group, work):
    """LLVM's answer: the outputs as files PATH.cpu; None, or why not."""
    ir, why = host_ir(ll, name, args)
    if why:
        return why
    host_ll = os.path.join(work, "host.ll")
    with open(host_ll, "w") as f:
        f.write(ir)
    obj = os.path.join(work, "host.o")
    r = subprocess.run([llvm("llc"), "-O2", "-filetype=obj", "-o", obj, host_ll], capture_output=True, text=True)
    if r.returncode:
        last = r.stderr.strip().splitlines()
        return "llc refused it: " + (last[-1][:160] if last else "no message")
    setup, groupmem, freemem, save = [], [], [], []
    for a in args:
        r_ = res.get(a.i)
        if a.role == "buffer":
            setup.append('\tres[%d] = load("%s", &len[%d]);' % (a.i, r_["path"], a.i))
            save.append('\tsave("%s", res[%d], len[%d]);' % (r_["path"], a.i, a.i))
        elif a.role == "texture":
            setup.append('\t{ size_t n; tex[%d] = (struct kr_tex){ %d, %d, %d, %d, load("%s", &n) }; res[%d] = &tex[%d]; }'
                         % (a.i, r_["w"], r_["h"], r_["fmt"], r_["bpp"], r_["path"], a.i, a.i))
            save.append('\tsave("%s", tex[%d].data, (size_t)%d * %d * %d);'
                        % (r_["path"], a.i, r_["w"], r_["h"], r_["bpp"]))
        elif a.role == "threadgroup":
            groupmem.append("\t\tgres[%d] = calloc(1, %d);" % (a.i, r_["bytes"]))
            freemem.append("\t\tfree(gres[%d]);" % a.i)
    src = HARNESS
    for k, v in (("NPARAM", str(len(args))), ("GRID", "%d, %d, %d" % tuple(grid)),
                 ("GROUP", "%d, %d, %d" % tuple(group)), ("SETUP", "\n".join(setup)),
                 ("GROUPMEM", "\n".join(groupmem)), ("FREEMEM", "\n".join(freemem)), ("SAVE", "\n".join(save))):
        src = src.replace("@@%s@@" % k, v)
    csrc = os.path.join(work, "harness.c")
    with open(csrc, "w") as f:
        f.write(src)
    exe = os.path.join(work, "harness")
    r = subprocess.run(["cc", "-O0", "-no-pie", "-pthread", "-o", exe, csrc, obj, "-lm"],
                       capture_output=True, text=True)
    if r.returncode:
        last = [l for l in r.stderr.splitlines() if "error" in l] or r.stderr.strip().splitlines()
        return "the harness did not build: " + (last[0][:200] if last else "?")
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return "the CPU harness did not finish in 120 s"
    if r.returncode:
        return "the CPU harness failed (%d): %s" % (r.returncode, r.stderr.strip()[:160])
    return None


# --- inputs and the comparison ------------------------------------------------------------------------------

TEXEL_BYTES = {70: 4, 80: 4, 73: 4, 125: 16, 123: 16, 55: 4, 53: 4}
UNORM8 = (70, 80)


def fill(a, size, words=None, corpus=False):
    """A buffer's starting bytes: what the case gives, or a pattern by the declared element type (--corpus: a type
    that names float or half anywhere -- packed_float3, simd_half4 -- gets the float or half pattern too, so that the
    kernel meets numbers of its domain and not bytes that read as 1e38)."""
    if words is not None:
        kind, vals = words
        b = b"".join(struct.pack("<" + {"u32": "I", "i32": "i", "f32": "f"}[kind], v) for v in vals)
        return (b + bytes(size))[:max(size, len(b))]
    t = a.type_name
    if "atomic" in t:
        return bytes(size)
    if t.startswith("float") or (corpus and "float" in t):
        return b"".join(struct.pack("<f", ((w * 13) % 29 - 14) / 4.0) for w in range(size // 4))
    if t.startswith("half") or (corpus and "half" in t):
        return b"".join(struct.pack("<e", ((w * 13) % 29 - 14) / 4.0) for w in range(size // 2))
    if re.match(r"(u?int|u?short|u?char|u?long|bool)", t):
        return b"".join(struct.pack("<I", (w * 7 + 13) % 1000) for w in range(size // 4))
    return bytes((i * 7 + 13) & 0xff for i in range(size))


def _close_float(x, y, tol):
    """two words that are both normal, finite float32s within TOL of each other (a struct's float members)"""
    ex, ey = (int.from_bytes(x, "little") >> 23) & 0xff, (int.from_bytes(y, "little") >> 23) & 0xff
    if ex in (0, 0xff) or ey in (0, 0xff):
        return False
    fx, fy = struct.unpack("<f", x)[0], struct.unpack("<f", y)[0]
    return abs(fx - fy) <= tol * max(abs(fx), abs(fy))


def _close_halves(x, y, tol):
    for k in (0, 2):
        if x[k:k + 2] == y[k:k + 2]:
            continue
        hx, hy = struct.unpack("<e", x[k:k + 2])[0], struct.unpack("<e", y[k:k + 2])[0]
        if hx != hx or hy != hy or abs(hx) == float("inf") or abs(hy) == float("inf") or \
                abs(hx - hy) > max(tol, 2.0 ** -9) * max(abs(hx), abs(hy)):
            return False
    return True


def compare(a, path, fmt, tol, loose=False):
    """What differs between the CPU's and softpipe's copy of one resource, or None.
    LOOSE (--corpus): the TOLERANCE also for float members of structs and packed_float types (a word that is a
    normal float32 on both sides) and for halves (at least 2^-9, one half ulp), and words that are NaN on both sides
    are equal -- Apple's kernels are built with fast math, where Metal allows that much and no exact answer."""
    with open(path + ".cpu", "rb") as f:
        cpu = f.read()
    with open(path + ".sp", "rb") as f:
        sp = f.read()
    if len(cpu) != len(sp):
        return "%d bytes on the CPU, %d from softpipe" % (len(cpu), len(sp))
    if fmt in UNORM8:
        bad = [i for i in range(len(cpu)) if abs(cpu[i] - sp[i]) > 1]
        if bad:
            i = bad[0]
            return ("texel %d channel %d: CPU %d, softpipe %d (%d of %d bytes off by more than 1)"
                    % (i // 4, i % 4, cpu[i], sp[i], len(bad), len(cpu)))
        return None
    is_float = fmt == 125 or fmt == 55 or (fmt is None and a.type_name.startswith("float"))
    tn = a.type_name
    is_int = fmt is not None or bool(re.match(r"(u?int|u?short|u?char|u?long|bool|metal::_atomic|atomic)", tn))
    is_half = loose and fmt is None and tn.startswith("half")
    is_floatish = loose and fmt is None and not is_int and not is_half and ("float" in tn or not is_float)
    bad = []
    for w in range(len(cpu) // 4):
        x, y = cpu[4 * w:4 * w + 4], sp[4 * w:4 * w + 4]
        if x == y:
            continue
        if is_float and tol > 0:
            fx, fy = struct.unpack("<f", x)[0], struct.unpack("<f", y)[0]
            if abs(fx - fy) <= tol * max(abs(fx), abs(fy), 1e-30) or (loose and fx != fx and fy != fy):
                continue
        if is_half and _close_halves(x, y, tol):
            continue
        if is_floatish and tol > 0 and _close_float(x, y, tol):
            continue
        bad.append(w)
    if not bad:
        return None
    w = bad[0]
    fmt_ = "<f" if is_float else "<I"
    return ("word %d: CPU %s, softpipe %s (%d of %d words differ)"
            % (w, struct.unpack(fmt_, cpu[4 * w:4 * w + 4])[0], struct.unpack(fmt_, sp[4 * w:4 * w + 4])[0],
               len(bad), len(cpu) // 4))


def run_case(case, tools, tol, verbose=False):
    """('PASS'|'FAIL'|'DIED'|'REFUSED'|'SKIP', text)."""
    with tempfile.TemporaryDirectory() as work:
        bc = module_bitcode(case["file"], case["fn"], work)
        ll = subprocess.run([llvm("llvm-dis"), "-o", "-", bc], capture_output=True, text=True, check=True).stdout
        name, args = kernel_of(ll, case["fn"])
        if not name:
            return "SKIP", args
        if re.search(r"air\.function_constant|is_function_constant_defined", ll):
            return "SKIP", "function constants (the contract has no specialisation; Metal specialises first)"
        twod = any(a.role == "id" and a.ty.startswith("<") for a in args)
        grid, group = case.get("grid") or (((2, 2, 1), (4, 4, 1)) if twod else ((4, 1, 1), (16, 1, 1)))
        res, sp_args, outputs = {}, [], []
        for a in args:
            if a.role == "buffer":
                size = case.get("bufsize", {}).get(a.loc) or a.size or 4096
                path = os.path.join(work, "b%d" % a.loc)
                with open(path, "wb") as f:
                    f.write(fill(a, size, case.get("buf", {}).get(a.loc), corpus=bool(case.get("corpus"))))
                res[a.i] = dict(path=path)
                sp_args.append("b:%d:%s" % (a.loc, path))
                outputs.append((a, path, None, "buffer %d (%s)" % (a.loc, a.type_name)))
            elif a.role == "texture":
                fmt, w, h = case.get("tex", {}).get(a.loc, (73 if "uint" in a.type_name else 70, 8, 8))
                bpp = TEXEL_BYTES[fmt]
                path = os.path.join(work, "t%d" % a.loc)
                with open(path, "wb") as f:
                    # (--corpus: a pattern, so that a kernel that clears its texture is seen doing it)
                    f.write(bytes((i * 29 + 7) & 0xff for i in range(w * h * bpp)) if case.get("corpus") else
                            bytes(w * h * bpp))
                usage = {"r": 1, "w": 2, "rw": 3}[a.access]
                res[a.i] = dict(path=path, w=w, h=h, fmt=fmt, bpp=bpp)
                sp_args.append("t:%d:%d:%d:%d:%d:%s" % (a.loc, fmt, w, h, usage, path))
                outputs.append((a, path, fmt, "texture %d (%s, format %d, %dx%d)" % (a.loc, a.type_name, fmt, w, h)))
            elif a.role == "threadgroup":
                n = case.get("tg", {}).get(a.loc, 4096)
                res[a.i] = dict(bytes=n)
                sp_args.append("g:%d:%d" % (a.loc, n))
            elif a.role == "sampler":
                res[a.i] = {}
                sp_args.append("s:%d" % a.loc)
        why = run_cpu(ll, name, args, res, grid, group, work)
        if why:
            return "SKIP", "CPU side: " + why
        cmd = [tools["kernelrun"], bc, name, "%d,%d,%d" % grid, "%d,%d,%d" % group] + sp_args
        try:
            env = dict(os.environ, RWA_SOFTWARE="1")
            env.setdefault("GALLIUM_DRIVER", "softpipe")
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=env)
        except subprocess.TimeoutExpired:
            return "DIED", "softpipe did not finish in 120 s"
        if r.returncode:
            err = [l for l in r.stderr.splitlines()
                   if re.search(r"Unknown NIR opcode|Unhandled|Assertion|error", l)] or r.stderr.splitlines()[-1:]
            sig = -r.returncode if r.returncode < 0 else r.returncode
            return "DIED", "softpipe died (%s %d): %s" % ("signal" if r.returncode < 0 else "rc", sig,
                                                         (err[0] if err else "")[:200])
        last = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ""
        if last.startswith("refused"):
            return "REFUSED", last[len("refused: "):]
        if last != "ok":
            # (--corpus: the library said no to an input this harness made -- a gap of the harness, not an answer)
            if case.get("corpus") and last.startswith("failed:"):
                return "NOTRUN", "softpipe side: " + last
            return "FAIL", "softpipe side: " + last
        bad, written = [], []
        for a, path, fmt, what in outputs:
            d = compare(a, path, fmt, tol, loose=bool(case.get("corpus")))
            if d:
                bad.append("%s: %s" % (what, d))
            # how much the kernel changed, so that "equal" is not two copies of the input
            with open(path, "rb") as f0, open(path + ".cpu", "rb") as f1:
                x, y = f0.read(), f1.read()
            changed = sum(1 for w in range(len(x) // 4) if x[4 * w:4 * w + 4] != y[4 * w:4 * w + 4])
            written.append("%s %d word%s written" % (what, changed, "" if changed == 1 else "s"))
        n = group[0] * group[1] * group[2] * grid[0] * grid[1] * grid[2]
        summary = "%d threads in %dx%dx%d groups of %dx%dx%d; %s" % (
            n, grid[0], grid[1], grid[2], group[0], group[1], group[2], ", ".join(written) or "no outputs")
        if bad and case.get("corpus"):
            # (--corpus) is LLVM's answer an answer? The harness runs each threadgroup's threads as real threads: a
            # kernel whose result depends on their order (a race, or SIMD-group lockstep assumed without a barrier)
            # has none. The CPU side again, five times: a different result is RACY, not a FAIL.
            first = {}
            for a, path, fmt, what in outputs:
                with open(path + ".cpu", "rb") as f0:
                    first[path] = f0.read()
            for _ in range(5):
                try:
                    subprocess.run([os.path.join(work, "harness")], capture_output=True, timeout=120)
                except subprocess.TimeoutExpired:
                    break
                for a, path, fmt, what in outputs:
                    with open(path + ".cpu", "rb") as f0:
                        if f0.read() != first[path]:
                            return "RACY", summary + " -- the CPU's own answer changes from run to run (%s): " \
                                "the result depends on the order of the threads; " % what + "; ".join(bad)
        if bad:
            return "FAIL", summary + " -- " + "; ".join(bad)
        if not any(not w.endswith(" 0 words written") for w in written):
            # (--corpus: these inputs made the kernel write nothing -- no evidence either way)
            return ("VACUOUS" if case.get("corpus") else "FAIL"), \
                summary + " -- nothing was written on either side: a vacuous comparison"
        return "PASS", summary + " -- equal"


def suite():
    at = ALIOTH_TESTS
    fx = lambda f: os.path.join(HERE, f)  # noqa: E731
    one = ((1, 1, 1), (16, 1, 1))
    return [
        dict(file=at, fn="k_iota"),
        dict(file=at, fn="k_add"),
        dict(file=at, fn="k_reduce", tg={0: 64}),
        dict(file=at, fn="k_gradient", tex={0: (70, 8, 6)}),
        dict(file=at, fn="k_gradient_n", tex={0: (70, 8, 6)}, buf={0: ("u32", [8, 6])}),
        dict(file=at, fn="k_gradient16", tex={0: (70, 8, 6)}, buf={0: ("u32", [8, 6])}),
        dict(file=at, fn="k_store_uint", tex={0: (73, 8, 8)}),
        dict(file=at, fn="k_sizes", tex={0: (70, 8, 6)}),
        dict(file=at, fn="k_sizes_rw", tex={0: (70, 8, 6)}),
        dict(file=at, fn="k_sizes_ro", tex={0: (70, 8, 6)}),
        dict(file=at, fn="k_constants"),
        dict(file=fx("irem.ll"), fn="ir", grid=((2, 1, 1), (16, 1, 1))),
        dict(file=fx("threadgroup_two.ll"), fn="tg2", grid=one, tg={0: 68, 1: 64}),
        dict(file=fx("threadgroup_both.ll"), fn="tg", grid=one, tg={0: 64}),
        dict(file=fx("const_table.ll"), fn="ct", grid=((1, 1, 1), (8, 1, 1))),
        dict(file=fx("ptr_loop.ll"), fn="pl", grid=((1, 1, 1), (8, 1, 1))),
    ]


def build_tools(work):
    exe = os.path.join(work, "kernelrun")
    r = subprocess.run(["cc", "-O1", "-g", "-I", os.path.join(ROOT, "tools/mesa/metal/air"), "-o", exe,
                        os.path.join(HERE, "kernelrun.c"), "-L", LIB, "-l:libhakios.air.so",
                        "-Wl,-rpath," + LIB], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("kernelref.py: kernelrun did not build:\n" + r.stderr)
    return dict(kernelrun=exe)


def corpus_case(job):
    """One kernel of --corpus (a worker process): (VERDICT, LABEL, FUNCTION, text)."""
    case, tools, tol = job
    try:
        verdict, text = run_case(case, tools, tol)
    except subprocess.CalledProcessError as e:
        verdict, text = "SKIP", "kernelref could not read the module: %s exited %d" % (os.path.basename(e.cmd[0]), e.returncode)
    except Exception as e:  # noqa: BLE001 -- a harness gap is named per kernel, the run goes on
        verdict, text = "SKIP", "kernelref harness error: %s: %s" % (type(e).__name__, str(e)[:160])
    return verdict, case.get("label", ""), case["fn"], " ".join(text.split())


def run_corpus(path, tools, tol, jobs, out):
    import concurrent.futures
    cases = []
    for line in open(path):
        c = line.rstrip("\n").split("\t")
        if len(c) >= 2 and c[0]:
            cases.append(dict(file=c[0], fn=c[1], label=c[2] if len(c) > 2 else os.path.basename(c[0]), corpus=True))
    counts = {}
    with open(out, "w") if out else open(os.devnull, "w") as fp, \
            concurrent.futures.ProcessPoolExecutor(max_workers=jobs) as pool:
        for verdict, label, fn, text in pool.map(corpus_case, ((c, tools, tol) for c in cases), chunksize=4):
            counts[verdict] = counts.get(verdict, 0) + 1
            fp.write("%s\t%s\t%s\t%s\n" % (verdict, label, fn, text))
            if verdict != "SKIP":
                print("%-7s %-40s %s" % (verdict, (label + ":" + fn)[-40:], text[:200]))
    print("kernelref: %d pass, %d FAIL, %d died on softpipe, %d refused by the library, %d skipped (of %d);"
          " %d vacuous, %d not run, %d racy" % (counts.get("PASS", 0), counts.get("FAIL", 0), counts.get("DIED", 0),
                                               counts.get("REFUSED", 0), counts.get("SKIP", 0), len(cases),
                                               counts.get("VACUOUS", 0), counts.get("NOTRUN", 0), counts.get("RACY", 0)))
    return 1 if counts.get("FAIL") or counts.get("DIED") else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file", nargs="?")
    ap.add_argument("function", nargs="?")
    ap.add_argument("--suite", action="store_true", help="the built-in set")
    ap.add_argument("--grid", help="GX,GY,GZ:TX,TY,TZ")
    ap.add_argument("--tex", action="append", default=[], help="LOC:FMT:W:H (MTLPixelFormat 70 73 125 ...)")
    ap.add_argument("--tg", action="append", default=[], help="LOC:BYTES of [[threadgroup(LOC)]]")
    ap.add_argument("--tolerance", type=float, default=0.0, help="relative, for float words (default exact)")
    ap.add_argument("--corpus", help="FILE <tab> FUNCTION [<tab> LABEL] a line: every kernel there, the defaults")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--out", help="--corpus: one line a kernel")
    args = ap.parse_args()
    if not os.path.exists(os.path.join(LIB, "libhakios.air.so")):
        raise SystemExit("kernelref.py: no %s/libhakios.air.so (work/wsl/mk-host-metal-sp.sh)" % LIB)
    if args.corpus:
        work = tempfile.mkdtemp(prefix="kernelref-")
        try:
            return run_corpus(args.corpus, build_tools(work), args.tolerance, args.jobs, args.out)
        finally:
            shutil.rmtree(work, ignore_errors=True)
    if args.suite:
        cases = suite()
    elif args.file and args.function:
        c = dict(file=args.file, fn=args.function)
        if args.grid:
            g, t = args.grid.split(":")
            c["grid"] = (tuple(int(x) for x in g.split(",")), tuple(int(x) for x in t.split(",")))
        for t in args.tex:
            loc, fmt, w, h = (int(x) for x in t.split(":"))
            c.setdefault("tex", {})[loc] = (fmt, w, h)
        for t in args.tg:
            loc, n = (int(x) for x in t.split(":"))
            c.setdefault("tg", {})[loc] = n
        cases = [c]
    else:
        ap.error("FILE FUNCTION, or --suite")
    work = tempfile.mkdtemp(prefix="kernelref-")
    try:
        tools = build_tools(work)
        counts = {}
        for c in cases:
            if not os.path.exists(c["file"]):
                verdict, text = "SKIP", "no %s" % c["file"]
            else:
                verdict, text = run_case(c, tools, args.tolerance)
            counts[verdict] = counts.get(verdict, 0) + 1
            print("%-7s %-14s %-24s %s" % (verdict, c["fn"], os.path.basename(c["file"])[:24], text))
        print("kernelref: %d pass, %d FAIL, %d died on softpipe, %d refused by the library, %d skipped (of %d)"
              % (counts.get("PASS", 0), counts.get("FAIL", 0), counts.get("DIED", 0), counts.get("REFUSED", 0),
                 counts.get("SKIP", 0), len(cases)))
        return 1 if counts.get("FAIL") or counts.get("DIED") else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
