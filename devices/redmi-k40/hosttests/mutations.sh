# Deliberate breaks of the kernel's files, each of which a test must catch (sourced by run.sh --mutations, which defines
# m(); one at a time with mutate.sh). A line: m TEST FILE OLD NEW WHY -- OLD's first occurrence in FILE (under
# devices/redmi-k40/overlays/xnu/files) becomes NEW in a scratch copy. When a source changes so that OLD is no longer
# there, run.sh --mutations says BROKEN: bring the line up to date (or drop it with the code it was about).

F=osfmk/arm64/psci_smp.c
m psci_sleep_test $F 'getCpuDatap()->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;' '' \
	'a core going to sleep never says so (cpu_exit_wait would wait for ever)'
m psci_sleep_test $F 'psci_smp_switch_off(false);' 'psci_smp_switch_off(true);' \
	'a core going to sleep disables the drivers SPIs (upstream: storage, screen, touch dead on waking)'
m psci_sleep_test $F 'if (system_ends) {' 'if (0) {' \
	'the end of the system no longer disables the drivers SPIs'
m psci_sleep_test $F 'uint64_t until = psci_sleep_counter() + 2 * frequency;' 'uint64_t until = psci_sleep_counter() + 20 * frequency;' \
	'a silent core waited for 20 s, not 2'
m psci_sleep_test $F 'while (that->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH && psci_sleep_counter() < until) {' 'while (that->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH) {' \
	'a silent core waited for without a limit (a hang)'
m psci_sleep_test $F 'others_on++;' '' \
	'a core the firmware says is on is not counted'
m psci_sleep_test $F 'psci_sleep_clock_hook(true);' 'if (reason == NULL) psci_sleep_clock_hook(true);' \
	'the clock hook not paired when the sleep is refused late'
m psci_sleep_test $F 'gic_v3_irq_sleep_exit();' '' \
	'the priority mask left on after waking'
m psci_sleep_test $F 'umi_keys_woke = true;' '' \
	'the power key wakes it but the press is not handed to the keys thread'
m psci_sleep_test $F '} else if (umi_keys_sleep_vbus() == 1) {' '} else if (0) {' \
	'a cable no longer wakes it'
m psci_sleep_test $F 'psci_sleep_ticks(psci_sleep_wake_at - wake_abstime, frequency)' 'psci_sleep_ticks(psci_sleep_wake_at - wake_abstime, frequency / 2)' \
	'a wake asked for comes at half the time'
m psci_sleep_test $F 'key_misses >= PSCI_SLEEP_KEY_MISSES' 'key_misses >= PSCI_SLEEP_KEY_MISSES + 10' \
	'6 s of power-key misses, not 5'
m psci_sleep_test $F 'key_misses = 0;' '' \
	'a power-key answer does not start the misses again'
m psci_sleep_test $F 'if (hakios_sleep_alive(feed)) {' 'if (hakios_sleep_alive(feed) && 0) {' \
	'the loaders stop no longer wakes it'
m psci_sleep_test $F '} else if (hakios_sleep_run_over()) {' '} else if (0) {' \
	'the end of the run by the counter (loader_return_wall=1) no longer wakes it'
m psci_sleep_test $F 'feed = now - last_alive >= alive;' 'feed = now - last_alive >= 3 * alive;' \
	'the watchdog fed every 30 s, not 10'
m psci_sleep_test $F 'uint64_t tick = frequency * PSCI_SLEEP_TICK_MS / 1000' 'uint64_t tick = frequency * PSCI_SLEEP_TICK_MS / 500' \
	'a look every 200 ms, not 100'
m psci_sleep_test $F '__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);' '' \
	'the timer interrupt never ended (the storm upstream saw)'
m psci_sleep_test $F '__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_ENABLE);' '' \
	'the timer not armed before WFI (nothing would end it)'
m psci_sleep_test $F 'arm_init_cpu(cdp);' '' \
	'no way back on waking'
m psci_sleep_test $F '__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);' '' \
	'a core goes with its timer unmasked'
m psci_sleep_test $F 'gic_v3_irq_cpu_shutdown();' '' \
	'a core goes with its GIC part still on'
m psci_sleep_test $F 'os_atomic_store(&psci_smp_cpu_stage[cpu_number()], PSCI_SMP_CPU_OFF, release);' '' \
	'a core goes without saying so in its stage'
