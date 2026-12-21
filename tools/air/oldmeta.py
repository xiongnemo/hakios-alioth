#!/usr/bin/env python3
"""oldmeta.py IN.bc OUT.bc -- a bitcode module's metadata rewritten the way LLVM wrote it before 3.6 (issue #17).

LLVM 3.5 and the Apple metal compilers of its time had no METADATA_VALUE and no METADATA_STRINGS: a node was
METADATA_NODE (code 8, now METADATA_OLD_NODE) of (type, value) pairs -- a metadata-typed pair naming metadata by its
id, a void-typed one null, any other a value inline -- and a string METADATA_STRING (code 1, now STRING_OLD). No LLVM
here writes that any more, so this takes a module llvm-as wrote and rewrites its module-level metadata block:

  METADATA_STRINGS        -> one STRING_OLD per string, in order (the same ids)
  METADATA_NODE, _DISTINCT -> METADATA_OLD_NODE pairs: a METADATA_VALUE operand inline as (its type, its value), any
                             other operand (metadata type, its id), null (void, 0)
  METADATA_VALUE          -> an empty METADATA_OLD_NODE nothing names, so that every id stays where it was
  METADATA_INDEX(_OFFSET) -> dropped (offsets for lazy loading)
and, in a function's own metadata block, METADATA_VALUE -> METADATA_OLD_FN_NODE [type, value] (LocalAsMetadata).
A metadata type and a void type are added to the type table when it has none. The module's VSTOFFSET record and its
module-level symbol table (offsets into the old layout) are dropped; everything else is copied, written unabbreviated
(the records with a blob through an abbreviation of their own). The translation of IN and OUT must be the same
(tools/air/oldmeta.sh).
"""
import sys

MODULE, PARAMATTR, PARAMATTR_GROUP, CONSTANTS, FUNCTION, IDENT, VST, METADATA, MD_ATTACH, TYPES = \
    8, 9, 10, 11, 12, 13, 14, 15, 16, 17


class Reader:
    def __init__(self, data):
        self.big = int.from_bytes(data, "little")
        self.data = data
        self.pos = 0
        self.size = len(data) * 8

    def read(self, n):
        if n == 0:
            return 0
        if self.pos + n > self.size:
            raise SystemExit("oldmeta.py: the bitstream runs out")
        v = (self.big >> self.pos) & ((1 << n) - 1)
        self.pos += n
        return v

    def vbr(self, n):
        v, shift = 0, 0
        while True:
            piece = self.read(n)
            v |= (piece & ((1 << (n - 1)) - 1)) << shift
            if not piece & (1 << (n - 1)):
                return v
            shift += n - 1

    def align32(self):
        self.pos = (self.pos + 31) & ~31


CHAR6 = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._"


def read_abbrev(r):
    n = r.vbr(5)
    ops = []
    for _ in range(n):
        if r.read(1):
            ops.append(("lit", r.vbr(8)))
            continue
        enc = r.read(3)
        if enc in (1, 2):
            ops.append(("fixed" if enc == 1 else "vbr", r.vbr(5)))
        elif enc == 3:
            ops.append(("array",))
        elif enc == 4:
            ops.append(("char6",))
        elif enc == 5:
            ops.append(("blob",))
        else:
            raise SystemExit("oldmeta.py: abbreviation encoding %d" % enc)
    return ops


def read_scalar(r, op):
    if op[0] == "lit":
        return op[1]
    if op[0] == "fixed":
        return r.read(op[1])
    if op[0] == "vbr":
        return r.vbr(op[1])
    if op[0] == "char6":
        return ord(CHAR6[r.read(6)])
    raise SystemExit("oldmeta.py: %s inside an array" % op[0])


