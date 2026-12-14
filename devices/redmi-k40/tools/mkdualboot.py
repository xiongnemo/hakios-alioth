#!/usr/bin/env python3
"""
boot_a for two systems: Android's own boot image, which starts Android as before -- and iOS once, when asked.

  mkdualboot.py --boot BOOT_A.img --fd SILICIUM_UEFI.fd --loader loader.efi --tail tail.bin -o OUT.img
                [--bundle IOS-PAYLOAD.bin] [--bundle-offset 0x4000000] [--part boot_a]
                [--key-rule] [--force-ios] [--usb] [--ram] [--label TEXT] [--manifest OUT.json]

What it makes (docs/alioth/dualboot.md; the layout follows Project-Aloha's DualBootKernelPatcher, MIT -- no code of it):
  - the boot image header (v3; v4 is accepted but untried on this phone's ABL) and its ramdisk (Magisk's) byte for
    byte, kernel_size the only field changed, the header's command line still empty;
  - the kernel slot: the stock Image with code0 = `b 0x40` and code1 = the original `b stext`, the tail
    (dualboot/build-tail.sh) at 0x40..0xfff -- checked to be empty in the stock Image -- then, past the Image, the
    Silicium FD and an XNUP container (loader.efi, a 128-byte "handoff" record the tail fills, a "bundle" entry
    naming where the iOS bundle is, "usb" with --usb). All of it stays below the Image's own image_size (its BSS,
    which ABL keeps free: the header's image_size is not raised), with 64 KiB left for the tail's stack;
  - the AVB footer as magiskboot leaves one (original_image_size = the image's end, the vbmeta blob right after it,
    4 KiB aligned) and, the vbmeta being unsigned, its hash descriptor as avbtool would (size, SHA-256 with its salt);
  - with --bundle: the iOS bundle (an XNUP container with the kernel, the root disk and the arguments, as
    work/wsl/build-ios-boot.sh makes ios-boot-payload.bin; loader.efi and usb entries are dropped) in boot_a's free
    space at --bundle-offset, behind a 4 KiB header with its size and SHA-256 that the loader checks.

The loader must be built with LOADER_BOOTPART=1 (build-loader.sh): the default loader would take a payload with no
kernel for an installed device's menu (flashboot.c). Checked by its "bootpart: v1" mark.

--force-ios: the tail ignores the signal (RAM test V4 only: NEVER flash it); the bundle's place is named, so without
--usb the loader looks for it in boot_a as flashed (read only), finds none and resets into Android. --key-rule: also iOS on a cold
vol-up + power boot. --ram: the image alone (no free space, footer or bundle), for `fastboot boot` when the
partition-sized file is too big to download.

Nothing here touches a phone. The output holds Xiaomi's and Google's binaries (and with --bundle Apple's):
write it outside the repository (work/out/dualboot/).
"""
import argparse, hashlib, json, os, struct, sys

PAGE = 4096
FD_BASE, FD_SIZE, PAYLOAD_BASE = 0x9FC00000, 0x300000, 0xF0000000
XNUP_MAX = 0x03FFF000                     # the boot shim's bound on what it copies to the payload window
BUNDLE_MAX = 0x03F00000                   # the 64 MiB window less the panic log's MiB (dualboot.h DB_BUNDLE_MAX)
TAIL_AT, TAIL_END = 0x40, 0x1000
STACK_ROOM = 0x10000
RULE_ALARM, RULE_KEY, RULE_FORCE_IOS = 0x1, 0x2, 0x100
PARAMS_MAGIC, HANDOFF_SIZE = b'HKDTAIL1', 128
BUNDLE_MAGIC, BUNDLE_HDR = b'HKDBNDL1', 4096
LOADER_MARK = b'bootpart: v1'
XNUP_MAGIC = 0x50554E58
CODE0 = 0x14000010                        # b 0x40


def die(msg):
    sys.exit('mkdualboot: ' + msg)


