# 图形与游戏

[项目首页](../../README.zh.md) · [English](graphics.md) · [实机截图](gallery.zh.md)

系统合成和 App 都通过 Mesa（freedreno）在 Adreno 650 上渲染：OpenGL ES 1、2、3，GLKit、SceneKit、SpriteKit、Core Image，PVRTC 纹理由处理器解码，每个进程独立的 GPU 地址空间，GPU 卡死约 2 秒后自动复位。

## 游戏

OpenGL ES 1/2/3 游戏在自己的进程里用 Adreno 650 渲染，每个进程有独立的 GPU 地址空间。

Minecraft PE 1.2.10：标题画面，以及在世界里走动，60 帧。

Terraria 1.2：标题画面，以及在世界里，60 帧。

The Sims 3 Ambitions（模拟人生 3 梦想大道，OpenGL ES 1，PVRTC 纹理由处理器解码）：标题画面、创建人物、
在家里、小镇，62 帧。

Yamanote Rush（App Store 上的 Metal 游戏）：标题画面、驾驶室，以及跑完一趟后的乘务日志（背景是模糊的
场景）。能进游戏、能开车、能跑完一趟，带上 2026-12-23
的修复（2026-12-23 起在 alioth 里，默认开，下雨的关卡也对了，靠的是 `metal_tile_unresolve`）画面是对的，振动反馈也正常，列车压过铁轨时的震动和应有的一样。
玩几分钟后 GPU 卡住的问题已经修好（2026-12-24，默认开）。
还没做到的：每秒 17 到 29 帧（目标是 60），有一次，一趟开头的一帧在上方显示了几条旧画面。Metal 在这个移植上怎么工作、还缺什么：见下面的 [Metal](#metal)。

## 图形

[GPU Check](https://github.com/xiongnemo/ios-gpu-check) 逐项测试游戏可能用到的每一种图形能力：83 项通过 81 项，
剩下两项需要 Metal，截图时这个移植还没有（最新结果见下文）。

## Metal

2026-12-13，Metal 页的 101 项测试通过了 98 项，另开 `metal_plugin=1` 后，设备发现那项也通过了。后来的版本调整了默认值。

iOS 自己的 Metal 框架不动，下面那层是这个移植自己的：

- **设备。** 安装的 App 拿到的 `MTLDevice` 来自本移植的驱动（`/redwood/lib/libhakios.metal.dylib`）：命令缓冲区、
  渲染和计算编码器、缓冲区、纹理、IOSurface 和 drawable。系统自己的程序仍用 OpenGL ES，除非 `ca_metal=1`
  （默认关）。苹果地图默认通过 `metal_plugin` 找到它。
- **着色器。** App 的 Metal 着色器是 Apple 的 AIR（LLVM bitcode）。本移植把 AIR 翻译成 Mesa 的 NIR
  （`tools/mesa/metal/air`），再由 Mesa 的 ir3 编译器（Linux 给 Adreno 用的那个）为 Adreno 650 编译。翻译结果
  缓存在磁盘上。
- **GPU 的活。** 编码器记下的东西在 Mesa 25.0.7 的 Gallium freedreno 驱动（`/redwood/lib/libhakios.air.dylib`）里
  重放，由它写出 Adreno 的命令流，内核里的 GPU 驱动去执行。freedreno 按 Adreno 的设计分块（tile）在 GPU 自己的
  内存（GMEM）里画。

测过的：地图用 Metal 画，约 60 帧，SceneKit、SpriteKit、Core Image 和 Flutter 跑在它上面，System Check 的 Metal
页在 2026-12-23 的测试版上 130 项过了 125 项（4 项跳过），没过的那项 metal.services 从 2026-12-24 起在默认版本上
也过了（加速器默认报出移植的 Metal 插件）。Yamanote Rush
能玩（见[游戏截图](gallery.zh.md#游戏)）。Metal 的开机参数（`metal_*`）在 [docs/alioth/boot-args.zh.md](boot-args.zh.md)。

玩 Yamanote Rush 3 到 11 分钟后 GPU 卡住的问题已经修好（2026-12-24，默认开）。GPU 的计数器显示，两个不同程序的绘制
同时在 GPU 上时，顶点和片元的工作在互相等，现在驱动在程序切换的那次绘制之前先等 GPU 空闲（`metal_fd_sync_prog`，
`=0` 关掉）。手机上，游戏这样玩了 60 分钟没有卡住，用 `metal_fd_sync_prog=0` 时 30 分钟卡了 5 次（2026-12-25）。
System Check 1.9 的 `metal.prog.overlap` 直接检查这种重叠：有这个等待时通过，没有时不过。万一 GPU 还是卡住，内核约
2 秒后复位它，应用接着画（`gpu_hang_forgive`，默认开）。

还没做到的：

- **重 3D 的速度。** Yamanote Rush 每秒 17 到 29 帧，卡在 GPU 上：它的场景用 4 倍多重采样，一帧约 44 ms，
  因为场景里 270 万个三角形在每个分块里都要重新处理一遍，把三角形分到各块（binning）和阴影各约 7 ms。
- **合成器用 Metal** 默认关（见下）。

- 系统自己的程序（桌面）画图用的是 OpenGL ES。合成器可以改用 Metal（`ca_metal=1`，默认关）：试过的界面都画得对（2026-12-14），但还没有 OpenGL ES 时流畅。测距仪不在系统镜像里。苹果地图从 2026-12-24 起重新放进系统镜像，用移植的 Metal 驱动画（默认通过 Metal 自己的发现机制交给它，`metal_plugin`）：手机上没有 SIM 也能通过 Wi-Fi 加载地图，标准地图和卫星视图都画得对，导航、搜索和公交没试过。

2027-01-01 的 System Check 第 91 版中，Metal 共 210 项，通过 166 项，失败 0 项，崩溃 0 项，跳过 44 项（驱动没有声明支持的功能，或者对应的开机参数没开）。其中 `metal.bounds` 这一组会用到 Metal 允许的每个槽位、大小、格式和贴图层级，并检查旁边的内存有没有被写坏。同一个内核用第 74 版测，GPU 通过 84 项，Pixels 通过 444 项、跳过 15 项。分离深度和模板附件的对照见[开机参数](boot-args.zh.md)里的 `metal_split_zs` 和 [#19](https://github.com/xiongnemo/hakios-alioth/issues/19)。