m psci_sleep_test $F '} while (state != PSCI_AFFINITY_OFF && state >= 0 && psci_sleep_counter() < until);' '} while (0);' \
	'the firmware asked once, a core still going counted as on'
m psci_sleep_test $F 'while (that->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH && psci_sleep_counter() < until) {' 'while (0) {' \
	'the tokens not waited for'
m psci_sleep_test $F 'reason = "USB power was there already (it came after the sleep was decided): no sleep";' ';' \
	'USB power at the entry does not refuse the sleep'
m psci_sleep_test $F 'if (vbus == 1 || hakios_otg_vbus() == 1) {' 'if (vbus == 1) {' \
	'hakios.otg.c seeing VBUS at the entry does not refuse the sleep'
m psci_sleep_test $F 'psci_sleep_clock_hook(false);' '' \
	'the clock not put back on waking'
m psci_sleep_test $F $'isr = __builtin_arm_rsr64("ISR_EL1");\n\t\t\t}\n\t\t\tcontinue;' $'isr = __builtin_arm_rsr64("ISR_EL1");\n\t\t\t}' \
	'a WFI ended early taken for a look'
m psci_sleep_test $F 'psci_sleep_count++;' '' \
	'the sleeps not counted'
m psci_sleep_test $F 'wake_abstime = ml_get_timebase();' '' \
	'mach time on waking not the entry s (and the wake asked for measured from 0)'
m psci_sleep_test $F '#define PSCI_SYSTEM_OFF         0x84000008u' '#define PSCI_SYSTEM_OFF         0x84000009u' \
	'the power off (w18-lowbatt) asked of the firmware as a reset'
m psci_sleep_test $F 'return psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);' 'return psci_call(PSCI_SYSTEM_OFF, 0, 0, 0);' \
	'the reset asked as a power off'

F=osfmk/arm64/gic_v3_irq.c
m gic_v3_irq_test $F 'gic_cpu_up[cpu] = false;' 'gic_cpu_up[cpu] = false; gic_v3_irq_quiesce();' \
	'the per-core shutdown takes the drivers SPIs with it (upstream first failure)'
m gic_v3_irq_test $F 'gic_cpu_up[cpu] = false;' '' \
	'a core started again after the sleep is not set up again'
m gic_v3_irq_test $F '__builtin_arm_wsr64("ICC_PMR_EL1", GIC_PRIORITY_SLEEP_MASK);' '__builtin_arm_wsr64("ICC_PMR_EL1", 0xff);' \
	'no priority mask while asleep: the SGIs and SPIs would end every WFI'
m gic_v3_irq_test $F '= GIC_PRIORITY_SLEEP_TIMER;' '= GIC_PRIORITY_DEFAULT;' \
	'the timer held back by the sleep mask too (nothing wakes the boot processor)'
m gic_v3_irq_test $F 'if (intid >= GIC_INTID_SPURIOUS_MIN && intid <= GIC_INTID_SPURIOUS_MOST) {' 'if (intid >= GIC_INTID_SPURIOUS_MIN) {' \
	'IDs past 1023 taken for no interrupt and never ended (before 299eb9c9)'
m gic_v3_irq_test $F 'gic_write32(gicd_base + GICD_ICENABLERE((intid - GIC_INTID_ESPI_MIN) / 32), 1u << (intid % 32));' 'gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));' \
	'an extended SPI masked through the SPI registers (lands on ICACTIVER; before 3409f9be)'
m gic_v3_irq_test $F 'intid > gic_intid_most ||' '' \
	'an SPI past the distributors lines accepted (before c3a08157)'
m gic_v3_irq_test $F '((aff0 >> 4) << 44) | ' '' \
	'an SGI to Aff0 >= 16 goes to another core (before 3409f9be)'
m gic_v3_irq_test $F 'if (reg[1] < GICD_SIZE_LEAST ||' 'if (' \
	'a distributor smaller than its registers mapped'
m gic_v3_irq_test $F '__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 0);' '' \
	'a core going to sleep leaves Group 1 on'
m gic_v3_irq_test $F 'gic_write32(gicr + GICR_ICPENDR0, 0xffffffffu);' '' \
	'a core going to sleep leaves its interrupts pending'
m gic_v3_irq_test $F $'cpu = cpu_number();\n\tif (gic_active_iar[cpu] != 0) {' $'cpu = cpu_number();\n\tif (0) {' \
	'a core going to sleep in the middle of an interrupt leaves it active'
m gic_v3_irq_test $F '} else if (gic_cpu_up[cpu]) {' '} else if (0) {' \
	'a core that is up set up again at every call'
