# 开发和测试用的开机参数

[English](boot-args-dev.md) · 中文

平时用手机要设的参数在 [boot-args.zh.md](boot-args.zh.md)。这里的参数是给做移植的人用的：跟踪、测量、分步启动、模拟故障，
或者试过但没有设成默认的东西。**正常使用手机一个都不需要**，不写就是关的；有些会让手机变慢、故意停住，或者直接回到引导程序。
哪些生效了，日志开头会写。

用法和其他参数一样：生成 payload 之前加到 `devices/redmi-k40/boot.args` 末尾。同一行里有几个参数，或者写着「配合」的，要一起用。

## 空闲时少醒

| 参数 | 取值（默认关） | 作用 | 实测 |
|---|---|---|---|
| `usb_idle_ms=N` | 毫秒，5–200（关） | 设备模式的 USB 线程不管插没插线都每 1 毫秒看一次控制器（每秒约 1000 次唤醒，静止时内核里最多的）；PMIC 看到外面没有 VBUS（没插电脑的线，每 250 毫秒看一次）时改成每 N 毫秒；VBUS 回来又是每 1 毫秒 | 2026-12-06 写好，还没在手机上跑过 |
| `keys_let_go=1` | 1 | PMIC 不回应时被按住的侧边键或音量键，1 秒后算作松开；PMIC 恢复回应时如果还按着，就算重新按下（来自上游 acaa7f1b、7d80dc23） | 还没在手机上跑过 |
| `wifi_ps_dark=1` | 1（关） | 面板睡眠时打开 Wi-Fi 的省电（ath11k 的 WMI sta power-save），唤醒时关掉——之前一直关着，每个信标帧都会到处理器。没有连上网络时什么都不变 | 2026-12-06 写好，还没在手机上跑过 |
| `wifi_leave_quiet=1` | 1（关） | 没有连着网络时收到断开请求，不再告诉 wifid「连接断了」。wifid 每次连接前都会先发一两次断开；「忽略此网络」之后什么都没连着，这些假的「断了」在下一次连 802.1X 网络时才到，wifid 就放弃了（-3905），连接请求根本没到驱动：忽略后重新加入在约 40 ms 内失败。0：照旧 | 原因从一次 802.1X 测试的日志里读出；12-06 在手机上验证过（run 150659）：「忽略此网络」后重新加入同一个 802.1X 网络——先弹证书确认，关联后 2.4 秒拿到密钥 |
| `wifi_set_root=1` | 1（默认 0：和以前一样） | Apple80211 的设置类请求（加入、密钥、开关、断开、扫描）只有 root 能发，和 Apple 自己的驱动一样；查询类谁都能发。wifid 是 root。系统的 eapolclient（由 configd、wifid 或 launchd 启动）不管是哪个 uid，都还能设置 CIPHER_KEY 和 PMK_CACHE_CLEAR，所以 802.1X 照样能连。不管开没开，每个进程第一次发设置请求时都会把它的 uid 记进日志。来自上游 b26b7041 | 还没在手机上跑（12-06：能编译） |
| `wifi_rssi_bounds=1` | 1（默认 0：和以前一样拒绝） | 回答 wifid 启动时问的 RSSI_BOUNDS（106）：版本 1、-19、65、门限 -80 dBm（`wifi_rssi_threshold=DBM` 可改，-127 到 -1）。上游发现不回答时自动加入会拒绝已知网络。格式用的是上游的，16.5 的没核对过。来自上游 876a7887 | 还没跑 |
| `wifi_wpa3_refuse=1` | 1（默认 0：和以前一样） | 只要求 WPA3 个人版（SAE）或 PSK-SHA256 的加入请求立刻拒绝，并在日志里说明原因，原来连着的网络不断。WPA2/WPA3 混合网络按 WPA2 加入；802.1X 不拒绝。来自上游 d02a3a4c | 还没跑 |
| `sensor_dark=1` | 1（关） | backboardd 里我们的库每 100 毫秒看一次方向、每 250 毫秒看一次光线；SpringBoard 熄屏后改成各每秒一次——亮屏后一秒内恢复原来的频率 | 2026-12-06 写好，还没在手机上跑过 |

## 触摸

| 参数 | 取值 | 作用 | 实测 |
|---|---|---|---|
| `touch_lift=1` | 1（默认 0：和以前一样） | 250 ms 内没有一份可信的报告，按着的手指就当作抬起（`touch_lift_ms=N` 可改，50–5000）。同时，FocalTech 某个槽位的事件不是按下也不是接触时当作抬起；报告里手指数是 0、某个槽位却是按下的，这份报告不信。来自上游 5a0f8bff、fb456cc7 | 还没跑；要测按住不动的长按 |
| `touch_guard=1` | 1（默认 0：和以前一样） | /dev/hakios-touch 只让一个程序读（第一个打开的，也就是 backboardd；root 除外，其他程序再打开会得到 EBUSY）。写只允许 root，以及 backboardd（USB 键盘的指示灯）、bluetoothd（`bt_hid`）、assistivetouchd（`at_home`）；这三个都按可执行文件路径和父进程是 launchd 来认。其他程序得到 EPERM。来自上游 cc73dc8c | 还没跑 |
| `touch_dark_stop=1` | 1（关） | 熄屏时触摸屏每 50 毫秒看一次；加上它，在 iOS 不要任何触摸时（backboardd 的 TouchDetectionMode 为 0xff：熄屏且轻点唤醒关闭）完全不看，直到亮屏。轻点唤醒打开时照旧每 50 毫秒 | 2026-12-06 写好，还没在手机上跑过 |

## 画面

