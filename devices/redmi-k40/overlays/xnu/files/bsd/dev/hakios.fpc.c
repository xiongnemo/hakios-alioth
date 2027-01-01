/*
 * Alioth, fpc_diag=read: one sample of the side sensor's two GPIOs at input
 * startup. No mux, pull, interrupt, reset or power changes. The input level
 * and the output latch are separate, even when a pin is muxed away from GPIO.
 *
 * The phone's fingerprint_fpc node names GPIO23 (IRQ) and GPIO24 (reset).
 * Linux pinctrl-sm8250.c and sm8250.dtsi put 23 in the north tile, 24 in
 * the south, with a 4 KiB stride. Only CFG and IN_OUT are sampled.
 */
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.board.h>
#include <sys/systm.h>
#include <vm/memory_types.h>

extern void hakios_tl(const char *, ...) __printflike(1, 2);
extern vm_offset_t io_map(vm_map_offset_t, vm_size_t, unsigned int, vm_prot_t, bool);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
void hakios_fpc_init(void);

#define FPC_IRQ_PA      0x0f917000UL
#define FPC_RESET_PA    0x0f518000UL

struct fpc_pin {
	uint32_t cfg, io;
};

static bool
fpc_read_pin(vm_offset_t pa, struct fpc_pin *pin)
{
	/* io_map rounds down. Keep the aligned address for ml_io_unmap(), and
	 * request only a read-only, temporary device page in kernel_map. */
	vm_offset_t offset = pa & PAGE_MASK;
	vm_offset_t page = io_map(pa - offset, PAGE_SIZE, VM_WIMG_IO, VM_PROT_READ, true);
	if (!page) {
		return false;
	}
	const volatile uint32_t *regs = (const volatile uint32_t *)(page + offset);
	pin->cfg = regs[0];
	pin->io = regs[1];
	ml_io_unmap(page, PAGE_SIZE);
	return pin->cfg != ~0u && pin->io != ~0u;
}

void
hakios_fpc_init(void)
{
	char mode[8];
	struct fpc_pin irq, reset;

	if (!PE_parse_boot_arg_str("fpc_diag", mode, sizeof(mode)) || strcmp(mode, "read") != 0) {
		return;
	}
	if (!hakios_board_is_alioth()) {
		hakios_tl("fpc: skipped on this board\n");
		return;
	}
	if (!fpc_read_pin(FPC_IRQ_PA, &irq)) {
		hakios_tl("fpc: gpio23 unavailable\n");
		return;
	}
	if (!fpc_read_pin(FPC_RESET_PA, &reset)) {
		hakios_tl("fpc: gpio24 unavailable\n");
		return;
	}
	hakios_tl("fpc: gpio23 cfg=%#x in=%u out=%u gpio24 cfg=%#x in=%u out=%u\n",
	    irq.cfg, irq.io & 1, (irq.io >> 1) & 1, reset.cfg, reset.io & 1, (reset.io >> 1) & 1);
}
