#!/usr/bin/env python3
"""kernelchecks: the kernels kernelref.py checks by their own math (12-09, W9) -- where one fixed answer of bits is not
the test: a kernel written for one thread that kernelref's 4 x 16 threads raced (the answer changed from run to run),
or a fast-math kernel that the corpus default's patterned bytes drove out of its domain (an index past its buffer, a
bound that makes 0/0). Here each gets realistic inputs, the dispatch it is written for, and a check of what its math
says, on softpipe's answer and on the CPU's alike (LLVM's answer failing a property means the property is wrong).

An entry, keyed by (library below the corpus directory, function) as known-failures.tsv keys them, makes the RUNS of
the kernel from a seeded random.Random (the same inputs on every run of the check); a run is a dict:
  what    a few words for the report
  grid    ((GX, GY, GZ), (TX, TY, TZ))
  buf     {location: bytes}: every buffer the kernel takes -- random within the range each member's meaning implies,
          never patterned bytes (an output-only buffer starts as 0xFF bytes, so that a word not written is seen)
  tex     {location: (format, w, h)}
  kinds   {location: 'f32' | 'u32' | 'i32'}: how an output's words compare (default: by the argument's type name)
  tol     CPU against softpipe for f32 words: dict(ulps=64, abs=0.0) -- fast math: the same class (NaN, +inf, -inf, a
          number) on both sides, and numbers within ULPS units in the last place of the larger or within ABS; a
          denormal counts as zero (Apple's kernels are built with air.compile.denorms_disable)
  same    {location: f(cpu bytes, softpipe bytes) -> problem or None}: an output compared its own way
  props   f(inputs, outputs) -> [problem]: {location: bytes} both
  corpus  True instead of the above: the kernel exactly as --corpus runs it without this table (patterned inputs, 4
          groups of 16 threads), whose answer -- the CPU's varies from run to run there -- must be one of the CPU's
          answers under kernelref's thread schedules, or lie word by word in the range they span
"""
import math
import struct

CORPUS_GRID = ((4, 1, 1), (16, 1, 1))
ONE = ((1, 1, 1), (1, 1, 1))
CHECKS = {}


def entry(lib, fn):
    def reg(f):
        CHECKS[(lib, fn)] = f
        return f
    return reg


# --- words ---------------------------------------------------------------------------------------------------------

def f32(x):
    """X rounded to a float32"""
    return struct.unpack("<f", struct.pack("<f", x))[0]


def pack(fmt, vals):
    return struct.pack("<%d%s" % (len(vals), fmt), *vals)


def words(fmt, b):
    n = len(b) // struct.calcsize(fmt)
    return list(struct.unpack("<%d%s" % (n, fmt), b[:n * struct.calcsize(fmt)]))


def blank(nbytes):
    """an output-only buffer: 0xFF bytes, so that a word left unwritten shows"""
    return b"\xff" * nbytes


def close(x, ref, rel, absol=0.0):
    """X (an answer's float) is REF (float64) within REL of it, or ABS"""
    return x == x and abs(x - ref) <= rel * abs(ref) + absol


def matvec(m, v):
    return [sum(m[i][j] * v[j] for j in range(len(v))) for i in range(len(m))]


def matmul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(len(b))) for j in range(len(b[0]))] for i in range(len(a))]


def transpose(a):
    return [list(r) for r in zip(*a)]


def norm_inf(m):
    return max(sum(abs(x) for x in row) for row in m)


def off_identity(m):
    """max |M - I|"""
    return max(abs(m[i][j] - (1.0 if i == j else 0.0)) for i in range(len(m)) for j in range(len(m)))


def inverse(m):
    """M^-1 in float64 (Gauss-Jordan with partial pivoting)"""
    n = len(m)
    a = [list(map(float, m[i])) + [1.0 if i == j else 0.0 for j in range(n)] for i in range(n)]
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(a[r][c]))
        a[c], a[p] = a[p], a[c]
        d = a[c][c]
        a[c] = [x / d for x in a[c]]
        for r in range(n):
            if r != c and a[r][c]:
                f = a[r][c]
                a[r] = [x - f * y for x, y in zip(a[r], a[c])]
    return [row[n:] for row in a]


def spd(rng, n, rows, ridge):
    """a symmetric positive definite N x N matrix as least squares make it: J^T J / ROWS + RIDGE I, J random"""
    j = [[rng.gauss(0.0, 1.0) for _ in range(n)] for _ in range(rows)]
    return [[f32(sum(j[k][a] * j[k][b] for k in range(rows)) / rows + (ridge if a == b else 0.0)) for b in range(n)]
            for a in range(n)]


# --- MPSImage: compute_keypoint_row_cdf ----------------------------------------------------------------------------

MPSIMAGE = "rootfs/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSImage.framework/default.metallib"