| 参数 | 取值（默认关） | 作用 | 实测 |
|---|---|---|---|
| `mesa_cache_files=1` | 1（默认关） | OpenGL ES 和 Metal 的着色器缓存（Mesa 的，在每个程序的 Library/Caches/hakios-mesa）改成每条一个文件，不用 Mesa 的数据库——数据库每次读写都要一把进程锁和两把文件锁：六个着色器编译线程不再排队等它 | 还没在手机上跑过 |
| `gl_flush_why=1` | 1，或进程名（默认关） | OpenGL ES 的诊断：freedreno 大约每 5 秒报一次帧中间为什么要冲刷批次（`tools/mesa/fd-flush-why.patch`，HAKIOS_FD_FLUSH_WHY）：控制台上的 "fd-flush-why:" 行——每帧各类批次数（GMEM 及其分块数和颜色恢复、sysmem、空批次、非绘制批次）、是什么让它们冲刷的（绘制或拷贝读了别的批次正在画的东西、第二个写者、依赖、glFlush）、这样冲刷之后又被接着画的帧缓冲（"reopened"），以及最常见的 8 组（写者帧缓冲、资源、读者）。`gl_flush_why=NAME`：只在名字含 NAME 的进程里（合成器是 `backboardd`）；帧数在合成器每帧结束时数。画出来的东西不变 | 2026-12-10 写好，能编译；还没在手机上跑过 |
| `gl_restore_sysmem_draws=N` | 1–4096（默认关） | OpenGL ES：凡是要把颜色缓冲恢复进 GMEM、绘制数不超过 N 的批次，都改在系统内存里渲染——不只是 `gl_reopen_sysmem` 管的那种切分之后接着画的批次，也包括比如一帧里第一个在某个目标上接着上一帧的像素画的批次（`tools/mesa/fd-reopen-sysmem.patch`，HAKIOS_FD_RESTORE_SYSMEM_DRAWS）；仍走 GMEM 的批次和前者一样。对所有用我们 OpenGL ES 的进程。两个都开时，切分之后接着画的批次算 `gl_reopen_sysmem` 的。和 `gl_flush_why` 一起开时，"sysmem rules:" 行里是 "restore rule (N ..) moved R (draws D)" | 2026-12-11，N=16：单开几乎什么都没挪（每帧 0.01–0.35 个批次）；和 `gl_fbfetch_sysmem` 一起开时 GMEM 恢复几乎没了，但每帧 GPU 时间没降、帧数反而变差（4 次 census 开机），所以仍然关着 |
| `metal_zonly_sysmem=1` | 1（关） | 只往深度（或深度/模板）附件里画、没有颜色附件、单采样、面积不小于 1 Mpx 的 Metal 渲染通道（也就是阴影贴图），freedreno 改在系统内存里渲染，不再分块。Yamanote Rush 的 4096x2048 阴影通道分 33 块画要 7.35 ms 一帧（每块都要把落到它上面的绘制重放一遍，前面还有一趟分块，画完再把深度写回去），freedreno 自己把它放到系统内存里时只要 2.3 ms（`metal_gpu_trace=1`，2026-12-23）。补丁 `tools/mesa/metal/fd-zonly-sysmem.patch`（HAKIOS_FDM_ZONLY_SYSMEM）；必须留在分块里的通道照旧；`metal_fd_trace=1` 会记下挪了哪些 | 2026-12-23 写好；补丁在 Metal 的补丁序列里能打上，这个文件能编译；还没在手机上跑过 |
| `metal_ir3_debug=FLAGS` | Mesa `IR3_SHADER_DEBUG` 的名字，逗号分隔（关） | 给 Metal 进程设 `IR3_SHADER_DEBUG`，让着色器编译器（ir3）带上它的测试开关运行，比如 `metal_ir3_debug=nopreamble`（不用着色器 preamble）、`nouboopt`（不把 uniform buffer 降成常量）、`nocache`（不用 ir3 的磁盘缓存）。ir3 的磁盘缓存按这些开关区分；我们自己的翻译缓存在 ir3 之前。用来二分 GPU 卡死和画错的测试路，不是修复 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_ir3_stats=1` | 1（关） | 诊断用：着色器编译器交出的每个程序——新编译的，或从磁盘缓存取的——都在控制台打一行 `ir3[NAME PID]:`：阶段、名字、指令数和 nop 数、全精度和半精度寄存器以及线程宽度规则所用的 vec4 占用、分支栈、实际跑的线程宽度（64 或 128 宽）、波数、constlen（ir3 的 `HAKIOS_IR3_STATS`，我们的补丁 `tools/mesa/metal/ir3-stats-line.patch`）。以前哪些程序跑 128 宽只能从 `hkdrm_rd` 的捕获里读。编译出来的东西不变 | 2026-12-23 写好（函数在电脑上编译运行过）；还没在手机上跑过 |
| `metal_mixed_sizes=1` | 1（关） | Metal：附件大小不一样的渲染过程，像 Metal 自己那样按其中最小的那个附件来画（给了 `renderTargetWidth` × `renderTargetHeight` 且更小时按它）；每个附件照原样绑定，这个范围之外的像素不动。不开时这种渲染过程会被点名拒绝（"colour attachment 1 is 384x640 and attachment 0 is 6x10"：Metal 上 CoreAnimation 的可变模糊，`ca_metal_probe --effects` 里和 OpenGL ES 比只有 8.3 dB）。freedreno 的分块会把一个渲染过程的范围向上取整到 16 × 4 像素，所以范围不是它的整数倍、又带着更大附件的批次改在系统内存里渲染（`tools/mesa/metal/fd-mixed-sysmem.patch`，HAKIOS_FDM_MIXED_SYSMEM）；必须留在分块内存里的（读帧缓冲、多重采样）照旧，`metal_fd_trace=1` 会点出来。不重启、只给一个程序开：在它的环境里设 HAKIOS_METAL_MIXED_SIZES=1 和 HAKIOS_FDM_MIXED_SYSMEM=1 | 2026-12-12 写好；库和驱动能编译，补丁在 Metal 的补丁序列里能打上；还没在手机上跑过 |
| `metal_usage_relax=1` | 1（关） | 纹理的 usage 当作提示，和苹果 GPU 上一样（上游 common 6ed22de7，以及 22e6af71 的思路）：MTLTextureUsage 公开位以外的位当作提示，不再拒绝这个纹理；ShaderAtomic 算作写；没带 ShaderRead 创建的颜色纹理，在 GPU 允许时照样做成可采样的，采样它的绘制会被执行而不是拒绝 | 2026-12-06 写好，能编译；还没跑过 |
| `metal_fc_locations=1` | 1（关） | 着色器用函数常量算出来的纹理、缓冲区或采样器编号，Metal 翻译器会把它算出来（上游 common 80dfcc2e 的思路）：用管线给的常量跑一遍模块的静态初始化；谓词算出来为假的参数直接不算资源。VideoToolbox 的转换内核所有纹理都是这样编号的。关着时，这种着色器会被点名拒绝；2026-12-06 以前是悄悄绑到编号 0 | 电脑上的语料：能翻译的 3,628 → 3,631（3 个 VideoToolbox 转换内核），没有丢的；给一组转换用的常量时，VTMTSComputeFunction1x1 的纹理都落在各自的编号上；常量全为 0 时，电脑上的 debug ir3 拒绝 VTMTSComputeFunction1x1（ir3 自己的 pass 里 NIR 校验没过）；还没在手机上跑 |
| `metal_strict=1` | 1（关） | Metal：驱动拒绝的绘制、计算派发或 blit 会让整个命令缓冲失败，而不是被跳过（2026-11-16 起）。2026-12-10 起还有：调用驱动没有的功能（曲面细分、间接命令缓冲、tile 着色、函数表、mesh 阶段、多于一个视口或裁剪矩形、不为 1 的线宽、顶点放大、计数器采样）时，命令缓冲在这个位置失败，错误里写明功能和调用；链接函数的管线、片段着色器用了光栅顺序组的管线会被拒绝。不开时这些调用都会被计数（metal_stats=1 的 `refused:` 一行，编译库自己的拒绝也算在里面），并在控制台上点名一次，调用照旧降级处理 | 2026-12-10 的部分写好，能编译；还没在手机上跑过 |
| `metal_draw_trace=N` | N 秒（1–86400），或 `file`（关） | 诊断用：把一帧的全部绘制以 `draw trace:` 行打到控制台。为 Yamanote Rush 而写，它的 UI 提示哪里都没画出来：Unity 的 UI 遮罩用模板（stencil），而 `metal_stats=1` 的 pass 形状不说 pass 里面的绘制。Metal 进程第一个命令缓冲之后大约 N 秒，下一帧——从一次 `-presentDrawable:` 到下一次；进程不 present 时是接下来的 8 个命令缓冲——按编码顺序打印。每个渲染 pass：它的附件（MTLPixelFormat 编号、采样数、尺寸、load/store 动作、清除值、resolve 及其方式），结束时它的绘制数和最终的深度/模板 store 动作。每个绘制一行：它的管线（每个阶段的函数名，加上 `metal_dump_air=1` 写进 `air-NAME-HASH.bc` 文件名的那个哈希——Unity 把每个函数都叫 `xlatMtlMain`）、图元类型、顶点/索引/实例数、剔除模式和正面绕向、深度/模板状态（深度比较和写入；正反面的模板比较、失败/深度失败/通过三种操作、读写掩码）以及当时的参考值、每个颜色附件的混合因子、混合操作和写掩码、裁剪矩形和视口、片段阶段的纹理（格式、尺寸、采样数）和采样器。计算 dispatch（内核、网格）和 blit（种类）也打印。纹理记作 `#` 加 6 位十六进制，可以从渲染目标一路跟到它被采样的地方；帧开头的两行 `legend:` 说明各个数字的含义。这一帧另存一份到应用临时目录（容器里的 `tmp/`）的 `drawtrace-PID-K.txt`，以防控制台丢行。第二种触发方式：在同一个目录里建一个叫 `hk-draw-trace` 的文件，就记录下一帧（每秒最多查一次；驱动会把它删掉，再建一次就再记一次）。`metal_draw_trace=file`：只用这种触发。所有 Metal 进程都会记录，除非给了 `metal_draw_trace_procs=NAME[,NAME...]`：这时只记录名字里含有其中某个 NAME 的进程（和 `hkdrm_rd=` 一样；名字就是驱动的 `aliothmetal[NAME PID]` 行里的那个）。每帧最多 4000 行。被记录的那一帧很慢（每行都写控制台）；关着时每个绘制只多一次判断 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_skip_draws=前缀[,前缀...]` | 渲染管线标签的前缀，最多 8 个；空格写成 `_`（关） | 试验用：标签以其中之一开头的渲染管线，它的每次绘制都跳过，任何渲染通道里都一样（带着本通道清屏的那次绘制照画）；每个前缀第一次跳过时记一行。为 Yamanote Rush 的 GPU 卡死而写：卡死总出现在第一次用 `YR/CabGlass`（驾驶室的车窗玻璃）画东西的那个命令缓冲里：`metal_skip_draws=YR/CabGlass` 能看出是不是这次绘制让 GPU 卡死 | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_perf_s=N` | 1–60（关） | 着色器处理器的性能剖析：GPU 有活时每 N 秒在内核日志里写一行 `adreno: gpu perf:`，给出这段时间、核心频率，以及挂起监视读的 12 个 SP 计数器自上一行以来的增量——忙的周期、ALU 在算、等 VPC、等 RB，加上 `gpu_hang_sp=` 的 8 个（默认是等纹理单元、wave 上下文周期、片元/顶点阶段 wave 周期、wave 在等待/空闲/长同步/汇合）。看 GPU 跑满的应用里着色器的周期花在哪 | 2026-12-23 写好；2026-12-23 首次在手机上跑（Yamanote Rush） |
| `gpu_hwcg=1` | 0 / 1（关） | 按 Linux 给 A650 的设置打开 3D 核心的硬件时钟门控（a6xx_set_hwcg 和 a650_hwcg 表：先停着色器处理器的时钟，写 49 个寄存器，再恢复时钟，最后 RBBM_CLOCK_CNTL 写 0x8aa8aa82），每次核心启动都做。不开时这些门控寄存器保持复位值（不门控，所有时钟一直在跑）。用来测 Yamanote Rush 的 GPU 挂起 | 2026-12-23 写好；还没在手机上跑过 |
| `gpu_acd=1` | 0 / 1（关） | 试验用，只配合 `gpu_opp=1`：厂商的自适应时钟（ACD，供电下陷时拉长 GPU 时钟）——把手机自己每档的 `qcom,acd-level` 作为 ACD 表发给 GMU 并打开这个功能（厂商驱动这么做；Linux 对 A650 不做）。不通知常开处理器，所以供电余量保持不变；GMU 不接受时 GPU 照常启动、不带 ACD | 2026-12-23 写好；还没在手机上跑过 |
| `fb_layers_up=1` | 1（关） | 显示把 CoreAnimation 交来的几层倒过来叠：第 0 层（App 的全屏 CAMetalLayer，比如加了 `metal_procs=Maps` 的 Apple 地图）放在最下面，CoreAnimation 自己的那一帧——App 的按钮、面板，在 Metal 层的位置留一个透明的洞——混合盖在上面；两层的帧也不再只显示 App 那一层、把那一帧丢掉。不开时第 0 层在最上面，第 0 层不透明时下面那一帧整个不画：[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11) 看到的地图按钮闪、消失、跑到地图下面，而截图（CoreAnimation 自己合成的）是对的，就是这个样子。要开一次机才能知道：Apple 的叠法是哪一种，这里还定不下来。代价：这样的帧由处理器合成（每帧 14–20 ms） | 2026-12-19 写好；还没在手机上跑过 |
| `fb_compose=1` | 1（关） | 两层都是整屏大小的帧——App 的全屏 CAMetalLayer（比如游戏 Yamanote Rush，或加了 `metal_procs=Maps` 的 Apple 地图）在下，CoreAnimation 自己的那一帧（辅助触控的小圆点、底部的 Home 指示条、App 的按钮）在上——一遍写进面板的显存：每个像素只写一次，CoreAnimation 那一帧只在它有内容的地方才混合盖到 App 那一层上，面板的显存一次也不回读。包含 `fb_layers_up=1`：就是这个叠法（QuartzCore 只在一层不透明时才把它单独交给显示，并在它上面把自己那一帧留成透明）。只开 `fb_layers_up=1` 时这样一帧要 240 ms（混合时逐个像素回读面板的显存，那块内存是写合并映射，读不经过缓存），小圆点和 Home 条还会闪（面板每个 TE 都会收到正在画的那块缓冲：先是没有它们的游戏画面，过一会儿才有）。每 5 秒一行日志：几帧是两层、一层和两层之间换了几次，以及 fb_compose 做了什么 | 2026-12-21 写好；主机测试 `fb_compose_test`（和原来的两遍合成逐像素相同）；还没在手机上跑过 |

