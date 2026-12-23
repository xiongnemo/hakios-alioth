#!/usr/bin/env python3
"""
Read a dual-boot boot image back (tools/mkdualboot.py's output) without mkdualboot's code, and say what is where.

  check.py IMAGE [--stock BOOT_A] [--fd FD] [--loader LOADER.efi] [--tail TAIL.bin] [--slot OUT] [--part boot_a]

Checks: the header (v3/v4, empty command line, kernel_size), code0 = b 0x40, code1 = the stock code0's target, the tail
at 0x40 (and the stock Image's 0x40..0x1000 empty), the rest of the Image byte for byte, the tail's parameters, the
FD, the XNUP container and its entries (loader first, the handoff record, the bundle's place), the stack's room below
image_size, the ramdisk byte for byte, the AVB footer and its hash descriptor, the bundle's header and SHA-256; and
what magiskboot would make of it (an FDT inside the kernel slot that it would split off; its kernel hexpatches).
--slot writes the kernel slot out (for test/tailrun under qemu). Exit 1 on any FAIL.
"""
import argparse, hashlib, struct, sys

PAGE = 4096
fails = 0


def ok(what):
    print('  ok   ' + what)


def bad(what):
    global fails
    fails += 1
    print('  FAIL ' + what)


def warn(what):
    print('  WARN ' + what)


def check(cond, what):
    (ok if cond else bad)(what)
    return cond


def align(n, a):
    return (n + a - 1) // a * a


def btarget(ins, at):
    if ins & 0xFC000000 != 0x14000000:
        return None
    imm = ins & 0x3FFFFFF
    return at + (imm - (1 << 26) if imm & 0x2000000 else imm) * 4


def boot_parts(d):
    ks, rs = struct.unpack_from('<II', d, 8)
    ver = struct.unpack_from('<I', d, 40)[0]
    sig = struct.unpack_from('<I', d, 1580)[0] if ver == 4 else 0
    ro = PAGE + align(ks, PAGE)
    end = ro + align(rs, PAGE) + align(sig, PAGE)
    return ver, d[PAGE:PAGE + ks], d[ro:ro + rs], end, d[44:44 + 1536].split(b'\0')[0]


def xnup(blob):
    if struct.unpack_from('<I', blob, 0)[0] != 0x50554E58:
        return None
    size, out, o = struct.unpack_from('<I', blob, 4)[0], [], 8
    while o + 24 <= 8 + size:
        name, n = struct.unpack_from('<16sI', blob, o)
        name = name.split(b'\0')[0].decode()
        if not name:
            break
        out.append((name, o + 24, n))
        o += 24 + align(n, 16)
    return out


