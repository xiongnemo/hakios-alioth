# Applications and languages

[Home](../../README.md) · [中文](apps.zh.md) · [Screenshots](gallery.md)

Apps written for this port: [System Check](https://github.com/xiongnemo/ios-system-check) (GPU Check, Sensor Check and
Motion Test in one, with Metal and GPS tabs), [Map](https://github.com/xiongnemo/ios-map) (OpenStreetMap) and
[Term](https://github.com/xiongnemo/ios-terminal) (a terminal in the manner of Termux: extra keys, sessions, the
package manager's bash) and [NFC Reader](https://github.com/xiongnemo/ios-nfc-reader) (bank and transit cards). Their IPAs are on each repository's Releases page.

## Installing apps

Unsigned, decrypted IPAs install from the PC at boot or with the on-phone installer, an app's data (a login, say) can be saved to the PC and is put back when it is installed at the next boot.

## Apps from elsewhere: a Telegram client

[Nagram](https://github.com/NextAlone/Nagram-iOS), an open-source Telegram client, installed from its unsigned GitHub
release: the installer signs what it installs ad hoc, with the entitlements such an app needs (its app group, iCloud,
keychain), so it opens with its shared data, logs in and chats. Other people's names and pictures are hidden.

## Terminal

[Term](https://github.com/xiongnemo/ios-terminal) (ours, Termux-like) or NewTerm, with bash and the Procursus packages in `/var/jb`: `apt update`, `apt install`, the usual command-line tools. With the HFS+ data volume below the prefix and what apt installs stay between boots. In images built with `JB_ROOT=1` (first run 2026-12-03).

## Chinese

iOS in Chinese, simplified or traditional (kit 1.10): Settings > General > Language & Region > Add Language, 简体中文,
"Use Chinese, Simplified" -- SpringBoard restarts and the system is in Chinese. A boot from RAM starts in English
again, with `lang=zh-Hans` (or `lang=zh-Hant`) on the kernel's line it starts in Chinese, and the kit asks for the
language when it assembles the package (`boot\settings.txt`).

## Sharing files

**AirDrop: not supported.** AirDrop's link between two devices is AWDL, Apple's own Wi-Fi peer-to-peer protocol,
  which an iPhone's Broadcom Wi-Fi provides. This phone's Wi-Fi is a Qualcomm QCA6390, and its closed firmware has
  no monitor mode (Linux turned it off for this chip: "QCA6390 does not support monitor mode", commit 3f6e6c3291ed)
  and decides by itself when to change channels -- so AWDL cannot be built on it. Only an external USB Wi-Fi
  adapter could carry AWDL, which would be months of work, not planned. For files between devices on the same Wi-Fi
  the kit's `apps/` has [LocalSend](https://github.com/localsend/localsend) (Apache-2.0), built from its source by
  [ios-alioth-devtools](https://github.com/xiongnemo/ios-alioth-devtools), not tried here yet.