## 相机

| 参数 | 取值 | 作用 | 实测 |
|---|---|---|---|
| `af_probe=1` | 1（默认关） | 诊断用：CMCapture 查的每个帧元数据键按调用链各记一次，CMCapture 的对焦状态（FigImageControl 的字段，16.5 20F66 的偏移）一变就记下来 | 11-30：查出它在等 AFOperationCompleted（093515 轮） |
| `cam_graphlog=1` | 1（关） | mediaserverd 里的诊断：拍摄图里每个往下传图的节点输出，在第 1、2 张和之后每 100 张时记一行——节点、输出（相机源节点会注明是视频采集、预览还是静态图像）、接收它的节点、图的尺寸和像素格式，以及比这一帧的时间戳晚了多少 ms 才传出去。用来看相机的图去了哪里、哪一步让它变慢 | 2026-12-15 写好，还没在手机上跑过 |

### 计算 DSP（cDSP）：前三项检查已在手机上通过

| 参数 | 取值 | 作用 | 实测 |
|---|---|---|---|
| `cdsp_cached=1` | 1（默认关） | 把新进程的内存和 DSP 为堆申请的页面（apps_mem，ADD_PAGES）映射成可缓存、inner shareable 的内存，和 Android 设备树对计算上下文的标记（`dma-coherent`）一样。默认不可缓存；调用缓冲区、DSP 日志的环形缓冲区和检查 6 的缓冲区保持不变 | 还没在手机上运行过 |
| `cdsp_msgd=1` | 1，或一个级别过滤值 `0x...`（默认关） | 把 DSP 自己的日志（手机的 shell 及其运行的代码通过 FARF / HAP_debug 输出的消息）以 `cdsp: dsp says: ...` 写进 loader 日志，让 DSP 一侧的失败自己说明原因。进程建立后，请 shell 内置的 adspmsgd 把消息写进我们内存里一个 64 KB 的环形缓冲区（和 Android 的 FastRPC 库的请求方式一样），并打开 RUNTIME 级别；一个线程每 20 ms 读一次。每秒最多打印 25 条、每次运行最多 600 条（其余只计数），每条截到 240 个字符。`1` = 过滤值 0x1f001f（LOW 到 FATAL 各级，含 FastRPC 框架自己的，和 Android 用的一样）；过滤值第 N 位对应 HAP 级别 N | 还没在手机上运行过 |
| `cdsp_pause=MS` `cdsp_quiet=1` `cdsp_delay=S` | （500）（关）（0） | 每宣布一步后停一下，让日志传到电脑；loader 日志里只写汇总行；根文件系统挂上后再等 S 秒开始 | 还没在手机上运行过 |

