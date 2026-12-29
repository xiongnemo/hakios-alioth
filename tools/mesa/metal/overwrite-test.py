#!/usr/bin/env python3
"""Check the K40 mirror overwrite path with a byte-backed blit API. No SDK."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[3]
path = root / "devices/redmi-k40/overlays/userland/src/alioth_metal.m"
source = (Path(sys.argv[1]) if len(sys.argv) > 1 else path).read_text()


def body(header):
    start = source.index(header + "\n{") + len(header)
    block = source[start:source.index("\n}", start) + 2]
    return re.sub(r'(?<!->)\b(_[A-Za-z]+)\b', r'self->\1', block)


# Run this same test on the previous driver. Its real upload runs and the
# positive case must fail on the number of bytes copied from the caller.
new = "aliothOverwriteMirror:" in source
start = source.index("- (void)aliothMirrorsIn\n{")
end = source.index("- (void)aliothMirrorsBack:", start)
stage = source[start:end]
if new:
    assert (stage.index("alioth_mirror_settle(") < stage.index("aliothOverwriteMirror:item")
            < stage.index("!_mirrorBlitDone && pass < 2") < stage.index("aliothMirrorSerials"))
    assert "if (!_mirrorBlitDone && ![self runBlit:item" in source
    assert "alioth_blit_overwrite = alioth_overwrite_option(args)" in source
    assert "aliothMirrorNote:((AliothMetalBlit *)item)->destination written:YES" in source
    guard = stage[stage.index("if (alioth_blit_overwrite"):stage.index("/* (buffers before")]
    guard = (guard.replace("[_work count]", "items")
             .replace("[_work objectAtIndex:0]", "b")
             .replace("[(AliothMetalBuffer *)_mirrorUses[0] aliothOverwriteMirror:item]",
                      "overwrite(_mirrorUses[0], item)"))

code = r'''
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define YES 1
#define NO 0
#define BOOL int
#define RW_ONCE(...) ((void)0)
#define RW_AGAIN(...) ((void)0)
#define alioth_stat(...) ((void)0)
#define CFSetGetCount(s) (*(s))
#define object_getClass(p) ((p) ? (p)->tag : 0)
#define ALIOTH_BLIT_FILL 1
#define ALIOTH_BLIT_BUFFER_TO_BUFFER 2
enum { BUFFER = 3, BLIT = 4 };
typedef struct {
    int tag, _owner, _managed, _mirrorSkippedUpload, *_mirrorTextures;
    size_t _length, _dirtyFrom, _dirtyTo;
    unsigned char *_contents, *_caller, *_mesa;
} AliothMetalBuffer;
typedef struct {
    int tag, kind;
    AliothMetalBuffer *destination, *source;
    size_t destinationOffset, sourceOffset, length;
    unsigned char value;
} AliothMetalBlit, *id;

static int reject, fail_wait, writes, checked;
static size_t bytes[8];
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed: %s\n", #x); exit(1); } } while (0)
static void alioth_mirror_count(int slot, size_t count) { bytes[slot] += count; }
static int wait_for(void *dst, unsigned flags, char *reason, size_t n) { return fail_wait; }
static int fill(unsigned char *dst, size_t i, size_t len, unsigned char value, char *reason, size_t n) {
    if (reject) return -1;
    CHECK(i + len <= 64);
    memset(dst+i, value, len); writes++; return 0;
}
static int copy(unsigned char *dst, size_t i, unsigned char *src, size_t j, size_t len, char *reason, size_t n) {
    if (reject) return -1;
    CHECK(i + len <= 64 && j + len <= 96);
    memcpy(dst+i, src+j, len); writes++; return 0;
}
static struct {
    __typeof__(&fill) buffer_fill;
    __typeof__(&copy) buffer_copy;
    __typeof__(&wait_for) buffer_wait;
} mesa = {fill, copy, wait_for};
'''
code += "static void upload(AliothMetalBuffer *self)" + body("- (void)aliothMirrorUpload")
code += "\nstatic void back(AliothMetalBuffer *self, int wait)" + body("- (void)aliothMirrorCopyBack:(BOOL)wait")
if new:
    code += "\nstatic BOOL enabled(const char *args)" + body("alioth_overwrite_option(const char *args)")
    code += "\nstatic BOOL overwrite(AliothMetalBuffer *self, AliothMetalBlit *b)"
    code += body("- (BOOL)aliothOverwriteMirror:(AliothMetalBlit *)b")

code += r'''
static int attempt(int alioth_blit_overwrite, int items, int _mirrorCount, int _mirrorSync,
                   int written, AliothMetalBuffer *dst, AliothMetalBlit *b) {
    int _mirrorBlitDone = 0, _mirrorWrites[] = {written};
    AliothMetalBuffer *_mirrorUses[] = {dst};
'''
if new:
    code += guard
else:
    code += '(void)_mirrorWrites; (void)_mirrorUses;'
code += r'''
    if (!_mirrorBlitDone) upload(dst);
    return _mirrorBlitDone;
}
int main(void) {
    unsigned char page[66], gpu[64], from[96];
    unsigned char *caller = page+1;
    int views = 0;
    AliothMetalBuffer d = {BUFFER, 1, 0, 0, &views, 64, 0, 64, gpu, caller, gpu};
    AliothMetalBuffer s = {BUFFER, 1, 0, 0, NULL, 96, 0, 96, from, NULL, from};
    AliothMetalBlit b = {BLIT, ALIOTH_BLIT_FILL, &d, NULL, 0, 0, 64, 0xa6};
    memset(gpu, 0xe3, 64); memset(page, 0x44, 66);
    for (int i=0; i<96; ++i) from[i] = i;
    #define TRY attempt(1,1,1,0,1,&d,&b)
    #define REFUSE(expr) do { int was = writes; CHECK(!(expr)); CHECK(writes == was); checked++; } while(0)
    REFUSE(attempt(0,1,1,0,1,&d,&b));
    CHECK(bytes[2] == 64 && !memcmp(gpu, caller, 64));
    bytes[2] = 0; int done = TRY;
    CHECK(bytes[2] == 0 && done && writes == 1 && bytes[6] == 64);
    CHECK(caller[0] == 0x44 && bytes[4] == 0);
    back(&d,0);
    CHECK(bytes[4] == 64 && page[0] == 0x44 && page[65] == 0x44);
    for (int i=0; i<64; ++i) CHECK(caller[i] == 0xa6);
    checked++;
    b.kind = ALIOTH_BLIT_BUFFER_TO_BUFFER; b.source = &s; b.sourceOffset = 32;
    CHECK(TRY && writes == 2 && bytes[6] == 128 && caller[0] == 0xa6);
    back(&d,1); CHECK(!memcmp(caller, from+32, 64)); checked++;
    CHECK(TRY); fail_wait = 1; memset(gpu, 0xae, 64); back(&d,1);
    CHECK(!memcmp(caller, from+32, 64)); fail_wait = 0; checked++;
    reject = 1; REFUSE(TRY); reject = 0;
    CHECK(!memcmp(gpu, caller, 64) && !d._mirrorSkippedUpload);
    REFUSE(attempt(1,2,1,0,1,&d,&b));
    REFUSE(attempt(1,1,2,0,1,&d,&b));
    REFUSE(attempt(1,1,1,1,1,&d,&b));
    REFUSE(attempt(1,1,1,0,0,&d,&b));
    #define DENY(field, value) do { __typeof__(field) old = field; field = value; REFUSE(TRY); field = old; } while(0)
    DENY(b.kind, 99); DENY(b.tag, 0); DENY(d.tag, 0); DENY(s.tag, 0);
    DENY(s._owner, 2); DENY(b.source, &d); DENY(b.source, NULL);
    DENY(s._mesa, gpu); DENY(s._mesa, NULL); DENY(s._caller, caller);
    DENY(s._contents, caller); DENY(d._mesa, NULL);
    /* The caller spans [96,160). A 96-byte source may abut either end. */
    unsigned char mappings[256] = {0};
    d._caller = mappings + 96;
    DENY(s._contents, mappings + 1);       /* source ends one byte inside */
    DENY(s._contents, mappings + 159);     /* source starts one byte inside */
    DENY(s._contents, NULL);
    s._contents = mappings;
    DENY(s._length, SIZE_MAX);
    CHECK(TRY); checked++;
    s._contents = mappings + 160;
    CHECK(TRY); checked++;
    s._contents = from;
    d._caller = caller;
    DENY(views, 1); DENY(d._mirrorTextures, NULL);
    DENY(b.destination, &s); DENY(b.destinationOffset, 1);
    DENY(b.sourceOffset, 33); DENY(b.sourceOffset, SIZE_MAX);
    DENY(b.length, 63); DENY(b.length, 0); DENY(b.length, SIZE_MAX);
    DENY(mesa.buffer_wait, NULL); DENY(mesa.buffer_copy, NULL);
    b.kind = ALIOTH_BLIT_FILL; b.source = NULL;
    DENY(mesa.buffer_fill, NULL); DENY(b.source, &s);
    reject = 1; REFUSE(TRY); reject = 0;
    b.length = 63; caller[63] = 0x6b; gpu[63] = 0x00;
    REFUSE(TRY); CHECK(!fill(gpu,0,b.length,b.value,NULL,0)); back(&d,0);
    CHECK(caller[62] == 0xa6 && caller[63] == 0x6b); b.length = 64;
    d._dirtyFrom = 17; d._dirtyTo = 19; d._managed = 1; bytes[2] = 0;
    REFUSE(TRY); CHECK(bytes[2] == 2 && d._dirtyTo == 0);
'''
if new:
    code += r'''
    CHECK(!enabled("") && !enabled("   ") && !enabled("xmetal_blit_overwrite=1"));
    CHECK(!enabled("metal_blit_overwrite=11") && !enabled("metal_blit_overwrite=0"));
    CHECK(enabled("metal_blit_overwrite=1") && enabled("a  metal_blit_overwrite=1 b"));
    checked++;
'''
code += r'''
    printf("mirror overwrite: %d passed, 0 failed\n",checked);
}
'''
code = code.replace("[AliothMetalBuffer class]", "BUFFER").replace("[AliothMetalBlit class]", "BLIT")
with tempfile.TemporaryDirectory() as directory:
    binary = Path(directory) / "check"
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run(cc + ["-std=gnu11", "-Wall", "-Werror", "-x", "c", "-", "-o", binary],
                   input=code, text=True, check=True)
    raise SystemExit(subprocess.run([binary]).returncode)