@entry(MPSIMAGE, "compute_keypoint_row_cdf")
def keypoint_row_cdf(rng):
    """Per threadgroup (a region of the image) the rows' keypoint counts, row_counters[group * height + row], summed in
    place into their running sum, stopping at the row where the sum reaches the region's numKeyPoints (that row gets
    numKeyPoints); height_counters[group] = the rows done, region_keypoint_counters[group] = the sum reached. Its only
    position input is the group's (lid is marked unused): every thread of a group does the whole region, so the
    dispatch with one answer is one thread per group -- with 16, the 16 sum the same rows in place over each other."""
    G, W, H = 6, 8, 16
    info, rect, rows = [], [], []
    for g in range(G):
        counts = [rng.randint(0, 40) if rng.random() > 0.2 else 0 for _ in range(H)]
        sy = [H, rng.randint(4, H - 1), 0, H, H, rng.randint(1, H)][g]
        total = sum(counts[:sy])
        num = [65535,                                   # never reached: every row summed
               max(1, total // 3),                      # reached early
               rng.randint(1, 100),                     # no rows at all
               max(1, total),                           # reached at the last row (or by an earlier zero-sum tail)
               1,                                       # reached at the first row with a keypoint
               rng.randint(1, max(1, total + 20))][g]   # anywhere, or not at all
        info.append((num, rng.randint(1, 255)))
        rect.append((rng.randint(0, 64), rng.randint(0, 64), rng.randint(1, W), sy))
        rows += counts
    buf = {0: b"".join(struct.pack("<HH", *i) for i in info),
           1: b"".join(struct.pack("<4H", *r) for r in rect),
           2: pack("I", rows + [0xFFFFFFFF] * 8),
           3: blank(4 * (G + 2)),
           4: blank(4 * (G + 2))}

    def props(inp, out):
        bad = []
        r_in, r_out = words("I", inp[2]), words("I", out[2])
        hc, rc = words("I", out[3]), words("I", out[4])
        for g in range(G):
            num, sy = info[g][0], rect[g][3]
            a, b = r_in[g * H:(g + 1) * H], r_out[g * H:(g + 1) * H]
            n, tot = hc[g], rc[g]
            cdf, s, n_exp = [], 0, sy
            for i in range(sy):
                s += a[i]
                cdf.append(min(s, num))
                if s >= num:
                    n_exp = i + 1
                    break
            tot_exp = cdf[-1] if cdf else 0
            if n != n_exp or tot != tot_exp:
                bad.append("group %d: %d rows to a total of %d, where the counts give %d rows to %d (numKeyPoints %d, "
                           "%d rows)" % (g, n, tot, n_exp, tot_exp, num, sy))
                continue
            if any(b[i] > b[i + 1] for i in range(n - 1)):
                bad.append("group %d: the CDF falls: %s" % (g, b[:n]))
            if n and b[n - 1] != tot:
                bad.append("group %d: the CDF ends at %d, the total is %d" % (g, b[n - 1], tot))
            if b[:n] != cdf:
                bad.append("group %d: the CDF %s is not the running sum %s of %s" % (g, b[:n], cdf, a[:n]))
            if b[n:] != a[n:]:
                bad.append("group %d: rows past the %d done changed" % (g, n))
        if r_out[G * H:] != r_in[G * H:] or hc[G:] != [0xFFFFFFFF] * 2 or rc[G:] != [0xFFFFFFFF] * 2:
            bad.append("words past the last group's were written")
        return bad

    return [dict(what="6 regions, one thread each", grid=((G, 1, 1), (1, 1, 1)), buf=buf, tex={0: (70, W, H)},
                 props=props),
            dict(what="the corpus default", corpus=True)]


# --- CMImaging: rwppSolveCholesky3x3 -------------------------------------------------------------------------------

CMIMAGING = "rootfs/System/Library/PrivateFrameworks/CMImaging.framework/default.metallib"


def solve_props(n):
    """the run's props for a kernel that solves A x = b in place (A row-major at buffer 0, b at buffer 1 and x
    returned there, status at buffer 2)"""
    def props(inp, out):
        a = words("f", inp[0])[:n * n]
        A = [a[i * n:(i + 1) * n] for i in range(n)]
        b, x, st = words("f", inp[1])[:n], words("f", out[1])[:n], words("i", out[2])[0]
        if st != 0:
            return ["status %d for a positive definite matrix" % st]
        if any(v != v or abs(v) == float("inf") for v in x):
            return ["x = %s" % x]
        res = max(abs(r - bi) for r, bi in zip(matvec(A, x), b))
        scale = norm_inf(A) * max(abs(v) for v in x) + max(abs(v) for v in b)
        if not res <= 1e-5 * scale:
            return ["|A x - b| = %.3g, more than 1e-5 of |A| |x| + |b| = %.3g (x = %s)" % (res, scale, x)]
        return []
    return props


@entry(CMIMAGING, "rwppSolveCholesky3x3")
def solve_cholesky3x3(rng):
    """A x = b for a symmetric 3 x 3 A by L D L^T (the lower triangle; |D_i| <= 1e-8 -> status -1, b left as it was),
    x written over b. No thread position at all: a one-thread kernel -- 64 threads solve over each other's b."""
    A = spd(rng, 3, 8, 0.25)
    b = [f32(rng.uniform(-1.0, 1.0)) for _ in range(3)]

    def singular(inp, out):
        st = words("i", out[2])[0]
        if st != -1:
            return ["status %d for a zero matrix, not -1" % st]
        if out[1][:12] != inp[1][:12]:
            return ["b changed (%s) though the matrix is singular" % words("f", out[1])[:3]]
        return []
    return [dict(what="a positive definite system", grid=ONE,
                 buf={0: pack("f", sum(A, [])), 1: pack("f", b), 2: blank(4)}, props=solve_props(3)),
            dict(what="a singular one", grid=ONE,      # (status starts at 0: the -1 written is seen)
                 buf={0: pack("f", [0.0] * 9), 1: pack("f", b), 2: pack("i", [0])}, props=singular),
            dict(what="the corpus default", corpus=True)]


# --- ACTFramework: icp_resample_transform, icp_solve ----------------------------------------------------------------

ACT = "rootfs/System/Library/PrivateFrameworks/ACTFramework.framework/default.metallib"


def icp_uniforms(rng, reg=0.0):
    """ICPGPUUniforms (96 bytes): w_in, h_in, w_out, h_out, w_tg, h_tg; float3x3 homog at 32 (three float3 columns,
    16 bytes each); regularizer_term at 80"""
    w_in = rng.randint(160, 4032)
    h_in = w_in * 3 // 4
    f = rng.choice([0.5, 2.0, rng.uniform(0.25, 4.0)])
    w_out, h_out = max(1, int(w_in * f)), max(1, int(h_in * f))
    u = struct.pack("<6I", w_in, h_in, w_out, h_out, 16, 16) + bytes(8)
    for c in range(3):
        u += struct.pack("<3f", *[1.0 if r == c else 0.0 for r in range(3)]) + bytes(4)
    u += struct.pack("<f", reg) + bytes(12)
    assert len(u) == 96
    return u, (w_in, h_in, w_out, h_out)


def homography_params(rng):
    """the 8 parameters of a small homography: H = [[1 + p0, p1, p2], [p3, 1 + p4, p5], [p6, p7, 1]]"""
    return [f32(v) for v in (rng.uniform(-0.05, 0.05), rng.uniform(-0.05, 0.05), rng.uniform(-8, 8),
                             rng.uniform(-0.05, 0.05), rng.uniform(-0.05, 0.05), rng.uniform(-8, 8),
                             rng.uniform(-1e-4, 1e-4), rng.uniform(-1e-4, 1e-4))]


@entry(ACT, "icp_resample_transform")
def icp_resample_transform(rng):
    """The homography p moved from one image size to another, in place: the translations p[2], p[5] times the width
    and height ratios, the perspective terms p[6], p[7] divided by them. No thread position: a one-thread kernel --
    64 threads multiply the same words over each other (CPU 3.5e27 against softpipe's 1.8e7 was that, not fast math)."""
    u, (w_in, h_in, w_out, h_out) = icp_uniforms(rng)
    p = homography_params(rng)
    sx, sy = w_out / w_in, h_out / h_in

    def props(inp, out):
        a, b = words("f", inp[0]), words("f", out[0])
        bad = ["p[%d] changed: %r -> %r" % (k, a[k], b[k]) for k in (0, 1, 3, 4) if a[k] != b[k]]
        for k, ref in ((2, a[2] * sx), (5, a[5] * sy), (6, a[6] / sx), (7, a[7] / sy)):
            if not close(b[k], ref, 1e-5):
                bad.append("p[%d] = %r, the size ratio gives %r" % (k, b[k], ref))
        if out[0][32:] != inp[0][32:]:
            bad.append("words past p[7] written")
        return bad
    return [dict(what="%dx%d to %dx%d" % (w_in, h_in, w_out, h_out), grid=ONE,
                 buf={0: pack("f", p + [0.0] * 8), 1: u}, props=props),
            dict(what="the corpus default", corpus=True)]


# where icp_solve's _reconstruct_symmetric_matrix takes each word of the 8 x 8 matrix from (row-major; the matrix is
# built at word 100 of reduc_buf, its right-hand side b at 164 from words 40-47): rows 0 and 1 whole, then the upper
# triangle of the rest packed as below; the solve reads the lower triangle, the mirror of it
ICP_UPPER = {(2, c): 16 + c for c in range(2, 8)}
ICP_UPPER.update({(3, 3): 17, (4, 4): 28, (4, 5): 29, (4, 6): 30, (4, 7): 31, (5, 5): 33, (5, 6): 34, (5, 7): 35,
                  (6, 6): 38, (6, 7): 39, (7, 7): 37})
ICP_UPPER.update({(3, c): 20 + c for c in range(4, 8)})


def icp_pack(A, b):
    """reduc_buf's first 48 words for the symmetric A (8 x 8) and b"""
    w = [0.0] * 48
    for c in range(8):
        w[c], w[8 + c] = A[0][c], A[1][c]
    for (r, c), k in ICP_UPPER.items():
        w[k] = A[r][c]
    w[40:48] = b
    return w


def icp_matrix(w):
    """the symmetric matrix the solve reads from reduc_buf's words W: its lower triangle, which is row 1's word 8 for
    (1, 0) and the mirror of the packed upper triangle for rows 2-7"""
    up = {(0, c): w[c] for c in range(8)}
    up.update({(1, c): w[8 + c] for c in range(1, 8)})
    up.update({rc: w[k] for rc, k in ICP_UPPER.items()})
    up[(0, 1)] = w[8]
    return [[up[(min(r, c), max(r, c))] for c in range(8)] for r in range(8)]


def homography(p):
    return [[1.0 + p[0], p[1], p[2]], [p[3], 1.0 + p[4], p[5]], [p[6], p[7], 1.0]]


def icp_compose(p, x):
    """the parameters of H(p) H(x)^-1 scaled to H[2][2] = 1 (icp_solve's update of p by the step x)"""
    h = matmul(homography(p), inverse(homography(x)))
    return [h[0][0] / h[2][2] - 1.0, h[0][1] / h[2][2], h[0][2] / h[2][2], h[1][0] / h[2][2], h[1][1] / h[2][2] - 1.0,
            h[1][2] / h[2][2], h[2][0] / h[2][2], h[2][1] / h[2][2]]


@entry(ACT, "icp_solve")
def icp_solve(rng):
    """One Gauss-Newton step of ACT's ICP: the 8 x 8 normal matrix rebuilt from reduc_buf's packed sums (+ the
    regularizer on its diagonal), its Cholesky factor L, L^-1 (beside it, words 500 + 16 i + 8 + j) and A^-1 = L^-T L^-1
    (words 500 + 16 i + j), the step x = A^-1 b (words 100-107), |x|^2 into loss[scale * 6 + warp], p updated to
    H(p) H(x)^-1 and p_extra = p with the translations halved and the perspective terms doubled when
    flowUpperMostScale is 1. No thread position: a one-thread kernel -- 64 threads rebuild and factor in place over
    each other."""
    A = spd(rng, 8, 64, 0.0)
    xt = [rng.uniform(-0.02, 0.02) for _ in range(8)]
    reg = 1e-3
    b = [f32(v) for v in matvec([[A[i][j] + (reg if i == j else 0.0) for j in range(8)] for i in range(8)], xt)]
    red = icp_pack(A, b) + [0.0] * (1024 - 48)
    u, _ = icp_uniforms(rng, reg)
    p = homography_params(rng)
    scale, warp = 2, 3

    def props(inp, out):
        bad = []
        w_in, w = words("f", inp[0]), words("f", out[0])
        S = icp_matrix(w_in)
        regf = struct.unpack("<f", inp[4][80:84])[0]
        S = [[S[i][j] + (regf if i == j else 0.0) for j in range(8)] for i in range(8)]
        bb = w_in[40:48]
        x = w[100:108]
        if any(v != v or abs(v) == float("inf") for v in x):
            return ["x = %s" % x]
        res = max(abs(r - bi) for r, bi in zip(matvec(S, x), bb))
        sc = norm_inf(S) * max(abs(v) for v in x) + max(abs(v) for v in bb)
        if not res <= 1e-4 * sc:
            bad.append("|A x - b| = %.3g, more than 1e-4 of |A| |x| + |b| = %.3g" % (res, sc))
        ainv = [w[500 + 16 * i:500 + 16 * i + 8] for i in range(8)]
        e = off_identity(matmul(ainv, S))
        if not e <= 1e-4 * norm_inf(S) * norm_inf(ainv):
            bad.append("A^-1 A is %.3g off I" % e)
        linv = [w[508 + 16 * i:508 + 16 * i + 8] for i in range(8)]
        if any(linv[i][j] != 0.0 for i in range(8) for j in range(i + 1, 8)):
            bad.append("L^-1 is not lower triangular")
        e = off_identity(matmul(matmul(linv, S), transpose(linv)))
        if not e <= 1e-4 * norm_inf(S) * norm_inf(linv) ** 2:
            bad.append("L^-1 A L^-T is %.3g off I" % e)
        loss = words("f", out[3])[scale * 6 + warp]
        if not close(loss, sum(v * v for v in x), 1e-5):
            bad.append("loss %r, |x|^2 = %r" % (loss, sum(v * v for v in x)))
        p0, p1, pe = words("f", inp[1])[:8], words("f", out[1])[:8], words("f", out[2])[:8]
        ref = icp_compose(p0, x)
        if not all(close(v, r, 1e-4, 1e-6) for v, r in zip(p1, ref)):
            bad.append("p = %s, H(p) H(x)^-1 gives %s" % (p1, ref))
        s = 0.5 if words("i", inp[5])[0] == 1 else 1.0
        for k, ref in enumerate((p1[0], p1[1], p1[2] * s, p1[3], p1[4], p1[5] * s, p1[6] / s, p1[7] / s)):
            if not close(pe[k], ref, 1e-6):
                bad.append("p_extra[%d] = %r, p's gives %r" % (k, pe[k], ref))
        # the matrix rebuilt at word 100 (+ the regularizer on its diagonal): row 0 is x by now, and (1, 1) the sum
        # of x's squares (the loss, accumulated there)
        for r in range(1, 8):
            for c in range(8):
                v = w[100 + 8 * r + c]
                ref = sum(t * t for t in x) if (r, c) == (1, 1) else S[r][c]
                if not close(v, ref, 1e-5 if (r, c) == (1, 1) else 2.4e-7):
                    bad.append("the rebuilt matrix's (%d, %d) is %r, the packed sums give %r" % (r, c, v, ref))
        if w[:48] != w_in[:48]:
            bad.append("the packed sums changed")
        if w[164:172] != w_in[40:48]:
            bad.append("b, rebuilt at words 164-171, is %s, not the packed %s" % (w[164:172], w_in[40:48]))
        return bad
    return [dict(what="a well-posed 8 x 8 step", grid=ONE,
                 buf={0: pack("f", red), 1: pack("f", p), 2: blank(32), 3: pack("f", [0.0] * 64), 4: u,
                      5: pack("i", [1]), 6: pack("h", [scale, warp])},
                 tol=dict(ulps=256, abs=1e-6), props=props),
            dict(what="the corpus default", corpus=True)]


# --- MPSRayIntersector: generateMortonCodes ------------------------------------------------------------------------

MPSRAY = "rootfs/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSRayIntersector.framework/default.metallib"


def sortable(f):
    """a float as the BVH builder's atomic min/max keep it: an int whose order is the float's (negative: the magnitude
    bits flipped) -- generateMortonCodes undoes it"""
    i = struct.unpack("<i", struct.pack("<f", f))[0]
    return struct.pack("<i", i ^ 0x7FFFFFFF if i < 0 else i)


def morton_axes(code):
    """the three 10-bit coordinates of a 30-bit Morton code (x at bits 3k + 2, y at 3k + 1, z at 3k)"""
    return tuple(sum(((code >> (3 * k + s)) & 1) << k for k in range(10)) for s in (2, 1, 0))


def morton_same(cpu, sp):
    """Morton codes compared as codes: equal, or both valid and each coordinate within one step of the grid (a
    fast-math quotient on the edge of a cell)"""
    a, b = words("I", cpu), words("I", sp)
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y and not (x < 1 << 30 and y < 1 << 30 and
                           all(abs(u - v) <= 1 for u, v in zip(morton_axes(x), morton_axes(y)))):
            return "code %d: CPU %#x %s, softpipe %#x %s" % (i, x, morton_axes(x) if x < 1 << 30 else "",
                                                               y, morton_axes(y) if y < 1 << 30 else "")
    return None


@entry(MPSRAY, "generateMortonCodes")
def generate_morton_codes(rng):
    """Per fragment (tid < fragmentCount) the 30-bit Morton code of its box's centre in the scene bounds (bounds kept
    as sortable ints), on a 1024^3 grid; fragmentIndices[tid] = tid; tid < fragmentCapacity past the count gets the
    empty markers 0xFFFFFFFF / 0xFFFFFF. The corpus default's patterned bounds made 0/0 there (NaN to uint)."""
    count, cap, n = 50, 60, 64
    frags, lo, hi = [], [1e30] * 3, [-1e30] * 3
    for _ in range(count):
        c = [rng.uniform(-100.0, 100.0) for _ in range(3)]
        e = [rng.uniform(0.0, 5.0) for _ in range(3)]
        mn, mx = [f32(c[k] - e[k]) for k in range(3)], [f32(c[k] + e[k]) for k in range(3)]
        frags.append((mn, mx))
        lo = [min(lo[k], mn[k]) for k in range(3)]
        hi = [max(hi[k], mx[k]) for k in range(3)]
    fb = b"".join(struct.pack("<3fI3fI", *mn, i, *mx, 0) for i, (mn, mx) in enumerate(frags))
    fb += bytes(32 * (n - count))

    def props(inp, out):
        bad = []
        codes, idx = words("I", out[0]), words("I", out[14])
        for t in range(n):
            if t >= cap:
                if codes[t] != 0xFFFFFFFF or idx[t] != 0xFFFFFFFF:
                    bad.append("thread %d past the capacity wrote" % t)
                continue
            if t >= count:
                if codes[t] != 0xFFFFFFFF or idx[t] != 0xFFFFFF:
                    bad.append("slot %d past the count: %#x / %#x, not the empty markers" % (t, codes[t], idx[t]))
                continue
            if idx[t] != t:
                bad.append("fragmentIndices[%d] = %d" % (t, idx[t]))
            if codes[t] >= 1 << 30:
                bad.append("code %d = %#x has bits past the 30 of three 10-bit coordinates" % (t, codes[t]))
                continue
            mn, mx = frags[t]
            for k, q in enumerate(morton_axes(codes[t])):
                v = ((mn[k] + mx[k]) * 0.5 - lo[k]) / (hi[k] - lo[k]) * 1024.0
                m = 2e-3 + 4e-6 * abs(v)
                qlo, qhi = (int(min(max(u, 0.0), 1023.0)) for u in (v - m, v + m))
                if not qlo <= q <= qhi:
                    bad.append("fragment %d axis %d: cell %d, its centre is at %.4f of 1024" % (t, k, q, v))
        return bad
    return [dict(what="50 boxes in a 200^3 scene, capacity 60, 64 threads", grid=CORPUS_GRID,
                 buf={0: blank(4 * n), 1: fb, 2: pack("I", [count]), 3: b"".join(map(sortable, lo)) + bytes(4),
                      4: b"".join(map(sortable, hi)) + bytes(4), 5: pack("I", [cap]), 14: blank(4 * n)},
                 kinds={1: "u32"}, same={0: morton_same}, props=props)]


# --- CoreRE: computeLaplacian, performVertexBlend -------------------------------------------------------------------

COREREL = "rootfs/System/Library/PrivateFrameworks/CoreRE.framework/default.metallib"


@entry(COREREL, "computeLaplacian")
def compute_laplacian(rng):
    """Laplacian smoothing of a mesh: per vertex gid < vertexCount, out = p + lambda envelope[gid] (sum w_j (p_j - p))
    / sum w_j over its neighbours -- adjacencies / weights from (gid ? valences[gid - 1] + 1 : 1) to valences[gid]. The
    corpus default's patterned ints were neighbour indices past the buffer (and no neighbours: 0/0)."""
    V, n = 60, 64
    pos = [[f32(rng.uniform(-10.0, 10.0)) for _ in range(3)] for _ in range(V)]
    adj, wts, val = [0], [0.0], []
    nbrs = []
    for g in range(V):
        k = rng.randint(2, 6)
        nb = rng.sample([v for v in range(V) if v != g], k)
        nbrs.append(nb)
        adj += nb
        wts += [f32(rng.uniform(0.1, 1.0)) for _ in nb]
        val.append(len(adj))
        adj.append(g)       # the slot each range skips (the next starts one past valences[g])
        wts.append(0.0)
    env = [f32(rng.uniform(0.0, 1.0)) for _ in range(V)]
    lam = f32(rng.uniform(0.1, 1.0))

    def props(inp, out):
        bad = []
        o = words("f", out[0])
        for g in range(V):
            p = pos[g]
            s0 = (val[g - 1] + 1) if g else 1
            ws = wts[s0:val[g]]
            sw = sum(ws)
            for c in range(3):
                lap = sum(w * (pos[j][c] - p[c]) for w, j in zip(ws, adj[s0:val[g]])) / sw
                ref = p[c] + lam * env[g] * lap
                if not close(o[3 * g + c], ref, 1e-5, 1e-5 * 20.0):
                    bad.append("vertex %d [%d] = %r, the neighbours give %r" % (g, c, o[3 * g + c], ref))
        if out[0][12 * V:] != inp[0][12 * V:]:
            bad.append("words past the last vertex written")
        return bad
    return [dict(what="60 vertices, 2-6 neighbours each", grid=CORPUS_GRID,
                 buf={0: blank(12 * n), 1: pack("f", sum(pos, [])), 2: pack("i", adj), 3: pack("i", val),
                      4: pack("f", wts), 5: pack("f", env), 6: struct.pack("<If", V, lam)},
                 tol=dict(ulps=64, abs=1e-5 * 20.0), props=props)]


@entry(COREREL, "performVertexBlend")
def perform_vertex_blend(rng):
    """Per skinned vertex gid < vertexCount: c = the cached position (m = skinnedToCachedVertexMap[gid]) between frame
    T0 and T1 by cacheT1Weight (b = max(1 - weight, 0): T0 b + T1 (1 - b)), a = max(1 - cachedBlendWeights[m], 0), out =
    skinned (1 - a) + c a. The corpus default's patterned map indices read past the cached buffers."""
    V, C, n = 60, 40, 64
    sk = [[f32(rng.uniform(-2.0, 2.0)) for _ in range(3)] for _ in range(V)]
    t0 = [[f32(rng.uniform(-2.0, 2.0)) for _ in range(3)] for _ in range(C)]
    t1 = [[f32(rng.uniform(-2.0, 2.0)) for _ in range(3)] for _ in range(C)]
    mp = [rng.randrange(C) for _ in range(V)]
    bw = [f32(rng.choice([0.0, 1.0, rng.uniform(0.0, 1.0), rng.uniform(0.0, 1.0)])) for _ in range(C)]
    t1w = f32(rng.uniform(0.0, 1.0))

    def props(inp, out):
        bad = []
        o = words("f", out[0])
        b = max(1.0 - t1w, 0.0)
        for g in range(V):
            m = mp[g]
            a = max(1.0 - bw[m], 0.0)
            for c in range(3):
                ref = sk[g][c] * (1.0 - a) + a * (t0[m][c] * b + t1[m][c] * (1.0 - b))
                if not close(o[3 * g + c], ref, 1e-5, 1e-6):
                    bad.append("vertex %d [%d] = %r, the blend gives %r" % (g, c, o[3 * g + c], ref))
        if out[0][12 * V:] != inp[0][12 * V:]:
            bad.append("words past the last vertex written")
        return bad
    return [dict(what="60 vertices over 40 cached", grid=CORPUS_GRID,
                 buf={0: blank(12 * n), 1: pack("f", sum(sk, [])), 2: pack("f", sum(t0, [])), 3: pack("f", sum(t1, [])),
                      4: pack("I", mp), 5: pack("f", bw), 6: struct.pack("<If", V, t1w)},
                 tol=dict(ulps=64, abs=1e-6), props=props)]


# --- (W10 P3.2) the SIMD-group fixtures: tools/air/simd_fill.ll, quad_mask.ll, ballot.ll --------------------------
#
# No CPU reference (nocpu): a SIMD-group operation reads other lanes, which are not threads of kernelref's harness.
# Each kernel writes its lane and its SIMD-group's width beside its answers, and the check computes Metal's answer
# for THAT width -- llvmpipe's 8 (or 4) lanes here, the Adreno's 64 or 128, Apple's 32 -- so the check is the same
# whatever the width is. The lanes must be the threads in order (lane = thread % width): llvmpipe's and ir3's are.
# Keyed by (fixture file name, function); kernelref.py suite() names them with fixture=True.

FIXTURES = {}
SIMD_GRID = ((2, 1, 1), (64, 1, 1))     # 128 threads: whole SIMD-groups at every width up to 64


def fixture(file, fn):
    def reg(f):
        FIXTURES[(file, fn)] = f
        return f
    return reg


# (W10 P3.5) boot-arg metal_simd32=1's model as metal-check runs it: the SIMD-group a cluster of 4 lanes inside
# llvmpipe's wave of 8 (HAKIOS_AIR_SIMD32_LANES=4; the phone's 32 inside 64 or 128, scaled -- the model's arithmetic
# is the same at any power of two). A fixture's checks are Metal's answer at the width the kernel reports, so the same
# checks hold; the model's run must also report the cluster's width.
SIMD32_LANES = 4
SIMD32_ENV = {"HAKIOS_AIR_SIMD32": "1", "HAKIOS_AIR_SIMD32_LANES": str(SIMD32_LANES)}


def with_model(runs, stride=None, buf=0, at=1):
    """RUNS, and each once more with the metal_simd32 model (SIMD32_ENV); with STRIDE, the model's run must report the
    cluster's width: the word AT of each thread's STRIDE words of buffer BUF"""
    out = list(runs)
    for r in runs:
        m = dict(r, env=SIMD32_ENV, what=r["what"] + ", metal_simd32=1 (a cluster of %d)" % SIMD32_LANES)

        def fatal(inp, outs, f=r.get("fatal")):
            bad = list(f(inp, outs)) if f else []
            if stride:
                ws = sorted(set(words("I", outs[buf])[at::stride]))
                if ws != [SIMD32_LANES]:
                    bad.append("the kernel reports a SIMD-group of %s under metal_simd32=1, not the cluster's %d" % (
                        ws[:4], SIMD32_LANES))
            return bad
        m["fatal"] = fatal
        out.append(m)
    return out


def group_of(words_, t, stride):
    """(lane, width, the group's first thread) of thread T, or a problem (str)"""
    lane, w = words_[stride * t], words_[stride * t + 1]
    if w not in (4, 8, 16, 32, 64, 128) or lane >= w or t % w != lane:
        return "thread %d: lane %d of a SIMD-group of %d (a width that is a power of two >= 4, lanes in thread order)" % (
            t, lane, w)
    return lane, w, t - lane


def fill_expect(lane, base, m, delta, down, data, fill):
    """Metal's simd_shuffle_and_fill_down / _up at LANE of the group starting at thread BASE, vectors of M lanes"""
    seg, pos = lane & ~(m - 1), lane & (m - 1)
    if down:
        i = pos + delta
        inside, src = i < m, seg + (i % m)
    else:
        inside, src = pos >= delta, seg + ((pos - delta) % m)
    return data(base + src) if inside else fill(base + src)


def half_bits(x):
    return struct.unpack("<H", struct.pack("<e", x))[0]


@fixture("simd_fill.ll", "sf")
def simd_fill(rng):
    n = SIMD_GRID[0][0] * SIMD_GRID[1][0]

    def props(inp, out):
        o, bad = words("I", out[0]), []
        d, f = (lambda t: 2 * t + 1), (lambda t: 1000 + t)
        for t in range(n):
            g = group_of(o, t, 8)
            if isinstance(g, str):
                bad.append(g)
                continue
            lane, w, base = g
            want = {2: fill_expect(lane, base, 4, 3, True, d, f), 3: fill_expect(lane, base, 4, 1, False, d, f),
                    5: fill_expect(lane, base, w, 2, False, d, f), 7: d(base + (lane + 3) % w)}
            if w >= 8:      # (a modulo above the width, or a delta above the modulo, is outside Metal's definition)
                want[4] = fill_expect(lane, base, w, 5, True, d, f)
                want[6] = fill_expect(lane, base, 8, 2, True, lambda x: half_bits(float(x)),
                                      lambda x: half_bits(-float(x)))
            what = {2: "fill_down(3, modulo 4)", 3: "fill_up(1, modulo 4)", 4: "fill_down(5) over the width",
                    5: "fill_up(2) over the width", 6: "fill_down(2, modulo 8) of halves", 7: "rotate_down(3)"}
            for k, v in want.items():
                if o[8 * t + k] != v:
                    bad.append("thread %d (lane %d of %d): %s = %d, Metal's is %d" % (t, lane, w, what[k], o[8 * t + k], v))
        return bad
    return with_model([dict(what="128 threads, 2 groups of 64", grid=SIMD_GRID, buf={0: blank(4 * 8 * n)},
                            nocpu=True, renderer="llvmpipe", props=props,
                            checked="Metal's fill / rotate at the reported width")], stride=8)


@fixture("quad_mask.ll", "qm")
def quad_mask(rng):
    n = SIMD_GRID[0][0] * SIMD_GRID[1][0]
    active = lambda t: (t * 7 + 3) % 5 != 0  # noqa: E731

    def props(inp, out):
        o, bad = words("I", out[0]), []
        for t in range(n):
            got = o[4 * t:4 * t + 4]
            if not active(t):
                if got != [0xFFFFFFFF] * 4:
                    bad.append("thread %d stays out and wrote %s" % (t, got))
                continue
            q = t & ~3
            mask = sum(1 << (x - q) for x in range(q, q + 4) if active(x))
            ballot = sum(1 << (x - q) for x in range(q, q + 4) if active(x) and x % 3 == 0)
            first = (mask & -mask).bit_length() - 1
            want = [mask, ballot, int(t - q == first), q + first]
            if got != want:
                bad.append("thread %d: mask / ballot / is_first / broadcast_first %s, Metal's %s" % (t, got, want))
        return bad
    # (W10 P3.5: and with the metal_simd32 model, which leaves the quad functions as they are)
    return with_model([dict(what="128 threads, about 1 in 5 out", grid=SIMD_GRID, buf={0: blank(4 * 4 * n)},
                            nocpu=True, renderer="llvmpipe", props=props, checked="Metal's quad votes, divergent")])


@fixture("ballot.ll", "bl")
def ballot(rng):
    n = SIMD_GRID[0][0] * SIMD_GRID[1][0]

    def props(inp, out):
        o, bad = words("I", out[0]), []
        for t in range(n):
            g = group_of(o, t, 6)
            if isinstance(g, str):
                bad.append(g)
                continue
            lane, w, base = g
            v = o[6 * t + 2] | o[6 * t + 3] << 32
            want = sum(1 << j for j in range(w) if (base + j) % 3 == 0 and j < 64)
            if v != want:
                bad.append("thread %d (lane %d of %d): simd_ballot %#x, Metal's %#x" % (t, lane, w, v, want))
            a = o[6 * t + 4] | o[6 * t + 5] << 32
            if t % 5 == 2:
                if a != 0xFFFFFFFFFFFFFFFF:
                    bad.append("thread %d stays out and wrote an active mask %#x" % (t, a))
                continue
            want = sum(1 << j for j in range(min(w, 64)) if (base + j) % 5 != 2)
            if a != want:
                bad.append("thread %d (lane %d of %d): simd_active_threads_mask %#x, Metal's %#x" % (t, lane, w, a, want))
        return bad
    # (W10 P3.5: and with the metal_simd32 model, whose votes are the cluster's bits in the low bits of the vote)
    return with_model([dict(what="128 threads, 1 in 5 out of the active mask", grid=SIMD_GRID,
                            buf={0: blank(4 * 6 * n)}, nocpu=True, renderer="llvmpipe", props=props,
                            checked="Metal's 64-bit votes at the reported width")], stride=6)


# --- (W10 P3.5) boot-arg metal_simd32=1: tools/air/simd32.ll, simd32_act.ll ---------------------------------------

M32 = 0xFFFFFFFF


@fixture("simd32.ll", "s32")
def simd32(rng):
    """every family of SIMD-group function, some in divergent code (threads with t % 5 == 2 sit out), at the width the
    kernel reports -- with the implementation's SIMD-group and with the metal_simd32 model"""
    n, tg = SIMD_GRID[0][0] * SIMD_GRID[1][0], SIMD_GRID[1][0]
    d, e, act = (lambda t: 7 * t + 3), (lambda t: (37 * t) % 101), (lambda t: t % 5 != 2)
    what = {2: "simdgroup_index_in_threadgroup", 3: "simdgroups_per_threadgroup", 4: "simd_shuffle(3 lane + 1)",
            5: "simd_shuffle_xor(1)", 6: "simd_shuffle_xor(w / 2)", 7: "simd_shuffle_down(3)", 8: "simd_shuffle_up(2)",
            9: "simd_shuffle_rotate_up(1)", 10: "simd_broadcast(1)", 11: "simd_broadcast_first (divergent)",
            12: "simd_is_first (divergent)", 13: "simd_sum", 14: "simd_max", 15: "simd_prefix_exclusive_sum",
            16: "simd_prefix_inclusive_sum (divergent)", 17: "simd_all (divergent)", 18: "simd_any (divergent)",
            19: "simd_ballot (low)", 20: "simd_ballot (high)", 21: "simd_active_threads_mask (divergent, low)",
            22: "simd_active_threads_mask (divergent, high)", 23: "simd_sum (divergent)",
            24: "simd_active_threads_mask().all()", 25: "simd_active_threads_mask().all() (divergent)",
            26: "simd_ballot(t % 7 == 0).any()"}

    def props(inp, out):
        o, bad = words("I", out[0]), []
        for t in range(n):
            g = group_of(o, t, 27)
            if isinstance(g, str):
                bad.append(g)
                continue
            lane, w, base = g
            grp = range(base, base + w)
            on = [j for j in range(w) if act(base + j)]
            ballot = sum(1 << j for j in range(w) if (base + j) % 3 == 0)
            want = {2: (t % tg) // w, 3: -(-tg // w), 4: d(base + ((3 * lane + 1) & (w - 1))), 5: d(base + (lane ^ 1)),
                    6: d(base + (lane ^ (w >> 1))), 7: d(t + 3) if lane + 3 < w else d(t),
                    8: d(t - 2) if lane >= 2 else d(t), 9: d(base + (lane - 1) % w), 10: d(base + 1),
                    13: sum(d(x) for x in grp) & M32, 14: max(e(x) for x in grp),
                    15: sum(d(base + j) for j in range(lane)) & M32, 19: ballot & M32, 20: (ballot >> 32) & M32,
                    24: 1, 26: int(any((base + j) % 7 == 0 for j in range(w)))}
            if act(t):
                am = sum(1 << j for j in on)
                want.update({11: d(base + on[0]), 12: int(lane == on[0]),
                             16: sum(d(base + j) for j in on if j <= lane) & M32,
                             17: int(all((base + j) % 3 != 0 for j in on)), 18: int(any((base + j) % 7 == 0 for j in on)),
                             21: am & M32, 22: (am >> 32) & M32, 23: sum(d(base + j) for j in on) & M32,
                             25: int(len(on) == w)})
            else:
                want.update({k: M32 for k in (11, 12, 16, 17, 18, 21, 22, 23, 25)})
            for k, v in sorted(want.items()):
                if o[27 * t + k] != v:
                    bad.append("thread %d (lane %d of %d): %s = %d, Metal's is %d" % (t, lane, w, what[k], o[27 * t + k], v))
        return bad
    return with_model([dict(what="128 threads, 2 groups of 64, 1 in 5 out of the divergent part", grid=SIMD_GRID,
                            buf={0: blank(4 * 27 * n)}, nocpu=True, renderer="llvmpipe", props=props,
                            checked="Metal's SIMD-group functions at the reported width")], stride=27)


ACT_TREE = 4     # the lanes simd32_act.ll's xor tree (2, 1) covers: ACT's (16 ... 1) covers 32


def act_slots(ids, n, tg):
    """each SIMD-group of simd32_act.ll's run -- (first thread, width, the place its first lane stored at) -- or a
    problem (str)"""
    out = []
    for t in range(n):
        g = group_of(ids, t, 2)
        if isinstance(g, str):
            return g
        lane, w, base = g
        if not lane:
            out.append((base, w, (t // tg) * -(-tg // w) + (t % tg) // w))
    return out


@fixture("simd32_act.ll", "act")
def simd32_act(rng):
    """ACT's icp_pass_* pattern, scaled: a sum by an xor tree over ACT_TREE lanes, stored by simd_is_first at the
    SIMD-group's place. Its math at any width: the first ACT_TREE lanes' sum. Without the model the SIMD-group is
    wider than the tree (llvmpipe's 8, the Adreno's 64 or 128) and the other lanes' values reach no sum -- ACT's bug
    on the phone; with the metal_simd32 model at a cluster of ACT_TREE every lane's does."""
    n, tg = SIMD_GRID[0][0] * SIMD_GRID[1][0], SIMD_GRID[1][0]
    v = lambda t: 3 * t + 1  # noqa: E731

    def props(inp, out):
        part, groups = words("I", out[0]), act_slots(words("I", out[1]), n, tg)
        if isinstance(groups, str):
            return [groups]
        bad = []
        for base, w, slot in groups:
            want = sum(v(base + j) for j in range(min(w, ACT_TREE)))
            if part[slot] != want:
                bad.append("SIMD-group of threads %d..%d stored %d at %d, the sum of its first %d lanes is %d" % (
                    base, base + w - 1, part[slot], slot, min(w, ACT_TREE), want))
        return bad

    def lost(inp, out):
        """the lanes whose values reach no stored sum: none with the model"""
        groups = act_slots(words("I", out[1]), n, tg)
        if isinstance(groups, str):
            return [groups]
        k = sum(max(w - ACT_TREE, 0) for _, w, _ in groups)
        return ["%d of %d lanes' values reach no stored sum (SIMD-groups of %d, a tree over %d)" % (
            k, n, groups[0][1], ACT_TREE)] if k else []
    plain, model = with_model([dict(what="128 threads, 2 groups of 64", grid=SIMD_GRID,
                                    buf={0: blank(4 * n), 1: blank(4 * 2 * n)}, nocpu=True, renderer="llvmpipe",
                                    props=props, checked="the xor tree's sums at the reported width")], stride=2, buf=1)
    # (the model's run: no lane lost; the plain run says how many are -- ACT's bug, which the model fixes)
    model_fatal = model["fatal"]
    model["fatal"] = lambda inp, out: model_fatal(inp, out) + lost(inp, out)
    plain["summary"] = lambda inp, out: "; ".join(lost(inp, out)) or "no lane lost: this SIMD-group is the tree's width"
    return [plain, model]


# --- (W10 P3.3) simdgroup_matrix: tools/air/simd_matrix.ll and the model of the translation -----------------------

def mx_row(l):
    return ((l >> 1) & 3) | ((l >> 2) & 4)


def mx_col(l):
    return (((l >> 2) & 2) | (l & 1)) << 1


def f16(x):
    return struct.unpack("<e", struct.pack("<e", x))[0]


def matrix_model():
    """air_intrinsics.c's simdgroup_matrix arithmetic, modelled lane by lane: the layout is a one-to-one map of the
    32 lanes onto (row, column pair); a lane's multiply_accumulate from the shuffle sources the translation computes
    (row r of a from lanes (l & 0x16) | p bits, columns c, c + 1 of b from lanes (l & 0x09) | k bits) is a b + c
    within an fma chain's bound, in float and in half; load / store's indexing, plain and transposed, is the block at
    the origin and its transpose. [problem] (empty: it holds)"""
    import random
    bad, rng = [], random.Random(7)
    if sorted((mx_row(l), mx_col(l)) for l in range(32)) != sorted((r, 2 * p) for r in range(8) for p in range(4)):
        bad.append("the lane layout is not one lane per (row, column pair)")
    for name, rnd, eps in (("float", f32, 2.0 ** -24), ("half", f16, 2.0 ** -11)):
        X = [[rnd(rng.uniform(-2, 2)) for _ in range(8)] for _ in range(8)]
        Y = [[rnd(rng.uniform(-2, 2)) for _ in range(8)] for _ in range(8)]
        Z = [[rnd(rng.uniform(-2, 2)) for _ in range(8)] for _ in range(8)]
        own = lambda M, l: (M[mx_row(l)][mx_col(l)], M[mx_row(l)][mx_col(l) + 1])  # noqa: E731
        for l in range(32):
            r, c0 = mx_row(l), mx_col(l)
            ak = []
            for p in range(4):
                s = (l & 0x16) | (p & 1) | ((p & 2) << 2)
                ak += list(own(X, s))
            bk = [own(Y, (l & 0x09) | ((k & 1) << 1) | ((k & 2) << 1) | ((k & 4) << 2)) for k in range(8)]
            for j in range(2):
                d = own(Z, l)[j]
                for k in range(8):
                    d = rnd(ak[k] * bk[k][j] + d)       # an fma: one rounding (the product is exact in a double)
                exact = sum(X[r][k] * Y[k][c0 + j] for k in range(8)) + Z[r][c0 + j]
                bound = 9 * eps * (sum(abs(X[r][k] * Y[k][c0 + j]) for k in range(8)) + abs(Z[r][c0 + j]))
                if abs(d - exact) > bound:
                    bad.append("%s lane %d (%d, %d): %r, a b + c is %r" % (name, l, r, c0 + j, d, exact))
    mem = [float(i) for i in range(12 * 12)]
    ox, oy, epr = 1, 2, 12
    for tr in (False, True):
        for l in range(32):
            for k in range(2):
                r, c = mx_row(l), mx_col(l) + k
                got = mem[(oy + c) * epr + ox + r] if tr else mem[(oy + r) * epr + ox + c]
                want = mem[(oy + (c if tr else r)) * epr + ox + (r if tr else c)]
                if got != want:
                    bad.append("load%s lane %d element %d" % (" transposed" if tr else "", l, k))
    return bad


@fixture("simd_matrix.ll", "mm")
def simd_matrix(rng):
    A = [[f32(rng.uniform(-2, 2)) for _ in range(8)] for _ in range(8)]
    B = [[f32(rng.uniform(-2, 2)) for _ in range(8)] for _ in range(8)]
    C = [[f32(rng.uniform(-2, 2)) for _ in range(8)] for _ in range(8)]
    H = [[f16(rng.uniform(-1, 1)) for _ in range(8)] for _ in range(8)]

    def props(inp, out):
        bad = []
        D, Hout = words("f", out[3]), words("e", out[4])
        for i in range(8):
            for j in range(8):
                ref = sum(A[i][k] * B[j][k] for k in range(8)) + C[i][j]          # A B^T + C (B loaded transposed)
                if not close(D[8 * i + j], ref, 0.0, 9 * 2.0 ** -24 * (sum(abs(A[i][k] * B[j][k]) for k in range(8)) +
                                                                       abs(C[i][j]))):
                    bad.append("D[%d][%d] = %r, A B^T + C is %r" % (i, j, D[8 * i + j], ref))
                ref = 2 * A[i][j] + C[i][j]
                if not close(D[64 + 8 * i + j], ref, 2.0 ** -23):
                    bad.append("(2 I) A + C [%d][%d] = %r, not %r" % (i, j, D[64 + 8 * i + j], ref))
                ref = sum(H[i][k] * H[k][j] for k in range(8)) + 0.5
                if not close(Hout[64 + 8 * i + j], ref, 0.0, 9 * 2.0 ** -11 * (sum(abs(H[i][k] * H[k][j])
                                                                                    for k in range(8)) + 0.5)):
                    bad.append("H H + 0.5 [%d][%d] = %r, not %r" % (i, j, Hout[64 + 8 * i + j], ref))
        return bad
    def coverage(inp, out):
        """every element of every stored matrix written, on any renderer (the layout covers the 8x8, which a
        narrower SIMD-group does not stop)"""
        d, h = words("I", out[3]), words("H", out[4])
        n = sum(1 for x in d if x == 0xFFFFFFFF) + sum(1 for x in h[64:] if x == 0xFFFF)
        return ["%d matrix elements never stored" % n] if n else []
    flat = lambda M: [x for row in M for x in row]  # noqa: E731
    # (W10 P3.5: and with the metal_simd32 model, under which a matrix module's group stays 32 lanes)
    return with_model([dict(what="one 32-lane SIMD-group", grid=((1, 1, 1), (32, 1, 1)), nocpu=True,
                            renderer="llvmpipe",
                            buf={0: pack("f", flat(A)), 1: pack("f", flat(B)), 2: pack("f", flat(C)),
                                 3: blank(4 * 128), 4: pack("e", flat(H)) + blank(2 * 64)},
                            props=props, model=matrix_model, fatal=coverage, exact_on=["ir3"],
                            checked="a 32-lane matrix", why_not="its SIMD-group is narrower than Metal's 32 lanes")])


# --- (12-18) the stencil aspect through a view: tools/air/stencil_view.ll -----------------------------------------
#
# A Depth32Float_Stencil8 2D array whose two slices kernelrun clears to depth 0.25 and to stencils 0x5a and 0xa7 (its z:
# resource reads both back before the dispatch, so a failed clear is said as one), one slice viewed as
# MTLPixelFormatX32_Stencil8 -- Unity URP's view of every depth/stencil target it makes, nil until 12-18 -- and read as
# texture2d<uint>: every texel's .r must be that slice's stencil. The depth's bits (0x3e800000) hold neither stencil in
# any byte, so a view of the depth aspect, of the wrong slice or of the wrong bytes reads a wrong number, not a
# plausible one. Only .r is Metal's promise for a stencil read; .g .b .a are not checked.
SV_SIZE, SV_STENCIL = 4, (0x5A, 0xA7)


@fixture("stencil_view.ll", "sv")
def stencil_view(rng):
    n = SV_SIZE * SV_SIZE
    runs = []
    for k, s in enumerate(SV_STENCIL):
        def props(inp, out, k=k, s=s):
            o, bad = words("I", out[0]), []
            for t in range(n):
                if o[4 * t] != s:
                    bad.append("texel (%d, %d) of slice %d reads %#x in .r, and its stencil is %#x" % (
                        t % SV_SIZE, t // SV_SIZE, k, o[4 * t], s))
            return bad
        runs.append(dict(what="slice %d (stencil %#x) of a %dx%d Depth32Float_Stencil8 as X32_Stencil8" % (
                             k, s, SV_SIZE, SV_SIZE),
                         grid=((1, 1, 1), (SV_SIZE, SV_SIZE, 1)), buf={0: blank(4 * 4 * n)},
                         zs={0: dict(view=261, w=SV_SIZE, h=SV_SIZE, slice=k, stencil=SV_STENCIL)},
                         nocpu=True, props=props, checked="each texel's stencil in .r",
                         why_nocpu="no CPU reference: the CPU side has no depth/stencil texture to read"))
    return runs


# --- (2026-12-22) inline samplers: tools/air/inline_sampler.ll -----------------------------------------------------
#
# Four `constexpr sampler`s, each sampled at (0.5, 0.5), inside a 4x4 RGBA8Unorm texture whose every texel is (0x40,
# 0x80, 0xc0, 0x20) -- sampler k texture k --, and at (-0.5, 0.5), outside it, at level 0: outside, s0 reads opaque
# white -- address code 0 with border 2, which this frontend took for clamp_to_zero until 12-22 --, s1 (the two-word
# form, refused until then) opaque black, s2 (clamp_to_zero) transparent black and s3 (clamp_to_edge) the texel;
# inside, every one the texel.
# The texel's alpha is neither 0 nor 1 and its colour neither black nor white, so each of the four answers is a
# different one.
IS_SIZE, IS_TEXEL = 4, (0x40, 0x80, 0xC0, 0x20)


@fixture("inline_sampler.ll", "is")
def inline_sampler(rng):
    texel = [c / 255.0 for c in IS_TEXEL]
    outside = [("s0 (clamp-to-border, opaque white)", [1.0, 1.0, 1.0, 1.0]),
               ("s1 (the two-word form: clamp-to-border, opaque black)", [0.0, 0.0, 0.0, 1.0]),
               ("s2 (clamp_to_zero)", [0.0, 0.0, 0.0, 0.0]),
               ("s3 (clamp_to_edge)", texel)]
    show = lambda v: "(%s)" % ", ".join("%.4g" % x for x in v)  # noqa: E731

    def props(inp, out):
        o, bad = words("f", out[0]), []
        for k, (what, edge) in enumerate(outside):
            for at, ref, where in ((8 * k, texel, "inside"), (8 * k + 4, edge, "outside")):
                got = o[at:at + 4]
                if len(got) < 4 or not all(close(g, r, 1e-6, 1e-6) for g, r in zip(got, ref)):
                    bad.append("%s %s reads %s, not %s" % (what, where, show(got), show(ref)))
        return bad
    # (sampler k samples texture k: softpipe's TGSI TEX takes the texture from the sampler's unit; four alike)
    return [dict(what="4 inline samplers inside and outside %dx%d RGBA8Unorm textures" % (IS_SIZE, IS_SIZE),
                 grid=ONE, buf={0: blank(4 * 4 * 8)}, tex={k: (70, IS_SIZE, IS_SIZE) for k in range(4)},
                 texdata={k: bytes(IS_TEXEL) * (IS_SIZE * IS_SIZE) for k in range(4)}, nocpu=True, props=props,
                 checked="each inline sampler's border, edge or texel",
                 why_nocpu="no CPU reference: LLVM on the processor has no texture to sample")]


if __name__ == "__main__":
    # the helpers' own consistency: the packed layout round-trips, a zero step leaves p, the axes come apart
    import random
    r = random.Random(1)
    A = spd(r, 8, 64, 0.0)
    assert icp_matrix(icp_pack(A, [0.0] * 8)) == A
    p = homography_params(r)
    assert max(abs(a - b) for a, b in zip(icp_compose(p, [0.0] * 8), p)) < 1e-12
    assert morton_axes(0b111 << 27) == (512, 512, 512) and morton_axes(0b100) == (1, 0, 0)
    for k, f in CHECKS.items():
        runs = f(random.Random("%s:%s" % k))
        assert runs and all(r.get("corpus") or (r["grid"] and r["buf"] and r["what"]) for r in runs), k
    # (W10 P3.2) the SIMD fixtures' checks against a lane-array model of Metal's functions at widths 4, 8, 32, 64 --
    # written the other way round (each lane's vector as a list), so that the two can disagree -- and a wrong answer
    # (the modulo ignored) is caught
    def model_sf(w, n=128, wrong=False):
        out = []
        for base in range(0, n, w):
            ts = list(range(base, base + w))

            def fill(delta, m, down, dat, fil):
                res = []
                for s in range(0, w, m):
                    vec, fv = [dat(t) for t in ts[s:s + m]], [fil(t) for t in ts[s:s + m]]
                    both = vec + fv if down else fv + vec
                    res += both[delta:delta + m] if down else both[m - delta:2 * m - delta]
                return res
            d, f = (lambda t: 2 * t + 1), (lambda t: 1000 + t)
            cols = [list(range(w)), [w] * w, fill(3, w if wrong else 4, True, d, f), fill(1, 4, False, d, f),
                    fill(5, w, True, d, f) if w >= 8 else [0] * w, fill(2, w, False, d, f),
                    fill(2, 8, True, lambda t: half_bits(float(t)), lambda t: half_bits(-float(t))) if w >= 8
                    else [0] * w, [d(ts[(i + 3) % w]) for i in range(w)]]
            for i in range(w):
                out += [c[i] for c in cols]
        return pack("I", out)
    sf = simd_fill(random.Random(1))[0]["props"]
    for w in (4, 8, 32, 64):
        assert not sf({}, {0: model_sf(w)}), (w, sf({}, {0: model_sf(w)})[:3])
    assert sf({}, {0: model_sf(8, wrong=True)})
    assert not matrix_model(), matrix_model()[:3]

    # (W10 P3.5) simd32.ll's check against a lane-array model of the functions (a group's lanes as lists, rotated,
    # accumulated, masked) at widths 4, 8, 32, 64, and a wrong one (shuffle_down wrapping around) caught
    def model_s32(w, n=128, wrong=False):
        import itertools
        out = [M32] * (27 * n)
        for base in range(0, n, w):
            ts = list(range(base, base + w))
            D, E = [7 * t + 3 for t in ts], [(37 * t) % 101 for t in ts]
            on = [t % 5 != 2 for t in ts]
            Dn = [x if a else 0 for x, a in zip(D, on)]
            bits = lambda f: sum(1 << i for i, t in enumerate(ts) if f(t))  # noqa: E731
            cols = {0: list(range(w)), 1: [w] * w, 2: [(base % 64) // w] * w, 3: [-(-64 // w)] * w,
                    4: [D[(3 * i + 1) % w] for i in range(w)], 5: [D[i ^ 1] for i in range(w)],
                    6: [D[i ^ (w // 2)] for i in range(w)],
                    7: (D[3:] + D[:3]) if wrong else (D[3:] + D[w - 3:]), 8: D[:2] + D[:-2],
                    9: D[-1:] + D[:-1], 10: [D[1]] * w, 13: [sum(D) & M32] * w, 14: [max(E)] * w,
                    15: [x & M32 for x in itertools.accumulate([0] + D[:-1])],
                    19: [bits(lambda t: t % 3 == 0) & M32] * w, 20: [(bits(lambda t: t % 3 == 0) >> 32) & M32] * w,
                    24: [1] * w, 26: [int(any(t % 7 == 0 for t in ts))] * w}
            f = on.index(True)
            am = sum(1 << i for i in range(w) if on[i])
            div = {11: [D[f]] * w, 12: [int(i == f) for i in range(w)],
                   16: [x & M32 for x in itertools.accumulate(Dn)],
                   17: [int(all(t % 3 != 0 for t, a in zip(ts, on) if a))] * w,
                   18: [int(any(t % 7 == 0 for t, a in zip(ts, on) if a))] * w, 21: [am & M32] * w,
                   22: [(am >> 32) & M32] * w, 23: [sum(Dn) & M32] * w, 25: [int(all(on))] * w}
            for i, t in enumerate(ts):
                for k, c in cols.items():
                    out[27 * t + k] = c[i]
                for k, c in div.items():
                    if on[i]:
                        out[27 * t + k] = c[i]
        return pack("I", out)
    s32 = simd32(random.Random(1))[0]["props"]
    for w in (4, 8, 32, 64):
        assert not s32({}, {0: model_s32(w)}), (w, s32({}, {0: model_s32(w)})[:3])
    assert s32({}, {0: model_s32(8, wrong=True)})

    # (W10 P3.5) ACT's icp_pass_* on a lane-array model: its xor tree from 16, then each SIMD-group's first lane
    # stores the sum. Without the model (the SIMD-group the whole wave: 64 or 128 lanes) the sums of lanes 32 and up
    # are lost; with the 32-lane cluster model none are -- and simd32_act.ll's scale (a tree from 2, a cluster of 4 in
    # llvmpipe's 8) the same; simd32_act.ll's checks hold for both answers and see what is lost
    def act_model(wave, k, tree, n=256):
        vals, stored = [3 * t + 1 for t in range(n)], []
        for base in range(0, n, wave):
            v, m = vals[base:base + wave], tree
            while m:
                v = [v[i] + v[(i & ~(k - 1)) | ((i ^ m) & (k - 1))] for i in range(wave)]
                m >>= 1
            stored += [(base + c, v[c]) for c in range(0, wave, k)]
        return stored, sum(vals)
    for wave, k, tree in ((64, 64, 16), (128, 128, 16), (8, 8, 2), (64, 32, 16), (128, 32, 16), (8, 4, 2)):
        stored, total = act_model(wave, k, tree)
        assert (sum(s for _, s in stored) == total) == (k == 2 * tree), (wave, k, tree)
    act_runs = simd32_act(random.Random(1))
    for k, run in ((8, act_runs[0]), (SIMD32_LANES, act_runs[1])):
        stored, _ = act_model(8, k, 2, n=128)
        part = [M32] * 128
        for first, s in stored:
            part[(first // 64) * (64 // k) + (first % 64) // k] = s
        outs = {0: pack("I", part), 1: pack("I", [x for t in range(128) for x in (t % k, k)])}
        assert not run["props"]({}, outs), (k, run["props"]({}, outs)[:3])
        assert bool(run.get("summary", lambda i, o: "")({}, outs).startswith("64 of 128")) == (k == 8), k
        assert not run["fatal"]({}, outs) if k == SIMD32_LANES else True
    for k, f in FIXTURES.items():
        runs = f(random.Random("%s:%s" % k))
        assert runs and all(r["nocpu"] and r["grid"] and r["buf"] and r["props"] for r in runs), k
    print("kernelchecks: %d kernels, %d SIMD fixtures" % (len(CHECKS), len(FIXTURES)))
