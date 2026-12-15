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
# (2026-12-16) ddr_demand=1
m ddr_demand_test $F 'if (!ddr_on_demand || hakios_screen_off) {' 'if (!ddr_on_demand) {' \
	'the GPU counted busy with the display off'
m ddr_demand_test $F 'busy = busy || (epss_top[d] >= 0 && busy_pct[d] >= ddr_cpu_pct);' 'busy = busy || (epss_top[d] >= 0 && busy_pct[d] > ddr_cpu_pct);' \
	'a core at exactly ddr_cpu_pct not busy'
m ddr_demand_test $F 'busy = busy || (epss_top[d] >= 0 && busy_pct[d] >= ddr_cpu_pct);' 'busy = busy || busy_pct[d] >= ddr_cpu_pct;' \
	'the load of a group not raised counted'
m ddr_demand_test $F 'if (!hakios_screen_off && (busy || touched)) {' 'if (!hakios_screen_off && busy) {' \
	'a touch does not raise the vote'
m ddr_demand_test $F 'want == ddr_on_vote || ddr_failures < 3' 'want == ddr_on_vote || ddr_failures < 30' \
	'lowering tried again after three failures'
m ddr_demand_test $F 'want == ddr_on_vote || ddr_failures < 3' 'ddr_failures < 3' \
	'the full vote not put back after three failures'
m ddr_demand_test $F 'ddr_failures == 10 && ddr_on_demand' 'ddr_failures == 11 && ddr_on_demand' \
	'not off after ten failures'
m ddr_demand_test $F 'done = ddr_voted && ddr_rpmh_write(address, data, 2);' 'done = ddr_voted && ddr_rpmh_write(address, data, 3);' \
	'three commands sent where there are two (a read past the arrays)'
m ddr_demand_test $F 'ddr_hold_ms = MIN(MAX(hold_ms, DDR_HOLD_MS_LEAST), DDR_HOLD_MS_MOST);' 'ddr_hold_ms = MIN(hold_ms, DDR_HOLD_MS_MOST);' \
	'a hold under 250 ms taken'
m ddr_demand_test $F 'os_atomic_store(&ddr_busy_until, now + ddr_hold, relaxed);' ';' \
	'the display coming on not busy: the vote lowered at once'
m ddr_demand_test $F 'ddr_books(error == 0 ? vote : 0, now);' 'ddr_books(vote, now);' \
	'a failed vote of the display taken as in force'
m ddr_demand_test $F 'ddr_books(at_boot && !hakios_screen_off ? ddr_on_vote : 0, now);' 'ddr_books(ddr_on_vote, now);' \
	'switched on at run time, the vote in force taken to be the full one'
m ddr_demand_test $F 'if (!hakios_screen_off && ddr_voted && ddr_current != ddr_on_vote) {' 'if (0) {' \
	'switched off at run time, the full vote not put back'
m ddr_demand_test $F 'if (ddr_switch_lines < DDR_SWITCH_LINES) {' 'if (1) {' \
	'a line for every switch'
m ddr_demand_test $F 'ddr_full_from = vote == ddr_on_vote ? now : 0;' 'ddr_full_from = now;' \
	'the time at the low vote counted as the full vote'
m ddr_demand_test $F '} else if (ddr_low_vote == 0 || ddr_low_vote >= ddr_on_vote) {' '} else if (ddr_low_vote == 0) {' \
	'a ddr_low over the full vote taken'
m ddr_demand_test $F '} else if (!ddr_gov) {' '} else if (0) {' \
	'taken without the CPU governor (nothing would ever lower it)'

F=iokit/Kernel/hakios.battery.cpp
m battery_time_test $F 'now_ns - time_began_ns >= 30ull * NSEC_PER_SEC' 'now_ns - time_began_ns >= 10ull * NSEC_PER_SEC' \
	'a time said 10 s into an average'
m battery_time_test $F 'time_avg_ma >= 20' 'time_avg_ma >= 10' \
	'a time said under 20 mA'
m battery_time_test $F 'time_avg_ma >= 20 && b->charge_uah > 0' 'time_avg_ma >= 20 && b->charge_uah >= 0' \
	'a time said with no charge known'
m battery_time_test $F 'ma = ma < 0 ? -ma : ma;' '' \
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
