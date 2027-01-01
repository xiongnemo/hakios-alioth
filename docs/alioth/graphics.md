# Graphics and games

[Home](../../README.md) · [中文](graphics.zh.md) · [Screenshots](gallery.md)

The compositor and applications on the Adreno 650 through Mesa (freedreno): OpenGL ES 1, 2 and 3, GLKit, SceneKit, SpriteKit, Core Image, PVRTC textures decoded on the CPU, a GPU address space per process, a hung GPU is reset after about 2 s.

## Games

OpenGL ES 1/2/3 games run on the Adreno 650 in their own process, each in a GPU address space of its own.

Minecraft PE 1.2.10: title screen, and in a world at 60 fps.

Terraria 1.2: title screen, and in a world at 60 fps.

The Sims 3 Ambitions (OpenGL ES 1, PVRTC textures decoded on the CPU): title screen, Create a Sim, at home, the
town, 62 fps.

Yamanote Rush (App Store), a Metal game: the title screen, in the cab, and the driver's log at the end of
a run (over the blurred scene). It starts, drives and finishes a run, drawn
right with the 2026-12-23 fixes (in alioth since 2026-12-23, on by default, runs in rain too, which needed
`metal_tile_unresolve`), and its vibration
works: the rails rumble under the train as they should. The GPU hang that stopped it after a few minutes is fixed
(2026-12-24, on by default). It runs at 17 to 29 frames a second (the aim is 60). Once, a frame
at a run's start showed bands of an older frame near the top.
How Metal works on this port and what is missing: [Metal](#metal) below.

## Graphics

[GPU Check](https://github.com/xiongnemo/ios-gpu-check) tests every graphics capability a game may need, one at a
time: 81 of 83 passed when these were taken, the two left need Metal, which the port did not have then (see Metal below).

## Metal

On 2026-12-13 the Metal tab passed 98 of 101 tests. The experimental `metal_plugin=1` also passed the device discovery check. Later builds changed this default.

iOS's own Metal framework stays, what is under it is this port's:

- **The device.** Installed apps get an `MTLDevice` from the port's driver (`/redwood/lib/libhakios.metal.dylib`):
  command buffers, render and compute encoders, buffers, textures, IOSurfaces and drawables. The system's own programs
  stay on OpenGL ES unless `ca_metal=1` (off by default). Apple’s device discovery also finds the driver through `metal_plugin`, enabled by default for Apple Maps.
- **The shaders.** An app's Metal shaders come as Apple's AIR (LLVM bitcode). The port translates AIR into Mesa's NIR
  (`tools/mesa/metal/air`), and Mesa's ir3 compiler -- the one Linux uses for Adreno GPUs -- compiles that for the
  Adreno 650. Translations are kept in a cache on disk.
- **The GPU work.** What the encoders record is replayed into Mesa 25.0.7's Gallium freedreno driver
  (`/redwood/lib/libhakios.air.dylib`), which writes the Adreno's command streams, the kernel's GPU driver runs them.
  freedreno draws in tiles in the GPU's own memory (GMEM), as Adreno GPUs are made to.

Tested: Map draws with Metal at about 60 fps. SceneKit, SpriteKit, Core Image and Flutter run on it. System Check's
Metal tab passed 125 of its 130 tests on a 2026-12-23 test build (4 skipped). The one that failed, `metal.services`,
passes on the default build since 2026-12-24 (the accelerator names the port's Metal plug-in). Yamanote Rush plays (Games, above). The Metal boot arguments (`metal_*`) are listed in
[docs/alioth/boot-args.md](boot-args.md).

A GPU hang that stopped Yamanote Rush after 3 to 11 minutes is fixed (2026-12-24, on by default). The GPU's counters
showed vertex and fragment work each waiting for the other while draws of two different programs were on the GPU at
once. The driver now waits for the GPU to go idle before a draw whose program changes (`metal_fd_sync_prog`, `=0` turns
it off). On the phone the game then played 60 minutes without a hang, with `metal_fd_sync_prog=0` it hung 5 times in
30 minutes (2026-12-25). System Check 1.9's `metal.prog.overlap` checks for the overlap itself: it passes with the wait
and fails without it. Should the GPU hang anyway, the kernel resets it after about 2 seconds and the app goes on
drawing (`gpu_hang_forgive`, on by default).

Not there yet:

- **Speed in heavy 3D.** Yamanote Rush runs at 17 to 29 frames a second, held back by the GPU: its scene, drawn with
  4x multisampling, takes about 44 ms a frame because its 2.7 million triangles are processed again for every tile,
  sorting them into tiles (binning) and the shadow pass take about 7 ms each.
- **The compositor on Metal** is off by default (below).

- The system's own programs (the home screen) draw with OpenGL ES. The compositor can run on Metal (`ca_metal=1`, off by
  default): the screens tried so far draw right (2026-12-14), but it is not yet as smooth as with OpenGL ES. Measure is
  left out of the system image. Apple's Maps is in it again since 2026-12-24 and draws with the port's Metal driver
  (given to it by default through Metal's own discovery, `metal_plugin`): on the phone its map tiles load over Wi-Fi
  without a SIM and the standard map and the satellite view draw right, directions, search and transit were not tried.

On 2027-01-01 System Check build 91 reported 166 Metal tests passed, 0 failed, 0 crashed, 44 skipped (of 210; the skipped ones ask for what this driver says it does not have, or for a boot argument that was off). Its `metal.bounds` group uses every slot, size, format and mip level Metal allows and looks for writes beside them. With build 74 the same kernel passed 84 of the GPU tab and 444 of Pixels with 15 skipped. See [the boot arguments](boot-args.md) for the `metal_split_zs` comparison and [#19](https://github.com/xiongnemo/hakios-alioth/issues/19).