m gic_v3_irq_test $F '__builtin_arm_wsr64("ICC_PMR_EL1", 0xff);' '__builtin_arm_wsr64("ICC_PMR_EL1", 0x40);' \
	'the sleep mask left on after waking'

F=bsd/dev/umi_keys.c
m umi_keys_test $F 'if (keys_let_go) {' 'if (0) {' \
	'keys_let_go=1 does nothing'
m umi_keys_test $F 'now - unread_since[p] >= let_go_after' 'now - unread_since[p] >= let_go_after / 4' \
	'a key let go after 250 ms of failed reads'
m umi_keys_test $F 'state[key] = 0;' 'state[key] = 0; live[key] = false;' \
	'a key let go is not pressed anew when the reads come back'
m umi_keys_test $F '(key == 1) == (p == 1)' '(key == 1) == (p == 0)' \
	'the keys of the other peripheral let go'
m umi_keys_test $F 'unread_since[p] = 0;' ';' \
	'short failures added up'
m umi_keys_test $F 'if (umi_keys_woke) {' 'if (0) {' \
	'the press that woke the system is lost'
m umi_keys_test $F 'if (pon_ok && live[0] && state[0] == 0 && current[0] == 0) {' 'if (pon_ok && live[0] && state[0] == 0) {' \
	'a wake press still held reported twice'
m umi_keys_test $F 'return (pon & 1u) != 0;' 'return (pon & 3u) != 0;' \
	'volume down read as the power key while asleep'
m umi_keys_test $F 'return (in & 0x10u) != 0;' 'return (in & 0x11u) != 0;' \
	'VBUS read from more than its bit'

F=bsd/dev/hakios.cpufreq.c
m cpufreq_sleep_test $F 'epss_write(domain, 0);' 'epss_write(domain, 1);' \
	'asleep at row 1, not the lowest'
m cpufreq_sleep_test $F '+ EPSS_PERF_STATE + 4 * i) = sleep_saved[i];' '+ EPSS_PERF_STATE + 4 * i) = sleep_saved[0];' \
	'every vote word put back as the first one'
m cpufreq_sleep_test $F $'\twords = epss_per_core[domain] ? epss_group_cores[domain] : 1;' $'\twords = 1;' \
	'only the first vote word of a per-core group saved and put back'
m cpufreq_sleep_test $F '} else if (sleep_saved_domain == domain) {' '} else {' \
	'a wake without a sleep writes the vote words'
m cpufreq_sleep_test $F $'\t\tsleep_saved_domain = EPSS_DOMAINS;' '' \
	'a second wake writes the old votes again'
m cpufreq_sleep_test $F 'if (sleep_on && clock_on) {' 'if (clock_on) {' \
	'the hook given without syssleep=1'
m cpufreq_sleep_test $F 'if (domain >= EPSS_DOMAINS || epss_base[domain] == 0) {' 'if (domain >= EPSS_DOMAINS) {' \
	'a group never raised (no registers mapped) written'
m cpufreq_sleep_test $F 'if (sleep_on && clock_on) {' 'if (sleep_on) {' \
	'the hook given with sleep_clock=0'
m cpufreq_sleep_test $F '*(volatile uint32_t *)(epss_base[domain] + EPSS_PERF_STATE + 4 * i) = sleep_saved[i];' 'epss_write(domain, epss_top[domain]);' \
	'on waking the group put at its top, the thermal cap and the governor overruled'

F=iokit/Kernel/hakios.battery.cpp
m battery_time_test $F 'now_ns - time_began_ns >= 30ull * NSEC_PER_SEC' 'now_ns - time_began_ns >= 10ull * NSEC_PER_SEC' \
	'a time said 10 s into an average'
m battery_time_test $F 'time_avg_ma >= 20' 'time_avg_ma >= 10' \
	'a time said under 20 mA'
m battery_time_test $F 'time_avg_ma >= 20 && b->charge_uah > 0' 'time_avg_ma >= 20 && b->charge_uah >= 0' \
	'a time said with no charge known'
m battery_time_test $F 'ua = ua < 0 ? -ua : ua;' '' \
	'the average of the signed current'
m battery_time_test $F 'bool charging = b->external && b->status == 1;' 'bool charging = b->current_ua > 0;' \
	'the direction by the current sign'
m battery_time_test $F '|| (b->external != 0) != time_external' '' \
	'a charger in or out does not start a new average'