## 蓝牙键盘和鼠标

| 参数 | 取值 | 作用 | 实测 |
|---|---|---|---|
| `bt_trace=1` | 1（默认关） | 诊断用：bluetoothd 的 HCI 命令和事件写到控制台（每条带状态；每次扫描或连接时再给出按操作码的计数和它设过的 LE 地址），还有配对的 SMP 消息 | 11-30：靠它查到 0xfd48 的回答 |
| `bt_hid_test=1` | 1，配 `bt_hid`（默认关） | 不用无线电的诊断：bluetoothd 造一个假键盘和假鼠标，从启动后 120 秒起每 30 秒一次、共 12 次，打出 "hakios" 并移动指针；backboardd 记下它的指针控制器怎么动 | 11-30：按键到了 Spotlight，指针的位置在动（120418、142703 两轮） |

## USB 主机模式（OTG）

| 参数 | 取值 | 作用 | 实测 |
|---|---|---|---|
| `otg_debug=1`、`otg_poll_us=N` | 配 `otg=3` | libpayload 说出它在做什么；轮询间隔（500–20000 µs，默认 2000） | |
| `usbmsc_quiet=1` | 1（关） | 测 USB 硬盘掉线：盘枚举后 2 秒内不发命令，不发 START STOP UNIT，已挂上的盘每 10 秒（而不是每秒）检查一次，GPT 的分区项一次读完（挂载时约 7 次读而不是 134 次）；还没变成盘就掉了的设备会打出来 | 2026-12-06 写好，还没在手机上跑过 |

