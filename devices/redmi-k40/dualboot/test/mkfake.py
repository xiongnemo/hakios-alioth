#!/usr/bin/env python3
"""
Made-up inputs for the dual-boot tests, nothing of anyone's: a v3 boot image (a raw arm64 Image with an empty
0x40..0x1000, a ramdisk, an unsigned AVB footer as avbtool makes one) in a 32 MiB "partition", an FD-sized firmware,
a loader with the bootpart mark, an iOS bundle, and broken variants mkdualboot must refuse.

  mkfake.py DIR
"""
import hashlib, os, random, struct, sys

PAGE = 4096
D = sys.argv[1]
os.makedirs(D, exist_ok=True)
rnd = random.Random(1214)


def noise(n):
    return rnd.randbytes(n)


def put(name, data):
    open(os.path.join(D, name), 'wb').write(data)


def image(stext=0x200000, size=0x300000, image_size=0x800000, dirty=None):
    h = struct.pack('<IIQQQQQQ4sI', 0x14000000 | (stext >> 2), 0, 0x80000, image_size, 0xA, 0, 0, 0, b'ARM\x64', 0)
    body = bytearray(h + bytes(0x1000 - 64) + noise(size - 0x1000))
    if dirty is not None:
        body[dirty] = 0x5A
    return bytes(body)


def vbmeta(image_bytes):
    salt = noise(32)
    name = b'boot'
    digest = hashlib.sha256(salt + image_bytes).digest()
    fixed = struct.pack('>Q32sIIII60s', len(image_bytes), b'sha256', len(name), len(salt), len(digest), 0, b'')
    payload = fixed + name + salt + digest
    payload += b'\0' * (-len(payload) % 8)
    desc = struct.pack('>QQ', 2, len(payload)) + payload
    aux = desc + b'\0' * (-len(desc) % 64)
    hdr = struct.pack('>4sIIQQIQQQQQQQQQQQII48s', b'AVB0', 1, 0, 0, len(aux), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                      len(desc), 0, 0, 0, b'avbtool 1.4.0')
    hdr += b'\0' * (256 - len(hdr))
    return hdr + aux


def boot(kernel, part_size=32 << 20, footer=True):
    ramdisk = noise(100000)
    hdr = struct.pack('<8sIIII4II', b'ANDROID!', len(kernel), len(ramdisk), 0x220001AB, 1580, 0, 0, 0, 0, 3)
    hdr += b'\0' * (PAGE - len(hdr))
    img = hdr + kernel + b'\0' * (-len(kernel) % PAGE) + ramdisk + b'\0' * (-len(ramdisk) % PAGE)
    if not footer:
        return img
    vb = vbmeta(img)
    out = img + vb
    out += b'\0' * (part_size - 64 - len(out))
    return out + b'AVBf' + struct.pack('>IIQQQ', 1, 0, len(img), len(img), len(vb)) + bytes(28)


def xnup(entries):
    body = b''.join(struct.pack('<16sII', n.encode(), len(d), 0) + d + b'\0' * (-len(d) % 16) for n, d in entries)
    body += b'\0' * 24
    return struct.pack('<II', 0x50554E58, len(body)) + body


put('boot.img', boot(image()))
put('boot-dirty.img', boot(image(dirty=0x800)))                 # something at 0x800: not padding
put('boot-small.img', boot(image(image_size=0x400000)))        # no room below image_size
put('boot-efi.img', boot(b'MZ' + image()[2:]))                 # an EFI stub's "MZ"
put('fd.bin', struct.pack('<I', 0x14000400) + noise(0x300000 - 4))
put('loader.efi', b'MZ' + noise(70000) + b'bootpart: v1\0' + noise(70000))
put('loader-old.efi', b'MZ' + noise(140000))
put('bundle.bin', xnup([('loader.efi', noise(1000)), ('kernel', noise(2 << 20)), ('ramdisk', noise(4 << 20)),
                        ('cmdline', b'test=1\0')]))
put('bundle-nokernel.bin', xnup([('ramdisk', noise(1000))]))
print(f'mkfake: {D}')
