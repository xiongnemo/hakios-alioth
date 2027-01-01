#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The H.264 encoder (overlays/userland/src/avc_core.h with openh264) on this machine: built, run, and what it coded decoded by
ffmpeg where there is one. Needs a C++ compiler and the network once (tools/mk-openh264.sh).   python3 test-avc.py [STREAM.h264]"""
import os, pathlib, shutil, subprocess, sys, tempfile
here = pathlib.Path(__file__).resolve().parent
root = here.parents[2]
build = pathlib.Path(os.environ.get('OPENH264_BUILD', root / 'xnu-deps/build/openh264'))
subprocess.run(['bash', root / 'tools/mk-openh264.sh'], env=dict(os.environ, HOST='1', OPENH264_BUILD=str(build)), check=True)
with tempfile.TemporaryDirectory() as tmp:
    stream = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(tmp) / 'a.h264'
    api = next(build.glob('openh264-*/codec/api/wels'))
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-g', '-fsanitize=address,undefined', f'-I{api}',
                    here / 'test-avc.c', build / 'host/libopenh264.a', '-lstdc++', '-lm', '-lpthread', '-o', f'{tmp}/t'], check=True)
    subprocess.run([f'{tmp}/t', stream], check=True)
    if not shutil.which('ffmpeg'):
        print('test-avc: no ffmpeg here, the stream is not decoded'); sys.exit()
    w, h = 720, 1558
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-f', 'h264', '-i', stream, '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-'], check=True, capture_output=True).stdout
    size = w * h * 3 // 2
    assert len(raw) == 90 * size, 'not ninety pictures'
    for n in range(90):
        f = raw[n * size:(n + 1) * size]
        for bar in range(8):
            x, y = (2 * bar + 1) * w // 16, 100
            got = f[y * w + x], f[w * h + y // 2 * (w // 2) + x // 2], f[w * h * 5 // 4 + y // 2 * (w // 2) + x // 2]
            assert all(abs(a - b) <= 4 for a, b in zip(got, (40 + 20 * bar, 60 + 18 * bar, 200 - 18 * bar))), (n, bar, got)
        assert abs(f[(h // 2 + 16) * w + 8 * n % (w - 32) + 16] - 235) <= 8, (n, 'the square')
    print('test-avc: ninety pictures decoded, each as it was painted')
