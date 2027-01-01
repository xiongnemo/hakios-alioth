#!/usr/bin/env python3
"""Test the K40 init switch, replayd rate/size policy and native callback observers on the host."""
import os
from pathlib import Path
import plistlib
import shutil
import sys
import subprocess
import tempfile

device = Path(__file__).resolve().parents[1]
overlay = device / 'overlays/userland'
init = (overlay / 'src/init.c').read_text()
rate = (overlay / 'src/inject_replay.c').read_text()
build = (overlay / 'build.sh').read_text()
key = 'wirelessdisplay_max_count'
stock = device.parents[1] / 'userland/var/mobile/Library/Preferences/com.apple.coremedia.plist'
assert init.index('restore_var();') < init.index('configure_inject();') < init.index('run_rc(in_image("/etc/rc"));')
assert build.count('src/inject_replay.c') == 1 and 'cp obj/libhakios.replay.dylib root/lib/' in build
assert 'screenCaptureControllerWithSize:minIntervalBetweenFrames:' in rate


def function(src, name):
    pos = src.index('\n' + name + '(')
    return src[src.rindex('\nstatic ', 0, pos):src.index('\n}', pos) + 2]


harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
typedef struct { double width, height; } CGSize;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
#define kCMTimeFlags_Valid 1
#define CMTIME_IS_NUMERIC(t) (((t).flags & 29) == 1)
static const char *arg;
static int var_kept, fail;
static char conf_sent[4096];
static const char *boot_arg(const char *name) {
    assert(!strcmp(name, "replay_display"));
    return arg;
}
static const char *in_image(const char *p) { assert(*p == '/'); return p + 1; }
static int mobile_stat(const char *p, struct stat *st) {
    if (lstat(p, st)) return -1;
    st->st_uid = st->st_gid = 501;
    return 0;
}
static int mobile_owner(const char *p, int u, int g) {
    assert(strstr(p, ".tmp") && u == 501 && g == 501);
    return 0;
}
static int send_list(const char *key, void *a, void *b, const void *v, size_t n) {
    assert(!a && !b && !strcmp(key, "kern.exec_inject"));
    assert(n <= sizeof(conf_sent) && n == strlen(v)+1);
    memcpy(conf_sent, v, n);
    return fail;
}
#define lstat mobile_stat
#define chown mobile_owner
#define sysctlbyname send_list
'''
harness += function(init, 'read_whole') + '\n'
# Only the scratch directory is writable. No absolute /private/var path reaches libc.
harness += init[init.index('#define REPLAY_PREF '):init.index('\n}', init.index('\nconfigure_inject(')) + 2].replace(
    '"/private/var/', '"data/')
harness += function(rate, 'replay_size') + function(rate, 'replay_interval')
harness += r'''
int main(int argc, char **argv) {
    assert(argc == 5);
    arg = argv[1][0] ? argv[1] : NULL;
    fail = atoi(argv[2]);
    var_kept = atoi(argv[3]);
    configure_inject();
    assert(!!strstr(conf_sent, ";/redwood/lib/libhakios.replay.dylib replayd backboardd mediaserverd") == atoi(argv[4]));
    if (!atoi(argv[4])) assert(!strstr(conf_sent, "libhakios.replay.dylib"));
    assert(!strncmp(conf_sent, "base", 4));
    CGSize a = replay_size((CGSize){1080, 2400}), b = replay_size((CGSize){2400, 1080});
    assert(a.width == 720 && a.height == 1600 && b.width == 1600 && b.height == 720);
    a = replay_size((CGSize){886.7,1920});
    assert(a.width == 720 && a.height == 1558);
    a = replay_size((CGSize){480,640});
    assert(a.width == 480 && a.height == 640);
    a = replay_size((CGSize){0,1920});
    assert(a.width == 0 && a.height == 1920);
    CMTime t = replay_interval((CMTime){1,60,1,0});
    assert(t.timescale == 30 && t.value == 1);
    t = replay_interval((CMTime){1,24,1,0});
    assert(t.timescale == 24);
    assert(replay_interval((CMTime){1,60,0,0}).timescale == 60);
    assert(replay_interval((CMTime){INT64_MAX,60,1,0}).value == INT64_MAX);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    base = root / 'var/mobile/Library/Preferences' / stock.name
    base.parent.mkdir(parents=True)
    shutil.copyfile(stock, base)
    (root / 'root/etc').mkdir(parents=True)
    # Generate exactly what the build puts in /etc.
    first = build.index('\tcp var/mobile/Library/Preferences/com.apple.coremedia.plist')
    last = build.index('\n', build.index('\tgrep -q ', first))
    subprocess.run(['bash', '-ec', build[first:last]], cwd=root, check=True)
    (root / 'root/etc').rename(root / 'etc')
    before, after = [(root / 'etc' / ('replay.' + name)).read_bytes() for name in ('off', 'on')]
    assert before == stock.read_bytes() and plistlib.loads(before)[key] == 0
    assert plistlib.loads(after) == dict(plistlib.loads(before), **{key: 1})
    (root / 'data/mobile/Library/Preferences').mkdir(parents=True)
    lib = root / 'lib/libhakios.replay.dylib'
    lib.parent.mkdir()
    dest = root / 'data/mobile/Library/Preferences' / stock.name
    conf = root / 'etc/inject.conf'
    (root / 'test.c').write_text(harness)
    cc = [os.environ.get('CC', 'cc'), '-Wall', '-Wextra', '-Werror']
    subprocess.run([*cc, 'test.c', '-o', 'test'], cwd=root, check=True)
    trace = device / 'tools/test-replay-trace.c'
    subprocess.run([*cc, '-std=c11', '-pthread', trace, '-o', 'trace'], cwd=root, check=True)
    subprocess.run(['./trace'], cwd=root, check=True)
    copy = device / 'tools/test-replay-copy.c'
    subprocess.run([*cc, '-std=c11', '-pthread', copy, *([] if sys.platform == 'darwin' else ['-ldl']), '-o', 'copy'], cwd=root, check=True)
    subprocess.run(['./copy'], cwd=root, check=True)
    count = 0

    def run(arg, expected, injected=False, fail=False, kept=True):
        global count
        subprocess.run(['./test', arg, str(int(fail)), str(int(kept)), str(int(injected))],
                       cwd=root, check=True, stdout=subprocess.DEVNULL)
        assert dest.read_bytes() == expected
        count += 1

    dest.write_bytes(before)
    conf.write_text('base\n')
    run('1', before)  # missing library
    lib.touch()
    orig = dest.stat().st_ino
    for a in ('0', '10', 'true'):
        run(a, before)
    assert dest.stat().st_ino == orig
    run('', after, True, kept=False)  # the default
    first = dest.stat().st_ino
    run('1', after, True)
    assert dest.stat().st_ino == first
    run('0', before)
    run('1', before, True, fail=True)  # failed kernel configuration rolls back
    conf.write_text('base' + 'a' * 4088)
    run('1', before)
    conf.write_text('base\n')
    stale = root / 'data/.replay-on.tmp'
    stale.write_bytes(b'busy')
    run('1', before)
    assert stale.read_bytes() == b'busy'
    stale.unlink()
    for data in (before.replace(b'>0<', b'>1<'), plistlib.dumps({key: 0, 'other': True}),
                 plistlib.dumps({key: 1}, fmt=plistlib.FMT_BINARY)):
        dest.write_bytes(data)
        run('1', data)
        run('', data)
    dest.unlink()
    dest.symlink_to(base)
    run('1', before)
    assert dest.is_symlink()
    dest.unlink()
    os.link(base, dest)
    run('1', before)
    assert dest.stat().st_ino == base.stat().st_ino
    print(f'replay: {count} init scenarios, size/interval and native observer checks passed')
