# alioth kit: iOS 16.5 on the Redmi K40 / POCO F3 / Mi 11X

[中文](#组装启动包) · [English](#making-the-package) · [Releases](https://github.com/xiongnemo/hakios-alioth/releases)

## 组装启动包

**第一次请用内存启动。** 组装时只从手机读取固件，默认启动不刷机。重启就回到 Android，刚才在 iOS 里保存的东西也会消失。
[保留数据](#保留数据)和[免电脑启动](#免电脑启动)是两个单独的选项，都会写入手机。

### 准备工作

- Redmi K40、POCO F3（`alioth`）或小米 Mi 11X（同硬件的印度版 `aliothin`，开发者没试过）。
  你的手机可能与[开发用的这台](https://github.com/xiongnemo/hakios-alioth/blob/alioth/README.zh.md#开发用的这台手机)有差别。
  已解锁引导程序，Android 已开启 USB 调试并有 root 权限（如 Magisk）。读取音频和传感器 DSP 固件、蓝牙固件和传感器校准数据需要 root。
- 电脑能联网，约有 15 GB 可用空间。用 USB 线连接手机，让手机停在 Android。
- 开发者只在 Windows 10 IoT Enterprise LTSC 2021（21H2，19044.7807）和 WSL 1（Debian）上试过。
  Windows 11、WSL 2、Linux 和 macOS 未经开发者实测。自 1.11 起提供的 macOS / Linux 脚本由
  [@quanliew28](https://github.com/quanliew28) 编写（[issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)）。

| 电脑 | 先准备好 | 解压后运行 | 在生成的文件夹里启动 |
|---|---|---|---|
| Windows 10 / 11 | WSL 和一个 Linux 发行版。可在管理员 PowerShell 运行 `wsl --install` 后重启 | `assemble.bat` | `start.bat` 或 `启动.bat` |
| Linux | 命令行能找到 `adb` 和 `fastboot` | `./assemble.sh` | `./start.sh` |
| macOS | Homebrew，在区分大小写的卷上解压，详见 `assemble.sh` | `./assemble.sh` | `./start.sh` |

在 Mac 上先运行 `brew install coreutils sevenzip lld lzfse dtc android-platform-tools`。

### 第一次启动

1. 从 [Releases](https://github.com/xiongnemo/hakios-alioth/releases) 下载并解压 `alioth-kit-<版本>.zip`。如果你已在解压目录里看到这份指南，直接做下一步。
2. 按上表运行组装脚本。它从苹果公开服务器下载 iPhone X（`iPhone10,3`）的 iOS 16.5 IPSW（首次约 7.4 GB），
   解包所需文件，不解密、不绕过任何保护。手机提示时允许 shell 使用 root。
   `source/devices/redmi-k40/kit/pull-firmware.sh` 从本机 Android 读取 GPU、音频、Wi-Fi、蓝牙、传感器和相机等固件。
   依次选择网络、iOS 语言和屏幕选项。脚本用 `prebuilt/` 里的程序制作系统镜像和根盘，
   从苹果设备树取出引导程序所需的 iPhone 身份信息，再生成启动镜像和载荷。约一小时，大部分时间用于打包。
3. 在解压目录旁找到 `ios-alioth-k40/`。手机仍在 Android 并连着电脑时，在这个文件夹里运行上表最后一列的命令。
   包里有启动脚本和移植项目的应用，Windows 包还带有 Google 的 adb 和 fastboot。Linux / macOS 的 `--back`、`--args "k=v ..."`、`--keep-data` 等选项见 `start.sh` 文件开头。

**生成的启动包只留给自己用，不要转发。** 里面有苹果的文件、本机厂商固件，以及你选择预设的 Wi-Fi 密码。

**从旧版升级到 1.16 时请重新组装完整的包。** 电脑上的 `tools/cs35l41-trims.py` 把来自 Linux 的扬声器校准表（GPL-2.0-only）
生成为镜像里的 `fw/cs35l41/trims.bin`。以前这张表编在内核里，1.16 的内核配旧镜像会没有声音。

### 网络和语言

- 想让 iOS 每次自动连接，就在组装时输入网络信息（`wifi_file=1`），连上后可在「设置」里查看。
  想在手机上选，在询问网络名时直接回车，或用 `WIFI_SETUP=settings ./assemble.sh` 组装（`wifi_file=0`，包里不保存密码）。
  内存启动时在手机上选的网络只保持到重启。见 [Wi-Fi 设置](https://github.com/xiongnemo/hakios-alioth/blob/alioth/docs/alioth/wifi-settings.md#本次代码改动)。
- iOS 可选英文、简体中文或繁体中文。如果换过屏幕且触摸没有反应，在相应提示处选是。还可以追加启动参数。
  这些设置写入 `boot/settings.txt`，每次启动时生效。用 `设置.bat` 或 `settings.bat` 打开修改，不用重做镜像。
  重新组装时默认保留原文件。也可以用 `KIT_LANG=zh-Hans KIT_TOUCH=0 KIT_ARGS="..."` 预先作答。
- 从 1.16 起，**Windows 脚本**会根据系统显示语言给出中文或英文提示。`start.ps1`、`dsu.ps1` 和 `fetch-phone-log.ps1`
  支持 `-Lang zh` 或 `-Lang en`。例如在包目录运行 `powershell.exe -File .\start.ps1 -Lang en`。
  `start.bat` 不转发参数。中文命名的启动、DSU 和取手机日志批处理会选中文。这个选项不改变 iOS 的语言。

### 保留数据

**先看风险。** 这套 iOS 没有数据保护，数据区里的照片、消息、密码、钥匙串、应用数据和保留的日志都以明文存放。
即使设置了 iOS 锁屏密码，有 Android root、解锁的引导程序或 EDL 访问权限也能读到。Android 自己的数据仍按原方式加密。
删除 DSU 不能保证旧数据不可恢复。恢复出厂设置会移除 DSU。

Android 的动态系统（DSU）把文件放在 `/data`，不用重新分区或移动 Android 的数据。只在 PixelOS 和 Magisk 上验证过，
原厂 MIUI、HyperOS 和其他 root 方案未验证。需要动态分区和 `gsi_tool`。在 Android 下连接手机，先运行 `dsu.bat status` 看实际余量。

| iOS 数据区 | `/data` 大约要空出 |
|---|---|
| 16 GiB | 32 GiB |
| 32 GiB | 48 GiB |
| 48 GiB | 64 GiB |

另有 4 GiB 系统镜像区。预留空间取以下两者较大值，10 GiB 或 2.3 GB 副本加上 Virtual A/B 手机上 `gsid` 为 super 分区预留的大小。

| Windows 命令（均可加 `-DryRun` 只预演，不发给手机） | 说明 |
|---|---|
| `dsu.bat status`（`DSU状态.bat`） | 只读检查 root、DSU 支持、安装状态和剩余空间 |
| `dsu.bat install [-DataGiB 16\|32\|48] [-SystemOnly]`（`安装DSU.bat`） | **安装会清空原有 iOS 数据**。核对环境和空间，复制 `system.apfs` 并校验 SHA-256。手机端脚本独立于 USB 运行几分钟，用 `gsi_tool` 安装并随即禁用 Android 对它的启动。安装失败会取消并清理，记录见 `boot/dsu.json`。`-SystemOnly` 仅用系统镜像加快启动，个人数据仍在内存 |
| `start-keep-data.bat [-KeepLogs]`（`启动-保留数据.bat`） | 检查 root、已安装且禁用的 DSU（若启用则先禁用）和两个镜像文件。引导程序用 `oem dsu load` 读系统镜像，`oem verify` 对照 `boot/system.apfs.crc32` 核对长度及 CRC-32。核对失败会说明原因，退回内存启动，不改原数据 |
| `dsu.bat update`（`更新DSU.bat`） | 换包后用此命令更新。引导程序只覆盖系统镜像所在区域，读回校验后返回 Android，保留 iOS 数据。更新前新旧包的校验值不符时会从内存启动 |
| `dsu.bat reset-data` | `gsi_tool wipe-data` 清空数据区，下次保留数据启动会重建卷。旧块仍可能可读 |
| `dsu.bat remove`（`删除DSU.bat`） | `gsi_tool wipe` 删除系统镜像和数据区，删除再安装会从空白数据区开始 |

核对通过后，系统镜像几秒就能从手机读入，免去每次经 USB 传 2.3 GB。启用数据区时加上 `ufs=2 ufs_write=1 dsu_newfs=1`，
`/private/var` 保留设置、应用和照片。普通 `start.bat` 始终只用内存。Linux / macOS 见 `./dsu.sh` 和 `./start.sh --keep-data`，更新用 `./start.sh --update-dsu`。

不要用 Android 开发者选项里的「DSU 加载器」或「动态系统」，也不要点动态系统通知里的丢弃或重启，以免删除 iOS 数据或让 Android 尝试启动它。

### 获取日志

`fetch-log.bat` 或 `./fetch-log.sh` 取回引导程序保存的开头 256 KB 和最后 1 MB。
保留数据启动默认不存控制台日志（`logsave=0`）。需要完整日志时用 `start-keep-data.bat -KeepLogs` 或
`./start.sh --keep-data --keep-logs`，手机在 `/private/var/log/hakios` 最多保存 1 GB 明文日志。
iOS 运行时用 `fetch-phone-log.bat`（`取手机日志.bat`）或 `./fetch-phone-log.sh`，通过网络将最近几次的日志取到
`logs/phone-console-<time>.zip`。分享前先删掉网络名等个人信息。

### 免电脑启动

已安装 DSU 后，可选择[双启动](https://github.com/xiongnemo/hakios-alioth/blob/alioth/docs/alioth/dualboot.md)。**安装这一步会写 `boot_a`**。
保留原来的 Android 启动镜像，在空余处放入选择程序、UEFI、引导程序和 iOS 载荷（内核、根盘、保留数据参数和 `boot/settings.txt`）。
组装时 `LOADER_BOOTPART=1` 生成的引导程序沿用同一份 iPhone 身份信息。相关文件在 `boot/dualboot/`，
包括 UEFI、来自 `prebuilt/dualboot-tail.bin` 的尾部、`mkdualboot.py` 和 `check.py`。

1. 运行 `dualboot.bat make`（`免电脑启动.bat`，在 WSL 中调用包内的 adb.exe），Linux / macOS 用 `python3 dualboot.py make`。
   核对 root、当前槽 a 和 DSU 镜像。首次在手机备份 `boot_a` 到 `/sdcard/Documents/iOSBoot/boot_a-original.img`，
   从这份备份生成 `boot_a-dualboot.img`，经 `check.py` 核对后放在备份旁边。`--dry-run` 不写手机。
2. 在 [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch/releases) 0.4 或更新版里选 **Install the dual boot**。
   应用核对备份、镜像来源和当前 `boot_a`，写入后再读回校验。选 **Start iOS** 只启动一次 iOS。普通重启仍进 Android，iOS 关机或重启也回到 Android。彻底关机请在 Android 操作。

恢复用应用的 **Restore boot_a**，或用本机对应的原始备份执行 `fastboot flash boot_a boot\dualboot\boot_a-original.img`。
换包后先 `dsu.bat update`，再 `dualboot.bat make`，然后重新安装。Magisk 重新修改 `boot_a` 可能留下尾部却丢掉 iOS 载荷。
免电脑启动时引导程序不留日志，排错请用电脑运行 `start-keep-data.bat`。

2026-12-26 在开发机上装过 kit 1.15 的 `dualboot.py make` 做出的镜像：用 iOS Boot 写入并读回核对，iOS 能启动，数据还在，拔掉线关机后回到 Android。
Wi-Fi 没有自动重连，要在设置里点一下。应用里的 **Restore boot_a** 也试过。

### 不用发布版，直接从仓库启动

- 登录 GitHub，在 [dev 工作流](https://github.com/xiongnemo/hakios-alioth/actions/workflows/dev.yml) 打开相应提交，下载保留 14 天的 `alioth-dev`。
  里面的 `alioth-kit-dev-<提交>.zip` 带 Metal 驱动，解压后按上文组装。
- 本地构建套件需要 Linux 或 WSL、theos 和 iOS 16.5 SDK、XNU 依赖、clang、lld 和 Python 3。
  按[设备构建说明](https://github.com/xiongnemo/hakios-alioth/blob/alioth/devices/redmi-k40/README.md#building-linux-or-wsl)准备环境后执行下面两行。
  构建时从苹果服务器取 IPSW 里的文件供程序链接，发布包中不带这些文件。给第二行加前缀 `METAL=1` 可带上 Metal 驱动。
- 如果逐项开发，按设备文档的 Building 和 Running 分别构建内核、引导程序、根盘和系统镜像，固件提取到 `fw-*/`。
  `fastboot boot` 加载引导程序后依次用 `oem ramdisk`、`stage`、`oem run`，也只用内存。

```sh
git clone --branch alioth https://github.com/xiongnemo/hakios-alioth.git && cd hakios-alioth
bash devices/redmi-k40/kit/build-kit.sh ../kit-out
```

解压 `../kit-out/alioth-kit-<版本>.zip`，按上文组装。发布版由 [kit 工作流](https://github.com/xiongnemo/hakios-alioth/blob/alioth/.github/workflows/kit.yml)
在 `kit-v<版本>` 标签构建。压缩包的文件清单见[中英对照表](#kit-contents)。

## Making the package

**Use a RAM boot first.** Assembly reads the phone's firmware. A normal start flashes nothing. Rebooting brings
Android back and drops everything saved in iOS during that session. [Keeping data](#keeping-ioss-data-optional)
and [starting without a computer](#starting-without-a-computer-optional) are separate options that write to the phone.

### What you need

- A Redmi K40, POCO F3 (`alioth`) or Xiaomi Mi 11X (the same hardware sold in India as `aliothin`, untested here).
  You need an unlocked bootloader. Enable USB debugging and have root in Android (such as Magisk).
  Reading the audio and sensor DSP firmware, Bluetooth firmware and sensor calibration needs root.
  Compare your phone with [the development phone](https://github.com/xiongnemo/hakios-alioth/blob/alioth/README.md#the-phone-it-is-developed-on).
- Internet access, about 15 GB free on the computer and the phone connected by USB, running Android.
- The developer has tried Windows 10 IoT Enterprise LTSC 2021 (21H2, build 19044.7807) with WSL 1 (Debian)
  only. The developer has not tested Windows 11, WSL 2, Linux or macOS. The macOS and Linux scripts are by
  [@quanliew28](https://github.com/quanliew28) ([issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)), included since kit 1.11.

| Computer | Prepare | In the unpacked kit | In the finished package |
|---|---|---|---|
| Windows 10 / 11 | WSL with a Linux distribution. To install WSL, run `wsl --install` in administrator PowerShell and restart | `assemble.bat` | `start.bat` or `启动.bat` |
| Linux | Put `adb` and `fastboot` on the command path | `./assemble.sh` | `./start.sh` |
| macOS | Homebrew and a case-sensitive volume for the kit. See `assemble.sh` | `./assemble.sh` | `./start.sh` |

On macOS run `brew install coreutils sevenzip lld lzfse dtc android-platform-tools` first.

### First boot

1. Download `alioth-kit-<version>.zip` from [Releases](https://github.com/xiongnemo/hakios-alioth/releases) and unpack it.
   If you are reading the copy in that folder, go to step 2.
2. Run the assembly command in the table. It downloads the iOS 16.5 IPSW for iPhone X (`iPhone10,3`) from
   Apple's public servers (about 7.4 GB the first time) and extracts the files without decrypting or circumventing anything.
   Allow root for the shell when the phone asks. `source/devices/redmi-k40/kit/pull-firmware.sh` reads firmware for the GPU,
   audio, Wi-Fi, Bluetooth, sensors and cameras from the phone's own Android. Choose the network, iOS language and touch option.
   The script builds the system image and root disk with the programs in `prebuilt/`, takes the loader's iPhone identity
   from Apple's device tree, and builds the boot image and payload. Allow about an hour, mostly for packing.
3. Open `ios-alioth-k40/` beside the kit. With the phone still in Android and connected, run the start command
   in the last column. This folder contains the startup scripts, apps for the port and, on Windows, Google's adb and
   fastboot. On Linux and macOS the top of `start.sh` lists options such as `--back`, `--args "k=v ..."` and `--keep-data`.

**Keep the finished package private.** It contains Apple's files, the vendor's firmware and any Wi-Fi password you preset.

**Moving to 1.16? Assemble the complete package again.** On your computer, `tools/cs35l41-trims.py` generates
`fw/cs35l41/trims.bin` in the image from Linux's CS35L41 speaker calibration tables (GPL-2.0-only). Earlier kernels
included the tables. A 1.16 kernel with an older image gives no sound.

### Wi-Fi and languages

- To join a network automatically at each boot, enter its details during assembly (`wifi_file=1`). Settings shows
  the connection. To choose on the phone, press Enter at the network name prompt or use `WIFI_SETUP=settings ./assemble.sh`
  (`wifi_file=0`, no password in the package). In a RAM boot the choice lasts until restart.
  See [Wi-Fi in Settings](https://github.com/xiongnemo/hakios-alioth/blob/alioth/docs/alioth/wifi-settings.md).
- Choose English, Simplified Chinese or Traditional Chinese for iOS. Answer yes to the replacement screen question
  if touch does not respond on a replacement. You can add boot arguments. Each start uses `boot/settings.txt`.
  Edit it with `settings.bat` or `设置.bat` without assembling again. Reassembly keeps the file by default.
  `KIT_LANG=zh-Hans KIT_TOUCH=0 KIT_ARGS="..."` answers the prompts in advance.
- From 1.16 the **Windows scripts** prompt in Chinese or English according to the Windows display language. Use `-Lang zh` or `-Lang en`
  with `start.ps1`, `dsu.ps1` or `fetch-phone-log.ps1`. For example, run `powershell.exe -File .\start.ps1 -Lang en`
  in the package folder. `start.bat` does not forward arguments. The Chinese-named launch, DSU and phone log
  batch files request Chinese. This setting does not change the language of iOS.

### Keeping iOS's data (optional)

**Read this before installing.** This port has no iOS Data Protection. Photos, messages, passwords, the keychain,
app data and retained logs are stored **unencrypted**. Android root, an unlocked bootloader or EDL access suffices
to read them even if you set an iOS passcode. Android's own data stays encrypted as before. Removing the DSU does
not guarantee erasure. A factory reset removes the DSU.

Android's Dynamic System (DSU) stores files under `/data` without repartitioning or moving Android's data.
Only PixelOS with Magisk has been verified. Stock MIUI, HyperOS and other root solutions are untested.
You need dynamic partitions and `gsi_tool`. Connect the phone in Android and run `dsu.bat status` for actual space requirements.

| iOS data area | Approximate free space needed in `/data` |
|---|---|
| 16 GiB | 32 GiB |
| 32 GiB | 48 GiB |
| 48 GiB | 64 GiB |

The allowance includes 4 GiB for the system image and the larger of 10 GiB for Android or the 2.3 GB copy
plus the size of the super partition that `gsid` keeps free on Virtual A/B phones.

| Windows command (add `-DryRun` to print commands without sending them) | What happens |
|---|---|
| `dsu.bat status` (`DSU状态.bat`) | Checks root, support, installed DSU and space. Read only |
| `dsu.bat install [-DataGiB 16\|32\|48] [-SystemOnly]` (`安装DSU.bat`) | **Each install starts iOS data over.** Checks requirements and space, copies `system.apfs` and verifies SHA-256. A script on the phone runs independently of USB for a few minutes, installs with `gsi_tool` and immediately disables DSU for Android boots. A failed install is cancelled and wiped. See `boot/dsu.json` for the installation record. `-SystemOnly` uses just the system image for faster startup, keeping personal data in RAM |
| `start-keep-data.bat [-KeepLogs]` (`启动-保留数据.bat`) | Checks root, the installed and disabled DSU (disabling it first if enabled) and both image files. The loader reads the system image with `oem dsu load` and checks length and CRC-32 against `boot/system.apfs.crc32` with `oem verify`. A failed check gives a reason and a RAM boot, leaving the data untouched |
| `dsu.bat update` (`更新DSU.bat`) | After reassembly a checksum mismatch makes the script boot the new package from RAM. Run this command to replace only the DSU system image. The loader reads it back, verifies it and returns to Android, keeping iOS data |
| `dsu.bat reset-data` | `gsi_tool wipe-data` empties iOS data. The next keep-data boot makes a fresh volume. Old blocks may remain readable |
| `dsu.bat remove` (`删除DSU.bat`) | `gsi_tool wipe` removes the system image and data area. Reinstalling starts with empty data |

After verification the image loads in seconds without a 2.3 GB USB transfer. With the data area enabled,
`ufs=2 ufs_write=1 dsu_newfs=1` keeps settings, apps and photos under `/private/var`. Ordinary `start.bat` always
uses RAM. On macOS or Linux see `./dsu.sh` and `./start.sh --keep-data`. Update with `./start.sh --update-dsu`.

Avoid Android's DSU Loader or Dynamic System in Developer options and Discard or Restart on its notification.
They can delete iOS data or make Android try to boot the DSU.

### The phone's whole console log

`fetch-log.bat` or `./fetch-log.sh` reads the first 256 KB and last 1 MB kept by the loader.
Keep-data boots disable console storage by default (`logsave=0`). For full logs use `start-keep-data.bat -KeepLogs`
or `./start.sh --keep-data --keep-logs`. The phone stores up to 1 GB unencrypted in `/private/var/log/hakios`.
While iOS runs, `fetch-phone-log.bat` (`取手机日志.bat`) or `./fetch-phone-log.sh` fetches recent boots over
the network into `logs/phone-console-<time>.zip`. Remove network names and other personal information before sharing.

### Starting without a computer (optional)

With a DSU installed you can set up [dual boot](https://github.com/xiongnemo/hakios-alioth/blob/alioth/docs/alioth/dualboot.md).
**Installation writes to `boot_a`.** The Android boot image stays in place. The selector, UEFI, loader and iOS
bundle (kernel, root disk, keep-data arguments and `boot/settings.txt`) use its spare space. The `LOADER_BOOTPART=1`
loader built during assembly uses the same iPhone identity. `boot/dualboot/` includes the UEFI, the tail from
`prebuilt/dualboot-tail.bin`, `mkdualboot.py` and `check.py`.

1. Run `dualboot.bat make` (`免电脑启动.bat`, WSL with the package's adb.exe) or `python3 dualboot.py make` on
   macOS or Linux. It checks root, slot a and the DSU system image. It backs up `boot_a` once on the phone at
   `/sdcard/Documents/iOSBoot/boot_a-original.img`, builds `boot_a-dualboot.img` from that backup, checks it with
   `check.py` and places it next to the backup. `--dry-run` writes nothing to the phone.
2. In [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch/releases) 0.4 or later, select **Install the dual boot**.
   The app checks the backup, image source and current `boot_a`, then writes and reads it back. **Start iOS** starts iOS once.
   A normal restart, an iOS shutdown or an iOS restart gives Android. To power off, do so from Android.

Undo with **Restore boot_a** in the app or `fastboot flash boot_a boot\dualboot\boot_a-original.img` using this
phone's own original backup. After a package change run `dsu.bat update`, `dualboot.bat make` and install again.
A Magisk update that repatches `boot_a` can leave the tail while dropping the iOS bundle. The loader keeps no
untethered log. For diagnosis run `start-keep-data.bat` from the computer.

On our phone, 2026-12-26: the image `dualboot.py make` made from kit 1.15 was installed with iOS Boot and read back.
iOS started with its kept data, and shutting it down with the cable out returned to Android. Wi-Fi did not rejoin
by itself, it had to be tapped in Settings. **Restore boot_a** in the app was tried too.

### From the repository, without a release

- Sign in to GitHub, open the commit's [dev workflow](https://github.com/xiongnemo/hakios-alioth/actions/workflows/dev.yml) run and download
  `alioth-dev` (retained for 14 days). Unpack `alioth-kit-dev-<commit>.zip`, which includes Metal, and assemble as above.
- To build a kit locally, prepare Linux or WSL with theos, the iOS 16.5 SDK, XNU dependencies, clang, lld and Python 3.
  See the [device build notes](https://github.com/xiongnemo/hakios-alioth/blob/alioth/devices/redmi-k40/README.md#building-linux-or-wsl).
  Run the two lines below. The build fetches IPSW files from Apple for linking only. Prefix the second command
  with `METAL=1` to include the Metal driver.
- For work on individual components see Building and Running in the device notes. Build the kernel, loader, root disk
  and system image separately with firmware under `fw-*/`. Use `fastboot boot` for the loader, then `oem ramdisk`,
  `stage` and `oem run`. This also runs from RAM.

```sh
git clone --branch alioth https://github.com/xiongnemo/hakios-alioth.git && cd hakios-alioth
bash devices/redmi-k40/kit/build-kit.sh ../kit-out
```

Unpack `../kit-out/alioth-kit-<version>.zip` and assemble as above. The [kit workflow](https://github.com/xiongnemo/hakios-alioth/blob/alioth/.github/workflows/kit.yml)
builds releases from `kit-v<version>` tags.

## Kit contents

| Path | 套件内容 | In the kit |
|---|---|---|
| `prebuilt/kernel-k40.bin` | 带设备驱动的 XNU 内核，不含固件 | XNU with the phone's drivers, no firmware |
| `prebuilt/userland/` | 移植程序和库，包括基于 Mesa 的 OpenGL ES、OSMesa、USB 守护进程和 IPA 安装器 | Port programs and libraries including OpenGL ES on Mesa, OSMesa, USB daemon and IPA installer |
| `prebuilt/BUILD`, `prebuilt/SHA256SUMS` | 构建来源和校验值 | Build provenance and checksums |
| `source/` | 对应提交的源码和组装脚本 | Sources and assembly scripts at the kit's commit |
| `source/devices/redmi-k40/prebuilt/` | Project Silicium 的 UEFI 和启动垫片 | Project Silicium UEFI and boot shim |
| `prebuilt/dualboot-tail.bin` | 可选双启动用的尾部 | Tail for optional dual boot |
| `assemble.bat`, `assemble.sh` | 在电脑上组装启动包 | Assemble the package on your computer |
