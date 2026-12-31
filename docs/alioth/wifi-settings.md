# Wi-Fi in Settings on Redmi K40, POCO F3 and Mi 11X

English · [中文](#zh)

In iOS 16.5, **Settings → Wi-Fi** can scan for networks, take a password and switch networks.
The port uses iOS's own wifid, MobileWiFi, Keychain and DHCP client. There is no separate settings page
or service that stores passwords in plain text.

## What changed

- A scan runs in a separate buffer. Readers see the complete list only after the scan succeeds.
  A new scan leaves the reader's position alone, and a failed scan leaves the old list in place.
- A successful manual join replaces the preconfigured list for the rest of this boot. If the link drops,
  or you turn Wi-Fi off and back on, the driver tries that network again.
- A switch reports the loss of the old link before announcing the new one. A successful fallback in the
  background no longer hides a wrong-password error.
- A new selection, a disconnect or a shutdown invalidates the result of a pending join. The radio may
  still need to time out before it can act on the new request.
- An explicit disconnect clears the kernel's reconnect target and fallback credentials. The driver waits
  for another request before connecting again.
- Open networks report open authentication in `AUTH_TYPE`. A WPA2 request without a password is no longer
  treated as a request to join an open network.
- The driver checks the scan length, interface name and null user buffers.

The initial test scope was open and WPA2-Personal networks (password or PMK) on 2.4 and 5 GHz.
The existing 802.1X path remains untested in this change. This work did not add WPA3, WEP or persistence across boots.

## Choosing a network

See the [kit guide](../../devices/redmi-k40/kit/README-kit.md) for assembly and network selection.
The merge on 2026-12-02 restored the kit's earlier default, `WIFI_SETUP=preconfigured`. The phone joins
the built-in network at boot (`wifi_file=1`). With `WIFI_SETUP=settings` the boot line includes `wifi_file=0`
and the image contains no Wi-Fi password. An existing `fw-wifi/network` stays on the computer.

For a source build, prepare the dependencies, system files, firmware and loader in the
[device guide](../../devices/redmi-k40/README.md) first.

```sh
python3 devices/redmi-k40/prepare.py verify
python3 devices/redmi-k40/tools/test-wifi-settings.py
bash devices/redmi-k40/build-kernel.sh -j8
INCLUDE_WIFI_NETWORK=0 bash devices/redmi-k40/build-userland.sh
XL_CMDLINE="$(cat devices/redmi-k40/boot.args) wifi_file=0" bash devices/redmi-k40/run.sh
```

Rebuild the kernel to pick up these changes. Changing boot arguments alone cannot add them to an older build.
Keep wifid enabled. `INCLUDE_WIFI_NETWORK=0` omits the credentials from the image, while `wifi_file=0`
turns off automatic joining at boot.

## Evidence and retest checklist

The host test compiles the device overlay's `hakios.sta.c` and `hakios.apple80211.c` with deterministic
models of the kernel synchronization primitives and radio, under AddressSanitizer and UndefinedBehaviorSanitizer.
It covers scan results, open/WPA2/PMK requests, switching and reconnecting, wrong-password fallback,
concurrent selections, shutdown, disconnect and packaging options. It cannot test wifid, the actual radio,
DHCP or the Settings interface.

The local build covered the ARM64 XNU kernel, ath11k compilation and linking, the loader and the APFS image.
The test image used the official kit-v1.5 userland binaries, the local device overlay and the modified kernel.
The graphics libraries were not rebuilt. The image included wifid and omitted `fw/network`.

On 2026-12-01 a user reported a successful Wi-Fi test on a Redmi K40. After the execute permissions of
the prebuilt programs were corrected in the local package, the boot log showed all 36 init checks passing
and SpringBoard, backboardd and wifid running. The report did not record every case below separately.

1. Boot without `fw-wifi/network` and check that Settings lists nearby networks on both bands.
2. Join a WPA2 network with the right password. Look for the checkmark and open an HTTPS page.
3. Switch to a network on another subnet. Check the address, DNS and internet access and confirm that
   the old checkmark disappears.
4. Try a wrong password. Look for the system error, then rejoin the working network and check access.
5. Add a hidden WPA2 network under **Other…**. Check directed scanning, authentication and internet access.
6. Toggle Wi-Fi and check that it rejoins the last successful selection. Select two networks in quick
   succession and check that the last selection wins.
7. Forget a network and check that it stays disconnected. Join an open network and verify its label.

Keep only apple80211 request types, station driver return codes, link state and DHCP status in shared logs.
Omit passwords, network names, hardware and network addresses, and firmware. Passwords go through Keychain.
When booting with a RAM data volume, its contents disappear on restart.

<a id="zh"></a>

# 在系统设置中管理 Wi-Fi（Redmi K40 / POCO F3 / 小米 Mi 11X）

[English](#wi-fi-in-settings-on-redmi-k40-poco-f3-and-mi-11x) · 中文

目标是在 iOS 16.5 的「设置 → Wi-Fi」中扫描、输入密码添加网络、切换网络。
沿用系统的 wifid、MobileWiFi、钥匙串和 DHCP，不另做 Wi-Fi 页面或保存明文密码的服务。

## 本次代码改动

- 扫描结果先在独立缓冲区收集，扫描成功后整体发布；读取列表时不会读到正在填充的半份结果。
  发起下一次扫描不会提前重置旧结果的读取位置，扫描失败保留上一份结果。
- 成功的手动连接成为本次启动内的重连目标，替换构建时网络列表；断线或关闭再打开 Wi-Fi 后重连它。
- 网络切换先通知旧链路断开，再发布新连接。错误密码的结果不会被后台回退网络的成功结果覆盖。
- 新选择、断开或关机请求使旧的连接结果失效，防止慢连接覆盖后来的选择。
  底层正在执行的连接仍可能需要等待其超时，尚未保证立即取消射频操作。
- 主动断开清除内核中的重连目标和回退凭据；未要求重新连接时不自行恢复。
- 开放网络的 AUTH_TYPE 如实返回开放认证；WPA2 请求缺少密码时不再当作开放网络。
- 校验扫描长度、接口名和空用户缓冲区。

初期验收范围：开放网络和 WPA2-Personal（密码或 PMK），2.4 / 5 GHz。
现有 802.1X 路径保留，但本次未验证企业网络。没有新增 WPA3、WEP 或跨重启持久化。

## 构建与运行

kit 的组装步骤和选网方法见 [kit 指南](../../devices/redmi-k40/kit/README-kit.md)。2026-12-02 并入 hakios-alioth 时恢复了旧版 kit 的默认选项 `WIFI_SETUP=preconfigured`，开机时自动连接预置网络（`wifi_file=1`）。
选 `WIFI_SETUP=settings` 时，启动行里写的是 `wifi_file=0`，镜像里没有网络密码。电脑上原有的 `fw-wifi/network` 会保留，但不复制进镜像。

直接从源码构建时：

```sh
python3 devices/redmi-k40/prepare.py verify
python3 devices/redmi-k40/tools/test-wifi-settings.py
bash devices/redmi-k40/build-kernel.sh -j8
INCLUDE_WIFI_NETWORK=0 bash devices/redmi-k40/build-userland.sh
XL_CMDLINE="$(cat devices/redmi-k40/boot.args) wifi_file=0" bash devices/redmi-k40/run.sh
```

以上构建和启动命令要求[设备说明](../../devices/redmi-k40/README.md)中的完整依赖、系统文件、固件和 loader 已准备好。
已有镜像只改启动参数不会带入本次内核修复；必须使用重编译后的内核。
不要设置 `WIFID=0`。`INCLUDE_WIFI_NETWORK=0` 只控制镜像中的预置密码文件，`wifi_file=0` 控制开机自动连接。

## 验证状态

本地测试编译并执行本次设备 overlay 中实际的 hakios.sta.c 和 hakios.apple80211.c，
将内核同步原语和射频层替换为确定性的测试模型，启用 AddressSanitizer 和 UndefinedBehaviorSanitizer。
覆盖扫描结果、开放/WPA2/PMK 请求、切换与重连、错误密码回退、并发选择和关闭/断开、打包参数。
它不能代替 wifid、真实射频、DHCP 和系统设置的真机验证。

本机已完成 XNU ARM64 内核编译、ath11k 驱动编译及链接、loader 编译和 APFS 镜像构建。
测试镜像使用官方 kit-v1.5 的用户空间构建产物、本次工作区的设备 overlay 和修改后的内核；
未重编译图形用户库。镜像包含 wifid，不包含 fw/network。

2026-12-01：用户在已连接的 Redmi K40 上反馈「Wi-Fi 测试验证成功」。
启动日志确认权限修复后 init 的 36 项检查全部通过，SpringBoard、backboardd 和 wifid 已启动；
初次启动中预构建程序缺少执行权限的问题已在本地启动包中修正。
本次真机结果由用户确认，以下清单保留用于后续逐项复测，未单独记录的边界场景不视为逐项通过：

1. 不提供 fw-wifi/network 启动，打开设置，看到附近 2.4 / 5 GHz 网络。
2. 点击 WPA2 网络 A，输入正确密码，出现勾选，浏览器能通过 HTTPS 访问页面。
3. 切换至不同子网的网络 B，检查重新获取地址、DNS 和实际联网，A 的勾选消失。
4. 切换时输入错误密码：出现原生错误提示，返回原可用网络后仍能联网。
5. 在「其他…」中添加隐藏的 WPA2 网络，确认定向扫描、认证和联网。
6. 关闭再打开 Wi-Fi，重连最后成功选择的网络；快速连续选择 A/B 时最终选择生效。
7. 忽略网络后不再自行回连；开放网络能连上并被正确显示。

只保留必要日志：apple80211 请求类型、station driver 返回码、链路和 DHCP 状态。
不要分享密码、完整 SSID、MAC、IP 地址或整份固件。密码仍通过系统钥匙串处理；用内存盘启动时，数据在重启后丢失。
