# Boot-args for development and tests

English · [中文](boot-args-dev.zh.md)

What a user of the phone sets is in [boot-args.md](boot-args.md). These are for whoever works on the port: they trace,
measure, step through a start, pretend a fault, or try something that was never made a default. **None is needed for a
phone that is used**, each is off unless given, and some make the phone slow, stop it on purpose, or go back to the
loader. A log says at the start which ones were in effect.

They work as the others do: appended to `devices/redmi-k40/boot.args` before the payload is built. With several of them
in one row, or where a row says "with", they belong together.

## Fewer wakeups at rest

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `usb_idle_ms=N` | ms, 5–200 (off) | the device side's USB thread looks at the controller every 1 ms, cable or not (~1000 wakes a second, the kernel's busiest at rest); with no VBUS from outside (no computer's cable, as the PMIC sees it every 250 ms) it looks every N ms; VBUS back: every 1 ms again | written 2026-12-06, not yet run on the phone |
| `keys_let_go=1` | 1 | a side or volume key held while the PMIC stops answering is let go after 1 s, and pressed again if it is still held when the PMIC answers (from upstream acaa7f1b, 7d80dc23) | not run on the phone yet |
| `wifi_ps_dark=1` | 1 (off) | the Wi-Fi station's power save (ath11k's WMI sta power-save mode) on while the panel sleeps, off when it wakes -- it was off from the start, so every beacon reached the phone's processor. Nothing changes without a joined network | written 2026-12-06, not yet run on the phone |
| `wifi_leave_quiet=1` | 1 (off) | a leave asked with no network joined no longer tells wifid "link down". wifid sends one or two leaves before every join; after Forget This Network nothing is joined, and the false link-downs reached wifid during the next join of an 802.1X network, which then gave up (-3905) before the join reached the driver: the re-join after Forget failed within ~40 ms. 0: as before | the cause read from an 802.1X test run's log; verified on the phone 12-06 (run 150659): Forget This Network, then the same 802.1X network joined again -- the certificate prompt, then the key 2.4 s after the association |
| `wifi_set_root=1` | 1 (default 0: as before) | Apple80211 set requests (join, key, power, leave, scan) are root's, as Apple's driver has it. Gets stay anybody's. wifid is root. The system's eapolclient (started by configd, wifid or launchd) keeps CIPHER_KEY and PMK_CACHE_CLEAR whatever its uid, so 802.1X joins go on. Each process's uids are logged with its first set request, switch or not. From upstream b26b7041 | not yet run (12-06: compiles) |
| `wifi_rssi_bounds=1` | 1 (default 0: refused, as before) | RSSI_BOUNDS (106), which wifid asks once at start, is answered: version 1, -19, 65, and a threshold of -80 dBm (`wifi_rssi_threshold=DBM`, -127 to -1). Upstream found that without it auto-join turns known networks down. The layout is upstream's; 16.5's was not checked. From upstream 876a7887 | not yet run |
| `wifi_wpa3_refuse=1` | 1 (default 0: as before) | A join asking only for WPA3 Personal (SAE) or PSK-SHA256 is refused at once, by name, and the network joined before stays. A WPA2/WPA3 network joins as WPA2; 802.1X is not refused. From upstream d02a3a4c | not yet run |
| `sensor_dark=1` | 1 (off) | backboardd's library looks at the orientation every 100 ms and the light every 250 ms; while SpringBoard has blanked the screen, once a second each -- back to the usual pace within a second of the screen coming on | written 2026-12-06, not yet run on the phone |

## Touch