def read_abbreviated(r, abbrev):
    vals, blob, i = [], None, 0
    while i < len(abbrev):
        op = abbrev[i]
        if op[0] == "array":
            n = r.vbr(6)
            elt = abbrev[i + 1]
            vals += [read_scalar(r, elt) for _ in range(n)]
            i += 2
            continue
        if op[0] == "blob":
            n = r.vbr(6)
            r.align32()
            blob = r.data[r.pos // 8: r.pos // 8 + n]
            r.pos += n * 8
            r.align32()
        else:
            vals.append(read_scalar(r, op))
        i += 1
    return vals[0], vals[1:], blob


def read_block(r, width, bid, info):
    """a block's items: ('rec', code, ops, blob) and ('block', id, items)"""
    abbrevs = list(info.get(bid, []))
    items, cur = [], None
    while True:
        aid = r.read(width)
        if aid == 0:
            r.align32()
            return items
        if aid == 1:
            sub = r.vbr(8)
            w = r.vbr(4)
            r.align32()
            r.read(32)
            body = read_block(r, w, sub, info)
            if sub != 0:
                items.append(("block", sub, body))
            continue
        if aid == 2:
            a = read_abbrev(r)
            if bid == 0:
                info.setdefault(cur, []).append(a)
            else:
                abbrevs.append(a)
            continue
        if aid == 3:
            code = r.vbr(6)
            n = r.vbr(6)
            ops, blob = [r.vbr(6) for _ in range(n)], None
        else:
            code, ops, blob = read_abbreviated(r, abbrevs[aid - 4])
        if bid == 0:
            if code == 1:   # SETBID
                cur = ops[0]
            continue
        items.append(("rec", code, ops, blob))


class Writer:
    def __init__(self):
        self.out = bytearray()
        self.cur = 0
        self.n = 0

    def write(self, v, n):
        self.cur |= (v & ((1 << n) - 1)) << self.n
        self.n += n
        while self.n >= 8:
            self.out.append(self.cur & 0xff)
            self.cur >>= 8
            self.n -= 8

    def vbr(self, v, n):
        hi = 1 << (n - 1)
        while v >= hi:
            self.write((v & (hi - 1)) | hi, n)
            v >>= n - 1
        self.write(v, n)

    def align32(self):
        if self.n:
            self.write(0, 8 - self.n)
        while len(self.out) % 4:
            self.out.append(0)

    def block(self, width, bid, items):
        W = 4
        self.write(1, width)
        self.vbr(bid, 8)
        self.vbr(W, 4)
        self.align32()
        at = len(self.out)
        self.out += b"\0\0\0\0"
        defined = {}
        for it in items:
            if it[0] == "block":
                self.block(W, it[1], it[2])
                continue
            _, code, ops, blob = it
            if blob is None:
                self.write(3, W)
                self.vbr(code, 6)
                self.vbr(len(ops), 6)
                for o in ops:
                    self.vbr(o, 6)
                continue
            key = (code, len(ops))
            if key not in defined:
                self.write(2, W)
                self.vbr(2 + len(ops), 5)
                self.write(1, 1)
                self.vbr(code, 8)
                for _ in ops:
                    self.write(0, 1)
                    self.write(2, 3)
                    self.vbr(6, 5)
                self.write(0, 1)
                self.write(5, 3)
                defined[key] = 4 + len(defined)
                if defined[key] >= 1 << W:
                    raise SystemExit("oldmeta.py: too many blob abbreviations")
            self.write(defined[key], W)
            for o in ops:
                self.vbr(o, 6)
            self.vbr(len(blob), 6)
            self.align32()
            self.out += blob
            self.align32()
        self.write(0, W)
        self.align32()
        words = (len(self.out) - at - 4) // 4
        self.out[at:at + 4] = words.to_bytes(4, "little")


def md_strings(ops, blob):
    count, lens_size = ops[0], ops[1]
    r = Reader(blob[:lens_size])
    lens = [r.vbr(6) for _ in range(count)]
    off, out = lens_size, []
    for n in lens:
        out.append(blob[off:off + n])
        off += n
    return out


TYPE_DEFINES = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 21, 22, 23, 24, 25, 26}
MD_ID_CODES = {1, 2, 3, 5, 7, 8, 9} | set(range(12, 35)) | {37, 40, 41, 44, 45, 47}


def types_of(module):
    for it in module:
        if it[0] == "block" and it[1] == TYPES:
            return it[2]
    raise SystemExit("oldmeta.py: no type table")