def align(n, a):
    return (n + a - 1) // a * a


def sha(b):
    return hashlib.sha256(b).hexdigest()


def branch(at, target):
    off = target - at
    if off % 4 or not -(1 << 27) <= off < (1 << 27):
        die(f'no branch from {at:#x} to {target:#x}')
    return 0x14000000 | ((off >> 2) & 0x3FFFFFF)


def branch_target(ins, at):
    if ins & 0xFC000000 != 0x14000000:
        return None
    imm = ins & 0x3FFFFFF
    if imm & 0x2000000:
        imm -= 1 << 26
    return at + imm * 4


def fnv64(b):
    h = 0xCBF29CE484222325
    for c in b:
        h = ((h ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def parse_boot(data):
    if data[:8] != b'ANDROID!':
        die('not an Android boot image')
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from('<4I', data, 8)
    version = struct.unpack_from('<I', data, 40)[0]
    if version not in (3, 4):
        die(f'boot image header v{version}: only v3 (as boot_a has) or v4')
    sig_size = struct.unpack_from('<I', data, 1580)[0] if version == 4 else 0
    ko = PAGE
    ro = ko + align(kernel_size, PAGE)
    so = ro + align(ramdisk_size, PAGE)
    end = so + align(sig_size, PAGE)
    if end > len(data):
        die('the boot image is cut short')
    return {'version': version, 'kernel': data[ko:ko + kernel_size], 'ramdisk': data[ro:ro + ramdisk_size],
            'sig': data[so:so + sig_size], 'header': data[:PAGE], 'end': end,
            'cmdline': data[44:44 + 1536].split(b'\0')[0]}


def parse_footer(data):
    f = data[-64:]
    if len(data) < 64 or f[:4] != b'AVBf':
        return None
    vmaj, vmin, orig, voff, vsize = struct.unpack_from('>IIQQQ', f, 4)
    if voff + vsize > len(data) - 64 or data[voff:voff + 4] != b'AVB0':
        die('an AVB footer whose vbmeta is not where it says')
    return {'major': vmaj, 'minor': vmin, 'orig': orig, 'voff': voff, 'vsize': vsize,
            'vbmeta': bytearray(data[voff:voff + vsize])}


def vbmeta_rehash(vb, image):
    """the hash descriptor of an unsigned vbmeta blob, for `image` (avbtool add_hash_footer's way); what was done"""
    auth_size, aux_size = struct.unpack_from('>QQ', vb, 12)
    alg = struct.unpack_from('>I', vb, 28)[0]
    doff, dsize = struct.unpack_from('>QQ', vb, 96)
    if alg != 0:
        return 'signed (algorithm %d): its hash descriptor left as it was' % alg
    aux = 256 + auth_size
    o, done = aux + doff, None
    while o < aux + doff + dsize:
        tag, nb = struct.unpack_from('>QQ', vb, o)
        if tag == 2:
            halg = vb[o + 24:o + 56].split(b'\0')[0].decode()
            pnl, sl, dl = struct.unpack_from('>III', vb, o + 56)
            p = o + 16 + 116
            salt = bytes(vb[p + pnl:p + pnl + sl])
            h = hashlib.new(halg)
            h.update(salt)
            h.update(image)
            if h.digest_size != dl:
                die('hash descriptor digest size')
            struct.pack_into('>Q', vb, o + 16, len(image))
            vb[p + pnl + sl:p + pnl + sl + dl] = h.digest()
            done = 'hash descriptor "%s": image_size %d, %s with its salt' % (vb[p:p + pnl].decode(), len(image), halg)
        o += 16 + nb
    return done or 'no hash descriptor'


def xnup_entries(blob, what):
    if len(blob) < 8 or struct.unpack_from('<I', blob, 0)[0] != XNUP_MAGIC:
        die(f'{what}: not an XNUP container')
    size = struct.unpack_from('<I', blob, 4)[0]
    if size + 8 > len(blob):
        die(f'{what}: cut short')
    out, o = [], 8
    while o + 24 <= 8 + size:
        name, n = struct.unpack_from('<16sI', blob, o)
        name = name.split(b'\0')[0].decode()
        if not name:
            break
        out.append((name, blob[o + 24:o + 24 + n]))
        o += 24 + align(n, 16)
    return out


def xnup(entries):
    body = b''.join(struct.pack('<16sII', n.encode(), len(d), 0) + d + b'\0' * (-len(d) % 16) for n, d in entries)
    body += b'\0' * 24
    return struct.pack('<II', XNUP_MAGIC, len(body)) + body


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[1])
    ap.add_argument('--boot', required=True, help="boot_a as read from the phone just before (partition-sized, with its AVB footer)")
    ap.add_argument('--fd', required=True, help='SILICIUM_UEFI.fd (prebuilt/)')
    ap.add_argument('--loader', required=True, help='loader.efi built with LOADER_BOOTPART=1')
    ap.add_argument('--tail', required=True, help='dualboot/build-tail.sh output')
    ap.add_argument('--bundle', help='the iOS payload (XNUP with kernel, ramdisk, cmdline)')
    ap.add_argument('--bundle-offset', type=lambda s: int(s, 0), default=0x4000000)
    ap.add_argument('--part', default='boot_a', help='the partition the image is for (the loader reads the bundle there)')
    ap.add_argument('--key-rule', action='store_true', help='also iOS on a cold vol-up + power boot')
    ap.add_argument('--force-ios', action='store_true', help='RAM test V4: iOS whatever the signal (never flash)')
    ap.add_argument('--usb', action='store_true', help="the loader's USB mode first (as alioth-xnu.img)")
    ap.add_argument('--ram', action='store_true', help='the image alone, for fastboot boot')
    ap.add_argument('--label', default='')
    ap.add_argument('--manifest')
    ap.add_argument('-o', '--output', required=True)
    a = ap.parse_args()

    data = open(a.boot, 'rb').read()
    boot = parse_boot(data)
    footer = parse_footer(data)
    K = boot['kernel']
    if boot['cmdline']:
        die('the header has a command line: the signal must come from ABL alone')
    if boot['version'] == 4:
        print('mkdualboot: WARNING: a v4 header -- this phone\'s ABL has no v4 support (untethered-signals-1214.md)')

    # the Image: raw arm64, no EFI stub, not patched already, 0x40..0x1000 empty, room below image_size
    if len(K) < TAIL_END + 64 or K[0x38:0x3C] != b'ARM\x64':
        die('the kernel is not a raw arm64 Image')
    code0, code1 = struct.unpack_from('<II', K, 0)
    image_size = struct.unpack_from('<Q', K, 16)[0]
    if code0 == CODE0:
        die('this Image is patched already: give the stock boot_a')
    if K[:2] == b'MZ' or code1 != 0:
        die('an EFI-stub Image (its PE header is at 0x40): not supported')
    stext = branch_target(code0, 0)
    if stext is None or not TAIL_END <= stext < len(K):
        die(f'code0 {code0:#010x} is not a branch into the Image')
    if any(K[TAIL_AT:TAIL_END]):
        first = next(i for i in range(TAIL_AT, TAIL_END) if K[i])
        die(f'the Image is not empty at {first:#x} (0x40..0x1000 must be padding): the tail needs another place')
    tail = bytearray(open(a.tail, 'rb').read())
    if TAIL_AT + len(tail) > TAIL_END:
        die('the tail is too big')
    hits = [i for i in range(0, len(tail) - 7, 8) if tail[i:i + 8] == PARAMS_MAGIC and (TAIL_AT + i) % 8 == 0]
    if len(hits) != 1 or tail.count(PARAMS_MAGIC) != 1:
        die('the tail has not exactly one parameter block')
    pblk = hits[0]
    fd = open(a.fd, 'rb').read()
    if len(fd) != FD_SIZE or branch_target(struct.unpack_from('<I', fd, 0)[0], 0) is None:
        die(f'the FD is not {FD_SIZE:#x} bytes starting with a branch')
    loader = open(a.loader, 'rb').read()
    if loader[:2] != b'MZ' or LOADER_MARK not in loader:
        die('loader.efi without the boot_a bundle path: build it with LOADER_BOOTPART=1')

    rules = RULE_ALARM | (RULE_KEY if a.key_rule else 0) | (RULE_FORCE_IOS if a.force_ios else 0)
    if a.force_ios and a.bundle:
        die('--force-ios is for RAM tests: no bundle with it')

    # the XNUP of the slot: loader first (the UEFI's hook loads it), the handoff record, where the bundle is
    entries = [('loader.efi', loader), ('handoff', bytes(HANDOFF_SIZE))]
    if a.bundle or a.force_ios:
        # (--force-ios: the place only -- in a RAM test the loader reads boot_a as flashed, finds no bundle there, says
        # so and resets into Android: the UFS read is tested without anything written)
        if a.bundle_offset % PAGE:
            die('the bundle offset must be 4 KiB aligned')
        entries.append(('bundle', f'{a.part} {a.bundle_offset:x}'.encode() + b'\0'))
    if a.usb:
        entries.append(('usb', b'1\0'))
    slot_x = xnup(entries)
    handoff_off = 8 + 24 + align(len(loader), 16) + 24
    assert slot_x[handoff_off - 24:handoff_off - 24 + 7] == b'handoff'
    slot_x += b'\0' * (-len(slot_x) % 16)
    if len(slot_x) > XNUP_MAX:
        die('the XNUP container is too big')

    # the kernel slot
    k = bytearray(K)
    struct.pack_into('<II', k, 0, CODE0, branch(4, stext))
    fd_off = align(len(k), PAGE)
    xnup_off = align(fd_off + len(fd), 16)
    slot_end = xnup_off + len(slot_x)
    stack_off = image_size & ~15
    if slot_end + STACK_ROOM > image_size:
        die(f'the slot would end at {slot_end:#x}: past image_size {image_size:#x} less the stack')
    struct.pack_into('<8sII9Q', tail, pblk, PARAMS_MAGIC, 1, rules, fd_off, len(fd), FD_BASE, xnup_off,
                     len(slot_x), PAYLOAD_BASE, handoff_off, stack_off, image_size)
    k[TAIL_AT:TAIL_AT + len(tail)] = tail
    k += b'\0' * (fd_off - len(k)) + fd
    k += b'\0' * (xnup_off - len(k)) + slot_x

    # the boot image: the header with the new kernel_size, the ramdisk (and v4's signature) as they were
    hdr = bytearray(boot['header'])
    struct.pack_into('<I', hdr, 8, len(k))
    img = bytes(hdr) + bytes(k) + b'\0' * (-len(k) % PAGE)
    img += boot['ramdisk'] + b'\0' * (-len(boot['ramdisk']) % PAGE)
    if boot['sig']:
        img += boot['sig'] + b'\0' * (-len(boot['sig']) % PAGE)
    image_end = len(img)

    man = {'input': {'file': os.path.basename(a.boot), 'size': len(data), 'sha256': sha(data)},
           'header_version': boot['version'], 'rules': rules, 'part': a.part,
           'kernel_slot': {'offset': PAGE, 'size': len(k), 'stock_image': len(K), 'image_size': image_size,
                           'stext': stext, 'tail': [TAIL_AT, len(tail)], 'params_at': TAIL_AT + pblk,
                           'fd': [fd_off, len(fd), FD_BASE], 'xnup': [xnup_off, len(slot_x), PAYLOAD_BASE],
                           'handoff_off': handoff_off, 'stack_top': stack_off},
           'ramdisk': {'offset': PAGE + align(len(k), PAGE), 'size': len(boot['ramdisk'])},
           'image_end': image_end, 'xnup_entries': [n for n, _ in entries]}
    out = bytearray(img)
    if not a.ram:
        if footer is None:
            if a.bundle:
                die('the input has no AVB footer, so no partition size: give the partition-sized boot_a for --bundle')
            print('mkdualboot: the input has no AVB footer: the image alone is written')
        else:
            part_size = len(data)
            vb = footer['vbmeta']
            man['avb'] = {'descriptor': vbmeta_rehash(vb, img), 'vbmeta': [align(image_end, PAGE), len(vb)]}
            voff = align(image_end, PAGE)
            out += b'\0' * (voff - len(out)) + vb
            room_from = align(len(out), PAGE)
            if a.bundle:
                bx = xnup_entries(open(a.bundle, 'rb').read(), 'the bundle')
                bx = [(n, d) for n, d in bx if n not in ('loader.efi', 'usb', 'handoff', 'bundle')]
                if 'kernel' not in [n for n, _ in bx]:
                    die('the bundle has no kernel')
                bb = xnup(bx)
                bb += b'\0' * (-len(bb) % 16)
                if len(bb) > BUNDLE_MAX:
                    die(f'the bundle is {len(bb)} bytes: more than the payload window takes ({BUNDLE_MAX})')
                if a.bundle_offset < room_from or a.bundle_offset + BUNDLE_HDR + len(bb) > part_size - PAGE:
                    die(f'the bundle does not fit between {room_from:#x} and the footer')
                label = (a.label or 'iOS').encode()[:31]
                bh = struct.pack('<8sQ32s32s', BUNDLE_MAGIC, len(bb), hashlib.sha256(bb).digest(), label)
                bh += struct.pack('<Q', fnv64(bh))
                out += b'\0' * (a.bundle_offset - len(out)) + bh + b'\0' * (BUNDLE_HDR - len(bh)) + bb
                man['bundle'] = {'offset': a.bundle_offset, 'size': len(bb), 'sha256': sha(bb),
                                 'entries': [n for n, _ in bx], 'label': label.decode()}
            if len(out) > part_size - 64:
                die('the image does not fit the partition')
            out += b'\0' * (part_size - 64 - len(out))
            out += b'AVBf' + struct.pack('>IIQQQ', footer['major'], footer['minor'], image_end, voff, len(vb))
            out += b'\0' * (part_size - len(out))
    elif a.bundle:
        die('--ram has no free space for the bundle')
    open(a.output, 'wb').write(out)
    man['output'] = {'file': os.path.basename(a.output), 'size': len(out), 'sha256': sha(out)}
    if a.manifest:
        with open(a.manifest, 'w') as f:
            json.dump(man, f, indent=1)
    ks = man['kernel_slot']
    print(f'mkdualboot: {a.output}: {len(out)} bytes, sha256 {sha(out)[:16]} (input {sha(data)[:16]})')
    print(f'  rules {rules:#x}{" FORCED iOS: RAM test only, never flash" if a.force_ios else ""}; '
          f'kernel slot {len(k):#x} at {PAGE:#x} (Image {len(K):#x}, image_size {image_size:#x}): '
          f'tail 0x40+{len(tail)}, FD {fd_off:#x}, XNUP {xnup_off:#x}+{len(slot_x):#x} '
          f'({",".join(n for n, _ in entries)}), stack top {stack_off:#x}')
    print(f'  ramdisk {man["ramdisk"]["offset"]:#x}+{len(boot["ramdisk"]):#x}, image end {image_end:#x}'
          + (f', vbmeta {man["avb"]["vbmeta"][0]:#x}' if 'avb' in man else '')
          + (f', bundle {a.bundle_offset:#x}+{man["bundle"]["size"]:#x}' if 'bundle' in man else ''))


if __name__ == '__main__':
    main()
