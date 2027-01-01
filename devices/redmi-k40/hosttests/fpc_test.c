/* C: the two TLMM pages are the only device memory the boot diagnostic may map.
 * A host read-only mapping catches even writes which put the original value back. */
#include "fakekernel.h"
#include <sys/mman.h>

typedef vm_offset_t vm_map_offset_t;
typedef int vm_prot_t;
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_WIMG_IO 7

static const char *mode;
static bool alioth = true;
static unsigned boards, maps, unmaps, fail_map;
static uint32_t cfg[] = {1, 0x200}, io[] = {1, 2};
static void *live;

static boolean_t
PE_parse_boot_arg_str(const char *name, char *dst, int size)
{
	CHECK(strcmp(name, "fpc_diag") == 0, "wrong option");
	if (!mode) return false;
	snprintf(dst, (size_t)size, "%s", mode);
	return true;
}

#define volatile(...) ("" ::: "memory")
#include "bsd/dev/hakios.fpc.c"
#undef volatile

int umi_rpmh_fpc_vote(bool *restored)
{
	(void)restored;
	CHECK(false, "RPMh entered by read");
	return EBUSY;
}

int umi_rpmh_fpc_cycle(bool (*prepare)(void *), void (*pulse)(void *), void *arg, bool *restored)
{
	(void)prepare; (void)pulse; (void)arg; (void)restored;
	CHECK(false, "power path entered by read");
	return EBUSY;
}

bool
hakios_board_is_alioth(void)
{
	boards++;
	return alioth;
}

vm_offset_t
io_map(vm_map_offset_t pa, vm_size_t size, unsigned flags, vm_prot_t prot, bool temporary)
{
	unsigned i = maps++;
	CHECK(i < 2 && pa == (i ? 0x0f518000 : 0x0f914000), "unexpected page");
	CHECK(size == PAGE_SIZE && flags == VM_WIMG_IO && prot == VM_PROT_READ && temporary,
	    "not one temporary read-only device page");
	CHECK(!live, "previous page held");
	if (maps == fail_map || i >= 2 || live) return 0;
	live = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (live == MAP_FAILED) abort();
	memset(live, 0xff, PAGE_SIZE);
	uint32_t *regs = (uint32_t *)((char *)live + (i ? 0 : 0x3000));
	regs[0] = cfg[i];
	regs[1] = io[i];
	if (mprotect(live, PAGE_SIZE, PROT_READ)) abort();
	return (vm_offset_t)live;
}

void
ml_io_unmap(vm_offset_t va, vm_size_t size)
{
	CHECK(live && va == (vm_offset_t)live && size == PAGE_SIZE, "wrong mapping released");
	if (live && munmap(live, PAGE_SIZE)) abort();
	live = NULL;
	unmaps++;
}

static void
probe(const char *arg, unsigned expected_maps, unsigned expected_unmaps)
{
	mode = arg;
	hakios_fpc_init();
	CHECK(maps == expected_maps && unmaps == expected_unmaps && !live, "maps %u, unmaps %u", maps, unmaps);
	CHECK(!fake_nstarted && !fake_locks_held && !fake_panics, "unexpected work or leaked resources");
}

static void
off(void)
{
	probe(NULL, 0, 0);
	probe("0", 0, 0);
	probe("1", 0, 0);
	probe("read-extra", 0, 0);
	probe("READ", 0, 0);
	CHECK(!boards && !*log_text(), "disabled diagnostic did work");
}

static void
wrong_board(void)
{
	alioth = false;
	probe("read", 0, 0);
	CHECK(boards == 1 && logged("fpc: skipped"), "board guard");
}

static void
levels(void)
{
	probe("read", 2, 2);
	CHECK(boards == 1 && strcmp(log_text(),
	    "fpc: gpio23 cfg=0x1 in=1 out=0 gpio24 cfg=0x200 in=0 out=1\n") == 0, "configuration and levels");
}

static void
other_mux(void)
{
	cfg[0] = 4;
	cfg[1] = 8;
	io[0] = 2;
	io[1] = 1;
	probe("read", 2, 2);
	CHECK(strcmp(log_text(), "fpc: gpio23 cfg=0x4 in=0 out=1 gpio24 cfg=0x8 in=1 out=0\n") == 0,
	    "alternate functions must be reported unchanged");
}

static void
fail(unsigned n, bool map)
{
	if (map) fail_map = n;
	probe("read", n, n - (unsigned)map);
	CHECK(logged(n == 1 ? "fpc: gpio23 unavailable" : "fpc: gpio24 unavailable") && !logged("cfg="),
	    "missing or partial sample");
}

static void map23(void) { fail(1, true); }
static void map24(void) { fail(2, true); }
static void bad_cfg(void) { cfg[0] = ~0u; fail(1, false); }
static void bad_io(void) { io[1] = ~0u; fail(2, false); }

static const struct fake_scenario cases[] = {
	{ "off", off }, { "wrong_board", wrong_board }, { "levels", levels }, { "other_mux", other_mux },
	{ "map23", map23 }, { "map24", map24 }, { "bad_cfg", bad_cfg }, { "bad_io", bad_io },
};
FAKE_MAIN(cases)