m battery_time_test $F '/ 60000;' '/ 30000;' \
	'an average over 30 s, not a minute'
m battery_time_test $F 'if (dt > 60ull * NSEC_PER_SEC) {' 'if (dt > 600ull * NSEC_PER_SEC) {' \
	'a reading after a long gap weighs more than all'
m battery_time_test $F 'minutes > 65534' 'minutes > 100000' \
	'more than 65534 minutes said'
m battery_time_test $F '|| now_ns < time_last_ns' '' \
	'a clock that steps back does not start a new average'
m battery_time_test $F 's->setProperty(keys[1], charging ? none : n);' 's->setProperty(keys[1], n);' \
	'time to empty said while charging'
m battery_time_test $F 's->setProperty(keys[2], charging ? n : none);' 's->setProperty(keys[2], n);' \
	'time to full said while discharging'
m battery_time_test $F 'battery_time = on != 0;' 'battery_time = 1;' \
	'on without the boot-arg'
m battery_time_test $F '} else if (!b->external) {' '} else {' \
	'a time to empty said on the charger, full'

F=iokit/Kernel/MiniFBCompose.h
m fb_compose_test $F 'while ((row[hi - 1] & FBC_ALPHA) == 0) {' 'while (hi > lo + 1 && (row[hi - 2] & FBC_ALPHA) == 0) {' \
	'the last pixel of a row with alpha not counted (the right edge of an overlay cut off)'
m fb_compose_test $F 'hi -= 8;' 'hi -= 9;' \
	'the blocks from the right skip a pixel they did not look at'
m fb_compose_test $F 's.opaque = (all & FBC_ALPHA) == FBC_ALPHA;' 's.opaque = 1;' \
	'a row with something all along taken for opaque (layer 0 left out under see-through pixels)'
m fb_compose_test $F 'uint32_t r = filter ? 1 : 0;' 'uint32_t r = 0;' \
	'bilinear: the panel column whose second sample is in an overlay not blended'
m fb_compose_test $F 's.opaque = s.opaque && t->opaque;' '' \
	'bilinear: a row mixed with a see-through one taken for opaque'
m fb_compose_test $F 'if (t->lo < t->hi) {' 'if (0) {' \
	'bilinear: the next source row of layer 1 not looked at (a speck in it not blended)'
m fb_compose_test $F 'for (x = x0; x < x1; x++) {' 'for (x = x0 + 1; x < x1; x++) {' \
	'the first pixel over layer 0 not written (the panel memory keeps the frame before)'
F=bsd/dev/hakios.lowbatt.c
m lowbatt_test $F 'if (!PE_parse_boot_argn("lowbatt", &on, sizeof(on)) || on == 0) {' 'if (0) {' \
	'on without the boot-arg'
m lowbatt_test $F 'if (charger != 0 || !present) {' 'if (charger > 0 || !present) {' \
	'a charger that was not read counted as no charger'
m lowbatt_test $F 'if (charger != 0 || !present) {' 'if (charger != 0) {' \
	'a battery the gauge says is missing counted (its 0 %)'
m lowbatt_test $F 'lowbatt_soc_zero = lowbatt_volt_low = 0;' 'lowbatt_volt_low = 0;' \
	'a charger does not start the 0 % count again'
m lowbatt_test $F 'lowbatt_soc_zero = soc == 0 ? lowbatt_soc_zero + 1 : 0;' 'lowbatt_soc_zero = soc == 0 ? lowbatt_soc_zero + 1 : lowbatt_soc_zero;' \
	'readings at 0 % between good ones add up'
m lowbatt_test $F 'lowbatt_soc_zero >= LOWBATT_SOC_READS' 'lowbatt_soc_zero >= 1' \
	'one reading at 0 % fires'
m lowbatt_test $F 'mv >= LOWBATT_MV_SANE && mv < lowbatt_mv' 'mv < lowbatt_mv' \
	'a voltage that was not read (0) counted as low'
m lowbatt_test $F 'mv >= LOWBATT_MV_SANE && mv < lowbatt_mv' 'mv >= LOWBATT_MV_SANE && mv <= lowbatt_mv' \
	'the threshold itself counted as under it'
m lowbatt_test $F '? lowbatt_volt_low + 1 : 0;' '? lowbatt_volt_low + 1 : lowbatt_volt_low;' \
	'low voltages between good ones add up'
