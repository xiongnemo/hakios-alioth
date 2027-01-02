/*
 * The system cache of the SM8250 for the GPU's own buffers (boot-arg gpu_llc=N, 2027-01-02): one file with
 * hakios.adreno.c, which includes it, apart so that hosttests/gpu_llc_test.c can run it against registers of its own.
 *
 * Between everything on the chip and the memory stands a cache of 3 MB in four banks (the LLCC). Every request passes
 * it, whoever makes it, so it never shows two users different things; but only those with a "slice" of it get room
 * there. Linux and the vendor's driver give the GPU two: 12 for what it draws with and 11 for its walks through its page
 * tables (llcc-kona.c: 1 MB each at the most). This port gave it none: each of the boot loader's slices is marked
 * "no room" (TRP_SCID_DIS_CAP_ALLOC all ones), and every texture and every read of a shadow map went to the memory.
 * On iOS 27 on this phone, with the same GPU at the same clock, the two slices took 4 to 11 % off a frame (run LLC1,
 * 2026-12-28); this is that driver's way (drivers/board/adreno.c there, gpu_llc), which has run there ever since.
 *
 * What the GPU asks for goes by the slice its bus interface names (GBIF_SCACHE_CNTL1), and only where the page says
 * "outer cacheable": index 4 of the SMMU's context 0, written back and allocated on reads (0xe4, the vendor's
 * LLC_NWA). Only the buffers a program has made for the GPU get it -- write-combined memory, nobody else's. The
 * ring, the fences, the surfaces that others make (the screen's among them) stay as they were.
 *
 * gpu_llc=1, 2 or 3: how many MB slice 12 may have at the most. 0 or absent: nothing here is touched.
 * gpu_llc_walks=1 (a test): the walks' slice alone, no buffer gets the attribute.
 * Anything not as expected at the start: refused, all put back, and the GPU goes on without.
 */

#define LLC_BANKS       4u
#define LLC_BANK(n)     (0x09200000u + 0x80000u * (n))
#define LLC_BCAST       0x09600000u     /* (a write here is a write to all four) */
#define LLC_SPAN        0x31000u
#define LLC_VERSION     0x30000u
#define LLC_STATUS      0x3000cu        /* bits 31:28: how many banks */
#define LLC_ACT(i)      (0x1000u * (i))
#define LLC_STATE(i)    (LLC_ACT(i) + 4u)
#define LLC_A0(i)       (0x21000u + 8u * (i))   /* the ways a slice may use */
#define LLC_A1(i)       (LLC_A0(i) + 4u)        /* 31:16 its most, in lines of a bank; 5:4 priority; 3 fixed size */
#define LLC_DIS         0x21f00u        /* a bit a slice: no room by capacity */
#define LLC_PCB         0x21f04u        /* kept while the cache's power is down */
#define LLC_WRSC        0x21f20u        /* written data kept too */
#define LLC_WALKS       11u
#define LLC_DRAWS       12u
#define LLC_SLICES      (1u << LLC_WALKS | 1u << LLC_DRAWS)
#define LLC_MB_LINES    0x1000u         /* 1 MB in lines of 64 bytes, a quarter of it in each bank */
#define LLC_IDS         0x00c6318cu     /* GBIF_SCACHE_CNTL1: 12, for each of its five kinds of request */
#define LLC_ID_MASK     0x01ffffffu
#define GBIF_SCACHE_CNTL1 (4 * 0x02)

#define LLC_MAIR1       0xe4u           /* attribute 4 of the SMMU's context: inner uncached, outer written back */
#define LLC_PTE         (4ull << 2)

struct llc_registers {
	uint32_t control[2], state[2], a0[2], a1[2];
	uint32_t dis, pcb, wrsc;
};

static vm_offset_t llc_bank[LLC_BANKS], llc_all;
static struct {
	struct llc_registers saved;
	uint32_t route, started, mb;
	bool changed, routed, online, poisoned, dis_tried;
} llc;

/* how many MB boot-arg gpu_llc asks for; 0: none */
static uint32_t
llc_wanted(void)
{
	uint32_t value = 0;

	if (!PE_parse_boot_argn("gpu_llc", &value, sizeof(value)) || value > 3) {
		return 0;
	}
	return value;
}

static void
llc_read(vm_offset_t base, struct llc_registers *r)
{
	for (unsigned i = 0; i < 2; i++) {
		r->control[i] = rd(base + LLC_ACT(LLC_WALKS + i));
		r->state[i] = rd(base + LLC_STATE(LLC_WALKS + i)) & 3u;
		r->a0[i] = rd(base + LLC_A0(LLC_WALKS + i));
		r->a1[i] = rd(base + LLC_A1(LLC_WALKS + i));
	}
	r->dis = rd(base + LLC_DIS);
	r->pcb = rd(base + LLC_PCB);
	r->wrsc = rd(base + LLC_WRSC);
}