## 数据保存（iOS 的数据放在 Android 的 DSU 里）

| 参数 | 取值（默认：关） | 作用 | 实测 |
|---|---|---|---|
| `var_fix=1`、`var_fix=2` | 1 或 2（关），和 `var_hfs=` 一起用 | 保留下来的数据卷上，launchd 之前做一次：处理丢了 ACL 的系统容器（`/private/var/containers/Data/System`、`Shared/SystemGroup`）。containermanagerd 在这种容器里建的每个目录都归 nobody（4294967294，即 -2），权限 0000，靠容器根目录上的 ACL 放行（systemusers 组，gid 299：一条只用于继承、含全部权限的条目，内核把它传给里面新建的一切；另一条给根目录本身 add_file、add_subdirectory 和扩展属性的权限）。`var_store` 从来不存 ACL（它在 `com.apple.system.Security` 里，listxattr 看不到），所以从存档恢复的容器留着 0000 目录却没有 ACL：12-12 mobileactivationd（501）建不了 `Library/internal`，每 10 秒崩一次，等它的 lsd、eapolclient（802.1X 连不上）和 apsd 都卡住。只处理根目录没有扩展 ACL、里面（往下最多 4 层）又有 0000 / -2 目录的容器，别的一概不动。1：原地补回 ACL，数据保留——根目录下每个没有 ACL 的目录和文件补上内核本该传下来的那条，最后给根目录补上它的两条；不改属主和权限；2：把这样的容器移到一边（同一目录下的 `.broken-名字-秒数`），由 containermanagerd 重建。输出：所用的根目录 ACL（和第一个带 ACL 的容器根目录比对；不一致就用那个根目录的，并打一行说明）、每个容器一行，最后是 `var_fix: N containers checked, M without their ACL, K repaired`（2 时是 `K moved aside`）；从内存盘启动时只打一行，什么都不做。测试根的 `aclinfo [-r 深度] 路径...` 显示路径的权限、属主、文件标志和 ACL | 这一版 2026-12-12 写好，还没在手机上跑过（已编译，ACL 继承和文本转换在电脑上试过）。第一版（12-12：有 0000 目录的容器全部移开）跑过，把正常的容器也移走了 |
| `var_store_guard=1` | 1（关），和 `var_store=1` 一起用 | `darwin` 里有 HFS Plus 卷伸进槽位时，`var_store` 不往槽位写任何东西（运行结束时的保存，或 `var_store erase`），并说明原因：它读 `/dev/rufs_darwin_data` 第 1024 字节处的卷头，再由两个设备的大小算出卷从哪里开始。在 DSU 的 `darwin` 上，保留卷（`var_hfs=`）从第 256 块一直到末尾，盖住两个槽位，所以从内存盘启动又带 `var_store=1` 的那轮会存到卷上（挂着卷的那轮本来就会被内核拒绝）。看不了的卷按挡路处理 | 2026-12-12 写好，还没在手机上跑过（判断逻辑在电脑上用假卷头和假大小试过） |
| `var_store_acl=1` | 1（关），和 `var_store=1` 一起用 | `var_store save` 把每个文件和目录的扩展 ACL 也存下来，以文本形式和它的扩展属性放在一起（用一个任何属性都不可能有的名字，旧版 `var_store` 会跳过它）。`var_store load` 不管开关，存档里有的 ACL 都放回去——目录的在其内容之后。不开的话存档里没有 ACL（它不是程序能列出的扩展属性），从存档恢复的系统容器就丢了放行目录的 ACL（见 `var_fix=`）。不带它存的存档照旧恢复 | 2026-12-12 写好，还没在手机上跑过（ACL 文本往返在电脑上试过） |

## CPU 和温度

| 参数 | 取值（默认关） | 作用 | 实测 |
|---|---|---|---|
| `psci_probe=1` | 1 | 只读：PSCI 版本和空闲功能，放在 `sysctl kern.hakios.psci` | PSCI 1.1；CPU_SUSPEND 支持 OS 发起模式和扩展的状态 ID；没有 SYSTEM_SUSPEND |

## NFC

| boot-arg | 取值（默认） | 作用 | 实测 |
|---|---|---|---|
| `nfc_poll_v=1` | 0–1（0） | 诊断用：也轮询 NFC-V（ISO 15693），只为在内核日志里看到这种卡，不读它 | 12-05：芯片接受四种技术的轮询 |
| `corenfc_ndef=1` | 1（关） | Core NFC 的 NDEF 读取会话（`NFCNDEFReaderSession`）：轮询 ISO-DEP A/B、FeliCa 和第 2 类标签（NTAG、MIFARE Ultralight），读出标签里的 NDEF 消息（第 2 类：CC 和 TLV；第 4 类：NDEF 应用；第 3 类：卡的第一个系统是 12FC 时）并像 nfcd 一样交给 App；回答 `readNDEF` / `queryNDEFStatus`（只读：状态为只读）；标签会话里第 2 类标签作为 `NFCMiFareTag`。不加时 NDEF 会话照旧被拒绝 | 2026-12-06 写好，还没在手机上跑过（标签格式在电脑上测过） |

## 系统

