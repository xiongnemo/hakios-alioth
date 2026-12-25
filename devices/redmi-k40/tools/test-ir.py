#!/usr/bin/env python3
"""The IR blaster's driver (bsd/dev/hakios.ir.c) on the PC.

1. The waveform: ir_plan() and ir_render(), compiled from the driver as they are, against a model of the vendor HAL's
   arithmetic written here on its own (segments found by bisection, the carrier by its phase from the segment's first
   sample): the two hand-worked samples, random frames, the edges and every rejection.
2. The hardware part (probe, frame, SMMU route, stop, run's end) against a fake clock controller, pin controller,
   serial engine and SMMU, in each of the end states: done, timeout, bus error, stuck, no DMA interface, no SMMU slot,
   and the rest of the steps. The fake checks as it goes that the probe writes nothing but the clock vote, that the
   wrapper's vote bits 6-9 are never cleared, that the engine is touched only with its clocks on and only in its first
   page, that the pins are lent only around a transfer and are back at rest before its status is read, that the
   engine's address reaches the waveform (and only it, read-only) through the SMMU, and that the vote's bit 12 and the
   SMMU's registers end as they were found.

usage: test-ir.py [-v]     (-v: the driver's log lines too)
"""
from bisect import bisect_left
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile

VERBOSE = '-v' in sys.argv[1:]
ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'overlays/xnu/files/bsd/dev/hakios.ir.c'
INCLUDE = ROOT / 'overlays/xnu/files/bsd'

source = SOURCE.read_text()
begin = source.index('/* ==== the part test-ir.py compiles on the PC begins here')
end = source.index('/* ==== the part test-ir.py compiles on the PC ends here')
middle = source[begin:end]

# ---- the model ------------------------------------------------------------------------------------------------------

CARRIER_MIN, CARRIER_MAX, TIMES_MAX, TIME_MIN, MARK_MAX, TOTAL_MAX = 30000, 56000, 512, 6, 10000, 600000