static bool
llc_all_are(const struct llc_registers *want)
{
	struct llc_registers have;

	for (unsigned i = 0; i < LLC_BANKS; i++) {
		llc_read(llc_bank[i], &have);
		if (memcmp(&have, want, sizeof(have)) != 0) {
			return false;
		}
	}
	return true;
}

static bool
llc_map(void)
{
	/* (the first bank alone until it has said how many there are) */
	if (llc_bank[0] == 0) {
		llc_bank[0] = ml_io_map(LLC_BANK(0), LLC_SPAN);
	}
	if (llc_all == 0) {
		llc_all = ml_io_map(LLC_BCAST, LLC_SPAN);
	}
	if (llc_bank[0] == 0 || llc_all == 0) {
		return false;
	}
	uint32_t version = rd(llc_all + LLC_VERSION), banks = rd(llc_bank[0] + LLC_STATUS) >> 28;

	if (version >> 16 != 0x0200 || banks != LLC_BANKS) {
		printf("adreno: gpu_llc: the system cache is not the SM8250's: version %#x, %u banks\n", version, banks);
		return false;
	}
	for (unsigned i = 1; i < LLC_BANKS; i++) {
		if (llc_bank[i] == 0) {
			llc_bank[i] = ml_io_map(LLC_BANK(i), LLC_SPAN);
		}
		if (llc_bank[i] == 0 || rd(llc_bank[i] + LLC_STATUS) >> 28 != banks) {
			return false;
		}
	}
	return true;
}

/* The bits of our two slices only, the other thirty as they are now; false: the banks differ, or did not take it. */
static bool
llc_bits(uint32_t offset, uint32_t value)
{
	uint32_t old = rd(llc_bank[0] + offset), next = (old & ~LLC_SLICES) | (value & LLC_SLICES);

	for (unsigned i = 1; i < LLC_BANKS; i++) {
		if (rd(llc_bank[i] + offset) != old) {
			return false;
		}
	}
	if (next != old) {
		wr(llc_all + offset, next);
	}
	for (unsigned i = 0; i < LLC_BANKS; i++) {
		if (rd(llc_bank[i] + offset) != next) {
			return false;
		}
	}
	return true;
}

/* A slice on or off; going off, what is written in it goes to the memory first (its state says when). */
static bool
llc_slice(unsigned id, bool on)
{
	uint32_t command = on ? 2u : 4u;

	wr(llc_all + LLC_ACT(id), command | 1u);
	wr(llc_all + LLC_ACT(id), command);
	for (unsigned n = 0; n < 200; n++) {
		bool all = true;

		for (unsigned i = 0; i < LLC_BANKS; i++) {
			all &= (rd(llc_bank[i] + LLC_STATE(id)) & 3u) == (on ? 1u : 2u);
		}
		if (all) {
			return true;
		}
		sleep_us(10);
	}
	printf("adreno: gpu_llc: slice %u does not go %s\n", id, on ? "on" : "off");
	return false;
}

static void
llc_attributes(const struct llc_registers *r)
{
	for (unsigned i = 0; i < 2; i++) {
		wr(llc_all + LLC_A1(LLC_WALKS + i), r->a1[i]);
		wr(llc_all + LLC_A0(LLC_WALKS + i), r->a0[i]);
	}
}

/* "No room" for every slice again, as found; also when a write reached only some of the banks. */
static bool
llc_dis_back(void)
{
	bool repair = false;

	if (!llc.dis_tried) {
		return true;
	}
	for (unsigned i = 0; i < LLC_BANKS; i++) {
		uint32_t now = rd(llc_bank[i] + LLC_DIS);

		if ((now ^ llc.saved.dis) & ~LLC_SLICES) {
			return false;           /* (somebody else's slice has changed meanwhile) */
		}
		repair |= now != llc.saved.dis;
	}
	if (repair) {
		wr(llc_all + LLC_DIS, llc.saved.dis);
	}
	for (unsigned i = 0; i < LLC_BANKS; i++) {
		if (rd(llc_bank[i] + LLC_DIS) != llc.saved.dis) {
			return false;
		}
	}
	llc.dis_tried = false;
	return true;
}

/*
 * All as it was found. `drained`: the GPU has finished and its bus has been halted; without that no slice is taken away
 * from under it, and all of it stays (the phone's restart clears it).
 */
