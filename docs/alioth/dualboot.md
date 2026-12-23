# Dual boot from boot_a: iOS without a computer, Android by default

**Status (2026-12-23): works on the phone.** On one Redmi K40 (PixelOS, Magisk 31.1): the restart signal (12-15), the
RAM-only sessions V2-V4b (12-23), then the image written into `boot_a` with the
[iOS Boot](https://github.com/xiongnemo/alioth-boot-switch) app 0.4: a plain restart gave Android with Magisk as
before, the app's "start iOS" brought iOS up with no computer attached, and shutting down in iOS gave Android again.
Results: [On the phone](#on-the-phone-2026-12-23) below.

The tethered way stays: `fastboot boot` of our image (boot shim + Silicium UEFI + our loader) and a payload from the
PC. This design puts the UEFI and the loader *inside Android's own boot image* in `boot_a`, so that:

- every ordinary start is Android, exactly as before (same header, same Magisk ramdisk, same kernel bytes from 0x1000 on,
  ABL does all of its usual work: vendor_boot ramdisk, device tree + dtbo, command line);
- one deliberate signal from Android starts iOS once: `su -c 'svc power reboot rtc'`;
- restarting iOS gives Android again.

No slot switch, no GPT write, no other partition. The layout follows Project-Aloha's
[DualBootKernelPatcher](https://github.com/Project-Aloha/DualBootKernelPatcher) (MIT; SM8250 users: Xiaomi Pad 6):
code0 jumps to a selector at 0x40, the original branch moves to code1, the UEFI firmware is appended. The selector,
the packer and the checks here are our own code; nothing of DBKP is copied.

## How it works

### The signal

The PixelOS kernel writes PMIC restart reason 3 for `reboot rtc`. ABL (LinuxLoader) reads it, clears it (so it holds
for one boot), treats it as an alarm boot and adds `androidboot.alarmboot=true` to the kernel command line, which it
writes into `/chosen/bootargs` of the device tree it passes in x0. ABL also writes `/chosen/pureason` (32 bits: the
PMIC power-on reason byte, a warm-reset bit, and a class bit for the restart reason it read). This was read out of
ABL's and the kernel's code, offline; the phone session below checks it live.

### The tail's rule (`devices/redmi-k40/dualboot/decide.c`)

iOS when **all** of these hold, Android otherwise:

1. `/chosen/bootargs` (NUL-terminated) has the whole token `androidboot.alarmboot=true`;
2. `/chosen/pureason` exists, 4 bytes, and says a software reboot: `(pureason & 0x00ff0000) == 0x00040000` (a restart
   reason was written) and neither the RTC bit (0x04) nor the power-key bit (0x80) of the power-on byte is set (a real
   RTC-alarm power-on has 0x04).

Anything that does not parse (bad FDT header, sizes past the end, an unknown token, misaligned) is Android. Properties
of other nodes (also a node named `chosen` deeper down) and of `/chosen`'s subnodes are ignored. The boot header's own
command line stays empty, so the token can only come from ABL.

Two options, off by default (`tools/mkdualboot.py`):

- `--key-rule`: also iOS on vol-up + power from power-off. The key itself is not in the device tree; what is: no
  `androidboot.force_normal_boot=1` (ABL's recovery mode) and `pureason` = class 0x80000 with the power-on byte exactly
  0x80 (power key, no hard reset, not warm). Cost: PixelOS recovery is no longer reachable with vol-up from power-off.
- `--force-ios`: iOS whatever the device tree says. For the RAM test V4 only; such an image must never be flashed.

### What is where (the 12-01 boot_a as the example)

| Offset in boot_a | Size | What |
|---|---|---|
| 0x0 | 0x1000 | v3 header: as stock, only `kernel_size` changed (0x2ef4018 → 0x3219300); command line empty |
| 0x1000 | 0x3219300 | kernel slot (below; it stays inside the Image's own `image_size`, 0x39c4000, which ABL keeps free) |
| 0x321b000 | 1,212,948 | the ramdisk (Magisk's), byte for byte |
| 0x3344000 | 704 | AVB vbmeta (unsigned): footer and hash descriptor updated for the new image |
| 0x4000000 | 4 KiB + 39 MiB | the iOS bundle: header (magic, size, SHA-256, label) + XNUP (kernel, root disk, arguments) |
| end − 64 | 64 | AVB footer (`original_image_size` = 0x3344000) |

Inside the kernel slot (offsets from the Image's first byte):

| Offset | What |
|---|---|
| 0x0 | code0 = `b 0x40` |
| 0x4 | code1 = `b 0x2980000`, the stock code0's target (stext); the stock code1 was 0 (no EFI stub) |
| 0x8..0x40 | the Image header, unchanged (text_offset, image_size, flags, magic) |
| 0x40..0xa30 | the tail (2544 bytes, parameters at 0x9d8). The stock Image is all zeros from 0x40 to 0x1000, where .text begins; no RELR relocation and no relocated pointer falls in 0x0..0x1000 |
| 0x1000.. | the stock Image, byte for byte, up to 0x2ef4018 |
| 0x2ef5000 | SILICIUM_UEFI.fd (3 MiB), copied to 0x9fc00000 on the iOS path |
| 0x31f5000 | XNUP container (0x24300): `loader.efi` (built with `LOADER_BOOTPART=1`), `handoff` (128 bytes the tail fills), `bundle` (`boot_a 4000000`); copied to 0xf0000000 on the iOS path |
| image_size (0x39c4000) | top of the tail's stack (64 KiB kept free below it) |

### The two paths

- **Android:** the tail reads the device tree (aligned loads only: MMU off means Device memory), restores ABL's stack
  pointer, sets x0 = the device tree, x1..x3 = 0 and branches to code1. Nothing is written but its own stack (in the
  kernel's BSS, which Linux clears). On a phone-sized device tree (900 KB) that is about 1.1 million instructions and
  123,000 uncached reads (counted in Unicorn): by estimate tens of milliseconds, not measured on the phone.
- **iOS:** the tail copies the FD to 0x9fc00000 and the XNUP container to 0xf0000000 (what `prebuilt/BootShim.bin`
  does for `fastboot boot`), refusing (Android) if either copy would land on the kernel slot; fills the handoff record
  (what it saw, EL, SCTLR_EL1, where things were); invalidates the I-cache; enters the UEFI with x0 = the device tree.
  The loader (`loader/bootpart.c`) then reads the bundle from `boot_a` at 0x4000000 through the firmware's UFS driver
  (read only), checks its header and SHA-256, and runs it as the one-shot `fastboot boot ios-boot.img` does (system
  image from the DSU, then the kernel). If anything is wrong it says why on the screen and resets after 10 seconds:
  the restart reason is 0 then, so that start is Android.

## Building

```sh
bash devices/redmi-k40/dualboot/build-tail.sh                      # out/redmi-k40/dualboot/tail.bin
LOADER_BOOTPART=1 bash devices/redmi-k40/build-loader.sh            # out/redmi-k40/loader-bootpart.efi
python3 devices/redmi-k40/tools/mkdualboot.py --boot BOOT_A_READ_JUST_BEFORE.img \
  --fd devices/redmi-k40/prebuilt/SILICIUM_UEFI.fd --loader out/redmi-k40/loader-bootpart.efi \
  --tail out/redmi-k40/dualboot/tail.bin --bundle IOS-PAYLOAD.bin -o OUT/boot_a-dualboot.img --manifest OUT/m.json
python3 devices/redmi-k40/dualboot/check.py OUT/boot_a-dualboot.img --stock BOOT_A_READ_JUST_BEFORE.img
```

`IOS-PAYLOAD.bin` is an XNUP container with `kernel`, `ramdisk` and `cmdline` (as `xnuloader/mkpayload.py` makes the
one-shot payload). The output holds Xiaomi's, Google's and Apple's files: keep it out of the repository. The default
`loader.efi` is unchanged by all this (`LOADER_BOOTPART` is off unless asked for).

Host tests (made-up inputs only; also `.github/workflows/dualboot-check.yml`):
`bash devices/redmi-k40/dualboot/test/run.sh` (with `PYTHON_UNICORN=` a Python that has `unicorn`).

## Testing without writing anything

All of these are RAM-only: `fastboot boot` puts an image in RAM for one start.

1. The signal itself, in Android: after a cold boot, a plain `reboot`, `svc power reboot rtc` and one more plain
   `reboot`, save `/proc/cmdline`, `/proc/device-tree/chosen/pureason` and `/sys/firmware/fdt` each time. Expected:
   `androidboot.alarmboot=true` only after `rtc`. Run the tail's decision on each `fdt` (iOS only for `rtc`):
   `cc -I devices/redmi-k40/dualboot -o decide_host devices/redmi-k40/dualboot/test/decide_host.c
   devices/redmi-k40/dualboot/decide.c && ./decide_host fdt.dtb`.
2. V2: `fastboot boot` the boot_a just read: Android (proves `fastboot boot` of a v3 image here).
3. V3: `fastboot boot boot_a-dualboot.img` (or `-ram.img` if the download is too big): Android, with Magisk; compare
   `/proc/cmdline` and `/sys/firmware/fdt` with V2. (A RAM boot never carries the signal: ABL gives `fastboot boot`
   the plain command line.)
4. V4: `fastboot boot boot_a-dualboot-forced-ios-RAM-ONLY.img`: the tail takes the iOS path, the UEFI and the loader
   start in USB mode; `fastboot oem handoff` shows what the tail saw; iOS then starts from the PC as usual.
5. V4b (the same without `--usb`): the loader reads `boot_a` as flashed (read only), finds no bundle in the stock
   image, says so on the screen and resets into Android after 10 seconds: the UFS read and the way back, tested.

Reach fastboot with vol-down + power from power-off (`adb reboot bootloader` makes Android write `bootonce-bootloader`
into misc).

## On the phone (2026-12-23)

One Redmi K40, PixelOS with Magisk 31.1, `boot_a` = the boot image read on 12-01 (SHA-256 `59ff3cba...`), the
system image installed as a DSU.

| Step | Result |
|---|---|
| 1. The signal (12-15) | `androidboot.alarmboot=true` only after `svc power reboot rtc`, gone at the next restart; `pureason` 0x00040041 after both kinds of restart (0x00080041 for the start before them); `decide.c` on the four device trees: Android, Android, iOS, Android. PixelOS does nothing with the alarm boot (it starts normally) |
| V2 stock, RAM | Android in 21 s, Magisk root |
| V3 combined, RAM | Android in 23 s, Magisk root; the same command line (49 arguments) and the same device tree as V2 |
| V4 forced iOS, RAM | The tail took the iOS path; `oem handoff`: pureason 0x40041, rules 0x101, slot `_a`, the device tree and ABL's stack where expected, EL1; iOS then ran from the PC |
| V4b forced iOS without USB mode, RAM | The loader read `boot_a`, found no bundle and restarted: Android after 46 s, `pureason` 0x00080041 |
| Written with iOS Boot 0.4 | The app's checks (the image built from its backup, the same tail, rules and bundle as the manifest), the write, the read-back: all right |
| A plain restart | Android in 33 s, Magisk root, no alarm boot, `pureason` 0x00040041 |
| "Start iOS" in the app | The bundle (44.7 MB, the phone's daily arguments) read from `boot_a` and checked by the loader; iOS up from the phone alone, the system image from the DSU |
| Shutting down in iOS | The screen went black and Android started (`pureason` 0x00080041, as V4b's restart). A charging cable was attached; the code path is the loader's restart when the kernel hands back, not the cable |

The loader keeps no log of an untethered start (its log is in RAM and goes to a PC only in USB mode), so what it
prints on the screen is the only record; the app makes the loader's own checks before it restarts, so that a missing
or damaged bundle is reported in Android instead.

## Flashing, undoing, rescue

- **Nothing is flashed without the phone owner's explicit decision**, and only after all of the above passed.
- The one write: `fastboot flash boot_a boot_a-dualboot.img`, built from a boot_a read just before (check its SHA-256),
  or from Android with the [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch) app (0.4): it keeps a backup
  of `boot_a`, writes the image only if its manifest names that backup as its input, reads it back, and starts iOS
  with `svc power reboot rtc` after checking the bundle as the loader will.
- **Undo:** vol-down + power → `fastboot flash boot_a <the boot_a read just before>`. ABL, its fastboot, the GPT,
  vbmeta, vendor_boot and dtbo are never touched, so this always works as long as only boot_a was written.
- **Only if ABL ever refused to load boot_a** (then it marks boot_a UNBOOTABLE in the GPT and every start stops in
  fastboot): first write back this unit's own saved GPT of LUN 4 (`fastboot flash partition:4
  out/gpt/gpt_both4-original.bin` -- a dump made from this very phone, never another's), then `fastboot flash boot_a`
  as above. A tail that misbehaves *after* ABL handed over cannot cause that; a header or AVB footer ABL cannot load
  could, which is why `check.py` checks both.

## What can go wrong

- The tail is on every Android start: a bug there means no Android until boot_a is flashed back. Mitigations: the
  rule is small and defaults to Android, the exact bytes run in Unicorn on made-up and phone-sized device trees, and
  V3 tests the Android path in RAM before any write.
- Magisk "Direct install" and OTAs (magiskboot was not run here; this is from its source): it keeps the kernel slot
  (there is no FDT inside it for magiskboot to split off, and none of its kernel hexpatches match what was added --
  `check.py` checks both) but writes zeros after the image's vbmeta, so the bundle is gone; the loader then says so
  and Android starts. An OTA moves Android to slot b and leaves boot_a unused.
- `pureason` values were first decoded from ABL's code; on the phone they were as decoded (above). If another ROM or
  bootloader version gives other values, the rule says Android (safe).
- Not covered by the host tests, covered on the phone since: ABL's real load address (the tail refuses copies that
  would overlap the kernel slot), the Silicium UEFI started from a v3 boot's device tree (V4), and the UFS read of the
  bundle (12-23, after the write).
- iOS's own shutdown ends in Android, not in power-off: to power the phone off, do it from Android.