| 参数 | 取值（默认关） | 作用 | 实测 |
|---|---|---|---|
| `metal_draw_phases=1` | 1（关） | Metal，诊断用：看一次绘制的处理器时间花在哪里。命令缓冲运行期间每 2 秒（开不开 metal_stats=1 都一样）打一行 `stats: draw phases:`，给出绘制次数和平均每次绘制的微秒数：驱动调用编译库之前自己做的部分（收集这次绘制的参数）、这次调用，以及库里面的各个阶段——管线第一次绘制等着色器编译完、绘制的检查、绑定检查、帧缓冲、固定状态（视口、混合、深度/模板、光栅化、裁剪框、着色器）、顶点缓冲区、各阶段的资源和常量缓冲区、着色器缓冲区/图像/采样视图/采样器、freedreno 的 `draw_vbo`、清除和其余部分——还有锁和调用本身另外花的时间。为了 Yamanote Rush 的帧率：metal_stats=1 显示库里每次绘制要 55–85 微秒，而每秒 60 帧只留出大约 20 微秒。它给编译库设置 HAKIOS_METAL_DRAW_PHASES=1；开着时每次绘制多读大约 20 次时钟 | 2026-12-23 写好；还没在手机上跑过 |
| `metal_memoryless_pool=1` | 1（关） | Metal：一个 memoryless 纹理释放时，它的内存留下来，给下一个同样形状（格式、尺寸、采样数、用途）的 memoryless 纹理用，而不是再向库（Mesa）要一个新纹理——最多留 4 个、256 MB，2 秒没人用就放掉，内存紧张时立刻全部放掉。Apple 地图一遍又一遍地新建 memoryless 的 4 倍多重采样 1125x2436 颜色目标和深度/模板目标，在苹果的 GPU 上不花什么，在这里每次都是一个新纹理（光颜色那个就约 42 MB 内存）：`stats: ca:` 行里的 "memoryless textures given memory so far"——这是累计交出去的内存，不是当前占用的，也不是内核新分配的（大部分由 Mesa 的 buffer 缓存再交出去；内核新分配多少看它的 `HakiosGPU: buffers` 行）——几分钟里从 2,927 MB 涨到 141,472 MB（[issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11)）。开了以后，最早的几个释放之后这个累计数就不再涨；`metal_stats=1` 时多一行 `stats: memoryless pool:`（多少个用了留下的内存、少分配了多少 MB、池里现在留着什么） | 2026-12-22 写好；2026-12-24 手机上（Apple 地图，9 分钟，标准地图和卫星图都看了，`metal_stats=1`）：按设计工作——累计数从 132 MB 涨到 2,724 MB（没有这个池时、在早一点的版本上，同样 9 分钟从 2,013 MB 涨到 86,985 MB，而且画得更少），2,952 个纹理用了留下的内存，两种地图都画得对。但内核的 `HakiosGPU: buffers` 行显示，开不开它内核新分配的 buffer 一样多（9 分钟里 711 个对 675 个，所有程序合计），地图每个 buffer 的耗时也没有变好（encode 7.0 对 6.7 毫秒，GPU 4.6 对 4.9 毫秒）：Mesa 的 buffer 缓存本来就在重复使用这些内存。保持关闭：量得到的东西没有一项变好。在这块 GPU 上 memoryless 纹理本来就需要真内存（见 `metal_ds_real`） |
| `metal_fd_magic=名字=值[:名字=值...]`、`metal_fd_regs=0x寄存器=值[:0x寄存器=值...]` | （关） | Metal，查 GPU 卡死用的测试开关：`metal_fd_magic` 按名字替换 freedreno 里 GPU 的一些"magic"寄存器值（`PC_POWER_CNTL`、`PC_MODE_CNTL`、`VPC_DBG_ECO_CNTL`、`SP_DBG_ECO_CNTL`、`HLSQ_DBG_ECO_CNTL`、`SP_CHICKEN_BITS` 等，这些值抄自高通的驱动，大多不知道含义）；`metal_fd_regs` 在每个命令流的固定状态最后写最多 16 个 GPU 寄存器（偏移按 Mesa 的 a6xx.xml）。每个被替换的值都会写到控制台。写错的值可能让 GPU 卡死（内核会把它复位）。为 Yamanote Rush 的卡死而写（A650 图元流里顶点和片段互相等待），不用重新编译就能试寄存器的值 | 2026-12-24 在手机上跑过（Yamanote Rush，每次 30-50 分钟）：替换的值会显示在控制台；`PC_MODE_CNTL=0xf`（50 分钟 0 次卡死，之后设成默认 17 分钟卡 2 次）和 `PC_MODE_CNTL=0x9f`（30 分钟卡 1 次）都没止住卡死 |
| `metal_loop_cap=N` | N 圈，1 = 1024（关） | Metal，诊断用：着色器的每个循环一共转满 N 圈就退出（每次调用一个计数器，所以嵌套的循环也会一起退出；`HAKIOS_AIR_LOOP_CAP`，air_finalize.c）。被截断的像素画面是错的，但这一帧能画完，不会把 GPU 卡死。为 Yamanote Rush 的卡死而写：它的卡死报告（RBBM_STATUS 0xe59485 / 0xe594a5）里着色器处理器忙，纹理单元、UCHE 和内存都闲着——是一个不碰内存的着色器在空转——而 URP 的 Forward+ 光源循环（两个 YR/Toon 变体里都有）只有读到正常的 zbin 头才会结束。编译器能证明圈数小于 N 的循环不加检查 | 2026-12-23 写好（电脑上的 ir3_compiler：YR/Toon 8487 -> 8517 条指令，2 处检查）；2026-12-23 手机上（lcap2 轮，Yamanote Rush 停在车站）：照样卡死，卡在命令流里和不开时一样的位置——卡死不是一个转不完的着色器循环 |
| `metal_draw_mark=1` | 1（关） | Metal，诊断用：每个绘制离开渲染后端时，GPU 把它的标记（freedreno 的批次号和绘制号）写进上下文控制缓冲区的一个字（RB_DONE_TS；`HAKIOS_FD_DRAW_MARK`，tools/mesa/metal/fd6-draw-mark.patch），所以这个字停在最后一个画完的绘制上。配合 `hkdrm_rd=NAME`，这个字会存进捕获文件，并在 GPU 卡住时的 late 副本里重新读一次：它后面的那个绘制就是 GPU 卡住的那个。每个绘制一个事件，每个 bin 都重放 | 2026-12-23 写好（补丁和整套补丁一起打到 Mesa 25.0.7 上，电脑上编译过 fd6_draw.cc）；还没在手机上跑过 |
| `metal_ubwc_clear=1` | 1（关） | Metal：用 UBWC 压缩的新纹理在建好时就清掉压缩标志，而不是等到 GPU 第一次写它。freedreno（25.0.7）本来就会在第一个写这个新压缩纹理的 batch 之前清掉标志——在那个 batch 的 tile 加载之前，所以加载新纹理的 pass 没问题。没写过就先读（采样、`-getBytes:`、从它复制）就不行了：读到的是内存上一个使用者留下的标志。开了以后，驱动在纹理建好时写它一次——GPU 的 2D 引擎把第一个 texel 写成零，一次提交——freedreno 为这次写清掉标志。只对 GPU 报告为压缩的纹理；从不碰 IOSurface 导入的纹理。`metal_zero_new`（默认开）会把每张新纹理整个清零，标志也在内，所以这个参数在 `metal_zero_new=0` 时才有用 | 2026-12-23 写好；还没在手机上跑过 |
| `ca_metal_watchdog=S` | 1–120 秒（关）；配合 `ca_metal=1` | Metal 上的合成器的一帧（CoreAnimation 的 `render_update`）S 秒还没返回，就结束 backboardd，让一帧里任何地方的卡死都算作 `ca_metal=1` 的一次失败（驱动自己的 10 秒上限只管每次 flush 时的那一次等待）。结束之前在日志里写下渲染线程的地址和调用它的各层；开着时每 60 秒一行，写这段时间跑了多少帧、最长的一帧多久。只在 Metal 驱动已经在 backboardd 里注册了设备时才起作用：OpenGL ES 的合成器从不被盯 | 2026-12-12 写好，能编译；还没在手机上跑过 |
| `metal_fncache_keep=1` | `1`（关） | 在这个 Metal 驱动所在的进程里，让 Apple 自己的「特化 Metal 函数」缓存跨重启保留（`FS_CACHE_REUSE_ON_REBOOT=1`，只在该进程内设置）。Metal 上的 CoreAnimation 合成器（`ca_metal=1`）用函数常量请求它的着色器变体；Metal 没缓存过的每个变体都要在渲染线程上向 MTLCompilerService 请求一次，在 K40 上要 21–52 毫秒——这就是界面第一次打开时合成器大部分的长帧（`ca_frames=1`）。对 backboardd 这样 `com.apple.*` 的程序，除非设置了这个变量，Apple 的缓存文件每次开机都会被丢掉。从第二次开机起生效，需要保留的 `/private/var`（`var_hfs=`）。 |
| `ca_metal_drill=crash` | `crash`、`hang`、`waithang`（关）；配合 `ca_metal=1` | 演练：故意让 Metal 上的合成器失败，在信任 `ca_metal=1` 的退回机制之前先亲眼看它管用——应该看到的（还没看到过）：两次短暂黑屏启动，然后是 OpenGL ES 画的主屏幕和一行 "NOT registered"。`crash`：backboardd 在 Metal 上的第 10 个命令缓冲时结束。`hang`：它第一次要等待的 flush 永远不返回——这正是 `ca_metal_watchdog` 要管的；如果 30 秒后 backboardd 还在跑，演练自己结束它，并在日志里说看门狗没管住。`waithang`：它第一次要等待的 flush 去等一个从没发出的缓冲，由驱动自己的 10 秒上限结束它。只在设备已注册时起作用：遇到两次失败记录的那次启动不受影响。只在有人在手机旁时用 | 2026-12-12 写好，能编译；还没在手机上跑过 |
| `xpcproxy_strict=1` | 1（默认 0：和以前一样） | exec 时保留身份版本（`xpcproxy_idversion`）只限 launchd（父进程 1）从根文件系统启动的 xpcproxy，不再是任何叫这个名字的程序都行。来自上游 65bfefa4、d11736c3 | 还没跑；要测 Safari 的网页进程 |
| `ramfs_swap=1` | 1 | 内存文件系统支持 renamex 的 `RENAME_SWAP` / `RENAME_EXCL`，usermanagerd 能保存它的钥匙包 | 能用，但只开它的话 SpringBoard 晚约 10 秒出来：lsd 查人格的请求变成能成功了，成功比马上失败花得多 |

