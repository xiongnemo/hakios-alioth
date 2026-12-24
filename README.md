# iOS 16 on the Redmi K40 / POCO F3 / Mi 11X (alioth)

English · [中文](README.zh.md)

> **Issues and fixes are welcome.** Found a bug, have a question, or know how something should be fixed? Please
> open an [issue](https://github.com/xiongnemo/hakios-alioth/issues). A fix is welcome right there too: a
> description, a diff or an attached patch. We apply it by hand (behind a boot-arg if it changes how the phone
> behaves) and credit you by name: in the commit, in the [Thanks](#thanks) below and in the documentation of the
> switch it adds. Pull requests are turned off for this repository only because of how this port is developed, not
> because contributions are unwelcome: a patch in an issue gets the same care.
> Phones that differ from a stock K40 (a replacement screen, other non-original parts) are supported on a
> best-effort basis: we cannot test them here, so those fixes depend on your logs and tests.
> The repository's owner is very busy in real life, so issues are read about once every two days: expect a
> turnaround of roughly 48 hours.

The stock iOS 16.5 (20F66) user space on the Redmi K40 / POCO F3 / Xiaomi Mi 11X (`alioth`, Snapdragon 870), running on the
open-source XNU kernel with our own boot loader and drivers. It is a port of [HakiOS](https://github.com/oosexgang/hakios-os)
to this phone, built on the Mi 10 port of the same SoC family
([hackios-xnu-kernel-umi](https://github.com/JopangJovan/hackios-xnu-kernel-umi)). HakiOS itself, the project as a
whole and its other phones, is at [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel); this phone's code is in
[devices/redmi-k40/](devices/redmi-k40/).

**By default nothing is flashed (a RAM boot).** The loader goes into RAM through `fastboot boot` from a computer, iOS
runs from RAM for one session, and a reboot brings the phone back to its own Android with its data untouched; the
kit's `start.bat` starts iOS this way. The system image can also be kept on the phone itself, as an Android DSU image
-- a file Android keeps in its own storage, with no repartitioning (see What works, Install).

**Optionally, without a computer** (untethered, since 2026-12-23): with the DSU install, Android's own boot image in
`boot_a` gets a small tail, the UEFI, the loader and the iOS bundle added ([dual boot](docs/alioth/dualboot.md)).
Every start is still Android, and the [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch) app restarts the
phone into iOS once; iOS still runs from RAM. `boot_a` is the one partition written, once, when the app installs it;
the app (or `fastboot flash boot_a` of the backup) writes the original back.

iOS sees the phone as an iPhone X (`iPhone10,3`).

## Screenshots

Taken on the phone with the side button and volume up. Network names and the phone's own addresses are hidden.

### Games

OpenGL ES 1/2/3 games run on the Adreno 650 in their own process, each in a GPU address space of its own.

<p>
  <img src="docs/alioth/screenshots/games/minecraft-title.png" width="420" alt="Minecraft PE 1.2.10: title screen">
  <img src="docs/alioth/screenshots/games/minecraft-world-1.png" width="420" alt="Minecraft: in a world">
  <img src="docs/alioth/screenshots/games/minecraft-world-2.png" width="420" alt="Minecraft: in a world">
</p>

Minecraft PE 1.2.10: title screen, and in a world at 60 fps.

<p>
  <img src="docs/alioth/screenshots/games/terraria-title.png" width="420" alt="Terraria 1.2: title screen">
  <img src="docs/alioth/screenshots/games/terraria-world-1.png" width="420" alt="Terraria: in a world">
  <img src="docs/alioth/screenshots/games/terraria-world-2.png" width="420" alt="Terraria: in a world">
</p>

Terraria 1.2: title screen, and in a world at 60 fps.

<p>
  <img src="docs/alioth/screenshots/games/sims3-title.png" width="420" alt="The Sims 3 Ambitions: title screen">
  <img src="docs/alioth/screenshots/games/sims3-create-a-sim.png" width="420" alt="The Sims 3 Ambitions: Create a Sim">
  <img src="docs/alioth/screenshots/games/sims3-house.png" width="420" alt="The Sims 3 Ambitions: at home">
  <img src="docs/alioth/screenshots/games/sims3-house-2.png" width="420" alt="The Sims 3 Ambitions: at home">
  <img src="docs/alioth/screenshots/games/sims3-town.png" width="420" alt="The Sims 3 Ambitions: the town">
</p>

The Sims 3 Ambitions (OpenGL ES 1, PVRTC textures decoded on the CPU): title screen, Create a Sim, at home, the
town; 62 fps.

<p>
  <img src="docs/alioth/screenshots/games/yamanote-rush-title.png" width="260" alt="Yamanote Rush: the title screen">
  <img src="docs/alioth/screenshots/games/yamanote-rush.png" width="260" alt="Yamanote Rush: in the cab at Harajuku, ready to depart">
  <img src="docs/alioth/screenshots/games/yamanote-rush-result.png" width="260" alt="Yamanote Rush: the driver's log after the run, over the blurred scene">
</p>

Yamanote Rush (App Store), a Metal game: the title screen, in the cab at Harajuku, and the driver's log at the end of
a run (over the blurred scene). It starts, drives and finishes a run, drawn
right with the 2026-12-23 fixes (in alioth since 2026-12-23, on by default; runs in rain too, which needed
`metal_tile_unresolve`), and its vibration
works: the rails rumble under the train as they should. The GPU hang that stopped it after a few minutes is fixed
(2026-12-24, on by default). Not there yet: 17 to 29 frames a second (the aim is 60); once, a frame
at a run's start showed bands of an older frame near the top.
How Metal works on this port and what is missing: [Metal](#metal) below.

### Graphics

<p>
  <img src="docs/alioth/screenshots/graphics/gpu-check-summary.png" width="260" alt="GPU Check: summary">
  <img src="docs/alioth/screenshots/graphics/gpu-check-scenekit.png" width="260" alt="GPU Check: SceneKit and SpriteKit">
</p>

[GPU Check](https://github.com/xiongnemo/ios-gpu-check) tests every graphics capability a game may need, one at a
time: 81 of 83 passed when these were taken; the two left need Metal, which the port did not have then (see What
works for Metal now).

### System and settings

<p>
  <img src="docs/alioth/screenshots/system/settings.png" width="260" alt="Settings">
  <img src="docs/alioth/screenshots/system/about.png" width="260" alt="About">
  <img src="docs/alioth/screenshots/system/battery.png" width="260" alt="Battery">
  <img src="docs/alioth/screenshots/system/display.png" width="260" alt="Display and Brightness">
  <img src="docs/alioth/screenshots/system/wifi.png" width="260" alt="Wi-Fi">
  <img src="docs/alioth/screenshots/system/bluetooth-pairing.png" width="260" alt="Bluetooth pairing">
  <img src="docs/alioth/screenshots/system/bluetooth-connected.png" width="260" alt="Bluetooth connected">
</p>

Settings; About (iOS 16.5 as an iPhone X); Battery, from the phone's fuel gauge; Display & Brightness; Wi-Fi;
Bluetooth pairing with another phone, then connected.

### Chinese

<p>
  <img src="docs/alioth/screenshots/system/language-list.png" width="260" alt="Settings, Add Language: 简体中文, 繁體中文 and 繁體中文（香港） among iPhone's languages">
  <img src="docs/alioth/screenshots/system/language-confirm.png" width="260" alt="Use Chinese, Simplified as the primary language?">
  <img src="docs/alioth/screenshots/system/language-chinese.png" width="260" alt="Language and Region in Chinese: 简体中文 the iPhone's language">
</p>

iOS in Chinese, simplified or traditional (kit 1.10): Settings > General > Language & Region > Add Language, 简体中文,
"Use Chinese, Simplified" -- SpringBoard restarts and the system is in Chinese. A boot from RAM starts in English
again; with `lang=zh-Hans` (or `lang=zh-Hant`) on the kernel's line it starts in Chinese, and the kit asks for the
language when it assembles the package (`boot\settings.txt`).

### Bluetooth keyboard and mouse

<p>
  <img src="docs/alioth/screenshots/system/bluetooth-keyboard-notes.png" width="260" alt="Notes, typed on a Bluetooth keyboard, with the mouse pointer">
  <img src="docs/alioth/screenshots/system/bluetooth-keyboard-mouse.png" width="260" alt="Bluetooth: a keyboard and a mouse connected">
</p>

A Bluetooth LE keyboard and a Logitech MX Master 2S, paired in Settings: typing in Notes, and the mouse's pointer
(the white ring, AssistiveTouch's pointer as on an iPhone). Both show their battery level. Built in since
2026-11-30 (images built from then on; see [the boot-args](docs/alioth/boot-args.md#bluetooth-keyboards-and-mice)).

<p>
  <img src="docs/alioth/screenshots/system/usb-disk-filza.png" width="260" alt="Filza: a USB SSD's FAT32 partition, 22 items, 28.8 GB free">
  <img src="docs/alioth/screenshots/system/usb-disk-files-location.png" width="260" alt="Files, Browse: the USB SSD's FAT32 partition, OPENCORE, under Locations with the external-drive icon">
</p>

USB host (OTG) mass storage: a 128 GB SSD in a USB enclosure on a USB-C OTG adapter, its FAT32 partition mounted
read only (`usbmsc=1`) and browsed in Filza, a file manager from its own repository (2026-12-03; the NTFS partition
as well). In the Files app the disk shows up under Locations as a drive of its own, the way an iPhone shows one
(2026-12-04, right; `usb_live=1`, started by hand for now), but opening it does not list its items yet (Not yet).
One file name is hidden.

### Cellular (a community port, work in progress)

<p>
  <img src="docs/alioth/screenshots/community/baseband-cellular.png" width="260" alt="Settings, Cellular: cellular data on, the carrier Vivo, 4G in the status bar">
  <img src="docs/alioth/screenshots/community/baseband-about.png" width="260" alt="About: Carrier VIVO 54.1, the modem's firmware SDX55_RMTEFS_PACK">
</p>

Cellular through the K40's external SDX55 modem -- a SIM, 4G and mobile data -- on a contributor's own K40, with
their port built on kit-v1.7.2 (port and screenshots by `Otávio Henrique` ([@otaviomoraiis](https://t.me/otaviomoraiis) on Telegram),
2026-12-03). Merged into this repository on 2026-12-05, off by default. On our phone, which has no SIM, the kernel
brings the modem up, and since 2026-12-07 iOS's baseband manager in CommCenter boots it too (`Baseband is ready`,
the radio `Online`; before that its updater found no images: the system image had only the `.bbfw` zip). Calls, SMS and mobile data with a SIM are not tried here yet. The device
identifiers in About are blacked out.

To try it: kit 1.11 or later, assembled with `MODEM=1` (it then pulls the modem's firmware from your phone, and fetches and
unpacks iOS's baseband firmware from the IPSW), and boot with `dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_irq=1 mdm_cc=1 sbx=2` (in `boot\settings.txt`).
Such a package starts in airplane mode with Wi-Fi and Bluetooth on (`airplane=1`): turn airplane mode off in Control Center
for the cellular radio.

What contributors report with a SIM once the images are unpacked (the fix kit 1.11 carries, [#6](https://github.com/xiongnemo/hakios-alioth/issues/6)): on
[@edi194](https://github.com/edi194)'s POCO F3, LTE data and SMS both ways in Messages (2026-12-07); on
[@quanliew28](https://github.com/quanliew28)'s POCO F3, LTE data (2026-12-08); in the port author's own build, outgoing and
incoming calls connect (2026-12-08), and with his call-audio patches ([issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7),
2026-12-09) he reports two-way audio on his POCO F3: loudspeaker, earpiece and the call screen's Speaker button. Those patches
are in this repository, off by default (the `voice_*` boot-args, [Call audio](docs/alioth/boot-args.md#call-audio-the-community-port-issue-7));
not tried here (no SIM). Dual SIM: on [@edi194](https://github.com/edi194)'s POCO F3 with two physical SIMs (2026-12-09), both
lines register on the stock CommCenter, also on 5G, with cellular data on the selected line and SMS on both; the line
is picked in Messages' compose screen (iOS 16.5 has no per-conversation SIM badge). That commit is in this repository too, off by default (`dualsim=1`
in a `MODEM=1` package, [Dual SIM](docs/alioth/dualsim.md)); not tried here (no SIM). eSIM is answered "not supported". Before kit 1.11, iOS never opened the baseband driver (Settings: "An update is required to use
cellular data"): its updater found no images.

<p>
  <img src="docs/alioth/screenshots/community/cellular-sim-about.png" width="200" alt="About: the network and the carrier, LTE in the status bar; IMEI and ICCID removed">
  <img src="docs/alioth/screenshots/community/cellular-sim-settings.png" width="200" alt="Settings, Cellular: cellular data on, 44.4 MB counted in the current period">
  <img src="docs/alioth/screenshots/community/cellular-sim-safari.png" width="200" alt="Safari loading apple.com over LTE">
</p>

On [@edi194](https://github.com/edi194)'s POCO F3 with a SIM, 2026-12-07: About with the carrier, Settings > Cellular with the data counted, Safari
over LTE (their screenshots, used with their permission; they removed the IMEI and ICCID).

**I cannot test anything cellular here, for real-life reasons.** Cellular stays the community port's: how far it
works is what its author and the people who run it report. Reports with logs are very welcome ([issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)
has the first try with a SIM through the kit), and fixes come from those who can test them -- applied by hand and
credited as the opening of this README says.

### NFC: reading cards

<p>
  <img src="docs/alioth/screenshots/nfc/bank.png" width="200" alt="NFC Reader: a bank card with two payment applications, eftpos and Visa Debit, its number masked">
  <img src="docs/alioth/screenshots/nfc/unionpay.png" width="200" alt="NFC Reader: a UnionPay card and the transaction log the card keeps, masked">
  <img src="docs/alioth/screenshots/nfc/amex.png" width="200" alt="NFC Reader: an American Express card from China, two applications, masked">
  <img src="docs/alioth/screenshots/nfc/jcb.png" width="200" alt="NFC Reader: a JCB credit card, masked">
  <img src="docs/alioth/screenshots/nfc/mastercard.png" width="200" alt="NFC Reader: a Mastercard with two applications, masked">
  <img src="docs/alioth/screenshots/nfc/t-union.png" width="200" alt="NFC Reader: a China T-Union card, its balance and rides">
  <img src="docs/alioth/screenshots/nfc/icoca.png" width="200" alt="NFC Reader: an ICOCA, its balance and rides with their fares">
  <img src="docs/alioth/screenshots/nfc/opal.png" width="200" alt="NFC Reader: an Opal card, its balance and the last tap">
  <img src="docs/alioth/screenshots/nfc/myki.png" width="200" alt="NFC Reader: a Myki card, its number only">
</p>

[NFC Reader](https://github.com/xiongnemo/ios-nfc-reader) reading real cards on the phone (2026-12-05): a bank card (both of its payment
applications), a UnionPay card (with the transaction log it keeps), American Express, JCB and Mastercard cards, a China T-Union card, an ICOCA, an Opal and a Myki. The phone's NFC chip, an NXP SN100, is driven by
this port's own NCI driver (`/dev/hakios-nfc`, on by default); the app only reads what a card shows to any reader.
Card numbers and ids, stations, terminals and dates are pixelated.

Other apps can read cards too, through Apple's Core NFC (`NFCTagReaderSession`: ISO 7816 and FeliCa tags): the
port has its own stand-in for iOS's nfcd, on by default (`corenfc=0` turns it off). NDEF sessions, ISO 15693
tags and the scanning sheet are not there yet.

### Accessibility

<p>
  <img src="docs/alioth/screenshots/accessibility/assistivetouch.png" width="260" alt="AssistiveTouch menu">
  <img src="docs/alioth/screenshots/accessibility/control-center.png" width="260" alt="Control Center with the AssistiveTouch button">
  <img src="docs/alioth/screenshots/accessibility/color-filters.png" width="260" alt="Color Filters: grayscale">
  <img src="docs/alioth/screenshots/accessibility/classic-invert.png" width="260" alt="Classic Invert on">
  <img src="docs/alioth/screenshots/accessibility/night-shift.png" width="260" alt="Night Shift">
  <img src="docs/alioth/screenshots/accessibility/auto-brightness.png" width="260" alt="Auto-Brightness">
</p>

AssistiveTouch and its menu; Control Center with the AssistiveTouch button; Color Filters; Classic Invert; Night Shift;
Auto-Brightness. Invert, Color Filters and Night Shift are done by the display engine's colour correction, as on an
iPhone, so screenshots do not show their colours: the screen does.

Tap to Wake (Settings > Accessibility > Touch) works as on an iPhone and starts off here: iOS has no proximity
sensor on this phone yet, so a touch in a pocket would wake it, and the side button does that until the switch is
turned on. iOS also knows the phone has no Home button: Accessibility shows a Side Button page, as on an iPhone X.

### Sensors

<p>
  <img src="docs/alioth/screenshots/sensors/sensor-check-light.png" width="260" alt="Ambient light and proximity">
  <img src="docs/alioth/screenshots/sensors/sensor-check-motion.png" width="260" alt="Motion sensors">
  <img src="docs/alioth/screenshots/sensors/sensor-check-power.png" width="260" alt="Battery, thermal state, microphone, cameras">
  <img src="docs/alioth/screenshots/sensors/sensor-check-display.png" width="260" alt="Orientation, volume buttons, display">
  <img src="docs/alioth/screenshots/sensors/sensor-check-touch.png" width="260" alt="Touch and haptics">
</p>

[Sensor Check](https://github.com/xiongnemo/ios-sensor-check) lists every sensor and hardware input an app can
reach, live: ambient light, accelerometer, gyroscope, device motion, battery, thermal state, microphone, cameras,
the display at 121 fps, touch and haptics.

### Apps from elsewhere: a Telegram client

<p>
  <img src="docs/alioth/screenshots/apps/nagram-chat-1.png" width="260" alt="Nagram (a Telegram client): a group chat">
  <img src="docs/alioth/screenshots/apps/nagram-chat-2.png" width="260" alt="Nagram: the same group chat">
</p>

[Nagram](https://github.com/NextAlone/Nagram-iOS), an open-source Telegram client, installed from its unsigned GitHub
release: the installer signs what it installs ad hoc, with the entitlements such an app needs (its app group, iCloud,
keychain), so it opens with its shared data, logs in and chats. Other people's names and pictures are hidden.

### GPS

<p>
  <img src="docs/alioth/screenshots/gps/system-check-gps.png" width="260" alt="System Check: GPS satellites, their signals and the fix">
</p>

[System Check](https://github.com/xiongnemo/ios-system-check)'s GPS tab: the satellites the modem's receiver sees
(GPS, BeiDou, GLONASS, Galileo, QZSS) with their signal strengths, its fix, and the same fix as iOS's location
services give it to apps. The position itself is hidden.

## What works

Each item has been checked on the phone.

| Area | |
|---|---|
| Display | 120 Hz (the panel's TE every 8.2 ms); brightness; dark mode; rotation |
| Accessibility | AssistiveTouch (the button, its menu, Control Center from it); Bold Text; Smart and Classic Invert; Color Filters (grayscale, the colour-blindness filters, tint); Night Shift; Auto-Brightness from the ambient light sensor. The colour effects are made by the display engine's colour correction, as on an iPhone |
| Graphics | The compositor and applications on the Adreno 650 through Mesa (freedreno): OpenGL ES 1, 2 and 3, GLKit, SceneKit, SpriteKit, Core Image; PVRTC textures decoded on the CPU; a GPU address space per process; a hung GPU is reset after about 2 s |
| Metal | Installed apps get a Metal device (this port's own driver, on the Adreno 650): Map draws with Metal at about 60 fps; SceneKit, SpriteKit, Core Image and Flutter run on it; System Check passes 98 of its 101 Metal tests; with `metal_plugin=1` (off by default) the accelerator also names this driver as its Metal plug-in, so Apple's own device discovery finds it and that test passes too (2026-12-13) |
| Modem and GPS | The external Snapdragon X55 modem is booted by the kernel over PCIe (MHI, Sahara, QRTR, QMI). GPS, BeiDou, GLONASS, Galileo and QZSS fixes go into iOS's location services, for every app; with assistance (network time, XTRA orbits, a Wi-Fi position) the first fix comes in 41–63 s. About shows the IMEI; Settings has its Cellular row. The cellular code (a community port, above) is merged, off by default; no SIM in our phone |
| Input | Touch screen with multitouch, power and volume buttons, vibration; Tap to Wake as on an iPhone (off by default here). Replacement (non-original) screens are best effort: one with a FocalTech touch part works with [`touch_crc0=1`](docs/alioth/boot-args.md) |
| Sound | Speakers (CS35L41), microphone (Voice Memos records) |
| Wi-Fi | Joins the network configured at build time, 5 GHz preferred; networks can also be chosen and switched in Settings > Wi-Fi (scan, password, switch: [SunStarJ](https://github.com/SunStarJ)'s work), and a package can be built with no network in it (`wifi_file=0`) |
| Bluetooth | Discoverable, scan, pairing, Bluetooth audio to speakers and headphones; Bluetooth LE keyboards and mice (pairing, typing, the pointer, their battery level) |
| Cameras | Camera.app preview and photos: the main camera (IMX582, autofocus) and the front one (S5K3T2); the ultra-wide (IMX355) or the macro (S5K5E9) as the back camera instead, chosen at boot. Magnifier shows its live picture, about 15 pictures a second (`cam_noprimary` and `cam_bigout`, on by default since 2026-12-17; `=0` turns either off) |
| Flashlight | From Control Center |
| Power | Battery level and charging; the cores' and the GPU's speed follow the load; the panel sleeps with the screen off |
| Sensors | Ambient light, accelerometer, gyroscope, device motion, compass (true north with location) through the sensor DSP |
| Location | The modem's GPS (above), and Wi-Fi positioning through Apple's location service |
| NFC | Reading cards: the phone's NXP SN100 through this port's own NCI driver (`nfc=2`, on by default since 2026-12-05) and the [NFC Reader](https://github.com/xiongnemo/ios-nfc-reader) app -- bank cards (EMV, every payment application on the card), China T-Union, Japan's IC cards (Suica, ICOCA, PASMO ... with station names), Opal, and Myki's number; each read from a real card (screenshots above). Read only: no card emulation, no payments (no Apple Pay), no writing to tags. Other apps read cards through Apple's Core NFC (`NFCTagReaderSession`: ISO 7816 and FeliCa tags), served by this port's stand-in for nfcd (on by default; `corenfc=0` turns it off) |
| USB | The PC sees an iPhone: pairing ("Trust This Computer", asked again at every boot), files over AFC. USB host (OTG): wired keyboards and mice, through an adapter or a hub, plugged in and out while iOS runs -- typing, the pointer, Caps Lock's light, the volume keys; the phone switches between host and device by itself (`usb=3`). USB disks (`usbmsc=1`, read only): FAT32, NTFS, exFAT, HFS+ and APFS partitions mounted when plugged in -- a 128 GB SSD behind a hub, its FAT32 and NTFS read on 2026-12-03; a file manager such as Filza browses them (screenshots above); in the Files app a disk appears in "On My iPhone" (its folders) and, with `usb_live=1` started by hand, under Locations as a drive of its own, but neither lists its items yet (Not yet) |
| Install | The system image on the phone's own storage as an Android DSU image: installed from Android (`gsi_tool`, root), unencrypted on the storage, no repartitioning, nothing of Android's moved, removed again with `gsi_tool wipe`; the loader reads it in 2.3 s instead of the 2.3 GB upload. On the development phone with its tools; the kit's `start.bat` does not use it yet |
| Starting without a computer | The dual boot from `boot_a` ([docs/alioth/dualboot.md](docs/alioth/dualboot.md)): the image is built on a PC from the phone's own `boot_a` (`tools/mkdualboot.py`; it holds Apple's files, so it is never published) and written with the [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch) app 0.4, which then starts iOS with one restart (`svc power reboot rtc`). Tried on 2026-12-23: written with the app; a plain restart gave Android with Magisk as before; the app's "start iOS" brought iOS up from the phone alone, the system image from the DSU; shutting down in iOS gave Android again (a charging cable was attached; the loader restarts the phone when the kernel hands back) |
| Apps | Unsigned, decrypted IPAs install from the PC at boot or with the on-phone installer; an app's data (a login, say) can be saved to the PC and is put back when it is installed at the next boot |
| Terminal | [Term](https://github.com/xiongnemo/ios-terminal) (ours, Termux-like) or NewTerm, with bash and the Procursus packages in `/var/jb`: `apt update`, `apt install`, the usual command-line tools. With the HFS+ data volume below the prefix and what apt installs stay between boots. In images built with `JB_ROOT=1` (first run 2026-12-03) |
| Data on the phone | With the DSU install, iOS's data volume (`/private/var`) can be an HFS+ volume on the phone's own storage instead of a RAM disk: about 48 GiB (Settings shows 52 GB), journaled, kept as it is written -- photos, apps and their data are there after a restart, with no save step. Off by default (`var_hfs=`, [boot-args](docs/alioth/boot-args.md#persistence-ios-s-data-on-android-s-dsu)); the first runs were on 2026-12-02, the kit does not use it yet. A system container an older build left without its access list is repaired at boot with `var_fix=1` (tried on 2026-12-13 on a container damaged on purpose) |

<p align="center">
  <img src="docs/alioth/screenshots/system/about-data-volume.png" width="420" alt="Settings, About: Capacity 52 GB, Available 50.37 GB, Photos 1 -- the HFS+ data volume after a restart">
</p>

Apps written for this port: [System Check](https://github.com/xiongnemo/ios-system-check) (GPU Check, Sensor Check and
Motion Test in one, with Metal and GPS tabs), [Map](https://github.com/xiongnemo/ios-map) (OpenStreetMap) and
[Term](https://github.com/xiongnemo/ios-terminal) (a terminal in the manner of Termux: extra keys, sessions, the
package manager's bash) and [NFC Reader](https://github.com/xiongnemo/ios-nfc-reader) (bank and transit cards). Their IPAs are on each repository's Releases page.

## Metal

iOS's own Metal framework stays; what is under it is this port's:

- **The device.** Installed apps get an `MTLDevice` from the port's driver (`/redwood/lib/libhakios.metal.dylib`):
  command buffers, render and compute encoders, buffers, textures, IOSurfaces and drawables. The system's own programs
  stay on OpenGL ES unless `ca_metal=1` (off by default). With `metal_plugin=1` (off by default) Apple's own device
  discovery finds the same driver.
- **The shaders.** An app's Metal shaders come as Apple's AIR (LLVM bitcode). The port translates AIR into Mesa's NIR
  (`tools/mesa/metal/air`), and Mesa's ir3 compiler -- the one Linux uses for Adreno GPUs -- compiles that for the
  Adreno 650. Translations are kept in a cache on disk.
- **The GPU work.** What the encoders record is replayed into Mesa 25.0.7's Gallium freedreno driver
  (`/redwood/lib/libhakios.air.dylib`), which writes the Adreno's command streams; the kernel's GPU driver runs them.
  freedreno draws in tiles in the GPU's own memory (GMEM), as Adreno GPUs are made to.

Tested: Map draws with Metal at about 60 fps; SceneKit, SpriteKit, Core Image and Flutter run on it; System Check's
Metal tab passed 125 of its 130 tests on a 2026-12-23 test build (4 skipped); the one that failed, metal.services,
passes on the default build since 2026-12-24 (the accelerator names the port's Metal plug-in). Yamanote Rush plays (Games, above). The Metal boot arguments (`metal_*`) are listed in
[docs/alioth/boot-args.md](docs/alioth/boot-args.md).

A GPU hang that stopped Yamanote Rush after 3 to 11 minutes is fixed (2026-12-24, on by default). The GPU's counters
showed vertex and fragment work each waiting for the other while draws of two different programs were on the GPU at
once; the driver now waits for the GPU to go idle before a draw whose program changes (`metal_fd_sync_prog`; `=0` turns
it off). On the phone the game then played 60 minutes without a hang; with `metal_fd_sync_prog=0` it hung 5 times in
30 minutes (2026-12-25). System Check 1.9's `metal.prog.overlap` checks for the overlap itself: it passes with the wait
and fails without it. Should the GPU hang anyway, the kernel resets it after about 2 seconds and the app goes on
drawing (`gpu_hang_forgive`, on by default).

Not there yet:

- **Speed in heavy 3D.** Yamanote Rush runs at 17 to 29 frames a second, held back by the GPU: its scene, drawn with
  4x multisampling, takes about 44 ms a frame because its 2.7 million triangles are processed again for every tile;
  sorting them into tiles (binning) and the shadow pass take about 7 ms each.
- **The compositor on Metal** is off by default (below).

## Not yet

- The system's own programs (the home screen) draw with OpenGL ES. The compositor can run on Metal (`ca_metal=1`, off by
  default): the screens tried so far draw right (2026-12-14), but it is not yet as smooth as with OpenGL ES. Measure is
  left out of the system image. Apple's Maps is in it again since 2026-12-24 and draws with the port's Metal driver
  (given to it by default through Metal's own discovery, `metal_plugin`): on the phone its map tiles load over Wi-Fi
  without a SIM and the standard map and the satellite view draw right; directions, search and transit were not tried.
- **iOS's data on the storage by default**: the HFS+ data volume (What works, "Data on the phone") needs the DSU install and is still switched on by hand (`var_hfs=`); without it the data volume is a RAM disk, empty at every boot. Not yet in the kit.
- **The untethered start from a kit package**: the kit builds the dual-boot image (`dualboot.bat` / `免电脑启动.bat`);
  tried so far as a dry run on the phone (it reads the phone, builds and checks the image, writes nothing), not yet
  installed with iOS Boot from a kit-made image. An untethered session keeps no log on the PC (there is none attached). Shutting down in iOS gives Android; to
  power the phone off, do it from Android. A Magisk update that patches `boot_a`
  again keeps the tail but drops the iOS bundle (then a restart into iOS gives Android, and the app says so).
- USB disks in the Files app: a disk shows up under Locations as a drive of its own (2026-12-04, `usb_live=1`, started by hand) and "On My iPhone" lists its folders, but a disk's items are not listed: under the reads of Files' extension the drive drops off USB, the blocker now; mounting it by itself when it is plugged in is still to do. Filza browses the disks. Writing to them (`usbmsc_write=1`) not tried. A disk's Location left from an earlier boot is removed at the next start.
- Cellular with a SIM (calls, SMS, mobile data) on our phone: the code is merged (above), but there is no SIM here to try it. NFC beyond reading cards: card emulation, Apple Pay, NDEF and ISO 15693 in Core NFC. The fingerprint sensor, the proximity sensor.
- **AirDrop: not supported.** AirDrop's link between two devices is AWDL, Apple's own Wi-Fi peer-to-peer protocol,
  which an iPhone's Broadcom Wi-Fi provides. This phone's Wi-Fi is a Qualcomm QCA6390, and its closed firmware has
  no monitor mode (Linux turned it off for this chip: "QCA6390 does not support monitor mode", commit 3f6e6c3291ed)
  and decides by itself when to change channels -- so AWDL cannot be built on it. Only an external USB Wi-Fi
  adapter could carry AWDL, which would be months of work; not planned. For files between devices on the same Wi-Fi
  the kit's `apps/` has [LocalSend](https://github.com/localsend/localsend) (Apache-2.0), built from its source by
  [ios-alioth-devtools](https://github.com/xiongnemo/ios-alioth-devtools); not tried here yet.
- Power: with the screen off the panel sleeps and the GPU is powered off, but the display engine stays powered and the
  chip does not reach its sleep states yet: about 336 mA from the battery with the screen off (2026-12-12), about 13 hours
  from full. The cores' deep idle (`cpu_suspend=0x7e`, off by default) works; what it saves is not measured yet.

How each part works, what was measured and what comes next: [docs/alioth/status.md](docs/alioth/status.md).
The boot-args -- which are on by default, which are in the daily line, and the ones that stay off until given: [docs/alioth/boot-args.md](docs/alioth/boot-args.md).

## The phone it is developed on

This port is developed and tested on one phone, and parts of it are still fitted to that phone rather than read from
yours:

| | |
|---|---|
| Model | Redmi K40, `M2012K11AC` (China), `hwc=CN`, SKU `nfc` |
| Memory, storage | 12 GB RAM, 256 GB UFS |
| Android on it | PixelOS 17.0 (Android 17, the build of 2026-11-12) |
| Modem firmware | `2.5.c1-gl-21664.3-0307_0159_075a1c585d` (Android's baseband version) |
| `reserved-memory` | as in [`prebuilt/device-tree.dtb`](devices/redmi-k40/prebuilt/device-tree.dtb): `removed_region@80b00000` (0x5300000 long), then `pil_gpu_region@8681a000`, `pil_slpi_region@88c00000`, `pil_adsp_region@8bb00000` among the others |

The Xiaomi Mi 11X (sold in India; the same hardware, codename `aliothin`) -- not tried here: the kit's scripts
accept it, but nothing of this port has been run on one. The Mi 11X Pro (`haydnin`, Snapdragon 888) is a different
phone and is **not** supported.

What is fitted to this phone so far:

- The device tree the boot stage hands the kernel is this phone's (`devices/redmi-k40/prebuilt/device-tree.dtb`), not
  your phone's.
- Three drivers put their firmware at addresses taken from this phone's `reserved-memory`: the GPU's zap shader
  (`pil_gpu_region`, `0x8681a000`), the sensor DSP (`pil_slpi_region`, `0x88c00000`) and the audio DSP
  (`pil_adsp_region`, `0x8bb00000`). Firmware can move these regions: on an 8 GB K40 with HyperOS 1.0 global firmware
  every region from `pil_camera_region` up is `0x5c00000` higher, and the GPU stalled at its start until it was given
  the right address ([#1](https://github.com/xiongnemo/hakios-alioth/issues/1)). Taking them from your own phone is
  planned.

To compare yours, in Android: `adb shell ls /proc/device-tree/reserved-memory/` lists the regions with their
addresses (no root needed); with root, `adb shell su -c 'cat /sys/firmware/fdt' > fdt.bin` gives the whole tree
(`dtc -I dtb -O dts fdt.bin`).

**If you try it on your own phone and something goes wrong, please
[open an issue](https://github.com/xiongnemo/hakios-alioth/issues).** Say which phone it is (model, RAM, region,
Android and firmware version) and what happened, and attach your `reserved-memory` list. Leave out anything personal:
the serial number, IMEI, Wi-Fi names and passwords, Bluetooth and MAC addresses.

## Getting a package you can boot

> The kits: [Releases](https://github.com/xiongnemo/hakios-alioth/releases) (`alioth-kit-<version>.zip`). Built by
> [the kit workflow](.github/workflows/kit.yml) from a tag `kit-v<version>`.

A bootable package has two halves, and only one of them can be published.

**What GitHub Actions builds** (from this repository's sources alone, published on the Releases page as
`alioth-kit-<version>.zip`):

| Folder | What is in it |
|---|---|
| `kernel/` | The XNU kernel with this phone's drivers |
| `userland/` | Our programs and libraries for iOS (OpenGL ES on Mesa, the USB daemon, the IPA installer and the rest), Mesa's OSMesa library, and the apps written for this port |
| `boot/` | The UEFI stage for this phone (Project Silicium) and its boot shim |
| `assemble/` | The scripts that make the other half on your computer, and `start.bat` |

**What is made on your computer**, because it cannot be redistributed: the system image (Apple's iOS files), the
phone's firmware (the vendor's), the loader's iPhone identity (taken from Apple's device tree) and your Wi-Fi password.

What you need: a Redmi K40 / POCO F3 / Xiaomi Mi 11X with its bootloader unlocked, USB debugging on and root in Android (Magisk or the
like: the DSPs' firmware, the Bluetooth firmware and the sensors' calibration are readable by root only; nothing is
written to the phone); a PC with Windows 10 or 11 and WSL, or Linux, or a Mac with Homebrew (the macOS / Linux scripts by
[@quanliew28](https://github.com/quanliew28), [issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5), from kit 1.11 on); about 15 GB of free disk space; an Internet
connection. The port is developed on Windows 10 (IoT Enterprise LTSC 2021, version 21H2, build 19044.7807)
with WSL 1 (Debian), and only there: Windows 11, WSL 2, Linux and macOS have not been tried by the developer. Your phone may differ
from the one this is developed on: see [The phone it is developed on](#the-phone-it-is-developed-on) above.

1. Download the kit from the Releases page and unpack it.
2. With the phone in Android and connected, run `assemble.bat` (or `assemble/assemble.sh` on Linux). It
   - downloads the iOS 16.5 IPSW for the iPhone X (`iPhone10,3`) from Apple's public servers and builds the system
     image from it, without decrypting or circumventing anything;
   - pulls the firmware the drivers need (GPU, audio, Wi-Fi, Bluetooth, sensors, cameras) from the phone's own Android;
   - asks for the Wi-Fi network iOS should join;
   - makes the loader's identity from the IPSW and builds the boot image;
   - writes the package folder, `ios-alioth-k40/`.
3. Run `start.bat` in that folder with the phone in Android. Nothing is flashed; a reboot brings Android back.

Keep the package to yourself: it holds Apple's files, the vendor's firmware and your Wi-Fi password.

### From the repository, without a release

A release kit is a fixed commit. Any other commit -- a fix that is not in a release yet, or your own change -- can be
booted in one of three ways, from the least work to the most:

1. **The dev build of that commit.** Every build of the [dev workflow](.github/workflows/dev.yml) leaves a kit for its
   commit: in [Actions](https://github.com/xiongnemo/hakios-alioth/actions/workflows/dev.yml), open the run of the
   commit and download the artifact `alioth-dev` (signed in to GitHub; kept 14 days). It holds
   `alioth-kit-dev-<commit>.zip`, a kit like a release's (with the Metal driver in it): unpack it and run `assemble`
   as above. This is how a fix gets tried before it is in a release.
2. **A kit built on your computer.** On Linux or WSL set up as [devices/redmi-k40/README.md](devices/redmi-k40/README.md)
   says (theos with the iOS 16.5 SDK, XNU's dependencies, clang and lld, Python 3):
   ```sh
   git clone https://github.com/xiongnemo/hakios-alioth.git && cd hakios-alioth   # (the alioth branch)
   bash devices/redmi-k40/kit/build-kit.sh ../kit-out    # -> ../kit-out/alioth-kit-<version>.zip, as GitHub's
   ```
   (it fetches the IPSW's files from Apple's servers first, only for our programs to link against), then unpack the
   zip and run `assemble` as above. `METAL=1` before `build-kit.sh` puts the Metal driver in.
3. **Every part by hand**, for working on the port: [devices/redmi-k40/README.md](devices/redmi-k40/README.md),
   "Building" (the kernel, the loader, the root disk and the system image, each on its own; the firmware pulled into
   `fw-*/`) and "Running" (`fastboot boot` of the loader, then `oem ramdisk`, `stage`, `oem run`). Nothing is written to
   the phone this way either.

## Not in this repository

Apart from the screenshots above, no file of iOS: you build the system image from your own copy of the iOS 16.5
IPSW. No vendor firmware either (it is pulled from your own phone), and no keys, certificates or activation. Signing
in to an Apple account is not possible and not a goal.

## Thanks

[HakiOS](https://github.com/oosexgang/hakios-os) (the kernel, loader and user space this is built on),
[hackios-xnu-kernel-umi](https://github.com/JopangJovan/hackios-xnu-kernel-umi) (the Mi 10 port),
[Project Silicium](https://github.com/Project-Silicium/Mu-Silicium) (the UEFI stage), [ios-alioth](https://github.com/MrMoxing/ios-alioth)
(the first boot package for this phone, which this started from), FFT-infra's QcomXnuUsbDebug (the USB device driver)
and [Mesa](https://mesa3d.org/) (freedreno). The untethered start's layout in `boot_a` follows Project-Aloha's
[DualBootKernelPatcher](https://github.com/Project-Aloha/DualBootKernelPatcher) (MIT; the tail, the packer and the
checks here are our own code).

Cellular on this phone: `Otávio Henrique` ([@otaviomoraiis](https://t.me/otaviomoraiis) on Telegram), whose SDX55 port (on kit-v1.7.2, from the
Mi 10 / Mi 10S cellular bridge) is merged here (2026-12-05, off by default), the screenshots above included; and call audio
(GitHub [@otaviomorais](https://github.com/otaviomorais), [issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7), 2026-12-09:
the voice mailbox between the modem and the audio DSP, the DSP's voice sessions, the earpiece route and the Speaker button;
off by default, `voice_audio`).

Touch on a replacement screen with a FocalTech part: [@areltiyan](https://github.com/areltiyan), who found that its reports carry 00 00 where the
CRC belongs and wrote the fix (`touch_crc0`, [issue #4](https://github.com/xiongnemo/hakios-alioth/issues/4)); and
[@songchiyu](https://github.com/songchiyu), who found that such a part's empty report slots are zeros, read as a finger held
at 0, 0, and fixed it in the input path (`touch_skip_zero`, [issue #18](https://github.com/xiongnemo/hakios-alioth/issues/18)).

The compute DSP's FastRPC caller (`cdsp=1`; all six checks pass on the phone, 2026-12-13): the upstream HakiOS kernel's `drivers/board/fastrpc.c` and `scm.h`
(vcvkk, APSL-2.0), whose file service, apps_mem mapping and TrustZone busy retry it follows.

Wi-Fi networks chosen and switched in Settings: [SunStarJ](https://github.com/SunStarJ).

The DSU data area on a fragmented install: [@jiesenx](https://github.com/jiesenx) ([issue #8](https://github.com/xiongnemo/hakios-alioth/issues/8)),
who found that MIUI's gsi_tool can lay a 48 GiB `userdata_gsi` out in 7692 extents, more than the loader kept, and tested the
higher limit.

Reports that moved this port forward: [@Potato4096](https://github.com/Potato4096) ([issue #1](https://github.com/xiongnemo/hakios-alioth/issues/1): USB host mode, for a phone whose touch panel had died), [@Sucharek233](https://github.com/Sucharek233) ([issue #2](https://github.com/xiongnemo/hakios-alioth/issues/2): a mainline Linux port with a working modem, pointers for cellular) and [@jiesenx](https://github.com/jiesenx) ([issue #3](https://github.com/xiongnemo/hakios-alioth/issues/3): the first replacement FocalTech screen, whose logs got its touch working).

Kit assembly and vibration on another phone: [@quanliew28](https://github.com/quanliew28) ([issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)): assemble.sh stopping on `MODEM=0` and the missing `dtc` check, with the patch; the AW8697's resonance trim found by comparing every register with Android's (`haptic_trim`), and its boost short circuit flag that Android ignores (`haptic_bst_ignore`); the quiet speakers of a phone without its factory calibration; the kit's macOS / Linux scripts (`start.sh`, `dsu.sh`,
`fetch-log.sh`, `assemble.sh` on a Mac); the first try of cellular with a SIM through the kit, and the A/B that keeps `bb_state` off.

Cellular with a SIM: [@edi194](https://github.com/edi194) ([issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)), who measured where the kit's cellular path stopped, also found that iOS's baseband updater wants the Mav17 images unpacked, and was the first with LTE data and SMS on the kit (their `bootstage` / `BasebandState` patch is `bb_state`), and the screenshots with a SIM above; then dual SIM with 5G (2026-12-09): two physical SIMs on the stock CommCenter, data and SMS on both lines, and the empty Settings > Messages page fixed (`dualsim`), after the dual-SIM personality approach of [printlndarling/hakios-thyme](https://github.com/printlndarling/hakios-thyme), whose CommCenter library it uses; the port's author, Otávio (GitHub [@otaviomorais](https://github.com/otaviomorais)), the build check that stops a `MODEM=1` assembly when the Mav17 images are missing (kit 1.11).
