# iOS 16 on the Redmi K40 / POCO F3 / Mi 11X (alioth)

English · [中文](README.zh.md)

This [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) port runs the stock **iOS 16.5 (20F66)** user space on an open-source XNU kernel with a custom loader and drivers. iOS sees an iPhone X (`iPhone10,3`).

**Try a RAM boot first.** The computer starts the loader with `fastboot boot`. A reboot returns to Android with its data intact. Anything saved in iOS during that session disappears.

## Phones

- **Redmi K40 and POCO F3** (`alioth`, Snapdragon 870). Development and testing are on a K40. POCO F3 owners have also reported results below. Replacement parts, especially screens, get best-effort support.
- **Mi 11X** (`aliothin`). The kit accepts this Indian model. We have no test on one. **Mi 11X Pro** (`haydnin`, Snapdragon 888) is unsupported.

## What works

The last column distinguishes hands-on checks and screenshots from logs and test results. See [technical status](docs/alioth/status.md) for dates and [the full gallery](docs/alioth/gallery.md) for screenshots.

| Feature | Status | Evidence and limits |
|---|---|---|
| Display | Works | K40 logs, panel TE every 8.2 ms at 120 Hz. On the phone, brightness, dark mode and rotation. |
| Touch, buttons, vibration | Works | Owner tried taps, drags and pinches on the stock panel. Replacement panels vary ([#18](https://github.com/xiongnemo/hakios-alioth/issues/18)). |
| Graphics and Metal | Partial | System Check build 91, Metal 166 passed, 0 failed, 44 skipped. Heavy 3D games can be slow. |
| Wi-Fi and Bluetooth | Works | Phone screenshots and tests, network selection, pairing, audio, LE keyboard and pointer. |
| Speakers and microphone | Works | Phone tests: CS35L41 playback and Voice Memos. With kit 1.16's calibration tables read from a file, both amplifiers start and play (2027-01-01). |
| Cameras and torch | Partial | Phone tests, main and front preview and photos, one rear camera per boot, torch in Control Center. |
| Motion, compass and location | Works | Sensor Check and GPS logs, GNSS fixes and Wi-Fi positioning. |
| NFC and IR | Partial | Real cards read on the phone. An IR flash was seen through another camera. No payments or TV test. |
| Cellular | Partial | Community owners report LTE, SMS, calls with audio and dual SIM with 5G. Off by default. No SIM on the development phone. |
| USB | Partial | Phone tests, AFC, keyboard, mouse and read-only disks in Filza. Files cannot list disk contents. |
| Charging and sleep | Partial | Logs show charging and panel sleep. Screen-off drain remains high. |
| Keeping data and booting without a PC | Partial | Phone tests. iOS keeps its data on DSU. A dual-boot image made with kit 1.15 was installed with iOS Boot on our phone on 2026-12-26. It started iOS and returned to Android. No other phone has been reported. |
| Screen recording | No | Phone logs, capture gets no video frames ([#15](https://github.com/xiongnemo/hakios-alioth/issues/15)). |

## Screenshots

<p align="center">
  <img src="docs/alioth/screenshots/system/about.png" width="18%" alt="About">
  <img src="docs/alioth/screenshots/games/minecraft-world-1.png" width="18%" alt="Minecraft: in a world">
  <img src="docs/alioth/screenshots/graphics/gpu-check-scenekit.png" width="18%" alt="GPU Check: SceneKit and SpriteKit">
  <img src="docs/alioth/screenshots/system/bluetooth-keyboard-mouse.png" width="18%" alt="Bluetooth: a keyboard and a mouse connected">
  <img src="docs/alioth/screenshots/gps/system-check-gps.png" width="18%" alt="System Check: GPS satellites, their signals and the fix">
</p>

## Getting a package you can boot

1. Read the [kit guide](devices/redmi-k40/kit/README-kit.md#making-the-package). You need an unlocked bootloader, rooted Android with USB debugging, a computer and about 15 GB free.
2. Unpack `alioth-kit-<version>.zip` from [Releases](https://github.com/xiongnemo/hakios-alioth/releases). With the phone in Android, run `assemble.bat` (Windows with WSL) or `./assemble.sh`. Reassemble for 1.16 so the image includes `fw/cs35l41/trims.bin`.
3. In `ios-alioth-k40/` run `start.bat` or `./start.sh` for a RAM boot. Keep the assembled package private.

### From the repository, without a release

Use the [source build instructions](devices/redmi-k40/kit/README-kit.md#from-the-repository-without-a-release). The [release workflow](.github/workflows/kit.yml) builds the distributable half.

## Not yet

- No Apple account sign-in, AirDrop, fingerprint reader or proximity sensor. Screen recording remains broken. Recording audio in Voice Memos is separate.
- Screen-off draw was about 336 mA on 2026-12-12. The GPU and panel go off, but the display engine stays powered.
- [DSU](devices/redmi-k40/kit/README-kit.md#keeping-ioss-data-optional) uses phone storage without repartitioning. The system image is unencrypted. [Dual boot](docs/alioth/dualboot.md) also writes `boot_a`. Android stays the normal start and [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch) selects iOS once.

## Documentation

- [Technical status](docs/alioth/status.md) · [Boot arguments](docs/alioth/boot-args.md) · [Wi-Fi](docs/alioth/wifi-settings.md) · [Dual SIM](docs/alioth/dualsim.md)
- <a id="graphics"></a><a id="games"></a><a id="metal"></a>[Graphics and games](docs/alioth/graphics.md) · [Metal](docs/alioth/graphics.md#metal)
- <a id="bluetooth-keyboard-and-mouse"></a><a id="accessibility"></a>[Touch, Bluetooth keyboards and mice, USB and accessibility](docs/alioth/input.md)
- <a id="cellular-a-community-port-work-in-progress"></a><a id="cellular"></a>[Cellular and GNSS](docs/alioth/cellular.md)
- <a id="nfc-reading-cards"></a>[NFC card reading](docs/alioth/nfc.md)
- <a id="apps-from-elsewhere-a-telegram-client"></a><a id="chinese"></a>[Apps, the terminal and languages](docs/alioth/apps.md)
- <a id="system-and-settings"></a><a id="sensors"></a><a id="gps"></a>[Gallery, settings, sensors and GPS](docs/alioth/gallery.md)
- <a id="the-phone-it-is-developed-on"></a>[The phone it is developed on](docs/alioth/status.md#the-phone-it-is-developed-on) · [Device tree and build notes](devices/redmi-k40/)

[Open an issue](https://github.com/xiongnemo/hakios-alioth/issues) for questions, bug reports and proposed fixes. Include a description, diff or patch. Pull requests are disabled. We apply patches by hand, gate behaviour changes behind boot arguments and credit contributors in the commit, the acknowledgements and the relevant option. Allow about 48 hours for a reply. Logs and retests help with replacement parts.

## Not in this repository

Apart from screenshots, the repository contains no iOS files. You build the system image from your own iOS 16.5 IPSW and extract firmware from your phone. No keys, certificates or activation materials are included. Apple account sign-in is outside the scope of the port.

## Thanks

This [HakiOS](https://github.com/oosexgang/hakios-os) port builds on the [Mi 10 port](https://github.com/JopangJovan/hackios-xnu-kernel-umi) for the same SoC family. See [upstream HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) for other phones.

[HakiOS](https://github.com/oosexgang/hakios-os) (the kernel, loader and user space this is built on),
[hackios-xnu-kernel-umi](https://github.com/JopangJovan/hackios-xnu-kernel-umi) (the Mi 10 port),
[Project Silicium](https://github.com/Project-Silicium/Mu-Silicium) (the UEFI stage), [ios-alioth](https://github.com/MrMoxing/ios-alioth)
(the first boot package for this phone, which this started from), FFT-infra's QcomXnuUsbDebug (the USB device driver)
and [Mesa](https://mesa3d.org/) (freedreno). The untethered start's layout in `boot_a` follows Project-Aloha's
[DualBootKernelPatcher](https://github.com/Project-Aloha/DualBootKernelPatcher) (MIT, the tail, the packer and the
checks here are our own code).

Cellular on this phone: `Otávio Henrique` ([@otaviomoraiis](https://t.me/otaviomoraiis) on Telegram), whose SDX55 port (on kit-v1.7.2, from the
Mi 10 / Mi 10S cellular bridge) is merged here (2026-12-05, off by default), including his [screenshots](docs/alioth/gallery.md), and call audio
(GitHub [@otaviomorais](https://github.com/otaviomorais), [issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7), 2026-12-09:
the voice mailbox between the modem and the audio DSP, the DSP's voice sessions, the earpiece route and the Speaker button,
off by default, `voice_audio`).

Touch on a replacement screen with a FocalTech part: [@areltiyan](https://github.com/areltiyan), who found that its reports carry 00 00 where the
CRC belongs and wrote the fix (`touch_crc0`, [issue #4](https://github.com/xiongnemo/hakios-alioth/issues/4)), and
[@songchiyu](https://github.com/songchiyu), who found that such a part's empty report slots are zeros, read as a finger held
at 0, 0, and fixed it in the input path (`touch_skip_zero`, [issue #18](https://github.com/xiongnemo/hakios-alioth/issues/18)).

The compute DSP's FastRPC caller (`cdsp=1`, all six checks pass on the phone, 2026-12-13): the upstream HakiOS kernel's `drivers/board/fastrpc.c` and `scm.h`
(vcvkk, APSL-2.0), whose file service, apps_mem mapping and TrustZone busy retry it follows.

Wi-Fi networks chosen and switched in Settings: [SunStarJ](https://github.com/SunStarJ).

The DSU data area on a fragmented install: [@jiesenx](https://github.com/jiesenx) ([issue #8](https://github.com/xiongnemo/hakios-alioth/issues/8)),
who found that MIUI's gsi_tool can lay a 48 GiB `userdata_gsi` out in 7692 extents, more than the loader kept, and tested the
higher limit.

Reports that moved this port forward: [@Potato4096](https://github.com/Potato4096) ([issue #1](https://github.com/xiongnemo/hakios-alioth/issues/1): USB host mode, for a phone whose touch panel had died), [@Sucharek233](https://github.com/Sucharek233) ([issue #2](https://github.com/xiongnemo/hakios-alioth/issues/2): a mainline Linux port with a working modem, pointers for cellular) and [@jiesenx](https://github.com/jiesenx) ([issue #3](https://github.com/xiongnemo/hakios-alioth/issues/3): the first replacement FocalTech screen, whose logs got its touch working).

Kit assembly and vibration on another phone: [@quanliew28](https://github.com/quanliew28) ([issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)): assemble.sh stopping on `MODEM=0` and the missing `dtc` check, with the patch, the AW8697's resonance trim found by comparing every register with Android's (`haptic_trim`), and its boost short circuit flag that Android ignores (`haptic_bst_ignore`), the quiet speakers of a phone without its factory calibration, the kit's macOS / Linux scripts (`start.sh`, `dsu.sh`,
`fetch-log.sh`, `assemble.sh` on a Mac), the first try of cellular with a SIM through the kit, and the A/B that keeps `bb_state` off.

Cellular with a SIM: [@edi194](https://github.com/edi194) ([issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)), who measured where the kit's cellular path stopped, also found that iOS's baseband updater wants the Mav17 images unpacked, and was the first with LTE data and SMS on the kit (their `bootstage` / `BasebandState` patch is `bb_state`), and the [screenshots with a SIM](docs/alioth/gallery.md), then dual SIM with 5G (2026-12-09): two physical SIMs on the stock CommCenter, data and SMS on both lines, and the empty Settings > Messages page fixed (`dualsim`), after the dual-SIM personality approach of [printlndarling/hakios-thyme](https://github.com/printlndarling/hakios-thyme), whose CommCenter library it uses, the port's author, Otávio (GitHub [@otaviomorais](https://github.com/otaviomorais)), the build check that stops a `MODEM=1` assembly when the Mav17 images are missing (kit 1.11).

Separate Metal depth and stencil attachments by [@ShouChenICU](https://github.com/ShouChenICU) ([#19](https://github.com/xiongnemo/hakios-alioth/issues/19)).

## Licensing

[LICENSE](LICENSE) sets out the split between [APSL 2.0](LICENSE.APSL) for the XNU changes and MIT for the rest of our work. See [NOTICE](NOTICE), [third-party licenses](THIRD_PARTY_LICENSES.md), [compliance](COMPLIANCE.md) and [legal notes](LEGAL.md).