m lowbatt_test $F 'if (lowbatt_volt_low >= lowbatt_reads) {' 'if (lowbatt_volt_low >= LOWBATT_READS) {' \
	'lowbatt_reads= ignored'
m lowbatt_test $F 'lowbatt_mv = (int)value;' '' \
	'lowbatt_mv= ignored'
m lowbatt_test $F 'lowbatt_test_s = value == 1 ? LOWBATT_TEST_S :' 'lowbatt_test_s = value == 1 ? 6 :' \
	'the test switch from 6 s after boot, not a minute'
m lowbatt_test $F $'\t\t\tsoc = 0;' $'\t\t\tsoc = 0;\n\t\t\tcharger = 0;' \
	'the test switch pretends the cable out as well (it would fire with the cable in)'
m lowbatt_test $F 'if (!os_atomic_cmpxchg(&lowbatt_state, LOWBATT_ARMED, LOWBATT_SHUTTING, relaxed)) {' 'if (0) {' \
	'the shutdown started again at every low reading'
m lowbatt_test $F 'hakios_lowbatt_off = 1;' '' \
	'the power off never asked of loader_return()'
m lowbatt_test $F 'if (lowbatt_power_off) {' 'if (1) {' \
	'lowbatt_off=0 powers off all the same'
m lowbatt_test $F 'answer = alioth_panel_power(false);' 'answer = 0;' \
	'the panel left on'
m lowbatt_test $F 'answer = reboot_kernel(RB_HALT, message);' 'answer = reboot_kernel(0, message);' \
	'a restart asked of the system instead of the halt'
m lowbatt_test $F 'delay_for_interval(lowbatt_force_s * 1000, NSEC_PER_MSEC);' 'delay_for_interval(lowbatt_force_s * 500, NSEC_PER_MSEC);' \
	'the way out forced after half the time'
m lowbatt_test $F 'lowbatt_force_s = value;' '' \
	'lowbatt_force_s= ignored'
m lowbatt_test $F $'\thakios_var_save_on_return();' '' \
	'the way out forced without the data volume synced'

F=bsd/dev/hakios.fpc.c
m fpc_test $F 'char mode[8];' 'return; char mode[8];' 'no GPIO diagnostics as before'
m fpc_test $F 'strcmp(mode, "read") != 0' 'false' 'other arguments enable the read'
m fpc_test $F 'if (!hakios_board_is_alioth() || PAGE_SIZE != 0x4000)' 'if (false)' 'no board guard'
m fpc_test $F '0x0f917000UL' '0x0f517000UL' 'IRQ in the wrong tile'
m fpc_test $F 'regs[1]' 'regs[0]' 'CFG reported as the level'
m fpc_test $F 'VM_PROT_READ, true' 'VM_PROT_READ | 2, true' 'writable mapping'
m fpc_test $F 'ml_io_unmap(page, PAGE_SIZE);' '' 'temporary mapping leaked'
m fpc_test $F 'pin->io != ~0u' 'true' 'an unavailable input reported high'

