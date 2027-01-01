# 在 Redmi K40 / POCO F3 / 小米 Mi 11X（alioth）上运行 iOS 16

[English](README.md) · 中文

这套 [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) 移植让手机运行原版 **iOS 16.5（20F66）** 用户空间，底层是开源 XNU 内核和移植项目的引导程序、驱动。iOS 把手机识别为 iPhone X（`iPhone10,3`）。

**第一次建议从内存启动。** 电脑通过 `fastboot boot` 加载引导程序，不刷写手机。重启后会回到原来的 Android，Android 数据不变，这次在 iOS 里保存的内容会消失。

## 支持哪些手机

- **Redmi K40、POCO F3**（`alioth`，骁龙 870）。开发和日常测试用的是 K40，下面也列了 POCO F3 机主的实测。换过屏或其他配件的手机只能尽力支持。
- **小米 Mi 11X**（印度版 `aliothin`）。组装脚本认这个型号，手头没有实机测试记录。**Mi 11X Pro**（`haydnin`，骁龙 888）不支持。

## 能用的

下表区分了机主实测、实机截图和日志记录。各次测试的日期见[技术状态](docs/alioth/status.zh.md)，其余截图见[图库](docs/alioth/gallery.zh.md)。

| 项目 | 状态 | 测试依据与限制 |
|---|---|---|
| 显示 | 能用 | K40 日志里 120 Hz 面板每 8.2 ms 一次 TE 信号。实机试过调亮度、深色模式和旋转。 |
| 触摸、按键、振动 | 能用 | 机主在原装屏上试过点按、拖动和双指缩放。换屏机型见 [#18](https://github.com/xiongnemo/hakios-alioth/issues/18)。 |
| 图形和 Metal | 部分 | System Check 第 91 版的 Metal 测试通过 166 项，失败 0 项，跳过 44 项。大型 3D 游戏帧率偏低。 |
| Wi-Fi 和蓝牙 | 能用 | 实机截图和测试记录覆盖选网、配对、音频、低功耗蓝牙键盘和鼠标。 |
| 扬声器和麦克风 | 能用 | 在实机上试过 CS35L41 播放和语音备忘录录音。1.16 改为从文件读校准表，两个功放都能正常启动和播放（2027-01-01）。 |
| 相机和手电筒 | 部分 | 实机试过主摄和前摄取景、拍照，从控制中心开手电筒。一次启动只能用一颗后摄。 |
| 运动传感器、指南针和定位 | 能用 | Sensor Check 和定位日志记录了卫星定位与 Wi-Fi 定位。 |
| NFC 和红外 | 部分 | 机主读过真卡，用另一台手机的相机看到了红外闪光。不支持支付，没试过控制电视。 |
| 蜂窝网络 | 部分 | 社区机主试过 LTE、短信、语音通话和双卡 5G。默认关，开发机没有 SIM 卡。 |
| USB | 部分 | 实机试过 AFC、键鼠和在 Filza 里只读访问硬盘。「文件」还列不出盘里的内容。 |
| 充电和休眠 | 部分 | 日志记录了充电和面板休眠，熄屏耗电仍高。 |
| 保留数据和免电脑启动 | 部分 | iOS 的数据可以留在 DSU 里。2026-12-26 在开发机上用 iOS Boot 装过 kit 1.15 做出的双启动镜像，能进 iOS，关机后回到 Android。别的手机还没有反馈。 |
| 录屏 | 能 | 从控制中心录，存进相册；2027-01-02 实测约每秒 21 张，声音还没试（[#15](https://github.com/xiongnemo/hakios-alioth/issues/15)）。 |

## 截图

<p align="center">
  <img src="docs/alioth/screenshots/system/about.png" width="18%" alt="关于本机">
  <img src="docs/alioth/screenshots/games/minecraft-world-1.png" width="18%" alt="Minecraft：在世界里">
  <img src="docs/alioth/screenshots/graphics/gpu-check-scenekit.png" width="18%" alt="GPU Check：SceneKit 和 SpriteKit">
  <img src="docs/alioth/screenshots/system/bluetooth-keyboard-mouse.png" width="18%" alt="蓝牙：键盘和鼠标都已连接">
  <img src="docs/alioth/screenshots/gps/system-check-gps.png" width="18%" alt="System Check：GPS 卫星、信号强度和定位">
</p>

## 怎样得到能启动的包

1. 先看[组装指南](devices/redmi-k40/kit/README-kit.md#组装启动包)。手机要解锁引导程序，Android 里有 root 权限并开启 USB 调试。电脑留约 15 GB 空间。
2. 从 [Releases](https://github.com/xiongnemo/hakios-alioth/releases) 下载并解压 `alioth-kit-<版本>.zip`。手机停在 Android，运行 `assemble.bat`（Windows 需 WSL）或 `./assemble.sh`。升级到 1.16 请重新组装，让镜像带上 `fw/cs35l41/trims.bin`。
3. 进入生成的 `ios-alioth-k40/`，运行 `start.bat` 或 `./start.sh` 从内存启动。组装好的包只留给自己用。

### 不用发布版，直接从仓库启动

见指南中的[从源码组装](devices/redmi-k40/kit/README-kit.md#不用发布版直接从仓库启动)。[发布流程](.github/workflows/kit.yml)只生成可以公开分发的那一半。

## 还不能用的

- 不能登录 Apple 账号，不支持隔空投送、指纹和距离传感器。
- 2026-12-12 测得熄屏电流约 336 mA。面板和 GPU 已经休眠，显示引擎仍然通电。
- [DSU](devices/redmi-k40/kit/README-kit.md#保留数据) 占用手机存储，不用重新分区，系统镜像不加密。[双启动](docs/alioth/dualboot.md)还会写入 `boot_a`，平常开机仍进 Android。用 [iOS Boot](https://github.com/xiongnemo/alioth-boot-switch) 可指定下一次进 iOS。

## 文档目录

- [技术状态](docs/alioth/status.zh.md) · [开机参数](docs/alioth/boot-args.zh.md) · [Wi-Fi](docs/alioth/wifi-settings.md#zh) · [双卡](docs/alioth/dualsim.md)
- <a id="图形"></a><a id="游戏"></a><a id="metal"></a>[图形与游戏](docs/alioth/graphics.zh.md) · [Metal](docs/alioth/graphics.zh.md#metal)
- <a id="蓝牙键盘和鼠标"></a><a id="辅助功能"></a>[触摸、蓝牙键鼠、USB 和辅助功能](docs/alioth/input.zh.md)
- <a id="蜂窝网络社区移植进行中"></a><a id="蜂窝网络"></a>[蜂窝网络与卫星定位](docs/alioth/cellular.zh.md)
- <a id="nfc读卡"></a>[NFC 读卡](docs/alioth/nfc.zh.md)
- <a id="别处来的-apptelegram-客户端"></a><a id="中文"></a>[应用、终端和系统语言](docs/alioth/apps.zh.md)
- <a id="系统与设置"></a><a id="传感器"></a><a id="gps"></a>[图库、系统设置、传感器与 GPS](docs/alioth/gallery.zh.md)
- <a id="开发用的这台手机"></a>[开发用的这台手机](docs/alioth/status.zh.md#开发用的这台手机) · [设备代码和开发说明](devices/redmi-k40/)

有问题、建议或修复，请[开 issue](https://github.com/xiongnemo/hakios-alioth/issues)，可以直接描述改法，也可以贴 diff 或附补丁。仓库关闭了拉取请求，维护者会手工合并，影响行为的改动先加开机参数，并在提交、致谢和参数文档中署名。一般约两天看一次反馈，换过配件的手机尤其需要机主提供日志和复测结果。

## 这个仓库里没有的

除了上面的截图，没有任何 iOS 文件：系统镜像用你自己的 iOS 16.5 IPSW 构建。也没有厂商固件（从你自己的手机上提取），
没有密钥、证书或激活相关的东西。登录 Apple 账号不可能，也不是目标。

## 致谢

这是 [HakiOS](https://github.com/oosexgang/hakios-os) 在这款手机上的移植，基于同系列芯片的[小米 10 移植](https://github.com/JopangJovan/hackios-xnu-kernel-umi)。其他手机见 [HakiOS 主项目](https://github.com/oosexgang/hakios-xnu-kernel)。

[HakiOS](https://github.com/oosexgang/hakios-os)（本项目所基于的内核、引导程序和用户空间）、
[hackios-xnu-kernel-umi](https://github.com/JopangJovan/hackios-xnu-kernel-umi)（小米 10 移植）、
[Project Silicium](https://github.com/Project-Silicium/Mu-Silicium)（UEFI 阶段）、[ios-alioth](https://github.com/MrMoxing/ios-alioth)（这台手机的第一个启动包，本项目从它起步）、
FFT-infra 的 QcomXnuUsbDebug（USB 设备驱动）和 [Mesa](https://mesa3d.org/)（freedreno）。不用电脑启动时 `boot_a` 里的布局参照了
Project-Aloha 的 [DualBootKernelPatcher](https://github.com/Project-Aloha/DualBootKernelPatcher)（MIT，这里的尾巴、打包程序和检查都是我们自己写的）。

这台手机上的蜂窝网络：`Otávio Henrique` ([@otaviomoraiis](https://t.me/otaviomoraiis) on Telegram)。他基于 kit-v1.7.2 做的 SDX55 移植（源自小米 10 /
小米 10S 的蜂窝桥接）已经合并进本仓库（2026-12-05，默认关闭），[图库中的截图](docs/alioth/gallery.zh.md)也来自他，还有通话声音（GitHub
[@otaviomorais](https://github.com/otaviomorais)，[issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7)，2026-12-09：调制解调器和音频 DSP
之间的语音信箱、DSP 的语音会话、听筒路由和「扬声器」按钮，默认关闭，`voice_audio`）。

换过屏、带 FocalTech 触摸芯片的手机上的触摸：[@areltiyan](https://github.com/areltiyan)。他发现这块芯片的报告在 CRC 的位置是 00 00，并写了修复
（`touch_crc0`，[issue #4](https://github.com/xiongnemo/hakios-alioth/issues/4)），还有 [@songchiyu](https://github.com/songchiyu)。他发现这种芯片的空槽位全是 0，
被当成一根按在 0, 0 的手指，并在输入路径上修好了（`touch_skip_zero`，[issue #18](https://github.com/xiongnemo/hakios-alioth/issues/18)）。

在「设置」里选择和切换 Wi-Fi 网络：[SunStarJ](https://github.com/SunStarJ)。

碎片化安装下的 DSU 数据区：[@jiesenx](https://github.com/jiesenx)（[issue #8](https://github.com/xiongnemo/hakios-alioth/issues/8)）。他发现 MIUI 的 gsi_tool 会把 48 GiB 的 `userdata_gsi` 分成 7692 个 extent，超过了 loader 的上限，并测试了提高后的上限。

推动了这个移植的报告：[@Potato4096](https://github.com/Potato4096)（[issue #1](https://github.com/xiongnemo/hakios-alioth/issues/1)：USB 主机模式，起因是一台触摸屏坏了的手机）、[@Sucharek233](https://github.com/Sucharek233)（[issue #2](https://github.com/xiongnemo/hakios-alioth/issues/2)：一个基带能用的主线 Linux 移植，蜂窝网络的线索）、[@jiesenx](https://github.com/jiesenx)（[issue #3](https://github.com/xiongnemo/hakios-alioth/issues/3)：第一块换过的 FocalTech 屏，靠他的日志让触摸能用了）。

kit 组装和另一台手机上的振动：[@quanliew28](https://github.com/quanliew28)（[issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)）：assemble.sh 被 `MODEM=0` 卡住、没检查 `dtc`，附了补丁，逐个对比寄存器找出 AW8697 的谐振微调（`haptic_trim`），以及 Android 不理会的升压短路标志（`haptic_bst_ignore`），没有出厂校准的手机喇叭很小声，kit 的 macOS / Linux 脚本（`start.sh`、`dsu.sh`、`fetch-log.sh`、Mac 上的 `assemble.sh`），第一次通过 kit 插 SIM 卡试蜂窝网络，以及让 `bb_state` 保持关闭的对比测试。

插 SIM 卡的蜂窝网络：[@edi194](https://github.com/edi194)（[issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)）：测出 kit 的蜂窝路径停在哪里，也找到了 iOS 的基带更新程序要的是解包后的 Mav17 镜像，第一个在 kit 上用上 LTE 数据和短信（`bootstage` / `BasebandState` 补丁即 `bb_state`），[插 SIM 卡的截图](docs/alioth/gallery.zh.md)也来自 edi194，随后是带 5G 的双卡（2026-12-09）：原版 CommCenter 上两张实体 SIM 卡、两条线路的数据和短信，以及修好了空白的「设置 › 信息」页面（`dualsim`），双卡「机型配置」的做法来自 [printlndarling/hakios-thyme](https://github.com/printlndarling/hakios-thyme)，用的是它的 CommCenter 库，移植作者 Otávio（GitHub [@otaviomorais](https://github.com/otaviomorais)）写了缺少 Mav17 镜像时让 `MODEM=1` 组装停下的检查（kit 1.11）。

计算 DSP 的 FastRPC 调用端（`cdsp=1`，2026-12-13 实机六项检查都通过）参考了 HakiOS 上游内核的 `drivers/board/fastrpc.c` 和 `scm.h`（vcvkk，APSL-2.0），包括文件服务、apps_mem 映射和 TrustZone 忙时重试。

Metal 分离深度和模板附件补丁来自 [@ShouChenICU](https://github.com/ShouChenICU)（[#19](https://github.com/xiongnemo/hakios-alioth/issues/19)）。

## 许可

[LICENSE](LICENSE) 列明适用范围。XNU 改动按 [APSL 2.0](LICENSE.APSL) 发布，其余自有代码和文档用 MIT 许可。另见[声明](NOTICE)、[第三方许可](THIRD_PARTY_LICENSES.md)、[合规说明](COMPLIANCE.md)和[法律说明](LEGAL.md)。