def model(carrier, times):
    """('EINVAL'|'EMSGSIZE', None) or (None, (period, high, samples, words, [words]))."""
    if not CARRIER_MIN <= carrier <= CARRIER_MAX or not 1 <= len(times) <= TIMES_MAX:
        return 'EINVAL', None
    total = 0
    for i, us in enumerate(times):
        if us < TIME_MIN:
            return 'EINVAL', None
        if i % 2 == 0 and us > MARK_MAX:
            return 'EMSGSIZE', None
        if total + us > TOTAL_MAX:
            return 'EMSGSIZE', None
        total += us
    period = (1920000 + carrier // 2) // carrier
    high = 10 * period // 25
    samples = (total - 5) * 48 // 25
    count = samples // 32 + 1
    ends, at = [], 0
    for us in times:
        at += us
        ends.append(at - 5)

    def first_sample(segment):
        # the first i with floor(i*25/48) > ends[segment-1]
        return 0 if segment == 0 else ((ends[segment - 1] + 1) * 48 + 24) // 25

    bits = bytearray(count * 32)
    pattern = bytes([1]) * high + bytes(period - high)
    for segment in range(0, len(times), 2):
        lo = min(first_sample(segment), samples)
        hi = min(first_sample(segment + 1) if segment + 1 < len(times) else samples, samples)
        if hi > lo:
            n = hi - lo
            bits[lo:hi] = (pattern * (n // period + 1))[:n]
    # (a check on the bisection: each sample's segment, the other way round, for small frames)
    if samples < 4000:
        for i in range(samples):
            t = i * 25 // 48
            segment = min(bisect_left(ends, t), len(times) - 1)
            lit = segment % 2 == 0 and (i - first_sample(segment)) % period < high
            assert bits[i] == lit, (carrier, times, i)
    text = bits.translate(bytes.maketrans(b'\x00\x01', b'01')).decode()
    words = [int(text[w * 32:w * 32 + 32], 2) for w in range(count)]
    return None, (period, high, samples, count, words)


def nec(b):
    out = [9000, 4500]
    for byte in b:
        for bit in range(8):
            out += [560, 1690 if byte >> bit & 1 else 560]
    return out + [560]


# ---- the C side -----------------------------------------------------------------------------------------------------

PRELUDE = r'''
#define __USE_MINGW_ANSI_STDIO 1
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef EMSGSIZE
#define EMSGSIZE 40
#endif
#ifndef ETIMEDOUT
#define ETIMEDOUT 60
#endif
typedef uintptr_t vm_offset_t;
#if defined(__MINGW32__)
#define __printflike(a, b) __attribute__((format(gnu_printf, a, b)))
#else
#define __printflike(a, b) __attribute__((format(printf, a, b)))
#endif
#include <sys/hakios.ir.h>

static bool leaving;
static int say(const char *format, ...) __printflike(1, 2);
static uint32_t rd(vm_offset_t address);
static void wr(vm_offset_t address, uint32_t value);
static uint64_t now_us(void);
static void spin_us(uint64_t us);
static void sleep_us(uint64_t us);
static vm_offset_t io_map(uint64_t phys, uint32_t size);
static uint64_t phys_of(vm_offset_t va);
static void clean_to_memory(vm_offset_t va, uint64_t bytes);
static void smmu_lock(void);
static void smmu_unlock(void);
static vm_offset_t tables_alloc(void);
'''

MOCK = r'''
/* ---- the fakes --------------------------------------------------------------------------------------------------- */

static const char *scenario = "";
static struct {
	bool map_fail, bus_clock_off, engine_clock_off, uart, no_dma, fifo_off, busy, no_rate, v1, dfs_off, pins_lent_found;
	bool tables_fail, no_wave, readback_fail, level1;
	int finish;     /* 0 done, 1 never (stops when told), 2 a bus error, 3 never and will not stop */
	int smmu;       /* 0 free slot, 1 no free match register, 2 no free context, 3 a bypass match, 4 a translating match,
	                   5 CLIENTPD */
} sc;

static uint32_t gcc_mem[0x60000 / 4], tlmm_mem[0x4000 / 4], se_mem[0x1000 / 4], qup_mem[0x1000 / 4];
static uint32_t smmu0[0x1000 / 4], smmu1[0x1000 / 4], ctx_mem[128][0x1000 / 4];
static uint32_t smmu0_found[0x1000 / 4], smmu1_found[0x1000 / 4], ctx_found[128][0x1000 / 4];
static uint8_t wave_pool[IR_WAVE_PAGES * 4096 + 4096], table_pool[3 * 4096 + 4096];
static uint32_t *mock_wave;
static uint64_t fake_now, tx_start;
static uint32_t tx_words, se_status_now, m_irq_now, dma_stat_now;
static bool tx_running, probe_mode, smmu_locked;
static unsigned se_touches, smmu_writes, transfers;
static uint32_t sent[IR_WAVE_WORDS], sent_count;
static uint64_t sent_address;
static vm_offset_t cleaned_from;
static uint64_t cleaned_bytes;
static uint32_t exp_clk_sel = 2, exp_m_clk_cfg = 10u << 4 | 1;
static char log_text[1 << 16];
static size_t log_length;

static void
fail(const char *format, ...)
{
	va_list list;

	printf("FAIL [%s]: ", scenario);
	va_start(list, format);
	vprintf(format, list);
	va_end(list);
	printf("\n");
	exit(1);
}

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (strncmp(line, "ir: ", 4) != 0) {
		fail("a log line that does not begin with \"ir: \": %s", line);
	}
	printf("LOG %s", line);
	if (log_length + strlen(line) + 1 < sizeof(log_text)) {
		memcpy(log_text + log_length, line, strlen(line) + 1);
		log_length += strlen(line);
	}
	return length;
}

static void tick(void);

static uint64_t now_us(void) { return fake_now; }
static void spin_us(uint64_t us) { fake_now += us; tick(); }
static void sleep_us(uint64_t us) { if (leaving) fail("slept on the way out"); fake_now += us; tick(); }
static uint64_t phys_of(vm_offset_t va) { return (uint64_t)va; }
static void clean_to_memory(vm_offset_t va, uint64_t bytes) { cleaned_from = va; cleaned_bytes = bytes; }
static void smmu_lock(void) { if (leaving) return; if (smmu_locked) fail("the SMMU lock taken twice"); smmu_locked = true; }
static void smmu_unlock(void) { if (leaving) return; if (!smmu_locked) fail("the SMMU lock let go unheld"); smmu_locked = false; }

static vm_offset_t
align_page(uint8_t *pool)
{
	return ((vm_offset_t)pool + 4095) & ~(vm_offset_t)4095;
}

static vm_offset_t
tables_alloc(void)
{
	if (sc.tables_fail) {
		return 0;
	}
	memset((void *)align_page(table_pool), 0, 3 * 4096);
	return align_page(table_pool);
}

static vm_offset_t
io_map(uint64_t phys, uint32_t size)
{
	if (phys == GCC_PHYS && size == GCC_SIZE) {
		return (vm_offset_t)gcc_mem;
	}
	if (phys == TLMM_PHYS && size == TLMM_SIZE) {
		return (vm_offset_t)tlmm_mem;
	}
	if (phys == SE_PHYS) {
		if (size > 0x1000) {
			fail("the engine mapped past its first page (%#x bytes)", size);
		}
		return sc.map_fail ? 0 : (vm_offset_t)se_mem;
	}
	if (phys == QUP_PHYS && size <= 0x1000) {
		return (vm_offset_t)qup_mem;
	}
	if (phys == SMMU_PHYS && size == 0x1000) {
		return (vm_offset_t)smmu0;
	}
	if (phys == SMMU_PHYS + 0x1000 && size == 0x1000) {
		return (vm_offset_t)smmu1;
	}
	if (phys >= SMMU_PHYS + 128 * 0x1000ull && phys < SMMU_PHYS + 256 * 0x1000ull && size == 0x1000) {
		return (vm_offset_t)ctx_mem[(phys - SMMU_PHYS) / 0x1000 - 128];
	}
	fail("an unexpected map: %#llx, %#x bytes", (unsigned long long)phys, size);
	return 0;
}

#define IN(array, a) ((a) >= (vm_offset_t)(array) && (a) < (vm_offset_t)(array) + sizeof(array))

static bool
pins_lent_now(void)
{
	for (unsigned i = 0; i < 4; i++) {
		if ((tlmm_mem[i * 0x400] & 0x3ff) == PIN_LENT) {
			return true;
		}
	}
	return false;
}

static void
engine_clocks_needed(uint32_t offset)
{
	uint32_t vote = gcc_mem[GCC_VOTE / 4];

	se_touches++;
	if ((vote & 0x3c0) != 0x3c0 || !(vote & VOTE_SE2) || (gcc_mem[0x1726c / 4] & CBCR_OFF)) {
		fail("the engine touched (%#x) with its clocks off (vote %#x)", offset, vote);
	}
}

static void
cbcr_follow(void)
{
	uint32_t vote = gcc_mem[GCC_VOTE / 4];

	gcc_mem[0x17004 / 4] = (vote & VOTE_M_AHB) && !sc.bus_clock_off ? 0 : CBCR_OFF;
	gcc_mem[0x23000 / 4] = (vote & VOTE_CORE) ? 0 : CBCR_OFF;
	gcc_mem[0x23008 / 4] = (vote & VOTE_CORE_2X) ? 0 : CBCR_OFF;
	gcc_mem[0x17008 / 4] = 0x80000002;      /* (s_ahb under hardware gating: reads "off" whatever the vote) */
	gcc_mem[0x1726c / 4] = (vote & VOTE_SE2) && !sc.engine_clock_off ? 0 : CBCR_OFF;
}

/* the engine's address, as the SMMU (and only the SMMU) would take it */
static uint32_t *
translate(uint64_t address, uint32_t bytes)
{
	uint32_t n, s2cr, type, cb, *context, valid;
	uint64_t ttbr0, *l1, *l2, *l3, first = 0;

	if (smmu0[SMMU_SCR0 / 4] & SCR0_CLIENTPD) {
		return (uint32_t *)(vm_offset_t)address;
	}
	for (n = 0; n < 128; n++) {
		uint32_t smr = smmu0[SMMU_SMR(n) / 4];

		if (smr >> 31 && (((smr & 0x7fff) ^ IR_STREAM) & ~(smr >> 16 & 0x7fff)) == 0) {
			break;
		}
	}
	if (n == 128) {
		fail("stream %#x is matched by nobody: the SMMU faults it", IR_STREAM);
	}
	s2cr = smmu0[SMMU_S2CR(n) / 4];
	type = s2cr >> 16 & 3;
	if (type == 1) {
		return (uint32_t *)(vm_offset_t)address;
	}
	if (type != 0) {
		fail("the stream's match register faults it");
	}
	cb = s2cr & 0xff;
	context = ctx_mem[cb];
	if (!(context[SMMU_CB_SCTLR / 4] & 1) || (smmu1[SMMU_CBAR(cb) / 4] >> 16 & 3) != 1 ||
	    context[SMMU_CB_TCR / 4] != SMMU_TCR_39_BITS || context[SMMU_CB_MAIR0 / 4] != SMMU_MAIR0) {
		fail("context %u is not set up for stage 1 (sctlr %#x, cbar %#x, tcr %#x)", cb, context[0], smmu1[cb],
		    context[SMMU_CB_TCR / 4]);
	}
	ttbr0 = context[SMMU_CB_TTBR0 / 4] | (uint64_t)context[SMMU_CB_TTBR0 / 4 + 1] << 32;
	if (ttbr0 >> 48 != cb) {
		fail("the context's address space %llu is not its number %u", (unsigned long long)(ttbr0 >> 48), cb);
	}
	l1 = (uint64_t *)(vm_offset_t)(ttbr0 & 0x0000fffffffff000ull);
	valid = 0;
	for (unsigned i = 0; i < 512; i++) {
		valid += (l1[i] & 1) != 0;
	}
	if (valid != 1 || (l1[address >> 30 & 0x1ff] & 3) != 3) {
		fail("the first table has %u entries, or none for the address", valid);
	}
	l2 = (uint64_t *)(vm_offset_t)(l1[address >> 30 & 0x1ff] & 0x0000fffffffff000ull);
	valid = 0;
	for (unsigned i = 0; i < 512; i++) {
		valid += (l2[i] & 1) != 0;
	}
	if (valid != 1 || (l2[address >> 21 & 0x1ff] & 3) != 3) {
		fail("the second table has %u entries, or none for the address", valid);
	}
	l3 = (uint64_t *)(vm_offset_t)(l2[address >> 21 & 0x1ff] & 0x0000fffffffff000ull);
	valid = 0;
	for (unsigned i = 0; i < 512; i++) {
		if (l3[i] & 1) {
			valid++;
			if ((l3[i] & 0xfff) != IR_PTE_READ_ONLY || !(l3[i] >> 7 & 1)) {
				fail("page %u is not mapped read-only (%#llx)", i, (unsigned long long)l3[i]);
			}
			if ((l3[i] & 0x0000fffffffff000ull) != (uint64_t)(vm_offset_t)mock_wave + 4096ull * i) {
				fail("page %u does not lead to the waveform's page %u", i, i);
			}
		}
	}
	if (valid != IR_WAVE_PAGES) {
		fail("the context maps %u pages, not the waveform's %u", valid, IR_WAVE_PAGES);
	}
	for (uint64_t a = address; a < address + bytes; a += 4096) {
		uint64_t pte = l3[a >> 12 & 0x1ff];

		if (!(pte & 1)) {
			fail("the transfer reads past what is mapped (%#llx)", (unsigned long long)a);
		}
		if (a == address) {
			first = (pte & 0x0000fffffffff000ull) | (a & 0xfff);
		}
	}
	return (uint32_t *)(vm_offset_t)first;
}

static void
transfer_starts(uint32_t bytes)
{
	uint32_t *from;

	if (probe_mode) {
		fail("the probe started a transfer");
	}
	for (unsigned i = 0; i < 4; i++) {
		if ((tlmm_mem[i * 0x400] & 0x3ff) != PIN_LENT) {
			fail("GPIO%u is not lent to the engine when the transfer starts (%#x)", 115 + i, tlmm_mem[i * 0x400]);
		}
	}
	if (se_mem[SPI_TX_TRANS_LEN / 4] * 4 != bytes || se_mem[GENI_M_CMD0 / 4] != SPI_TX_ONLY || se_mem[SE_DMA_TX_ATTR / 4] != 1 ||
	    !(se_mem[GENI_DMA_MODE_EN / 4] & 1) || se_mem[SPI_WORD_LEN / 4] != 28 || se_mem[GENI_TX_PACKING_CFG0 / 4] != 0x000bfbfe ||
	    se_mem[GENI_TX_PACKING_CFG1 / 4] != 0x0003fdfe || se_mem[GENI_BYTE_GRAN / 4] != 2 || (se_mem[SPI_TRANS_CFG / 4] & 3) ||
	    se_mem[SPI_CPHA / 4] || se_mem[SPI_CPOL / 4] || se_mem[SPI_LOOPBACK / 4] || se_mem[SPI_DEMUX_SEL / 4] ||
	    se_mem[SE_GSI_EVENT_EN / 4] || (se_mem[SE_DMA_TX_IRQ_EN_SET / 4] & 7) != 7) {
		fail("the engine is not set up for 32-bit words by DMA (len %#x, cmd %#x, attr %#x, mode %#x, word %#x)",
		    se_mem[SPI_TX_TRANS_LEN / 4], se_mem[GENI_M_CMD0 / 4], se_mem[SE_DMA_TX_ATTR / 4], se_mem[GENI_DMA_MODE_EN / 4],
		    se_mem[SPI_WORD_LEN / 4]);
	}
	if (se_mem[GENI_CLK_SEL / 4] != exp_clk_sel || se_mem[GENI_SER_M_CLK_CFG / 4] != exp_m_clk_cfg) {
		fail("clk_sel %u / m_clk_cfg %#x, not %u / %#x", se_mem[GENI_CLK_SEL / 4], se_mem[GENI_SER_M_CLK_CFG / 4], exp_clk_sel,
		    exp_m_clk_cfg);
	}
	if (cleaned_from != (vm_offset_t)mock_wave || cleaned_bytes < bytes) {
		fail("the waveform was not cleaned out of the caches before the transfer");
	}
	sent_address = se_mem[SE_DMA_TX_PTR_L / 4] | (uint64_t)se_mem[SE_DMA_TX_PTR_H / 4] << 32;
	from = translate(sent_address, bytes);
	if (from != mock_wave) {
		fail("the engine's address does not lead to the waveform's start");
	}
	memcpy(sent, from, bytes);
	sent_count = bytes / 4;
	tx_words = bytes / 4;
	tx_start = fake_now;
	tx_running = true;
	se_status_now |= GENI_M_ACTIVE;
	transfers++;
}

static void
tick(void)
{
	if (tx_running && (sc.finish == 0 || sc.finish == 2) && fake_now >= tx_start + (uint64_t)tx_words * 50 / 3) {
		tx_running = false;
		se_status_now &= ~GENI_M_ACTIVE;
		dma_stat_now |= DMA_TX_DONE | 2u | (sc.finish == 2 ? DMA_TX_BUS_ERROR : 0);
		m_irq_now |= M_IRQ_DONE;
	}
}

static uint32_t
rd(vm_offset_t a)
{
	uint32_t offset;

	if (IN(gcc_mem, a)) {
		return gcc_mem[(a - (vm_offset_t)gcc_mem) / 4];
	}
	if (IN(tlmm_mem, a)) {
		return tlmm_mem[(a - (vm_offset_t)tlmm_mem) / 4];
	}
	if (IN(se_mem, a)) {
		offset = (uint32_t)(a - (vm_offset_t)se_mem);
		engine_clocks_needed(offset);
		if ((offset == SE_DMA_TX_IRQ_STAT || offset == GENI_M_IRQ_STATUS) && pins_lent_now()) {
			fail("the engine's status (%#x) read while the pins are still lent", offset);
		}
		switch (offset) {
		case GENI_STATUS:
			return se_status_now;
		case GENI_M_IRQ_STATUS:
			return m_irq_now;
		case SE_DMA_TX_IRQ_STAT:
			return dma_stat_now;
		default:
			return se_mem[offset / 4];
		}
	}
	if (IN(qup_mem, a)) {
		if ((gcc_mem[GCC_VOTE / 4] & 0x3c0) != 0x3c0) {
			fail("the wrapper read with its bus clocks off");
		}
		return qup_mem[(a - (vm_offset_t)qup_mem) / 4];
	}
	if (IN(smmu0, a)) {
		offset = (uint32_t)(a - (vm_offset_t)smmu0);
		if (offset >= 0x800 && !smmu_locked && !leaving) {
			fail("the SMMU's match registers read without the lock");
		}
		return smmu0[offset / 4];
	}
	if (IN(smmu1, a)) {
		return smmu1[(a - (vm_offset_t)smmu1) / 4];
	}
	if (IN(ctx_mem, a)) {
		offset = (uint32_t)((a - (vm_offset_t)ctx_mem) % 0x1000);
		if (offset == SMMU_CB_TLBSTATUS) {
			return 0;
		}
		return ctx_mem[(a - (vm_offset_t)ctx_mem) / 0x1000][offset / 4];
	}
	fail("a read outside every block: %#llx", (unsigned long long)a);
	return 0;
}

static void
wr(vm_offset_t a, uint32_t value)
{
	uint32_t offset;

	if (IN(gcc_mem, a)) {
		offset = (uint32_t)(a - (vm_offset_t)gcc_mem);
		if (offset != GCC_VOTE) {
			fail("the clock controller written at %#x", offset);
		}
		if (gcc_mem[GCC_VOTE / 4] & 0x3c0 & ~value) {
			fail("a wrapper vote bit (6-9) cleared: %#x -> %#x", gcc_mem[GCC_VOTE / 4], value);
		}
		if ((gcc_mem[GCC_VOTE / 4] ^ value) & ~(VOTE_WRAPPER | VOTE_SE2)) {
			fail("somebody else's vote bit changed: %#x -> %#x", gcc_mem[GCC_VOTE / 4], value);
		}
		gcc_mem[GCC_VOTE / 4] = value;
		cbcr_follow();
		return;
	}
	if (IN(tlmm_mem, a)) {
		offset = (uint32_t)(a - (vm_offset_t)tlmm_mem);
		if (probe_mode) {
			fail("the probe wrote the pins");
		}
		if (offset % 0x1000 != 0) {
			fail("a pin's IO register written");
		}
		tlmm_mem[offset / 4] = value;
		return;
	}
	if (IN(se_mem, a)) {
		offset = (uint32_t)(a - (vm_offset_t)se_mem);
		engine_clocks_needed(offset);
		if (probe_mode) {
			fail("the probe wrote the engine (%#x)", offset);
		}
		switch (offset) {
		case GENI_M_IRQ_CLEAR:
			m_irq_now &= ~value;
			return;
		case SE_DMA_TX_IRQ_CLR:
			dma_stat_now &= ~value;
			return;
		case GENI_M_CMD_CTRL:
			if (sc.finish != 3 && (value & (M_CMD_CTRL_CANCEL | M_CMD_CTRL_ABORT))) {
				tx_running = false;
				se_status_now &= ~GENI_M_ACTIVE;
				m_irq_now |= value & M_CMD_CTRL_CANCEL ? M_IRQ_CANCEL : M_IRQ_ABORT;
			}
			return;
		case SE_DMA_TX_FSM_RST:
			if (sc.finish != 3) {
				dma_stat_now |= DMA_TX_RESET_DONE;
			}
			return;
		case SE_DMA_TX_LEN:
			se_mem[offset / 4] = value;
			transfer_starts(value);
			return;
		default:
			se_mem[offset / 4] = value;
			return;
		}
	}
	if (IN(smmu0, a)) {
		offset = (uint32_t)(a - (vm_offset_t)smmu0);
		if (probe_mode) {
			fail("the probe wrote the SMMU");
		}
		if (!smmu_locked && !leaving) {
			fail("the SMMU's match registers written without the lock");
		}
		smmu_writes++;
		smmu0[offset / 4] = value;
		return;
	}
	if (IN(smmu1, a)) {
		if (probe_mode) {
			fail("the probe wrote the SMMU");
		}
		smmu_writes++;
		smmu1[(a - (vm_offset_t)smmu1) / 4] = value;
		return;
	}
	if (IN(ctx_mem, a)) {
		uint32_t cb = (uint32_t)((a - (vm_offset_t)ctx_mem) / 0x1000);

		offset = (uint32_t)((a - (vm_offset_t)ctx_mem) % 0x1000);
		if (probe_mode) {
			fail("the probe wrote an SMMU context");
		}
		smmu_writes++;
		if (offset == SMMU_CB_FSR) {
			ctx_mem[cb][offset / 4] &= ~value;              /* (write one to clear) */
		} else if (offset == SMMU_CB_TCR && sc.readback_fail) {
			/* (a register that does not take what is written) */
		} else if (offset != SMMU_CB_TLBIASID && offset != SMMU_CB_TLBSYNC) {
			ctx_mem[cb][offset / 4] = value;
		}
		return;
	}
	fail("a write outside every block: %#llx", (unsigned long long)a);
}

/* ---- the phone as this kernel finds it (the K40's own values where a run has read them) ------------------------- */

static void
preset(unsigned level, uint32_t source, uint32_t m, uint32_t n)
{
	uint32_t cfg = source << 8 | 1;

	if (m != 0) {
		cfg |= 2u << 12;
		gcc_mem[RCG_PERF_M(level) / 4] = m;
		gcc_mem[RCG_PERF_N(level) / 4] = ~(n - m) & 0xffff;
	}
	gcc_mem[RCG_PERF_CFG(level) / 4] = cfg;
}

static void
phone(void)
{
	gcc_mem[GCC_VOTE / 4] = 0x4104340;      /* (UMI BT's log on this phone: bits 6, 8, 9, 14, 20, 26) */
	cbcr_follow();
	gcc_mem[RCG_DFSR / 4] = sc.dfs_off ? 0 : 1;
	gcc_mem[RCG_CFG / 4] = 1;               /* (without DFS: the crystal) */
	/* gcc-kona.c's s2 table: GPLL0-even 300 MHz * M/N, the crystal */
	preset(0, 6, 384, 15625);               /* 7.3728 MHz */
	preset(1, 6, 768, 15625);               /* 14.7456 */
	preset(2, 0, 0, 0);                     /* 19.2 */
	preset(3, 6, 1536, 15625);              /* 29.4912 */
	preset(4, 6, 8, 75);                    /* 32 */
	preset(5, 6, 4, 25);                    /* 48 */
	preset(6, 6, 16, 75);                   /* 64 */
	preset(7, 6, 8, 25);                    /* 96 */
	if (sc.no_rate) {
		preset(2, 6, 1536, 15625);
		preset(5, 6, 1536, 15625);
		preset(7, 6, 1536, 15625);
	}
	for (unsigned i = 0; i < 4; i++) {
		tlmm_mem[i * 0x400] = sc.pins_lent_found ? 0x84 : 0x1;  /* (a GPIO input pulled down) */
		tlmm_mem[i * 0x400 + 1] = 0;
	}
	se_mem[GENI_FW_REVISION_RO / 4] = sc.uart ? 0x201 : 0x101;
	se_mem[GENI_IF_DISABLE_RO / 4] = sc.fifo_off ? 1 : 0;
	se_mem[SE_DMA_IF_EN_RO / 4] = sc.no_dma ? 0 : 1;
	se_mem[SE_HW_PARAM_0 / 4] = 0x20102864; /* (engine 4's on this phone: 32 bits, 16 words) */
	se_status_now = sc.busy ? GENI_M_ACTIVE : 0;
	qup_mem[QUP_HW_VER / 4] = sc.v1 ? 0x10000000 : 0x20000000;
	smmu0[SMMU_SCR0 / 4] = 0x2e0406 | (sc.smmu == 5 ? SCR0_CLIENTPD : 0);  /* (000633-play.log) */
	smmu0[SMMU_IDR0 / 4] = 0x08000080;     /* 128 match registers */
	smmu0[SMMU_IDR1 / 4] = 0x60000000 | 96; /* 4 KB pages, 128 of them, 96 contexts */
	for (uint32_t n = 0; n < (sc.smmu == 1 ? 128u : 40u); n++) {
		smmu0[SMMU_SMR(n) / 4] = 1u << 31 | (0x1000 + n);
		smmu0[SMMU_S2CR(n) / 4] = n % 96;
		ctx_mem[n % 96][SMMU_CB_SCTLR / 4] = SMMU_SCTLR_ON;
	}
	ctx_mem[40][SMMU_CB_SCTLR / 4] = SMMU_SCTLR_ON;         /* somebody's, though no match register sends to it */
	ctx_mem[41][SMMU_CB_FSR / 4] = 2;                       /* a fault left behind */
	ctx_mem[42][SMMU_CB_TCR / 4] = 0x1234;                  /* free: what it holds must come back */
	ctx_mem[42][SMMU_CB_MAIR0 / 4] = 0x5678;
	smmu1[SMMU_CBAR(42) / 4] = 0x00000abc;
	if (sc.smmu == 2) {
		for (unsigned c = 40; c < 96; c++) {
			ctx_mem[c][SMMU_CB_SCTLR / 4] = SMMU_SCTLR_ON;
		}
	}
	if (sc.smmu == 3) {
		smmu0[SMMU_SMR(5) / 4] = 1u << 31 | IR_STREAM;
		smmu0[SMMU_S2CR(5) / 4] = 1u << 16;
	}
	if (sc.smmu == 4) {
		smmu0[SMMU_SMR(7) / 4] = 1u << 31 | 0xfu << 16 | 0x5a0;   /* (a mask that covers 0x5a3) */
		smmu0[SMMU_S2CR(7) / 4] = 7;
	}
	memcpy(smmu0_found, smmu0, sizeof(smmu0));
	memcpy(smmu1_found, smmu1, sizeof(smmu1));
	memcpy(ctx_found, ctx_mem, sizeof(ctx_mem));
}

/* ---- the scenarios ---------------------------------------------------------------------------------------------- */

static const char *
errname(int error)
{
	switch (error) {
	case 0: return "0";
	case EINVAL: return "EINVAL";
	case EMSGSIZE: return "EMSGSIZE";
	case EPERM: return "EPERM";
	case EIO: return "EIO";
	case ENOMEM: return "ENOMEM";
	case ETIMEDOUT: return "ETIMEDOUT";
	default: return "E?";
	}
}

static void
frame_set(struct hakios_ir_frame *f, uint32_t carrier, const uint32_t *times, uint32_t count)
{
	memset(f, 0, sizeof(*f));
	f->carrier_hz = carrier;
	f->count = count;
	memcpy(f->times_us, times, count * 4);
}

static void
check_rest(const char *when)
{
	for (unsigned i = 0; i < 4; i++) {
		if (tlmm_mem[i * 0x400] != pin_rest[i]) {
			fail("%s: GPIO%u is %#x, not at rest (%#x)", when, 115 + i, tlmm_mem[i * 0x400], pin_rest[i]);
		}
	}
}

static void
check_vote(const char *when)
{
	if ((gcc_mem[GCC_VOTE / 4] & VOTE_SE2) != (0x4104340u & VOTE_SE2)) {
		fail("%s: the engine's vote bit 12 is not as found (%#x)", when, gcc_mem[GCC_VOTE / 4]);
	}
	if ((gcc_mem[GCC_VOTE / 4] & 0x3c0) != 0x3c0) {
		fail("%s: the wrapper's vote bits are not all set (%#x)", when, gcc_mem[GCC_VOTE / 4]);
	}
}

static void
check_smmu_as_found(const char *when)
{
	if (memcmp(smmu0, smmu0_found, sizeof(smmu0)) || memcmp(smmu1, smmu1_found, sizeof(smmu1)) ||
	    memcmp(ctx_mem, ctx_found, sizeof(ctx_mem))) {
		for (unsigned i = 0; i < 0x400; i++) {
			if (smmu0[i] != smmu0_found[i]) {
				fail("%s: SMMU %#x is %#x, found %#x", when, i * 4, smmu0[i], smmu0_found[i]);
			}
			if (smmu1[i] != smmu1_found[i]) {
				fail("%s: SMMU page 1 %#x is %#x, found %#x", when, i * 4, smmu1[i], smmu1_found[i]);
			}
		}
		for (unsigned c = 0; c < 128; c++) {
			for (unsigned i = 0; i < 0x400; i++) {
				if (ctx_mem[c][i] != ctx_found[c][i]) {
					fail("%s: context %u %#x is %#x, found %#x", when, c, i * 4, ctx_mem[c][i], ctx_found[c][i]);
				}
			}
		}
	}
}

static void
report(const char *what, int error)
{
	printf("%s errno=%s step=%u frames=%u errors=%u route=%u words=%u elapsed=%u dma=%#x irq=%#x preset=%u divider=%u "
	    "oversampling=%u transfers=%u address=%#llx\n", what, errname(error), st.step, st.frames, st.errors, st.smmu_route,
	    st.words, st.elapsed_us, st.dma_status, st.irq_status, st.preset, st.divider, st.oversampling, transfers,
	    (unsigned long long)sent_address);
}

static int
run_scenario(const char *name)
{
	static const uint32_t sample[] = { 100, 100, 100 };
	static uint32_t nec_times[67];
	static const uint8_t nec_bytes[4] = { 0x20, 0xdf, 0x10, 0xef };
	struct hakios_ir_frame frame;
	unsigned touches;
	int error;

	scenario = name;
	memset(&sc, 0, sizeof(sc));
	if (!strcmp(name, "done")) {
	} else if (!strcmp(name, "timeout")) {
		sc.finish = 1;
	} else if (!strcmp(name, "bus-error")) {
		sc.finish = 2;
	} else if (!strcmp(name, "stuck")) {
		sc.finish = 3;
	} else if (!strcmp(name, "no-dma")) {
		sc.no_dma = true;
	} else if (!strcmp(name, "no-smmu-slot")) {
		sc.smmu = 1;
	} else if (!strcmp(name, "no-smmu-context")) {
		sc.smmu = 2;
	} else if (!strcmp(name, "smmu-bypass-match")) {
		sc.smmu = 3;
	} else if (!strcmp(name, "smmu-translated-match")) {
		sc.smmu = 4;
	} else if (!strcmp(name, "smmu-clientpd")) {
		sc.smmu = 5;
	} else if (!strcmp(name, "smmu-readback")) {
		sc.readback_fail = true;
	} else if (!strcmp(name, "tables-memory")) {
		sc.tables_fail = true;
	} else if (!strcmp(name, "no-wave")) {
		sc.no_wave = true;
	} else if (!strcmp(name, "map")) {
		sc.map_fail = true;
	} else if (!strcmp(name, "bus-clock")) {
		sc.bus_clock_off = true;
	} else if (!strcmp(name, "engine-clock")) {
		sc.engine_clock_off = true;
	} else if (!strcmp(name, "protocol")) {
		sc.uart = true;
	} else if (!strcmp(name, "busy")) {
		sc.busy = true;
	} else if (!strcmp(name, "rate")) {
		sc.no_rate = true;
	} else if (!strcmp(name, "qup-v1")) {
		sc.v1 = true;
		exp_m_clk_cfg = 5u << 4 | 1;
	} else if (!strcmp(name, "no-dfs")) {
		sc.dfs_off = true;
		exp_clk_sel = 0;
	} else if (!strcmp(name, "fifo-off")) {
		sc.fifo_off = true;
	} else if (!strcmp(name, "pins-lent-found")) {
		sc.pins_lent_found = true;
	} else if (!strcmp(name, "level1")) {
		sc.level1 = true;
	} else {
		fail("no such scenario");
	}
	phone();
	mock_wave = (uint32_t *)align_page(wave_pool);
	asked = level = sc.level1 ? 1 : 2;
	st.level = level;
	st.preset = st.smmu_match = st.smmu_slot = st.smmu_context = ~0u;
	wave = sc.no_wave ? NULL : mock_wave;

	/* a probe: nothing but the vote written, the vote's bit 12 back after */
	probe_mode = true;
	probe_locked();
	probe_mode = false;
	report("probe", 0);
	if (!sc.map_fail) {
		check_vote("after the probe");
		for (unsigned i = 0; i < 4; i++) {
			if (tlmm_mem[i * 0x400] != st.pins[i]) {
				fail("the probe changed GPIO%u", 115 + i);
			}
		}
	}
	check_smmu_as_found("after the probe");

	/* the 38 kHz sample frame */
	frame_set(&frame, 38000, sample, 3);
	error = send_locked(&frame);
	report("send", error);
	if (!sc.map_fail) {
		check_rest("after the frame");
	}
	if (st.step == HAKIOS_IR_STEP_STUCK) {
		if ((gcc_mem[GCC_VOTE / 4] & VOTE_SE2) == 0) {
			fail("a stuck engine's clock vote was withdrawn while it may run");
		}
	} else if (!sc.map_fail) {
		check_vote("after the frame");
	}
	if (st.step != HAKIOS_IR_STEP_OK && transfers == 0 && smmu_writes != 0 && st.smmu_route == HAKIOS_IR_ROUTE_NONE) {
		check_smmu_as_found("after a refused frame");
	}
	if (transfers) {
		printf("sent");
		for (uint32_t i = 0; i < sent_count; i++) {
			printf(" %08x", sent[i]);
		}
		printf("\n");
	}

	/* a second frame: NEC 20:DF:10:EF (the route kept; a stuck engine not touched again) */
	for (unsigned b = 0, k = 2; b < 4; b++) {
		for (unsigned bit = 0; bit < 8; bit++) {
			nec_times[k++] = 560;
			nec_times[k++] = nec_bytes[b] >> bit & 1 ? 1690 : 560;
		}
	}
	nec_times[0] = 9000;
	nec_times[1] = 4500;
	nec_times[66] = 560;
	frame_set(&frame, 38000, nec_times, 67);
	touches = se_touches;
	error = send_locked(&frame);
	report("send2", error);
	if (st.step == HAKIOS_IR_STEP_STUCK && se_touches != touches) {
		fail("a stuck engine was touched again by a frame");
	}
	if (transfers) {
		uint32_t sum = 0;

		for (uint32_t i = 0; i < sent_count; i++) {
			sum = sum * 31 + sent[i];
		}
		printf("sent2 %u %08x %08x %08x sum %08x\n", sent_count, sent[0], sent[1], sent[2], sum);
	}

	/* a probe once more (a stuck engine: not touched) */
	touches = se_touches;
	probe_mode = true;
	probe_locked();
	probe_mode = false;
	if (st.step == HAKIOS_IR_STEP_STUCK && se_touches != touches) {
		fail("a stuck engine was touched by a probe");
	}
	report("probe2", 0);

	/* the run's end: the pins at rest, the SMMU and bit 12 as found */
	leaving = true;
	quiesce_hardware();
	if (!sc.map_fail) {
		check_rest("at the run's end");
		check_vote("at the run's end");
	}
	check_smmu_as_found("at the run's end");
	if (tx_running && sc.finish != 3) {
		fail("a transfer still runs at the run's end");
	}
	printf("PASS %s\n", name);
	return 0;
}

/* ---- the waveform alone ---------------------------------------------------------------------------------------- */

static uint32_t rendered[IR_WAVE_WORDS];

static int
run_wave(const char *path)
{
	static struct hakios_ir_frame frame;
	FILE *file = fopen(path, "r");
	char line[8192];

	if (file == NULL) {
		fail("cannot open %s", path);
	}
	while (fgets(line, sizeof(line), file)) {
		struct ir_plan plan;
		char *at = line, *next;
		int error;

		memset(&frame, 0, sizeof(frame));
		frame.carrier_hz = (uint32_t)strtoul(at, &next, 10);
		at = next;
		frame.count = (uint32_t)strtoul(at, &next, 10);
		at = next;
		for (uint32_t i = 0; i < frame.count && i < HAKIOS_IR_TIMES_MAX; i++) {
			frame.times_us[i] = (uint32_t)strtoul(at, &next, 10);
			at = next;
		}
		error = ir_plan(&frame, &plan);
		printf("R %s", errname(error));
		if (error == 0) {
			if (plan.words > IR_WAVE_WORDS) {
				fail("%u words: more than the buffer holds", plan.words);
			}
			rendered[plan.words] = 0xdeadbeef;
			ir_render(&frame, &plan, rendered);
			printf(" %u %u %u %u", plan.period, plan.high, plan.samples, plan.words);
			for (uint32_t i = 0; i < plan.words; i++) {
				printf(" %x", rendered[i]);
			}
			if (plan.words < IR_WAVE_WORDS && rendered[plan.words] != 0xdeadbeef) {
				fail("the render wrote past its words");
			}
		}
		printf("\n");
	}
	fclose(file);
	return 0;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOFBF, 1 << 20);
	if (sizeof(struct hakios_ir_frame) != 2056 || sizeof(struct hakios_ir_status) != 256 ||
	    offsetof(struct hakios_ir_status, elapsed_us) != 108 || offsetof(struct hakios_ir_status, level) != 112) {
		fail("the ABI: frame %zu bytes, status %zu (elapsed_us at %zu, level at %zu)", sizeof(struct hakios_ir_frame),
		    sizeof(struct hakios_ir_status), offsetof(struct hakios_ir_status, elapsed_us),
		    offsetof(struct hakios_ir_status, level));
	}
	if (argc == 3 && !strcmp(argv[1], "wave")) {
		return run_wave(argv[2]);
	}
	if (argc == 2) {
		return run_scenario(argv[1]);
	}
	printf("frame %zu status %zu\n", sizeof(struct hakios_ir_frame), sizeof(struct hakios_ir_status));
	return 0;
}
'''

IOCCOM = r'''
#ifndef _SYS_IOCCOM_H_
#define _SYS_IOCCOM_H_
#define _IOC(inout, group, num, len) ((unsigned long)((inout) | (((len) & 0x1fff) << 16) | ((group) << 8) | (num)))
#define _IOR(g, n, t) _IOC(0x40000000u, (g), (n), sizeof(t))
#define _IOW(g, n, t) _IOC(0x80000000u, (g), (n), sizeof(t))
#endif
'''


def compile_program(directory):
    (directory / 'sys').mkdir()
    (directory / 'sys/ioccom.h').write_text(IOCCOM)
    c = directory / 'test-ir.c'
    c.write_text(PRELUDE + '\n#line 1 "hakios.ir.c (middle part)"\n' + middle + '\n#line 1 "test-ir mock"\n' + MOCK)
    binary = directory / ('test-ir.exe' if sys.platform == 'win32' else 'test-ir')
    compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    base = [compiler, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I', str(directory), '-I',
            str(INCLUDE), str(c), '-o', str(binary)]
    for extra in (['-fsanitize=address,undefined', '-fno-sanitize-recover=all'], []):
        result = subprocess.run(base[:1] + extra + base[1:], capture_output=True, text=True)
        if result.returncode == 0:
            return binary, extra
        if not extra:
            sys.exit('test-ir: the driver does not compile:\n' + result.stderr)
    return None, None


def run(binary, *args):
    result = subprocess.run([str(binary), *args], capture_output=True, text=True)
    if result.returncode != 0:
        sys.exit('test-ir: %s %s failed (%d):\n%s%s' % (binary.name, ' '.join(args), result.returncode,
                                                       result.stdout[-4000:], result.stderr[-4000:]))
    return result.stdout


def check_waveform(binary, directory):
    rng = random.Random(1225)
    frames = [
        (38000, [100, 100, 100]),
        (38000, nec([0x20, 0xdf, 0x10, 0xef])),
        (30000, [6]), (56000, [6]), (38000, [10000]), (38000, [6, 6]), (40000, [600, 600, 1200, 600]),
        (38000, [10000, 590000]),                                   # exactly the longest frame
        (36000, [10000, 50000] * 10),                               # 600000 us in 20 times
        (56000, [6] * 512),                                         # the most times, the shortest
        (30000, [10000] + [1150] * 511),                            # 512 times, 597650 us
        (33000, [9000, 4500, 560, 560, 560, 1690] + [560] * 2),
    ]
    for _ in range(300):
        count = rng.randint(1, 60)
        frames.append((rng.randint(CARRIER_MIN, CARRIER_MAX),
                       [rng.randint(TIME_MIN, MARK_MAX if i % 2 == 0 else 20000) for i in range(count)]))
    for _ in range(20):
        frames.append((rng.choice([36000, 38000, 40000, 56000]), [rng.randint(6, 40) for _ in range(rng.randint(100, 512))]))
    refused = [
        (29999, [100]), (56001, [100]), (38000, []), (38000, [100] * 513), (38000, [5]), (38000, [100, 5]),
        (38000, [10001]), (38000, [100, 100, 10001]), (38000, [10000, 590001]), (38000, [100, 0xffffffff]),
        (38000, [10001, 5]), (38000, [5, 10001]), (38000, [0]), (0, [100]), (38000, [10000, 589996, 6]),
        (38000, [100, 0xfffffff0, 100]),
    ]
    rejected_by_rule = sum(1 for f in refused if model(*f)[0])
    assert rejected_by_rule == len(refused), 'a refusal the model lets through'
    every = frames + refused
    lines = ['%d %d %s' % (carrier, len(times), ' '.join(map(str, times))) for carrier, times in every]
    (directory / 'frames.txt').write_text('\n'.join(lines) + '\n')
    out = run(binary, 'wave', str(directory / 'frames.txt')).splitlines()
    assert len(out) == len(every), (len(out), len(every))
    for (carrier, times), line in zip(every, out):
        fields = line.split()
        error, plan = model(carrier, times)
        if error:
            assert fields == ['R', error], ('refusal', carrier, times[:8], fields[:2], error)
            continue
        assert fields[1] == '0', ('refused', carrier, times[:8], fields[:2])
        got = [int(x) for x in fields[2:6]], [int(x, 16) for x in fields[6:]]
        assert got[0] == list(plan[:4]), ('plan', carrier, times[:8], got[0], plan[:4])
        if got[1] != plan[4]:
            bad = next(i for i, (a, b) in enumerate(zip(got[1], plan[4])) if a != b)
            raise AssertionError('frame %d Hz %s...: word %d is %08x, the model says %08x' % (carrier, times[:6], bad,
                                                                                            got[1][bad], plan[4][bad]))
    # the two hand-worked samples (the K90 port's nonstandard doc, section 3.3)
    _, sample = model(38000, [100, 100, 100])
    assert sample[:4] == (51, 20, 566, 18) and sample[4][:3] == [0xfffff000, 0x00001fff, 0xfe000000], sample[:4]
    ones = sum(bin(w).count('1') for w in sample[4])
    _, frame = model(38000, nec([0x20, 0xdf, 0x10, 0xef]))
    assert frame[2] == 130512 and frame[3] == 4079, frame[:4]
    longest = model(38000, [10000, 590000])[1]
    assert longest[3] == 36000, longest[:4]
    return len(frames), len(refused), ones, sum(bin(w).count('1') for w in frame[4])


EXPECT = {
    # scenario: (probe step, first frame errno, first frame step, route after the frames, a transfer happens)
    'done': (1, '0', 1, 1, True),
    'timeout': (1, 'ETIMEDOUT', 10, 1, True),
    'bus-error': (1, 'EIO', 11, 1, True),
    'stuck': (1, 'EIO', 12, 1, True),
    'no-dma': (5, 'EIO', 5, 0, False),
    'no-smmu-slot': (13, 'EIO', 13, 0, False),
    'no-smmu-context': (13, 'EIO', 13, 0, False),
    'smmu-bypass-match': (1, '0', 1, 2, True),
    'smmu-translated-match': (13, 'EIO', 13, 0, False),
    'smmu-clientpd': (1, '0', 1, 2, True),
    'smmu-readback': (1, 'EIO', 13, 0, False),
    'tables-memory': (1, 'ENOMEM', 9, 0, False),
    'no-wave': (1, 'ENOMEM', 9, 0, False),
    'map': (2, 'EIO', 2, 0, False),
    'bus-clock': (3, 'EIO', 3, 0, False),
    'engine-clock': (8, 'EIO', 8, 0, False),
    'protocol': (4, 'EIO', 4, 0, False),
    'busy': (6, 'EIO', 6, 0, False),
    'rate': (7, 'EIO', 7, 0, False),
    'qup-v1': (1, '0', 1, 1, True),
    'no-dfs': (1, '0', 1, 1, True),
    'fifo-off': (1, '0', 1, 1, True),
    'pins-lent-found': (1, '0', 1, 1, True),
    'level1': (1, 'EPERM', 1, 0, False),
}


def fields(line):
    return dict(item.split('=', 1) for item in line.split()[1:] if '=' in item)


def check_scenarios(binary):
    _, sample = model(38000, [100, 100, 100])
    _, frame = model(38000, nec([0x20, 0xdf, 0x10, 0xef]))
    sum2 = 0
    for w in frame[4]:
        sum2 = (sum2 * 31 + w) & 0xffffffff
    probe_lines = None
    for name, (probe_step, errno, step, route, sends) in EXPECT.items():
        out = run(binary, name)
        lines = out.splitlines()
        assert lines[-1] == 'PASS ' + name, (name, lines[-3:])
        rows = {line.split()[0]: line for line in lines if line.split()[0] in ('probe', 'send', 'send2', 'probe2')}
        probe, send = fields(rows['probe']), fields(rows['send'])
        assert int(probe['step']) == probe_step, (name, 'probe step', probe['step'])
        assert send['errno'] == errno and int(send['step']) == step, (name, 'frame', send['errno'], send['step'])
        assert int(fields(rows['probe2'])['route']) == route, (name, 'route', rows['probe2'])
        sent = [line for line in lines if line.startswith('sent ')]
        assert bool(sent) == sends, (name, 'a transfer', sent[:1])
        if sends:
            words = [int(x, 16) for x in sent[0].split()[1:]]
            assert words == sample[4], (name, 'the words sent', words[:4])
            assert abs(int(send['elapsed']) - 18 * 50 // 3) <= 20 or step != 1, (name, 'elapsed', send['elapsed'])
        if step == 1 and errno == '0':
            second = fields(rows['send2'])
            assert second['errno'] == '0' and int(second['frames']) == 2, (name, 'the second frame', rows['send2'])
            sent2 = next(line for line in lines if line.startswith('sent2 ')).split()
            assert int(sent2[1]) == frame[3] and int(sent2[-1], 16) == sum2, (name, 'the NEC frame', sent2)
            assert abs(int(second['elapsed']) - frame[3] * 50 // 3) <= 20, (name, 'NEC elapsed', second['elapsed'])
        if name == 'stuck':
            assert fields(rows['send2'])['errno'] == 'EIO' and int(fields(rows['probe2'])['step']) == 12
        if name == 'qup-v1':
            assert probe['oversampling'] == '2' and probe['divider'] == '5', (name, probe)
        if name in ('done', 'no-dfs'):
            assert probe['divider'] == '10' and probe['preset'] == ('2' if name == 'done' else '0'), (name, probe)
        if name == 'smmu-bypass-match':
            assert int(send['address'], 16) != 0x40000000, (name, 'physical address expected')
        if name == 'done':
            assert int(send['address'], 16) == 0x40000000, (name, 'the IOVA expected')
            probe_lines = [line[4:] for line in lines if line.startswith('LOG ')]
        if VERBOSE:
            print('---- %s' % name)
            print('\n'.join(line[4:] for line in lines if line.startswith('LOG ')))
    return probe_lines


def main():
    with tempfile.TemporaryDirectory(prefix='hakios-ir-') as d:
        directory = Path(d)
        binary, extra = compile_program(directory)
        sizes = run(binary).strip()
        nframes, nrefused, ones, nec_ones = check_waveform(binary, directory)
        probe_lines = check_scenarios(binary)
    print('PASS: ABI %s' % sizes)
    print('PASS: waveform: %d frames word for word against the model, %d refused as the rules say; 38 kHz 100,100,100: '
          '566 samples, 18 words, fffff000 00001fff fe000000, %d lit samples; NEC 20:DF:10:EF: 130512 samples, %d lit'
          % (nframes, nrefused, ones, nec_ones))
    print('PASS: hardware: %d scenarios (%s)%s' % (len(EXPECT), ', '.join(EXPECT),
                                                    ' with ASan/UBSan' if extra else ' (no sanitizers on this compiler)'))
    if VERBOSE and probe_lines:
        print('the first probe, as logged in the "done" scenario:')
        print(''.join(line + '\n' for line in probe_lines[:14]), end='')


if __name__ == '__main__':
    main()
