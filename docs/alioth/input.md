# Touch, keyboards, pointers and USB

[Home](../../README.md) · [中文](input.zh.md) · [Screenshots](gallery.md)

## Touch

The stock panel supports multitouch. Power, volume and vibration work on the test phone.

A replacement FocalTech panel may need `touch_crc0=1` ([#4](https://github.com/xiongnemo/hakios-alioth/issues/4)). [#18](https://github.com/xiongnemo/hakios-alioth/issues/18) used `touch_read_ctrl=0x80`. In kit 1.16, `touch_skip_zero=1` drops empty slots that looked like a second finger. A touch at exactly (0, 0) is also lost. Use `touch_skip_zero=0` to go back.

## Bluetooth keyboard and mouse

A Bluetooth LE keyboard and a Logitech MX Master 2S, paired in Settings: typing in Notes, and the mouse's pointer
(the white ring, AssistiveTouch's pointer as on an iPhone). Both show their battery level. Built in since
2026-11-30 (images built from then on, see [the boot-args](boot-args.md#bluetooth-keyboards-and-mice)).

## USB

- **Connected to a computer.** The PC sees an iPhone. Pair again after each boot at “Trust This Computer” to transfer files over AFC.
- **Host mode (`usb=3`).** A wired keyboard and mouse can be plugged in and removed through an OTG adapter or a hub while iOS runs. Typing, the pointer, the Caps Lock light and volume keys work. The phone switches between host and device automatically.
- **Disks.** `usbmsc=1` mounts FAT32, NTFS, exFAT, HFS+ and APFS read-only. On 2026-12-03 we browsed the FAT32 and NTFS partitions of a 128 GB SSD through a USB-C enclosure, OTG adapter and hub in Filza, installed from its own repository.

Files shows the disk's folders under “On My iPhone”. On 2026-12-04 a manual mount with `usb_live=1` also made the drive appear under Locations. Automatic registration there is unfinished. Neither view lists the contents because the drive disconnects during reads by the Files extension. Stale Locations are removed on the next boot. Disk writes (`usbmsc_write=1`) have not been tested. One file name is hidden in the [screenshots](gallery.md#bluetooth-keyboard-and-mouse).

## Accessibility

AssistiveTouch and its menu, Control Center with the AssistiveTouch button, Color Filters, Classic Invert, Night Shift,
Auto-Brightness. Invert, Color Filters and Night Shift are done by the display engine's colour correction, as on an
iPhone, so screenshots do not show their colours: the screen does.

Tap to Wake (Settings > Accessibility > Touch) works as on an iPhone and starts off here: iOS has no proximity
sensor on this phone yet, so a touch in a pocket would wake it, and the side button does that until the switch is
turned on. iOS also knows the phone has no Home button: Accessibility shows a Side Button page, as on an iPhone X.

Bold Text, Smart Invert and Classic Invert all work on the test phone.
