#!/usr/bin/env python3
"""The metallibs (MTLB containers) carved out of a Flutter app's IPA: Impeller embeds its shader libraries in the
Flutter framework's binary. Each is named after the member and the offset it was found at (Flutter-007e3cb0.metallib).
usage: flutter-metallibs.py APP.ipa OUTDIR"""
import pathlib
import struct
import sys
import zipfile

ipa, out = sys.argv[1], pathlib.Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)
n = 0
with zipfile.ZipFile(ipa) as z:
    for name in z.namelist():
        if not (name.endswith('/Flutter') or name.endswith('.metallib') or name.endswith('/App')):
            continue
        data = z.read(name)
        at = 0
        while True:
            i = data.find(b'MTLB', at)
            if i < 0:
                break
            # header: 'MTLB', u16 platform, u16 version ..., at +16 a u64 file size
            if i + 24 <= len(data):
                size = struct.unpack_from('<Q', data, i + 16)[0]
                if 64 < size <= len(data) - i:
                    p = out / f'{pathlib.Path(name).name}-{i:08x}.metallib'
                    p.write_bytes(data[i:i + size])
                    print(f'{name} +0x{i:x}: {size} bytes -> {p.name}')
                    n += 1
                    at = i + size
                    continue
            at = i + 4
print(f'{n} metallibs')
sys.exit(0 if n else 1)
