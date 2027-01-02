# 技术状况

[English](status.md) · 中文

截至 2027 年 1 月 1 日。适用于 Redmi K40 / POCO F3 / 小米 Mi 11X（骁龙 870 / SM8250）的 iOS 16.5 移植。
除注明的社区报告外，下列实测和数据都来自开发用的 Redmi K40（`alioth`）。印度版 Mi 11X（`aliothin`）在这里没测过。
[开机参数](boot-args.zh.md)区分了代码默认值、日常启动行（`devices/redmi-k40/boot.args`）和需要手动开启的功能。

## 启动过程

1. 在 Android 下 `adb reboot bootloader`，然后用 `fastboot boot` 启动一个镜像：里面是启动垫片、这台手机的 UEFI 阶段、
   我们的引导程序和手机的设备树。原厂 bootloader 从内存运行它，不写入任何东西。
2. 引导程序通过 USB 提供 fastboot（它自己的 DWC3 驱动，约 40 MB/s）：先把系统镜像收进内存——经 USB 传（`fastboot stage`，
   2.3 GB 约 56 秒），或者从手机自己的存储读（装成 Android DSU 镜像时，`oem dsu load`，2.3 秒）——再收载荷：内核、根盘和启动参数。
3. XNU（`xnu-8796.121.2`，加上 HakiOS 补丁和这台手机的驱动）在 7 个核心上启动（`bootcpu=7 cpus=7`）。第 8 个核心留给
   引导程序，开发时它保持 USB 连接：内核日志、截屏、结束运行都靠它。发布版里 USB 控制器交给 iOS。
4. 根盘里是我们的程序、launchd 任务和手机的固件。系统镜像是从 IPSW 构建的原版 iOS 16.5（20F66，iPhone X）文件系统，
   只读挂载。数据卷是内存盘（有可写 DSU 并用了 `var_hfs=ufs_darwin_data` 时是手机上的 HFS+ 卷）。
5. 一次运行结束时，内核交还硬件并回到引导程序；重启就回到 Android。

一键发布包用电脑上的脚本完成这些步骤；开发时一步一步来。