| boot-arg | values | what it does | measured |
|---|---|---|---|
| `touch_lift=1` | 1 (default 0: as before) | Fingers that are down are lifted once no report has been believed for 250 ms (`touch_lift_ms=N`, 50–5000). With it, a FocalTech slot event other than down or contact is a lift, and a report that counts no finger but has one down is not believed. From upstream 5a0f8bff, fb456cc7 | not yet run; a still long press is the test |
| `touch_guard=1` | 1 (default 0: as before) | /dev/hakios-touch: one reader (the first to open it, backboardd; root aside, EBUSY for a second). Writes are root's, and those of backboardd (the USB keyboards' lights), bluetoothd (`bt_hid`) and assistivetouchd (`at_home`), each checked by its path and its parent launchd. Any other program gets EPERM. From upstream cc73dc8c | not yet run |
| `touch_dark_stop=1` | 1 (off) | with the display off the touch screen is looked at every 50 ms; with this, not at all while iOS wants no touch (backboardd's TouchDetectionMode 0xff: the display off with Tap to Wake off) -- until the display is on again. Tap to Wake on: every 50 ms as before | written 2026-12-06, not yet run on the phone |

## Graphics

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `mesa_cache_files=1` | 1 (default off) | the shader caches of OpenGL ES and Metal (Mesa's, in each program's Library/Caches/hakios-mesa) as one file per entry instead of Mesa's database, whose every read and write takes a process lock and two file locks: the six shader compile threads no longer queue on it | not run on the phone yet |
| `gl_flush_why=1` | 1, or a process name (default off) | OpenGL ES, a diagnostic: freedreno says about every 5 s why batches were flushed in the middle of frames (`tools/mesa/fd-flush-why.patch`, HAKIOS_FD_FLUSH_WHY): "fd-flush-why:" lines on the console -- batches a frame by kind (GMEM with its bins and colour restores, sysmem, empty, nondraw), what flushed them (a draw or a blit reading what another batch draws, a second writer, a dependency, glFlush), the framebuffers drawn on again after such a flush ("reopened"), and the 8 most frequent (writer framebuffer, resource, reader) triples. `gl_flush_why=NAME`: only the processes whose name has NAME in it (`backboardd`, the compositor); frames are counted at the compositor's frame ends. Nothing is drawn differently | written 2026-12-10, compiles; not run on the phone yet |
| `gl_restore_sysmem_draws=N` | 1–4096 (default off) | OpenGL ES: any batch that would restore a colour buffer into GMEM and has N draws or fewer is rendered in system memory -- not only a continuation of a split, as with `gl_reopen_sysmem`, but e.g. the frame's first batch on a target drawing over the last frame's pixels (`tools/mesa/fd-reopen-sysmem.patch`, HAKIOS_FD_RESTORE_SYSMEM_DRAWS); GMEM is kept for the same batches. Every process with our OpenGL ES. With both, a continuation of a split counts as `gl_reopen_sysmem`'s. With `gl_flush_why` the "sysmem rules:" line says "restore rule (N ..) moved R (draws D)" | 2026-12-11, N=16: alone it moved next to nothing (0.01–0.35 batches a frame); with `gl_fbfetch_sysmem` the GMEM restores nearly vanished but the GPU time a frame did not fall and the frames came out worse (4 census boots), so it stays off |
| `metal_zonly_sysmem=1` | 1 (off) | freedreno renders a Metal render pass that draws into a depth (or depth/stencil) attachment only -- no colour attachment, one sample -- of 1 Mpx or more in system memory instead of in tiles: a shadow map. Yamanote Rush's 4096x2048 shadow pass took 7.35 ms a frame in 33 tiles (each tile replays the draws that reach it, after a binning pass, and writes its depth out) and 2.3 ms where freedreno had put it in system memory itself (`metal_gpu_trace=1`, 2026-12-23). `tools/mesa/metal/fd-zonly-sysmem.patch` (HAKIOS_FDM_ZONLY_SYSMEM); a pass that must stay in tiles stays; `metal_fd_trace=1` logs which | written 2026-12-23; the patch applies to the Metal series and the file compiles; not run on the phone yet |
| `metal_ir3_debug=FLAGS` | Mesa's `IR3_SHADER_DEBUG` names, comma-separated (off) | sets `IR3_SHADER_DEBUG` for Metal processes, so the shader compiler (ir3) can be run with its test switches -- for example `metal_ir3_debug=nopreamble` (no shader preambles), `nouboopt` (no uniform-buffer lowering), `nocache` (no ir3 disk cache). ir3's disk cache keys on these flags; our own translation cache sits before ir3. A test road for bisecting GPU hangs and wrong pictures, not a fix | written 2026-12-23; not run on the phone yet |
| `metal_ir3_stats=1` | 1 (off) | a diagnostic: the shader compiler says every program it gives out -- compiled, or served from its disk cache -- on the console as an `ir3[NAME PID]:` line: stage, name, instruction and nop counts, full and half registers and the footprint in vec4 the thread-size rule uses, branch stack, the thread size it runs at (64 or 128 wide), waves, constlen (ir3's `HAKIOS_IR3_STATS`, our patch `tools/mesa/metal/ir3-stats-line.patch`). Which programs run 128 wide could only be read from an `hkdrm_rd` capture before. Nothing compiled changes | written 2026-12-23 (the function built and run on the PC); not run on the phone yet |
| `metal_mixed_sizes=1` | 1 (off) | Metal: a render pass whose attachments differ in size is drawn as Metal draws it, over the smallest of them (or over the pass's `renderTargetWidth` x `renderTargetHeight` when given and smaller); every attachment is bound as it is and its pixels outside that area are left alone. Without it such a pass is left out by name ("colour attachment 1 is 384x640 and attachment 0 is 6x10": CoreAnimation's variable blur on Metal, 8.3 dB against OpenGL ES in `ca_metal_probe --effects`). freedreno's tiles round a pass's area up to 16 x 4 pixels, so a batch whose area is not a multiple of that and has a larger attachment is rendered in system memory (`tools/mesa/metal/fd-mixed-sysmem.patch`, HAKIOS_FDM_MIXED_SYSMEM); one that must stay in tile memory (framebuffer fetch, multisampling) stays, and `metal_fd_trace=1` names it. For one program without a boot of its own: HAKIOS_METAL_MIXED_SIZES=1 and HAKIOS_FDM_MIXED_SYSMEM=1 in its environment | written 2026-12-12; the library and the driver compile, the patch applies in the Metal series; not run on the phone yet |
| `metal_usage_relax=1` | 1 (off) | texture usage as a hint, as on Apple's GPUs (upstream common 6ed22de7, and 22e6af71's idea): usage bits past MTLTextureUsage's published ones are taken as hints instead of refusing the texture; ShaderAtomic counts as a write; a colour texture made without ShaderRead is still made sampleable where the GPU allows it, so a draw that samples it is served instead of refused | written 2026-12-06, compiles; not yet run |
| `metal_fc_locations=1` | 1 (off) | the Metal translator works out a texture, buffer or sampler index that a shader computes from its function constants (upstream common 80dfcc2e's idea): the module's static initializers are run on the pipeline's constants, and an argument whose predicate comes out false is no resource at all. VideoToolbox's transfer kernels name every texture this way. Off: such a shader is refused by name. Before 2026-12-06 it was bound at index 0 in silence | PC corpus: 3,628 → 3,631 translated (3 VideoToolbox transfer kernels), none lost; with a transfer's constants, VTMTSComputeFunction1x1's textures come out at their own indices; the PC debug ir3 rejects VTMTSComputeFunction1x1 with all constants 0 (NIR validation in ir3's own passes); not yet run on the phone |
| `metal_strict=1` | 1 (off) | Metal: a draw, dispatch or blit the driver refuses fails its whole command buffer instead of being left out (since 2026-11-16). Since 2026-12-10 also: a call for a feature the driver does not have (tessellation, indirect command buffers, tile shading, function tables, mesh stages, more than one viewport or scissor rectangle, a line width other than 1, vertex amplification, counter sampling) fails its command buffer at that point, with an error that names the feature and the call; a pipeline that links functions, or whose fragment shader uses raster order groups, is refused. Without it each such call is counted (metal_stats=1's `refused:` line, which also counts the compiler library's refusals) and named once on the console, and the call degrades as before | the 2026-12-10 part: written, compiles; not run on the phone yet |
| `metal_draw_trace=N` | N seconds (1–86400), or `file` (off) | a diagnostic: one frame's whole draw list on the console, as `draw trace:` lines. Made for Yamanote Rush, whose UI hints are drawn nowhere: Unity's UI masks use the stencil, and `metal_stats=1`'s pass shapes say nothing of the draws inside a pass. About N seconds after a Metal process's first command buffer, the next frame -- from one `-presentDrawable:` to the next, or the next 8 command buffers if the process does not present -- is said in the order it is encoded. Each render pass: its attachments (MTLPixelFormat number, sample count, size, load and store actions, clear values, resolve and how), and at its end its draw count and final depth/stencil store actions. Each draw, on one line: its pipeline (each stage's function name with the hash that `metal_dump_air=1` puts in its `air-NAME-HASH.bc` file name -- Unity names every function `xlatMtlMain`), primitive, vertex/index/instance counts, cull mode and winding, the depth/stencil state (depth compare and write; front and back stencil compare, fail / depth-fail / pass operations, read and write masks) with the reference values in force, each colour attachment's blend factors, operations and write mask, scissor and viewport, and the fragment stage's textures (format, size, sample count) and samplers. Compute dispatches (kernel, grid) and blits (kind) too. A texture is named `#` and 6 hex digits, so a render target can be followed to where it is sampled; two `legend:` lines at the frame's start say what the numbers mean. A copy of the frame goes to `drawtrace-PID-K.txt` in the app's temporary directory (its container's `tmp/`), in case the console drops lines. A second trigger: a file named `hk-draw-trace` made in that same directory records the next frame (looked for once a second; the driver deletes it, so making it again asks again). `metal_draw_trace=file`: that trigger only. Every Metal process traces, unless `metal_draw_trace_procs=NAME[,NAME...]` is given: then only the processes whose name contains one of the NAMEs (as `hkdrm_rd=`; the name is the one in the driver's `aliothmetal[NAME PID]` lines). At most 4000 lines a frame. The frame being said is slow (every line goes to the console); off, the cost is one test a draw | written 2026-12-23; not run on the phone yet |
| `metal_skip_draws=PREFIX[,PREFIX...]` | pipeline label prefixes, at most 8; a space written `_` (off) | a test road: every draw whose render pipeline's label begins with one of them is left out, in any pass (a draw that carries its pass's clears is still drawn); the first draw left out of each is logged once. Made for Yamanote Rush's GPU hang, which comes in the first command buffer that draws with `YR/CabGlass` (the cab's window): `metal_skip_draws=YR/CabGlass` tells whether that draw is what hangs | written 2026-12-23; not run on the phone yet |
| `gpu_perf_s=N` | 1-60 (off) | a profile of the shader processors: every N s while the GPU has work, one kernel line `adreno: gpu perf:` with the time, the core's speed and the twelve SP counters the hang watch reads since the last line -- cycles busy, with the ALUs working, stalled on the VPC and on the RB, and the eight of `gpu_hang_sp=` (by default stalled on the texture unit, wave context cycles, FS / VS stage wave cycles, waves waiting / idle / in a long sync / at a join). What a GPU-bound app's shaders spend their cycles on | written 2026-12-23; first phone runs 2026-12-23 (Yamanote Rush) |
| `gpu_hwcg=1` | 0 / 1 (off) | the 3D core's hardware clock gating as Linux sets it for the A650 (a6xx_set_hwcg with the a650_hwcg table: the shader processors' clock stopped, 49 registers, the clock back, RBBM_CLOCK_CNTL 0x8aa8aa82), at every start of the core. Without it the gating registers keep their reset values (no gating, every clock running). A test road for the Yamanote Rush GPU hang | written 2026-12-23; not run on the phone yet |
| `gpu_acd=1` | 0 / 1 (off) | an experiment, with `gpu_opp=1` only: the vendor's adaptive clocking (ACD, which stretches the GPU clock when its supply droops) -- the phone's own per-level `qcom,acd-level` values sent to the GMU as an ACD table and the feature turned on (as the vendor's driver does; Linux does not for the A650). The always-on processor is not told, so the supply keeps its full margin; refused by the GMU, the GPU goes on without ACD | written 2026-12-23; not run on the phone yet |
| `fb_layers_up=1` | 1 (off) | the display stacks the layers CoreAnimation hands it the other way up: layer 0 (an app's full-screen CAMetalLayer, e.g. Apple Maps with `metal_procs=Maps`) at the bottom and CoreAnimation's own frame -- the app's buttons and sheets, with a see-through hole where the Metal layer shows -- blended over it; a frame of two layers is then never shown straight out of the app's layer with the frame left out. Without it layer 0 is on top and the frame under it is not drawn at all when layer 0 is opaque: what [issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11) saw as Maps' controls flickering, going away or showing under the map while a screenshot (CoreAnimation's own composition) had them right. One boot's question: which way up Apple means is not settled here. The cost: such frames are composed by the processors (14–20 ms a frame) | written 2026-12-19; not run on the phone yet |
| `fb_compose=1` | 1 (off) | the display puts a frame of two layers of the display's size -- an app's full-screen CAMetalLayer (a game such as Yamanote Rush, Apple Maps with `metal_procs=Maps`) under CoreAnimation's own frame (the AssistiveTouch dot, the home indicator, the app's controls) -- into the panel's memory in one pass: each pixel written once, CoreAnimation's frame blended over the app's layer only where it has something to show, the panel's memory never read back. It includes `fb_layers_up=1`: that is the order (QuartzCore gives a layer the display's own plane only when the layer is opaque, and leaves its own frame clear above it). With `fb_layers_up=1` alone such a frame took 240 ms (the blend read the panel's write-combined memory back, uncached, pixel by pixel) and the dot and the home bar blinked (the panel is sent the buffer being drawn into at every TE: first the game without them, then with them). A line every 5 s says how many frames had two layers, how often the frames went between one layer and two, and what fb_compose did | written 2026-12-21; host test `fb_compose_test` (the same pixels as the two passes); not run on the phone yet |

## Camera

| boot-arg | values | what it does | measured |
|---|---|---|---|
| `af_probe=1` | 1 (default: off) | a diagnostic: each frame-metadata key CMCapture looks up is logged once per call chain, and CMCapture's autofocus state (FigImageControl's fields at 16.5 20F66's offsets) whenever it changes | 11-30: showed the wait for AFOperationCompleted (run 093515) |
| `cam_graphlog=1` | 1 (off) | a diagnostic in mediaserverd: each node output of the capture graph that hands on a picture is logged at its 1st and 2nd picture and every 100th -- the node, the output (for the camera's source node: video capture, preview or still image), the node it goes to, the picture's size and pixel format, and how many ms after the frame's time stamp it was handed on. Shows where the camera's pictures go and which step makes them late | written 2026-12-15; not run on the phone yet |

### The compute DSP (cDSP): checks 1-3 pass on the phone

| boot-arg | values | what it does | measured |
|---|---|---|---|
| `cdsp_cached=1` | 1 (default: off) | map the new process's memory and the pages the DSP asks for its heap (apps_mem, ADD_PAGES) as cacheable, inner-shareable memory, as Android's device tree marks the compute context (`dma-coherent`). By default they are non-cacheable; the call buffers, the DSP log's ring and check 6's buffers stay that way | not run on the phone yet |
| `cdsp_msgd=1` | 1, or a level filter `0x...` (default: off) | the DSP's own log messages (FARF / HAP_debug from the phone's shell and the code it runs) in the loader's log as `cdsp: dsp says: ...`, so that a failure on the DSP's side explains itself. Once the process is created, the shell's built-in adspmsgd is asked to write them into a 64 KB ring in our memory (the way Android's FastRPC library asks it), and the RUNTIME levels are switched on; a thread reads the ring every 20 ms. At most 25 messages a second and 600 per run are printed (the rest are counted), each cut to 240 characters. `1` = filter 0x1f001f (levels LOW to FATAL, the FastRPC framework's too, as Android uses); a filter sets bit N for HAP level N | not run on the phone yet |
| `cdsp_pause=MS` `cdsp_quiet=1` `cdsp_delay=S` | (500) (off) (0) | a pause after each announced step, so the log reaches the computer; only the summary lines to the loader's log; a start S seconds after the root | not run on the phone yet |

## Bluetooth keyboards and mice

| boot-arg | values | what it does | measured |
|---|---|---|---|
| `bt_trace=1` | 1 (default: off) | a diagnostic: bluetoothd's HCI commands and events on the console (each with its status; counts by opcode and the LE addresses it set at each scan or connection) and pairing's SMP messages | found the 0xfd48 answer (11-30) |
| `bt_hid_test=1` | 1, with `bt_hid` (default: off) | a diagnostic without a radio: bluetoothd makes a pretend keyboard and mouse and, every 30 s from 120 s after its start, 12 times, types "hakios" and moves the pointer; backboardd logs its pointer controller's motion | 11-30: the keys reached Spotlight, the pointer's model moved (runs 120418, 142703) |

## USB host mode (OTG)

| boot-arg | values | what it does | measured |
|---|---|---|---|
| `otg_debug=1`, `otg_poll_us=N` | with `otg=3` | libpayload says what it does; the polling interval (500 to 20000 µs, default 2000) | |
| `usbmsc_quiet=1` | 1 (off) | a test for USB disks dropping off: no command until 2 s after a disk is enumerated, no START STOP UNIT, a disk's ready check every 10 s instead of each second, the GPT's entries in one read (about 7 reads at attach instead of 134); a device that goes before it became a disk is said | written 2026-12-06, not yet run on the phone |

## Persistence (iOS's data on Android's DSU)

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `var_fix=1`, `var_fix=2` | 1 or 2 (off), with `var_hfs=` | on the kept data volume, once before launchd: the system containers (`/private/var/containers/Data/System`, `Shared/SystemGroup`) that lost their ACL. containermanagerd makes every directory inside such a container nobody's (4294967294, -2) with mode 0000 and opens them with an ACL on the container's root (group systemusers, gid 299: an inherit-only entry with every right, which the kernel hands down to all that is made inside, and add_file / add_subdirectory / extended attributes on the root itself). `var_store` never saved ACLs (they live in `com.apple.system.Security`, which listxattr does not show), so a container restored from a store keeps its 0000 directories without the ACL: on 12-12 mobileactivationd (501) could not make `Library/internal`, crashed every 10 s, and lsd, eapolclient (no 802.1X join) and apsd, which wait on it, hung. Only a container whose root has no extended ACL while a 0000 / -2 directory sits in it (down to 4 levels) is touched; every other one is left as it is. 1: the ACL is put back in place, the data kept -- each directory and file below the root without an ACL gets the entry the kernel would have handed down, then the root its two entries; no owner or mode is changed; 2: such a container is moved aside (`.broken-NAME-SECONDS`, beside it) and containermanagerd makes it again. Lines: the root ACL used (held against the first container root that has one; should they differ, that root's is used and a line says so), one line a container, then `var_fix: N containers checked, M without their ACL, K repaired` (`K moved aside` with 2); a boot from memory says one line and does nothing. The test root's `aclinfo [-r DEPTH] PATH...` shows a path's mode, owner, file flags and ACL | this version written 2026-12-12, not yet run on the phone (compiled, and its ACL inheritance and text code tried on the PC). The first version (12-12: every container with a 0000 directory moved aside) ran and moved healthy containers too |
| `var_store_guard=1` | 1 (off), with `var_store=1` | `var_store` writes nothing into its slots (the save at a run's end, or `var_store erase`) while an HFS Plus volume in `darwin` reaches into them, and says why: it reads the volume header 1024 bytes into `/dev/rufs_darwin_data`, and where the volume starts from the two devices' sizes. On the DSU's `darwin` the kept volume (`var_hfs=`) runs from block 256 to the end, over both slots, so a run from memory with `var_store=1` would save over it (a run with the volume mounted is refused by the kernel anyway). A volume that cannot be looked at counts as in the way | written 2026-12-12, not yet run on the phone (its decision tried on the PC with made-up headers and sizes) |
| `var_store_acl=1` | 1 (off), with `var_store=1` | `var_store save` keeps each file's and directory's extended ACL as well, as text, with its extended attributes (under a name no attribute can have, so an older `var_store` passes it by). `var_store load` puts back every ACL a store holds, switch or not -- a directory's after its contents. Without it a store has no ACLs (they are no extended attribute a program can list), and system containers restored from it lose what opens their directories (`var_fix=`). A store saved without it loads as before | written 2026-12-12, not yet run on the phone (the ACL text round trip tried on the PC) |

## CPU and temperature

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `psci_probe=1` | 1 | read-only: the PSCI version and idle features, in `sysctl kern.hakios.psci` | PSCI 1.1; CPU_SUSPEND with OS-initiated mode and the extended state ID; no SYSTEM_SUSPEND |

## NFC

| boot-arg | values (default) | what it does | measured |
|---|---|---|---|
| `nfc_poll_v=1` | 0–1 (0) | A diagnostic: NFC-V (ISO 15693) polled too, only to show such a card in the kernel log; it is not read | 12-05: the chip takes the four-technology poll |
| `corenfc_ndef=1` | 1 (off) | Core NFC's NDEF reader sessions (`NFCNDEFReaderSession`): ISO-DEP A/B, FeliCa and Type 2 tags (NTAG, MIFARE Ultralight) polled, a tag's NDEF message read (Type 2: CC and TLVs; Type 4: the NDEF application; Type 3: system 12FC as the card's first system) and given to the app as nfcd does; `readNDEF` / `queryNDEFStatus` answered (read only: status read-only); tag sessions get Type 2 tags as `NFCMiFareTag`. Without it NDEF sessions are refused as before | written 2026-12-06, not yet run on the phone (tag formats tested on the PC) |

## System

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `metal_draw_phases=1` | 1 (off) | Metal, a diagnostic: where one draw's processor time goes. Every 2 s while command buffers run (with or without metal_stats=1) a `stats: draw phases:` line gives the draws and, in microseconds a draw: the driver's own part before it calls the compiler library (the draw's arguments gathered), the call, and inside the library its phases -- a pipeline's first draw waiting for its shaders' compile, the draw's checks, the binding checks, the framebuffer, the fixed state (viewport, blend, depth/stencil, rasterizer, scissor, shaders), the vertex buffers, the stages' resources with their constant buffers, their shader buffers / images / sampler views / samplers, freedreno's `draw_vbo`, the clears and the rest -- and what the lock and the call itself add. For Yamanote Rush's frame rate: metal_stats=1 says 55-85 us a draw in the library, and 60 frames a second leave about 20 us. Sets HAKIOS_METAL_DRAW_PHASES=1 for the library; about 20 clock reads a draw while on | written 2026-12-23; not run on the phone yet |
| `metal_memoryless_pool=1` | 1 (off) | Metal: the memory of a memoryless texture that goes is kept and given to the next memoryless texture of the same shape (format, size, samples, usage) instead of a new texture from the library -- up to 4 of them and 256 MB, let go of after 2 s unused and all at once under memory pressure. Apple Maps makes its 4x multisample 1125x2436 colour target and its depth/stencil target memoryless again and again, which costs Apple's GPU nothing and costs this one a new texture each time (~42 MB of memory for the colour one): the `stats: ca:` line's "memoryless textures given memory so far" -- a running total of memory handed out, not of memory held, nor of memory the kernel made (Mesa's buffer cache hands most of it out again; the kernel's `HakiosGPU: buffers` line counts what it makes) -- went from 2,927 to 141,472 MB in a few minutes ([issue #11](https://github.com/xiongnemo/hakios-alioth/issues/11)). With the pool that total stops growing once the first ones have gone, and `metal_stats=1` adds a `stats: memoryless pool:` line (how many were given kept memory, the MB not allocated again, what it holds now) | written 2026-12-22; phone 2026-12-24 (Apple Maps, 9 minutes with the standard and the satellite map, `metal_stats=1`): works as made -- the total went from 132 to 2,724 MB (without the pool, on an earlier build: 2,013 to 86,985 MB in the same 9 minutes, with less drawn), 2,952 textures given kept memory, both maps drawn right. But the kernel's `HakiosGPU: buffers` lines made as many buffers with it as without (711 against 675 in the 9 minutes, all programs), and Maps' times a buffer did not get better (encode 7.0 against 6.7 ms, GPU 4.6 against 4.9 ms): Mesa's buffer cache was already giving that memory again. Left off: nothing measured gets better. A memoryless texture needs real memory on this GPU anyway (`metal_ds_real`) |
| `metal_fd_magic=NAME=VALUE[:NAME=VALUE...]`, `metal_fd_regs=0xREG=VALUE[:0xREG=VALUE...]` | (off) | Metal, a test road for a GPU hang: `metal_fd_magic` replaces some of the GPU's "magic" register values in freedreno by name (`PC_POWER_CNTL`, `PC_MODE_CNTL`, `VPC_DBG_ECO_CNTL`, `SP_DBG_ECO_CNTL`, `HLSQ_DBG_ECO_CNTL`, `SP_CHICKEN_BITS`, ... -- values taken from Qualcomm's driver, their meanings mostly unknown); `metal_fd_regs` writes up to 16 GPU registers (offsets as in Mesa's a6xx.xml) last in every command stream's fixed state. Each replaced value is written to the console. Wrong values can hang the GPU (the kernel then resets it). Made for Yamanote Rush's hang (a vertex/fragment deadlock in the A650's primitive flow), to try register values without a new build | run on the phone 2026-12-24 (Yamanote Rush, 30-50 min each): the replaced value shows on the console; `PC_MODE_CNTL=0xf` (0 hangs in 50 min, then 2 in 17 min with it as the default) and `PC_MODE_CNTL=0x9f` (1 hang in 30 min) did not stop the hang |
| `metal_loop_cap=N` | N turns, 1 = 1024 (off) | Metal, a diagnostic: every loop of a shader is left after N turns in all (one counter an invocation, so nested loops leave too; `HAKIOS_AIR_LOOP_CAP`, air_finalize.c). A capped pixel's picture is wrong, but the frame ends instead of hanging the GPU. Made for Yamanote Rush's hang: its reports (RBBM_STATUS 0xe59485 / 0xe594a5) have the shader processors busy and the texture unit, UCHE and memory idle -- a shader turning without touching memory -- and URP's Forward+ light loop, in both YR/Toon variants, ends only on a sane zbin header. A loop whose bound the compiler can prove below N keeps no check | written 2026-12-23 (the PC's ir3_compiler: YR/Toon 8487 -> 8517 instructions, 2 checks); phone 2026-12-23 (run lcap2, Yamanote Rush at a station): the GPU hung anyway, at the same place in the command stream as without it -- the hang is not a shader loop that never ends |
| `metal_draw_mark=1` | 1 (off) | Metal, a diagnostic: after every draw the GPU writes a mark of it (freedreno's batch number and the draw's) to one word of the context's control buffer as the draw leaves the render backend (RB_DONE_TS; `HAKIOS_FD_DRAW_MARK`, tools/mesa/metal/fd6-draw-mark.patch), so the word stops at the last draw that finished. With `hkdrm_rd=NAME` the word is kept in the capture and read again in the late copy while the GPU is stuck: the draw after it is the one the GPU hung in. One event per draw, replayed in every bin | written 2026-12-23 (patch applied to Mesa 25.0.7 with the whole series, fd6_draw.cc built on the PC); not run on the phone yet |
| `metal_ubwc_clear=1` | 1 (off) | Metal: a new texture with UBWC compression has its compression flags cleared when it is made, not at its first GPU write. freedreno (25.0.7) already clears the flags of every new compressed texture before the first batch that writes it -- before that batch's tile loads, so a pass that loads a new texture is covered. A read before any write is not (sampling it, `-getBytes:`, a copy from it): it decodes whatever flags the memory's earlier owner left. With this switch the driver writes the texture once when it is made -- its first texel set to zero by the GPU's 2D engine, one submission -- and freedreno clears the flags for that write. Only textures the GPU reports as compressed; never IOSurface imports. `metal_zero_new` (on by default) clears every new texture whole, flags too, so this matters with `metal_zero_new=0` | written 2026-12-23; not run on the phone yet |
| `ca_metal_watchdog=S` | 1–120 seconds (off); with `ca_metal=1` | a frame of the compositor on Metal (CoreAnimation's `render_update`) that has not returned after S seconds ends backboardd, so that a hang anywhere in a frame counts as one of `ca_metal=1`'s strikes (the driver's own 10 s bound covers only its wait at each flush). Before it ends backboardd it logs the render thread's address and calling frames; while on, one line every 60 s gives the frames run and the longest one. Only when the Metal driver registered its device in backboardd: OpenGL ES's compositor is never watched | written 2026-12-12, compiles; not run on the phone yet |
| `metal_fncache_keep=1` | `1` (off) | Apple's own cache of specialised Metal functions is kept across boots in the processes this Metal driver runs in (`FS_CACHE_REUSE_ON_REBOOT=1`, set in that process only). CoreAnimation's compositor on Metal (`ca_metal=1`) asks for its shader variants by function constants; each variant Metal has not cached is a request to MTLCompilerService on the render thread, 21-52 ms on the K40 -- most of the compositor's long frames when a screen opens for the first time (`ca_frames=1`). Apple's cache file is thrown away at every boot for a `com.apple.*` program such as backboardd unless that variable is set. Helps from the second boot on, with a kept `/private/var` (`var_hfs=`). |
| `ca_metal_drill=crash` | `crash`, `hang`, `waithang` (off); with `ca_metal=1` | a drill: the compositor on Metal fails on purpose, to see `ca_metal=1`'s fallback work before trusting it -- what should be seen (not seen yet): two short black starts, then OpenGL ES's home screen and a "NOT registered" line. `crash`: backboardd ends at its 10th command buffer on Metal. `hang`: its first flush that waits never returns -- what `ca_metal_watchdog` is for; if backboardd still runs 30 s later the drill ends it itself and says the watchdog did not. `waithang`: its first flush that waits, waits for a buffer it never sent, so the driver's own 10 s bound ends it. Only while the device is registered: the start that finds two strikes is not disturbed. Only with someone at the phone | written 2026-12-12, compiles; not run on the phone yet |
| `xpcproxy_strict=1` | 1 (default 0: as before) | The identity version is kept through an exec (`xpcproxy_idversion`) only for an xpcproxy that launchd started (parent 1) from the root file system, not for any program by that name. From upstream 65bfefa4, d11736c3 | not yet run; Safari's web processes are the test |
| `ramfs_swap=1` | 1 | the RAM file system supports renamex `RENAME_SWAP` / `RENAME_EXCL`, so usermanagerd can save its keybags | works, but on its own SpringBoard comes up about 10 s later: lsd's persona queries then succeed and cost more than the quick failure did |

## Cellular (the community port; the kit assembled with `MODEM=1`)

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `bb_state=1` | 0/1 (0) | with `mdm_cc=1`: the baseband's boot stage and state published as iOS 16.5's telephony library asks for them -- `bootstage` on AppleBasebandPCIControl (0 at the start, 2 once the X55's QMI answers, 0 again when its link is lost) and `BasebandState` on AppleBaseband (3 Booted, 4 IsReady), each change also sent to their clients | [@edi194](https://github.com/edi194) ([issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)): with it, on their POCO F3 with a SIM, LTE data and SMS (2026-12-07); our phone (no SIM) reached "Baseband is ready" without it; [@quanliew28](https://github.com/quanliew28)'s A/B with a SIM (2026-12-08): data works without it, and with it the stage-0 broadcast at an early MHI fault adds one baseband reset -- so it stays off |
| `wds_apn_local=1` | 0/1 (0) | with `mdm_cc=1`: the attach APN iOS pushes after a hand edit in Settings > Cellular > Cellular Data Network (WDS Modify Profile, profile 255) is answered "success" by the kernel instead of being sent to the X55, which refuses it -- iOS then resets the baseband every ~12 s. The modem's own attach profile stays as it was | [@quanliew28](https://github.com/quanliew28) ([issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6)): the reset loop found on their POCO F3 with a SIM; not run here |

### Call audio (the community port, [issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7))

| boot-arg | values (default: off) | what it does | measured |
|---|---|---|---|
| `mdm_voice=1` | 1 (off) | with `mdm_cc=1`: the kernel watches the calls (QMI voice) without the file `/var/db/hakios-voice/on`; `voice_audio` acts only on calls it sees | the contributor's line: 1 |
| `voice_mailbox_early=1` | 1 (off) | with `voice_audio` and `voice_sat=1`: the voice mailbox is set up as soon as the satellite is up, before the first call | the contributor's line: 1. Needed for call audio: with `voice_mailbox_early=0` a call connects but has no sound (the contributor's A/B on the merged alioth build, 2026-12-09; not tried here) |
| `voice_servreg_fwd=1` | 1 (off) | the service registry's messages (QMI service 64) passed between the SDX55 and the audio DSP, through the AP | the contributor's line: 1 |
| `voice_codec_diag=1` | 1 (off) | a second QMI voice client subscribes to the modem's speech-codec reports; they are logged and repeated in the loader's log at the run's end (`voice-codec:` lines) | the contributor's line: 1 |

## Not in the documents before 2026-12-28

In the code before, in no document. Found by reading what the code of this phone asks the command line for.

### GPU, OpenGL ES and Metal

| Boot-arg | What it does | Default |
|---|---|---|
| `adreno_pause` | Milliseconds to wait after each announced step of the GPU bring-up (0; 2200 when stepped by hand) | off |
| `adreno_return` | Back to the loader once the GPU diagnosis is over | 0 |
| `gpu_sleep_test` | Puts the GPU to sleep and wakes it several times at the start | 0 |
| `gpu_test_hang` | After a delay, pretends the GPU hangs | 0 |
| `gpu_test_nomem` | After a delay, pretends for 20 s that the GPU has no memory to give | 0 |
| `gl_gpu_trace` | The GPU time of each GL render stage, for the process named | off |
| `glcensus` | Counts draws without a program and the compositing functions refused | 0 |
| `glcheck` | Runs the OpenGL ES rendering self-check | 0 |
| `glframes` | GL draw counts for every frame | 0 |
| `glprobe` | On request, takes a frame of the compositor or loads a surface texture again | 0 |
| `glprof` | Samples where the compositor's render thread is | 0 |
| `glskip` | Skips the draws of the programs with these numbers | none |
| `gltargetcopy` | Reads render targets back with the processor only | 0 |
| `gltrace` | Traces the GL calls of the frames given | off |
| `gltrace_at` | Starts the trace after so many seconds | off |
| `gltrace_draws` | Traces the next frame once one had so many draws | off |
| `gltrace_function` | Starts the trace the Nth time the compositor misses a function | off |
| `gltrace_look` | The colour at the middle of every traced draw | 0 |
| `appgl_errors` | Logs an app's first GL errors and the calls that made them | 0 |
| `appgl_finish` | Waits for the GPU to finish before an app's frame is shown | 0 |
| `appgl_sum` | Once a second, a sum over an app's picture | 0 |
| `metal_fd_debug` | Freedreno's own debug options | none |
| `metal_fd_trace` | Logs how freedreno renders in tiles | 0 |
| `metal_flutter` | Lets every app with Flutter's framework use Metal | 0 |
| `metal_gpu_trace` | The GPU time of each Metal pass | 0 |
| `metal_stats` | Every two seconds, how long command buffers spend in each stage | 0 |

### Display, touch and apps

| Boot-arg | What it does | Default |
|---|---|---|
| `ca_probe` | Samples the compositor's settings and timing, so many times | 0 |
| `ca_vbl` | Has the window server use the display's own vertical sync notice | 0 |
| `fb_diff` | Counts the pixels that changed and says where | 0 |
| `surf_events` | Turns on IOSurface's shared events | 0 |
| `fr_log` | Logs the frame rates that animations and display links ask for | 0 |
| `fr_min_all` | The lowest frame rate applies to every caller | 0 |
| `rec_secs` | Keeps the screen's pictures for so many seconds | 0 (off) |
| `app_images` | Logs the libraries an app loads | 0 |
| `touch_lat` | Follows a touch until it is on the screen | 0 |
| `touch_sync` | Lines up moves of a finger with the panel's refresh | 0 |

### Camera

| Boot-arg | What it does | Default |
|---|---|---|
| `cam_fake` | A drawn test card instead of the camera (cam=5 only) | 0 |
| `cam_layerlog` | Logs whether the preview's layer is visible, and its notices | 0 |
| `cam_sinklog` | Logs what enters the camera preview's queue | 0 |

### Sound, microphones and the DSPs

| Boot-arg | What it does | Default |
|---|---|---|
| `adsp_return` | Back to the loader once the audio DSP's steps are done (stepped only) | 0 |
| `slpi_return` | Back to the loader once the sensor DSP's steps are done (stepped only) | 0 |
| `mic_main` | Another bus timing for one microphone | 0 |
| `mic_test` | A mask: a microphone's bias left off, or its converter's input held | 0 |
| `rec_sound` | Keeps the first so many seconds of sound | 0 (off) |
| `sound_i2c_test` | Reads the amplifiers' model over and over and counts | 0 |
| `sound_test_fault` | At intervals, pretends an amplifier's check failed | 0 |

### Modem, network and USB

| Boot-arg | What it does | Default |
|---|---|---|
| `mdm_ats` | Checks the modem's address mapping (its fourth step on) | 0 |
| `mdm_dma_cached` | The modem's DMA memory mapped through the cache (its fourth step on) | 0 |
| `modem_ipa_quiet` | No state and fault lines from the IPA | 0 |
| `modem_return` | Back to the loader once the built-in modem's diagnosis is over (other phones) | 0 |
| `modem_step` | Only the first N steps of the built-in modem's start (other phones) | 0 |
| `net_trace` | Logs the first network frames | 0 |
| `wifi_join` | Joins the network directly while diagnosing | 0 |
| `wifi_lx_step` | Milliseconds to wait at each mark of the Wi-Fi driver | 0 ms |
| `wifi_predeauth` | Ends the old association before joining again | 0 |
| `wifi_test_fail` | Pretends the first N joins fail | 0 |
| `otg_verbose` | Details of every change between USB host and device | 0 |
| `usb_bounce` | Pretends the cable is pulled and put back, three times from this second on | 0 (off) |

### Storage and memory

| Boot-arg | What it does | Default |
|---|---|---|
| `apfs_check` | A self-check of the APFS code: walk, mount, or read and write | 0 |
| `ufs_bench` | Measures reads from the storage, then back to the loader | 0 |
| `ufs_check` | Checks what is read of known partitions: 1 in the background, 2 at once and then back | 0 |
| `ufs_native_bench` | Measures the kernel's own storage driver with many reads at once | 0 |
| `ufs_native_check` | Compares what the kernel's driver and the loader read, piece by piece | 0 |
| `membench` | Measures the memory's speed at the start | 0 |
