/* The tail as it sits in the Image: from 0x40 (after the 64-byte header) to before 0x1000 (the stock .text) */
ENTRY(_tail)
SECTIONS
{
	. = 0x40;
	.text : { KEEP(*(.text.entry)) *(.text .text.*) }
	.rodata : { *(.rodata .rodata.*) }
	.params : ALIGN(8) { KEEP(*(.params)) }
	.data : { *(.data .data.*) }
	.bss : { *(.bss .bss.* COMMON) }
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.exidx*) }
}
code1 = 0x4;
ASSERT(SIZEOF(.data) == 0, "the tail has no writable data")
ASSERT(SIZEOF(.bss) == 0, "the tail has no bss")
ASSERT(. <= 0x1000, "the tail must end before 0x1000")
