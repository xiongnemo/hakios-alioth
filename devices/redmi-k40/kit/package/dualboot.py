#!/usr/bin/env python3
"""Starting iOS without a computer (the dual boot, docs/alioth/dualboot.md): what this package can do for it.

  dualboot.py [status]      what the phone and this package have (reads only)
  dualboot.py make          backs up boot_a (once), builds boot_a-dualboot.img from that backup and this package's
                            kernel and root disk, checks it, and puts it on the phone (/sdcard/Documents/iOSBoot/)
    --keep-logs             iOS keeps its console logs on the data area (as start-keep-data -KeepLogs)
    --back wide|macro|...   the Camera app's back camera (as start.bat -Back)
    --args "k=v ..."        more kernel arguments, for every untethered start
    --dry-run               no write to the phone: says what it would do
  common: --adb PATH (default: adb on PATH), --serial SERIAL, --lang zh

Writing boot_a is the iOS Boot app's job (https://github.com/xiongnemo/alioth-boot-switch/releases): it checks that
the image was built from its backup and that boot_a is still that backup, writes, and reads back. Its backup is this
script's backup: the same files, made the same way. Then the app's Start iOS restarts the phone into iOS once; a plain
restart is Android, and shutting down or restarting iOS gives Android again.

Needs: the phone in Android with root (Magisk) and USB debugging, slot a, the package's DSU installed (dsu install:
the system image comes from there), python3. Windows: dualboot.bat / 免电脑启动.bat run this in WSL with the package's
adb.exe. Nothing here writes a partition.
"""
import argparse, hashlib, json, os, platform, re, shlex, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
BOOT = os.path.join(HERE, 'boot')
DB = os.path.join(BOOT, 'dualboot')
PHONE_DIR = '/sdcard/Documents/iOSBoot'
PART = '/dev/block/by-name/boot_a'
BACKUP = PHONE_DIR + '/boot_a-original.img'
CODE0 = bytes.fromhex('10000014')          # boot_a's kernel word 0 with the tail: "b 0x40"
APP = 'https://github.com/xiongnemo/alioth-boot-switch/releases'

ap = argparse.ArgumentParser(add_help=True)
ap.add_argument('command', nargs='?', default='status', choices=('status', 'make'))
ap.add_argument('--adb', default='adb')
ap.add_argument('--serial')
ap.add_argument('--lang', default='en')
ap.add_argument('--keep-logs', action='store_true')
ap.add_argument('--back', default='wide')
ap.add_argument('--args', default='')
ap.add_argument('--dry-run', action='store_true')
a = ap.parse_args()
ZH = a.lang == 'zh'


def t(zh, en):
    return zh if ZH else en


def say(s=''):
    print(s, flush=True)


def die(s):
    print('dualboot: ' + s, file=sys.stderr, flush=True)
    sys.exit(1)


# (WSL with Windows' adb.exe: local paths go to it as Windows paths)
WIN_ADB = a.adb.lower().endswith('.exe') and 'microsoft' in platform.uname().release.lower()


def local(path):
    if not WIN_ADB:
        return path
    # (the folder's: WSL 1's wslpath -w takes only a path that exists, and a pull's target does not yet)
    d, name = os.path.split(os.path.abspath(path))
    r = subprocess.run(['wslpath', '-w', d], capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        die(t('这个文件夹没有 Windows 路径（adb.exe 用不了它）：', 'this folder has no Windows path (adb.exe cannot use it): ') + d)
    return r.stdout.strip().rstrip('\\') + '\\' + name


def adb(args, timeout=120, check=True):
    cmd = [a.adb] + (['-s', a.serial] if a.serial else []) + args
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=timeout)
    except FileNotFoundError:
        die(t('找不到 adb（%s）' % a.adb, 'adb not found (%s)' % a.adb))
    except subprocess.TimeoutExpired:
        die(t('adb 超时：', 'adb timed out: ') + ' '.join(args))
    out = r.stdout.decode('utf-8', 'replace').replace('\r\n', '\n')
    if check and r.returncode != 0:
        die(t('adb 失败：', 'adb failed: ') + ' '.join(args) + '\n' + out + r.stderr.decode('utf-8', 'replace'))
    return out