**不用电脑**（2026-12-23 起，[dualboot.md](dualboot.md)）：`boot_a` 里是 Android 自己的启动镜像，内核没用到的第一页里加了一段
“尾巴”，内核的槽里放了 UEFI 和引导程序，分区的空闲处放了 iOS 包（内核、根盘、参数）。每次开机尾巴都会读 ABL 传来的设备树：
只有 Android 执行 `reboot rtc` 之后（`androidboot.alarmboot=true`，并且 `/chosen/pureason` 说是软件重启），它才进 UEFI 而不是
内核；引导程序从 `boot_a` 读出 iOS 包、核对 SHA-256，再像第 2 步那样用 DSU 里的系统镜像启动 XNU。其余每次开机都是 Android，
一点不变。iOS 关机或重启时，引导程序会重启手机，于是回到 Android。[iOS Boot](https://github.com/xiongnemo/alioth-boot-switch)
这个 App（0.4）负责写入电脑上做好的镜像、启动 iOS、写回备份。

## 内核驱动

| 部分 | 怎么实现 | 状态 |
|---|---|---|
| 显示 | 1080 x 2400、120 Hz 的 DSI 视频面板。iOS 的画面直接交给显示引擎：VIG0 管线在显示保留内存里的两个扫描槽之间翻页，由引擎从 1125 x 2436 缩放（不经过 CPU 复制）。按面板的 TE（8.24 ms）节奏出帧。颜色校正模块（DSPP PCC）实现反转颜色、色彩滤镜和夜览。亮度用 DCS 命令调节。熄屏时用 DCS 命令让面板睡眠，出帧的客户端随之等待。 | 能用 |
| GPU | 由内核自己启动 Adreno 650：GMU、SMMU 页表、环形缓冲区、来自手机固件的 SQE 微码；370–670 MHz，每 50 ms 按 GPU 的忙碌时间选一档，向 GMU 投票。Mesa 的 freedreno 通过 msm 风格的接口使用它（显存、提交、fence、导入 IOSurface）。每个客户端有自己的 GPU 地址空间：执行某个客户端的命令前先等 GPU 空闲，再把 SMMU 上下文切到它的页表。 | 能用 |
| 触摸、按键、振动 | FocalTech 触摸控制器，支持多点触摸；PMIC 的电源键和音量键；振动马达。面板睡眠时触摸按 iOS 的「轻点唤醒」处理（`touch_wake=3`，2026-12-05 起默认）：设置关着什么都不做，开着轻点一下唤醒 | 能用 |
| 声音 | 音频 DSP 通过 APR 启动和控制，两个 CS35L41 功放，WCD938x 编解码器的麦克风走 SoundWire。kit 1.16 起功放需要 `fw/cs35l41/trims.bin`，新内核配旧镜像时喇叭不响。 | 旧版已验证喇叭和语音备忘录。2027-01-01，两个功放都从文件读入 1.16 的校准表（各 99 项），带保护启动，并以 −40 dB 播放了测试音，当时没有人听。 |
| Wi-Fi | PCIe 和 MHI 连接高通 Wi-Fi 芯片，加载其固件，Linux 的 ath11k 跑在兼容层上；能连接 WPA2 网络，优先 5 GHz；「设置」通过 iOS 自己的 wifid 扫描、连接、切换网络（[SunStarJ](https://github.com/SunStarJ)） | 能用 |
| 蓝牙 | 921600 波特率的 UART HCI，加载固件和 NVM；上面是 iOS 自己的 bluetoothd | 能用，包括蓝牙音频 |
| 相机 | Titan 480 的 IFE-lite 通路写进内存，PM8008 供电；四颗传感器（IMX582 主摄、S5K3T2 前置、IMX355 超广角、S5K5E9 微距），颜色调校由 Android 的文件生成 | 能用；每次启动选一颗后置 |
| 手电筒 | PM8150L 闪光灯模块 | 能用 |
| 传感器 | 启动传感器 DSP（SLPI），通过 FastRPC 和它的传感器服务提供环境光、加速度计、陀螺仪、磁力计、旋转矢量、方向 | 能用 |
| 电池 | 电量计：电量和充电状态 | 能用 |
| USB | 设备模式的 DWC3：开发用串口，或者带苹果 usbmux 的 iPhone（配对、AFC；每次开机都会问「要信任此电脑吗？」）；主机模式（OTG）用 libpayload 的 xHCI 协议栈，支持 HID 键盘鼠标、Hub、键盘灯、多媒体键，按口子上插的是什么自动选角色（`usb=2`/`usb=3`） | 能用，运行中拔插数据线也能恢复 |
| CPU | 7 个核心按负载调频（每 20 ms 一次，触摸时立刻升满）和温控 | 能用 |
| 基带 | 外置的 SDX55，走 PCIe：通过 PMIC 和 GPIO 上电，经 MHI 的 BHI 送入引导程序（要先打开 MSI，否则它的 PBL 拒绝镜像），然后 Sahara（12 个镜像）、进入 mission mode、QRTR（64 个服务）、应答它向 AP 要配置文件的 TFTP、DMS（读 IMEI，不进任何日志）、上线。一个 launchd 服务代替 CommCenter 回答 CoreTelephony，所以「关于本机」显示 IMEI，设置里有「蜂窝网络」。启动参数 `dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_loc=1 mdm_opmode=0 mdm_listen=86400`；需要这台手机的基带分区和小米 ROM 里的基带配置，用 `MODEM=1` 组装 kit 时会从手机上（只读）拉取它们。蜂窝网络（[Otávio Henrique](https://github.com/otaviomorais) 移植，2026-12-05 合并，默认关闭）：`dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_irq=1 mdm_cc=1 sbx=2`；我们的手机不插 SIM 卡时，基带能启动，CommCenter 能接上；2026-12-07 起（kit 1.11）CommCenter 的基带管理程序自己把它启动起来（`Baseband is ready`，无线电 `Online`），[@edi194](https://github.com/edi194) 报告 LTE 数据和短信能用，后来也验证了两张实体 SIM 卡都能收发短信，数据可切换线路，支持 5G（[#6](https://github.com/xiongnemo/hakios-alioth/issues/6)） | 本机未插卡，[双卡结果](dualsim.md)来自贡献者的 POCO F3 |
| GPS | QMI LOC：自己开一个 GNSS 会话（GPS、北斗、GLONASS、Galileo、QZSS），注入时间、XTRA 星历和 Wi-Fi 粗定位；定位结果交给 iOS 的定位服务（CoreLocation 的模拟定位通道），卫星数据通过 `sysctl kern.hakios.gnss` 给 App。第一次定位：没有辅助 716 秒，全部辅助 41–63 秒 | 能用 |
| NFC | NXP SN100（NCI 2.0，固件 10.36），I2C 用 GPIO 手动模拟（100 kHz）：照厂商驱动的握手，之后只在程序等卡时轮询 NFC-A、NFC-B、NFC-F，按 NCI credit 收发 ISO-DEP 和 FeliCa 帧；给 App 用的 `/dev/hakios-nfc`（`nfc=2`，2026-12-05 起默认开启）。App：[NFC Reader](https://github.com/xiongnemo/ios-nfc-reader)。给别的 App 用的 Core NFC：`corenfc_server` 用 nfcd 原来的 Mach 服务名顶替它，通过 `/dev/hakios-nfc` 应答 `NFCTagReaderSession`（ISO 7816 和 FeliCa 卡）（2026-12-05 起默认开启，`corenfc=0` 关闭） | 能用（读卡；Core NFC 读卡会话） |
| 红外 | `ir=2` 默认开启。2026-12-25 的日志显示 15、300 和 540 ms 三种信号都发完了，另用一台手机的摄像头看到了红外灯发光。 | 发射已验证，没试过电视能否接收 |
| 指纹、距离传感器 | — | 还没开始 |
| USB 存储（OTG） | 主机协议栈上的大容量存储，只读（`usbmsc=1`）：FAT32 和 NTFS（苹果自己的驱动）、exFAT（我们的，只读）、HFS+ 和 APFS，插上就挂载；Filza 能浏览。在「文件」里，盘出现在「我的 iPhone」里，开了 `usb_live=1`（目前要手动）后还会通过 iOS 的用户态文件系统服务，作为单独的位置出现 | 只读能用（Filza）；「文件」还列不出内容：「文件」的扩展读盘时，硬盘会从 USB 上掉下来 |

## 用户空间

- **OpenGL ES。** `EAGLContext` 是我们自己实现的，基于 Mesa（OSMesa 加 freedreno），既给系统合成（backboardd）用，也在 App
  自己的进程里给 App 用：ES 1、2、3，`CAEAGLLayer` 的画面以 IOSurface 零复制交给合成器，共享组，GLKit 的纹理加载，
  Core Video 纹理缓存。iPhone 独有的格式也补上了：PVRTC 纹理由处理器解码，提供 APPLE 多重采样和 BGRA 扩展。
  出帧上限每秒 62 帧，和 60 Hz 的 iPhone 一样。
- **Metal**。安装的 App 可用本移植基于 Mesa freedreno 的驱动。苹果地图默认通过 `metal_plugin` 使用它。
  合成器默认走 OpenGL ES。2026-12-14 试了 `ca_metal=1`，试过的界面都能画对，但流畅度不及 OpenGL ES。
  驱动默认支持把深度和模板放在两张纹理里。
- **注入 SpringBoard、backboardd 和 App 的库**填补 iPhone 和这台手机之间的差别：把环境光传感器作为 HID 服务提供给
  自动亮度，为 Core Motion 和 Core Location 提供姿态和朝向（真北由 WMM2025 磁场模型算出），自动旋转，相机传感器选择。
- **不需要签名的 App** 通过 LaunchServices 安装：每次启动由电脑安装，或用手机上的安装器。
- **辅助功能**：系统镜像里带着 iOS 的辅助功能模块，所以辅助触控、粗体文本等都能用；显示相关的颜色设置（反转颜色、色彩滤镜、夜览）通过帧缓冲驱动交给显示引擎的颜色校正，和真 iPhone 一样。
- **USB 当作 iPhone**：我们的 usbmux 守护进程把电脑的连接转给 lockdownd 和它启动的服务。
- **Core NFC**：`corenfc_server` 用 nfcd 原来的 Mach 服务名顶替它，用 CoreNFC 自己的 XPC 接口应答 App 的读卡会话，底下走这个移植的 NFC 驱动（默认开启，`corenfc=0` 关闭）。
- **iOS 读到的设备树**由引导程序生成。2026-12-05 起里面有和 iPhone X 一样的 `/buttons`（home-button-type 2：没有
  Home 键，用侧边按钮）和带 `ttw-supported` 的 `multi-touch` 节点，所以 MobileGestalt 回答 HomeButtonType 2、
  DeviceSupportsTapToWake 为是，设置里有「轻点唤醒」和「侧边按钮」页（引导程序参数 `dt_buttons=0`：两个节点都不加）。
  数据卷保留在存储上时，每次开机都删掉 MobileGestalt 的答案缓存，新引导程序的设备树马上生效。
- **日志存在手机上**：`logsave` 把完整的控制台日志存在 `/private/var/log/hakios`（需要保留的数据卷）；加上
  `logsave_rotate=N` 就按 N MB 分段，手机空闲时压成 `.gz`（2026-12-05：一次空闲里压了 21 个旧文件）。

## 测量数据

| 项目 | 数值 |
|---|---|
| 屏幕刷新率 | 120 Hz（TE 每 8.24 ms 一次），App 里实测每秒 121.4 帧 |
| 手指按住滑动 | 约 75% 的帧是 120 Hz 节奏，其余约 16 ms |
| 合成器每帧 CPU 时间 | 约 3.1 ms |
| Minecraft PE 1.2.10 / Terraria 1.2 / 模拟人生 3 梦想大道 | 每秒 60.6 / 60.6 / 62 帧（62 是上限） |
| System Check（Metal：2027-01-02，第 95 版；其余：2027-01-01，第 74 版；内存启动） | Metal 170 / 0 / 44（通过 / 失败 / 跳过），没有崩溃。GPU 84 项全过，Pixels 444 / 0 / 15，Flutter 8 项全过，GPU 没有卡死。Yamanote Rush 4.6.0 用 16 天的线路各开一次，一分钟后都还在运行。kit 1.16 上会闪退。 |
| System Check（2026-12-26，第 74 版，内存启动） | K40 日志按通过、失败、跳过统计。Metal 134 / 0 / 4，GPU 84 项全过，Pixels 444 / 0 / 15，GPU 没有卡死。启用 @ShouChenICU 的 [#19](https://github.com/xiongnemo/hakios-alioth/issues/19) 补丁后 `metal.depth.split` 通过，设 `metal_split_zs=0` 则失败。 |
| GPU 地址空间 | 6 个客户端，25 分钟切换 33012 次，没有一次被拒绝，没有 SMMU 错误；每帧提交和不隔离时一样 0.2–0.5 ms |
| Wi-Fi 吞吐量（TCP，手机和电脑在同一个 5 GHz 网络里） | 手机到电脑 309–426 Mbit/s，电脑到手机 112–181 Mbit/s；ping 平均 2–3 ms。加上 `wifi_he=1`（Wi-Fi 6，11 月 26 日起默认开）后路由器改用 HE MCS 9、两路、80 MHz 发送，TCP 速度不变 |
| 系统镜像 | 2.6 GB，整个运行期间都在内存里（11 月 23 日起带上了法律文档和中文键盘的语言数据） |
| 给 iOS 的内存 | 12 GB 的手机给 11 GB（0xc0000000 起的整块空闲内存；其余是固件和引导程序的）；装好自带的 App 后 iOS 还有约 5.5 GB 可用，数据卷跟着内存走，最大约 8 GB。6 GB / 8 GB 的手机按各自最大的一块分（还没实测） |
| 调频和面板睡眠后的电池电流（插着 USB，只能比差值） | 亮屏静止的主屏幕 239 → 147 mA，Minecraft 443 → 296 mA，熄屏少约 180 mA；游戏帧率和滑动节奏不变 |
| 静止时我们驱动线程的唤醒（主屏幕，调制解调器的 GNSS 会话开着） | 发布时的设置约每秒 7,900 次；打开 11 月 22–24 日的轮询类开机参数后约 2,000 次（`idle_set=1` 一次全开，11 月 26 日起默认开：`glink_idle`、`glink_follow`、`wifi_idle`、`sound_idle`、`bt_idle`、`mdm_idle`、`wifi_wq_idle`、`haptic_idle`、`sound_feed_wait`、`net_idle`、`mic_idle`、`torch_idle`；`idle_set=1` 一次按量过的值全部打开），每个线程等自己的事件，不再每几毫秒看一次；Wi-Fi 速度、声音、蓝牙和调制解调器的收发不变 |
| 静止时全部内核线程的唤醒，加上 11 月 25–26 日的开机参数（11 月 29 日起在日常参数里；Wi-Fi 连上 10 分钟后普查） | 每天用的那行参数（开着 `idle_set=1`）每秒 4,027 次；加 `umi_wifi_irq=2 wifi_idle=50 wifi_mon_ms=100 mdm_irq=1`（Wi-Fi 和调制解调器走中断）2,079 次；再加 `glink_irq=1`（两个 DSP 的门铃中断）1,585 次；再加 `bt_irq=1`（蓝牙 UART 的中断）1,417 次。在这之上分别量过：`gov_idle=100`（CPU 调速 47.8 → 11.1）、`gpugov_idle=1`（GPU 调速 19.6 → 1.2）、`sound_pause=10`（声音喂数据的线程和音频 DSP 的链路 150 → 2）。ping、吞吐量、声音、蓝牙、光线传感器、GNSS 都和以前一样。11 月 29 日精简那一行以后，它们都写进了日常参数（`devices/redmi-k40/boot.args`） |
| 从电脑启动 | 经 USB 传系统镜像时约 3 分钟；系统镜像装成 DSU 镜像后，引导程序 2.3 秒读进来（2.3 GB，约 960 MB/s） |
| 熄屏耗电（不插线，锁屏 25 分钟，2026-12-05） | 中位数 447 mA，满电约 10 小时。处理器都在最低频率，但 CPU 调速的小睡（`gov_idle`）一次也没有（每分钟约 2900 次查看里 0 次），各核也从不进入比等待中断更深的空闲（深度空闲见「接下来」） |

## 已知问题

| 项目 | 当前限制 |
|---|---|
| 屏幕录制 | 录制端收不到画面。[问题 #15](https://github.com/xiongnemo/hakios-alioth/issues/15) 还没解决。 |
| 熄屏耗电 | 面板休眠，GPU 已断电，显示引擎仍通电。2026-12-12 实测约 336 mA，满电估计可用约 13 小时。 |
| 「文件」读 USB 盘 | 能看到盘，列不出内容。Filza 能浏览。没试过 `usbmsc_write=1` 写盘。 |
| 重启后数据消失 | `start.bat` 用内存启动，没用持久数据卷时重启会丢失设置、照片和 App。启动脚本每次会重装随包附带的 App。可在运行中用「保存应用状态.bat」把 App 数据存到电脑，下次启动恢复。 |
| 隔空投送 | 不支持。QCA6390 的固件缺少 AWDL 需要的 Wi-Fi 功能。 |
| 脱离电脑启动 | 2026-12-23 用开发版镜像、2026-12-26 用 kit 1.15 做出的镜像，都在开发机上从 `boot_a` 启动过。 |

## 修复和验证记录

| 项目 | 变动和验证 |
|---|---|
| 系统 App | 2026-12-26 用保留的数据卷启动，系统镜像更新后，`sysapps_rescan=1` 重新注册了 152 个 App。主屏幕显示中文名称，备忘录和 Nagram 都能打开。 |
| 触摸 | [@songchiyu](https://github.com/songchiyu) 于 2026-12-25 在换过的 FocalTech 屏上配合 `touch_read_ctrl=0x80` 验证（[#18](https://github.com/xiongnemo/hakios-alioth/issues/18)）。`touch_skip_zero=1` 会忽略原来误判为第二根手指的空槽，代价是正好落在左上角 (0, 0) 这个像素的触摸会丢失。机主 2026-12-26 在原装屏上复测了点按、拖动、双指缩放、长按和四角。 |
| GPU 恢复 | 2026-12-25 在 K40 上玩 Yamanote Rush，换程序时等空闲，60 分钟没卡死。设 `metal_fd_sync_prog=0` 后 30 分钟卡死 5 次。`gpu_recover=1` 在卡死约两秒后复位 GPU。开着 `gpu_hang_forgive` 时，应用能继续画，一分钟内再卡死则会被拒绝。 |
| 重新插拔 USB 后 | 已修复：拔线瞬间 select() 的竞争会让内核崩溃；重新插上后控制器的 EP0 不应答或应答出错（现在电脑反复复位无果时会从头重启控制器）；旧会话的数据和等待中的写入会漏进新会话；另外大约一半的情况下，两个方向之一的第一个包会被当成重复包丢掉，因为数据端点沿用了上一个会话的 DATA0/DATA1 翻转位（现在每次选配置都会重新初始化端点）。已在测试版和正式版里手动快拔、慢拔验证：插回约 10 秒后电脑重新列出 iPhone，配对仍然有效。 |
| Wi-Fi 偶尔连不上 | 一天的多次启动里出现过一次：路由器反复以 reason 6（“收到未认证设备的二类帧”）把手机踢下线，整次运行都没联网。现在会自己重试这个网络（5、10、20、40、60 秒后，之后每分钟一次），断线后 2 秒重连。 |
| Wi-Fi 收比发慢 | 路由器发给手机时只用一路空间流：我们的关联请求说的是“只有一路接收”（SM 省电为 static，即驱动原样给的值；Linux 的 mac80211 总会改写它）。`wifi_mimo=1` 改成“关闭”，路由器就用两路。剩下的差距是网络本身的：同一台手机的 Android、同一块芯片、同一个路由器，收 185–245、发 472–483 Mbit/s，比例一样；接收时各核心约 90 % 空闲。 |
| GPS 拿不到 Wi-Fi 粗定位 | 从 11 月 21 日起 8 次开机里有 7 次粗定位被拒（定位服务刚打开时 locationd 会收回这个 bundle 的授权；有一次自己恢复了），第一次定位没有起点。`gnss_seed_auth=30`（11 月 26 日起默认开）先等定位服务打开、被收回就再授权：粗定位（±35 米）能送到调制解调器。 |
| 设置 > 通用 > 法律与监管、中文键盘会崩溃 | 已在系统镜像里修复（11 月 23 日）：法律文档（`/System/Library/ProductDocuments`，7 MB）和中文键盘的语言数据（zh-Hans 的 LinguisticData，116 MB）之前没放进镜像。现在拼音有候选词和联想。 |
| 游戏每次启动都问能不能发通知 | 答案保存在数据卷里，而数据卷在内存里。现在第三方 App 的通知请求不再弹窗，直接按「不允许」回答（`notify_ask=1` 恢复弹窗）。 |
| 辅助触控的「主屏幕」没反应 | iOS 通过一个虚拟 HID 设备（IOHIDUserDevice）来按主屏幕，这个内核做不出这种设备。`at_home=1`（11 月 26 日起默认开）改成按主屏幕键发送：菜单里的「主屏幕」能回到主屏幕了。 |

## 数据存在手机上

DSU 安装和 `start-keep-data.bat` 的用法见 [kit 指南](../../devices/redmi-k40/kit/README-kit.md)。
2026-12-02 起，`userdata_gsi` 中的 HFS+ 数据卷能跨重启保留照片、App 和 App 数据。
数据以明文保存在手机上。DSU 安装在 PixelOS 上验证过，没试过原厂 MIUI 和 HyperOS。kit 的普通启动仍用内存盘。

早期试过 `ufs=2 ufs_write=1 var_store=1 var_save_ms=180000`，正常关机时把整个数据卷打包写到 `userdata_gsi`。
2026-12-02 的测试中，一张截图重启前后逐字节相同。经引导程序写 656 MB 约需 165 秒，速度约 4 MB/s。

### 存储和启动槽

开发机在 2026-12-02 用 `gsi_tool` 安装 DSU。SELinux 允许 gsid 读取 root shell 的管道，不能直接读 `/data/local/tmp`
下的文件，所以当时通过管道送入镜像。系统镜像补齐到 4 GiB，旁边是 48 GiB 可写的 `userdata_gsi`。libfiemap
从加密层下面写入镜像，数据占一段连续空间，无需重新分区。

双启动用的是 `boot_a`。**不要切换 A/B 槽位。** 这台手机的引导程序切槽时还会交换所有 `_a`/`_b` 分区的类型
GUID 和 UFS 启动 LUN。切换后需要 b 槽的启动固件，开发机的 b 槽没有装固件。曾试过只改 boot 两项的槽位标志，
引导程序拒绝启动，自行切回时又把 GUID 换反，最后靠写回分区表备份才恢复启动。

## 接下来

- **在命令流里切换 GPU 地址空间**：现在每次切到另一个 App 的页表都要先等 GPU 空闲，并且持有 GPU 锁；改在命令流里切换
  （CP_SMMU_TABLE_UPDATE）就不用等了。
- **功耗**。处理器核心的深度空闲（PSCI CPU_SUSPEND，`cpu_suspend=0x7e`，默认关闭）已在手机上跑过，还没量出省多少电。
- **Wi-Fi**。WPA2 企业网（802.1X）走 iOS 自带的 eapolclient。[在设置里切换网络的测试](wifi-settings.md)没验证企业网。
  镜像里的网络文件最多可列四个网络，按顺序尝试。

## 开发用的这台手机

这个移植是在一台手机上开发和测试的，其中有些部分还是按这台手机写死的，而不是从你的手机读出来的：

| | |
|---|---|
| 型号 | Redmi K40，`M2012K11AC`（国行），`hwc=CN`，SKU `nfc` |
| 内存、存储 | 12 GB RAM，256 GB UFS |
| 上面的 Android | PixelOS 17.0（Android 17，2026-11-12 的版本） |
| 基带固件 | `2.5.c1-gl-21664.3-0307_0159_075a1c585d`（Android 里显示的基带版本） |
| `reserved-memory` | 与 [`prebuilt/device-tree.dtb`](../../devices/redmi-k40/prebuilt/device-tree.dtb) 相同：`removed_region@80b00000`（长 0x5300000），其后有 `pil_gpu_region@8681a000`、`pil_slpi_region@88c00000`、`pil_adsp_region@8bb00000` 等 |

小米 Mi 11X（在印度销售，硬件相同，代号 `aliothin`）——这里没试过：kit 的脚本认它，但这个移植的任何部分都还没在
这样一台手机上跑过。小米 Mi 11X Pro（`haydnin`，骁龙 888）是另一款手机，**不支持**。

目前按这台手机写死的地方：

- 启动阶段交给内核的设备树是这台手机的（`devices/redmi-k40/prebuilt/device-tree.dtb`），不是你那台的。
- 有三个驱动把固件放到从这台手机的 `reserved-memory` 取来的地址上：GPU 的 zap shader（`pil_gpu_region`，`0x8681a000`）、
  传感器 DSP（`pil_slpi_region`，`0x88c00000`）和音频 DSP（`pil_adsp_region`，`0x8bb00000`）。固件可能会挪动这些区：在一台
  8 GB、HyperOS 1.0 国际版固件的 K40 上，从 `pil_camera_region` 往上的每个区都高了 `0x5c00000`，GPU 在启动时卡住，直到给了它
  正确的地址（[#1](https://github.com/xiongnemo/hakios-alioth/issues/1)）。改成从你自己的手机读取已在计划中。

比较你那台的办法，在 Android 下：`adb shell ls /proc/device-tree/reserved-memory/` 会列出各个区和它们的地址（不需要 root），
有 root 的话，`adb shell su -c 'cat /sys/firmware/fdt' > fdt.bin` 可以拿到整棵树（`dtc -I dtb -O dts fdt.bin`）。

**如果你在自己的手机上试了、出了问题，请[开一个 issue](https://github.com/xiongnemo/hakios-alioth/issues)。** 写明是哪台手机
（型号、内存、国行/国际版、Android 和固件版本）、发生了什么，并附上你的 `reserved-memory` 列表。请不要带上任何个人信息：序列号、
IMEI、Wi-Fi 名称和密码、蓝牙和 MAC 地址。

### 存储与启动的实测范围

在有 root 的 Android 下安装 DSU 不用重新分区，`gsi_tool wipe` 能移除安装。`/private/var` 的 HFS+ 日志卷约 48 GiB，「设置」里显示 52 GB。2026-12-13 试过故意破坏一个系统容器的访问控制列表，开机时 `var_fix=1` 能修复。

2026-12-23 用 iOS Boot 0.4 写入开发版镜像。它由 `tools/mkdualboot.py` 从开发机自己的 `boot_a` 制作，含苹果文件，不能公开分发。普通重启仍进 Android，Magisk 正常。`svc power reboot rtc` 能让手机单独启动一次 iOS，系统镜像从 DSU 读取。当时插着充电线，iOS 关机后回到 Android。彻底关机请在 Android 操作。

2026-12-26 用同样的办法装过 kit 1.15 的 `dualboot.py` 做出的镜像：iOS 能启动，数据还在，Wi-Fi 要手动点一下，拔掉线关机后回到 Android。免电脑启动时，电脑上没有这次的日志。Magisk 更新可能只保留尾部，丢掉 iOS 载荷，这时重启会回到 Android，应用会说明原因。

### 相机

相机 App 预览和拍照：主摄（IMX582，自动对焦）和前置（S5K3T2），也可以在启动时改用超广角（IMX355）或微距（S5K5E9）当后置。放大镜有实时画面，约每秒 15 帧（`cam_noprimary` 和 `cam_bigout`，2026-12-17 起默认开，`=0` 关掉）。
