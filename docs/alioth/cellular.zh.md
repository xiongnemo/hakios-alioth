# 蜂窝网络（社区移植，进行中）

[项目首页](../../README.zh.md) · [English](cellular.md) · [实机截图](gallery.zh.md)

经 K40 外置的 SDX55 调制解调器上网：插 SIM 卡、4G、蜂窝数据。这是一位社区开发者在他自己的 K40 上，用基于
kit-v1.7.2 做的移植跑出来的（移植和截图都来自 `Otávio Henrique` ([@otaviomoraiis](https://t.me/otaviomoraiis) on Telegram)，2026-12-03）。2026-12-05 已经合并进本仓库，默认关闭。我们的手机没有 SIM 卡，
内核能把基带启动起来，2026-12-07 起 CommCenter 里 iOS 的基带管理程序也能把它启动起来（`Baseband is ready`，
无线电 `Online`，之前它的更新程序找不到镜像：系统镜像里只有 `.bbfw` 压缩包）。插 SIM 卡的
通话、短信和蜂窝数据在我们这边还没测。关于本机里的设备标识已涂黑。

想试的话：用 kit 1.11 或更新的版本，组装时加 `MODEM=1`（会从你的手机提取调制解调器固件，并从 IPSW 取出、解包 iOS 的基带固件），启动参数用
`dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_irq=1 mdm_cc=1 sbx=2`（写进 `boot\settings.txt`）。这样组装的包开机时是飞行模式，Wi-Fi 和蓝牙照开
（`airplane=1`）：在控制中心关掉飞行模式，蜂窝射频才会打开。

镜像解包以后（也就是 kit 1.11 带的修复，[#6](https://github.com/xiongnemo/hakios-alioth/issues/6)），插了 SIM 卡的社区用户报告：[@edi194](https://github.com/edi194) 的 POCO F3 上
LTE 数据能用，「信息」里短信能收能发（2026-12-07），[@quanliew28](https://github.com/quanliew28) 的 POCO F3 上 LTE 数据能用（2026-12-08），
移植作者自己的版本里，拨出和打进的电话都能接通（2026-12-08），加上他的通话声音补丁（[issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7)，
2026-12-09），他报告在他的 POCO F3 上通话双向有声：免提、听筒，以及通话界面的「扬声器」按钮。这些补丁已经在本仓库里，默认关闭
（`voice_*` 开机参数，见[通话声音](boot-args.zh.md#通话声音社区移植issue-7)），我们这边没测过（没有 SIM 卡）。双卡：[@edi194](https://github.com/edi194)
插了两张实体 SIM 卡的 POCO F3 上（2026-12-09），两条线路都在原版 CommCenter 上注册，5G 也行，蜂窝数据走选中的线路，两条线路都能收发短信，
线路在「信息」的新信息界面里选（iOS 16.5 本来就没有每个对话的 SIM 标记）。这个提交也已经在本仓库里，默认关闭（`MODEM=1` 的包加 `dualsim=1`，见[双卡](dualsim.md)），
我们这边没测过（没有 SIM 卡）。eSIM 回答「不支持」。
kit 1.11 之前，iOS 始终没去打开基带驱动（设置里提示「需要更新才能使用蜂窝数据」）：它的更新程序找不到镜像。

[@edi194](https://github.com/edi194) 插了 SIM 卡的 POCO F3，2026-12-07：关于本机里的运营商、蜂窝网络设置里计入的流量、Safari 走 LTE 上网
（截图来自 edi194 本人，经同意使用，IMEI 和 ICCID 由 edi194 去掉）。

**因为现实原因，我这边没法测试任何和蜂窝网络有关的东西。** 蜂窝网络仍是社区移植：它能用到什么程度，以移植作者和实际跑过
的人的反馈为准。非常欢迎带日志的报告（[issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5) 里有第一次通过 kit 插 SIM 卡的尝试），修复也要靠能测的人——按[项目首页](../../README.zh.md)说的方式手工合并并致谢。

## 基带与定位

外置的骁龙 X55 基带开机由内核通过 PCIe 启动（MHI、Sahara、QRTR、QMI）。GPS、北斗、GLONASS、Galileo、QZSS 定位交给 iOS 的定位服务，所有 App 都能用，辅助定位（网络时间、XTRA 星历、Wi-Fi 粗定位）下第一次定位 41–63 秒。「关于本机」显示 IMEI，设置里有「蜂窝网络」。蜂窝网络的代码（社区移植，见上）已合并，默认关闭，我们的手机没有 SIM 卡。

基带的 GPS（见上），以及通过苹果定位服务的 Wi-Fi 定位。

[早期基带记录](../cellular.md)写于 10 月。双卡配置另见[双卡说明](dualsim.md)。