static bool
llc_stop(vm_offset_t gbif_base, bool drained)
{
	if (!llc.changed || llc.poisoned) {
		return !llc.poisoned;
	}
	llc.online = false;
	bool ok = drained;

	if (ok && llc.routed) {
		wr(gbif_base + GBIF_SCACHE_CNTL1, llc.route);
		ok = rd(gbif_base + GBIF_SCACHE_CNTL1) == llc.route;
		llc.routed = !ok;
	}
	while (ok && llc.started != 0) {
		unsigned i = llc.started - 1;

		ok = llc_slice(LLC_WALKS + i, false);
		if (ok) {
			wr(llc_all + LLC_ACT(LLC_WALKS + i), llc.saved.control[i]);
			llc.started--;
		}
	}
	if (ok) {
		ok = llc_dis_back();
		ok &= llc_bits(LLC_WRSC, llc.saved.wrsc);
		ok &= llc_bits(LLC_PCB, llc.saved.pcb);
		llc_attributes(&llc.saved);
		for (unsigned i = 0; ok && i < LLC_BANKS; i++) {
			struct llc_registers now;

			llc_read(llc_bank[i], &now);
			ok = memcmp(now.a0, llc.saved.a0, sizeof(now.a0)) == 0 && memcmp(now.a1, llc.saved.a1, sizeof(now.a1)) == 0;
		}
	}
	llc.poisoned = !ok;
	llc.changed = !ok;
	printf("adreno: gpu_llc: %s\n", ok ? "the system cache is as it was found" : drained ?
	    "THE SYSTEM CACHE COULD NOT BE PUT BACK: left as it is" : "the GPU had not finished: its slices are left as they are");
	return ok;
}

/* Before the command processor starts and before any program has a buffer. True: buffers may have LLC_PTE from now on. */
static bool
llc_start(vm_offset_t gbif_base)
{
	struct llc_registers *was = &llc.saved, next;

	llc.mb = llc_wanted();
	if (llc.mb == 0 || llc.changed || llc.poisoned || !llc_map()) {
		return false;
	}
	llc_read(llc_bank[0], was);
	llc.route = rd(gbif_base + GBIF_SCACHE_CNTL1);
	if ((llc.route & LLC_ID_MASK) != 0 || !llc_all_are(was)) {
		printf("adreno: gpu_llc: refused: the bus names slices already (%#x), or the banks differ\n", llc.route);
		return false;
	}
	next = *was;
	for (unsigned i = 0; i < 2; i++) {
		next.a0[i] = 0x0fff0000;        /* all twelve ways, shared with the others */
		next.a1[i] = i == 0 ? LLC_MB_LINES << 16 | 0x18 : (llc.mb * LLC_MB_LINES) << 16 | 0x10;
		if (was->state[i] != 2 || (was->control[i] & ~4u) != 0) {
			printf("adreno: gpu_llc: refused: slice %u is in use (control %#x, state %u)\n", LLC_WALKS + i, was->control[i],
			    was->state[i]);
			return false;
		}
	}
	next.dis &= ~LLC_SLICES;
	next.pcb |= LLC_SLICES;
	next.wrsc = (next.wrsc & ~LLC_SLICES) | 1u << LLC_DRAWS;

	llc.changed = true;
	llc_attributes(&next);
	bool ok = llc_bits(LLC_PCB, next.pcb) && llc_bits(LLC_WRSC, next.wrsc);

	if (ok && next.dis != was->dis) {
		llc.dis_tried = true;           /* (noted first: a write only some banks take has to be undone too) */
		ok = llc_bits(LLC_DIS, next.dis);
	}
	ok = ok && llc_all_are(&next);
	for (unsigned i = 0; ok && i < 2; i++) {
		llc.started = i + 1;
		ok = llc_slice(LLC_WALKS + i, true);
	}
	if (ok) {
		llc.routed = true;
		wr(gbif_base + GBIF_SCACHE_CNTL1, llc.route | LLC_IDS);
		ok = rd(gbif_base + GBIF_SCACHE_CNTL1) == (llc.route | LLC_IDS);
	}
	if (!ok) {
		printf("adreno: gpu_llc: refused: the system cache did not take its settings\n");
		(void)llc_stop(gbif_base, true);        /* (the command processor has not started: nothing is under way) */
		return false;
	}
	uint32_t walks = 0;

	llc.online = !(PE_parse_boot_argn("gpu_llc_walks", &walks, sizeof(walks)) && walks != 0);
	printf("adreno: gpu_llc: %u MB of the system cache for the GPU's buffers and 1 MB for its page tables' walks%s\n", llc.mb,
	    llc.online ? "" : "; gpu_llc_walks=1: no buffer uses it");
	return true;
}

/* The bus interface's slices once more, when the core starts again (after the screen was off, after a hang). */
static void
llc_route_again(vm_offset_t gbif_base)
{
	if (llc.routed) {
		wr(gbif_base + GBIF_SCACHE_CNTL1, llc.route | LLC_IDS);
	}
}