def type_ids(types, wanted):
    """the ids of a void and a metadata type, added at the end of the table when missing"""
    ids, n = {}, 0
    for it in types:
        if it[0] != "rec" or it[1] not in TYPE_DEFINES:
            continue
        if it[1] in wanted and it[1] not in ids:
            ids[it[1]] = n
        n += 1
    for code in wanted:
        if code not in ids:
            types.append(("rec", code, [], None))
            ids[code] = n
            n += 1
    for i, it in enumerate(types):
        if it[0] == "rec" and it[1] == 1:   # NUMENTRY
            types[i] = ("rec", 1, [n], None)
    return ids


def rewrite_metadata(items, void_ty, md_ty, local):
    out, values, nid = [], {}, 0
    for it in items:            # ids first: a node may name a later one
        if it[0] != "rec":
            continue
        code, ops, blob = it[1], it[2], it[3]
        if code == 35:
            nid += ops[0]
        elif code in MD_ID_CODES:
            if code == 2:
                values[nid] = ops
            nid += 1
    for it in items:
        if it[0] == "block":
            out.append(it)
            continue
        code, ops, blob = it[1], it[2], it[3]
        if code == 35:          # METADATA_STRINGS
            out += [("rec", 1, list(s), None) for s in md_strings(ops, blob)]
        elif code == 2:         # METADATA_VALUE
            out.append(("rec", 9, list(ops), None) if local else ("rec", 8, [], None))
        elif code in (3, 5):    # METADATA_NODE, _DISTINCT_NODE: [id + 1 or 0]*
            pairs = []
            for o in ops:
                if o == 0:
                    pairs += [void_ty, 0]
                elif o - 1 in values:
                    pairs += values[o - 1]
                else:
                    pairs += [md_ty, o - 1]
            out.append(("rec", 8, pairs, None))
        elif code in (38, 39):  # METADATA_INDEX_OFFSET, METADATA_INDEX
            continue
        elif code in (1, 4, 6, 10, 36):
            out.append(it)
        else:
            raise SystemExit("oldmeta.py: metadata record %d is not one this tool rewrites" % code)
    return out


def main():
    data = open(sys.argv[1], "rb").read()
    wrapper = None
    if data[:4] == b"\xde\xc0\x17\x0b":   # the Darwin wrapper (llvm-as writes it for air64-apple-*): kept as it was
        off, size = int.from_bytes(data[8:12], "little"), int.from_bytes(data[12:16], "little")
        wrapper, data = bytearray(data[:off]), data[off:off + size]
    if data[:4] != b"BC\xc0\xde":
        raise SystemExit("oldmeta.py: not a bitcode file")
    r = Reader(data)
    r.pos = 32
    info, top = {}, []
    while r.size - r.pos >= 32:
        if r.read(2) != 1:
            break               # (the end: what follows the last block is padding)
        bid = r.vbr(8)
        w = r.vbr(4)
        r.align32()
        r.read(32)
        body = read_block(r, w, bid, info)
        if bid != 0:
            top.append((bid, body))
    for bid, body in top:
        if bid != MODULE:
            continue
        ids = type_ids(types_of(body), [2, 16])
        new = []
        for it in body:
            if it[0] == "rec" and it[1] == 13:          # MODULE_CODE_VSTOFFSET
                continue
            if it[0] == "block" and it[1] == VST:        # the module's: FNENTRY offsets
                continue
            if it[0] == "block" and it[1] == METADATA:
                it = ("block", METADATA, rewrite_metadata(it[2], ids[2], ids[16], False))
            if it[0] == "block" and it[1] == FUNCTION:
                fn = [("block", METADATA, rewrite_metadata(s[2], ids[2], ids[16], True))
                      if s[0] == "block" and s[1] == METADATA else s for s in it[2]]
                it = ("block", FUNCTION, fn)
            new.append(it)
        body[:] = new
    w = Writer()
    w.out += b"BC\xc0\xde"
    for bid, body in top:
        w.block(2, bid, body)
    out = bytes(w.out)
    if wrapper is not None:
        wrapper[12:16] = len(out).to_bytes(4, "little")
        out = bytes(wrapper) + out
    open(sys.argv[2], "wb").write(out)


if __name__ == "__main__":
    main()