def fnv64(b):
    h = 0xCBF29CE484222325
    for c in b:
        h = ((h ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def magisk_dtb_offset(buf):
    """magiskboot's find_dtb_offset (native/src/boot/bootimg.cpp): the first FDT-looking header in the kernel"""
    at = 0
    while True:
        at = buf.find(b'\xd0\x0d\xfe\xed', at)
        if at < 0:
            return -1
        total, off_struct = struct.unpack_from('>II', buf, at + 4) if at + 12 <= len(buf) else (1 << 40, 0)
        if total <= len(buf) - at and off_struct <= len(buf) - at and at + off_struct + 4 <= len(buf) \
                and struct.unpack_from('>I', buf, at + off_struct)[0] == 1:
            return at
        at += 40                                      # sizeof(fdt_header)


# Magisk's boot_patch.sh hexpatches of the kernel (Samsung RKP, defex, PROCA, legacy SAR skip_initramfs)
MAGISK_PATCHES = {
    'RKP': bytes.fromhex('49010054011440B93FA00F71E9000054010840B93FA00F7189000054001840B91FA00F7188010054'),
    'defex': bytes.fromhex('821B8012'),
    'PROCA': bytes.fromhex('70726F63615F636F6E66696700'),
    'skip_initramfs': bytes.fromhex('736B69705F696E697472616D667300'),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('--stock')
    ap.add_argument('--fd')
    ap.add_argument('--loader')
    ap.add_argument('--tail')
    ap.add_argument('--slot')
    ap.add_argument('--part', default='boot_a')
    a = ap.parse_args()
    d = open(a.image, 'rb').read()
    print(f'check: {a.image}: {len(d)} bytes, sha256 {hashlib.sha256(d).hexdigest()[:16]}')

    print('header')
    if not check(d[:8] == b'ANDROID!', 'an Android boot image'):
        sys.exit(1)
    ver, slot, ramdisk, image_end, cmdline = boot_parts(d)
    check(ver in (3, 4), f'header v{ver}')
    check(cmdline == b'', 'its command line is empty (the signal can only come from ABL)')
    if a.slot:
        open(a.slot, 'wb').write(slot)

    print('kernel slot (at 0x1000, %#x bytes)' % len(slot))
    code0, code1 = struct.unpack_from('<II', slot, 0)
    image_size = struct.unpack_from('<Q', slot, 16)[0]
    check(slot[0x38:0x3C] == b'ARM\x64', 'arm64 Image magic')
    check(code0 == 0x14000010, f'code0 {code0:#010x} = b 0x40')
    stext = btarget(code1, 4)
    check(stext is not None, f'code1 {code1:#010x} = b {stext:#x}' if stext is not None else f'code1 {code1:#010x} is a branch')
    stock_k = None
    if a.stock:
        sd = open(a.stock, 'rb').read()
        sver, stock_k, stock_rd, stock_end, _ = boot_parts(sd)
        s0 = struct.unpack_from('<I', stock_k, 0)[0]
        check(stext == btarget(s0, 0), f'code1 goes where the stock code0 went ({btarget(s0, 0):#x})')
        check(struct.unpack_from('<I', stock_k, 4)[0] == 0, "the stock code1 was 0 (no EFI stub)")
        check(slot[8:0x40] == stock_k[8:0x40], 'Image header 0x08..0x40 as stock (text_offset, image_size, flags, magic)')
        check(not any(stock_k[0x40:0x1000]), 'the stock Image is empty at 0x40..0x1000')
        check(slot[0x1000:len(stock_k)] == stock_k[0x1000:], 'the Image from 0x1000 on is the stock one, byte for byte')
        hs, ho = bytearray(sd[:PAGE]), bytearray(d[:PAGE])
        hs[8:12] = ho[8:12] = b'\0' * 4
        check(hs == ho, 'the header page as stock but for kernel_size')
        check(ramdisk == stock_rd, f'the ramdisk ({len(ramdisk)} bytes) as stock')
    # the tail and its parameters
    hits = [o for o in range(0x40, 0x1000, 8) if slot[o:o + 8] == b'HKDTAIL1']
    if not check(len(hits) == 1, 'one parameter block in 0x40..0x1000'):
        sys.exit(1)
    pb = hits[0]
    (ver_p, rules, fd_off, fd_size, fd_base, xnup_off, xnup_size, payload_base, handoff_off, stack_off,
     p_image_size) = struct.unpack_from('<II9Q', slot, pb + 8)
    tail_end = pb + 88
    print(f'  tail 0x40..{tail_end:#x} ({tail_end - 0x40} bytes), parameters at {pb:#x}: rules {rules:#x}')
    if a.tail:
        t = bytearray(open(a.tail, 'rb').read())
        t[pb - 0x40 + 8:pb - 0x40 + 88] = slot[pb + 8:pb + 88]
        check(slot[0x40:0x40 + len(t)] == t and tail_end == 0x40 + len(t), 'the tail is tail.bin (parameters aside)')
    check(not any(slot[tail_end:0x1000]), 'nothing else in 0x40..0x1000')
    check(ver_p == 1 and p_image_size == image_size, 'parameters v1, image_size as the header says')
    if rules & 0x100:
        warn('rules force iOS: a RAM test image (V4), never to be flashed')
    print(f'  FD {fd_off:#x}+{fd_size:#x} -> {fd_base:#x}; XNUP {xnup_off:#x}+{xnup_size:#x} -> {payload_base:#x}; '
          f'stack top {stack_off:#x}; image_size {image_size:#x}')
    check(fd_base == 0x9FC00000 and fd_size == 0x300000 and payload_base == 0xF0000000, 'FD and payload addresses as the shim')
    if stock_k is not None:
        check(fd_off >= len(stock_k), 'the FD starts past the stock Image')
    check(fd_off % 16 == 0 and xnup_off >= fd_off + fd_size and xnup_off % 16 == 0 and xnup_size % 16 == 0, 'FD, then XNUP, aligned')
    check(len(slot) == xnup_off + xnup_size, 'the slot ends with the XNUP container (kernel_size)')
    check(xnup_off + xnup_size + 0x10000 <= stack_off <= image_size, '64 KiB of stack between the XNUP and image_size')
    if a.fd:
        check(slot[fd_off:fd_off + fd_size] == open(a.fd, 'rb').read(), 'the FD is the given SILICIUM_UEFI.fd')
    ents = xnup(slot[xnup_off:xnup_off + xnup_size])
    if not check(ents is not None, 'an XNUP container'):
        sys.exit(1)
    names = [n for n, _, _ in ents]
    print('  XNUP entries: ' + ', '.join(f'{n} ({s})' for n, _, s in ents))
    check(names and names[0] == 'loader.efi', 'loader.efi first')
    lo = ents[0]
    loader = slot[xnup_off + lo[1]:xnup_off + lo[1] + lo[2]]
    check(b'bootpart: v1' in loader, 'the loader has the boot_a bundle path (LOADER_BOOTPART=1)')
    if a.loader:
        check(loader == open(a.loader, 'rb').read(), 'loader.efi is the given one')
    ho = [e for e in ents if e[0] == 'handoff']
    check(len(ho) == 1 and ho[0][1] == handoff_off and ho[0][2] == 128 and not any(slot[xnup_off + handoff_off:xnup_off + handoff_off + 128]),
          f'an empty 128-byte handoff record at XNUP+{handoff_off:#x}')
    bundle_at = None
    be = [e for e in ents if e[0] == 'bundle']
    if be:
        text = slot[xnup_off + be[0][1]:xnup_off + be[0][1] + be[0][2]].split(b'\0')[0].decode()
        part, off = text.split()
        bundle_at = int(off, 16)
        check(part == a.part, f'the bundle is looked for in {part} at {bundle_at:#x}')

    print('after the image (end %#x)' % image_end)
    f = d[-64:]
    if f[:4] == b'AVBf':
        _, _, orig, voff, vsize = struct.unpack_from('>IIQQQ', f, 4)
        check(orig == image_end, f'AVB footer: original_image_size {orig:#x} = the image end')
        check(voff == align(image_end, PAGE) and d[voff:voff + 4] == b'AVB0', f'vbmeta at {voff:#x} ({vsize} bytes), 4 KiB after the image')
        vb = d[voff:voff + vsize]
        auth, aux = struct.unpack_from('>QQ', vb, 12)
        alg = struct.unpack_from('>I', vb, 28)[0]
        flags = struct.unpack_from('>I', vb, 120)[0]
        doff, dsize = struct.unpack_from('>QQ', vb, 96)
        o = 256 + auth + doff
        while o < 256 + auth + doff + dsize:
            tag, nb = struct.unpack_from('>QQ', vb, o)
            if tag == 2:
                isz = struct.unpack_from('>Q', vb, o + 16)[0]
                halg = vb[o + 24:o + 56].split(b'\0')[0].decode()
                pnl, sl, dl = struct.unpack_from('>III', vb, o + 56)
                p = o + 132
                h = hashlib.new(halg)
                h.update(vb[p + pnl:p + pnl + sl])
                h.update(d[:isz])
                check(isz == image_end and h.digest() == vb[p + pnl + sl:p + pnl + sl + dl],
                      f'hash descriptor "{vb[p:p + pnl].decode()}" covers the image ({halg}; vbmeta algorithm {alg}, flags {flags})')
            o += 16 + nb
        tail_room = voff + vsize
    else:
        warn('no AVB footer (a --ram image): `fastboot boot` only')
        tail_room = image_end
    if bundle_at is not None and (len(d) < bundle_at + PAGE or d[bundle_at:bundle_at + 8] != b'HKDBNDL1') and rules & 0x100:
        warn('no bundle in this image: in a RAM test the loader reads boot_a as flashed, finds none, and Android starts')
    elif bundle_at is not None:
        bh = d[bundle_at:bundle_at + 88].ljust(88, b'\0')
        mg, size, digest, label, hsum = struct.unpack('<8sQ32s32sQ', bh)
        check(bundle_at >= align(tail_room, PAGE), f'bundle at {bundle_at:#x}, past the vbmeta')
        check(mg == b'HKDBNDL1' and hsum == fnv64(bh[:80]), 'bundle header: magic and sum')
        body = d[bundle_at + PAGE:bundle_at + PAGE + size]
        check(size <= 0x03F00000 and bundle_at + PAGE + size <= len(d) - PAGE, f'bundle {size} bytes, inside the partition, before the footer')
        check(hashlib.sha256(body).digest() == digest, 'bundle SHA-256 ' + digest.hex()[:16])
        bents = xnup(body)
        check(bents is not None and 'kernel' in [n for n, _, _ in bents],
              'bundle XNUP: ' + ', '.join(f'{n} ({s})' for n, _, s in (bents or [])) + f' -- "{label.split(chr(0).encode())[0].decode()}"')

    print("magiskboot's view")
    at = magisk_dtb_offset(slot)
    if at < 0:
        ok('no FDT inside the kernel slot: magiskboot keeps it one piece (no kernel_dtb split)')
    else:
        where = 'in the stock Image' if stock_k is not None and at < len(stock_k) else 'in what was added'
        warn(f'an FDT-like header at slot {at:#x} ({where}): magiskboot splits kernel_dtb there and joins it again on repack')
    added = [(0, 8), (0x40, tail_end)] + ([(len(stock_k), len(slot))] if stock_k is not None else [(fd_off, len(slot))])
    for name, pat in MAGISK_PATCHES.items():
        hits = [lo + i for lo, hi in added for i in _find_all(slot[lo:hi], pat)]
        if hits:
            warn(f'Magisk\'s "{name}" kernel hexpatch matches what was added, at {", ".join(hex(h) for h in hits[:4])}')
        else:
            ok(f'Magisk\'s "{name}" kernel hexpatch finds nothing in what was added')
    print(f'check: {fails} FAIL')
    sys.exit(1 if fails else 0)


def _find_all(buf, pat):
    i = buf.find(pat)
    while i >= 0:
        yield i
        i = buf.find(pat, i + 1)


if __name__ == '__main__':
    main()
