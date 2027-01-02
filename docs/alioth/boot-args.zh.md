# 可选的开机参数

[English](boot-args.md) · 中文

<a id="可选的开机参数2026-年-11-月"></a>

从源码构建时，在生成启动包前修改 [`devices/redmi-k40/boot.args`](../../devices/redmi-k40/boot.args)。
用发布包请看 [kit 指南](../../devices/redmi-k40/kit/README-kit.md)。整行上限 1022 个字符，加载器补上的参数也算在内，
发布包还得给 Wi-Fi 地址和装 App 的口令留够位置。`kern.bootargs` 只显示传入的命令行，实际生效的设置看启动日志。

**先看「默认值」一栏。** 这是 K40 不另传参数时的设置。第一栏是写法示例，有些举的是关闭开关的例子。
数字的单位见「取值」。有前提的选项仍要满足前提。例如 `cdsp_map_align` 在 `cdsp=1` 时默认开，cDSP 测试本身默认关。

¹ 要用默认的 HFS 卷，需要有 DSU 并传入 `ufs=2 ufs_write=1`，否则数据放在内存盘里。

## kit 1.15 之后改为默认开启的七项

| 默认开 | 作用 | 关闭方法 |
|---|---|---|
| [`touch_skip_zero=1`](../../devices/redmi-k40/overlays/xnu/files/pexpert/arm/pe_bootargs.c) | 忽略 FocalTech 的全零报告和原点处的空槽，抬手事件照常处理。 | `touch_skip_zero=0` |
| [`metal_split_zs=1`](../../devices/redmi-k40/overlays/userland/src/alioth_metal.m) | 支持同一趟绘制把深度和模板分别放在两张纹理里。 | `metal_split_zs=0` |
| [`sysapps_rescan=1`](../../devices/redmi-k40/overlays/userland/src/ipainstall.m) | 开机时检查 `/Applications` 的变化。写 `2` 则每次都重新登记。 | `sysapps_rescan=0` |
| [`wifi_rssi_bounds=1`](../../devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.apple80211.c) | iOS 自己加入认识的 Wi-Fi。 | `wifi_rssi_bounds=0` |
| [`replay_display=1`](../../devices/redmi-k40/overlays/userland/src/inject_replay.c) | 从控制中心录屏，存进相册（[#15](https://github.com/xiongnemo/hakios-alioth/issues/15)）。 | `replay_display=0` |
| [`avc_sw=1`](../../devices/redmi-k40/overlays/userland/src/avc_encoder.c) | H.264 软件编码器，录屏和应用都能用。 | `avc_sw=0` |
| [`ramfs_seclude=1`](../../devices/redmi-k40/overlays/xnu/files/bsd/miscfs/ramfs/ramfs.c) | 相册能收别的程序给的文件。 | `ramfs_seclude=0` |

## 默认值从哪里来

[11 月一起试过的参数](#一起试过的)从 2026-11-26 起写进代码，振动参数由机主在 2026-11-29 选定。
2026-12-02，按机主的意见把[日常参数](#2026-11-29-起写进日常参数的)也设为默认值，命令行从 616 个字符缩到 115 个。
当天 152035 轮测试里，加上测试参数、还没算加载器那段时共 299 个字符。启动的驱动和用长命令行时一致，HFS 也按默认值挂载成功。

`devices/redmi-k40/boot.args` 只保留加载器自己要读的参数。

```text
bootcpu=7 cpus=7 adsp=1 adsp_umi=1 sound=4 gpu=1 fb_threads=4 fb_filter=0 cpufreq=1 wifi=1 umi_bt=1 cam=5 torch=3 usb=3
```

其余参数的默认值来自三处。命令行里明确指定的值优先。

- 内核只给命令行里没有的键补默认值。`pexpert/arm/pe_bootargs.c` 的 `k40_defaults[]` 目前列出
  `touchscreen=1 umi_keys=1 umi_haptic=5 mic=4 cpugov=1 gpugov=1 panel_sleep=1
  exec_env=CA_FRAME_RATE_POLICY=2,CA_ACCEL_BACKING=0,CA_DISABLE_DETACHED=1 slpi=1 refresh_idle=1 gpu_sleep=1 gpu_recover=1 bl_auto_pct=40 gpu_irq=1
  umi_wifi_irq=2 wifi_idle=50 wifi_mon_ms=100 mdm_irq=1 glink_irq=1 bt_irq=1 gpugov_idle=1 gov_idle=100 sound_pause=10
  wifi_rssi_event=1 nfc=2 ir=2 touch_skip_zero=1`。
- 内核的 `TUNABLE` 声明给出 `fb_vsync=2 gpu_push_write=0 gpu_push_gpuonly=1 gpu_wrap=1 fb_swap_async=1`。
- 用户态默认用 `fr_min=120 appgl_lazy=1 metal_apps=* gl_drawn_seed=1 metal_ptr_slots=1 metal_out_once=1`。
  条件满足时，init 还会用 `var_hfs=ufs_darwin_data`。¹

数字都是在这台手机上量的（`sysctl kern.hakios.kthreads` 给出每个内核线程每秒醒几次）。空闲时的数字是主屏幕静止、
调制解调器的 GNSS 会话开着的时候量的。

## 空闲时少醒

这些线程原来每隔几毫秒就去看一次有没有事。打开对应的参数后，没事时线程等自己的事件，最多等 N 毫秒；
一有事马上醒。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `idle_set=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 用量过的值一次打开下面 12 个：`glink_idle=10 glink_follow=2 wifi_idle=4 sound_idle=100 bt_idle=10 mdm_idle=10 wifi_wq_idle=1000 haptic_idle=100 sound_feed_wait=20 net_idle=1000 mic_idle=100 torch_idle=100`。单独写的某一个以单独写的为准，写 `0` 也算。K40 默认的 `wifi_idle=50` 优先于这组预设中的 4 毫秒。 | 内核线程（空闲线程除外）每秒唤醒 7,900 → 2,000 次，CPU 8.9 → 3.5 % 个核心；内核总共每秒唤醒 15,600 → 4,100 次（开机约 11 分钟后量，同时开着「一起试过的」那一行里的其他参数）。Wi-Fi 速度、声音、蓝牙、调制解调器的收发不变。前 11 个全写出来，整行就是 1,104 个字符，放不下 |
| `glink_idle=N` | 10 | 毫秒 | 传感器 DSP 和音频 DSP 的链路（GLINK）连续 10 次没事后改成每 N 毫秒看一次；我们一发消息就醒 | 传感器链路每秒 880 → 94 次；音频链路 880 → 601（要一直给它送静音）；消息数不变 |
| `glink_follow=N` | 2 | 1–10，要和 `glink_idle` 一起 | 音频 DSP 的链路：如果这一次看到的只是 DSP 自己的消息，或者我们发出、没人等回答的消息（送声音线程写的数据，静音时也每秒约 38 次），之后只快看 N 次，不再是 10 次。要等回答的命令照样快看 10 次 | N=2：音频链路每秒 571 → 226 次（0.83 → 0.40 % 个核心）；22,565 段里 0 次断流；第一声到功放的时间跟以前一样 |
| `glink_irq=1` | 开 | 1，要和 `glink_idle` 一起 | 传感器 DSP 和音频 DSP 的链路由 IPCC 的中断叫醒（中断号 261，两个 DSP 按门铃都走它；以前没人接）：哪个 DSP 按了门铃就叫醒哪条链路；中断开着时两次查看之间最多等 1 秒（我们发消息也不再叫醒它：回答会按门铃），不再按 `glink_idle` 的节奏查看。两个 DSP 共用一根线：处理函数先屏蔽它，门铃都清掉以后再打开。遇到下面几种情况就永久退回 `glink_idle` 的查看：等满一整次却发现有门铃而没有中断（一分钟里 3 次）、中断比门铃多（每秒超过 2000 个）、有两条链路都不听的门铃、第一分钟一个中断都没有 | 静止、开着 idle 那一组时：音频链路每秒唤醒 225.6 → 100.0 次（每个门铃一次：声音喂送线程的写完通知），传感器链路 91.4 → 1.0，内核 2,079 → 1,585；中断数等于门铃数（12 分钟 74,328 / 74,339），没有漏；0 次欠载，开机的提示音、光线读数、ping 和吞吐量都和不开一样 |
| `wifi_idle=N` | 50 | 毫秒，1–500 | Wi-Fi 的 IPC 路由和收发环线程连续 10 次没事后改成每 N 毫秒看一次；我们一发东西就醒 | N=10：路由 885 → 169、收发环 862 → 153 次/秒，ping 中位数 2 → 6 ms。N=4：359 / 299 次/秒，ping 中位数 4 ms |
| `sound_idle=N` | 100 | 毫秒，1–1000 | 功放关着时扬声器监视线程睡；第一声把它叫醒 | 183 → 10 次/秒；声音开始后功放照样约 172 ms 起来 |
| `sound_feed_wait=N` | 20 | 毫秒，1–20 | 送声音的线程等 DSP 报告「这一段写完了」，不再每 2 ms 看一次 | 443 → 86 次/秒；22,571 段里 0 次断流 |
| `sound_pause=N` | 10 | 秒，1–600 | 功放停了以后再静 N 秒，就把音频 DSP 的播放会话暂停，不再每 20 毫秒喂它一段静音；这期间 iOS 写来的静音直接丢掉。第一个声音来时先让会话接着跑（约 1 毫秒），再开功放，前面排着的还是那几段，所以等的时间和以前一样 | N=10，静止时：`sound:feeder_thread` 每秒唤醒 50 → 1 次，`adsp:link_thread` 100 → 1 次，内核 1,701 → 1,354（run 185311）。暂停以后敲键盘（3 轮，run 194052）：每次最多 1.2 毫秒就接着跑了，功放的余量 29 毫秒和不开时一样，0 次欠载；每轮之后 10 秒又暂停，iOS 一直在写静音时也一样 |
| `bt_idle=N` | 10 | 毫秒，1–100 | 蓝牙芯片说自己要睡（IBS）、又没有要发的东西时，蓝牙串口线程睡；我们一发东西就醒 | 882 → 94 次/秒；空闲时芯片确实在睡，扫描照常。还没试过配对 |
| `bt_irq=1` | 开 | 1，要和 `bt_idle` 一起 | 用蓝牙 UART 自己的中断（中断号 639；以前没人接）：蓝牙芯片一发数据就把工作线程叫醒，所以芯片睡着时线程一次最多睡 1 秒，不再按 `bt_idle` 每 N 毫秒醒一次（我们回应之前，芯片除了唤醒字节什么都不能发）。只在线程要睡、UART 的接收队列是空的时候才打开这根线。遇到下面几种情况就永久退回 `bt_idle`：睡满一整次却发现有数据而没有中断（一分钟里 3 次）、中断来了却什么都没有（每秒超过 200 次）、芯片醒过但第一分钟一个中断都没有 | 静止、开着 idle 那一组和 `glink_irq=1` 时：`umi_bluetooth:bt_control_worker` 每秒唤醒 91.2 → 1.0 次，内核 1,585 → 1,417；芯片每醒一次一个中断，没有漏，没有传输错误；打开 设置 → 蓝牙 时（run 140444），iOS 发的 23 条 HCI 命令（查询、扫描开关、3 轮 LE 扫描）都过去了，没有被拒 |
| `mdm_idle=N` | 10 | 毫秒，1–100 | 开机 60 秒以后，调制解调器的 QRTR 监听在 20 ms 没有 MHI 事件后改成每 N 毫秒看一次，每次每个环最多处理 4 个事件 | 881 → 118 次/秒；收到的包和定位报告数一样，0 丢失 |
| `mdm_irq=1` | 开 | 1 | 调制解调器的 MHI 中断叫醒它的 QRTR 监听线程，线程每次处理完都等下一个中断（最多 1 秒，或到下一次 HELLO、状态行），不再每 `mdm_idle` 毫秒看一次；要同时开 `mdm_msi=1` 和 `mdm_idle`（idle_set 里有）。MSI 的数据改成 864，即设备树里 PCIe2 的那一块（中断号 864–895）：只开 `mdm_msi=1` 时写的是 960，比这颗 GIC 最大的中断号（959）大一，写过去等于没写。空闲后第一分钟一个中断都没来，就退回原来的轮询 | 静止时：`alioth_mdm:mdm_thread` 每秒唤醒 116.3 → 12.7 次，每个事件一个中断（每分钟 752 个），没有丢；收发的包、GNSS 报告和定位和不开一样 |
| `wifi_wq_idle=N` | 1000 | 毫秒，10–5000 | Wi-Fi（LinuxKPI）的工作队列空着时，线程改成 N 毫秒后再看，而不是 5 毫秒；有活马上醒 | 四个线程各 181 → 1 次/秒；速度和 ping 不变 |
| `umi_wifi_irq=N` | 2 | 1 或 2（2026-11-26 起在 `boot.args` 里写 2，现已内置） | Wi-Fi 改用芯片的中断，不再轮询：1，收发环——MSI 经过芯片自己的 SMMU 送到 GIC（从 800 号 SPI 起），收发环和数据组的处理函数挂在告诉芯片的那些向量上（这颗芯片是 3–12 和 14–31）；2，再加上 MHI 自己的中断（向量 0–2）叫醒 IPC 路由线程（`umi-ipcr`），它安静时最多等一秒 | 静止时（开机约 11 分钟，默认参数那一行开着）：Wi-Fi 相关线程每秒唤醒 929 → 300 次（`umi-ipcr` 357 → 2，`wifi-rings` 300 → 10；`wifi-ticks` 两边都是约 267），它们的 CPU 1.39 → 0.27 % 个核心，内核 4,107 → 2,766；ping 中位数 2 ms、8–9 MB/s，和不开一样 |
| `wifi_mon_ms=N` | 100 | 毫秒，20–1000 | ath11k 的监控状态环回收计时器（这颗芯片上它每 10 ms 重新定一次时、永远不停，静止时 Wi-Fi 计时线程 96 % 的唤醒都是它）在最近一秒收到的帧少于 20 个时改成 N ms 以后再到；有流量时，下一次定时就回到驱动的 10 ms。要开着芯片的中断、并让计时线程能睡得久才有用（`umi_wifi_irq=2 wifi_idle=50`；轮询模式下 wifi_idle 也是看收发环的间隔） | 开着 `umi_wifi_irq=2 wifi_idle=50`、静止时：`wifi-ticks` 每秒唤醒 93.4 → 21.4 次（N=100；一次运行里回收 48,660 → 9,259 次，一半的定时被拉长）；ping 中位数 2 ms、8.5 MB/s，收到的速率统计和不开一样 |
| `haptic_idle=N` | 100 | 毫秒，1–1000 | 没在振动时，振动服务等 iOS 送下一段波形，不再每 4 ms 看一次 | 224 → 10 次/秒；主屏幕长按照样有振动 |
| `net_idle=N` | 1000 | 毫秒，20–60000 | 从来不被轮询的网络接口（无线的那个），它的线程改成每 N 毫秒看一次；每分钟的统计行照样准时 | 93 → 1 次/秒 |
| `mic_idle=N` | 100 | 毫秒，1–1000 | 麦克风设备没打开时，它的服务等 iOS 来打开 | 48 → 10 次/秒。还没试过录音 |
| `torch_idle=N` | 100 | 毫秒，1–1000 | 手电筒灭着时，它的服务等 iOS 来叫 | 48 → 10 次/秒。还没试过打开 |
| `gov_idle=N` | 100 | 毫秒，40–1000 | CPU 调速（`cpugov`）每 20 毫秒看一次各核的负载；每一组核都在最低频率、几乎没事做（最忙的核不到 30%）、最近 500 毫秒没有触摸时，改成 N 毫秒后再看。手指一按下就马上叫醒它，所以触摸时的升频不会比以前晚；没有触摸而负载变大，要到这次小睡结束才看到 | N=100：静止时 `cpufreq:gov_thread` 每秒唤醒 47.8 → 11.1 次；静止时的频率和以前一样（大核平均 722–762 MHz，97–99% 的时间在最低档）；主屏幕上每 5 秒滑一次、共 12 次（run 154925）：13 次触摸照样都算到了，其中 12 次碰上调速在小睡，手指按下后 24–28 微秒就把它叫醒（以前要等到下一次看，最多 20 毫秒） |
| `gov_why=0` | 开 | 0（默认：有 `gov_idle` 时开） | 诊断用：每分钟在 `gov_idle` 那行旁边多打两行，说明调速为什么没小睡——每组核因为档位不在最低、正等着降档、最忙的核到了 30% 以上各拒绝了多少次，最忙那个核负载的分布，以及每个核这一分钟的忙碌比例。`gov_why=0` 关掉 | 2026-12-06 写好（12-05 的功耗测试：每分钟约 2900 次查看一次也没小睡），还没在手机上跑过 |
| `battery_time=1` | 关 | 1（关） | 电池告诉系统还能用多久（上游 common 5b1f065b，源自 OnePlus Nord 2 移植的思路）：电源上给出 TimeRemaining、AvgTimeToEmpty、AvgTimeToFull（分钟），用电量计的电量和约一分钟的平均电流算（插拔充电器时重新开始平均）；平均的前半分钟、电流低于 20 mA、或不知道电量时什么都不给。方向看是否在充电，不看电流的正负 | 2026-12-06 写好，已在内核里（日志行 "battery_time=1: minutes to empty ..."）；还没跑过 |
| `gov_idle_pct=N` | 30% | %，10–90（30） | gov_idle 的门槛：每组核最忙的那个都低于 N% 时调速才小睡（和以前一样是 30）。80 = 只要没有哪组要升档就小睡（1.25 倍还低于最低档）；负载变大要到小睡结束才看到，手指一按马上叫醒 | 2026-12-06 写好，还没在手机上跑过（12-05 的功耗测试一次也没小睡；12-04 以前 66–85% 的查看都在小睡后） |
| `usb_idle_ms=N` | 关 | 毫秒，5–200（关） | 设备模式的 USB 线程不管插没插线都每 1 毫秒看一次控制器（每秒约 1000 次唤醒，静止时内核里最多的）；PMIC 看到外面没有 VBUS（没插电脑的线，每 250 毫秒看一次）时改成每 N 毫秒；VBUS 回来又是每 1 毫秒 | 2026-12-06 写好，还没在手机上跑过 |
| `keys_dark_ms=N` | 关 | 毫秒，20–100（关） | 侧边键和音量键每 20 毫秒读一次（每次两次 PMIC 读）；面板睡眠时改成每 N 毫秒——按一下比这长，唤醒最多晚 N 毫秒 | 2026-12-06 写好，还没在手机上跑过 |
| `keys_let_go=1` | 关 | 1 | PMIC 不回应时被按住的侧边键或音量键，1 秒后算作松开；PMIC 恢复回应时如果还按着，就算重新按下（来自上游 acaa7f1b、7d80dc23） | 还没在手机上跑过 |
| `clock_floor=1` | 关 | 1 | 加载器没给时间，或给的时间早于内核编译时间时，时钟从编译日期开始，而不是 1970 年（来自上游 5cfba6b0） | 还没在手机上跑过；加载器平常会给时间，所以很少起作用 |
| `logsave_dark_ms=N` | 关 | 毫秒，200–2000（关） | logsave 每 100 毫秒看一次控制台；SpringBoard 熄屏后改成每 N 毫秒（超过内核能留的一阵日志照常记为丢失）。另外 2026-12-06 起总是这样：没有新内容就不 fsync | 2026-12-06 写好，还没在手机上跑过 |
| `wifi_ps_dark=1` | 关 | 1（关） | 面板睡眠时打开 Wi-Fi 的省电（ath11k 的 WMI sta power-save），唤醒时关掉——之前一直关着，每个信标帧都会到处理器。没有连上网络时什么都不变 | 2026-12-06 写好，还没在手机上跑过 |
| `wifi_leave_quiet=1` | 关 | 1（关） | 没有连着网络时收到断开请求，不再告诉 wifid「连接断了」。wifid 每次连接前都会先发一两次断开；「忽略此网络」之后什么都没连着，这些假的「断了」在下一次连 802.1X 网络时才到，wifid 就放弃了（-3905），连接请求根本没到驱动：忽略后重新加入在约 40 ms 内失败。0：照旧 | 原因从一次 802.1X 测试的日志里读出；12-06 在手机上验证过（run 150659）：「忽略此网络」后重新加入同一个 802.1X 网络——先弹证书确认，关联后 2.4 秒拿到密钥 |
| `wifi_set_root=1` | 关 | 1（默认 0：和以前一样） | Apple80211 的设置类请求（加入、密钥、开关、断开、扫描）只有 root 能发，和 Apple 自己的驱动一样；查询类谁都能发。wifid 是 root。系统的 eapolclient（由 configd、wifid 或 launchd 启动）不管是哪个 uid，都还能设置 CIPHER_KEY 和 PMK_CACHE_CLEAR，所以 802.1X 照样能连。不管开没开，每个进程第一次发设置请求时都会把它的 uid 记进日志。来自上游 b26b7041 | 还没在手机上跑（12-06：能编译） |
| `wifi_rssi_bounds=0` | 开 | 0（2027-01-02 起默认 1） | 写 `0` 则和以前一样拒绝 RSSI_BOUNDS（106）。默认会回答 wifid 启动时问的这一项：版本 1、-19、65、门限 -80 dBm（`wifi_rssi_threshold=DBM` 可改，-127 到 -1）。不回答的话，iOS 不会自己加入认识的网络，只能手动点。来自上游 876a7887 | 手机实测，2027-01-02，数据在内存里、`wifi_file=0`：已知网络、密码在钥匙串里，不回答时 iOS 自己加入 0/3 次，回答后 3/3 次。上次开机记住的网络（数据保留）还没试 |
| `wifi_wpa3_refuse=1` | 关 | 1（默认 0：和以前一样） | 只要求 WPA3 个人版（SAE）或 PSK-SHA256 的加入请求立刻拒绝，并在日志里说明原因，原来连着的网络不断。WPA2/WPA3 混合网络按 WPA2 加入；802.1X 不拒绝。来自上游 d02a3a4c | 还没跑 |
| `wifi_wpa_strict=MASK` | 关 | 0–0x3f（默认 0：和以前一样） | 加强 WPA2 握手和收包检查。1：只有每项检查都通过的第 3 条消息才拿来定密钥；重发的组密钥只回应，不再装一次。2：第 3 条消息里的 RSN 元素必须和信标里的一样。4：丢掉校验失败或 Michael 校验失败的帧，以及装好密钥以后驱动没解密的帧（不开也会计数）。8：认证和关联的回应只在正在等的时候才算。16：组密钥更新在锁里复制，同一编号的新密钥替换旧的。32：出错路径的清理。来自上游 90ba7305、0e04210d、6f242b55、027b5563 | 电脑上测试：tools/wpa-test 的 195 项照样全过，另加 276 项 strict 测试（伪造的第 1 条消息不再让加入失败；RSN 不一致会被拒绝） |
| `sensor_dark=1` | 关 | 1（关） | backboardd 里我们的库每 100 毫秒看一次方向、每 250 毫秒看一次光线；SpringBoard 熄屏后改成各每秒一次——亮屏后一秒内恢复原来的频率 | 2026-12-06 写好，还没在手机上跑过 |
| `blk_wfe=1` | 关 | 1（关；引导程序那一行的参数） | 有 `ufs=2` 时引导程序的核每轮看 64 次内核的块设备信箱、中间空转，整轮运行都不空闲；加上它就看一次然后 WFE 等事件流的下一拍（约 53 微秒）——一个请求最多多等一拍。需要带它编译的引导程序镜像（开发目录的 work/out/alioth-xnu-wfe.img） | 2026-12-06 写好，还没在手机上跑过 |
| `gpugov_idle=1` | 开 | 1 | GPU 调速（`gpugov`）每 50 毫秒看一次 GPU 的负载；GPU 已经在最低频率、100 毫秒没有新的提交、最近 500 毫秒没有触摸时，改成等下一次提交或手指按下（最多等 1 秒）；每次看做的事不变 | 静止时（run 171404，晚一些的普查）：`adreno:gpu_gov_thread` 每秒唤醒 19.6 → 1.2 次（大约一秒看一次，每分钟 1–2 次提交把小睡提前结束）；在主屏幕上滑 12 次：GPU 的频率和投票都和不开时一样（那几分钟 670 MHz 占 9–11%），7 次小睡被触摸叫醒，7 次被提交叫醒（run 163326） |
| `gpugov_pending=0` | 开 | 0（2026-12-23 起默认 1） | `gpugov_pending=0` 恢复旧的调速规则。默认情况下 GPU 调速把 GPU 还没做完的工作算进去。两处改动：(1) "100 毫秒没有新提交 → 降到最低频率"这条规则只在提交过的工作全部做完时才用；(2) 一次 50 毫秒的查看，如果开始时还有没做完的工作、结束时仍然没做完，就算 100% 忙（以前忙的时间要等下一次提交才加上，这样的一次查看读出来是 0%）。不开时，像 Yamanote Rush 这样提交一帧就等它做完的游戏会被压在最低频率：370 MHz 下一帧要 100 多毫秒，调速看到 100 毫秒没有提交就认为 GPU 空闲；只有触摸才把它拉到最高频率 500 毫秒。它每分钟的那行是 370 MHz 56%、670 MHz 41%，中间两档 0%，而每个命令缓冲都要等 GPU 约 60 毫秒。每分钟那行后面多一行 `gpugov_pending: N looks counted busy ...` | 2026-12-22 根据我们手机上两次 Yamanote Rush 运行的每分钟记录写的；2026-12-23 图形门禁（gate 1223-000445）：没有退步；按 owner 的话（"修好的就应该是默认"）设为默认 |

## Wi-Fi

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `wifi_mimo=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 关联请求里的 SM 省电字段写成「关」，跟 Linux 的 mac80211 给两路接收都开着的设备写的一样。以前原样传了驱动的「static」（只开一路） | 路由器从一路改成两路发（空口 433 → 867 Mbit/s）；TCP 接收 122–149 → 161–181 Mbit/s |
| `wifi_he=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | Wi-Fi 6：路由器声明支持 HE 时，关联请求带上我们的 HE 能力，并把路由器的 HE 能力和运行参数交给驱动 | 收到的帧从 VHT MCS 9 变成 HE MCS 9、两路、80 MHz。TCP 不变：剩下的接收上限在网络那边（同一台手机的 Android、同一个路由器，比例一样）。和 `wifi_mimo=1` 一起用 |
| `wifi_ht_ampdu=N` | 3 | 1–3（2026-11-26 起默认 3；0：和以前一样） | 关联请求里的 HT A-MPDU 系数（16 / 32 / 64 KB）。FreeBSD 的 LinuxKPI 把 ath11k 的「64K」定义成 0，实际意思是 8 KB | 量不出提升（VHT 帧路由器按 VHT 自己的上限发） |
| `wifi_off_wait=N` | 300 | 毫秒，1–10000（2026-11-26 起默认 300；0：和以前一样） | 关 Wi-Fi 时固件从来不回「关」这个请求：只等 N 毫秒，不再等 10 秒，然后把服务消失当成回答，跟 Linux 的 ath11k 一样 | N=300：每轮结束时关驱动从 11.36 秒变成 0.39 秒 |
| `wifi_answers=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | Apple80211：wifid 的 SET_PROPERTY（383）照收、不做什么；COUNTRY_CODE（51）记下来，对应的 get 原样返回。不动射频的地区设置 | 4 分钟里 wifid 的「Failed to set locale」13 → 0 次 |
| `wifi_rssi_event=1` | 开 | 0 或 1（2026-12-02 起默认 1） | 内核把信号强度告诉 wifid（APPLE80211_M_RSSI_CHANGED，事件 39：RSSI、每路天线的 RSSI、信噪比、噪声），每次连上时发一次，连着时每 5 秒一次。状态栏的 Wi-Fi 格数只从这个事件来；没有它，格数就是 SpringBoard 启动时读到的那次，之后只要重连过（关掉再打开 Wi-Fi、在设置里选了网络），图标就一直是 0 格、灰色，虽然网是通的 | run 015423 没开：在设置里连网、关开 Wi-Fi 之后都是灰的（重启 SpringBoard 后满格）。run 021453 开着：在设置里关掉再打开 Wi-Fi，重新连上，满格白色 |
| `wifi_file=0` | 开 | 0（默认 1：包里的网络 `fw/network` 每次开机自动连接） | 开机不连任何网络，射频等「设置 → Wi-Fi」来要：在那里扫描、输入密码连接、切换网络（[SunStarJ](https://github.com/SunStarJ) 的 35fae74，2026-12-02 合入）。`WIFI_SETUP=settings` 的用法见 [kit 指南](../../devices/redmi-k40/kit/README-kit.md) | 作者那边（12-01）：在 K40 上反馈可用，控制路径在电脑上带 sanitizer 测过；[Wi-Fi 设置](wifi-settings.md#zh) 里的 7 项真机检查还没逐项做。我这边（run 011102，默认的 `wifi_file=1` 加合入后的代码）：文件里的网络在射频启动后 1.5 秒连上，设置里打勾、旁边列着扫到的网络；在设置里关掉再打开 Wi-Fi，0.33 秒后自己连回去。`wifi_file=0`（run 015423，dac4075 的内核）：开机不连网；owner 在设置里选了网络、输入密码，连上了，网是通的（状态栏图标是灰的：见 `wifi_rssi_event`） |

## 触摸

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `touch_report_len=N` | 62 | 字节数，8–63（默认 62；每次读都失败时自己试别的长度） | 从一开始就按 N 字节读 FocalTech 的报点。不加这个参数时：开机后头 16 次读全部失败，内核先记下固件版本和厂商 ID，再试 63 字节（10 个触点后面多一个字节，CRC 也盖住它：[issue #3](https://github.com/xiongnemo/hakios-alioth/issues/3) 那块换过的屏，[jiesenx](https://github.com/jiesenx) 查出来的），然后试 32、26、20、14、8（触点更少），哪个能读就一直用哪个；一轮都不行，只要还没读到过报点，就每 500 毫秒再试一轮（[issue #3](https://github.com/xiongnemo/hakios-alioth/issues/3) 那颗芯片开机后约 49 秒内只回全 0 的帧）。内核日志里 `focaltech:` 开头的行会写明 | 本机的芯片：62 字节，不会走到回退。[issue #3](https://github.com/xiongnemo/hakios-alioth/issues/3) 的芯片：63 字节，触摸正常（[jiesenx](https://github.com/jiesenx) 用自己按 63 读的版本测的） |
| `touch_wake=N` | 3 | 0–3（3，2026-12-05 起） | 熄屏时触摸怎么处理。3：和 iPhone 一样由 iOS 决定，看设置 › 辅助功能 › 触控 › "轻点唤醒"，这里默认关闭（`tap_to_wake=1`：用 iOS 自己的默认值，开）：关着什么都不做，开着轻点一下就唤醒（还没有距离传感器，放在口袋里也一样）。0：不管设置，什么都不做；1：所有触摸都交给 iOS 并点亮屏幕（以前的行为）；2：双击唤醒，其他触摸都不交给 iOS。熄屏前已经按着的手指照常 | 12-05 的续航测试：用 1 时，大多数熄屏后约 4 秒屏幕又亮了 |
| `touch_crc0=N` | 关 | 1–2（关） | 带 FocalTech 触摸芯片的换屏（runtime ID 0x5652，[issue #4](https://github.com/xiongnemo/hakios-alioth/issues/4)）发出的真实触摸报告在 CRC 的位置是 00 00：1 在报告本身完整时（没有手势、数量合理、每个触点都在屏内、最后一个触点后都是 0xff）接受它——由 [@areltiyan](https://github.com/areltiyan) 发现并写了补丁；2 另外接受晚一个字节的报告和尾部变成 01 的报告。原装芯片总是发 CRC。换过的屏幕只能尽力支持 | [@areltiyan](https://github.com/areltiyan)（1）：之前 7068 次读 0 次有效，之后 3816 次读 2599 次；2：用他的帧在电脑上测过 |
| `touch_skip_zero=N` | 开 | 0–1（2026-12-25 起默认 1） | 有的换屏 FocalTech 芯片（runtime ID 0x5652，[issue #18](https://github.com/xiongnemo/hakios-alioth/issues/18)）的空槽位全是 0，原装芯片是 0xff：这样的槽位被当成 0 号手指按在 0, 0 不放，真实的触摸就成了第二根手指，要两根手指才有反应。开了以后，位置在 0, 0 而且不是抬起的槽位不算，整份全是 0 的报告不信（不按下也不抬起手指）。由 [@songchiyu](https://github.com/songchiyu) 发现并在输入路径上修好；这里是在触摸驱动里做同样的事。代价是屏幕最角上那一个像素的触摸会丢。`touch_skip_zero=0` 关掉。原装芯片两种都不会发（它的空槽位是 0xff） | 2026-12-25，[@songchiyu](https://github.com/songchiyu) 的换屏（runtime ID 0x5652），配合 `touch_read_ctrl=0x80`，只用驱动里的这个：单指点按和拖动、双指缩放、长按几秒、四个角都能点到；整个过程跳过了 1641 份全 0 的报告，报告里 0, 0 的槽位一个也没有。这里的原装屏（2026-12-26，内存，owner 用手指试）：点按、拖动、在地图里双指缩放、长按、四个角都和以前一样；1591 个手指位置，0 份坏报告，全 0 的报告和 0, 0 的槽位都是 0 个（原装芯片本来就不会发） |
| `touch_lift=1` | 关 | 1（默认 0：和以前一样） | 250 ms 内没有一份可信的报告，按着的手指就当作抬起（`touch_lift_ms=N` 可改，50–5000）。同时，FocalTech 某个槽位的事件不是按下也不是接触时当作抬起；报告里手指数是 0、某个槽位却是按下的，这份报告不信。来自上游 5a0f8bff、fb456cc7 | 还没跑；要测按住不动的长按 |
| `touch_guard=1` | 关 | 1（默认 0：和以前一样） | /dev/hakios-touch 只让一个程序读（第一个打开的，也就是 backboardd；root 除外，其他程序再打开会得到 EBUSY）。写只允许 root，以及 backboardd（USB 键盘的指示灯）、bluetoothd（`bt_hid`）、assistivetouchd（`at_home`）；这三个都按可执行文件路径和父进程是 launchd 来认。其他程序得到 EPERM。来自上游 cc73dc8c | 还没跑 |
| `touch_dark_stop=1` | 关 | 1（关） | 熄屏时触摸屏每 50 毫秒看一次；加上它，在 iOS 不要任何触摸时（backboardd 的 TouchDetectionMode 为 0xff：熄屏且轻点唤醒关闭）完全不看，直到亮屏。轻点唤醒打开时照旧每 50 毫秒 | 2026-12-06 写好，还没在手机上跑过 |

## 侧边传感器诊断

默认关闭，仅限 alioth。每个参数单独用一次内存启动，按下面的顺序来。

`fpc_diag=read` 只记录一次 GPIO23 和 GPIO24 的配置、输入电平及输出锁存值。

`fpc_diag=vote` 不碰引脚，也不投任何供电票。它只问 RPMh：应用处理器自己对 L13A 的请求现在是什么
（不是这一路的实际电压，也不含其他处理器的请求）。之后，这次启动里 Wi-Fi、蓝牙和相机驱动本来就要投的票，
最多回读十四次。启动时带上 `wifi=1 umi_bt=1 cam=5`，并打开再关闭一次“相机”，这样才有关断的票可读。

| 日志 | 含义 |
|---|---|
| `fpc: vote: ldoa13 enable=0 voltage=0: what the pulse starts from` | L13A 空闲，开机以来这边没有请求过它（`voltage=0xce8` 表示留有一个 3304 mV 的请求） |
| `... ALREADY VOTED ON`、`... ANOTHER VOLTAGE` | 已经有人在请求它：不做脉冲 |
| `... BITS BEYOND THE FIELDS`、`fpc: control ... DIFFERENT` | 读回的值与写下的票不一样。旁边带编号的行给出整个字、有定义的位，以及应答寄存器在请求之前（`was`）和清理之后（`late`）的值。弄清比较方法之前不做脉冲 |
| `fpc: control ... SAME` | 写什么就读到什么，开和关都算 |
| `fpc: vote stopped at 步骤: 原因`、`fpc: control ... NO READING` | 在哪一步停下，以及期望值和实际值 |
| `fpc: vote ended: error=0 slot=returned` | 前两次读取结束。`QUARANTINED` 表示这次启动不再使用该命令槽 |

只有当 `vote` 那次启动显示 `ldoa13 enable=0 voltage=0`，而且所有 control 行（其中至少一行是 `enable=0`）
都是 `SAME`，才考虑 `fpc_diag=pulse`。

脉冲测试要求两个脚都空闲，应用处理器对 L13A 的使能请求为关。内核请求 3304 mV 并读回核对，
在 GPIO24 拉低复位和释放复位后各读一次 GPIO23。`rise=1` 表示两次分别读到 0、1。
最后拉低复位，恢复并检查供电请求和引脚。`fpc: pulse stopped at ...` 和 `fpc: pins stopped at ...`
指出去程停在哪一步，`fpc: undo stopped at ...` 指出哪一步没能还原，`the reset was worked` 或 `left low` 说明有没有动过复位脚。
若显示 `RESTORE UNCONFIRMED`，停止测试，此时供电请求或命令槽可能还未归还，直到手机重启。
手机上只跑过一次（2027-01-01），结果是 `RESTORE UNCONFIRMED`，而那个版本没有说停在哪里。
`vote` 和上述日志只在主机模型上验证过。全程不向传感器发送命令。

## 声音

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `amp_lead_ms=N` | 40 | 毫秒，最多 200（2026-11-26 起默认 40；以前是 0） | 功放起来要 170–182 ms，可 DSP 里只排着 160 ms 的声音。所以功放关着时来了声音，送声音的线程先把它压住 N 毫秒，晚的这点时间之后靠丢掉静音补回来 | 开头的余量从 −10 到 −22 ms 变成 +25 ms（N=40）；一点没截掉，0 次断流 |
| `amp_hold_ms=N` | 3000 | 毫秒，1000–600000（默认 3000） | 静音多久以后关功放 | 没量：要量电池电流才能权衡 |
| `amp_look_ms=N` | 200 | 毫秒，20–5000（默认 200） | 放声音时，隔多久通过软件模拟的 I2C 读一次功放的状态 | 量不出提升 |

## 画面

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `gl_wrap_once=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 渲染服务给 CGImage 加表面只加一次，不再每帧加 | 主屏幕掉帧 2.6 / 3.9 % → 1.7 / 2.0 %；显示线程忙的时间少了约 11 % |
| `state_shaders=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 保存 App 状态时，连同它的着色器缓存和 Metal 翻译结果（`Library/Caches/hakios-mesa`）一起存 | Flutter Check 重启后恢复状态：最长的一帧 33 → 5 ms；状态压缩包大 183 KB |
| `mesa_cache_files=1` | 关 | 1（默认关） | OpenGL ES 和 Metal 的着色器缓存（Mesa 的，在每个程序的 Library/Caches/hakios-mesa）改成每条一个文件，不用 Mesa 的数据库——数据库每次读写都要一把进程锁和两把文件锁：六个着色器编译线程不再排队等它 | 还没在手机上跑过 |
| `gl_nodefer=1` | 关 | 1（默认关） | OpenGL ES：freedreno 每次提交都马上交给内核，不再把小的提交攒在一起（`tools/mesa/fd-nodefer.patch`）；为了合成器每帧结束时少等，代价是每帧多几次进内核的调用 | 还没在手机上跑过 |
| `gl_ir3_threads=N` | 在线核心数的一半 | 1–16（默认：在线处理器的一半，3） | OpenGL ES：这么多个着色器编译线程（`tools/mesa/ir3-compile-threads.patch`，和 Metal 的 `metal_ir3_threads` 一样） | 还没在手机上跑过 |
| `gl_state_stream=1` | 关 | 1（默认关） | OpenGL ES：freedreno 从这次提交自己的缓冲区里切出每次绘制的状态（`tools/mesa/fd-state-stream.patch`，和 Metal 的 `metal_state_stream=1` 一样）：每个状态组不再对它的缓冲区加一次引用再放掉，提交刚加过的缓冲区不再去表里查一遍，表一开始就是上一次提交的大小——合成器这部分记账约占 backboardd 的 7%。交给 GPU 的命令不变 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `gl_flush_why=1` | 关 | 1，或进程名（默认关） | OpenGL ES 的诊断：freedreno 大约每 5 秒报一次帧中间为什么要冲刷批次（`tools/mesa/fd-flush-why.patch`，HAKIOS_FD_FLUSH_WHY）：控制台上的 "fd-flush-why:" 行——每帧各类批次数（GMEM 及其分块数和颜色恢复、sysmem、空批次、非绘制批次）、是什么让它们冲刷的（绘制或拷贝读了别的批次正在画的东西、第二个写者、依赖、glFlush）、这样冲刷之后又被接着画的帧缓冲（"reopened"），以及最常见的 8 组（写者帧缓冲、资源、读者）。`gl_flush_why=NAME`：只在名字含 NAME 的进程里（合成器是 `backboardd`）；帧数在合成器每帧结束时数。画出来的东西不变 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `gl_reopen_sysmem=1` | 开 | 1，或进程名；2026-12-12 起默认开（主人定的）；`=0` 关 | OpenGL ES：一个颜色缓冲先前的批次在同一帧里因为别的批次要读或写它画的东西而被冲刷之后，接着在这个缓冲上画、又需要原来像素的批次改在系统内存里渲染，不进 GMEM（`tools/mesa/fd-reopen-sysmem.patch`，HAKIOS_FD_REOPEN_SYSMEM）：不用把缓冲恢复进分块，不用再存回一遍，也不用再跑一趟 binning。CoreAnimation 的特效每帧大约把 backboardd 的主帧缓冲切开 5 次（`gl_flush_why`，2026-12-10）。freedreno 的 autotune 本来就会把批次分到两边；多重采样的批次仍走 GMEM，读帧缓冲（framebuffer fetch）的批次没开 `gl_fbfetch_sysmem` 时也仍走 GMEM。`gl_reopen_sysmem=NAME`：只在名字含 NAME 的进程里；帧在合成器每帧结束时算。同时最多记住 128 处切分（2026-12-11 之前是 16）。和 `gl_flush_why` 一起开时，它的第一行末尾是 "moved to sysmem N (draws D)"，即每帧挪到 sysmem 的批次数和它们的绘制数；另有一行 "sysmem rules:"：每条规则挪了多少、有多少处切分没等到下一个批次就被挤掉了（evicted），以及留在 GMEM 里的每次恢复为什么留下（fbfetch、msrtt、msaa、not marked、over N） | 2026-12-11 在手机上（记 16 处切分）：G-PHONE 通过（GPU 83/83，Pixels 444/0/0），Effects 截图 15 张里 14 张一致（第 15 张没法比）；每帧 GPU 时间控制中心 -5%，主屏幕 -3%；每帧挪了 0.2–3.1 个批次。记 128 处（6 次 census 开机）：一处都没被挤掉，控制中心每帧 GPU 时间 -4..-10%。和 `gl_fbfetch_sysmem` 一起（2026-12-11）：像素一致，合成器每帧 GPU 时间 -5..-14%，帧数不变 |
| `gl_restore_sysmem_draws=N` | 关 | 1–4096（默认关） | OpenGL ES：凡是要把颜色缓冲恢复进 GMEM、绘制数不超过 N 的批次，都改在系统内存里渲染——不只是 `gl_reopen_sysmem` 管的那种切分之后接着画的批次，也包括比如一帧里第一个在某个目标上接着上一帧的像素画的批次（`tools/mesa/fd-reopen-sysmem.patch`，HAKIOS_FD_RESTORE_SYSMEM_DRAWS）；仍走 GMEM 的批次和前者一样。对所有用我们 OpenGL ES 的进程。两个都开时，切分之后接着画的批次算 `gl_reopen_sysmem` 的。和 `gl_flush_why` 一起开时，"sysmem rules:" 行里是 "restore rule (N ..) moved R (draws D)" | 2026-12-11，N=16：单开几乎什么都没挪（每帧 0.01–0.35 个批次）；和 `gl_fbfetch_sysmem` 一起开时 GMEM 恢复几乎没了，但每帧 GPU 时间没降、帧数反而变差（4 次 census 开机），所以仍然关着 |
| `gl_fbfetch_sysmem=1` | 开 | 1，或进程名；2026-12-12 起默认开（主人定的）；`=0` 关 | OpenGL ES：着色器里读帧缓冲（framebuffer fetch，CoreAnimation 的混合模式）的批次，也可以被 `gl_reopen_sysmem` / `gl_restore_sysmem_draws` 挪到系统内存里——只能被它们挪，多重采样的仍走 GMEM（`tools/mesa/fd-reopen-sysmem.patch`，HAKIOS_FD_FBFETCH_SYSMEM）。2026-12-11 控制中心每帧约 15 次 GMEM 恢复里有约 12 次就是因为它留在 GMEM。用的是 Mesa 自己在 sysmem 里读帧缓冲的路（读指向颜色缓冲本身、GPU 按重叠图元冲刷的模式、第一个这样的绘制前冲一次缓存）；这种批次里有清屏时，清完之后还会让纹理缓存失效一次。和 `gl_flush_why` 一起开时，"sysmem rules:" 行末尾是 "fbfetch moved F (draws D)"（两条规则挪走的批次里读帧缓冲的那些）；留在 GMEM 的仍记在 "kept in GMEM: fbfetch" 下 | 2026-12-11 和 `gl_reopen_sysmem` 一起（2 次 G-PHONE、4 次 census 开机）：G-PHONE 通过（GPU 83/83，Pixels 444/0/0），Effects 截图 15 张里 14 张一致，控制中心的材质一模一样；每帧 GMEM 恢复主屏幕 2.5 → 1.3、设置 6.8 → 2.3；每帧 GPU 时间主屏幕 -14%、设置 -12%、App 切换器 -5%，控制中心不变；帧数和 backboardd 的 CPU 不变 |
| `metal_fbfetch_sysmem=N` | 关 | 1–4096（关） | Metal 版的 `gl_reopen_sysmem=1` + `gl_fbfetch_sysmem=1`，主要给 Metal 上的 CoreAnimation（`ca_metal=1`）用：在一个之前被拆开的颜色缓冲上接着画的批次，改在系统内存里渲染，不再把这个缓冲恢复进 GMEM；读帧缓冲的批次（CoreAnimation 的混合模式）在不超过 N 次绘制时也一起挪过去。Metal 的库用自己的名字读这些开关（`tools/mesa/metal/fd-sysmem-metal.patch`，HAKIOS_FDM_REOPEN_SYSMEM / HAKIOS_FDM_FBFETCH_SYSMEM），所以在同时有两个库的进程里，OpenGL ES 那边默认开着的开关不再影响它。Metal 上没有帧结束：一次拆分由这个缓冲上的下一个批次用掉（最多记 128 个） | 2026-12-12 写好；补丁在 Metal 的补丁序列里能打上，驱动能编译；还没在手机上跑过 |
| `metal_zonly_sysmem=1` | 关 | 1（关） | 只往深度（或深度/模板）附件里画、没有颜色附件、单采样、面积不小于 1 Mpx 的 Metal 渲染通道（也就是阴影贴图），freedreno 改在系统内存里渲染，不再分块。Yamanote Rush 的 4096x2048 阴影通道分 33 块画要 7.35 ms 一帧（每块都要把落到它上面的绘制重放一遍，前面还有一趟分块，画完再把深度写回去），freedreno 自己把它放到系统内存里时只要 2.3 ms（`metal_gpu_trace=1`，2026-12-23）。补丁 `tools/mesa/metal/fd-zonly-sysmem.patch`（HAKIOS_FDM_ZONLY_SYSMEM）；必须留在分块里的通道照旧；`metal_fd_trace=1` 会记下挪了哪些 | 2026-12-23 写好；补丁在 Metal 的补丁序列里能打上，这个文件能编译；还没在手机上跑过 |
| `metal_ir3_debug=FLAGS` | 关 | Mesa `IR3_SHADER_DEBUG` 的名字，逗号分隔（关） | 给 Metal 进程设 `IR3_SHADER_DEBUG`，让着色器编译器（ir3）带上它的测试开关运行，比如 `metal_ir3_debug=nopreamble`（不用着色器 preamble）、`nouboopt`（不把 uniform buffer 降成常量）、`nocache`（不用 ir3 的磁盘缓存）。ir3 的磁盘缓存按这些开关区分；我们自己的翻译缓存在 ir3 之前。用来二分 GPU 卡死和画错的测试路，不是修复 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_fit_waves=N` | 关 | 1–8 个 vec4（关） | Metal 提速：片元着色程序以 128 线程宽运行、只差一点就能同时放下两批线程时，调整指令顺序来少占寄存器；还多出来的（最多 N 个 vec4）先存到内存（ir3 的 `HAKIOS_IR3_FIT_WAVES`，`tools/mesa/metal/ir3-waves-fit.patch`，计入 ir3 磁盘缓存的键）。A650 的寄存器一共 64 个 vec4，只放得下一批时，它一等贴图，运算单元就全停着。Yamanote Rush 的 YR/Toon 有 165 个代码块，只有软阴影的 16 次采样那一块要 19.6 个，其余都不超过 16 | 电脑上（2027-01-02）：YR/Toon 的寄存器 32 → 16，不用存内存，8,260 → 8,632 条指令。还没在真机上跑过 |
| `metal_fs_dbl_max=N` | 关 | vec4，2–1024（关：Mesa 的规则，整个寄存器文件） | 片元着色器只有在两倍寄存器占用不超过 N 个 vec4 时才跑 128 线程宽，否则跑 64 宽（ir3 的 `HAKIOS_IR3_FS_DBL_MAX`，我们的补丁 `tools/mesa/metal/ir3-fs-dbl-max.patch`；这个值算进 ir3 磁盘缓存的键）。Yamanote Rush 的场景着色器占 32 个 vec4，128 宽时一个波就要占满 A650 的整个寄存器文件（64）；这个游戏的 GPU 卡死就是片元波一直启动不了。`48`：超过 24 个 vec4 的片元着色器都跑单宽。`16` 是上游 Mesa 从 25.2 起对 16 位运算不多的着色器用的规则（"Prioritize max waves over doubling threadsize for non-fp16 shaders"：只有占用不超过 8 个 vec4 才跑 128 宽，在别的 Adreno 上测过更快）。用来测那个卡死的测试路 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_fs_end_nops=N` | 关 | 1–256（关） | 每个片段着色器的 end 前面加 N 个 nop（ir3 的 `HAKIOS_IR3_FS_END_NOPS`，我们的补丁 `tools/mesa/metal/ir3-fs-end-nops.patch`；这个值是 ir3 磁盘缓存键的一部分）。为 Yamanote Rush 在 A650 上的 GPU 卡死（顶点和片段两边互相等的死锁）做的测试开关：Mesa 的 issue 16389「[Turnip/A650] Hangs in several games」发现在那里加大约 30 个 nop 能止住那些卡死（它的另一个办法 `PC_MODE_CNTL` 0x9f 可以用 `metal_fd_magic=` 设）。代价是每个片段着色器末尾多 N 条指令 | 2026-12-24 写好；还没在手机上跑过 |
| `metal_fd_nonpos_pad=1` | 关 | 1（关） | 片段着色器的 varying 占奇数个 vec4 槽位时，`VPC_CNTL_0` 的 NUMNONPOSVAR 多算一个 vec4（4）（gallium 的 `HAKIOS_FD_NONPOS_PAD`，我们的补丁 `tools/mesa/metal/fd6-nonpos-pad.patch`）——上游 Turnip 在 a7xx gen1/gen2 上的 quirk `QCTDD08049535_numnonposvar_alignment` 就是这么做的，它的注释说不这样 varying 存储的分配/释放会出错。为 Yamanote Rush 在 A650 上的 GPU 卡死（顶点和片段两边互相等的死锁，VPC 的内存被 varying 占满；它的片段着色器读 26 个 varying 分量，即 7 个 vec4 槽位）做的测试开关；上游没有给 a6xx 设这个 quirk。代价是用到它的地方每个顶点多占一点 VPC 内存 | 2026-12-24 在手机上跑过（Yamanote Rush，30 分钟）：没止住卡死（卡了 3 次） |
| `metal_fs_switch_label=N` | 关 | 1–1024（关；上游用 42） | 一旦用过长度达到 N 个 instrlen 单位（每单位 16 条指令）的片段着色器，之后每次换程序的绘制之前都先发两个 `CP_EVENT_WRITE(LABEL)`（gallium 的 `HAKIOS_FD_FS_SWITCH_LABEL`，我们的补丁 `tools/mesa/metal/fd6-switch-label.patch`）。上游合并请求 !47656「tu: emit events after long fragment shaders on A650」（2026-12-19 起，尚未合并）：在 A650 上，跑过 42 个单位以上的片段着色器之后，某个着色器处理器换程序时可能还留着之前那个片段着色器的指令缓存和常量；Android 驱动在之后每次换程序前都发两个 LABEL 事件。为 Yamanote Rush 的 GPU 卡死做的测试开关（它的 YR/Toon 片段着色器约 530 个单位） | 2026-12-24 用 42 在手机上跑过（Yamanote Rush，30 分钟）：没止住卡死（卡了 5 次） |
| `metal_fd_syncdraw=1` | 关 | 1（关） | 诊断用：每次绘制之后都 `CP_WAIT_FOR_IDLE`，每个绘制做完下一个才开始（gallium 的 `HAKIOS_FD_SYNCDRAW`，同一个补丁；相当于 Turnip 的 `TU_DEBUG=syncdraw`）。如果 Yamanote Rush 顶点和片段互相等的死锁需要两个绘制同时在跑，开了它就不会卡。慢：每帧更久 | 2026-12-24 在手机上跑过（Yamanote Rush，670 MHz，30 分钟）：没有卡死，而之前每次 30 分钟都会卡 1-5 次；游戏中的帧率和 GPU 时间和不开时差不多。它的窄版 `metal_fd_sync_prog` 现在默认开 |
| `metal_fd_sync_prog=0` | 开 | 0（2026-12-24 起默认 1） | Metal：`metal_fd_sync_prog=0` 去掉 freedreno 在每个换了程序的绘制之前加的等待空闲（`CP_WAIT_FOR_IDLE`）（`tools/mesa/metal/fd6-syncprog.patch`，`HAKIOS_FD_SYNC_PROG`），回到 2026-12-24 以前的做法。有了这个等待，两个不同程序的绘制不会同时在 GPU 上。Yamanote Rush 的 GPU 卡死是 A650 顶点和片段两边的死锁，需要两个绘制同时在跑：不等的话 670 MHz 下每玩 30 分钟卡 1-5 次，等的话一次都没有（`metal_fd_syncdraw=1`，每次绘制之后都等，效果一样） | 2026-12-24 在手机上跑过（Yamanote Rush，670 MHz）：以 `metal_fd_sync_prog=1` 跑 30 分钟没有卡死；默认构建跑 60 分钟没有卡死（609 个两秒的重负载窗口），帧率和 GPU 时间和不开时一样；默认构建上的图形 gate：没有退步（710 项），`metal.perf.arrays`（每次绘制都换程序）29.2 -> 35.5 ms，在以前几次启动的范围内；2026-12-25，System Check 1.8（65）的 `metal.prog.overlap`（另一个程序的绘制一开始就记下它前面那个长绘制做完了多少）：等的话一次也没重叠（6 次里 0 次），`metal_fd_sync_prog=0` 时 6 次都重叠：FAIL |
| `metal_fd_lrz_z32=0` | 开 | 0（2027-01-02 起默认 1） | Metal：设为 `0` 时和以前一样，32 位深度不用 GPU 的粗略深度测试（LRZ）。默认打开，被挡住的像素在着色程序运行之前就被去掉（gallium 的 `HAKIOS_FD_LRZ_Z32`，`tools/mesa/metal/fd6-lrz-z32.patch`）。Mesa 的 OpenGL 驱动只给 16 位和 24 位深度用，Vulkan 驱动则全部都用，而 Metal 应用用的是 32 位深度。只用于单层、单级的深度纹理 | 2027-01-02 真机：Yamanote Rush 不开 15 帧，打开 19 帧，来回各测两次；System Check 通过 170 项，失败 0 项，和不开时一样 |
| `metal_vs_end_nops=N` | 关 | 1–256（关） | 每个顶点着色器的 end 前面加 N 个 nop（ir3 的 `HAKIOS_IR3_VS_END_NOPS`，我们的补丁 `tools/mesa/metal/ir3-vs-nops-noei.patch`；是 ir3 磁盘缓存键的一部分）。Mesa 的 issue 16389 引用了高通驱动的规则「用 nop 把顶点着色器补到至少 64 条指令」；Yamanote Rush 卡死的那一帧里有 13 个绘制的顶点着色器只有 32 条指令或更少。为它的 GPU 卡死做的测试开关；设 64 就能保证每个顶点着色器至少 64 条 | 2026-12-24 写好；还没在手机上跑过 |
| `metal_ir3_no_ei=1` | 关 | 1（关） | 片段着色器里不放 `(ei)`：它的 varying 存储到着色器结束才释放（ir3 的 `HAKIOS_IR3_NO_EI`，同一个补丁，是磁盘缓存键的一部分）——ir3 找不到靠前的最后一个输入时本来就走这条路，上游也说 `(ei)` 在 a6xx 上只是性能提示。为 Yamanote Rush 围绕 VPC varying 存储的顶点/片段死锁做的测试开关：如果 `(ei)` 处的释放是这个循环的一环，卡死的频率就会变。可能慢一点（varying 存储占得更久） | 2026-12-24 写好；还没在手机上跑过 |
| `metal_fd_lrzfb=N` | 关 | 0–4（关） | GMEM 渲染阶段 `GRAS_BIN_CONTROL` / `RB_BIN_CONTROL` 里的 LRZ 反馈掩码（gallium 的 `HAKIOS_FD_LRZFB`，我们的补丁 `tools/mesa/metal/fd6-tile-roads.patch`）。gallium 写 2，Turnip 用硬件分块时写 3。为 Yamanote Rush 的 GPU 卡死做的测试开关：两个驱动对 A650 设置不同的三处之一 | 2026-12-24 写好；还没在手机上跑过 |
| `metal_fd_ccu_once=1` | 关 | 1（关） | `RB_CCU_CNTL`（和它前面的等待空闲）每个 pass 只写一次，不在每个 tile 再写（gallium 的 `HAKIOS_FD_CCU_ONCE`，同一个补丁），上游 gallium 从 2025-11 起和 Turnip 都是这样。为 Yamanote Rush 的 GPU 卡死做的测试开关 | 2026-12-24 写好；还没在手机上跑过 |
| `metal_fd_mv_track=1` | 关 | 1（关） | `PC_MULTIVIEW_CNTL` 通过 `CP_REG_WRITE` 的 `UNK_EVENT_WRITE` 跟踪器来写，和 Turnip、Android 驱动一样（gallium 的 `HAKIOS_FD_MV_TRACK`，同一个补丁）。这样固件每次换程序都会发一个事件（0x3f）。为 Yamanote Rush 的 GPU 卡死做的测试开关 | 2026-12-24 写好；还没在手机上跑过 |
| `metal_ir3_stats=1` | 关 | 1（关） | 诊断用：着色器编译器交出的每个程序——新编译的，或从磁盘缓存取的——都在控制台打一行 `ir3[NAME PID]:`：阶段、名字、指令数和 nop 数、全精度和半精度寄存器以及线程宽度规则所用的 vec4 占用、分支栈、实际跑的线程宽度（64 或 128 宽）、波数、constlen（ir3 的 `HAKIOS_IR3_STATS`，我们的补丁 `tools/mesa/metal/ir3-stats-line.patch`）。以前哪些程序跑 128 宽只能从 `hkdrm_rd` 的捕获里读。编译出来的东西不变 | 2026-12-23 写好（函数在电脑上编译运行过）；还没在手机上跑过 |
| `metal_mixed_sizes=1` | 关 | 1（关） | Metal：附件大小不一样的渲染过程，像 Metal 自己那样按其中最小的那个附件来画（给了 `renderTargetWidth` × `renderTargetHeight` 且更小时按它）；每个附件照原样绑定，这个范围之外的像素不动。不开时这种渲染过程会被点名拒绝（"colour attachment 1 is 384x640 and attachment 0 is 6x10"：Metal 上 CoreAnimation 的可变模糊，`ca_metal_probe --effects` 里和 OpenGL ES 比只有 8.3 dB）。freedreno 的分块会把一个渲染过程的范围向上取整到 16 × 4 像素，所以范围不是它的整数倍、又带着更大附件的批次改在系统内存里渲染（`tools/mesa/metal/fd-mixed-sysmem.patch`，HAKIOS_FDM_MIXED_SYSMEM）；必须留在分块内存里的（读帧缓冲、多重采样）照旧，`metal_fd_trace=1` 会点出来。不重启、只给一个程序开：在它的环境里设 HAKIOS_METAL_MIXED_SIZES=1 和 HAKIOS_FDM_MIXED_SYSMEM=1 | 2026-12-12 写好；库和驱动能编译，补丁在 Metal 的补丁序列里能打上；还没在手机上跑过 |
| `appgl_wait_ms=N` | 关 | 毫秒（和 `appgl_fps` 一起） | GL App 提交画面时，等它下一块表面不在屏幕上了再交，让 App 按屏幕能接的速度跑，不用固定的上限 | 地图 App 原来卡在 60，开了约 85 帧/秒，但间隔不均匀 |
| `appgl_bundle=0` | 开 | 0（2026-12-23 起默认 1） | `appgl_bundle=0` 关掉（只剩下面说的日志）。默认情况下，用我们 OpenGL ES 的 App 通过 OpenGLES 的 bundle 按名字查 gl* 函数时（先 `CFBundleGetBundleWithIdentifier("com.apple.opengles")`，再 `CFBundleGetFunctionPointerForName`：media_kit 的视频输出、libmpv，issue #16），也能查到：这个标识符找不到 bundle 时，按 OpenGLES.framework 的路径建一个；它对某个名字答 NULL 时，到 OpenGLES 自己的映像里查（它导出的函数走我们的函数表，和 App 自己调用 gl* 一样），再查不到就问 Mesa（`OSMesaGetProcAddress`：苹果的 OpenGLES 从来没导出过的名字——我们的 OpenGL ES 是 3.2 并带这些扩展，iOS 自己的是 3.0，没有）。不开时只记日志：这两个调用对 OpenGLES 的头几次回答（控制台上的 `hakios: APP[PID]: OpenGLES's bundle ...`），只在用我们 OpenGL ES 的 App 里（`src/inject_ui.c`） | 2026-12-22，PiliPlus 2.2.1、不开时：bundle 找得到，除了 `glQueryCounterEXT`、`glBufferStorageEXT`、`glBindImageTexture` 三个名字都查得到，一点视频 App 就退出，和报告的一样；开了以后，硬解视频能播放，我们这里和报告人那里都是（12-22，另外还有 Mesa 自己的 `glGetQueryObjecti64vEXT`、`glGetQueryObjectui64vEXT`、`glMemoryBarrier`、`glDispatchCompute`、`glDebugMessageCallback`）；按 owner 的话（“修好的就应该是默认”）2026-12-23 起默认开 |
| `metal_upload=1` | 关 | 1 | Metal 的 `replaceRegion` 在库锁外面拷贝数据 | 结果正确，量不出提升（时间花在暂存内存的分配上） |
| `metal_ptr_slots=1` | 开 | 1 | Metal 翻译器接受存进局部变量的指针（变量里存字节偏移，指向哪里在翻译时记住），以及纹理数组（`array<texture2d<T>, N>` 绑成 N 个纹理，运行时选元素）。2026-12-22 起，局部变量经由函数的指针参数访问、而调用处在翻译时知道这个偏移的情况也接受：MPS 的内核把一组设备指针放进结构体，再把结构体的地址传给模块里的函数，在那里把指针读回来 | 电脑上的语料：能翻译的 3,499 → 3,501（照片的网格渲染、一个人像着色器），没有丢的；还没在手机上跑。2026-12-22，整个语料按手机的开关翻译（metal-check 第 3c 节）：8,588 → 9,063，其中 144 个是同一天"经由运行时选择的指针写入"带来的，331 个靠调用处已知的偏移（MPSNDArray、MPSImage、MPSNeuralNetwork、AvatarKit）；没有丢的，其余函数的 NIR 不变；还没在手机上跑 |
| `metal_out_once=1` | 开 | 1 | 只在部分路径上、或不止一次写输出的着色器，改成在最后统一写一次输出（`nir_lower_io_to_temporaries`），这是 ir3 要的 | 电脑上的调试版 ir3：照片的网格渲染能编译了（之前让寄存器分配崩溃）；3,501 个里改到 11 个，全部能编译；还没在手机上跑 |
| `metal_split_locals=1` | 开 | 2026-12-21 起默认开（`=0` 关） | Metal 翻译器把着色器里的局部数组（`alloca`）——只通过它自己的元素指针、按 32 位数读写的那种——各自做成一个独立的数组（`uint[]`；16 字节向量的数组做成 `uint4[]`，没人写的分量随后去掉），不再是所有局部变量共用的那一块 scratch 里的字节。这样 ir3 会把这种数组放在寄存器里（256 字节以内）或当作常量数据，而那块 scratch 是私有内存，每个像素都要经缓存做 `ldp`/`stp`。Unity 的着色器把每个可索引的临时变量都写成这种数组：Yamanote Rush 驾驶室液晶屏的片段着色器有 19 个（3,648 字节 scratch，每个像素 249 次存、284 次读），画到它的那些帧，4x MSAA 场景 pass 多花约 75 ms（779x1688 时约 42 → 约 120 ms）。地址被别的方式用到的局部数组（phi 或 select、传给函数调用、8/16/64 位访问、原子操作）照旧留在 scratch 里。算进翻译缓存的键 | 电脑上（2026-12-21）：Yamanote Rush 导出的 67 个模块过 ir3，只有液晶屏那个变了：指令 5,044 → 2,670，私有内存访问 533 → 0，全精度寄存器 16 → 32；其余 66 个逐字节相同。语料：321 个翻译里变了 1 个（少一条指令），没有丢的，翻译缓存往返无误。`tools/air/local_arrays.ll`（每条路径都走到）开和不开都和处理器上的 LLVM 结果一致；kernelref 套件结论不变。手机上（2026-12-21，Yamanote Rush）：4x MSAA 场景 pass 从 107.8 降到 43.2 ms，而且画上了驾驶室（152 个绘制，原来 108 个），每秒约 8 帧 → 约 16 帧 |
| `metal_fp_contract=1` | 关 | 1（关） | Metal：Metal 以快速模式编译的浮点加、减、乘、除（带 `nnan ninf nsz`——Yamanote Rush 67 个模块的 6,850 个这类运算里有 6,835 个，都不带 `contract` 或 `reassoc`）在 NIR 里不再标为 `exact`，于是 NIR 可以把乘法并进后面的加法（ir3 的 `mad`）并重新结合。两次舍入变一次：最后一位会不同，所以默认关。NIR 对这两件事只有一个开关，所以合并必然带着重新结合。算进翻译缓存的键 | 电脑上（2026-12-22，ir3 a650，手机上的其他翻译器开关都开着）：YR/Toon 的片段着色器 8,487 → 8,184 条指令（非 nop 的 6,807 → 6,579），67 个模块共 -3.4 %；关着时 67 个逐字节相同。语料：456 个里 321 个能翻译并过 ir3，开不开都一样，翻译缓存往返无误；cpuref：GL 渲染器的同样 255 个着色器和处理器上的 LLVM 结果一致、画出的像素相同；kernelref 套件结论不变。还没在手机上跑 |
| `metal_wait_qos=1` | 关 | 1（关） | Metal 的命令缓冲在用户交互级的队列上完成（上游 common 529d602e 的思路）。完成队列原来没有自己的级别：通常沿用运行队列的，但缓冲在较低级别提交、或 metal_run_thread=0 时就不是，这时一个完成——等它的应用的下一个画面——可能排在更忙的线程后面 | 2026-12-06 写好，能编译；还没跑过（用 metal_stats 的完成延迟做 A/B） |
| `metal_usage_relax=1` | 关 | 1（关） | 纹理的 usage 当作提示，和苹果 GPU 上一样（上游 common 6ed22de7，以及 22e6af71 的思路）：MTLTextureUsage 公开位以外的位当作提示，不再拒绝这个纹理；ShaderAtomic 算作写；没带 ShaderRead 创建的颜色纹理，在 GPU 允许时照样做成可采样的，采样它的绘制会被执行而不是拒绝 | 2026-12-06 写好，能编译；还没跑过 |
| `metal_fc_locations=1` | 关 | 1（关） | 着色器用函数常量算出来的纹理、缓冲区或采样器编号，Metal 翻译器会把它算出来（上游 common 80dfcc2e 的思路）：用管线给的常量跑一遍模块的静态初始化；谓词算出来为假的参数直接不算资源。VideoToolbox 的转换内核所有纹理都是这样编号的。关着时，这种着色器会被点名拒绝；2026-12-06 以前是悄悄绑到编号 0 | 电脑上的语料：能翻译的 3,628 → 3,631（3 个 VideoToolbox 转换内核），没有丢的；给一组转换用的常量时，VTMTSComputeFunction1x1 的纹理都落在各自的编号上；常量全为 0 时，电脑上的 debug ir3 拒绝 VTMTSComputeFunction1x1（ir3 自己的 pass 里 NIR 校验没过）；还没在手机上跑 |
| `metal_nocopy=1` | 开 | 2026-12-10 起默认开（`=0` 关） | 应用自己分配的内存上的 Metal 缓冲区（`newBufferWithBytesNoCopy`），以及铺在这种缓冲区上或应用自己内存页上的纹理（`newTextureWithBytesNoCopy`），不再拒绝而是照常提供：驱动另留一份 GPU 副本，每个用到它的命令缓冲执行前从应用的内存填进去，可能写它的命令缓冲（渲染目标、blit 的目标、着色器可能写入的缓冲区）完成后再拷回去。Core Image 页对齐的 `render:toBitmap:` 目标就是这样画出来的（之前一直没被写）。2026-12-10 起还包括：GPU 只经参数缓冲区（argument buffer）用到的缓冲区（用 `useResource:` 声明的，用法含 Write 时也拷回；或编码进某个 draw / dispatch 绑定的参数缓冲区的，只填入），以及同一个命令缓冲里同时用到的缓冲区和铺在它上面的纹理：两份 GPU 副本在各个 draw / dispatch 之间保持一致（纹理写的内容在后面用到缓冲区之前拷进缓冲区的副本，反过来也一样），所以彼此能看到对方写的内容。地址和长度必须是整页，这是 Metal 的要求；代价是每个命令缓冲用到的数据要多拷两次，命令缓冲每次从纹理换到它的缓冲区（或反过来）再多拷一次。关着时：和以前一样拒绝 | 2026-12-09 写好；手机上（System Check 1.5 build 32）pix.nocopy.rw、.managed、.deallocator、.misaligned 通过，.texture 和 .argbuffer 没过；它们的修复（2026-12-10）能编译，还没在手机上跑过 |
| `metal_work_lazy=1` | 关 | 1 或 2（关） | Metal 驱动给每次绘制做的记录（约 2.4 KB，大部分是八张各 32 项的绑定表）在放回池子时清零，每张表只清到这次绘制用到的项，不再每次绘制都把整条记录清零。2：同样这样做，再加一个检查：每条从池子取回的记录都和一条全零的比较，第一个不同的字节写进日志，然后照不开时那样整条清零。metal_stats=1 会说每次绘制清了多少字节 | 2026-12-09 写好，能编译；还没在手机上跑过 |
| `metal_ubo_align=16` | 16 | 2026-12-10 起默认 16（也可 32；`=0` 关：64） | 手机上开着它 pix.draw.ubo_offsets 逐字节通过。绑定在 16（或 32）字节整数倍偏移上的 Metal 常量缓冲区直接交给 GPU 读，不再先拷一份。不开时 freedreno 只接受 64 的倍数，其他偏移每次绘制都要拷（metal_stats=1 会数这些拷贝）。Mesa 自己的代码对这个地址只检查 16（64 是常量装载的单位）；GPU 读这样的地址对不对，要用 System Check 的 `pix.draw.ubo_offsets` 测试来查。这个测试通过之前，只在这个测试和 A/B 对比里用 | 2026-12-09 写好，能编译；还没在手机上跑过 |
| `metal_ubo_range=1` | 开 | 2026-12-10 起默认开（`=0` 关） | 要拷贝的常量缓冲区（见 `metal_ubo_align`）只拷到着色器读到的地方（着色器的读取能说明读到哪里时），不再拷它声明的大小或缓冲区剩下的全部。metal_stats=1 会说省下了多少字节 | 2026-12-09 写好，能编译；还没在手机上跑过 |
| `metal_bind_filter=1` | 关 | 1（关） | Metal：一次绘制的常量缓冲区、着色器缓冲区和顶点缓冲区，如果和 GPU 状态里已有的完全一样（同一个缓冲区、同样的偏移和大小），就不再重新绑定，freedreno 也就不会把这部分状态标成已改、再发一遍。偏移变了一定重新绑定；要拷贝的常量缓冲区每次都重新拷。纹理和采样器本来就只在变化时才绑定。metal_stats=1 会说跳过了多少次绑定 | 2026-12-09 写好，能编译；还没在手机上跑过 |
| `metal_simd32=1` | 开 | 2026-12-10 起默认开（`=0` 关） | Metal 计算内核用上苹果 GPU 那种 32 线程的 SIMD 组，语义完全一样。Adreno 650 以 64 或 128 个线程为一个波次运行内核，没有 32 线程的模式；开了以后，波次里每 32 个相邻线程算一个 SIMD 组，所有 SIMD 组函数（shuffle、broadcast、求和等归约、前缀和、ballot 和投票、`simd_is_first`）都只在这 32 个线程里进行：`[[threads_per_simdgroup]]` 读到 32，每条计算管线的 `threadExecutionWidth` 也是 32，而且是真的。给那些把苹果的 32 写死在代码里的内核用（Core Image、ACTFramework 的 `icp_pass` 内核：先在 32 条通道里求和，再由第一条通道存下来——如果整个波次算一个组，第 32 条以后的通道的和就丢了）。关着时，内核的 SIMD 组就是整个波次（读到 64 或 128）。顶点和片段着色器不变（GPU 不给它们通道编号）；quad 函数开关都一样。每个 SIMD 组函数多几条指令（fill 和 rotate 两种 shuffle 反而少了） | 电脑上（metal-check 运行 48362661317）：iOS 16.5 语料的 8,583 个函数照样全部能翻译，一个没丢；85 个函数的 NIR 有变化（6,356 个内核全都报宽度 32），debug ir3 每个都能编译。在 debug ir3 里，一次归约或前缀和多约 75 条指令，投票、ballot 或 `simd_is_first` 多 35–60 条，broadcast 多 30–60 条，其他 shuffle 多 0–9 条；fill 和 rotate 两种 shuffle 反而少 15–61 条（FRC 的 `correlation9x9SIMD` 从 10,053 条降到 1,296 条）。这个开关的模型在 llvmpipe 上以 4 线程为一组通过了检查（`tools/air/simd32.ll`，以及 `simd32_act.ll` 里 ACT 的写法：不开时丢一半的值，开了一个不丢）；还没在手机上跑过 |
| `metal_blend_probe=1` | 关 | 1（关） | 诊断用。`sourceAlphaBlendFactor` 或 `destinationAlphaBlendFactor` 为 `MTLBlendFactorSourceAlphaSaturated` 的 Metal 管线不再被拒绝，而是照 Mesa 传下去的样子，alpha 通道直接用 GPU 自己的“源 alpha 饱和”因子，每条这样的管线都在控制台上点名。Metal、GL 和 Vulkan 都规定这个 alpha 因子是 1；Adreno 的混合器在这里实际给出什么，还没读过。System Check 的 `pix.draw.blend.saturate_probe` 测试读的就是这个（源 alpha 0.75 画在目标 alpha 0.5 上：0.75 是 Metal 的答案，0.375 则说明 alpha 也按 min(As, 1 − Ad) 算了）。只在这个测试里用 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_blend_satalpha=1` | 开 | 2026-12-10 起默认开（`=0` 关） | 作为 alpha 因子的 `MTLBlendFactorSourceAlphaSaturated` 按 One 处理，这正是 Metal 自己的定义（苹果文档：F(a) = 1），不管 GPU 的饱和因子怎么做。这样的管线原来会被拒绝（System Check 的 `pix.draw.blend.saturate`）。和 `metal_blend_probe=1` 同时开时以这个为准 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_honest_caps=1` | 开 | 2026-12-10 起默认开（`=0` 关） | Metal 设备的回答只说这个驱动真做得到的：不论 `metal_profile` 是多少，GPU 家族不超过 Apple2，功能集不超过 iOS GPU family 2；曲面细分、imageblock、光栅顺序组、函数指针、动态库、光线追踪、重心坐标、BC 纹理、计数器、稀疏纹理一律回答 NO；视口只有一个。`currentAllocatedSize` 是应用的缓冲区和纹理现在占的内存（纹理按尺寸和格式估算），不再是 0，纹理的 `allocatedSize` 就是这个估算值；`recommendedMaxWorkingSetSize` 是 GPU 的地址空间，3.5 GB，所有应用共用，不再是 512 MB 的占位数；堆按它的资源现在占的内存计数（以前资源释放了也不还），放不下的资源不给（和 Metal 一样返回 nil），每个资源都能说出自己的堆。在默认 profile 下，苹果自己对这些功能的回答本来就应该是 NO；System Check 的 `metal.caps` 会把开和不开时的每个回答都列出来 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_strict=1` | 关 | 1（关） | Metal：驱动拒绝的绘制、计算派发或 blit 会让整个命令缓冲失败，而不是被跳过（2026-11-16 起）。2026-12-10 起还有：调用驱动没有的功能（曲面细分、间接命令缓冲、tile 着色、函数表、mesh 阶段、多于一个视口或裁剪矩形、不为 1 的线宽、顶点放大、计数器采样）时，命令缓冲在这个位置失败，错误里写明功能和调用；链接函数的管线、片段着色器用了光栅顺序组的管线会被拒绝。不开时这些调用都会被计数（metal_stats=1 的 `refused:` 一行，编译库自己的拒绝也算在里面），并在控制台上点名一次，调用照旧降级处理 | 2026-12-10 的部分写好，能编译；还没在手机上跑过 |
| `metal_nodefer=1` | 关 | 1（关） | 只为回答一个问题的探测：Metal 被压着不发的提交会不会让 GPU 空等？在 Metal 进程里，freedreno 每次提交都马上交给内核（HAKIOS_FD_NODEFER，`tools/mesa/fd-nodefer.patch`，和 OpenGL ES 的 `gl_nodefer=1` 一样），不再把小的提交（30 个缓冲区以内）压着等和下一个合并——对 Metal 来说就是一直压到完成队列下次等某个命令缓冲的时候，也就是上一个缓冲的等待返回之后。开一次、不开一次各启动一回（内核的 GPU 计数、迟到的帧、每帧提交数）就能回答。每帧进内核的调用会变多：是测量用的，不是设置 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_submit_now=1` | 关 | 1（关） | Metal：命令缓冲运行时（提交时）它的工作就交给内核：刷新之后驱动马上不等待地问一下它的围栏（`rwa_fence_peek`），这会让 freedreno 把压着的提交合成一次调用发出去。不开时要等完成队列去等这个缓冲时才发。顺序、围栏和等待都和以前一样。metal_stats=1 的 `submit/wait` 一行会数刷新和发送 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_gpu_times=0` | 开 | 0（2026-12-23 起默认 1） | `metal_gpu_times=0` 用主机这边的时间，和 2026-12-23 以前一样。默认情况下命令缓冲的 `GPUStartTime` / `GPUEndTime` 用 GPU 自己的时钟。内核本来就在 GPU 上记下每次提交的开始和结束（它的 19.2 MHz 常开计数器；结束是在流水线空闲之后）；开了以后每个命令缓冲的工作在提交时就交给内核（同 `metal_submit_now=1`），这样一次提交就是一个命令缓冲，等完之后驱动向内核要这次提交的两个时间（HakiosGPU 的 `kHakiosFenceTimes`，`rwa_fence_wait_times`）。GPU 的计数器和 mach 时间是同一个晶振，所以两者的差值从各个缓冲（看到它完成的时刻）里学出来，GPU 计数器重新开始时再学一次。不开时用的是主机这边的时间：从刷新（或者队列里前一个缓冲）到看到它完成——两个缓冲一起完成时，时间全算在一个头上（System Check 的 `metal.gputime`）。和 `metal_wait_batch=1` 一起时不生效（批量等待仍用主机时间）；自己没有 GPU 工作的缓冲也仍用主机时间。GPU 的开始时间不早于 `kernelEndTime`，结束时间不晚于看到缓冲完成的时刻（苹果规定的先后顺序；去掉差值的误差，2026-12-23 起） | 图形关卡 1222-225802（开着它）：`metal.gputime` 通过，`metal.stress` 最长 GPU 时间 70 -> 35 ms，Scene `gpu_span` p95 16.4 -> 14.5 ms（平均值 10.3 -> 12 ms：现在是 GPU 自己的时间跨度，不再是主机的）；按 owner 的话（“修好的就应该是默认”）2026-12-23 起默认开 |
| `metal_wait_batch=1` | 关 | 1（关） | Metal：完成队列只等一次——等到目前已刷新的最新一个命令缓冲——然后按提交顺序把它前面的缓冲都完成，每个用的仍是它自己围栏的结果（GPU 只有一个环、按顺序执行，所以那时它们都已做完；这个检查只读内存，不进内核）。进内核的等待和队列之间的跳转都变少。代价：一个缓冲的完成（completed 回调、`waitUntilCompleted`、状态、GPUEndTime）最多会晚它后面那些缓冲的 GPU 时间才告知；开着 `metal_present_after_gpu=1` 时，要上屏的缓冲会结束一批。metal_stats=1 会数成批完成的缓冲 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_drawable_peek=1` | 关 | 1（关） | 诊断用。GPU 做完一个画进或拷进 IOSurface（drawable）的命令缓冲后，驱动把这块表面读回来，记下它里面是什么——网格上的 64 个点里有几个不是黑的、几个完全透明，以及中心点——每个进程最多每 2 秒一行 `peek:`（前 4 行立刻打印）。它能分清：屏幕上看着不对的画面，是表面里就已经错了（驱动画错了），还是表面里是对的（窗口服务器或显示把它显示错了，或读得太早）。它在完成队列上读表面内存，会花时间。 | |
| `metal_draw_trace=N` | 关 | N 秒（1–86400），或 `file`（关） | 诊断用：把一帧的全部绘制以 `draw trace:` 行打到控制台。为 Yamanote Rush 而写，它的 UI 提示哪里都没画出来：Unity 的 UI 遮罩用模板（stencil），而 `metal_stats=1` 的 pass 形状不说 pass 里面的绘制。Metal 进程第一个命令缓冲之后大约 N 秒，下一帧——从一次 `-presentDrawable:` 到下一次；进程不 present 时是接下来的 8 个命令缓冲——按编码顺序打印。每个渲染 pass：它的附件（MTLPixelFormat 编号、采样数、尺寸、load/store 动作、清除值、resolve 及其方式），结束时它的绘制数和最终的深度/模板 store 动作。每个绘制一行：它的管线（每个阶段的函数名，加上 `metal_dump_air=1` 写进 `air-NAME-HASH.bc` 文件名的那个哈希——Unity 把每个函数都叫 `xlatMtlMain`）、图元类型、顶点/索引/实例数、剔除模式和正面绕向、深度/模板状态（深度比较和写入；正反面的模板比较、失败/深度失败/通过三种操作、读写掩码）以及当时的参考值、每个颜色附件的混合因子、混合操作和写掩码、裁剪矩形和视口、片段阶段的纹理（格式、尺寸、采样数）和采样器。计算 dispatch（内核、网格）和 blit（种类）也打印。纹理记作 `#` 加 6 位十六进制，可以从渲染目标一路跟到它被采样的地方；帧开头的两行 `legend:` 说明各个数字的含义。这一帧另存一份到应用临时目录（容器里的 `tmp/`）的 `drawtrace-PID-K.txt`，以防控制台丢行。第二种触发方式：在同一个目录里建一个叫 `hk-draw-trace` 的文件，就记录下一帧（每秒最多查一次；驱动会把它删掉，再建一次就再记一次）。`metal_draw_trace=file`：只用这种触发。所有 Metal 进程都会记录，除非给了 `metal_draw_trace_procs=NAME[,NAME...]`：这时只记录名字里含有其中某个 NAME 的进程（和 `hkdrm_rd=` 一样；名字就是驱动的 `aliothmetal[NAME PID]` 行里的那个）。每帧最多 4000 行。被记录的那一帧很慢（每行都写控制台）；关着时每个绘制只多一次判断 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_skip_draws=前缀[,前缀...]` | 关 | 渲染管线标签的前缀，最多 8 个；空格写成 `_`（关） | 试验用：标签以其中之一开头的渲染管线，它的每次绘制都跳过，任何渲染通道里都一样（带着本通道清屏的那次绘制照画）；每个前缀第一次跳过时记一行。为 Yamanote Rush 的 GPU 卡死而写：卡死总出现在第一次用 `YR/CabGlass`（驾驶室的车窗玻璃）画东西的那个命令缓冲里：`metal_skip_draws=YR/CabGlass` 能看出是不是这次绘制让 GPU 卡死 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_present_after_gpu=1` | 关 | 1（关） | 试验用。Metal：命令缓冲的 scheduled 回调（呈现就是其中之一）等 GPU 做完它才发出，而不是一提交就发出。GPU 只有一个环，它保证一帧排在窗口服务器读取它之前，但不保证排在显示自己读取直接作为图层交给它的表面之前（应用的全屏 `CAMetalLayer`）；如果画面在画完之前就被显示出来（撕裂、只画了一半），这个开关应该能消除，代价是呈现变晚。 | |
| `metal_few_hops=1` | 关 | 1（关） | Metal：队列之间少跳几次：运行队列正在跑缓冲时，提交不再往它上面放块；App 指定了完成队列时，同一个命令缓冲的两个以上回调作为一个块按原顺序放过去 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_state_stream=1` | 关 | 1（关） | Metal：和 OpenGL ES 的 `gl_state_stream=1` 一样——freedreno 从提交自己的缓冲区里切出每次绘制的状态组，每组不再加引用、放引用，刚加过的缓冲区不再查表（`tools/mesa/fd-state-stream.patch`，HAKIOS_FD_STATE_STREAM）；Flutter 的 Runner 约 4% 花在这些记账上。metal_stats=1 的 `per draw` 一行会数状态环、省掉的查表和流式缓冲区 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_keep_desc=1` | 关 | 1（关） | Metal：着色器（device）缓冲区或图像原样再绑一次（同一个资源、同样的偏移和大小）时，freedreno 保留它的描述符，下次绘制不再重做一个 4 KB 的描述符集再整份拷贝（`tools/mesa/metal/fd6-keep-desc.patch`，HAKIOS_FD_KEEP_DESC）。Flutter 不绑着色器缓冲区（计数是 0），这是给绑的 App 用的。metal_stats=1 会数做了多少描述符集、保留了多少槽 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_isam_ssbo=1` | 关 | 1（关） | Metal：从 `device const` 缓冲区一次读一两个 16 位或 32 位数时，可以经过 GPU 的纹理缓存（ir3 的 `isam`），不再绕过它（`ldib`）。给那些在大表里跳着读的着色器用。只在满足这些条件的顶点、片段或计算函数里生效：每个 device 缓冲区都是单独的参数而且只读，没有原子操作、`volatile` 访问或 framebuffer fetch，也没有在自己写图像的同时用 device 或纹理屏障。这样的函数 ir3 两种都编译一遍；如果 `isam` 要用私有内存、同时能跑的线程变少，或者平均每条 `ldib` 要换成两条以上的读取，就留下不带 `isam` 的那个（`tools/mesa/metal/ir3-without-isam.patch`）。其他函数、所有 8 位读取和更宽的读取照旧编译。某次绘制或派发要这样读，而同一批次里前面的着色器可能写过缓冲区或图像时，freedreno 先把缓存刷回、作废并等待（`tools/mesa/metal/fd6-write-before-isam.patch`，HAKIOS_METAL_ISAM_SSBO）。不拷贝缓冲区，也不占纹理槽。开和关各用各的翻译缓存。每个进程把头 16 个候选函数打到控制台：`函数名: metal_isam_ssbo=1: N loads may go through the texture cache, device buffers 0x掩码`；加上 `metal_ir3_stats=1`，ir3 真的留下 `isam` 的程序，那一行末尾是 `buffers by isam` | 2027-01-02 写好；电脑上：`tools/air/isam_read.sh` 和 `tools/air/ci/isam-host.py`；还没在手机上跑过 |
| `metal_draw_lean=1` | 关 | 1（关） | Metal：一次绘制只重做和上一次可能不同的部分：同一个管线、同样的附件就跳过附件检查；一个阶段绑的还是同样的对象就跳过绑定检查（缓冲区的偏移每次照样检查）；裁剪框变了才设；一个渲染过程的图像像纹理一样留着不解绑；参数缓冲区的成员只查一次（拒绝时才拼出名字）；库的指针直接从驱动自己的对象里读，不再每个发一条消息。拒绝的情况和说法都不变。metal_stats=1 的 `per draw` 一行会数省掉了什么 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `metal_vs_out32=1` | 开 | 2026-12-10 起默认开（`=0` 关） | Metal：顶点函数的 16 位输出（`half`、`short`、`ushort` 的 varying）按 32 位存。Adreno 650 只能从整寄存器连出顶点输出；编译器把半精度 varying 留在半寄存器里，片段阶段读到的是别的寄存器的内容。Impeller（Flutter 3.41）里有两处：图层上每个 `ColorFilter.mode` 的颜色（porter_duff_blend：LocalSend 接收页的标志成了图片本身的颜色，还夹着别的颜色的色块）和阴影的衰减（shadow_vertices）；iOS 16.5 系统库和应用语料里 630 个顶点函数有 157 个这样（CoreAnimation 的 `*_lph`、SceneKit、SpriteKit、PencilKit、Keynote） | 电脑上：顶点阶段的这个输出从 `hr0.x` 换到整寄存器；还没在手机上跑过 |
| `metal_quad_helpers=1` | 开 | 2026-12-10 起默认开（`=0` 关） | Metal：用隐式细节层级采样、或用 `dfdx`/`dfdy` 的片段函数拿到 GPU 的辅助调用（SP_FS_CTRL_REG0 的 PIXLODENABLE/LODPIXMASK）。驱动只在 NIR 的着色器信息这样说时才要，而 Metal 这条路上没人填这一项：图元只盖住 2x2 像素块一部分的地方，细节层级来自根本没跑的通道——旋转的带 mipmap 的图片沿四边和对角线出现淡线，那些像素取的是 1x1 那一级 | 电脑上：标志传到了 ir3（last-helper 有值）；还没在手机上跑过 |
| `gpu_wrap_ms=N` | 100 | 毫秒；2026-12-12 起默认开（主人定的）：100；`=0` 关（回到 gpu_push_ms 的 4 ms，和以前一样） | 包着程序自己内存的表面（`gpu_wrap=1` 起是 GPU 缓冲区：解码好的图片、App 的快照），GPU 提交用到它时，内核最多每 N ms 才把它刷出处理器缓存一次，不再每 4 ms（`gpu_push_ms`）一次；seed 变了的照样马上刷，和以前一样。这种表面要是它的主人重画了却没换 seed，最多晚 N ms 才显示出来 | 8 次 census 开机（2026-12-10/11）：主屏幕、控制中心、App 切换器里的缓存刷新少了约 90 %（控制中心 940 → 90 MB/s），backboardd 在内核里的占比少 3–6 个百分点，帧数不变 |
| `gpu_fixes=MASK` | 关 | 0–0x1ff（默认 0：和以前一样） | 上游对 GPU 驱动的审查修复，每项一位。0x1：一次提交里重复出现的缓冲区只刷一次缓存。0x2：客户端关闭时只等它自己的最后一次提交。0x4：超过 2^20 个字的命令缓冲区拒收。0x8：已关闭的客户端不再创建任何东西。0x10：SMMU TLB 可能还缓存着的页留给 GPU；GPU 交回以后不再碰它的寄存器。0x20：GPU 可能还在写的缓冲区保留它自己的内存和它的 surface。0x40：拒绝请求的日志每次开机只记 64 条。0x80：adreno 的边界检查（大小为 0 的地址、zap 文件的打印、GMU 队列、运行结束时把 SMMU 流设成 fault）。0x100：kHakiosShow 只给 root。来自上游 d502c6c7、0afd3499、51fc677c、fc83e188、4b013877、7a9ecefe、840bad88、16254b65、b12ed454 | 还没跑（12-06：能编译） |
| `gpu_ring_switch=1` | 关 | 1 | GPU 的命令环自己在各个 App 的页表之间切换（CP_SMMU_TABLE_UPDATE），处理器不用再等 GPU 做完一个 App 的工作才送下一个 App 的 | 还没在手机上跑过，不要用（第一次开机要有人在手机旁边） |
| `gpu_hang_forgive=0` | 开 | 0（2026-12-24 起默认 1） | GPU 卡死并被救回来以后（`gpu_recover`，默认开），让卡死它的那个 App 继续跑：只有丢掉的那几次提交算失败，和 Linux 的 msm 驱动一样。同一个 App 一分钟内最多被原谅一次：被原谅后一分钟内又把 GPU 卡死，就照旧拒绝它，免得它一个就用完一分钟三次的救回次数（用完后 GPU 对所有 App 都不再救）。设成 0 就和以前一样，第一次卡死就拒绝这个 App：它之后的每次提交都失败，画面一直冻住，直到重开它。为 Yamanote Rush 而写：它的卡死出现在游戏中随机的某几分钟。`kern.hakios.gpu_hangs` 照样记下每一次卡死（System Check 的 `gpu.hangs` 会因此失败） | 2026-12-23 写好；2026-12-24 手机上（Yamanote Rush，`gpu_hang_forgive=1`，30 分钟，卡死后不关游戏）：卡死一次，GPU 28 毫秒后救回，同一个游戏进程一直画到测试结束——卡死后 207 个 2 秒的游戏窗口，中位数每秒 28.6 帧，每帧 GPU 约 60 毫秒（被拒绝时是每秒约 110 个空帧、约 0.2 毫秒），截图里是它的菜单，然后是新的一局。还没碰到过：一分钟内第二次被拒绝；同一天默认开的版本（Yamanote Rush，不加任何参数，30 分钟，卡死后不关游戏）：卡死三次，每次 26–27 毫秒救回，每次之后都是同一个游戏进程接着画（之后分别有 47、126、68 个 2 秒的游戏窗口，中位数每秒 29.0、29.5、30.0 帧，没有一次提交被拒绝）；这个版本的图形 gate：没有退步 |
| `gpu_hang_s=N` | 2 | 2 | GPU 原地不动（栅栏值、环形缓冲区的读指针、它在第一级命令缓冲区里的位置都没变）多少秒之后，内核才判它卡死并救回来；1–120。不管 N 是多少，GPU 一旦停住满一秒，内核每秒记一行：状态、它在第二级命令缓冲区里的位置，以及着色器处理器从上一行以来做了什么（忙的周期、ALU 在算的周期、等 VPC 的周期、等 RB 的周期——用它的 20–23 号计数器）。为 Yamanote Rush 的卡死做的诊断：ALU 周期还在涨，说明着色器还在跑（一次要几秒的绘制）；不涨，说明是死锁。第二行给出 12–19 号计数器（`gpu_hang_sp=`） | 2026-12-23 写好；2026-12-23 手机上（Yamanote Rush，`gpu_hang_s=30`）：停住的 30 秒里着色器处理器每个周期都忙，ALU 在算 0、等 VPC 0、等 RB 0——是死锁，不是跑得久的着色器 |
| `gpu_switch_wait=0` | 开 | 0（2026-12-23 起默认 1） | 一个 App 的 GPU 工作还在跑、另一个 App 的工作来了时（内核要切换 GPU 的页表，得先等 GPU 做完手上的），只要 GPU 还在往前走，切换就一直等；只有挂起监视会判它卡死时（`gpu_hang_s=`）或等满 30 秒才放弃。设成 0 就和以前一样等 500 毫秒就放弃，那次提交根本不交给 GPU：它的内容没画出来，App 等它也等到超时。不管哪种方式，没交给 GPU 的提交都计入 `kern.hakios.gpu_dropped`（System Check 会读） | 2026-12-23 在手机上跑完 System Check 15 分钟的 `metal.stress` 之后写的：第 274 秒、它排着约 500 毫秒的工作时，渲染服务器的一次提交就这样被丢掉，四个压力测试命令缓冲失败（“两秒内没做完”），GPU 并没有卡死；2026-12-24 新的方式跑完同样的 900 秒压力测试：等了两次（每次约 0.5 秒），一个提交都没丢，`metal.stress` 通过（4303 个命令缓冲，没有失败） |
| `gpu_umem=0` | 开 | 0 / 1 / K（2026-12-25 起默认 1） | 程序 1 MB 及以上的 GPU 缓冲区（`gpu_umem=K`，K > 1：K KB 及以上）放在程序自己的地址空间里，不放在内核的：用它的进程的可换页内存，缓冲区在的时候一直锁在内存里（wired），写合并（write-combined），锁住时把它刷出处理器缓存一次。不管多大的缓冲区，内核里放不下时也先在这里试一次，再拒绝。`gpu_umem=0` 时每个缓冲区又都占内核「大块数据缓冲区」地址范围的一段，和 2026-12-25 以前一样（1.8–2.1 GB，和 IOSurface、内核自己的数据共用），开过几个 Metal 应用以后，这个范围可能找不到够大的空位：kit 1.13 的测试里（2026-12-25），System Check、Flutter Check 和 LocalSend 都还开着，地图的 48 MB 缓冲区和它的 4x 深度纹理被拒绝（1825 MB 用了 1728 MB，最大的空位 21 MB），地图没画出地图。内核从不读写这种缓冲区；`gpu_cached=1` 时自动关掉。`HakiosGPU: buffers:` 那行会说有多少个是这样建的。同一天起，一个程序的 GPU 地址空间覆盖 GPU 全部 3.5 GB 地址（原来 2 GB：开了这个以后，那成了下一个上限） | 2026-12-25，w25-umem 5e4d324f（默认开）：再跑 kit 1.13 的测试（System Check Metal 132/0/4、GPU 84/84、Pixels 444/0，Flutter Check 8/8，LocalSend，然后在它们都开着时开地图）：地图的标准和卫星视图都画对了，没有拒绝，35 个缓冲区建在应用自己的内存里，内核的范围用了 599 MB（最大的空位 1319 MB）；System Check build 68 的 `metal.mem.room`（一个应用里 32 个 48 MB 缓冲区加地图的深度纹理）：PASS，`gpu_umem=0` 时在第 26 个缓冲区 FAIL（范围用了 1897 MB，最大的空位 34 MB）；图形回归检查：通过数都一样，`metal.stress` 每秒 4.7 -> 4.2 个命令缓冲区（-11 %），但不是这个开关造成的：同一构建加 `gpu_umem=0` 也是 4.2–4.3（30.8–30.9 s 里 130、133、133 个），两种各开机 2 次。更早用 484c72da（当时默认关）：同样的地图测试不开它时 2133 MB 用了 1918–1935 MB（最大的空位 98 MB）；开着它在 670 MHz 玩 Yamanote Rush 30 分钟：没有 GPU hang，GPU 的工作速度和不开一样（中位每秒 82 个命令缓冲区）；所有跑测都没有应用因为内存被杀 |
| `gpu_llc=N` | 关 | 1、2 或 3（关） | 让 GPU 用上 SM8250 的系统缓存（内存前面的 3 MB）：程序自己的 GPU 缓冲最多 N MB，页表查询 1 MB；设为 1 就和厂商驱动一样（`bsd/dev/hakios.gpu_llc.h`，`llcc-kona.c` 的 12 号和 11 号切片）。不开时 GPU 读的东西都不会留在里面，因为启动器没给任何切片留位置。surface、屏幕和命令环不变。GPU 启动前设好，交还时恢复原样；日志里有一行 `adreno: gpu_llc: ... MB of the system cache`，或者说明为什么没开 | 2027-01-02 写好，还没在真机上跑过；同一台手机的 iOS 27 上，每帧 GPU 时间少 4–11 % |
| `gpu_big=N` | 关 | 1 或 2（关） | 1：程序给 GPU 建的缓冲里，只要有 2 MB 在内存里是连着的，GPU 页表就用一个大页，而不是 512 个 4 KB 小页。2：2 MB 以上的缓冲还会先申请一整块连续内存（放在内核的大块数据区，前提是那里还留有 512 MB 的空洞）。几何多的游戏一帧要读几万个页，每个都要去内存里的页表查。日志里 `HakiosGPU: gpu_big=` 这行在第 1、2、4、8……个缓冲时出现，说明有多少变成了大页 | 2027-01-02 写好，还没在真机上跑过 |
| `gpu_llc_walks=1` | 关 | 1，配合 `gpu_llc=N`（关） | 测试用：只有 GPU 页表的查询用系统缓存，缓冲都不用 | 2027-01-02 写好，还没在真机上跑过 |
| `gpu_hang_sp=N[,N...]` | 见取值 | 4,9,10,12,20,22,24,26 | `gpu_hang_s` 第二行里着色器处理器 12–19 号计数器各数什么（a6xx 的 `a6xx_sp_perfcounter_select` 编号，0–127，最多 8 个，按顺序）：默认是等纹理单元的周期、wave 上下文周期、片元阶段和顶点阶段的 wave 周期，以及 wave 在等待、空闲、长同步、汇合上的周期——看卡死时 wave 在等什么 | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_perf_s=N` | 关 | 1–60（关） | 着色器处理器的性能剖析：GPU 有活时每 N 秒在内核日志里写一行 `adreno: gpu perf:`，给出这段时间、核心频率，以及挂起监视读的 12 个 SP 计数器自上一行以来的增量——忙的周期、ALU 在算、等 VPC、等 RB，加上 `gpu_hang_sp=` 的 8 个（默认是等纹理单元、wave 上下文周期、片元/顶点阶段 wave 周期、wave 在等待/空闲/长同步/汇合）。看 GPU 跑满的应用里着色器的周期花在哪 | 2026-12-23 写好；2026-12-23 首次在手机上跑（Yamanote Rush） |
| `gpu_hwcg=1` | 关 | 0 / 1（关） | 按 Linux 给 A650 的设置打开 3D 核心的硬件时钟门控（a6xx_set_hwcg 和 a650_hwcg 表：先停着色器处理器的时钟，写 49 个寄存器，再恢复时钟，最后 RBBM_CLOCK_CNTL 写 0x8aa8aa82），每次核心启动都做。不开时这些门控寄存器保持复位值（不门控，所有时钟一直在跑）。用来测 Yamanote Rush 的 GPU 挂起 | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_hang_map=1` | 关 | 0 / 1（关） | GPU 挂起时谁在等谁：每次核心启动时设置固定功能单元（PC、VFD、HLSQ、VPC、TSE、RAS、LRZ、RB）的 48 个计数器（忙、在干活、被邻居卡住/饿着，另有 HLSQ 等 VS/FS 切换、VPC 本地内存满了等插值结束、RB 等不到 bary 平面）；之后挂起监视（`gpu_hang_s=`）每秒的行里会列出哪些在动（`X>Y`：X 被 Y 卡住，`X<Y`：X 等不到 Y 的东西），并给出 RBBM_STATUS1-3；开了 `gpu_perf_s=` 时每行性能剖析也带上（作对照） | 2026-12-23 第一次在手机上跑（Yamanote Rush 的挂起：VPC 内存满，HLSQ 在等 SP 的 FS 阶段而一个 wave 都没有）；第二组计数器同日写好 |
| `gpu_reg=OFF:VALUE[,OFF:VALUE...]` | 关 | 最多 8 对（无） | 试验用：每次核心启动时最后写入的 GPU 寄存器（OFF 为 a6xx.xml 里的字偏移，十六进制或十进制，小于 0x10000），每个都记下原来的值；只对只有内核写的寄存器有用（如 PC_DBG_ECO_CNTL 0x9e00），Mesa 写的那些每次提交都会被重写 | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_rail_top=N` | 关 | RPMh 电压档（关） | 试验用：GPU 最高频率（alioth 670 MHz）改用 RPMh 电压档 N，而不是表里的（256 NOM；`gpu_opp=1` 时 320 NOM_L1）；只能往上调，最高 416（TURBO_L1）。用来检验偶发 GPU 挂起是否电压余量不够：同频率加电压后不再挂，就是电气原因 | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_acd=1` | 关 | 0 / 1（关） | 试验用，只配合 `gpu_opp=1`：厂商的自适应时钟（ACD，供电下陷时拉长 GPU 时钟）——把手机自己每档的 `qcom,acd-level` 作为 ACD 表发给 GMU 并打开这个功能（厂商驱动这么做；Linux 对 A650 不做）。不通知常开处理器，所以供电余量保持不变；GMU 不接受时 GPU 照常启动、不带 ACD | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_opp=1` | 关 | 1（关） | GPU 的各档速度和供电档位用手机自己设备树里的（kgsl-3d0 节点的 gpu-opp-table_v2，speed bin 2）：305、400、441.6、490、525、587、670 MHz，对应 RPMh 档位 LOW_SVS、SVS、SVS_L0、SVS_L1、SVS_L2、NOM、NOM_L1，和 Linux 的 sm8250.dtsi 一样。不开时用 2026-10-29 的表：370、470、570、670 MHz，对应 MIN_SVS、SVS、SVS_L0、NOM；这张表不在手机的任何设备树里，每一档给的电压都比厂商低（670 MHz 用 NOM 而不是 NOM_L1），也没有厂商的自适应时钟。`gpu_level=N` 按当前用的表数（`gpu_opp=1` 时：1 = 305 …… 7 = 670 MHz）。为 Yamanote Rush 的 GPU 卡死而写（670 MHz 下着色器在一次绘制中间停住，没有任何错误） | 2026-12-23 写好；还没在手机上跑过 |
| `fb_blank_black=0` | 开 | 0（2027-01-02 起默认 1） | 配合 `panel_sleep=0`：设为 `0` 时和以前一样，唤醒时屏幕会先闪一下开机 logo（issue 20）。默认情况下，iOS 熄屏时发来的那帧没有任何图层的画面会画成黑色。两种情况日志里都有 `display: swap N shows nothing` |
| `replay_display=0` | 开 | 0（2027-01-02 起默认 1） | 写 `0` 则和以前一样，录屏没有可用的显示端口。默认给 20F66 一个原生无线 IOSurface 显示端口，用系统自己的按钮开始和停止。录屏取自屏幕的画面短边最多 720、长边最多 1600，最高 30 帧。没有苹果的缩放器，由 GPU 在无线画面的两个表面之间转换一次。六秒没有首帧会报错。持久卷只切换自带的 CoreMedia 模板和带标记的版本；换回旧镜像前，先用同一镜像加 `replay_display=0` 启动一次，恢复原模板。`replay_trace=1` 每秒打印显示端、处理器、接收端和 replayd 的计数。 | 手机实测 2027-01-02：28 秒 808 张，存进相册并显示出来 |
| `fb_layers_up=1` | 关 | 1（关） | 显示把 CoreAnimation 交来的几层倒过来叠：第 0 层（App 的全屏 CAMetalLayer，比如加了 `metal_procs=Maps` 的 Apple 地图）放在最下面，CoreAnimation 自己的那一帧——App 的按钮、面板，在 Metal 层的位置留一个透明的洞——混合盖在上面；两层的帧也不再只显示 App 那一层、把那一帧丢掉。不开时第 0 层在最上面，第 0 层不透明时下面那一帧整个不画：[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11) 看到的地图按钮闪、消失、跑到地图下面，而截图（CoreAnimation 自己合成的）是对的，就是这个样子。要开一次机才能知道：Apple 的叠法是哪一种，这里还定不下来。代价：这样的帧由处理器合成（每帧 14–20 ms） | 2026-12-19 写好；还没在手机上跑过 |
| `fb_compose=1` | 关 | 1（关） | 两层都是整屏大小的帧——App 的全屏 CAMetalLayer（比如游戏 Yamanote Rush，或加了 `metal_procs=Maps` 的 Apple 地图）在下，CoreAnimation 自己的那一帧（辅助触控的小圆点、底部的 Home 指示条、App 的按钮）在上——一遍写进面板的显存：每个像素只写一次，CoreAnimation 那一帧只在它有内容的地方才混合盖到 App 那一层上，面板的显存一次也不回读。包含 `fb_layers_up=1`：就是这个叠法（QuartzCore 只在一层不透明时才把它单独交给显示，并在它上面把自己那一帧留成透明）。只开 `fb_layers_up=1` 时这样一帧要 240 ms（混合时逐个像素回读面板的显存，那块内存是写合并映射，读不经过缓存），小圆点和 Home 条还会闪（面板每个 TE 都会收到正在画的那块缓冲：先是没有它们的游戏画面，过一会儿才有）。每 5 秒一行日志：几帧是两层、一层和两层之间换了几次，以及 fb_compose 做了什么 | 2026-12-21 写好；主机测试 `fb_compose_test`（和原来的两遍合成逐像素相同）；还没在手机上跑过 |
| `exec_env` 里的 `CA_DISABLE_DETACHED=1` | 开 | 2026-12-21 起在默认的 `exec_env` 里；`exec_env=CA_FRAME_RATE_POLICY=2,CA_ACCEL_BACKING=0` 就不带它（命令行里的 `exec_env` 会整个替换默认值） | CoreAnimation 不再把 App 的某一层单独交给显示（"detach"）：全屏的 CAMetalLayer 也和别的内容一样画进 CoreAnimation 自己的那一帧，每一帧都只有一层，由显示引擎直接扫出——这是 `fb_compose=1` 所修的闪烁的另一条出路。QuartzCore 16.5 在任何版本里都读这个环境变量（`CADefaultsGetInt`，先问 `getenv`），之后 `CA::OGL::detach_contents` 拒绝所有的层。代价：CoreAnimation 要把 App 那一层画进自己的帧，每帧多一遍全屏合成 | 2026-12-21 在 QuartzCore 里找到；当晚在手机上试过（Yamanote Rush）：主界面、辅助触控小圆点和底部横条都完全不闪了 |

## 相机

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `cam_pieces=N` | 32 | 1–64（2026-11-26 起默认 32；以前是 8） | 相机画面分成 N 块行来算 | N=32：每帧 10.6 → 9.6 ms |
| `cam_gather=N` | 1 | 1 或 2（2026-11-26 起默认 1；以前是 0） | 预览只算画面用得到的格子。1 的输出逐字节一样；2 连更窄的画面也这样算 | 1：相机 App 里少花约 17 % 的时间。2：1280×960 从 28 ms 变成 15 ms，180 万字节里有 3 个不一样 |
| `cam_ae30=3` | 关 | `3` 开启试验，`0` 或省略恢复原策略 | 仅在 `cam=5`、IMX582 主摄 4000×3000 实拍且应用允许至少 30 帧时启用。CPU 端按光线连续调整传感器帧长，约每秒 15–30 帧，每次改变不超过当前可曝光行数的 10%。较短帧使用最高 16× 模拟增益和 3.2× 数字增益，最长帧保留原来的 4× 数字增益上限。拍照沿用取景曝光，噪点可能增加。 | 仅做了主机模拟，见 [K40 相机说明](../../devices/redmi-k40/README.md#continuous-exposure)。 |
| `cam_stats=N` | 8 | 格（2026-11-26 起默认 8；以前是 4） | 相机统计（曝光、白平衡）横竖都每隔 N 格取一格 | N=8：每帧 3.9 → 1.3 ms；曝光和白平衡收敛得一样 |
| `af_fast=1` | 关 | 1（默认关） | 点按对焦的扫描在暗处也只用一帧量一个镜头位置（以前是两帧），扫完直接去最清楚的位置和它两边两个位置拟合出的抛物线顶点，不再在附近细找 5 个位置。日志里「the lens at N」那一行不管开没开都写出从点按算起的帧数和毫秒数 | 11-30，约 30 lux：点按对焦 29 帧 / 1.87 秒，以前 52 帧 / 3.4 秒（002447、003610、004734 三轮）；快门照常 |
| `af_status=1` | 关 | 1（默认关） | 每帧的 AFStatus 跟着点按对焦走：从点按到镜头停好是 2，然后是 4，和苹果的 ISP 一样（CMCapture 把 2 之后的 4 当成「对焦完成」；是 2 的时候拍照会等）。不开时一直是 0。`af_status=2` 再加上 AFStable、FocusPeakSumArray 和 CurrentFocusPosition（CMCapture 的画面稳定监测会读） | 11-30：2 之后 4 都对，快门不受影响。af_status=2 没能让第一次之后的点按恢复（091744 轮）：只有软件对焦时 CMCapture 才看这些键判断「对焦完成」，真正的原因见 `af_notify` |
| `af_notify=1` | 关 | 1（默认关） | 点按对焦的镜头停好以后，相机的流发出 AFOperationCompleted，和苹果的 ISP 一样。由 ISP 对焦时，CMCapture 的对焦处理等的是这个通知（不是帧元数据），没等到之前后来的对焦请求全被丢掉：相机 App 每次打开只有第一次点按有用 | 11-30：5 次点按 5 次对焦，每次点按后 1.6–2.3 秒（094639、095855 两轮），CMCapture 的「正在对焦」标志每次都回到 0；以前 5 次只有 1 次（144001 ... 091744）；快门正常 |
| `af_probe=1` | 关 | 1（默认关） | 诊断用：CMCapture 查的每个帧元数据键按调用链各记一次，CMCapture 的对焦状态（FigImageControl 的字段，16.5 20F66 的偏移）一变就记下来 | 11-30：查出它在等 AFOperationCompleted（093515 轮） |
| `cam_tone=N` | 0 | 0–100（默认 0：只有 sRGB 曲线） | 在 sRGB 曲线上再加一条对比度 S 曲线，加 N%：黑的更黑，中灰不变，亮的更亮。以前画面偏灰（黑色的东西在 255 里只有 44 左右） | 11-30：50 时最暗 1% 从 255 里的 29 降到 24，对比度 0.164 → 0.208；100 时 9（换了场景） |
| `cam_sat=N` | 100% | 百分比（默认 100：和以前一样） | 色彩饱和度，在色彩矩阵之后、线性 sRGB 里按 Rec. 709 亮度调，所有出图的路都生效 | 11-30：130 时平均饱和度 0.33 → 0.41；120 配 cam_tone=100 时 0.48 |
| `cam_nofence=1` | 关 | `1`（关） | 在 mediaserverd 里不打开相机预览通道的 fence 支持（`-[BWImageQueueSinkNode setFenceSupportEnabled:]` 一律收到 NO）。放大镜的取景框是一种 spatial 预览图层，对它，拍摄栈会把每一帧放在一个和放大镜的 fence 绑定的 CoreAnimation 事务里发出去；相机应用从不走这条路，它的取景框正常，而放大镜的一直是黑的。这个开关用来验证丢的是不是这条路：关掉后，放大镜的帧和相机的走同一条路。 | |
| `cam_noprimary=0` | 开 | 2026-12-17 起默认开（`=0` 关；12-14 到 12-17 是 `cam_noprimary=1`，默认关） | 在 mediaserverd 里，预览连接的“主捕获框”一律答 NO，放大镜的预览（AVSpatialOverCaptureVideoPreviewLayer）就和相机的一样搭建。不这样的话，预览管线会按 0x0 搭在一个这里什么都不出的拼接节点后面，放大镜一直是黑的（inject_media.c 的 no_primary_rect）。代价：放大镜的主捕获框裁切没了（改由图层按比例填满） | 2026-12-14 手机上：放大镜有实时画面，颜色对；配合 `cam_bigout` 每秒 15 帧（12-15） |
| `cam_bigout=N` | 1 | 1–30（2026-12-17 起默认 1；`cam_bigout=0` 关） | 和照片一样大（后摄 4032×3024）的动态画面输出，不再从传感器出图，而是把预览那张图放大得到，并且每 N 帧才给一次（1：每帧都给）。放大镜的会话（Photo 预设，带一个视频数据输出）让拍摄图把视频采集输出（PrimaryScaler）要成照片大小，和 1504×1128 的预览并列，以前两张都每帧从传感器出图。那些大图喂给应用的视频数据输出（它自己做分析用）；真正的照片是 StillImage 输出，只在按快门时才出，不受影响。动态画面本来就是传感器的每个 2×2 单元出一个像素（2000×1500），大图只是把这些单元放大 2 倍，细节比 1504×1128 的预览多不了多少。只在 Photo 格式下、旁边有一个面积不超过它一半且比例和像素格式相同的预览时才生效；视频格式（录像）一律不走这条路。日志里的 `time a frame, by output` 行按输出统计给出的图数、其中由预览放大的张数和跳过的张数 | 12-14 不开时：放大镜每帧 524 ms，每秒 1.9 帧。2026-12-15 写好，还没在手机上跑过 |
| `avc_sw=0` | 开 | 0（2027-01-02 起默认 1） | 写 `0` 则和以前一样，系统没有 H.264 编码器。默认补一个软件编码器（Cisco 的 openh264，`tools/mk-openh264.sh`、`src/avc_encoder.c`）：没有 iPhone 的硬件时 iOS 自己没有，写不出 H.264 文件。在 mediaserverd 里登记，第一次用到时才加载；replayd 和各个应用里也登记一份（`src/avc_register.h`）：写文件的程序会先在自己的进程里找编码器，找不到就直接报“Cannot Encode”（-11834）。每次会话会记录尺寸、码率和每张用时（`hakios: avc:`）。 | 手机实测 2027-01-02：886×1920，每张 6.7 毫秒，没有丢 |
| `cam_graphlog=1` | 关 | 1（关） | mediaserverd 里的诊断：拍摄图里每个往下传图的节点输出，在第 1、2 张和之后每 100 张时记一行——节点、输出（相机源节点会注明是视频采集、预览还是静态图像）、接收它的节点、图的尺寸和像素格式，以及比这一帧的时间戳晚了多少 ms 才传出去。用来看相机的图去了哪里、哪一步让它变慢 | 2026-12-15 写好，还没在手机上跑过 |

### 计算 DSP（cDSP）：前三项检查已在手机上通过

相机的 ISP 打算挪到骁龙 870 的计算 DSP 上（Hexagon v66，带 HVX；不是基带）。`cdsp=1` 启动它，并按顺序做六项检查，
每一项都以有序停止收尾（`bsd/dev/hakios.cdsp.c`）。**2026-12-10 在作者的 K40 上第一次开机：第 1–3 项通过**——TrustZone
接受镜像，47 ms 后 DSP 报告启动；GLINK、QRTR 和 FastRPC 通道打开；SMMU 上下文配好，未签名进程建立；每次都以 DSP 停止、
关闭、SMMU 恢复收尾，没有 fault。**第 4 项（我们的 skel）还没通过**：DSP 通过我们的监听线程读走了 skel，然后打开返回 -1。
第 5–6 项还没运行过。CI 另外在模拟器里把我们的 skel 和手机的 ISP 代码做了比对。它需要手机自己的 cDSP 固件放在
`fw-cdsp` 里（`kit/pull-firmware.sh` 会拉取；固件从不放进本仓库或套件）。不加 `cdsp=1` 时，这部分什么都不运行。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `cdsp=1` | 关 | 1（默认关） | 根文件系统挂上以后：TrustZone 校验并启动 cDSP 的镜像；SMP2P、GLINK 和 FastRPC 通道建立；启动一个未签名的 FastRPC 进程（手机自己的 `fastrpc_shell_unsigned_3`）；我们的 skel（`libhakios_hvx_skel.so`，不用 Hexagon SDK 编译）应答；HVX 用 128 字节模式；缓冲区映射进 cDSP 的 SMMU 上下文（不复制）。然后释放进程、关掉 DSP。每一步都在 loader 日志里写一行 `cdsp:` | 2026-12-10：第 1–3 项通过，第 4 项失败（skel 打开返回 -1） |
| `cdsp_stage=N` | 6 | 1–6（默认全部 6 项） | 做完第 N 项就停（1 TrustZone，2 链路，3 进程，4 skel，5 HVX，6 缓冲区），照样有序停止 | 跑过 1、3、6（2026-12-10） |
| `cdsp_wait=S` | 5 | 秒（5） | 等 DSP 报“就绪”的时间 | 默认值跑过（2026-12-10）：47 ms 就绪 |
| `cdsp_again=1` | 关 | 1（默认关） | 之前的内核留下一个没确认停止的 cDSP 时，照样再启动（Wi-Fi DSP 这样重启曾让手机重启） | 还没在手机上运行过 |
| `cdsp_ipcc=1` | 关 | 1（默认关） | 打开 cDSP 的 IPCC 门铃。默认从共享内存读它的状态，免得音频和传感器 DSP 共用的中断（`glink_irq=1`）被放弃 | 还没在手机上运行过 |
| `cdsp_cx=N` | 384 | RPMh 档位（384） | DSP 启动时给 SoC 的 CX 电源轨投票。这个投票只升不降，保持到手机重启；0：不投票 | 投过 384（2026-12-10） |
| `cdsp_cb_sid=0x...` `cdsp_cb_mask=0x...` | 0x1001 / 0x460 | SMMU 流（0x1001，掩码 0x460） | cDSP 计算上下文匹配的流；SMMU 不接受掩码时用 `cdsp_cb_mask=0` | 默认值可用（2026-12-10）：匹配寄存器 8 读回一致 |
| `cdsp_create_in=4` | 6 | 4 或 6（6） | 创建进程的调用发几个输入：Android 的六个，或主线 Linux 的四个 | 6 可用（2026-12-10）：进程建立 |
| `cdsp_calls=N` `cdsp_call_ms=MS` | 100 / 5000 | （100）（5000） | 第 4 项计时的往返次数；单次调用的时限 | 还没在手机上运行过 |
| `cdsp_vadsp32=1` | 关 | 1（默认关） | DSP 申请的内存（apps_mem）：只把 DSP 地址的低 32 位交回去，即 2026-12-10 之前的做法。默认交回完整地址，和 Linux 的 fastrpc 一样 | 还没在手机上运行过 |
| `cdsp_initmem_mb=N` | 4 | 1..16（默认 4） | 给 cDSP 上我们新建进程（INIT_CREATE）的内存，单位 MB。默认值和 Linux 一样（2 MB 或 shell 的四倍，取大者，按 1 MB 取整）。Android 的内核会给 unsigned 进程多 2 MB 作它自己的静态堆，这里就是 5 MB。我们的 skel 在 Android 下能打开、在这个内核下打不开（检查 4），这是差别之一 | 还没在手机上运行过 |
| `cdsp_vapps=1` | 关 | 1（默认关） | DSP 为堆申请的内存（apps_mem，ADD_PAGES）：同时交回我们这边的页面地址（vapps），和 Android 的 apps_mem 一样。默认 vapps 为 0 | 还没在手机上运行过 |
| `cdsp_map_align=1` | 开 | 2026-12-13 起在 `cdsp=1` 时默认开（`=0` 关） | 开着时：给 cDSP 映射的每块内存，其 DSP 地址按块大小向上取到 2 的幂来对齐（最多 2 MB），和 Android 的分配器放置内存块的方式一样（新进程的 4 MB 放在 2 MB 边界上，80 KB 的块放在 128 KB 边界上）。关掉时：各块之间只按 4 KB 依次排列，打开 skel 会以 -1 失败（DSP 的加载器把 skel 拷了进去，但从没做重定位）。为了分清到底要哪一块对齐：`=2` 只对齐新进程的内存，`=3` 只对齐 DSP 要的那些块（apps_mem）；其余的仍按 4 KB 依次排列 | 2026-12-13 在我们的手机上：没有它，我们的 skel 和 Hexagon SDK 的 calculator skel 都打不开；有它，我们的 skel 打开了，14 步全部通过（HVX、VTCM、1 MiB 加法和 CPU 结果一致）。到底是哪一块的对齐起作用还没分开，最可能是进程的内存 |
| `cdsp_cached=1` | 关 | 1（默认关） | 把新进程的内存和 DSP 为堆申请的页面（apps_mem，ADD_PAGES）映射成可缓存、inner shareable 的内存，和 Android 设备树对计算上下文的标记（`dma-coherent`）一样。默认不可缓存；调用缓冲区、DSP 日志的环形缓冲区和检查 6 的缓冲区保持不变 | 还没在手机上运行过 |
| `cdsp_fd100=1` | 关 | 1（默认关） | 我们的 apps_std 服务给 DSP 打开的文件从 100 开始编号（和 Qualcomm 的 FastRPC 库一样），而不是从 0 开始；DSP 传回的编号在每个文件调用里换算回来 | 还没在手机上运行过 |
| `cdsp_uri=calc` | 本项目的 skel | `calc`（默认：我们的 skel） | 传输检查：检查 4 改为打开再关闭 Hexagon SDK 的 calculator 示例 skel（`libcalculator_skel.so`，由机主在本地放进 `fw-cdsp`，从不放进本仓库），运行到此结束 | 还没在手机上运行过 |
| `cdsp_msgd=1` | 关 | 1，或一个级别过滤值 `0x...`（默认关） | 把 DSP 自己的日志（手机的 shell 及其运行的代码通过 FARF / HAP_debug 输出的消息）以 `cdsp: dsp says: ...` 写进 loader 日志，让 DSP 一侧的失败自己说明原因。进程建立后，请 shell 内置的 adspmsgd 把消息写进我们内存里一个 64 KB 的环形缓冲区（和 Android 的 FastRPC 库的请求方式一样），并打开 RUNTIME 级别；一个线程每 20 ms 读一次。每秒最多打印 25 条、每次运行最多 600 条（其余只计数），每条截到 240 个字符。`1` = 过滤值 0x1f001f（LOW 到 FATAL 各级，含 FastRPC 框架自己的，和 Android 用的一样）；过滤值第 N 位对应 HAP 级别 N | 还没在手机上运行过 |
| `cdsp_pause=MS` `cdsp_quiet=1` `cdsp_delay=S` | 500 / 关 / 0 | （500）（关）（0） | 每宣布一步后停一下，让日志传到电脑；loader 日志里只写汇总行；根文件系统挂上后再等 S 秒开始 | 还没在手机上运行过 |

## 蓝牙键盘和鼠标

2026-11-30 晚上以后构建的系统镜像里，蓝牙 LE 键盘和鼠标（HID over GATT）直接就能用：下表的前三个参数已经内置
（不写 `=0` 就是开着；机主的决定，因为开机命令行快没地方了），构建时 `BTLE` 也默认打开（LE 配件的守护进程
BTLEServer；`BTLE=0` 不放进去，见 `devices/redmi-k40/overlays/userland/build.sh`）。那天以前它们要写 `=1` 才开。镜像默认打开辅助触控
（iPhone 只有开了它才画鼠标指针）；2026-11-30 起还默认用机主选的指针样式：设置 > 辅助功能 > 指针控制（iOS 16.5
把辅助触控里的「指针样式」挪到了这里），增强对比度打开，颜色白色。这些设置照样能改，下次开机恢复。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `bt_hid=0` | 开 | 0（2026-11-30 起默认开；以前默认关） | BTLEServer 和 bluetoothd 用自己建的 IOHIDUserDevice 把键盘、鼠标的输入交给 iOS，这要内核的 IOHIDResource；我们的内核没有，所以打的字哪儿也去不了。打开后先递回一个替身设备，读出它的报告描述符，每份报告经 `/dev/hakios-touch` 送进 backboardd，由那里的 libhakios.dylib 变成一个键盘服务和一个鼠标服务。日志只数报告和按键的个数，从不记按了哪个键 | 11-30（215947 轮）：一个 BLE 键盘在备忘录里打字，罗技 MX Master 2S 移动指针；设置里两个都是「已连接」，电量也有 |
| `bt_vsc=0` | 开 | 0（2026-11-30 起默认开；以前默认关） | 配对。bluetoothd 先发苹果的厂商命令 0xfd48（01 加上它要用的随机地址），收到回答才把这个地址设进芯片。QCA6390 回答「不认识的命令」而且不带数据，bluetoothd 就一直没设：芯片在空中发的还是静态地址，bluetoothd 配对计算用的却是另一个，键盘就拒绝配对（SMP「Confirm Value Failed」）。打开后 0xfd48 换成 Read Scan Enable 发给芯片（无害，回答正好带一个字节），回答再改成 0xfd48 的：状态 0、数据 00，和别的移植的内核回答的一样 | 以前：键盘每次配对都失败（110206、111626 两轮）；打开后：空中的地址和 bluetoothd 用的一样（电脑上看到，134925 轮），键盘和鼠标都配上了（215947 轮） |
| `pointer_ctx=0` | 开 | 0（2026-11-30 起默认开；以前默认关） | 指针画在它真正的位置。backboardd 用 -[BKDisplayController convertCAScreenLocation:toContextID:displayUUID:] 告诉 pointeruid（画指针的进程）指针在哪，这个换算在我们这里总是回答 0,0，于是鼠标在动、指针却待在左上角。打开后，一个不是 0,0 的点换算成正好 0,0 时，改用屏幕上的点除以 3（像素换成点） | 11-30：指针跟着鼠标走（163508、215947 两轮） |
| `bt_trace=1` | 关 | 1（默认关） | 诊断用：bluetoothd 的 HCI 命令和事件写到控制台（每条带状态；每次扫描或连接时再给出按操作码的计数和它设过的 LE 地址），还有配对的 SMP 消息 | 11-30：靠它查到 0xfd48 的回答 |
| `bt_rpa=1` | 关 | 1（默认关） | 早先的尝试，已被 `bt_vsc` 取代：每次用随机地址发起 LE 连接之前，先用 bluetoothd 自己的地址发 LE Set Random Address（主机写出的字节先拼回完整的包） | 11-30：不是原因；有了 `bt_vsc` 它已经没事可做 |
| `bt_hid_test=1` | 关 | 1，配 `bt_hid`（默认关） | 不用无线电的诊断：bluetoothd 造一个假键盘和假鼠标，从启动后 120 秒起每 30 秒一次、共 12 次，打出 "hakios" 并移动指针；backboardd 记下它的指针控制器怎么动 | 11-30：按键到了 Spotlight，指针的位置在动（120418、142703 两轮） |

## USB 主机模式（OTG）

通过 USB-C 转接器接有线键盘、鼠标、Hub：**加上 `usb=2` 或 `usb=3` 就行**（2026-12-01 起，223309 轮），从那时起 `usb=3` 就在默认参数（发布版用的那一行）里了。口子会按插上的东西
自己决定角色：
- 插上键盘、鼠标、转接器或 Hub：手机给它供 5 V（最多 1 A），自己当 USB 主机。
- 插上电脑：手机回到电脑的设备，`usb=2` 时是内核的串口，`usb=3` 时是一台 iPhone。
- 插充电器或什么都不插：设备端，空闲着。

连续看到两次一样（半秒）才切换。`usb_host=0` 关掉主机这一半，只当设备，和 12-01 以前一样。加载器会把控制器借出来，并在
4 GB 以下给主机协议栈 2 MB 做 DMA（`otg_pool_pa=`，加载器日志里写「usb host: 2 MB for its DMA at ...」；220510 轮）。

223309 轮（12-01）实测：一对一转接器接键盘；拔掉转接器、插回电脑线，电脑又看到了串口；再接 Hub，键盘鼠标一起用，在 Hub
上插拔；拔掉 Hub、插回电脑。键盘的音量键能调 iOS 的音量。

`otg=N` 是开发时的几个步骤，留着做测试：第 1 步只看不写，第 2 步让口子能对外供电，第 3 步（`usb=2 otg=3`）只当主机，
电脑线拔掉一次以后开始，一直到这一轮结束。

从 215440 轮（12-01）起：
- iOS 里的键盘、鼠标服务跟着同类的最后一个设备一起消失，所以拔掉以后软键盘会回来，指针也会消失。插上的时候就建好服务，
  所以还没按键，软键盘就已经收起来了。
- 大写锁定灯跟着 iOS 走：iOS 会给键盘服务发灯的事件，经 `/dev/hakios-touch`（`HAKIOS_OUTPUT`）送进内核，再用 SET_REPORT
  发给每个键盘。
- NumLock 灯一直亮着：iOS 没有 NumLock，小键盘永远打数字。

- 多媒体键：把它们当成键盘页按键（音量加减、静音）来发的键盘，走启动协议的报告就能用。多媒体键放在单独 HID 接口上的
  键盘（Consumer 页：音量、播放暂停、上一首/下一首），那个接口也会按报告协议读。

已知的限制：
- 口子只有一个：插着键盘或鼠标时就没法同时连电脑。一轮里只要把控制器借出去，加载器自己的功能（截屏）就用不了。
- U 盘、移动硬盘这类 USB 存储加 `usbmsc=1` 可以读（见下表），挂在「文件」的「我的 iPhone」里。从 2026-12-03 起「我的 iPhone」能打开、能列出文件夹（见下表的 `fpd_hfs`、`hfs_fpfs`）；但列不出盘里的内容：「文件」的同步引擎要文件 ID，这里的 FAT 和 NTFS 驱动给不出；用文件管理器（Filza）或终端能读。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `usbmsc=1` | 关 | 1（默认关） | 主机模式下的 USB 大容量存储（`hakios.usbmsc.c`，在 libpayload 的 SCSI over Bulk-Only 基础上改写：64 位 LBA、READ(16)）：整块盘是 `/dev/usbdisk0`，MBR 或 GPT 分区是 `/dev/usbdisk0sN`（还有 `r…`），只读；每个节点各有自己的块大小。复位时不应答的设备（比如转接头里没插卡的读卡器）会被晾在一边，不会反复断开再重新识别；「没有介质」直接当作回答，不再干等。盘上可能用到的文件系统只在有这个参数时才在开机时启动：FAT12/16/32（编进内核的苹果 msdosfs 驱动）、NTFS（苹果的 ntfs 驱动，和 macOS 一样只读）、exFAT（本移植自己按微软规范写的，只读）、HFS Plus 和 APFS（只读）。`usbmount` 把内核认得的分区挂到「我的 iPhone」里（`File Provider Storage/USB disk N`；日志在 `/private/var/tmp/usbmount.log`），盘拔掉就卸载 | 12-03（run 010908）：一块 128 GB 的 SSD（JMicron 152d:0578），接在一个带空读卡器（05e3:0749）的转接头 Hub 后面，`otg_ma=2000`：GPT，保留分区不挂，FAT32 和 NTFS 几秒内只读挂上，文件和中文长文件名都读得出。修读卡器之前（run 002653）这块 SSD 晚了 3.7 分钟才出现 |
| `usbmsc_write=1` | 关 | 要 `usbmsc=1` | 允许写盘：HFS Plus 和 FAT 读写挂载 | 还没跑过 |
| `ntfs_write=1` | 关 | 要 `usbmsc_write=1` | NTFS 也读写（驱动自己的规矩：只在 nobrowse 挂载时才写；苹果从没把它当作安全功能发布） | 还没跑过 |
| `otg_ma=N` | 1000 | 500..2000，每档 500（默认 1000） | OTG 升压的限流（固件原本是 2000）。硬盘启动时可能要超过 1000 mA | 12-03：装在盒子里的 mSATA SSD 在 1000 时触发 OTG 故障（run 000023：灯亮了又灭）；2000 时正常（run 010908） |
| `usb=2`、`usb=3` 带主机模式 | 3 | 控制器要借出来（`usb=2..9` 时加载器会借），除非 `usb_host=0` | 按口子上插的东西决定角色（`hakios.otg.c` 的 role_step，每 250 ms 看一次，连续两次一样才算）：手机是供电方且看到设备的 Rd（或者 Rd + Ra：Hub）→ 主机（先停下设备端，再照 `otg=3` 的做法起主机端）；其他情况 → 回到设备端（libpayload 的 `usb_exit()`：拆掉所有设备，删掉 iOS 里的服务；控制器照原样恢复；`hakios.usb.c` 从头启动）。口子照 `otg=2` 改成双角色。口子的每次变化不再一条条记（`otg_verbose=1` 会记） | 12-01（223309 轮）：主机、设备、主机（Hub 上接键盘和鼠标）、设备；每次电脑都重新看到了串口；结束时停下设备端，Type-C 模式和升压限流照原样恢复，加载器收回连接。`usb=3`（12-01，231255 轮）：转接器接键盘一样能用，插回电脑后电脑的 usbmux 也连上了（lockdown 的「信任」） |
| `usb_host=0` | 开 | 0（默认 1） | 配 `usb=2` / `usb=3`：永远不当主机 | |
| `otg=3` | 关 | 3，要配 `usb=2`（默认关；4 及以上暂时和 3 一样） | 在 otg=2 的基础上，把 USB 控制器当主机用。加载器把控制器借出来（`usb=2`），这一轮 `hakios.usb.c` 不去碰它，所以内核自己的串口就没有了。口子空出来一次以后（电脑线拔掉），照 Linux 和 UniXNU 的做法把 DWC3 切到主机模式：停下设备端，核心软复位保持 100 ms（DWC_usb31 1.10a 必须这样），用 UTMI 时钟当 PIPE 时钟（这个口只跑 USB 2.0），端口能力改成主机，PHY 不进休眠，关掉外壳的 VBUS 覆盖。然后跑 libpayload 的 xHCI、Hub 和枚举代码（coreboot，BSD-3：`hakios.lp.*.c`，一个线程每 2 ms 轮询一次）。启动协议的键盘和鼠标（`hakios.usbhid.c`）走蓝牙键盘鼠标那条路进 iOS：同样的记录，backboardd 里同样的键盘、指针服务。日志只记报告数和按键数，从不记按了哪个键。这一轮结束时：停下 xHCI，核心软复位，控制器照原样恢复，然后加载器重新拉起它自己的连接 | 12-01（212132 轮）：键盘（1a81:2038）和鼠标（046d:c08b），都是全速，先分别接一对一转接器，再通过里面还套着一层 Hub 的 Hub 一起接，插拔都正常；备忘录里打字、指针、点击、滚动都行。轮询 127357 次，收到 5755 个报告；结束时控制器、Type-C 模式、升压限流都照原样恢复，加载器收回连接，Android 照常充电。205547 / 210556 两轮：内核在 4 GB 以下找不到 DMA 内存（从 2 MB 一直试到 128 KB），所以才有 `otg_pool_pa` |
| `otg_pool_pa=PA` | 加载器提供 | 加载器给的（有 `otg=3` 及以上，或者 `usb=2` / `usb=3` 时） | 加载器在 3 GB 以下拿着的 2 MB，给控制器读写的东西用（libpayload 的环里只放 32 位地址；内核的内存从 3 GB 开始，3.125 GB 以上又被系统镜像占满）。加载器像拿显示屏的扫描槽那样，从固件的内存里拿，一个会话只拿一次，而且拿完还得剩 48 MB 才拿。没有这个参数时，内核自己去找 | 12-01（220510 轮）：拿到 0x93fd0000 起的 2 MB，显示屏的两个额外扫描槽照旧；Hub 上的键盘、鼠标都正常 |
| `otg_step_ms=N` | 关 | 配 `otg=3`，最多 5000 | 切换到主机模式、初始化 xHCI 的时候，每打一行日志就停 N ms，让 Wi-Fi 那边先拿到这一行，再走下一步（给可能以重启收场的那种测试用） | |
| `otg_debug=1`、`otg_poll_us=N` | 关 / 2000 | 配 `otg=3` | libpayload 说出它在做什么；轮询间隔（500–20000 µs，默认 2000） | |
| `otg_fast_ms=N` | 关 | 毫秒，2–100（关） | 测 USB 硬盘掉线：主机模式下每 N 毫秒（而不是 250）看一次 PMIC，还读升压和 USB 输入的锁存中断状态（只读），即使端口的变化只计数也把它们的变化打出来——短暂的 VBUS 下跌会出现在掉线之前 | 2026-12-06 写好，还没在手机上跑过 |
| `usb_hsphy=N` | 关 | 1–2（关） | 手机的高速 USB PHY：1 在主机模式开始时打出它的调校寄存器（只读；我们的代码不写它们，手机的设备树会覆盖）；2 另外把它的 3.3 V 供电（PM8150 L2）投票打开，和 `usb_pd=1` 一样 | 2026-12-06 写好，还没在手机上跑过 |
| `usbmsc_quiet=1` | 关 | 1（关） | 测 USB 硬盘掉线：盘枚举后 2 秒内不发命令，不发 START STOP UNIT，已挂上的盘每 10 秒（而不是每秒）检查一次，GPT 的分区项一次读完（挂载时约 7 次读而不是 134 次）；还没变成盘就掉了的设备会打出来 | 2026-12-06 写好，还没在手机上跑过 |
| `otg=2` | 关 | 2（默认关） | 在 otg=1 的基础上，口子可以对外供电。口子空出来以后（detached，也没有外来的 VBUS），先把升压限流降到 1000 mA，再把 Type-C 改成双角色、优先当受电方（MODE_CFG 0x1544 的 4:0 位 = 0x10）。之后由 PMIC 自己判断：只有我们是 source、而且看到对面是设备的 Rd 时才给 5 V，设备拔掉就断电。绝不写的：只当供电方的模式、用软件开升压（CMD_OTG）。出现 OTG 故障或 VBUS 错误就改回只受电。这一轮结束时两个寄存器都按原样恢复 | 12-01（202539 轮）：转接器（Rd）和 Hub（Rd + Ra）都拿到了 5 V，每次拔掉 250 ms 内就断电；插回电脑线时手机是受电方，升压一直关着。接在转接器上的鼠标不亮：没有主机和它打交道，USB 设备会挂起（otg=3 下就亮了）。结束时照原样恢复（0x02、0x03） |
| `otg=1` | 关 | 1（默认关） | 只读地看主机模式要用到的东西：PMIC 的 DCDC（OTG 升压）、USB 输入、Type-C、PD PHY 这几个通道归哪个系统写；控制器的 xHCI 能力寄存器；之后 Type-C 口、升压、USB 输入和控制器一有变化就记一行（每 250 ms 看一次），这一轮结束时再说一遍 | 12-01（114714 轮）：四个通道都归我们（系统 0）。口子被设成只能受电（Type-C 模式 0x02），所以插上转接器、键盘、鼠标或 Hub 都完全看不到（CC 断开，VBUS 0 V）。升压关着，限流 2000 mA，由 Type-C 硬件控制开关（OTG_CFG 0x22）。xHCI 1.10：64 个槽、3 个中断器，1 号口 USB 2.0、2 号口 USB 3.1，2 个 scratchpad，64 字节上下文。之后 Android 照常充电 |
| `otg_xhci=0` | 开 | 0（默认读） | 配 `otg=1`：不读 xHCI 寄存器 | |

## 数据保存（iOS 的数据放在 Android 的 DSU 里）

系统镜像装成 Android 的 DSU 镜像时，`gsi_tool` 还在旁边建了一块可写的 `userdata_gsi`（这里是 48 GiB）。引导程序把它做成内核看到的 `darwin` 分区（位置取自 DSU 的 `lp_metadata`，每个请求都按这些区段切开，第一块里有标记），`var_store` 把 `/private/var` 存在那里：运行正常结束时打包写进去，下次开机由 init 解开放回。iOS 运行时数据卷仍然是内存盘（「设置」里显示的是它的大小，不是 48 GiB）。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `ufs=2 ufs_write=1 var_store=1` | 关 | 一起用 | 块服务（内核通过引导程序读存储）；只允许写 `darwin`，并且只从第 2042368 块往后写（新的 `userdata_gsi` 由引导程序在它清零的第一块写入标记后才会使用）；`var_store`：开机时 init 读入最新的完好槽位，运行正常结束时 `com.hakios.varstore` 任务写进另一个槽位（从 8 GiB 处起两个 2 GiB 的槽位） | 12-02，run 045354–0516：一张截图（4 265 832 字节）和两个标记文件在经过 Android 重启后都回来了，截图逐字节一致（SHA-256），也出现在「照片」里；17 357 项、656 MB，保存用了 168 秒（经引导程序约 4 MB/s）；下次开机读入，运行结束时又存了一次 |
| `var_save_ms=N` | 20000 | 毫秒（默认 20000） | 运行结束时内核等保存完成的时长 | 20000 不够（656 MB 要存约 165 秒，存储保持原样）；180000 可以 |
| `var_hfs=ufs_darwin_data` | `ufs_darwin_data`¹ | 和 `ufs=2 ufs_write=1` 一起用 | `/private/var` 不再是内存盘，而是闪存上的 HFS Plus 卷：写进去就留着，容量就是卷的大小。内核把 `darwin` 从第一个可写块到末尾做成 `/dev/ufs_darwin_data`（另有 `/dev/rufs_darwin_data`）；在 DSU 的 `darwin` 上，引导程序从第 256 块起就允许写（里面没有构建写进去的东西），所以这个卷几乎占满整个 `userdata_gsi`。它的写入只写不读回（引导程序的 `BLOCK_OP_WRITE_FAST`），日志要求时才刷闪存缓存；正常结束时内核会同步它。用它的那轮不允许写打包存储（槽位在卷的范围里）；没有卷或挂不上时，照旧用内存盘。电脑推过来的 App 装进 containermanagerd 的 bundle 容器（我们自己建的目录下次开机会被它删掉）；和已装的一样的 IPA 不再重装；存在电脑上的 App 状态只放进新建的容器（`ipa_push=all`：照旧每次都装、都放） | 12-02，run 122126–125800：`/dev/ufs_darwin_data on /private/var (hfs, local, journaled, noatime)`，50 330 624 KB；「设置」：容量 52 GB，可用 50.37 GB。经 Android 重启后：截图逐字节一致，运行中写的标记文件、App 和它们的数据都在；正常结束时同步用了 40 ms。300 MB 写入 1.3 秒 |
| `var_hfs_new=1` | 关 | 和 `var_hfs=` 一起用 | 设备上没有 HFS Plus 卷时先建一个，用 iOS 自带的 `newfs_hfs`（区分大小写、带日志、卷名 `Data`）；已有的卷绝不重建。同一次开机若还有 `var_store=1`，会把最新的打包存储解到新卷里（只此一次：卷保留下来以后 `var_store=1` 会被忽略） | 12-02：「48 GB case-sensitive HFS Plus volume with a 8192k journal」，676 ms 建好；打包存储的 1.3 GB（第 4 代）解进去了 |
| `var_fix=1`、`var_fix=2` | 关 | 1 或 2（关），和 `var_hfs=` 一起用 | 保留下来的数据卷上，launchd 之前做一次：处理丢了 ACL 的系统容器（`/private/var/containers/Data/System`、`Shared/SystemGroup`）。containermanagerd 在这种容器里建的每个目录都归 nobody（4294967294，即 -2），权限 0000，靠容器根目录上的 ACL 放行（systemusers 组，gid 299：一条只用于继承、含全部权限的条目，内核把它传给里面新建的一切；另一条给根目录本身 add_file、add_subdirectory 和扩展属性的权限）。`var_store` 从来不存 ACL（它在 `com.apple.system.Security` 里，listxattr 看不到），所以从存档恢复的容器留着 0000 目录却没有 ACL：12-12 mobileactivationd（501）建不了 `Library/internal`，每 10 秒崩一次，等它的 lsd、eapolclient（802.1X 连不上）和 apsd 都卡住。只处理根目录没有扩展 ACL、里面（往下最多 4 层）又有 0000 / -2 目录的容器，别的一概不动。1：原地补回 ACL，数据保留——根目录下每个没有 ACL 的目录和文件补上内核本该传下来的那条，最后给根目录补上它的两条；不改属主和权限；2：把这样的容器移到一边（同一目录下的 `.broken-名字-秒数`），由 containermanagerd 重建。输出：所用的根目录 ACL（和第一个带 ACL 的容器根目录比对；不一致就用那个根目录的，并打一行说明）、每个容器一行，最后是 `var_fix: N containers checked, M without their ACL, K repaired`（2 时是 `K moved aside`）；从内存盘启动时只打一行，什么都不做。测试根的 `aclinfo [-r 深度] 路径...` 显示路径的权限、属主、文件标志和 ACL | 这一版 2026-12-12 写好，还没在手机上跑过（已编译，ACL 继承和文本转换在电脑上试过）。第一版（12-12：有 0000 目录的容器全部移开）跑过，把正常的容器也移走了 |
| `var_fix_clean=1` | 关 | 1（关），和 `var_hfs=` 一起用 | 保留下来的数据卷上，launchd 之前、`var_fix` 之前做一次：`containers/Data/System` 和 `containers/Shared/SystemGroup` 下直接名为 `.broken-*` 的目录（`var_fix` 移开的容器）连同里面的一切删掉，别的不动。最后打 `var_fix_clean: N moved-aside containers removed (M files and directories)` | 2026-12-12 写好，还没在手机上跑过 |
| `var_hfs_mask=1` | 关 | 1（关），和 `var_hfs=` 一起用 | 挂数据卷时给 0755 的掩码：目录项里没有自己的属主和权限时读出来是 0755，不再是 0000（以前挂载参数全是 0，HFS 把 0 当成掩码）。本内核的 HFS 建的项都带自己的属主和权限，读出来不变。12-12 那个目录（属主 -2）不属于这种：它要靠 `var_fix=` | 2026-12-12 写好，还没在手机上跑过 |
| `var_store_guard=1` | 关 | 1（关），和 `var_store=1` 一起用 | `darwin` 里有 HFS Plus 卷伸进槽位时，`var_store` 不往槽位写任何东西（运行结束时的保存，或 `var_store erase`），并说明原因：它读 `/dev/rufs_darwin_data` 第 1024 字节处的卷头，再由两个设备的大小算出卷从哪里开始。在 DSU 的 `darwin` 上，保留卷（`var_hfs=`）从第 256 块一直到末尾，盖住两个槽位，所以从内存盘启动又带 `var_store=1` 的那轮会存到卷上（挂着卷的那轮本来就会被内核拒绝）。看不了的卷按挡路处理 | 2026-12-12 写好，还没在手机上跑过（判断逻辑在电脑上用假卷头和假大小试过） |
| `var_store_acl=1` | 关 | 1（关），和 `var_store=1` 一起用 | `var_store save` 把每个文件和目录的扩展 ACL 也存下来，以文本形式和它的扩展属性放在一起（用一个任何属性都不可能有的名字，旧版 `var_store` 会跳过它）。`var_store load` 不管开关，存档里有的 ACL 都放回去——目录的在其内容之后。不开的话存档里没有 ACL（它不是程序能列出的扩展属性），从存档恢复的系统容器就丢了放行目录的 ACL（见 `var_fix=`）。不带它存的存档照旧恢复 | 2026-12-12 写好，还没在手机上跑过（ACL 文本往返在电脑上试过） |
| `sysapps_rescan=N` | 开 | 0–2（2026-12-26 起默认 1） | 开机时、装 IPA 之前（`ipainstall`，任务 `com.hakios.apps`）：`/Applications` 变了，就把系统镜像自带的 App 重新登记到 LaunchServices。LaunchServices 把这些 App 的记录存在数据卷上，只在系统版本号变了时才重建，所以在保留下来的数据卷（`var_hfs=`）上，换成同一版本号（20F66）的新系统镜像它看不出来——2026-12-25，换上带 Apple 地图和中文 `.lproj` 目录的新镜像后：没有地图图标，切到简体中文后 App 名字还是英文，直到手动把每个 `/Applications/*.app` 重新登记一遍。`/Applications` 的指纹（各 App 的名字、每个 App 顶层的条目和它 `Info.plist` 的大小）存在 `/private/var/db/hakios-sysapps.plist`；指纹不同时，每个 App 都按系统 App 重新登记，连同它的插件和 App 组、系统组容器——和 iOS 一样，只有要求数据容器的 App（`com.apple.private.security.container-required`）才给它数据容器——`/Applications` 里已经没有的 App 的记录删掉。还没有指纹记录时：在保留下来的数据卷上重新登记一次；数据卷在内存里时只写指纹（这次开机 LaunchServices 已经按这个镜像登记过了）。`sysapps_rescan=0` 关掉；`2`：不管记录，每次开机都重新登记（测试用）；`ipainstall -R` 立即登记一次。输出一行带计数的 `ipainstall: system apps ...`，每个登记失败的 App 再各一行。名字变了的可能要等 SpringBoard 下次启动才显示 | 2026-12-25 在手机上、数据卷在内存里：`2` 把 173 个里的 152 个重新登记（另 21 个不是 App），0 个失败，41 秒，之后地图、设置、备忘录、相机和装的 IPA 都能打开；`1` 没有指纹记录时只写了指纹（`Registered` 为 0）。2026-12-26 在保留下来的数据卷（`var_hfs=`，DSU 里带地图和中文 `.lproj` 目录的系统镜像）上：`1` 重新登记了 152 个，主屏幕完整、App 名字是中文，备忘录和 Nagram 都能打开 |

## CPU 和温度

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `cpufreq_hwtop=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 大核的频率表只到硬件读回来的频率（2841 MHz），不到 3187 MHz | 频率跟原来一样；调频统计的平均值变成真实的（在最高档的时间比例一样，平均 3013 → 2703 MHz） |
| `thermal_hold=N` | 5 | 秒，最多 60（2026-11-26 起默认 5；0：和以前一样） | 温度档位在正常以上时，要所有温区连续 N 秒都低于「中等」的线 3 °C 才回到正常；升档跟以前一样马上升 | 4 分钟的轮次：档位变化 5–13 次 → 4 次，间隔不到 1 秒的变化 1–9 次 → 0 次 |
| `cpu_suspend=MASK` | 关 | 核心（和 `cpu_suspend_min`，微秒） | 空闲的核心通过 PSCI CPU_SUSPEND 断电，由 QTimer 叫醒 | 还没在手机上跑过，不要用。核心回不来的话手机会卡死 |
| `psci_probe=1` | 关 | 1 | 只读：PSCI 版本和空闲功能，放在 `sysctl kern.hakios.psci` | PSCI 1.1；CPU_SUSPEND 支持 OS 发起模式和扩展的状态 ID；没有 SYSTEM_SUSPEND |
| `syssleep=1` | 关 | 1 | powerd 要求时系统真正睡眠（来自上游 8637bd1a）：另外 6 个核心通过 PSCI CPU_OFF 关掉，启动核心在 WFI 里等，只放行自己的定时器，每秒看 10 次侧边键、USB 供电和时钟；侧边键、插线、powerd 定的唤醒（闹钟、维护）或 `sleep_wake_after` 到时会叫醒它。插着线、调制解调器驱动在跑、开了 `cpu_suspend`，或者 7 个核心还没全部跑起来（开机约 29 秒内）时拒绝睡眠。这时一天中的时间改按硬件计数器走，睡着的时间也算进时钟。头几次要有人在手机旁边（卡住时需要长按，或者插上线，插线会把它叫醒） | 还没在手机上跑过 |
| `sleep_wake_after=S` | 关 | 秒（配合 `syssleep=1`） | 每次睡眠 S 秒后自己醒：测试用的保险 | 2026-12-07 和 12-08：每次都在 20.0 秒后醒 |
| `loader_return_wall=1` | 关 | 1（测试用；`tools/k40.py` 会加上） | `loader_return_after`（测试运行的时长）按睡眠时也在走的计数器计时：睡着的系统会为运行结束醒来。不加的话，每次睡眠时运行的时钟都停着，睡过的运行会晚那么久才结束 | 还没在手机上跑过（2026-12-08：不加它时，一次睡了 10 × 20 秒的运行没有在 480 秒结束） |
| `sleep_clock=0` | 开 | 0（开了 `syssleep=1` 时默认 1） | 系统睡眠时，启动核心所在的组（最大的那个核心）在最低的频率档上等，醒来时恢复原来的投票——A77 在高频高压下 WFI 漏电，会吃掉睡眠省下的很大一部分（上游没做）。0：保持睡前的频率档 | 还没跑（12-06：能编译） |
| `sleep_census=1` | 关 | 1（关） | 只读，给 SoC 自己的睡眠做的普查：常开处理器里 XO 关断（`aosd`）、CX 塌缩（`cxsd`）和 DDR（`ddr`）的记录，共享内存里各子系统（ADSP、SLPI、GPU、显示……）的睡眠记录，APSS master 统计（只在 `sleep_census_apss=1` 时读：在手机上读它引发了总线错误 SError，内核 panic），应用处理器的投票者（DRV 2）和显示 RSC（先查它的时钟）的 RPMh 命令组，GCC 里 PCIe 0 和 2、UFS、USB 的电源开关，时钟和 PLL 的投票、各个 GPLL，以及 UFS 自动休眠。启动 30 秒后一次，之后每 60 秒一次，屏幕每次灭/亮后 1 秒再一次，在内核和 loader 的日志里写几行 `sleep_census:`；`sysctl kern.hakios.sleep_counters`（一行：名字=次数/毫秒）、`kern.hakios.sleep_soc`、`kern.hakios.sleep_rpmh`、`kern.hakios.sleep_clocks`（全部内容，读的时候现读）。第一次查看时，每读一组之前先在日志里写出它的名字。不往任何硬件写东西 | 2026-12-13 第一次在手机上跑：第一次查看时读 APSS master 统计让内核 panic（SError）；之后只在 `sleep_census_apss=1` 时读它。不读它的那次还没跑 |
| `sleep_census_apss=1` | 关 | 0 或 1 | 配合 `sleep_census=1`：也读 APSS master 统计（qcom,rpmh-master-stats-v1，0xb221200，在 PDC 里）。在我们的手机上读它引发了总线错误（SError），内核 panic：除非要查的就是它，否则别开 | 2026-12-13：第一次查看时 panic |

## 电池耗尽

用电池时，电量计显示 0 % 之后手机还一直开着（2026-12-18：3.61 V 时显示 0 %，又过了 80 分钟才到 PMIC 自己的断电点 2.89 V）：没有任何东西让它关机。加 `lowbatt=1` 后，内核会先把它干净地关掉（`bsd/dev/hakios.lowbatt.c`）。`sysctl kern.hakios.lowbatt`：0 关，1 已就绪，2 正在关机。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `lowbatt=1` | 关 | 1（关） | 没有充电器时（读到 PMIC 的 USB 输入，而且是空的），电量计每分钟一次的读数连续 2 次是 0 %，或者电压连续 `lowbatt_reads` 次低于 `lowbatt_mv`，就开始干净关机：先写一行说明原因；关掉屏幕；结束所有进程，同步并卸载文件系统（保留的 HFS+ 数据卷正常关闭，闪存的缓存写回）——也就是内核的 `reboot_kernel(RB_HALT)`，「滑动来关机」最后也走到这里；然后走每次运行结束都走的退出路径让硬件安静下来，但不再把手机交回 loader，而是请固件执行 PSCI SYSTEM_OFF（被拒绝就用 SYSTEM_RESET；两个都被拒绝就像以前一样回 loader）。插着充电器、或者读不到充电器时都不计数，计数从头开始，所以插着线永远不会触发；只要有一次读数不低，那个计数就从头开始。开始后过了 `lowbatt_force_s` 秒系统还在：同步数据卷（最多 `var_save_ms`），强制走退出路径。在这台手机上 SYSTEM_OFF 可能变成重启（另一个高通移植，SM8450，见过：PMIC 保持着 bootloader 留下的复位方式，Android 关机前会先把它设成「关机」）；那样手机会启动 Android，Android 在 0 % 时会自己关机 | 2026-12-18 写；2026-12-22 在手机上配合 `lowbatt_test=1` 试过（满电，拔线）：插着线什么都不发生；拔线后第二次每分钟读数开始关机——关屏、结束进程、保留的数据盘写干净并卸载，约 2.5 秒后处理器停下，然后断电。默认关 |
| `lowbatt_mv=N` | 3400 | mV，3000–3800（3400），配合 `lowbatt=1` | 读数低于这个电压就算「低」 | 2026-12-18 写（分支 w18-lowbatt）；还没在手机上跑过。12-18 那次放电在断电前约 16 分钟过了 3.40 V |
| `lowbatt_reads=N` | 3 | 1–30（3），配合 `lowbatt=1` | 每分钟一次的读数要连续多少次低于 `lowbatt_mv` 才开始关机 | 2026-12-18 写（分支 w18-lowbatt）；还没在手机上跑过 |
| `lowbatt_force_s=S` | 60 | 秒，10–600（60），配合 `lowbatt=1` | 上限：关机开始 S 秒后系统还在，就强制走退出路径（光是内核自己等进程结束就可能要 26 秒） | 2026-12-18 写（分支 w18-lowbatt）；还没在手机上跑过 |
| `lowbatt_off=0` | 开 | 0（默认 1），配合 `lowbatt=1` | 同样的关机，只是最后像以前一样回到 loader，不断电：重新插上线后可以取回完整的日志。头几次启动用 | 2026-12-22 在手机上试过：关机后停在 loader，插回线后取到了日志 |
| `lowbatt_test=1` | 关 | 1，或 N ≥ 2 秒（关），配合 `lowbatt=1` | 测试用：开机 60 秒后（或 N 秒后）每次读数都当作 0 %、比 `lowbatt_mv` 低 100 mV，所以拔线后第二次（每分钟一次的）读数就开始关机。充电器照实际读：插着线什么也不会发生。用来在充满电的手机上把整条路试一遍 | 2026-12-22 在手机上试过：插着线的四次读数都没有触发；拔线后第二次读数开始关机 |

## 定位

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `gnss_seed_auth=S` | 30 | 秒（2026-11-26 起默认 30；0：和以前一样） | gnss_feed 最多等 S 秒，等定位服务打开后再给 Wi-Fi 粗定位的 bundle 授权；locationd 把授权收回时再授权，最多 5 次 | 以前 8 次开机有 7 次粗定位被拒；S=30 时，查过的每一次粗定位（±35 米）都送到了调制解调器。要和下面的 `gnss_seed_for` 一起用，不然调制解调器没定到位时定位服务会一直扫 Wi-Fi |
| `gnss_still=N` | 关 | 秒 | 手机没动时，gnss_feed 最多每 N 秒送一次定位；一动或者定位更准了马上送 | 还没测（室内没有 GNSS 定位） |
| `gnss_seed_for=S` | 120 | 秒（2026-11-26 起默认 120；0：和以前一样） | gnss_feed 最多请求 S 秒 Wi-Fi 粗定位，第一次送出后 20 秒就停 | 不开的话，它会一直要到调制解调器自己定到位。在室内可能永远定不到，定位服务就整个开机期间每 6 秒左右扫一次 Wi-Fi（20 分钟 182 次）。不开 `gnss_seed_auth` 也会这样，只要粗定位自己拿到了授权（一周的测试里 15 次开机有 4 次）。S=120 时粗定位照样送到，20 秒后扫描就停了（开头 6 次，之后 8 分钟一次没有） |

## NFC

手机的 NFC 芯片，I2C 上的 NXP SN100（`bsd/dev/hakios.nfc.c`；App：[NFC Reader](https://github.com/xiongnemo/ios-nfc-reader)）。2026-12-05 起 `nfc=2`
是内置默认值：每次开机读卡器都起来，只在有程序等卡时才打开射频场。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `nfc=N` | 2 | 0–2（2） | 0：驱动什么都不做（芯片保持 bootloader 留下的样子：通电、空闲、不开射频）。1：只做握手：VEN 先拉低再拉高，FIRM 保持低电平（从不进固件下载模式），CORE_RESET（保留配置）、CORE_INIT，每个包都记日志，然后关掉芯片。2：握手之后开读卡器：ISO-DEP 映射到 ISO-DEP 接口（只做读卡端，不模拟卡），以及 `/dev/hakios-nfc`（等卡、一次收发、放开、芯片信息：`bsd/sys/hakios.nfc.h`）；只在程序轮询时开射频；运行结束时关掉芯片 | run 005753（`nfc=1`）：NCI 2.0、NXP、SN100 B、固件 10.36，RF 接口有 Frame、ISO-DEP、NFC-DEP 和 NXP 自己的。run 022248（`nfc=2`）：开始轮询 24 ms 后激活一张银行卡，15 次收发约 0.36 秒。12-05：用 NFC Reader 读了银行卡（EMV）、ICOCA（FeliCa）、Opal 和 Myki（DESFire）、交通联合卡，不加任何 boot-arg（默认值） |
| `corenfc=0` | 开 | 0–1（1） | 给所有 App 用的 Core NFC：iOS nfcd 的替身（`corenfc_server`，任务 `com.hakios.corenfc`，用原来的 Mach 服务名按需启动）通过 `/dev/hakios-nfc` 应答 `NFCTagReaderSession`：ISO 7816 卡（选中 App 的 Info.plist 里卡片接受的第一个标识）和 FeliCa 卡，连接、发命令、结束。还没有：NDEF 会话、ISO 15693、读卡弹窗。`corenfc=0`：它直接退出，Core NFC 报告不能读卡 | 12-05：用 Core NFC 公开 API （`corenfc_probe`）读银行卡：拿到卡、SELECT PPSE（SW 9000），然后像 iPhone 上一样收到"Session invalidated by user"；FeliCa 卡：Read Without Encryption 读到 1 块。从此默认开启 |
| `nfc_poll_v=1` | 关 | 0–1（0） | 诊断用：也轮询 NFC-V（ISO 15693），只为在内核日志里看到这种卡，不读它 | 12-05：芯片接受四种技术的轮询 |
| `corenfc_ndef=1` | 关 | 1（关） | Core NFC 的 NDEF 读取会话（`NFCNDEFReaderSession`）：轮询 ISO-DEP A/B、FeliCa 和第 2 类标签（NTAG、MIFARE Ultralight），读出标签里的 NDEF 消息（第 2 类：CC 和 TLV；第 4 类：NDEF 应用；第 3 类：卡的第一个系统是 12FC 时）并像 nfcd 一样交给 App；回答 `readNDEF` / `queryNDEFStatus`（只读：状态为只读）；标签会话里第 2 类标签作为 `NFCMiFareTag`。不加时 NDEF 会话照旧被拒绝 | 2026-12-06 写好，还没在手机上跑过（标签格式在电脑上测过） |

## 红外（遥控发射）

手机顶部的红外灯，由串行引擎 QUP0 SE2 当作 SPI 发送端来驱动（`bsd/dev/hakios.ir.c`、`/dev/hakios-ir`、`bsd/sys/hakios.ir.h`；命令行工具：`irtool`）。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `ir=N` | 2 | 0–2（2026-12-25 起默认 2） | 0：驱动什么都不做（没有设备节点）。1：`/dev/hakios-ir` 只做探测和状态：探测读时钟投票、四个引脚、引擎、它的时钟源和 SMMU；唯一写的是读引擎所需的时钟投票，引擎自己的那一位按原样放回；发送被拒绝（EPERM）。2：也能发送：每一帧变成位流，由引擎自己的 DMA 发出，之后引脚、引擎的时钟投票和 SMMU 槽位都按原样放回。程序没请求之前不碰任何寄存器。`ir=3`（FIFO 加中断）还没写：按 1 处理，并在日志里说明 | 2026-12-25 手机上（内存开机）：`ir=1` 探测两次都是 step 1（SPI 固件、DMA 打开、19.2 MHz / 10、有空的 SMMU 匹配寄存器，时钟投票和引脚按原样放回）；`ir=2` 15 / 300 / 540 毫秒的帧实际用了 15,038-15,045 / 300,042-300,045 / 540,038 微秒，没有错误，用另一台手机的相机看到了红外灯闪（System Check 的红外页也能发）；没有 panic。电视有没有反应：还没试。电脑上：`devices/redmi-k40/tools/test-ir.py` |

## 系统

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `usbsh_fork=0` | 开 | 0（2026-12-23 起默认 1） | usbsh 的 TCP 端口（2323，电脑经 usbmux 或 Wi-Fi 进来的路）每个连接用一个单独的进程服务；对方已经走掉时，一次写入最多卡 60 秒。设成 0 就和以前一样一个接一个地服务：一个一直不结束的连接（程序没跑完、断开的消息没到）会挡住其他所有连接，内核几分钟里一直记 `connection -> 2323 refused (Operation timed out)` | 旧的方式在 2026-12-23 的 Yamanote Rush 测试里三次不再应答；新的方式当晚在一次图形检查和一整趟 Yamanote Rush 里一直应答（控制台、GPU 记录、着色器模块和绘制记录都取回来了） |
| `at_home=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 辅助触控的「主屏幕」当主屏幕键用：assistivetouchd 里的 `libhakios.at.dylib` 通过 `/dev/hakios-touch` 发按键。iOS 自己用的虚拟 HID 设备这个内核做不出来 | 设置 → 辅助触控 → 主屏幕能回到主屏幕了（以前没反应） |
| `dt_buttons=0` | 开 | 0–1（1，2026-12-05 起；引导程序那一行的参数） | 引导程序的设备树里加上和 iPhone X 一样的 `/buttons`（home-button-type 2）和带 `ttw-supported` 的 `multi-touch` 节点：MobileGestalt 的 HomeButtonType 为 2（侧边按钮，辅助功能里是「侧边按钮」页），DeviceSupportsTapToWake 为是（设置里的「轻点唤醒」）。`dt_buttons=0`：两个节点都不加，和以前一样 | 12-05（boot 234052）：MobileGestalt 的缓存重建后 HomeButtonType 2、DeviceSupportsTapToWake 1 |
| `disp_census=1` | 关 | 1（关） | 只读：面板睡眠后 1 秒和 30 秒时，显示引擎从那以后给它送了多少帧（没有面板的 TE 时引擎可能还是大约每 218 毫秒发一帧）。"awake" 那行总会打出一次唤醒用了多久 | 2026-12-06 写好，还没在手机上跑过 |
| `disp_off_ar=1` | 关 | 1（关） | 面板睡眠时关掉显示引擎的自动刷新（一个寄存器，`refresh_idle` 也写它），唤醒时在 display on 前一帧打开；引擎的其他部分都不关 | 2026-12-06 写好，还没在手机上跑过 |
| `lang=zh-Hans` | 关 | 语言标记：`zh-Hans`（中国大陆）、`zh-Hant`（台湾）、`zh-Hant-HK` 等（关） | iOS 开机用的语言。从内存启动时 /private/var 每次都是新的，在设置里选的语言重启后就没了；加了 `lang=`，开机的 init 会在 launchd 启动前写好 mobile 的 `.GlobalPreferences.plist`（`AppleLanguages`：这个语言，后面跟英语；`AppleLocale`）。文件已经存在时（保留的数据卷、恢复的 /private/var）里面是用户自己的选择，一律不动。系统镜像从 2026-12-07 起带英语和中文（简体、繁体）；别的语言要先把它的本地化放进镜像（`sysimage/select-system.py` 的 KEEP_LANG） | 2026-12-07 写好，当天就在手机上启动过：`lang=zh-Hans` 开机后 iOS 全是中文，设置和拼音键盘都是 |
| `airplane=1` | 关 | 0/1（0；`MODEM=1` 组装的包会写进 `boot/settings.txt`） | iOS 开机时是飞行模式，Wi-Fi 和蓝牙照开：蜂窝射频一直关着，直到在控制中心关掉飞行模式，之后它就是射频的开关。iOS 为此写的设置（com.apple.radios.plist 的 AirplaneMode、com.apple.wifi.plist 的 KeepWiFiPoweredAirplaneMode、设置的记录）只在不存在时于启动时写入，所以保留数据的卷会保留用户自己的选择 | 2026-12-08：开机飞行模式、Wi-Fi 和蓝牙开着；关掉飞行模式后射频上线（CommCenter） |
| `prox=1` | 关 | 1（关） | 距离感应：通过传感器 DSP 用 TCS3701 光线传感器的红外部分（K40 安卓自己的距离感应是超声波的，不用它）：内核的 `kern.hakios.prox`（只在 backboardd 要时打开），给 backboardd 的距离服务（通话时熄屏、口袋检测），轻点唤醒在有东西靠近时不唤醒。没有校准（传感器默认阈值） | 2026-12-06 写好，还没在手机上跑过（先看传感器 DSP 有没有列出距离部分） |
| `ca_metal=1` | 关 | 1（关） | 系统的合成器（backboardd 的 CoreAnimation）用本移植的 Metal 驱动画，不用 OpenGL ES；连续两次启动失败（崩溃或卡住 10 秒都算）后自动退回 OpenGL ES。在 backboardd 里还会：把 CoreAnimation 要的照片、视频 surface 当成一个 YCbCr 纹理来给（格式 500，见 `metal_ycbcr`）；回答 IOSurface 行对齐 64 字节、没有免复制的线性纹理、没有 raster order group；把设备对 CoreAnimation 各个问题的回答在日志里打一次，并且（2026-12-12 起）写一行它的着色器缓存在哪、是冷是热（backboardd 以 mobile 身份运行：`/var/mobile/Library/Caches/hakios-mesa`，只有保留数据卷时才是热的）。需要带 Metal 驱动编译的镜像。配合 `metal_stats=1`（2026-12-12 起），驱动每 2 秒的统计里还多一行 "stats: ca:"：按种类数的渲染管线（读帧缓冲的、2 个或 3 个以上颜色附件的），有 2 个 / 3 个以上颜色附件的渲染 pass 和其中带 memoryless 附件的，memoryless 纹理分到的内存，YCbCr 副本的转换次数和 CPU 时间，以及需要等待的 flush（次数、时间、最长的一次）——还没在手机上跑过。另外（2026-12-12，S2.1）还有纹理普查，每种形状只说一次（每类最多 96 条）："texture census: made"（纹理的 MTLPixelFormat、大小、存储模式、swizzle、用途），"texture census: upload"（CPU 写进纹理的字节，`-replaceRegion:` 和缓冲区到纹理的 blit：区域、行长、有多少个纹素不全为零、最大的字节）和 "texture census: draw"（管线的标签、图元类型、它采样的纹理、它的颜色附件）；pass 形状那一行也会标出哪个附件是 memoryless。原本是为了查 Metal 上 CoreAnimation 完全没画出来的 CAShapeLayer（当天找到了原因：线段按零像素宽光栅化，已直接修复）——还没在手机上跑过 | 2026-12-06、12-07 写好，还没在手机上跑过。电脑上：CoreAnimation 管线库里 451 个特化好的着色器全部能翻译，debug ir3 全部能编译；它的模块总共 590/596 能翻译 |
| `metal_ycbcr=1` | 关 | 0–1（关；`ca_metal=1` 时在 backboardd 里开） | 4:2:0 两平面的 surface（'420v'/'420f'：解码出来的照片，比如壁纸，还有视频、相机画面）被要成一个 `MTLPixelFormatYCBCR8_420_2P`（500）的 Metal 纹理时，给一个 RGB 副本：在 CPU 上从两个平面转换（用 surface 自己的 BT.601/709/2020 矩阵和范围），surface 内容变了就重新转换。苹果的 GPU 采样时自己转换，Adreno 做不到。不开时这个纹理被拒绝，这样的图层就是空的。`metal_ycbcr=0`：一律不给，`ca_metal=1` 时也不给。10 位和 4:4:4 的格式仍然拒绝 | 2026-12-07 写好，还没在手机上跑过。电脑上：转换结果和 ITU 彩条相差不超过 2，和浮点模型相差不超过 1 |
| `metal_gray_surfaces=1` | 关 | 0–1（关；2026-12-14 起配合 `ca_metal=1` 时默认开，`metal_gray_surfaces=0` 关掉） | CoreAnimation 合成器向 Metal 要的单平面灰度和 alpha surface，按它自己的对应关系给出：'LA08' 和 'LA88' 作 `MTLPixelFormatRG8Unorm`（30，灰度 + alpha），'L008' 作 R8Unorm（10），'L016' 作 R16Unorm（20），'A008' 作 A8Unorm（1）。不开时这样的纹理被拒绝（"no drawable: pixel format 30"），图层画出来没有图片：开 `ca_metal=1` 时辅助触控按钮中间的圆环不见了（那是一张 'LA08' 图片），SpringBoard 也有更多这样的 surface。OpenGL ES 合成器不受影响。默认关，因为这些格式以前从没在这里导入过 | 2026-12-13：在我们的手机上一次 `ca_metal=1` 启动丢了辅助触控的圆环（1,148 次拒绝）后写的；还没在手机上跑过 |
| `metal_memoryless=0` | 开 | 0（默认 1） | Metal 设备回答没有 memoryless 渲染目标（默认回答有，和苹果对这个 GPU 家族的表一样） | 2026-12-06 写好，还没在手机上跑过 |
| `metal_tile_unresolve=0` | 开 | 0（2026-12-23 起默认 1） | Metal：`metal_tile_unresolve=0` 回到 2026-12-23 之前的旧做法。在 GPU 分块（tile）里完成 resolve 的多重采样渲染 pass（resolve 默认走这条路）只写 resolve 纹理，pass 自己的多重采样纹理没有被写。按 Metal 的规定，只 resolve 不存（`MultisampleResolve`）之后这些采样是未定义的，但 Unity 的 URP 在这台设备上会在后面的 pass 里**加载**它们，就像立即渲染（immediate-mode）的 GPU 会保留它们一样。默认情况下，这样的纹理会记住它的 resolve 纹理；之后加载它、并且自己不在分块里 resolve 的 pass，先把 resolve 纹理复制回每一个采样（GPU 上一次 1 个采样 → N 个采样的 blit），然后照常执行。只处理 level 0、slice 0；控制台说一次（`metal_tile_unresolve=1: a WxH multisample texture loaded ...`）。Yamanote Rush 下雨时（Today's run）：它的不透明物体 pass（4x `RG11B10Float`）在分块里 resolve，接着天空 pass 和下雨 pass 加载这些采样，下雨 pass 还把湿地面的倒影**叠加**上去。没有这个修复时，旧采样里带着上一帧的倒影，一帧一帧累加到 inf/NaN：黑色斑块带白色发光边，原本该是驾驶室、铁轨和站台的地方是一片白雾。System Check `metal.msaa.reload` | 2026-12-23 在我们的手机上：开着它 Yamanote Rush 雨天画面正确（运行 202104：驾驶室、铁轨、倒影都对），不开就错（运行 195342、200213、201116；`metal_half_f32=2` 和 `metal_fd_debug=noubwc` 都改变不了）；按 owner 的规矩（“修好的那就应该是 default”）改为默认 |
| `metal_msaa_ubwc=1` | 关 | 1（2026-12-23 起默认不压缩） | `metal_msaa_ubwc=1` 让多重采样纹理重新压缩，和 2026-12-23 以前一样。默认情况下所有多重采样纹理（颜色和深度/模板）都不用 UBWC 压缩，仍然是分块（tiled）布局。在 Yamanote Rush 里，4 倍采样的 RG11B10Float 场景目标只要经过内存就变成噪点：用 `metal_tile_resolve=0`（每个 4 倍采样 pass 都先存进内存，再用 blit 做 resolve）时整个画面都是噪点，只看得出轮廓；同样的运行把 freedreno 的压缩全部关掉（`metal_fd_debug=noubwc`）画面就完全正确，帧率一样。默认的路上，少数经过内存的 4 倍采样 pass（加载 4 倍目标的那几个，在场景第一次开始时）正是游戏里出现细横条的地方。默认只对多重采样纹理关掉压缩 | 2026-12-22 在我们的手机上：开了它的 Yamanote Rush 没有横条，帧率略高；2026-12-23 图形门禁（gate 1223-000445）：没有退步；按 owner 的话（"修好的就应该是默认"）设为默认 |
| `metal_link_names=0` | 开 | 0（2026-12-23 起默认 1） | Metal：`metal_link_names=0` 让每个阶段按自己的顺序给 varying 编号，和 2026-12-23 以前一样。默认情况下渲染管线的顶点输出和片元输入按两个阶段给它们起的名字（`[[user(...)]]`）对接，和 Metal 一样。不开时每个阶段按自己声明的顺序给 varying 编号，所以片元阶段跳过某个顶点输出、或者换了顺序读，就会读错。Yamanote Rush：Unity 被 RectMask2D 裁剪的 UI（顶点阶段写 COLOR0、TEXCOORD0、TEXCOORD1、TEXCOORD2，片元阶段读 COLOR0、TEXCOORD0、TEXCOORD2）把世界坐标当成了裁剪遮罩，画出来 alpha 是 0：标题画面的开始按钮没有字，滚动的点阵屏和一个面板是空的。`metal_link_names=0` 时控制台会说出每个两个阶段对不上的管线（`metal: varyings by name: ...`，前四个，然后每到 2 的幂次说一次）；System Check `metal.varyings.names` | 2026-12-23 写好；2026-12-23 在我们的手机上（当时是 `metal_link_names=1`）：Yamanote Rush 的 Start Training 按钮文字和提示都回来了（owner 亲眼看到）；按 owner 的规矩设为默认 |
| `metal_max_samples=N` | 1/2/4 | 4（1、2、4 都支持） | Metal，测试用：`-supportsTextureSampleCount:` 对大于 N（1 或 2）的采样数回答不支持，这样按「告诉它的最高采样数」来选的应用（Unity 的 MSAA 设置）就会要更少的采样。只改这个回答；不问就直接建更多采样的纹理照样能建。为了 Yamanote Rush 的帧率：它 4 倍的场景 pass（RG11B10F + D32S8，每像素 36 字节）在 886x1918 下要把 tile 装 60 次，每帧大约 50 ms GPU 时间；2 倍大约 30 次，1 倍大约 15 次 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_heap_check=1` | 关 | 1（所有进程），或一个进程名（关） | Metal 诊断：驱动自己的小块内存前后加上保护字节，平时抽查，每次提交时全查；哪一块被人写过，就报一次它在哪里分配、最后一次完好是在哪个调用之后。只看字节，不改画面。它只看驱动自己的内存块，看不到编译库和应用的：2027-01-01 之前让 Yamanote Rush 闪退的错误在编译库里，它就没有报（应用那一侧由 System Check 的 `metal.bounds.*` 盯着） | 2027-01-01 在我们的手机上：Yamanote Rush 里每个进程查了 47 万次，没有错误；System Check `metal.heap.driver` |
| `metal_draw_phases=1` | 关 | 1（关） | Metal，诊断用：看一次绘制的处理器时间花在哪里。命令缓冲运行期间每 2 秒（开不开 metal_stats=1 都一样）打一行 `stats: draw phases:`，给出绘制次数和平均每次绘制的微秒数：驱动调用编译库之前自己做的部分（收集这次绘制的参数）、这次调用，以及库里面的各个阶段——管线第一次绘制等着色器编译完、绘制的检查、绑定检查、帧缓冲、固定状态（视口、混合、深度/模板、光栅化、裁剪框、着色器）、顶点缓冲区、各阶段的资源和常量缓冲区、着色器缓冲区/图像/采样视图/采样器、freedreno 的 `draw_vbo`、清除和其余部分——还有锁和调用本身另外花的时间。为了 Yamanote Rush 的帧率：metal_stats=1 显示库里每次绘制要 55–85 微秒，而每秒 60 帧只留出大约 20 微秒。它给编译库设置 HAKIOS_METAL_DRAW_PHASES=1；开着时每次绘制多读大约 20 次时钟 | 2026-12-23 写好；还没在手机上跑过 |
| `hkdrm_rd=NAME[,NAME]` | 关 | 进程名的一部分（关） | 诊断用，为了找出 GPU 卡死时停在哪个命令包：进程名包含其中某个 NAME 的进程（Yamanote Rush：`YamanoteRush`）每次向 GPU 提交，都写到它的 tmp 目录里，文件名 `hkrd-FENCE.rd`（freedreno 的 .rd 格式，Mesa 的 cffdump 和 crashdec 能读；FENCE 是内核给这次提交的编号，卡死报告里说的就是它），保留最后 64 个。里面有：提交的命令缓冲和它们指向的内容（间接缓冲、draw state 组），其中 CP_LOAD_STATE6 包从内存加载的东西（GPU 拿到的着色器、纹理和采样器描述符、常量），以及 2026-12-23 起包里直接给出的 UBO 描述符所指的缓冲，每个最多 1024 个 vec4（着色器用自己算的下标读的东西：URP 的 urp_ZBins 和 urp_Tiles）；没有顶点、索引和纹理数据。等 GPU 的等待超过一秒还超时（核心卡住了）时，被等的那个编号之前 32 个编号的已保留文件会重写一份 `hkrd-FENCE-late.rd`，每段都按当时内存里的样子重新读：GPU 正在读的东西，和交给它时的东西放在一起（rd-diff.py 逐段比较）。每次提交都要写一个文件，所以会变慢 | 2026-12-23 手机上：Yamanote Rush 的卡死，第 041111、051445 和 060424 轮（最后一轮里卡住的那次提交，urp_ZBins 的头全部正常）；late 文件 2026-12-23 写好，还没在手机上跑过（工作目录里的工具：rd-decode.py、rd-draws.py、rd-peek.py、rd-ubos.py、rd-zbins.py、rd-diff.py） |
| `metal_packed16_high=1` | 关 | 1（关） | Metal 的四个 16 位打包颜色格式（`B5G6R5Unorm` 40、`A1BGR5Unorm` 41、`ABGR4Unorm` 42、`BGR5A1Unorm` 43）按 2026-12-22 以前的方式提供：红和蓝互换位置。从那天起默认是苹果的排列——`B5G6R5Unorm` 的蓝在低位，和 MoltenVK 对这些格式的对应、Apple M4 实际存下的字一致——Apple 地图的卫星图块需要这样（[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11)：图块里红蓝互换了）。用于对比：如果用 `ca_metal=1` 画出来的主屏幕（它的合成器会画进 `BGR5A1Unorm` 纹理）红蓝互换了，这个参数把四个格式都换回旧表 | 2026-12-22 写好；PC：`air_metal_test --pixel-formats` 34 项全过，其中四项是 Apple M4 清屏时存下的字；还没在手机上跑过 |
| `metal_memoryless_pool=1` | 关 | 1（关） | Metal：一个 memoryless 纹理释放时，它的内存留下来，给下一个同样形状（格式、尺寸、采样数、用途）的 memoryless 纹理用，而不是再向库（Mesa）要一个新纹理——最多留 4 个、256 MB，2 秒没人用就放掉，内存紧张时立刻全部放掉。Apple 地图一遍又一遍地新建 memoryless 的 4 倍多重采样 1125x2436 颜色目标和深度/模板目标，在苹果的 GPU 上不花什么，在这里每次都是一个新纹理（光颜色那个就约 42 MB 内存）：`stats: ca:` 行里的 "memoryless textures given memory so far"——这是累计交出去的内存，不是当前占用的，也不是内核新分配的（大部分由 Mesa 的 buffer 缓存再交出去；内核新分配多少看它的 `HakiosGPU: buffers` 行）——几分钟里从 2,927 MB 涨到 141,472 MB（[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11)）。开了以后，最早的几个释放之后这个累计数就不再涨；`metal_stats=1` 时多一行 `stats: memoryless pool:`（多少个用了留下的内存、少分配了多少 MB、池里现在留着什么） | 2026-12-22 写好；2026-12-24 手机上（Apple 地图，9 分钟，标准地图和卫星图都看了，`metal_stats=1`）：按设计工作——累计数从 132 MB 涨到 2,724 MB（没有这个池时、在早一点的版本上，同样 9 分钟从 2,013 MB 涨到 86,985 MB，而且画得更少），2,952 个纹理用了留下的内存，两种地图都画得对。但内核的 `HakiosGPU: buffers` 行显示，开不开它内核新分配的 buffer 一样多（9 分钟里 711 个对 675 个，所有程序合计），地图每个 buffer 的耗时也没有变好（encode 7.0 对 6.7 毫秒，GPU 4.6 对 4.9 毫秒）：Mesa 的 buffer 缓存本来就在重复使用这些内存。保持关闭：量得到的东西没有一项变好。在这块 GPU 上 memoryless 纹理本来就需要真内存（见 `metal_ds_real`） |
| `metal_ds_real=0` | 开 | 0（2026-12-23 起默认 1）；`metal_ds_real=1` 和 `metal_tile_depth=0`（旧名字）就是默认 | Metal：`metal_ds_real=0` 让 memoryless 的多重采样深度/模板纹理回到 2026-11-17 到 2026-12-23 之间的做法：一张单采样纹理只在 GPU 的 tile 里当 4 个采样用（全屏 4 倍的那种 13.7 MB 而不是 55 MB）。默认情况下这种纹理（Apple 地图的 4 倍 `Depth32Float_Stencil8`、Flutter 的裁剪）拿到一张真正存下全部采样的纹理，和 2026-11-17 以前一样。只活在 tile 里的那种，在 freedreno 中途结束这个 pass 的 batch、下一个 batch 从单采样内存把它读回来时，没有地方存它的采样，也没有地方存它单独的模板平面；System Check 的 `metal.stencil.levels` 有两种方式能让驱动这样切开 pass。颜色附件照旧在 tile 里 resolve。是卫星图块透过模板显示出来这个问题的候选修复（[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11)） | 2026-12-22 写好；2026-12-23 在我们的手机上（和 `metal_zero_new=1`、`metal_stencil_twoface=1` 一起）：System Check 47 的 `metal.stencil.levels` 通过；按 owner 的规矩（"修好的就应该是默认"）设为默认 |
| `metal_zero_new=0` | 开 | 0（2026-12-23 起默认 1） | Metal：`metal_zero_new=0` 让新建的纹理和缓冲照它们的内存原样交出去，和 2026-12-23 以前一样。默认情况下它们在第一次写入之前读出来是零，和苹果的一样（metal2vulkan 实测）。我们这边拿到的内存可能是 freedreno 的缓冲缓存或内核留着的缓冲（`gpu_keep`）给上一个使用者用过的，里面还是它的内容；只有内核新给的内存是清零的。`-newTextureWithDescriptor:` 新建的每张纹理在建好时由 GPU 清零（Gallium 的 `clear_texture`：2D 引擎，每个 mip 层级单独提交一次；多重采样的用 u_blitter 的清除绘制；压缩格式通过映射清零），`-newBufferWithLength:` 的每个缓冲由处理器清零。不管：memoryless 纹理（谁也不能读它）、建在 IOSurface 或缓冲上的纹理、`metal_nocopy=1` 的免拷贝缓冲（调用者自己的内存页）、`-newBufferWithBytes:`（马上就填满）。代价是每张新纹理每个 mip 层级一次 GPU 提交。是游戏开场时出现错误条纹这个问题的候选修复（[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11)）；System Check `metal.fresh.contents` | 2026-12-22 写好；2026-12-23 在我们的手机上（当时是 `metal_zero_new=1`）：System Check 47 的 `metal.fresh.contents` 通过；按 owner 的规矩设为默认 |
| `metal_stencil_clamp=0` | 开 | 0（默认 1，2026-12-22 起） | Metal：大于 255 的模板参考值只取低 8 位，和 2026-12-22 以前一样（259 变成 3）。默认是截到 255，和苹果的 Metal 一样（metal2vulkan 实测）：259 在比较和替换时都当 255。System Check `metal.stencil.ref` | 2026-12-22 写好（截到 255 是直接修 bug，默认开）；2026-12-23 在我们的手机上：System Check 47 的 `metal.stencil.ref` 通过 |
| `metal_stencil_twoface=0` | 开 | 0（2026-12-23 起默认 1） | Metal：`metal_stencil_twoface=0` 回到 2026-12-23 以前：只有两面的描述不同才给背面单独的模板状态，而 fd6 只在那时才让背面用自己的参考值，所以同一个描述配两个参考值画时，背面按正面的参考值比较。默认情况下只要开了模板测试，背面的模板状态也一直开着，这样背面的三角形总是和这次绘制的背面参考值比较（`-setStencilFrontReferenceValue:backReferenceValue:`），和 turnip 以及别的 Metal 转译层一样两面都设。Metal 的正面默认是顺时针，除非 `-setFrontFacingWinding:` 另说；编码器照这个规则走。System Check `metal.stencil.ref`、`metal.apple.stencil.refs` | 2026-12-22 写好；2026-12-23 在我们的手机上（当时是 `metal_stencil_twoface=1`）：System Check 47 的 `metal.stencil.ref` 和 `metal.apple.stencil.refs` 通过；按 owner 的规矩设为默认 |
| `metal_gmem_ccu=0` | 开 | 0（2026-12-23 起默认 1） | Metal：`metal_gmem_ccu=0` 让 freedreno 的 bin 重新可以占满整个 GMEM（2026-12-23 以前的做法）。默认情况下 a6xx 的 bin 到 CCU 颜色缓存的起点为止（`tools/mesa/metal/fd6-gmem-ccu.patch`，`HAKIOS_FD_GMEM_CCU`）：占满 GMEM 的 bin 最后 48 KB 正好压在这块缓存底下，而 2D 引擎在 resolve 没有 event blit 的格式（R11G11B10_FLOAT）时就经过这块缓存写。Yamanote Rush 的第二个 4 倍场景 pass（886x1918，只有颜色）用的是 192x384 的 bin，正好 1,179,648 字节，每个 bin 的最后 16 行变成别处像素的 16x4 小块：就是开头几秒的横条，游戏的动态分辨率降到 673x1458 以后就没了。turnip 也是这样让 bin 避开这块缓存 | 2026-12-23 按横条所在的行写的（那个 pass 在 886x1918 和 779x1688 时每个 bin 的边，按游戏采样时的上下翻转）；2026-12-23 手机第 051445 轮：开着它玩 Yamanote Rush，开头 17 秒的 7 张截图没有一条横条（之前每一轮在 2-6 秒都有） |
| `metal_fbread_samples=0` | 开 | 0（默认 1，2026-12-24 起） | Metal：`metal_fbread_samples=0` 让分块渲染的 pass 里的帧缓冲读取（片段函数读 `[[color(n)]]`）回到 2026-12-24 以前的做法，把 memoryless 的多重采样颜色附件当 1 个采样来读。这种附件在存储时 resolve，实际是一个 4 倍的 surface 盖在 1 倍的 resolve 纹理上（在分块里 resolve），而 freedreno 给这次读取写的描述符（`patch_fb_read_gmem`）用的是那张纹理的采样数：数据是 4 倍的，描述符却说 1 个采样，所以每次读取都读到这个 bin 里错误的位置。默认改成用 bin 里实际存的采样数（`tools/mesa/metal/fd6-fbread-msrtt.patch`，`HAKIOS_FD_FBREAD_SAMPLES`）。Apple 地图的卫星图就画在这样的 pass 里（1125x2436，4 倍，带深度/模板，有 3 个读帧缓冲的 pipeline：`metal_fd_trace=1`），结果整块三角形显示成粗糙、放大的影像，道路变成一层半透明的雾（issue #11） | 2026-12-24 根据地图在 `metal_fd_trace=1` 下的记录写的（批次 `gmem_reason 0x26`：深度、模板、帧缓冲读取）；2026-12-24 手机上：System Check 60 的 `metal.maps.satellite`（按地图的 pass 画同一个场景，8 种画法）开着它每种都对，`=0` 时在 6 种 4 倍读帧缓冲的画法里出错，和修之前一样；Apple 地图的卫星图在 4 倍下画出来和所有纹理强制 1 个采样时（一个测试版本）一样：道路完整，没有粗糙的三角形 |
| `metal_fd_magic=名字=值[:名字=值...]`、`metal_fd_regs=0x寄存器=值[:0x寄存器=值...]` | 关 | （关） | Metal，查 GPU 卡死用的测试开关：`metal_fd_magic` 按名字替换 freedreno 里 GPU 的一些"magic"寄存器值（`PC_POWER_CNTL`、`PC_MODE_CNTL`、`VPC_DBG_ECO_CNTL`、`SP_DBG_ECO_CNTL`、`HLSQ_DBG_ECO_CNTL`、`SP_CHICKEN_BITS` 等，这些值抄自高通的驱动，大多不知道含义）；`metal_fd_regs` 在每个命令流的固定状态最后写最多 16 个 GPU 寄存器（偏移按 Mesa 的 a6xx.xml）。每个被替换的值都会写到控制台。写错的值可能让 GPU 卡死（内核会把它复位）。为 Yamanote Rush 的卡死而写（A650 图元流里顶点和片段互相等待），不用重新编译就能试寄存器的值 | 2026-12-24 在手机上跑过（Yamanote Rush，每次 30-50 分钟）：替换的值会显示在控制台；`PC_MODE_CNTL=0xf`（50 分钟 0 次卡死，之后设成默认 17 分钟卡 2 次）和 `PC_MODE_CNTL=0x9f`（30 分钟卡 1 次）都没止住卡死 |
| `metal_loop_cap=N` | 关 | N 圈，1 = 1024（关） | Metal，诊断用：着色器的每个循环一共转满 N 圈就退出（每次调用一个计数器，所以嵌套的循环也会一起退出；`HAKIOS_AIR_LOOP_CAP`，air_finalize.c）。被截断的像素画面是错的，但这一帧能画完，不会把 GPU 卡死。为 Yamanote Rush 的卡死而写：它的卡死报告（RBBM_STATUS 0xe59485 / 0xe594a5）里着色器处理器忙，纹理单元、UCHE 和内存都闲着——是一个不碰内存的着色器在空转——而 URP 的 Forward+ 光源循环（两个 YR/Toon 变体里都有）只有读到正常的 zbin 头才会结束。编译器能证明圈数小于 N 的循环不加检查 | 2026-12-23 写好（电脑上的 ir3_compiler：YR/Toon 8487 -> 8517 条指令，2 处检查）；2026-12-23 手机上（lcap2 轮，Yamanote Rush 停在车站）：照样卡死，卡在命令流里和不开时一样的位置——卡死不是一个转不完的着色器循环 |
| `metal_draw_mark=1` | 关 | 1（关） | Metal，诊断用：每个绘制离开渲染后端时，GPU 把它的标记（freedreno 的批次号和绘制号）写进上下文控制缓冲区的一个字（RB_DONE_TS；`HAKIOS_FD_DRAW_MARK`，tools/mesa/metal/fd6-draw-mark.patch），所以这个字停在最后一个画完的绘制上。配合 `hkdrm_rd=NAME`，这个字会存进捕获文件，并在 GPU 卡住时的 late 副本里重新读一次：它后面的那个绘制就是 GPU 卡住的那个。每个绘制一个事件，每个 bin 都重放 | 2026-12-23 写好（补丁和整套补丁一起打到 Mesa 25.0.7 上，电脑上编译过 fd6_draw.cc）；还没在手机上跑过 |
| `metal_pred_max=N` | 关 | N 条 NIR 指令（关） | Metal，速度：分支条件因像素而异的叶子 `if`，某一臂超过 N 条指令时用跳转绕过，不再谓词化（`tools/mesa/metal/ir3-wide-if-branch.patch`，`HAKIOS_IR3_PRED_MAX`，只在 Metal 进程里设）。ir3 会把这种分支臂全部谓词化，于是每个 wave 不管条件如何都要把它执行一遍；用跳转的话，wave 里没有一个线程走这条臂时就整段跳过——条件只在网格之间变化时通常就是这样。Yamanote Rush 的 YR/Toon 片元着色器 8,487 个槽里有 2,344 个是每个像素都这样执行的；取 16 时剩 124 个（主路径最短 1,361 -> 1,051 个槽）。两种方式结果相同 | 2026-12-23 写好（电脑上的 ir3_compiler：YR/Toon 8487 -> 8344 条指令）；还没在手机上跑过 |
| `metal_half_f32=1` | 关 | 1 或 2（关） | Metal，速度：着色器里的 half 运算改用 32 位做，数值一路传下去时 half 和 float 之间的转换就没了（`tools/mesa/metal/air/air_finalize.c` 的 `half_f32`，`HAKIOS_AIR_HALF_F32`）。Unity 的着色器两种混用，每次换类型在这里都是一条单独的指令（`cov`）：Yamanote Rush 的 YR/Toon 片元着色器 8,487 条里有 589 条。1：从 float 被截成 half 的地方开始；2：half 的纹理读取和片元输入也算（改成读 32 位）。只读、只算、只写 half 的着色器保持原样。Metal 里 half 只是精度下限，所以结果的最后几位可能不同 | 2026-12-23 写好（电脑上的 ir3_compiler，游戏的 67 个模块：取 2 时 37,593 -> 36,297 条指令，YR/Toon 8,487 -> 8,199，e611c23b 1,538 -> 1,343）；还没在手机上跑过 |
| `metal_flat_fs=N` | 关 | NIR 指令数（关） | Metal 测试用，画面故意是错的：NIR 指令超过 N 条的片元着色程序只写一种灰色，什么都不算（`tools/mesa/metal/air/air_finalize.c` 的 `flat_fs`，`HAKIOS_AIR_FLAT_FS`）。这时一趟绘制剩下的时间就是几何和分块的，差值就是着色程序的。对 Yamanote Rush，`metal_flat_fs=4000` 只换掉 YR/Toon 的（20,377 条） | 2027-01-02 写好，还没在真机上跑过 |
| `metal_ds_blit=0` | 开 | 0（默认开） | Metal：blit 编码器在深度/模板纹理和缓冲之间复制深度和模板，一次一个分量（aspect），用 Metal 的排列——深度每个 texel 一个 4 字节浮点数（`Depth16Unorm` 是 2 字节），模板每个 texel 1 字节。`Depth32Float_Stencil8` 由复制的选项决定复制哪个（`MTLBlitOptionDepthFromDepthStencil` 1、`MTLBlitOptionStencilFromDepthStencil` 2；两个都没给的复制不做，控制台说一次，Metal 的校验层也会拦下它）；`Depth32Float`、`Depth16Unorm`、`Stencil8` 只有一个分量（作为渲染目标的 `Stencil8` 底下是 `Depth32Float_Stencil8`，复制的是它的模板）。不开时选项被丢掉，这些复制走 texel 读写，而 texel 读写拒绝深度/模板纹理：什么也没写，缓冲保持原样（System Check 47 的 `metal.apple.ds.copy` 和 `metal.apple.stencil.masks` 读回的是它们自己填的 0xEE）。这些格式的纹理到纹理复制本来就由 GPU 做（freedreno 的深度/模板 blit 两个平面都搬）；开了以后，`metal_gpu_t2t=0` 时处理器那条路也按分量复制，不再拒绝这个格式。`metal_ds_blit=0` 恢复以前丢掉选项的做法 | 手机 2026-12-23（System Check 49，night4）：开着时 `metal.apple.ds.copy` 通过，不开时失败（32 个 texel 全错）；开着跑的图形关卡没有基线之外的失败 -> **默认** |
| `metal_ubwc_clear=1` | 关 | 1（关） | Metal：用 UBWC 压缩的新纹理在建好时就清掉压缩标志，而不是等到 GPU 第一次写它。freedreno（25.0.7）本来就会在第一个写这个新压缩纹理的 batch 之前清掉标志——在那个 batch 的 tile 加载之前，所以加载新纹理的 pass 没问题。没写过就先读（采样、`-getBytes:`、从它复制）就不行了：读到的是内存上一个使用者留下的标志。开了以后，驱动在纹理建好时写它一次——GPU 的 2D 引擎把第一个 texel 写成零，一次提交——freedreno 为这次写清掉标志。只对 GPU 报告为压缩的纹理；从不碰 IOSurface 导入的纹理。`metal_zero_new`（默认开）会把每张新纹理整个清零，标志也在内，所以这个参数在 `metal_zero_new=0` 时才有用 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_split_zs=0` | 开 | 0–1（2026-12-26 起默认 1） | Metal：深度附件和模板附件是两张纹理（`Depth32Float` + `Stencil8`）的渲染 pass 也能画。Gallium 的帧缓冲只有一个深度/模板面，所以驱动把这种 pass 画进一个合在一起的 `Depth32Float_Stencil8` 目标（Stencil8 纹理自己有没用到的深度平面时就借它，没有就建一张临时纹理），pass 结束时按各自的 store action 把两个分量分别复制回去，resolve 也一样（`rwa_split_zs_begin` / `rwa_split_zs_finish`，模板字节用 tools/mesa/metal/air-metal.patch 里的一个 freedreno 辅助函数）。`metal_split_zs=0`：这种 pass 两个附件都不画，`Depth32Float` + `Stencil8` 的管线被拒绝，和 2026-12-26 以前一样，也就是 issue #19 里的黑屏或青色屏（Subway Surfers、Temple Run、Hungry Shark）。补丁是 @ShouChenICU 写的（issue #19） | 报告人在 K40 上玩了这三个游戏；我们的手机 2026-12-26（内存，System Check build 74）：开着时 `metal.depth.split` PASS（Metal 134 / 0 / 4、GPU 84 / 0、Pixels 444 / 0 / 15，没有 GPU 卡死），关掉时 FAIL（管线被拒绝，和游戏一样）；之后按 owner 一直以来的话（"修好的就是默认"）改成默认开 |
| `metal_plugin=0` / `metal_plugin=1` | 仅地图开 | 0 / 1（2026-12-24 起默认开，只给苹果地图） | 让苹果自己的 Metal 自己找到本移植的 Metal 驱动。内核的图形加速器服务（"sgx"，`IOAcceleratorES`）报出一个 Metal 插件的名字（`MetalPluginName` AliothMetal，`MetalPluginClassName` AliothMetalPlugin），之后每个向 Metal 要设备的进程，`MTLCreateSystemDefaultDevice()` 都会打开 `/System/Library/Extensions/AliothMetal.bundle`（指向 `/redwood/lib/AliothMetal.bundle` 的链接）。这个 bundle 里的小类按进程决定。默认情况下（2026-12-24 起，苹果地图重新放进系统镜像的那天）只把设备给默认就给的程序——苹果地图（`Maps`）——和 `metal_procs=` 里点名的程序；应用照旧用它们自己的库注册的设备。设成 `metal_plugin=1`（2026-12-13 到 12-24 的方式），平常规则允许的应用（`metal_apps=`、`/redwood/etc/metal-apps`、`metal_flutter=1`；带 `mrui_metal=1` 时的 MediaRemoteUI）也通过 Metal 拿到设备。设成 `metal_plugin=0`，内核不报插件名，Metal 自己找不到设备，和 2026-12-24 以前一样（这时苹果地图什么也画不出来）。其他进程都拿不到设备。backboardd 永远不给：内核对它隐藏这两个名字，bundle 在里面也会拒绝，所以合成器继续用 OpenGL ES；`ca_metal=1` 仍走它自己的注册方式（失败计数、卡死看门狗）。除非 `metal_procs=` 点名 SpringBoard，内核对 SpringBoard 也隐藏这两个名字，bundle 在里面根本不会加载。System Check 的 `metal.services` 测的就是这个名字。每个来要设备的进程在控制台上说一次 `aliothmetal-plugin[进程名 PID]: allowed` 或 `declined` 以及原因。需要带 Metal 驱动编译的 root（METAL=1），以及 2026-12-13 之后做的系统镜像（`SYSTEM=1` 做一次：链接在系统镜像里） | 2026-12-13 写好；2026-12-24 手机上用 `metal_plugin=1 metal_procs=Maps` 和带苹果地图的系统镜像：地图用本移植的驱动画，没有 SIM 也能通过 Wi-Fi 加载地图，标准地图和卫星视图都画得对（issue #11）；同一天的默认设置（不加 metal_plugin= 也不加 metal_procs=，带地图的系统镜像）：「aliothmetal-plugin[Maps ...]: allowed, Maps is one of the programs given the device by default」，标准地图画得对；这个版本的图形 gate：没有退步，System Check 的 `metal.services` 第一次通过（加速器报出了插件名） |
| `metal_procs=NAME,NAME` | Maps | 程序名（2026-12-24 起默认：`Maps`） | 这些系统程序也通过 Metal 自己的发现机制拿到本移植的 Metal 设备（可执行文件名，比如 `MediaRemoteUI`；也可以写在 `/redwood/etc/metal-procs`，一行一个），另外苹果地图默认就给（`metal_plugin=0`：一个都不给）。应用扩展和小组件只有点名才给；SpringBoard 只有在这个启动参数里点名才给（内核只读启动参数，不读那个文件）；`backboardd` 点名也不给。被点名的程序会加载驱动和 Mesa，它的 Core Image、Vision 之类就改用 GPU：一次只点一个 | 2026-12-13 写好；2026-12-24 手机上：`metal_procs=Maps` 让苹果地图拿到了设备（见 `metal_plugin`）；别的程序没试过 |
| `ca_metal_watchdog=S` | 关 | 1–120 秒（关）；配合 `ca_metal=1` | Metal 上的合成器的一帧（CoreAnimation 的 `render_update`）S 秒还没返回，就结束 backboardd，让一帧里任何地方的卡死都算作 `ca_metal=1` 的一次失败（驱动自己的 10 秒上限只管每次 flush 时的那一次等待）。结束之前在日志里写下渲染线程的地址和调用它的各层；开着时每 60 秒一行，写这段时间跑了多少帧、最长的一帧多久。只在 Metal 驱动已经在 backboardd 里注册了设备时才起作用：OpenGL ES 的合成器从不被盯 | 2026-12-12 写好，能编译；还没在手机上跑过 |
| `ca_frames=1` | 关 | `1`（关） | 给窗口服务器的每一帧计时（CoreAnimation 的 `render_update`），不管是哪个渲染器画的——OpenGL ES，或者配合 `ca_metal=1` 的 Metal；有帧的每 10 秒写一行：多少帧，其中超过 8.3、16.7、33.3、100 毫秒的各多少，总耗时和最长的一帧，以及相邻两帧开始的间隔是几个 120 Hz 刷新周期（1、2、3、4、更多：合成器是每次刷新都画，还是跳过了一些），以及显示那一侧：问了几次它是否准备好接收一帧、几次回答没有（帧缓冲全在用）、被忽略的更新数，以及 begin_update 和 finish_update（交换）花的时间）（`hakios: ca_frames=1 (Metal): ...`）。用同一种方法给两种渲染器的合成器卡顿一个数字（2026-12-13：Metal 下锁屏卡顿）。在 Metal 上，超过 100 毫秒的一帧还会由 Metal 驱动单独写一行（`ca_frames: a frame of N ms -- in it: ...`，最多 60 行）：这一帧里的 command buffer、绘制、flush、等待和新建的 pipeline（这些要配合 `metal_stats=1`），以及新建的纹理（大小和耗时）、IOSurface 上的纹理、处理器写入的纹素和 YCbCr 拷贝，以及（配合 `metal_stats=1`）Metal 自己生成函数花的时间（`-newFunctionWithName:(constantValues:)`、`-newFunctionWithDescriptor:`、`-bitcodeData`；超过 20 毫秒的还会带名字单独写一行）——卡顿的时间花在哪里。只测量，不改变任何东西。 | |
| `metal_fncache_keep=1` | 关 | `1`（关） | 在这个 Metal 驱动所在的进程里，让 Apple 自己的「特化 Metal 函数」缓存跨重启保留（`FS_CACHE_REUSE_ON_REBOOT=1`，只在该进程内设置）。Metal 上的 CoreAnimation 合成器（`ca_metal=1`）用函数常量请求它的着色器变体；Metal 没缓存过的每个变体都要在渲染线程上向 MTLCompilerService 请求一次，在 K40 上要 21–52 毫秒——这就是界面第一次打开时合成器大部分的长帧（`ca_frames=1`）。对 backboardd 这样 `com.apple.*` 的程序，除非设置了这个变量，Apple 的缓存文件每次开机都会被丢掉。从第二次开机起生效，需要保留的 `/private/var`（`var_hfs=`）。 | |
| `metal_fnconst_fold=1` | 关 | `1`、`2`（关） | 在这个 Metal 驱动所在的进程里，由驱动自己折叠函数常量：带函数常量值向 Metal 请求函数时（`-newFunctionWithDescriptor:error:`、`-newFunctionWithName:constantValues:error:`），驱动返回 Metal 的基础函数和设定的值；用它建管线时，这些值交给移植自己的 AIR 翻译折叠进去——按 Metal 特化后的样子翻译这个函数：常量去掉的参数、varying、顶点属性和输出一律去掉（两个阶段按 varying 的槽位连接），常量排除的代码不翻译；两个阶段的 varying 对不上的管线改用 Metal 自己的特化。于是不再为每个变体向 MTLCompilerService 发同步请求——Metal 上的 CoreAnimation 合成器（`ca_metal=1`）在渲染线程上每个要 21–52 毫秒，是界面第一次打开时大部分的长帧（`ca_frames=1`）——第一次开机和从没见过的变体也一样（`metal_fncache_keep=1` 只从第二次开机起有用）。驱动不折叠的地方仍用 Metal 自己的特化：必需的常量没设、驱动不折叠的常量类型（`1` 时任何向量——CoreAnimation 的颜色操作码是 `uchar3`；`2` 也折叠 8 字节以内的向量）、描述符要的不只是名字和值，或者 AIR 翻译带着这些值拒绝了某个阶段（这时在建管线时再向 Metal 请求）。每种原因在日志里只说一次，前 24 次折叠连同按名字列出的值一起说（`metal_fnconst_fold: fold N values ...`）；有 `metal_stats=1` 时 2 秒窗口里多一行 "stats: fnconst:"（折叠的函数、用折叠常量建的管线、按原因分的走 Metal 自己路径的次数、被拒的阶段），Metal 的函数计时显示剩下的时间。 | |
| `ca_metal_ycbcr=plane` | plane | `plane`（2026-12-14 起配合 `ca_metal=1` 时为默认；`ca_metal_ycbcr=copy` = 和以前一样在处理器上转成 RGBA8 拷贝） | Metal 上的 CoreAnimation 把 4:2:0 两平面的 surface（'420v'/'420f'：壁纸、视频、相机画面）当成两个纹理（亮度和色度）来取，在它自己的着色器里转成 RGB——不再当成一个 `MTLPixelFormatYCBCR8_420_2P`（500）纹理：这个 GPU 采样不了 500，驱动只能给一个在 CPU 上转换的 RGB 副本，surface 每来一帧新画面就转一次（`metal_ycbcr`）。做法是在 backboardd 里 CoreAnimation 的 Metal 上下文建好后，把它 Metal 限制字里的一位（0x4）清掉（iOS 16.5 20F66 的地址，逐个核对过；对不上就不动，并在日志里说明） | 2026-12-12 写好，能编译；还没在手机上跑过 |
| `ca_metal_drill=crash` | 关 | `crash`、`hang`、`waithang`（关）；配合 `ca_metal=1` | 演练：故意让 Metal 上的合成器失败，在信任 `ca_metal=1` 的退回机制之前先亲眼看它管用——应该看到的（还没看到过）：两次短暂黑屏启动，然后是 OpenGL ES 画的主屏幕和一行 "NOT registered"。`crash`：backboardd 在 Metal 上的第 10 个命令缓冲时结束。`hang`：它第一次要等待的 flush 永远不返回——这正是 `ca_metal_watchdog` 要管的；如果 30 秒后 backboardd 还在跑，演练自己结束它，并在日志里说看门狗没管住。`waithang`：它第一次要等待的 flush 去等一个从没发出的缓冲，由驱动自己的 10 秒上限结束它。只在设备已注册时起作用：遇到两次失败记录的那次启动不受影响。只在有人在手机旁时用 | 2026-12-12 写好，能编译；还没在手机上跑过 |
| `pb_store=1` | 开 | 1（2026-11-26 起默认 1；0：和以前一样） | 让 PosterBoard 的壁纸存储用自己的目录：内存启动时 PosterBoard 没有容器，它的存储位置是共享的 `Application Support`，重置存储时会把别的服务放在那里的东西一起删掉，其中就有 ScreenTimeAgent 用的远程管理数据库（PosterBoard 里的 `libhakios.pb.dylib`，来自上游的 `umi_posterboard.m`） | 同一个 root 上 ScreenTimeAgent 的 "Can't create coordinator" 从 14 次变成 0 次；它的数据库和 PosterBoard 自己的目录都还在；屏幕使用时间能打开；壁纸照旧 |
| `lsd_hrn=0` | 开 | 0（12-03 起默认开，owner 定的） | 剪贴板和「供应商标识符」不再永远卡死。应用一拿到键盘就去问 pasted，pasted 向 lsd 要供应商标识符，lsd 先要向 MobileActivation 读激活记录（`+[LSHRNSupport deviceConfiguredForHRN]`）——而 mobileactivationd 在本移植上每十秒崩一次，从不回答，于是 lsd 发标识符的队列、pasted 和后面所有的应用都一直等下去（输入框里键盘打不了字、剪贴板坏掉、启动时读 `identifierForVendor` 的应用和游戏卡住）。lsd 里的 `libhakios.lsd.dylib` 像普通设备一样回答这个 HRN 检查（否），不去读激活记录；激活本身完全不碰 | 12-03（run 010908）：用调试器一路查到 IPA Installer -> pasted -> lsd -> mobileactivationd；加上之后（run 013512）网址输入框能打字，Terraria 能打开，剪贴板能粘贴 |
| `mad_fast=0` | 开 | 0（12-03 起默认开，owner 定的） | apsd（推送服务）启动时不再永远等下去：它向 mobileactivationd 要 MobileActivation 的设备身份和激活记录，而 mobileactivationd 在本移植上从不回答，所有要和 apsd 说话的程序也跟着等——fileproviderd 的提供者（「我的 iPhone」）就在其中。apsd 里的 `libhakios.mad.dylib` 立刻回答两者都「没有」，就像一台没有它们的设备；激活本身完全不碰 | 12-03（run 033902）：用调试器查到 fileproviderd -> APSConnection -> apsd 主线程卡在 copyLegacyDeviceIdentity；加上之后（run 042629）apsd 能回答，fileproviderd 空闲 |
| `mad_eap=1` | 关 | 1（关） | 在 eapolclient（iOS 的 802.1X 程序）里：MobileInBoxUpdate 问的激活状态（-[MadGate getActivationState:]）立刻回答「没有答复」，不再等 mobileactivationd——/private/var 是从之前的启动留下来的（保留的数据卷）时，它每 10 秒在启动时崩一次，于是一个 802.1X 包都发不出去，WPA2 企业网连接都超时。和新的 /private/var 走同一条「未激活」分支；不声称任何东西 | 2026-12-06 根据一次测试的日志写的（eapolclient 不出声、mobileactivationd 的 data ark）；还没跑过 |
| `ioreport=1` | 关 | 1（默认 0：没有 hub，和以前一样） | 在 IOResources 下提供 IOReportHub 和它的 user client（打开、关闭、配置订阅、更新、按差值更新），libIOReport 的订阅不会再因为"Could not open IOReportHub"失败。我们的驱动还没有发布任何报告通道。来自上游 aae6e8b9 | 还没跑；"Could not open IOReportHub"和 analyticsd 崩溃次数的统计待做 |
| `xpcproxy_strict=1` | 关 | 1（默认 0：和以前一样） | exec 时保留身份版本（`xpcproxy_idversion`）只限 launchd（父进程 1）从根文件系统启动的 xpcproxy，不再是任何叫这个名字的程序都行。来自上游 65bfefa4、d11736c3 | 还没跑；要测 Safari 的网页进程 |
| `fpd_hfs=0` | 开 | 0（12-03 起默认开，owner 定的） | 「文件」里有「我的 iPhone」。fileproviderd 把各提供者的域记在主卷上的一个库里，而它只接受 APFS 卷（`-[FPDVolume isEligibleForFPFS:]`）；本移植保留的数据卷是 HFS+，于是没有一个提供者有域。fileproviderd 里的 `libhakios.fpd.dylib` 让它也接受挂在 `/private/var` 的本地、可写 HFS+ 卷；其他卷照苹果原来的判断 | 12-03（run 124024）：「位置」里出现「我的 iPhone」（和 iCloud 云盘），能打开（之前只有「最近删除」） |
| `hfs_fpfs=0` | 开 | 0（12-03 起默认开，owner 定的） | 「我的 iPhone」能列出内容、能写：它的同步引擎（FPFS）会向卷要 APFS 私有的同步根 fsctl（`'J'` 72、74），HFS+ 一律回 ENOTTY，每一项都失败。现在内核的 HFS+ 自己记同步根标记（目录上的一个扩展属性），并能找到一个文件最近的同步根；其他 APFS 才有的请求回 ENOTSUP（「这个卷不支持」） | 12-03（run 131057）：文件夹列了出来，在「文件」里新建文件夹写到了存储上（之前：「文件夹为空」，「can't obtain VFSItem ... [25]」） |
| `logsave=0` | 开 | 0（12-03 起默认开，owner 定的） | 完整的控制台日志——内核的和系统程序的——存在手机上的 `/private/var/log/hakios/console-年月日-时分秒.log`，每次启动一个文件（最多 256 MB；全部合计 1 GB，超过就删最旧的），因为加载器带回来的日志只保留一轮的前 256 KB 和最后 1 MB。需要 HFS+ 数据卷（`var_hfs=`）和带 `kern.hakios.conslog` 的内核；电脑用 `work/tools/phonelogs.py`（开发目录）取回，之前几次启动的文件下次启动时都能取。内核只写进消息缓冲区的行（`systrace=`）还不在里面 | 12-03（run 124102）：一轮 16 分钟完整保留，从内核第一行开始，没有缺口 |
| `logsave_rotate=N` | 16 | MB，1–256；0 = 关（2026-12-08 起默认 16） | logsave 按 N MB 分段写（`console-时间-pNNN.log`，当前段写满就开下一段）；关掉的段和以前开机留下的整份文件，由后台优先级的线程在手机空闲时（熄屏，或负载低于 1 且日志安静）压成 `.gz`，这次开机的文件接近 256 MB 时不等空闲马上压。断电安全：先写 `NAME.gz.part`，fsync 后改名，最后才删 `NAME`。上限按磁盘上的实际大小算，一次开机能留下约十倍的日志。`tools/phonelogs.py` 会拉回 `.gz` 并解压 | 12-05（`logsave_rotate=16`，保留的数据卷）：分段写入正常；一次空闲里 21 个旧文件压成了 `.gz` |
| `search_model=1` | 关 | 1（默认关） | 聚焦搜索的后台进程 searchd 不再在每次开机后第一次搜索时崩溃：它的内置排序模型（`spotlight_l2.mlmodelc`）不在 16.5 的系统镜像里（设置过的 iPhone 通过 Trial 下载这些模型），SpotlightServices 把空路径交给 NSURL，NSURL 抛出异常。searchd 里的 `libhakios.search.dylib` 在内置模型不存在时返回一个错误，searchd 本来就会处理这个错误 | searchd 两次搜索都没退出（以前每次搜索都 SIGABRT）；两次都是 Safari 排第一，下面有建议；没有任何进程崩溃 |
| `mrui_nobackdrop=0` | 开 | 0（12-01 起默认开；=0 关掉） | 有专辑封面的歌，锁屏上的「正在播放」。iOS 16.1 起这块面板是 MediaRemoteUI 的场景；有封面时它还会做一个封面背景，这个背景要用 Metal（它对 MediaCoreUI 的 Metal 上下文做了强制解包）。没有 Metal 设备，MediaRemoteUI 每次启动都会陷入断点崩溃，面板就只剩一块空底板（Safari 和 Amperfy 都一样；没有封面就不崩）。打开后，MediaRemoteUI 里的 `libhakios.ui.dylib` 给背景的控制器一个空视图和一个不上屏的 MRUArtworkView，它的封面容器方法也由我们回答，它自己的 Swift 代码一行都不跑。面板正常画出来；没有封面背景（壁纸会像有背景时那样变暗） | 12-01（114714、123043 到 143525 几轮）：以前每轮崩 12–13 次（`systrace=1`：20F66 的 MediaRemoteUI 在 0x100006c8c 处 brk，去掉这处以后又有两处 as! 强转）；打开后 0 次，标题、歌手、时间和按钮都画出来了 |
| `mrui_metal=1` | 关 | 1（默认关） | 实验：把我们的 Metal 设备给 MediaRemoteUI（唯一一个拿到它的系统程序），给封面背景用 | 12-01（131238 轮）：照样崩，不是（目前的）出路 |
| `np_probe=1` | 关 | 1（默认关） | 诊断用：SpringBoard 里的 `libhakios.np.dylib` 把它看到的「正在播放」视图控制器（锁屏的、控制中心的）的图层树写到控制台和 `/var/tmp/libhakios.np.txt` | 12-01：查出锁屏的面板不是 SpringBoard 自己画的 |
| `ipa_sign=keep` | 全部签名 | `keep`，`0` 是从不签名（默认：安装时每个 IPA 都签名） | 已经在电脑上签过名的 IPA（标着 `.hakios-adhoc`）直接装，不再签一次 | 开机最忙的第一分钟少了 4.1 秒签名（5 个 IPA） |
| `ramfs_swap=1` | 关 | 1 | 内存文件系统支持 renamex 的 `RENAME_SWAP` / `RENAME_EXCL`，usermanagerd 能保存它的钥匙包 | 能用，但只开它的话 SpringBoard 晚约 10 秒出来：lsd 查人格的请求变成能成功了，成功比马上失败花得多 |
| `ramfs_seclude=0` | 开 | 0（2027-01-02 起默认 1） | 写 `0` 则和以前一样，内存文件系统拒绝 renamex 的 `RENAME_SECLUDE`。默认允许：只有一个名字、没人打开的文件可以这样改名。相册收别的程序给它的文件只用这种方式，被拒绝时报“Operation not supported”，录好的录屏也存不进去。HFS+ 卷也一样支持了 | 手机结果见 `avc_sw` |

只给测试 root 用（它们的 `loc_enable --all`）：`loc_poll=N`（隔几秒把 App 扫一遍，默认 10）和
`loc_photos_v2=0`（照片的记录留在第 1 版，不重启 tccd；量不出提升）。

## 蜂窝网络（社区移植；组装 kit 时加 `MODEM=1`）

我们这边没测过（没有 SIM 卡）；测试参数是 `dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_irq=1 mdm_cc=1 sbx=2`。插了 SIM 卡时，iOS 目前还没打开过基带（[#5](https://github.com/xiongnemo/hakios-alioth/issues/5)、[#6](https://github.com/xiongnemo/hakios-alioth/issues/6)）。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `dt_baseband=1` | 关 | 1（关） | 启动程序的设备树写上「这台手机有调制解调器」（PCIe 2 上的 SDX55）：iOS 认为有基带，设置里出现「蜂窝网络」 | 报告人的运行：设置里有「蜂窝网络」 |
| `mdm_cc=1` | 关 | 1（关） | 内核里通往 CommCenter 的桥接（Otávio Henrique 的社区移植）：经调制解调器链路走 QMI、SIM 卡槽、数据通道；包含整个启动流程（`mdm_step=6`） | 报告人的运行："CommCenter bridge live"，读到了 SIM 卡 |
| `bb_state=1` | 关 | 0/1（0） | 配合 `mdm_cc=1`：按 iOS 16.5 电话库的要求公布基带的启动阶段和状态——AppleBasebandPCIControl 上的 `bootstage`（开始时 0，X55 的 QMI 应答后变成 2，链路断了再回到 0）和 AppleBaseband 上的 `BasebandState`（3 已启动，4 就绪），每次变化也通知它们的客户端 | [@edi194](https://github.com/edi194)（[issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)）：开着它，他插了 SIM 卡的 POCO F3 上 LTE 数据和短信都能用（2026-12-07）；我们的手机（没有 SIM 卡）不开它也到了 "Baseband is ready"；[@quanliew28](https://github.com/quanliew28) 插 SIM 卡做的对比（2026-12-08）：不开它数据照样能用，开了反而在早期 MHI 故障时因为阶段 0 的广播多一次基带重启——所以保持关闭 |
| `wds_apn_local=1` | 关 | 0/1（0） | 配合 `mdm_cc=1`：在「设置 › 蜂窝网络 › 蜂窝数据网络」里手动改了接入点以后，iOS 推送的附着 APN（WDS 修改配置，配置号 255）由内核直接回答「成功」，不再发给 X55——X55 会拒绝，iOS 随后每 12 秒左右重启一次基带。调制解调器自己的附着配置保持不变 | [@quanliew28](https://github.com/quanliew28)（[issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)）：在他插了 SIM 卡的 POCO F3 上发现的重启循环；我们这边没跑过 |
| `mdm_step=N` | 关 | 1–6（关） | 不带 `mdm_cc` 时内核把调制解调器启动到哪一步：上电、链路、固件……（6：全部；GPS 用的就是它） | 11-14：经它定位成功 |
| `mdm_msi=1`、`mdm_irq=1` | 关 / 开 | 两项各取 0 或 1 | 调制解调器链路的中断方式：PCIe 链路上的 MSI，以及接收它们的 SPI 中断线 | 在移植的测试参数里 |
| `sbx=N` | 关 | 0–2（0） | 内核的沙盒状态跟踪（`kern_minimac`）：0 谁都不进沙盒，和以前一样；1 守护进程启动时套上各自的 seatbelt 配置；2 守护进程和应用（容器配置）。蜂窝移植自己的版本里它一直是开的；解析短信的 BlastDoor 没有沙盒就拒绝运行 | 我们这边没跑过 |

### 通话声音（社区移植，[issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7)）

来自 Otávio Henrique 的通话声音补丁。不写 `voice_audio` 时通话和以前一样没有声音。开了通话声音，音量和麦克风的默认值才有意义。
贡献者在 POCO F3 上的报告：先是免提（AMR-WB）双向有声，然后是听筒，通话界面的「扬声器」按钮也能在通话中切换。
他说明这一串修改没有逐个拆开验证，所以不知道其中哪些是必需的。我们这边没测过（没有 SIM 卡）。他的参数（加在上面的蜂窝测试参数后面）：
`mdm_voice=1 voice_audio=3 voice_route=0 voice_volume=100 voice_below=144 voice_qrtr_fwd=0 voice_sat=1
voice_mailbox_early=1 voice_servreg_fwd=1 voice_codec_diag=1 voice_route_ios=1`。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `mdm_voice=1` | 关 | 1（关） | 配合 `mdm_cc=1`：内核不需要 `/var/db/hakios-voice/on` 这个文件也会观察通话（QMI 语音）；`voice_audio` 只对它观察到的通话起作用 | 贡献者的参数：1 |
| `voice_audio=N` | 关 | 1–3（0） | 通话声音，分阶段：1 只建语音信箱（调制解调器和音频 DSP 共用的 128 KB），2 再加 DSP 的被动语音会话，3 再加语音处理、路由、麦克风和 START_VOICE（能听到通话）。0 或不写：通话声音的代码一概不跑（我们也不向 DSP 提供服务定位器） | 贡献者的参数：3；我们这边没测过 |
| `voice_route=N` | 关 | 0/1（0） | 通话开始时的路由：0 只用听筒功放（扬声器功放静音），1 两个功放都用（免提） | 贡献者的参数：0 |
| `voice_route_ios=1` | 关 | 1（关） | 配合 `voice_audio=3`：通话中路由跟着 iOS 走——通话界面的「扬声器」按钮（InCallService 里的一个库，只在 `MODEM=1` 的包里）和音频插件里的听筒路由 | 贡献者的报告：「扬声器」按钮能实时切换 |
| `voice_volume=N` | 70 | 0–100（70） | 通话下行音量，百分比 | 贡献者的参数：100 |
| `voice_below=N` | 240 | 96–816（240） | 通话时功放最响能到多少，单位是八分之一 dB（满幅以下；240 = -30 dB，最响不超过 96 = -12 dB）；音量每低于 100 一格再小 0.5 dB | 贡献者的参数：144（-18 dB） |
| `voice_mic=0` | 开 | 0（1） | 通话不用麦克风：对方听不到这边 | 没测过 |
| `voice_sat=1` | 关 | 1（关） | 音频 DSP 的 MHI 卫星通道：回应它的 GLINK 通道 `mhi_sat`（不写时照旧不回应），调制解调器的事件环 4 留给 DSP（IP_HW0 随之改用环 5 和 6，即手机原厂内核的布局），蜂窝链路起来 15 秒后启用 | 贡献者的参数：1。通话要有声音必须开：`voice_sat=0` 时电话能接通但没有声音（贡献者 2026-12-09 在合并后的 alioth 构建上的对比；这里没试过）。开着它 LTE 数据照常能用（贡献者，同一天） |
| `voice_mailbox_early=1` | 关 | 1（关） | 配合 `voice_audio` 和 `voice_sat=1`：卫星通道一起来就建语音信箱，不等第一通电话 | 贡献者的参数：1。通话要有声音必须开：`voice_mailbox_early=0` 时电话能接通但没有声音（贡献者 2026-12-09 在合并后的 alioth 构建上的对比；这里没试过） |
| `voice_servreg_fwd=1` | 关 | 1（关） | 服务注册（QMI 服务 64）的消息经 AP 在 SDX55 和音频 DSP 之间转发 | 贡献者的参数：1 |
| `voice_qrtr_fwd=1` | 关 | 1（关） | SDX55 和音频 DSP 之间的全部 QRTR 流量都转发 | 贡献者：实验性的，和一次通话信令的退步有关；他的参数里是 0 |
| `voice_codec_diag=1` | 关 | 1（关） | 第二个 QMI 语音客户端订阅调制解调器的语音编码报告；写进日志，运行结束时在启动程序的日志里再列一遍（`voice-codec:` 开头的行） | 贡献者的参数：1 |

### 双卡（社区移植，[issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)）

来自 edi194 的双卡提交，双卡「机型配置」的做法来自 [printlndarling/hakios-thyme](https://github.com/printlndarling/hakios-thyme)。
不和 `mdm_cc=1` 一起写 `dualsim` 就不起作用；CommCenter 里的那个库只在 `MODEM=1` 的包里。贡献者在插了两张实体 SIM 卡的
POCO F3 上的报告（2026-12-09）：两张卡都注册上了，5G 也行；蜂窝数据走选中的那条线路；两条线路都能收发短信，在「信息」
的新信息界面里选线路。iOS 16.5 的「信息」本来就没有每个对话的 SIM 标记（他 2026-12-10 的发现）。我们这边没测过（没有 SIM 卡）。
他的参数：上面的蜂窝测试参数加 `dualsim=1`；他还开了 `abm_owns=1 sbmg=1`，这两个不在本仓库里（见 [dualsim.md](dualsim.md)）。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `dualsim=N` | 关 | 1/2（0） | 配合 `mdm_cc=1`：1 CommCenter 把这台手机当成双卡手机——只在 CommCenter 进程里：RegionInfo 是 CH/A，无线电配置用硬件配置 28（D53gAP，SDX55M 的那种），运营商配置包里有 D53g 覆盖项就用它、否则用 D22；ProductType 仍是 iPhone10,3，别的程序看不到任何变化——外加每个卡槽一个固定的标签 ID（`A1F00000-0000-4000-8000-000000000001` / `...0002`），由 CommCenter 回答它们的标签（「Primary」/「Secondary」）；另外「设置 › 信息」能打开它的页面（原来是空白）；2 再加贡献者的探测输出到控制台：设置的各个页面和「信息」页面；「信息」里 ChatKit 的线路选择器、各个对话的 SIM、SIM 界面相关的类和列表筛选的状态，以及写到 `/var/tmp/hakios-sms.txt` 的类清单；CommCenter 里哪些类有标签方法 | 贡献者的报告：两张卡都注册上、5G、数据、两条线路的短信；标签 ID 他通过 XPC 看到了（2026-12-10；这里改过的标签回答还没运行过）；我们这边没测过 |

贡献者 3b2f496 里的 `simfilter=1` 没有收进这个构建。它把 ChatKit 的 `forceEnableSIMFiltering` 写进「信息」自己的偏好设置
（`com.apple.MobileSMS`），保留数据分区的话这个设置会一直留着；他开了它以后，新信息界面的「发件人:」线路选择器不见了。
在 iOS 16.5 的 ChatKit 里，这个键是从另一个域读的，而且只写一行日志；列表的 SIM 筛选开不开，看手机有没有多张在用的
SIM 卡（见 [dualsim.md](dualsim.md)）。

## 振动

从 2026-11-29 起，前五个在这台手机上**默认就是开的**（主人用手指一个个比出来的）；写对应的参数可以把某一项改回以前的样子。
这台 K40 自己的 Android 给振动芯片（AW8697）的力度是 0x80、升压档位 0x11；我们的驱动是从小米 10 搬来的，以前用的是 0x40 和小米 10
的 0x0c，轻触结束后马达还会多弹几下（「弹簧感」）。

| 参数 | 默认值 | 取值 | 作用 | 实测 |
|---|---|---|---|---|
| `haptic_tap_wave=N` | 2 | 1–10（2） | 轻触用芯片里的第几个波形；1 是以前那个，结束时还在半强度上，马达会接着弹 | 2 号结束时衰减到几乎为 0，没有弹簧感（主人和 1、3、8 号比过） |
| `haptic_tap_floor=P` | 100% | 百分比，0–100（100） | 最轻的触感也给到上限的 P %；0 = 八分之五，以前的做法 | 键盘这种 iOS 给得很轻的触感，也用上限的力度 |
| `haptic_cap=G` | 0x80 | 1–0x80（0x80） | 力度上限；0x40 是以前的上限 | 0x80 就是 K40 的 Android 自己的力度，不会超过它 |
| `haptic_bst_vo=N` | 0x11 | 0x0c–0x11（0x11） | 升压档位；0x0c 是小米 10 的，以前用的 | 0x11 是 K40 的 Android 留在芯片里的值 |
| `haptic_trim=N` | 0x05 | 0–0x3f（0x05） | AW8697 的谐振微调（TRIM_LRA，寄存器 0x5b）：马达自己的值，来自它在 Android 下的校准（`/mnt/vendor/persist/haptics/vib_cal_f0`；Android 下芯片 0x5b 的值）。不设时内核写小米 10 的 0x05；kit（2026-12-07 起）从手机的 `/sys/bus/i2c/devices/*-005a/reg` 读出这个值，不是 0x05 时把 `haptic_trim=` 写进参数 | [@quanliew28](https://github.com/quanliew28)（[issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)）：一台马达是 0x0a 的 POCO F3，用 0x05 时每次点击都触发 BOOST SHORT CIRCUIT；移植写的其他寄存器都和 Android 一致 |
| `haptic_bst_ignore=1` | 关 | 0/1（0） | 只有 BOOST SHORT CIRCUIT（SYSINT 0x80）、没有别的故障时，只记一笔（前 8 次）照常振动，不再把芯片复位；别的故障照样停。有的手机在每次设置好以后的第一次振动时报 0x80，Android 下也一样，Android 的驱动把它屏蔽了——这里每次复位都让下一次点击又成了「第一次」，点 4 下马达就被放弃了 | [@quanliew28](https://github.com/quanliew28)（[issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)）：在他的 POCO F3 上找到并试过（配合 `haptic_trim`）；我们的手机上没出现过 |
| `haptic_warm=1` | 开 | 0/1（1） | 把马达交给 iOS 之前，先用 0x08 的力度放一个摸不到的波形 | 没有它时，芯片第一次启动就来一下大力度，会报升压短路（11-29 两次），这一轮就没有振动了；有它以后，7 轮、最高 0x80，0 次故障。12-01：当天 8 轮里仍有 7 轮在第一下就报了升压短路，于是有了 `haptic_recover` |
| `haptic_recover=0` | 开 | 0/1（1） | 报升压短路以后，把芯片重新设置一遍（放开复位、重新配置、重新加载波形、热身），力度上限降一档（0x80 → 0x60 → 0x40），一轮最多 3 次；0 = 老办法，这一轮剩下的时间都没有振动。别的故障或 I2C 出错，照样放弃马达 | 12-01（205550 轮）：第一下就报了短路，芯片按 0x60 重新设置好，后面的振动都放出来了 |

## 2026-11-29 起写进日常参数的

主人 2026-11-28 在一次开机里把这些加在日常参数上逐项试过（振动、手电筒、录音、安静后的短声音、滑动、照片网格、相机，都正常），
2026-11-29 起它们和 `umi_wifi_irq=2` 一起写进了 `devices/redmi-k40/boot.args`：

    wifi_idle=50 wifi_mon_ms=100 mdm_irq=1 glink_irq=1 bt_irq=1 gpugov_idle=1 gov_idle=100 sound_pause=10 metal_ptr_slots=1 metal_out_once=1

每个参数的说明见上面各节；想回到以前的做法，要明确写 `=0` 或原来的数值。静止时这组中断把内核每秒唤醒从约 4,000 次
降到约 1,400 次（2026-11-25..26 量的）。

## 一起试过的

2026-11-25 写进 `devices/redmi-k40/boot.args`（后面还有 pb_store=1）；2026-11-26 起是代码自己的默认值（写 `=0` 回到以前）。下面这一行在手机上一起开过，装着正式包的 App，跑了 8 到 20 分钟：

    gl_wrap_once=1 state_shaders=1 cam_pieces=32 cam_gather=1 cam_stats=8 wifi_off_wait=300 amp_lead_ms=40 wifi_he=1 wifi_mimo=1 wifi_ht_ampdu=3 cpufreq_hwtop=1 thermal_hold=5 wifi_answers=1 gnss_seed_auth=30 at_home=1 idle_set=1 gnss_seed_for=120

App 全装好了，每个参数都打印了自己的一行，没有故障。20 分钟里调制解调器 0 丢包、声音 0 断流、蓝牙正常地睡、
温度一直在 36–38 °C、没有进程因内存被杀。`gnss_seed_for=120` 是 20 分钟那次之后补的，和其他的一起又跑了 9 分钟，也没有故障。正式包开机时，这一行加进去一共 974 个字符（上限 1022）。
