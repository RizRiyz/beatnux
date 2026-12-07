OUTPUT_ARCH(riscv)
ENTRY(_start)
SECTIONS
{
	. = 0x50000000;
	.text : { *(.text.start) *(.text*) }
	.rodata : { *(.rodata*) *(.srodata*) }
	.data : { *(.data*) *(.sdata*) }
	_bss_start = .;
	.bss : { *(.bss*) *(.sbss*) *(COMMON) }
	_bss_end = .;
	. = ALIGN(4096);
	pt = .;			/* an Sv32 root page table */
	. += 4096;
	. += 16384;
	_stack_top = .;
}
