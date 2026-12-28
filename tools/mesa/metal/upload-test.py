#!/usr/bin/env python3
"""Test private setBytes allocation with dirty pages, no GPU or SDK."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
src = (here.parents[2] / 'devices/redmi-k40/overlays/userland/src/alioth_metal.m').read_text()
public = src[src.index('- (id)newBufferWithLength:'):src.index('- (id)newBufferWithBytes:')]
assert 'alioth_zero_new()' in public and 'memset([buffer contents], 0, length)' in public
assert 'alioth_upload_once_enabled = alioth_process_select(args, getprogname(), "metal_upload_once=") &&' in src
commit = src[src.index('- (void)commit\n{'):src.index('- (void)aliothYCbCrRefresh\n{')]
assert commit.index('alioth_upload_tail(') < commit.index('__atomic_store_n(&_committed, YES, __ATOMIC_RELEASE)')
assert '__atomic_load_n(&_committed, __ATOMIC_ACQUIRE)' in src
upload = src[src.index('- (id)aliothUpload:', src.index('alioth_upload_area(size_t')):]
assert upload.index('alioth_upload_tail(') < upload.index('_uploadBase = (char *)[made contents]')
assert 'alioth_upload_once_enabled && _committed' in upload
assert 'initWithDevice:device gpu:IO_OBJECT_NULL length:size]' in upload

code = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static size_t zeroed = 0;
static void count_zero(void *p, int val, size_t n)
{
    assert(!val);
    memset(p, val, n);
    zeroed += n;
}
#define memset count_zero
'''
start = src.index('static size_t\nalioth_upload_area(')
code += src[start:src.index('\n}', src.index('alioth_upload_tail(', start))+2]
code += r'''
#undef memset
static char actual[524288], eager[sizeof actual];
static size_t capacity, used, payload;
static unsigned areas;

static void seal(void)
{
    if (!capacity) return;
    alioth_upload_tail(actual, used, capacity);
    assert(!memcmp(actual, eager, capacity));
    assert(zeroed + payload == capacity);
    printf("%zu B area, %zu B zeroed, %zu B duplicate stores avoided\n", capacity, zeroed, payload);
    ++areas;
}

static void add(size_t n, int null)
{
    static char bytes[131072];
    size_t at;
    size_t size = alioth_upload_area(used, capacity, n, &at);
    assert(size && size <= sizeof actual && n <= sizeof bytes);
    size_t expected = (used + 255) & ~(size_t)255;
    if (!capacity || expected + n > capacity) {
        seal();
        size_t grown = capacity ? 2 * capacity : 65536;
        while (grown < n) grown *= 2;
        assert(size == grown && at == 0);
        memset(actual, 0x53, size); /* a recycled allocation */
        memset(eager, 0, size);     /* reference */
        capacity = size;
        used = payload = zeroed = 0;
    } else {
        assert(size == capacity && at == expected);
    }
    for (size_t i=0; i<n; i++) bytes[i] = (char)(i + at/256 + 1);
    alioth_upload_write(actual, used, at, null ? NULL : bytes, n);
    if (!null) {
        memcpy(eager + at, bytes, n);
        payload += n;
    }
    memset(bytes, 0x99, n); /* caller reuses its storage before commit */
    used = at + n;
    assert(!memcmp(actual, eager, used));
}
int main(void)
{
    size_t at;
    assert(!alioth_upload_area(5, 4, 2, &at));
    assert(!alioth_upload_area(3, 65536, SIZE_MAX, &at));
    assert(!alioth_upload_area(0, 0, UINT32_MAX, &at));
    assert(!alioth_upload_area(1ULL<<31, 1ULL<<31, 1, &at));
    assert(alioth_upload_area(0, 0, 65537, &at) == 131072 && at == 0);
    add(7, 0);
    add(0, 1);
    add(255, 1);
    add(513, 0);
    add(65536, 0); /* old tail cleared on rollover */
    add(65536, 0); /* exact fit */
    for (unsigned i=0;i<169;i++) add((i*37)%512+1, i%17 == 0);
    seal();
    assert(areas == 3);
    puts("upload: eager bytes and offsets matched, one write per byte");
}
'''
with tempfile.TemporaryDirectory() as d:
    binary = str(Path(d)/'test')
    subprocess.run(shlex.split(os.getenv('CC', 'cc')) +
                   ['-Wall', '-Wextra', '-Werror', '-std=c11', '-x', 'c', '-', '-o', binary],
                   input=code, text=True, check=True)
    subprocess.run([binary], check=True)
