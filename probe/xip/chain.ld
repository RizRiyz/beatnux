/* flat code blob: f0 first, nothing but code (xipbench checks the size) */
SECTIONS {
	. = 0;
	.text : { *(.text.f0) *(.text*) }
	/DISCARD/ : { *(.comment) *(.note*) *(.riscv.attributes) *(.eh_frame*) }
}