## 蜂窝网络（社区移植；组装 kit 时加 `MODEM=1`）

| 参数 | 取值（默认关） | 作用 | 实测 |
|---|---|---|---|
| `bb_state=1` | 0/1（0） | 配合 `mdm_cc=1`：按 iOS 16.5 电话库的要求公布基带的启动阶段和状态——AppleBasebandPCIControl 上的 `bootstage`（开始时 0，X55 的 QMI 应答后变成 2，链路断了再回到 0）和 AppleBaseband 上的 `BasebandState`（3 已启动，4 就绪），每次变化也通知它们的客户端 | [@edi194](https://github.com/edi194)（[issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)）：开着它，他插了 SIM 卡的 POCO F3 上 LTE 数据和短信都能用（2026-12-07）；我们的手机（没有 SIM 卡）不开它也到了 "Baseband is ready"；[@quanliew28](https://github.com/quanliew28) 插 SIM 卡做的对比（2026-12-08）：不开它数据照样能用，开了反而在早期 MHI 故障时因为阶段 0 的广播多一次基带重启——所以保持关闭 |
| `wds_apn_local=1` | 0/1（0） | 配合 `mdm_cc=1`：在「设置 › 蜂窝网络 › 蜂窝数据网络」里手动改了接入点以后，iOS 推送的附着 APN（WDS 修改配置，配置号 255）由内核直接回答「成功」，不再发给 X55——X55 会拒绝，iOS 随后每 12 秒左右重启一次基带。调制解调器自己的附着配置保持不变 | [@quanliew28](https://github.com/quanliew28)（[issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)）：在他插了 SIM 卡的 POCO F3 上发现的重启循环；我们这边没跑过 |

### 通话声音（社区移植，[issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7)）

| 参数 | 取值（默认关） | 作用 | 实测 |
|---|---|---|---|
| `mdm_voice=1` | 1（关） | 配合 `mdm_cc=1`：内核不需要 `/var/db/hakios-voice/on` 这个文件也会观察通话（QMI 语音）；`voice_audio` 只对它观察到的通话起作用 | 贡献者的参数：1 |
| `voice_mailbox_early=1` | 1（关） | 配合 `voice_audio` 和 `voice_sat=1`：卫星通道一起来就建语音信箱，不等第一通电话 | 贡献者的参数：1。通话要有声音必须开：`voice_mailbox_early=0` 时电话能接通但没有声音（贡献者 2026-12-09 在合并后的 alioth 构建上的对比；这里没试过） |
| `voice_servreg_fwd=1` | 1（关） | 服务注册（QMI 服务 64）的消息经 AP 在 SDX55 和音频 DSP 之间转发 | 贡献者的参数：1 |
| `voice_codec_diag=1` | 1（关） | 第二个 QMI 语音客户端订阅调制解调器的语音编码报告；写进日志，运行结束时在启动程序的日志里再列一遍（`voice-codec:` 开头的行） | 贡献者的参数：1 |

## 2026-12-28 之前没有写进文档的

这些参数代码里早就有，但没写进过文档；是对照这台手机的代码逐个找出来的。

### GPU、OpenGL ES 和 Metal

| 参数 | 作用 | 默认 |
|---|---|---|
| `adreno_pause` | 新步骤每次提示后等待的毫秒数 | 日常 0，手动分步 2200 ms |
| `adreno_return` | GPU 诊断结束后立即回引导程序 | 0 |
| `gpu_sleep_test` | 初始化时重复测试 GPU 睡醒 | 0 |
| `gpu_test_hang` | 延时模拟 GPU 卡死 | 0 |
| `gpu_test_nomem` | 延时模拟 20 秒 GPU 分配失败 | 0 |
| `gl_gpu_trace` | 按进程记录 GL 各渲染阶段的 GPU 时间 | 关 |
| `glcensus` | 统计无程序绘制和被拒的合成功能 | 0 |
| `glcheck` | 运行 OpenGL ES 渲染自检 | 0 |
| `glframes` | 输出逐帧 GL 绘制统计 | 0 |
| `glprobe` | 按请求采集合成器帧或重载表面纹理 | 0 |
| `glprof` | 采样合成器渲染线程的执行位置 | 0 |
| `glskip` | 按程序号跳过对应绘制 | 空 |
| `gltargetcopy` | 只用 CPU 读回渲染目标 | 0 |
| `gltrace` | 跟踪指定帧或区间内的 GL 调用 | 关 |
| `gltrace_at` | 延迟指定秒数后开始跟踪 | 关 |
| `gltrace_draws` | 遇到指定绘制次数后跟踪下一帧 | 关 |
| `gltrace_function` | 合成器第几次缺少某功能后开始跟踪 | 关 |
| `gltrace_look` | 查看每次跟踪绘制中心的颜色 | 0 |
| `appgl_errors` | 记录应用最初的 GL 错误及调用 | 0 |
| `appgl_finish` | 应用呈现前等 GPU 全部完成 | 0 |
| `appgl_sum` | 每秒汇总应用画面内容 | 0 |
| `metal_fd_debug` | 指定 freedreno 调试选项 | 空 |
| `metal_fd_trace` | 记录 freedreno 分块渲染细节 | 0 |
| `metal_flutter` | 按 Flutter 框架自动放行应用 | 0 |
| `metal_gpu_trace` | 记录各渲染通道的 GPU 耗时 | 0 |
| `metal_stats` | 每两秒统计命令缓冲各阶段时间 | 0 |

### 显示、触摸和应用

| 参数 | 作用 | 默认 |
|---|---|---|
| `ca_probe` | 按次数采样合成器配置与计时 | 0 |
| `ca_vbl` | 让窗口服务器改用显示垂直同步通知 | 0 |
| `fb_diff` | 统计画面变化像素和边界 | 0 |
| `surf_events` | 启用 IOSurface 共享事件接口 | 0 |
| `fr_log` | 记录应用动画和显示回调的帧率请求 | 0 |
| `fr_min_all` | 把帧率下限扩大到所有调用方 | 0 |
| `rec_secs` | 设置保留屏幕画面的录制时长 | 0 关闭 |
| `app_images` | 记录应用加载的动态库 | 0 |
| `touch_lat` | 追踪触摸到显示的延迟 | 0 |
| `touch_sync` | 将移动事件与面板刷新对齐 | 0 |

### 相机

| 参数 | 作用 | 默认 |
|---|---|---|
| `cam_fake` | 使用软件图卡模拟摄像头 | 0，仅模式5 |
| `cam_layerlog` | 记录预览层可见性和通知 | 0 |
| `cam_sinklog` | 记录相机预览队列入队过程 | 0 |

### 声音、麦克风和 DSP

| 参数 | 作用 | 默认 |
|---|---|---|
| `adsp_return` | 步骤完毕返回引导器 | 0，仅分步 |
| `slpi_return` | 步骤完毕返回引导器 | 0，仅分步 |
| `mic_main` | 切换单麦总线时序 | 0 |
| `mic_test` | 禁用偏置或保持ADC输入的位掩码 | 0 |
| `rec_sound` | 把开始阶段的音频保存指定秒数 | 0 关闭 |
| `sound_i2c_test` | 连续读取功放型号计数 | 0，K40配置 |
| `sound_test_fault` | 定时模拟功放检查失败 | 0 |

### 基带、网络和 USB

| 参数 | 作用 | 默认 |
|---|---|---|
| `mdm_ats` | 检查调制解调器地址映射 | 0，需第4步 |
| `mdm_dma_cached` | 基带DMA使用可缓存映射 | 0，需第4步 |
| `modem_ipa_quiet` | 抑制 IPA 状态和故障诊断 | 0 |
| `modem_return` | 上游 MPSS 诊断结束后回引导程序 | 0 |
| `modem_step` | 仅运行上游 MPSS 启动的前 N 步 | 0，未启用分步 |
| `net_trace` | 记录开头若干网络帧 | 0 |
| `wifi_join` | 诊断时直接接入网络 | 0，日常站点分支不读 |
| `wifi_lx_step` | 驱动层标记点停顿时间 | 0毫秒 |
| `wifi_predeauth` | 重新接入前先结束旧关联 | 0 |
| `wifi_test_fail` | 模拟前若干次接入失败 | 0 |
| `otg_verbose` | 打印自动主机与设备角色切换详情 | 0 |
| `usb_bounce` | 指定模拟 USB 断开再连接的起始秒数，共三次 | 0 关闭 |

### 存储和内存

| 参数 | 作用 | 默认 |
|---|---|---|
| `apfs_check` | 选择 APFS 遍历、挂载或读写自检模式 | 0 |
| `ufs_bench` | 执行分区读取测速后回引导程序 | 0 |
| `ufs_check` | 校验参考分区读取，1 后台、2 立即并返回 | 0 |
| `ufs_native_bench` | 测试原生 UFS 的并行读取性能 | 0 |
| `ufs_native_check` | 逐段比对内核和引导程序的 UFS 读取结果 | 0 |
| `membench` | 启动时测内存吞吐 | 0 |
