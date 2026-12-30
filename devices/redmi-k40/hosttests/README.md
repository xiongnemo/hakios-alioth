# Host tests of the K40's kernel files

Some of our kernel code can be checked without a phone: the file is compiled **as it is** against a small fake kernel
(`fakekernel/`), with the hardware it touches replaced by a model the test controls (memory for registers, a firmware
that answers PSCI calls, a PMIC that answers reads, a clock that moves only when it is moved), and run on the PC. The
harness follows upstream oosexgang/hakios-xnu-kernel's `workbench/` (its `fakekernel`, `psci_smp_test.c`,
`gic_v3_irq_test.c`), adapted to our files, which differ from upstream's.

```sh
bash devices/redmi-k40/hosttests/run.sh                 # every test, the files as committed (HEAD)
bash devices/redmi-k40/hosttests/run.sh --worktree      # the files as they are in the working tree (before a commit)
bash devices/redmi-k40/hosttests/run.sh psci_sleep_test # one test
bash devices/redmi-k40/hosttests/run.sh --mutations     # the deliberate breaks of mutations.sh: each must be caught
```

`run.sh` prints `PASS test/scenario` or `FAIL test/scenario` (with what failed) for each scenario, a summary line, and
exits 1 if anything failed or did not build. It needs `cc` and `c++` (Debian's gcc 14 here), `git`, `timeout`, and for
`mutate.sh` `python3`. The tests are built under the address and undefined-behaviour sanitizers when the compiler has
them, so a read past a buffer fails the scenario too. Everything is built in a scratch directory under `/tmp`; nothing
in the tree is written. Compiles and runs go through `nice -n 19` (the whole run takes a few seconds).

By default the kernel's files are taken from `HEAD` with `git show`, so edits in progress in the working tree cannot
break a run; `--worktree` tests the edits, `--rev REV` another commit. `HOSTTESTS_LOG=1` prints the kernel's log after a
failed scenario, `HOSTTESTS_VERBOSE=1` echoes it as it is written, `HOSTTESTS_SECONDS=N` is the limit per scenario (60).

## What is tested

| Test | The file (under `overlays/xnu/files`) | What it shows |
| --- | --- | --- |
| `psci_sleep_test.c` | `osfmk/arm64/psci_smp.c`: the system's sleep (`syssleep=1`, W8 12-06) | **The other cores' way off**: every non-boot core (all six) has said it goes (`cpu_sleep_token`, which xnu-8796's `cpu_exit_wait()` waits for without a limit), masked its interrupts and timer, and put away its own GIC part *by the time it asks the firmware for CPU_OFF*; the drivers' SPIs are not quiesced on that way, and are on the system's end (`psci_smp_cpu_off()`, no token). **The boot processor's wait**: for each core its token and then AFFINITY_INFO = OFF; a core slower to go is waited for until it is off; a core that never says it goes and that the firmware says is on, or that said it goes but the firmware never sees off, is waited for 2 s -- no more, also for two of them (4 s) -- and counted as "still on", and the sleep goes on; a firmware that cannot tell (AFFINITY_INFO not supported) leaves the tokens alone to go by. **What wakes it**, each at the first 100 ms look after it happened: the power key (and the press handed to the keys' thread, `umi_keys_woke`), USB power, a wake powerd asked for (30 s ahead; one already past at the first look), `sleep_wake_after`, 50 power-key reads in a row without an answer (5 s; one answer among them starts the count again), the loader's stop. **Refused late** (USB power there at the entry, from umi_keys or hakios.otg.c): no WFI at all. **On every way**: the clock hook (`psci_sleep_clock_hook`) is called true once before the first WFI and false once after the last (also when refused late), the GIC's sleep mask likewise, both put back before `arm_init_cpu()` on the boot processor's data; no WFI happens with the timer off or masked (nothing would end it); every interrupt acknowledged is ended once. **Cadence** with the fake counter (19.2 MHz): 600 looks in a minute, each 100 ms (+10 us) after the last, the timer armed a tick ahead, acknowledged, ended and masked each time; the watchdog fed and the heartbeat raised 10 s after the loop began and every 10 s after; WFIs ended early (by nothing, or by an interrupt past the mask) go back to WFI without an extra look and are counted. The books: sleeps counted, their length by the counter, the reason, `wake_abstime` = mach time at the entry; a second sleep without a clock hook. |
| `gic_v3_irq_test.c` | `osfmk/arm64/gic_v3_irq.c` | **The per-core shutdown** (a core going to sleep) disables, clears and deactivates its own redistributor's interrupts and switches Group 1 off -- and writes not one byte of the distributor: a device's SPI arriving meanwhile reaches its driver; the system's end (`gic_v3_irq_quiesce()`) does disable the SPIs. A core switched off in the middle of an interrupt ends it first. **CPU_ON after the shutdown** sets the core up again in full (`gic_cpu_up[]`: CPU interface, timer and SGIs enabled, the redistributor woken, the same frame); a second bring-up of a core that is up writes nothing. **The sleep mask** (`gic_v3_irq_sleep_enter()`): of the boot processor's enabled interrupts only its virtual timer passes `ICC_PMR_EL1` (the SGIs and the drivers' SPIs wait); nobody else's redistributor touched; `sleep_exit` puts the mask and the timer's priority back. **Robustness fixes**: an extended SPI (4096) is masked in its own register, counted and ended, and the loop goes on; an LPI, or an extended SPI on a distributor without them, is ended and counted with nothing written; 1020-1023 end the loop with nothing ended; an SPI past the distributor's lines (GICD_TYPER), 1020 or a PPI is refused at attach with nothing written; ICC_SGI1R_EL1 names the right core for every Aff0 0..255 (RS in [47:44]), with Aff1, Aff2 and the SGI number in place; a distributor smaller than 64 KB is refused before anything is mapped. |
| `umi_keys_test.c` | `bsd/dev/umi_keys.c` | Against a model of the PMIC arbiter's observer channel (a read command answered at the driver's next barrier: the value, an error status or no answer). **`keys_let_go=1`**: the power key held while PON fails is let go (UP) 1 s after the reads began to fail, not earlier, and pressed anew when PON answers with the key still held; without the boot-arg it stays held, as before; failures shorter than a second, one after the other, are not added up; GPIO6 failing lets go volume up only (power, on PON, stays held); a PMIC that does not answer at all counts as failing; a key released while silent is let go once, no second UP. **The sleep's halves**: the press that woke the system, over by the time the thread looks, is posted DOWN+UP once; one still held is posted once, by the ordinary look; `umi_keys_sleep_power()` / `umi_keys_sleep_vbus()` say 1 / 0 / -1 (volume down is not the power key; VBUS is bit 4 alone), -1 before the driver; the bus's lock is never nested or kept across a wait, and only reads are ever commanded. |
| `cpufreq_sleep_test.c` | `bsd/dev/hakios.cpufreq.c`: `sleep_clock()` (88691a09) | The whole file compiled, against a model of the EPSS block. The hook is given to psci_smp.c only with `cpufreq=1` and `syssleep=1`, not with `sleep_clock=0`. Asleep, the boot processor's group is at row 0 in every vote word (one for the prime core; three or four with per-core DCVS) and nothing else of the block is written; awake, every word is exactly what it was (the governor's row, not the top; no two words alike), the whole block byte for byte as before. A wake without a sleep, or a second wake, writes nothing; a group the driver never raised is left alone; the thermal / screen / governor rows (`applied_row`) are untouched and a cap after the wake writes as before. |
| `lowbatt_test.c` | `bsd/dev/hakios.lowbatt.c`: `lowbatt=1` (w18-lowbatt, 12-18) | The readings handed in as `hakios.battery.c`'s minute line hands them (SOC, mV, battery seen, charger 1 / 0 / -1 not read), the clock a minute on before each. Off by default, with `lowbatt=0`, and with `lowbatt_test=1` alone: an hour at 0 % and 3.0 V starts nothing. **The trigger**: no charger and 0 % in 2 readings in a row starts the shutdown at the second, not the first; the voltage under 3400 mV in 3 in a row at the third (3400 itself is not under); `lowbatt_mv=` / `lowbatt_reads=` taken, out-of-range values said and the defaults kept. A charger there, or not read, never (two hours at 0 % and 3.0 V each) and starts both counts again; one low reading between good ones never fires (three hours of them, also two low voltages in a row); a voltage of 0, -1 or 2499 mV (not read) never counts, 2500 does; a battery the gauge says is missing counts nothing; it starts once. **The steps**: the power-off flag for `loader_return()` set when it starts (not with `lowbatt_off=0`); its thread turns the panel off, then `reboot_kernel(RB_HALT)` (not a restart), the flag set by then; a shutdown already under way (EBUSY) is said and the flag stays. **The bound**: the guard waits 60 s (`lowbatt_force_s=20`: 20), then the data volume's sync, then `loader_return()` with the flag. **The test switch**: real readings before 60 s after boot, low ones from 60 s (`lowbatt_test=300`: 300 s) -- it starts at the second of those; with the cable in, 30 minutes of it start nothing, the cable out starts it two readings later. And in `psci_sleep_test.c`: `psci_smp_system_off()` / `_reset()` ask the firmware for 0x84000008 / 0x84000009 with nothing in x1..x3, and a refusal comes back. |
| `battery_time_test.cpp` | `iokit/Kernel/hakios.battery.cpp`: `battery_time=1` (97e0f564) | The whole file compiled as C++ against a small fake of IOKit (`fakekernel/fakeiokit.h`), readings handed in through `HakiosBatteryReport()` as hakios.battery.c does. Off by default (no key, however long). Nothing in the first 30 s of an average, then 3000 mAh at 400 mA = 450 minutes; nothing under 20 mA (20 is enough), with no charge known, or over 65534 minutes. The direction by charging, never by the current's sign: +400 mA while discharging gives time to empty, -1500 mA while charging time to full ((4500-3000) mAh: 60 min), on the charger but full nothing; readings whose sign flips do not cancel. TimeRemaining is the one that applies, the other of AvgTimeToEmpty / AvgTimeToFull 65535. A charger in or out, or a clock that steps back, starts a new average (nothing for 30 s, then the new current alone). The average weighs each reading by the time it stood for: 10 s after a step from 1000 to 400 mA a sixth of the way (900 mA, 200 min), a minute after it two thirds, after 5 minutes within 2 %; a reading after a 90 s gap is the average alone; one 2 s on weighs 2/60. |
| `fb_compose_test.c` | `iokit/Kernel/MiniFBCompose.h`: `fb_compose=1` (12-21), included by MiniIOMobileFramebuffer.cpp | **Two whole-display layers in one pass** (CoreAnimation's frame, layer 1, over an app's CAMetalLayer, layer 0) give exactly the pixels of the two passes of `fb_layers_up=1` -- layer 0 scaled onto the panel, then layer 1 scaled and blended over every pixel (`pixel_over()`), written out plainly here from the same arithmetic -- at the phone's sizes (1125 x 2436 on 1080 x 2400, bilinear and nearest neighbour) with the AssistiveTouch dot, the home bar and one-pixel specks at the edges, and at smaller sizes scaled down, up and not at all with random overlays and an opaque band; every pixel is written (the output is poisoned first). **What a row of layer 1 has to show** (`fbc_scan_row()`): its first and last pixel with any alpha, and opaque exactly when every alpha is 255, for 20000 random rows of 1 to 1200 pixels (colour under alpha 0 too). **Which panel columns take them** (`fbc_reach()`): exactly, nearest neighbour; at most one more on each side, bilinear (a column whose second sample weighs 0: harmless). Bilinear, a speck in the next source row alone is blended in the panel row between; an empty layer 1 leaves every row layer 0's alone; an opaque one gives rows of layer 1 alone, with layer 0 not read at all. |

## Checking that a test can fail

`mutate.sh TEST FILE OLD NEW` replaces `OLD` by `NEW` in a scratch copy of `FILE`, builds `TEST` against it and runs
every scenario: exit 0 and `caught by: ...` when a scenario failed, 1 (`MISSED`) when all passed, 2 when the change does
not apply or build. `mutations.sh` lists the breaks the tests were shown to catch -- for each behaviour above, the code
that does it removed or changed (the token, the 2 s bound, the quiesce split, each wake source, the cadence, the timer's
end, the GIC split and re-init, each robustness fix undone, the key let-go and its timing, the vote words saved and put
back, the battery's thresholds, weighting and direction, the low-battery trigger's counts, charger, test switch and
steps); `run.sh --mutations` runs them all and must say `0 missed`.
When a source changes so that a line no longer applies, it says `BROKEN`: bring the line up to date with the code.

A new scenario: write it, run `mutate.sh` with OLD = NEW (the test as it is: all pass), then break the code it is about
and see it fail. A scenario that no break of its code makes fail checks nothing.

## Not covered here

- `iokit/Kernel/GenericARMPE.cpp` (IOKit C++: `quiesceCPU()` choosing `psci_smp_cpu_sleep()` for the other cores and
  `psci_smp_sleep_boot_cpu()` for the boot processor, `haltCPU()`, the gate `hakios_sleep_refused()`, `scheduledWake()`,
  the counter-based time of day) and the root domain's patch: only read, not run. `loader_return.c`'s
  `hakios_sleep_alive()` (the SMC pet, the heartbeat, `loader_live.stop`) is played by the test.
- The hardware itself: whether the hypervisor's virtual timer stops ending WFIs once acknowledged, whether the firmware's
  CPU_OFF / AFFINITY_INFO behave as modelled, the real PMIC's timings. The tests show what the code asks and when; the
  sleep's phone tests (with someone at the phone) show what the hardware does with it.
- `MiniIOMobileFramebuffer.cpp` around `MiniFBCompose.h`: which frames `fb_compose=1` takes, when layer 1 is looked over
  again, the rows shared out between the helpers -- only compiled (against a prepared kernel tree, `-fsyntax-only`).
- psci_smp.c's start-up and return to the loader (upstream's `psci_smp_test.c` covers its version of those), the idle
  states (`cpu_suspend=`), cpufreq's governor, the rest of the battery's properties.
- The low-battery shutdown past its own file: `hakios.battery.c` handing its readings over, the kernel's
  `reboot_kernel()` (processes, sync, unmount) and `loader_return()`'s power off (`loader_return_power_off()`): only
  read. What the firmware does with SYSTEM_OFF on this phone (a power off, or a restart) only the phone can say.

## K40 Metal fragment wave size

With a Mesa 25.0.7 host build that includes Freedreno and its original archive, run

    python3 -IB devices/redmi-k40/hosttests/metal_fs_wave_test.py BUILD_DIR mesa-25.0.7.tar.xz

The test applies the Metal patches to temporary copies of the affected units and builds
the actual fd6 SP and HLSQ writers with and without fd6-wave.patch. BO identities and
private storage are fixed and the test supplies no immediate data. It checks the boot
parser and subgroup exclusions, then compares every emitted word including preloads,
private-memory registers, vertex and compute state. Only SP_FS_CTRL_REG0 bit 20 and
HLSQ_FS_CNTL_0 bit 0 may differ, together and only for selected A650 fragment programs.
This is a separate host test because it needs Mesa's generated headers and libraries.
