# 应用和系统语言

[项目首页](../../README.zh.md) · [English](apps.md) · [实机截图](gallery.zh.md)

为这个移植写的 App：[System Check](https://github.com/xiongnemo/ios-system-check)（原来的 GPU Check、Sensor Check、
Motion Test 合成一个，加上 Metal 和 GPS 页）、[Map](https://github.com/xiongnemo/ios-map)（OpenStreetMap 地图）、
[Term](https://github.com/xiongnemo/ios-terminal)（仿 Termux 的终端：额外按键、多会话、软件包管理器的 bash）和
[NFC Reader](https://github.com/xiongnemo/ios-nfc-reader)（读银行卡和交通卡）。
IPA 在各个仓库的 Releases 页面。

## 安装应用

未签名、已解密的 IPA 可以在启动时由电脑安装，或用手机上的安装器安装，App 的数据（比如登录状态）可以存到电脑上，下次启动装好它以后放回去。

## 别处来的 App：Telegram 客户端

[Nagram](https://github.com/NextAlone/Nagram-iOS) 是开源的 Telegram 客户端，这里装的是它 GitHub 上没签名的发布包：
安装器装的时候会给它做 ad hoc 签名，带上这类 App 需要的权限（App Group、iCloud、钥匙串），所以它能打开共享数据、
登录、聊天。其他人的名字和头像已打码。

## 终端

[Term](https://github.com/xiongnemo/ios-terminal)（我们自己的，仿 Termux）或 NewTerm，加上 `/var/jb` 里的 bash 和 Procursus 软件包：`apt update`、`apt install`、常用命令行工具。有 HFS+ 数据卷时，前缀和 apt 装的东西重启以后都在。用 `JB_ROOT=1` 构建的镜像（2026-12-03 第一次跑）。

## 中文

iOS 可以用中文了，简体或繁体（kit 1.10 起）：设置 › 通用 › 语言与地区 › 添加语言 › 简体中文 › 「使用简体中文」，SpringBoard 重启后
系统就是中文。从内存启动时每次重启都会回到英文，内核参数里加上 `lang=zh-Hans`（或 `lang=zh-Hant`）就一开机就是中文，kit 组装时会问你要什么语言
（写进 `boot\settings.txt`）。

## 传文件

**不支持 AirDrop。** AirDrop 两台设备之间的连接用的是 AWDL，苹果自己的 Wi-Fi 点对点协议，iPhone 上由博通的
  Wi-Fi 芯片提供。这台手机的 Wi-Fi 是高通 QCA6390，它的固件不开放：没有监听模式（Linux 也因此对
  这颗芯片关掉了监听模式，提交 3f6e6c3291ed），换信道也由固件自己决定，所以在它上面做不出 AWDL。只有外接
  USB 无线网卡才有可能，那要几个月的工作，目前不打算做。同一 Wi-Fi 下的设备之间传文件：kit 的 `apps/` 里带了
  [LocalSend](https://github.com/localsend/localsend)（Apache-2.0），由 [ios-alioth-devtools](https://github.com/xiongnemo/ios-alioth-devtools)
  从它的源码编译，还没在这里试过。
