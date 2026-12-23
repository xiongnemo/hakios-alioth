# alioth kit: iOS 16.5 on the Redmi K40 / POCO F3 / Mi 11X

Built by GitHub Actions from [xiongnemo/hakios-alioth](https://github.com/xiongnemo/hakios-alioth) alone. It is half
of a bootable package; `assemble.bat` (Windows) or `assemble.sh` (Linux) makes the other half on your computer.

| Here | |
|---|---|
| `prebuilt/kernel-k40.bin` | The XNU kernel with this phone's drivers (no firmware in it) |
| `prebuilt/userland/` | Our programs and libraries for iOS, Mesa's OSMesa, the IPA installer |
| `prebuilt/BUILD`, `SHA256SUMS` | What it was built from |
| `source/` | The repository at that commit: the scripts that assemble the package, and the source of everything above |
| `assemble.bat`, `assemble.sh` | Make the package |

## What you need

- A Redmi K40 / POCO F3 / Xiaomi Mi 11X (`alioth`; the Mi 11X -- sold in India, the same hardware, codename
  `aliothin` -- not tried here) with its bootloader unlocked, USB debugging on, and **root** in Android (Magisk or
  the like): the audio and sensor DSPs' firmware, the Bluetooth firmware and the sensors' calibration are readable by
  root only. Nothing on the phone is written.
- Windows 10 or 11 with WSL (`wsl --install` in an administrator PowerShell), or Linux -- or macOS with Homebrew
  (`brew install coreutils sevenzip lld lzfse dtc android-platform-tools`; the kit unpacked on a case-sensitive
  volume, assemble.sh tells you how). Only Windows 10 with WSL 1 has been tried by the developer: Windows 11, WSL 2,
  Linux and macOS have not. The macOS / Linux scripts are by [@quanliew28](https://github.com/quanliew28) ([issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)); not tried on a Mac here.
- About 15 GB of free space and an Internet connection.

## Making the package

Connect the phone in Android, then run `assemble.bat` (or `./assemble.sh`). It

1. downloads the iOS 16.5 IPSW for the iPhone X (`iPhone10,3`) from Apple's public servers and unpacks the parts it
   needs (about 7.4 GB; nothing is decrypted or circumvented);
2. copies the firmware from the phone (`source/devices/redmi-k40/kit/pull-firmware.sh`; allow root when the phone asks);
3. asks for the Wi-Fi network iOS should join at every boot (Enter alone: none -- you choose one in Settings);
4. builds the system image and the root disk with the programs in `prebuilt/` (about an hour, mostly packing);
5. builds the loader with the iPhone identity from the IPSW, the boot image and the payload;
6. writes `ios-alioth-k40/` beside the kit, with `start.bat`, Google's adb and fastboot, and the port's apps.

Then run `start.bat` in `ios-alioth-k40/` with the phone in Android -- on macOS or Linux `./start.sh` (`--help`-free:
its options are at its top: `--keep-data`, `--back`, `--args "k=v ..."`; `./dsu.sh` and `./fetch-log.sh` likewise).
A reboot brings Android back.

**Wi-Fi.** By default the network given in step 3 is built into the package and joined at every boot
(`wifi_file=1`), and Settings > Wi-Fi shows it joined. To build no network in,
press Enter alone at the network's name, or run `WIFI_SETUP=settings ./assemble.sh`: the package then starts with
`wifi_file=0` and holds no Wi-Fi password, and you choose the network on the phone, in Settings > Wi-Fi. A network
chosen there lasts until the phone restarts (iOS runs from RAM). How choosing and switching works, and what was
checked: [Wi-Fi in Settings](../../../docs/alioth/wifi-settings.md).

**Settings.** Step 3b asks for the system language (English, 简体中文 or 繁體中文) and whether the screen is a
replacement whose touch does not respond, and takes other boot-args if you have any. The answers go into
`ios-alioth-k40/boot/settings.txt`, which `start.bat` adds to the kernel's line at every start: change them there
whenever you like (`settings.bat` / `设置.bat` opens it), no new assembly needed. `KIT_LANG=zh-Hans KIT_TOUCH=0
KIT_ARGS="..."` answer without asking; a package made again keeps its file.

**Keep `ios-alioth-k40/` to yourself**: it holds Apple's files, the vendor's firmware and, unless built with
`WIFI_SETUP=settings`, your Wi-Fi password.

## The phone's whole console log

`fetch-log.bat` brings back the loader's log of a run, which keeps its first 256 KB and last 1 MB. A keep-data boot
with `-KeepLogs` (`start-keep-data.bat -KeepLogs`, `./start.sh --keep-data --keep-logs`) keeps the whole console on
the phone's data area; while iOS runs, **`fetch-phone-log.bat`** (`取手机日志.bat`, `./fetch-phone-log.sh`) fetches
the newest boots' over your network into `logs\phone-console-<time>.zip`. It holds your Wi-Fi's name and the like:
look before you post it.

## Keeping iOS's data (optional)

`start.bat` boots iOS from RAM: nothing is written to the phone and every boot starts fresh. That stays the default.
The package can also keep iOS's data between boots:

- `dsu.bat install` (`安装DSU.bat`) puts the package's system image and a data area for iOS on the phone as Android's
  own "Dynamic System" (DSU) files in `/data`. No partition is changed and nothing of Android's moves.
- `start-keep-data.bat` (`启动-保留数据.bat`) then boots iOS with the system image read from there (seconds instead of
  2.3 GB over USB) and `/private/var` on the data area: settings, apps and photos stay.
- `start.bat` still boots from RAM exactly as before and never uses the DSU.

**What it needs:** root in Android (Magisk; other root solutions untested), an Android that has DSU (dynamic partitions
and `gsi_tool`: run `dsu.bat status` first -- verified only on PixelOS so far, stock MIUI / HyperOS not verified), the
phone in Android and connected, and free space in `/data`:

| data area | free space needed, about |
|---|---|
| 16 GiB (`-DataGiB 16`) | 32 GiB |
| 32 GiB | 48 GiB |
| 48 GiB | 64 GiB |

(the data area, 4 GiB for the system image, and the larger of 10 GiB left for Android or the 2.3 GB copy plus the
super partition's size that Android's gsid keeps free on Virtual A/B phones; `dsu.bat status` prints your phone's
numbers.) `dsu.bat install -SystemOnly` installs the system image only: fast boots, iOS's data still in RAM, nothing
personal on the flash.

**Privacy, plainly.** iOS's data -- photos, messages, Wi-Fi passwords, the keychain, app data, kept logs -- is stored
**unencrypted** on the phone's flash. Root in Android, an unlocked bootloader (which this port needs anyway) or EDL is
enough to read it, without any password. An iOS passcode does not encrypt it (this port's iOS has no Data
Protection). Use it only if that is acceptable. Removing the DSU does not guarantee the data is erased; a factory
reset does. Android's own data stays encrypted as before.

**Do not** use Android's Developer options > DSU Loader / "Dynamic System", or tap Discard / Restart on a Dynamic
System notification: either deletes this DSU (and iOS's data with it) or makes Android try to boot it. Do not
reinstall unless you want to start over: every install makes a new, empty data area. A factory reset removes the DSU.

| command | what it does |
|---|---|
| `dsu.bat status` (`DSU状态.bat`) | root, DSU support, what is installed, free space; reads only |
| `dsu.bat install [-DataGiB 16\|32\|48] [-SystemOnly]` (`安装DSU.bat`) | checks root, DSU and space, copies `system.apfs` to the phone (SHA-256 checked), installs it with `gsi_tool` and turns it off for Android's own boots at once, all in a script that runs on the phone detached from USB; a few minutes. A failed install is cancelled and wiped there; `boot\dsu.json` records what was installed |
| `start-keep-data.bat [-KeepLogs]` (`启动-保留数据.bat`) | checks the DSU from Android (root, `gsi_tool status` installed and disabled -- disabled first if it was enabled -- and both image files), has the loader read the system image from it (`oem dsu load`) and compare its CRC-32 (`oem verify`) with `boot\system.apfs.crc32`, then boots with `ufs=2 ufs_write=1 dsu_newfs=1`. Anything that does not match: it says why and boots from RAM as `start.bat` does, without those arguments; the kept data stays untouched |
| `dsu.bat reset-data` | empties iOS's data (`gsi_tool wipe-data`): the next keep-data boot makes a new volume. Not an erase: old blocks may stay readable |
| `dsu.bat remove` (`删除DSU.bat`) | removes the system image and the data area (`gsi_tool wipe`) |

Each takes `-DryRun`: it prints what it would run and sends nothing to the phone.

**Logs.** Keep-data boots turn the kept console logs off (`logsave=0`), since they would be stored unencrypted as
well; `start-keep-data.bat -KeepLogs` keeps them (up to 1 GB, `/private/var/log/hakios`).

**After assembling a new package** the DSU still holds the old system image: `start-keep-data.bat` notices (CRC-32)
and boots from RAM. To use the new one, `dsu.bat update` (更新DSU.bat): the loader writes the new system image into the
installed DSU, only over the image's own place, reads it back, checks it, and the phone goes back to Android; iOS's
data stays. (`dsu.bat remove` + `dsu.bat install` also works, and starts iOS's data from nothing.)

## Starting without a computer (optional)

With the DSU installed, iOS can also start from the phone alone ([the dual boot](../../../docs/alioth/dualboot.md)):
`boot_a` keeps Android's own boot image and gets a small tail, the UEFI with the port's loader, and an iOS bundle --
the package's kernel and root disk with the keep-data arguments and `boot/settings.txt` -- in its free space. Every
start is still Android; the [iOS Boot app](https://github.com/xiongnemo/alioth-boot-switch/releases) (0.4 or newer)
restarts into iOS once; shutting down or restarting iOS gives Android again.

assemble also builds the dual-boot loader (`LOADER_BOOTPART=1`, the same iPhone identity) into `boot/dualboot/`,
with the UEFI, the tail (`prebuilt/dualboot-tail.bin`), `mkdualboot.py` and `check.py`. Then:

1. `dualboot.bat make` (`免电脑启动.bat`; macOS / Linux `python3 dualboot.py make`; it runs in WSL with the package's
   adb.exe) checks root, slot a and the DSU (that it holds this package's system image), backs up `boot_a` once to
   `/sdcard/Documents/iOSBoot/boot_a-original.img` exactly as the app does, builds `boot_a-dualboot.img` from that
   backup, checks it with `check.py`, and puts it beside the backup. `--dry-run` writes nothing to the phone.
2. In the app: **Install the dual boot** (it checks that the image was built from its backup and that `boot_a` is
   still that backup, writes and reads back), then **Start iOS**.

Undo: the app's **Restore boot_a**, or `fastboot flash boot_a boot\dualboot\boot_a-original.img`. Only `boot_a` is
ever written. After a new package: `dsu.bat update`, `dualboot.bat make` again, Install. The loader keeps no log of an
untethered start: when iOS does not come up, `start-keep-data.bat` (from the PC) shows why. Tried on one phone
(2026-12-23) with an image the same tools built from the developer's own build; `dualboot.py` itself so far as a
dry run.