def su(cmd, timeout=120, check=True):
    """a root shell command on the phone; its output (exit status: check)"""
    out = adb(['shell', 'su -c ' + shlex.quote(cmd + '; echo "#rc=$?"')], timeout, check=False)
    m = re.search(r'#rc=(\d+)\s*$', out)
    if m is None:
        die(t('su 没有回答（Magisk 拒绝了？）：', 'su did not answer (did Magisk refuse?): ') + cmd + '\n' + out)
    body = out[:m.start()]
    if check and m.group(1) != '0':
        die(t('手机上的命令失败：', 'a command failed on the phone: ') + cmd + '\n' + body)
    return body


def write(cmd, what):
    """a command that writes on the phone (never a partition): skipped with --dry-run"""
    if a.dry_run:
        say(t('  [试运行] 不做：', '  [dry run] not done: ') + what)
        return ''
    return su(cmd, 600)


def sha_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(16 << 20), b''):
            h.update(b)
    return h.hexdigest()


def sha_phone(path, length=None):
    cmd = ('sha256sum ' + path) if length is None else \
        'dd if=%s bs=4096 count=%d 2>/dev/null | head -c %d | sha256sum' % (path, (length + 4095) // 4096, length)
    s = su(cmd, 600).split()
    if not s or not re.fullmatch(r'[0-9a-f]{64}', s[0]):
        die(t('读不出 SHA-256：', 'no SHA-256 from: ') + cmd)
    return s[0]


def exists_phone(path):
    return su('[ -f %s ] && echo yes; true' % path).strip() == 'yes'


# ---- the phone ----

def phone_facts():
    if adb(['get-state'], 15, check=False).strip() != 'device':
        die(t('没有连着的手机：在 Android 里打开 USB 调试，插上线', 'no phone: connect it in Android with USB debugging on'))
    if su('id -u', check=False).strip() != '0':
        die(t('Android 里没有 root：Magisk 弹窗时允许「Shell」', 'no root in Android: allow "Shell" when Magisk asks'))
    # (after a restart the shared storage stays locked until the phone is unlocked once: no /sdcard/Documents then)
    if su('[ -d /sdcard/Android ] && echo yes; true').strip() != 'yes':
        die(t('手机的存储还锁着：先解锁一次手机（输入锁屏密码），再运行', 'the phone\'s storage is still locked: unlock the phone once, then run this again'))
    f = {'slot': adb(['shell', 'getprop ro.boot.slot_suffix']).strip()}
    lines = [l.strip() for l in su('gsi_tool status 2>&1; true', 60).splitlines() if l.strip()]
    f['dsu_lines'] = lines
    sizes = {}
    for l in su('find /data/gsi/dsu -name "*_gsi.img*" -type f -exec stat -c "%s %n" {} + 2>/dev/null; true', 60).splitlines():
        m = re.match(r'^(\d+)\s+\S*/(system_gsi|userdata_gsi)\.img(\.\d+)?$', l.strip())
        if m:
            sizes[m.group(2)] = sizes.get(m.group(2), 0) + int(m.group(1))
    f['dsu_sizes'] = sizes
    head = su('dd if=%s bs=4096 count=2 2>/dev/null | od -An -tx1 -v -N 4100 | tr -d " \\n"' % PART)
    f['magic'] = bytes.fromhex(head[:16]) if len(head) >= 16 else b''
    f['tail'] = len(head) >= 8200 and bytes.fromhex(head[8192:8200]) == CODE0
    f['backup'] = exists_phone(BACKUP) and exists_phone(BACKUP + '.sha256')
    return f


def dsu_state(f):
    """'ready' (installed, disabled, both files), or why not"""
    lines, sizes = f['dsu_lines'], f['dsu_sizes']
    if 'running' in lines:
        return t('Android 正运行着一个 DSU', 'Android is running a DSU')
    if 'installed' not in lines:
        return t('没有装好的 DSU（先运行「安装DSU.bat」/ dsu install：iOS 的系统镜像从那里来）',
                 'no DSU installed (first dsu install: iOS\'s system image comes from there)')
    if 'system_gsi' not in sizes:
        return t('gsid 记着一个 DSU，但 /data/gsi/dsu 里没有 system_gsi 的镜像文件：删除 DSU 再重装',
                 'gsid has a DSU but /data/gsi/dsu holds no system_gsi image: remove the DSU and install it again')
    return 'ready'


def package_crc_check():
    """the DSU's system image (boot/dsu.json, as dsu install / update wrote it) against this package's"""
    try:
        want = open(os.path.join(BOOT, 'system.apfs.crc32')).read().split()
        r = json.load(open(os.path.join(BOOT, 'dsu.json')))
    except (OSError, ValueError):
        return t('（boot\\dsu.json 没有：看不出 DSU 里是不是这个包的系统镜像；不是的话 iOS 起不来，先「更新DSU.bat」）',
                 '(no boot/dsu.json: whether the DSU holds this package\'s system image is unknown; if not, iOS will '
                 'not start: dsu update first)')
    if str(r.get('system_apfs_crc32', '')).lower() != want[0].lower() or r.get('system_apfs_bytes') != int(want[1]):
        die(t('DSU 里是另一个包的系统镜像（boot\\dsu.json 的 CRC-32 和这个包的不一样）：先运行「更新DSU.bat」/ dsu update',
              'the DSU holds another package\'s system image (boot/dsu.json\'s CRC-32 is not this package\'s): '
              'dsu update first'))
    return t('DSU 里是这个包的系统镜像（CRC-32 ', 'the DSU holds this package\'s system image (CRC-32 ') + want[0] + t('）', ')')


# ---- the iOS bundle: the package's payload with the keep-data line, as start.sh --keep-data makes it ----

def read_settings():
    words = []
    try:
        for raw in open(os.path.join(BOOT, 'settings.txt'), encoding='utf-8-sig'):
            for w in raw.split('#', 1)[0].split():
                if not re.fullmatch(r'[A-Za-z0-9_.]+=[\x21-\x7e]*', w):
                    say(t('boot/settings.txt：「%s」不是 KEY=VALUE：不用' % w, 'boot/settings.txt: "%s" is not KEY=VALUE: left out' % w))
                    continue
                if w.split('=')[0] in ('epoch', 'apps_url', 'apps_token'):
                    continue
                words = [s for s in words if s.split('=')[0] != w.split('=')[0]] + [w]
    except OSError:
        pass
    return words


def make_bundle(src, out, volume):
    data = open(src, 'rb').read()
    if data[:4] != b'XNUP' or struct.unpack_from('<I', data, 4)[0] != len(data) - 8:
        die('boot/run-payload.bin: ' + t('不是 XNUP', 'not an XNUP payload'))
    settings = read_settings()
    body, off, found, ended, line_out = b'', 8, False, False, ''
    while off + 24 <= len(data):
        name = data[off:off + 16].rstrip(b'\0')
        length, reserved = struct.unpack_from('<II', data, off + 16)
        if not name:
            body += b'\0' * 24
            ended = True
            break
        padded = length + (-length % 16)
        if name == b'cmdline':
            found = True
            line = data[off + 24:off + 23 + length].decode()
            # (no epoch=: the loader gives iOS the phone's own clock, /chosen boot-epoch; no apps_token: no computer
            # sends apps to an untethered start)
            line = re.sub(r'(?<!\S)(epoch|cam_back|apps_url|apps_token)=\S+', '', line)
            words = [w for w in line.split() if not re.match(r'(ufs|ufs_write|var_hfs\w*|dsu_newfs)=', w)]
            if volume == 'data':
                words += ['ufs=2', 'ufs_write=1', 'dsu_newfs=1']
                if not a.keep_logs:
                    words = [w for w in words if not w.startswith('logsave=')] + ['logsave=0']
            if a.back != 'wide':
                words.append('cam_back=' + a.back)
            for e in settings + a.args.split():
                words = [w for w in words if w.split('=')[0] != e.split('=')[0]] + [e]
            c = ' '.join(words).encode() + b'\0'
            if len(c) - 1 > 1022:
                die(t('内核参数 %d 字节，超过 1022：去掉一些设置' % (len(c) - 1), 'the kernel\'s line is %d bytes, more than 1022: take some settings out' % (len(c) - 1)))
            line_out = c[:-1].decode()
            body += data[off:off + 16] + struct.pack('<II', len(c), reserved) + c + b'\0' * (-len(c) % 16)
        else:
            body += data[off:off + 24 + padded]
        off += 24 + padded
    if not (found and ended):
        die('boot/run-payload.bin: ' + t('没有内核参数或结尾', 'no command line or terminator'))
    open(out, 'wb').write(struct.pack('<II', 0x50554E58, len(body)) + body)
    return line_out, settings


def need(name):
    p = os.path.join(DB, name)
    if not os.path.isfile(p):
        die(t('这个包里没有 boot/dualboot/%s：用新的 kit 重新组装（assemble）' % name,
              'this package has no boot/dualboot/%s: assemble it again with a newer kit' % name))
    return p


def status():
    f = phone_facts()
    say(t('槽位：', 'slot: ') + f['slot'] + ('' if f['slot'] == '_a' else t('（双启动只在 a 槽上）', ' (the dual boot is on slot a only)')))
    d = dsu_state(f)
    say('DSU: ' + (t('装好了', 'installed') if d == 'ready' else d)
        + ('' if 'disabled' in f['dsu_lines'] or d != 'ready' else t('（设成了 Android 下次开机启动它：make 时会先关掉）', ' (enabled for Android\'s next start: make turns it off first)')))
    if d == 'ready':
        say(package_crc_check())
    say('boot_a: ' + (t('已经是双启动', 'holds the dual boot already') if f['tail']
                      else t('原样（Android 的启动镜像）', 'as it was (Android\'s boot image)') if f['magic'] == b'ANDROID!'
                      else t('不是 Android 的启动镜像？', 'not an Android boot image?')))
    say(t('iOS Boot 的备份：', 'the iOS Boot backup: ') + (BACKUP if f['backup'] else t('还没有', 'none yet')))
    img = os.path.join(DB, 'boot_a-dualboot.img')
    if os.path.isfile(img):
        m = json.load(open(os.path.join(DB, 'boot_a-dualboot.json')))
        say(t('上次做的镜像：', 'the last image made: ') + img + t('，iOS 包「', ', iOS bundle "') + m['bundle']['label'] + t('」', '"'))
    missing = [n for n in ('loader-bootpart.efi', 'tail.bin', 'SILICIUM_UEFI.fd', 'mkdualboot.py', 'check.py') if not os.path.isfile(os.path.join(DB, n))]
    say(t('这个包：', 'this package: ') + (t('可以做双启动镜像', 'can build the dual-boot image') if not missing
                                          else t('缺 ', 'lacks ') + ', '.join(missing) + t('（用新的 kit 重新组装）', ' (assemble it again with a newer kit)')))


def make():
    tools = {n: need(n) for n in ('loader-bootpart.efi', 'tail.bin', 'SILICIUM_UEFI.fd', 'mkdualboot.py', 'check.py')}
    payload = os.path.join(BOOT, 'run-payload.bin')
    if not os.path.isfile(payload):
        die(t('这个包里没有 boot/run-payload.bin', 'this package has no boot/run-payload.bin'))
    say(t('== 手机', '== the phone'))
    f = phone_facts()
    if f['slot'] != '_a':
        die(t('Android 现在从 %s 槽启动：双启动只在 boot_a 上' % f['slot'], 'Android runs from slot %s: the dual boot is in boot_a only' % f['slot']))
    d = dsu_state(f)
    if d != 'ready':
        die(d)
    if 'enabled' in f['dsu_lines']:
        say(t('DSU 设成了「Android 下次开机启动它」：先关掉（gsi_tool disable）', 'the DSU is set to start at Android\'s next boot: turning that off (gsi_tool disable)'))
        write('gsi_tool disable', 'gsi_tool disable')
    say(package_crc_check())
    data_gib = f['dsu_sizes'].get('userdata_gsi', 0) / (1 << 30)
    volume = 'data' if data_gib >= 12 else 'strip'
    say(t('iOS 的数据：', 'iOS\'s data: ') + (t('留在 DSU 的数据区（%.0f GiB）' % data_gib, 'kept on the DSU\'s data area (%.0f GiB)' % data_gib) if volume == 'data'
                                           else t('在内存里（DSU 没有 12 GiB 以上的数据区）', 'in RAM (the DSU has no data area of 12 GiB or more)')))

    say(t('== boot_a 的备份（和 iOS Boot 的是同一份）', '== the backup of boot_a (the iOS Boot app\'s)'))
    if not f['backup']:
        if f['magic'] != b'ANDROID!':
            die(t('boot_a 开头不是 ANDROID!：不备份', 'boot_a does not start with ANDROID!: no backup'))
        if f['tail']:
            die(t('boot_a 里已经是双启动，却没有备份：原来的 boot_a 只能从你自己留的那份找回（fastboot flash boot_a 它），然后再运行',
                  'boot_a holds the dual boot but there is no backup: write your own copy of the original back first '
                  '(fastboot flash boot_a it), then run this again'))
        # (iOS Boot's backup(): a copy, both SHA-256s equal, the sum beside it, then the name; a failed copy removed)
        write('{ mkdir -p %s && dd if=%s of=%s.tmp bs=4M 2>/dev/null && a=$(sha256sum %s.tmp | cut -d" " -f1) && '
              'b=$(sha256sum %s | cut -d" " -f1) && [ "$a" = "$b" ] && echo $a > %s.sha256 && mv %s.tmp %s; } '
              '|| { rm -f %s.tmp; false; }'
              % (PHONE_DIR, PART, BACKUP, BACKUP, PART, BACKUP, BACKUP, BACKUP, BACKUP),
              t('把 boot_a 复制到 ', 'copy boot_a to ') + BACKUP)
        if a.dry_run:
            say(t('（试运行：没有备份就做不了镜像，到此为止）', '(dry run: without the backup no image can be built; stopping here)'))
            return
    saved = su('cat %s.sha256' % BACKUP).split()[0]
    if sha_phone(BACKUP) != saved:
        die(t('手机上的备份和它记下的 SHA-256 不一样了：备份坏了', 'the backup on the phone no longer matches its saved SHA-256: it is damaged'))
    now = sha_phone(PART)
    say(t('备份：', 'backup: ') + BACKUP + ' (SHA-256 ' + saved[:16] + '...)')
    os.makedirs(DB, exist_ok=True)
    mine = os.path.join(DB, 'boot_a-original.img')
    if not (os.path.isfile(mine) and sha_file(mine) == saved):
        say(t('拉回电脑……', 'pulling it to this computer...'))
        adb(['pull', BACKUP, local(mine)], 600)
        if sha_file(mine) != saved:
            die(t('拉回来的备份 SHA-256 不对', 'the pulled backup\'s SHA-256 is wrong'))

    say(t('== iOS 包', '== the iOS bundle'))
    bundle = os.path.join(DB, 'ios-payload.bin')
    line, settings = make_bundle(payload, bundle, volume)
    if settings:
        say(t('设置（boot/settings.txt）：', 'settings (boot/settings.txt): ') + ' '.join(settings))
    mac = re.search(r'(?<!\S)wifi_mac=\S+', line)
    say(t('内核参数：', 'kernel arguments: ') + (line.replace(mac.group(0), 'wifi_mac=<this phone>') if mac else line))
    label = time.strftime('kit %m%d-%H%M')

    say(t('== 双启动镜像', '== the dual-boot image'))
    img, man = os.path.join(DB, 'boot_a-dualboot.img'), os.path.join(DB, 'boot_a-dualboot.json')
    py = sys.executable or 'python3'
    r = subprocess.run([py, tools['mkdualboot.py'], '--boot', mine, '--fd', tools['SILICIUM_UEFI.fd'], '--loader',
                        tools['loader-bootpart.efi'], '--tail', tools['tail.bin'], '--bundle', bundle, '--label', label,
                        '-o', img, '--manifest', man])
    os.remove(bundle)
    if r.returncode != 0:
        die('mkdualboot.py ' + t('失败', 'failed'))
    r = subprocess.run([py, tools['check.py'], img, '--stock', mine, '--fd', tools['SILICIUM_UEFI.fd'], '--loader',
                        tools['loader-bootpart.efi'], '--tail', tools['tail.bin']], capture_output=True, text=True)
    open(os.path.join(DB, 'boot_a-dualboot.check'), 'w').write(r.stdout + r.stderr)
    if r.returncode != 0:
        say(r.stdout[-2000:] + r.stderr[-2000:])
        die(t('check.py 不通过：镜像不放到手机上', 'check.py failed: the image does not go to the phone'))
    m = json.load(open(man))
    say(t('镜像：', 'image: ') + img + ' (SHA-256 ' + m['output']['sha256'][:16] + t('...)；check.py 通过', '...); check.py passed'))
    # what iOS Boot's Install will do with it
    b = m['bundle']['offset']
    if now == saved:
        will = t('第一次装：「装上双启动」写入整个镜像', 'first install: "Install the dual boot" writes the whole image')
    elif f['tail'] and sha_phone(PART, b) == hashlib.sha256(open(img, 'rb').read(b)).hexdigest():
        will = t('boot_a 已是同一个双启动，只换 iOS 包', 'boot_a holds this same dual boot: only the iOS bundle changes')
    else:
        will = t('boot_a 现在既不是备份也不是这个镜像的 Android 部分：先在 iOS Boot 里「恢复 boot_a」，再「装上双启动」'
                 '（Magisk 或系统更新改过 boot_a 的话：先把手机上的备份改名，再运行一次，用现在的 boot_a 做新备份）',
                 'boot_a is now neither the backup nor this image\'s Android part: "Restore boot_a" in iOS Boot first, then '
                 '"Install the dual boot" (if Magisk or a system update changed boot_a: rename the backup on the phone and '
                 'run this again, for a backup of boot_a as it is now)')

    say(t('== 放到手机上', '== to the phone'))
    if a.dry_run:
        say(t('  [试运行] 不做：adb push 镜像和清单到 ', '  [dry run] not done: adb push of the image and manifest to ') + PHONE_DIR)
    else:
        adb(['push', local(img), PHONE_DIR + '/boot_a-dualboot.img'], 900)
        adb(['push', local(man), PHONE_DIR + '/boot_a-dualboot.json'], 60)
        if sha_phone(PHONE_DIR + '/boot_a-dualboot.img') != m['output']['sha256']:
            die(t('手机上的镜像 SHA-256 不对：再运行一次', 'the image on the phone has the wrong SHA-256: run this again'))
        say(PHONE_DIR + '/boot_a-dualboot.img, .json' + t('（SHA-256 核对过）', ' (SHA-256 checked)'))
    say()
    say(t('下一步，在手机上：', 'Next, on the phone:'))
    say(t('  1. 装 iOS Boot（0.4 或更新）：', '  1. install iOS Boot (0.4 or newer): ') + APP)
    say('  2. ' + will)
    say(t('  3. 「启动 iOS」：重启一次进 iOS。普通重启是 Android；在 iOS 里关机或重启会回到 Android。',
          '  3. "Start iOS": one restart into iOS. A plain restart is Android; shutting down or restarting iOS gives Android again.'))
    say(t('撤销：iOS Boot 的「恢复 boot_a」，或者 fastboot flash boot_a ', 'Undo: "Restore boot_a" in iOS Boot, or fastboot flash boot_a ') + mine)


status() if a.command == 'status' else make()