F=bsd/dev/hakios.fpc.c
m fpc_pulse_test $F 'delay(5000);' 'delay(50);' 'reset shortened'
m fpc_pulse_test $F 'test.held == 0 && test.released == 1' 'test.released == 1' 'stuck high called a rise'
m fpc_pulse_test $F 'fpc_write(test->irq, test->saved_irq.cfg);' '' 'IRQ pull left changed'
m fpc_pulse_test $F '!(saved->intr & 0x11)' 'true' 'armed GPIO reused'
m fpc_pulse_test $F 'if (!idle) goto out;' '' 'the pulse goes on with pins in use'
m fpc_pulse_test $F 'if (!fpc_idle(test->irq, &irq, false)) return' 'if (false) return' 'GPIO23 not looked at again before the first write'
m fpc_pulse_test $F 'if (!pins_restored || !power_restored) {' 'if (!pins_restored) {' 'a rise called after an unconfirmed undo'
m fpc_pulse_test $F 'return fpc_stop(test, step, want, got);' 'return false;' 'the pin that stopped the pulse not named'
m fpc_pulse_test $F 'if (strcmp(mode, "vote") == 0) {' 'if (false) {' 'fpc_diag=vote goes to the pins'
F=bsd/dev/umi_rpmh.c
m fpc_pulse_test $F 'if (!error && rh_fpc_value(en) != 0)' 'if (false)' 'an inherited enable reclaimed'
m fpc_pulse_test $F 'FPC_MV 3304u' 'FPC_MV 3008u' 'wrong board voltage'
m fpc_pulse_test $F 'if (!error && rh_fpc_value(check) != FPC_MV)' 'if (false)' 'no final voltage check'
m fpc_pulse_test $F 'if (touched_enable && rh_fpc_set' 'if (false && rh_fpc_set' 'enable not removed'
m fpc_pulse_test $F 'if (touched_voltage && *restored' 'if (false && *restored' 'voltage not returned'
m fpc_pulse_test $F '((irq & bit) || progress)' 'true' 'stale completion accepted'
m fpc_pulse_test $F 'rh_fpc_value(readback) == value ? 0' '(readback & 0x1fffu) == value ? 0' 'bits beyond the field masked into a success'
m fpc_pulse_test $F 'rh_fpc_value(readback) == value ? 0' 'readback == value ? 0' 'bit 31, which the phone sets after a vote, called a lost vote'
m fpc_pulse_test $F 'FPC_VOTED 0x80000000u' 'FPC_VOTED 0xc0000000u' 'a second bit let through with bit 31'
m fpc_pulse_test $F 'rh_fpc_value(en) != 0) error' 'en != 0) error' 'a second pulse in the same boot refused'
m fpc_pulse_test $F 'FPC_VOLTAGE, before)) *restored' 'FPC_VOLTAGE, mv)) *restored' 'bit 31 voted back as part of the voltage'
m fpc_pulse_test $F 'if (touched_voltage && *restored && ' 'if (touched_voltage && ' 'the voltage undone without a confirmed off'
m fpc_pulse_test $F '(kind & 15u) == 2' 'false' 'a voltage asked of an enable-only slot'
m fpc_pulse_test $F 'if (left & bit) {' 'if (false) {' 'an interrupt that stays pending accepted'
m fpc_pulse_test $F 'if (!restored) rh_slot1_quarantined = true;' '' 'TCS1 handed back after an unconfirmed undo'
m fpc_pulse_test $F '!rh_sync(FPC_SLOT + RH_DATA, trace->data)' 'false' 'the borrowed slot keeps our data'
m fpc_pulse_test $F 'if (!end->phase) *end' '*end' 'the last reason reported, not the first'
m fpc_pulse_test $F 'if (probe) probe->late = rh_read(rh_tcs, b + RH_REPLY);' '' 'a reply after its completion not shown'
m fpc_pulse_test $F 'rh_fpc_command(trace, &trace->first, "voltage", FPC_VOLTAGE, 0, mv)' \
	'rh_fpc_set(trace, &trace->first, "voltage", FPC_VOLTAGE, FPC_MV)' 'fpc_diag=vote votes'
m fpc_pulse_test $F 'if (!rh_fpc_controls[enable] || ' 'if (' 'votes read back without fpc_diag=vote, and for ever'
m fpc_pulse_test $F 'if (trace.count || !returned) rh_fpc_controls[0]' 'if (false) rh_fpc_controls[0]' 'reading on after one without an answer'
m fpc_pulse_test $F 'same ? "SAME"' 'true ? "SAME"' 'a difference called the same'
F=bsd/dev/hakios.gpu_llc.h
m gpu_llc_test $F 'next.dis &= ~LLC_SLICES;' 'next.dis = 0;' "everybody's slices given room"
m gpu_llc_test $F '| 1u << LLC_DRAWS;' '| LLC_SLICES;' 'the walks written to as well'
m gpu_llc_test $F '(llc.mb * LLC_MB_LINES) << 16' 'LLC_MB_LINES << 16' 'gpu_llc=2 and 3 the same as 1'
m gpu_llc_test $F 'bool ok = drained;' 'bool ok = true;' 'the cache taken away from a GPU still at work'
m gpu_llc_test $F 'llc.poisoned = !ok;' 'llc.poisoned = false;' 'started again on a cache in an unknown state'
m gpu_llc_test $F '!llc_all_are(was)' 'false' 'banks that differ accepted'
m gpu_llc_test $F '(llc.route & LLC_ID_MASK) != 0' 'false' 'slices the bus names already overwritten'
m gpu_llc_test $F 'llc.dis_tried = true;' '' 'a write only some banks took not undone'
m gpu_llc_test $F 'was->state[i] != 2' 'false' 'a slice in use taken over'
m gpu_llc_test $F 'if (llc.online) {' 'if (true) {' 'the route written after the end'
m gpu_llc_test $F 'uint32_t value = 1;' 'uint32_t value = 0;' 'off without the boot-arg'
