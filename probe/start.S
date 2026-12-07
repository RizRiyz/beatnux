/* hart1-probe: what hart 1 of the ESP32-S31 can do for Linux.  Bare metal,
 * loaded at 0x50000000 by beat-hart0 and entered in M-mode. */
	.section .text.start, "ax"
	.globl _start
_start:
	csrw	mie, zero
	la	sp, _stack_top
	la	t0, m_vec
	ori	t0, t0, 3		/* CLIC mode, not vectored */
	csrw	mtvec, t0
	call	main
1:	wfi
	j	1b

.macro SAVE
	addi	sp, sp, -64
	sw	ra, 0(sp);  sw t0, 4(sp);  sw t1, 8(sp);  sw t2, 12(sp)
	sw	a0, 16(sp); sw a1, 20(sp); sw a2, 24(sp); sw a3, 28(sp)
	sw	a4, 32(sp); sw a5, 36(sp); sw a6, 40(sp); sw a7, 44(sp)
	sw	t3, 48(sp); sw t4, 52(sp); sw t5, 56(sp); sw t6, 60(sp)
.endm
.macro RESTORE
	lw	ra, 0(sp);  lw t0, 4(sp);  lw t1, 8(sp);  lw t2, 12(sp)
	lw	a0, 16(sp); lw a1, 20(sp); lw a2, 24(sp); lw a3, 28(sp)
	lw	a4, 32(sp); lw a5, 36(sp); lw a6, 40(sp); lw a7, 44(sp)
	lw	t3, 48(sp); lw t4, 52(sp); lw t5, 56(sp); lw t6, 60(sp)
	addi	sp, sp, 64
.endm

	.align 6			/* CLIC mode: mtvec[5:0] are the mode */
	.globl m_vec
m_vec:
	SAVE
	csrr	a0, mcause
	csrr	a1, mepc
	csrr	a2, mtval
	mv	a3, sp
	call	m_trap
	RESTORE
	mret

	.align 6			/* stvec is in CLIC mode too: bits 5:0 are not address */
	.globl s_vec
s_vec:
	SAVE
	csrr	a0, scause
	csrr	a1, sepc
	csrr	a2, stval
	mv	a3, sp
	call	s_trap
	RESTORE
	sret

	.globl s_ecall
s_ecall:			/* a7 = function, a0 = argument; returns a0 */
	ecall
	ret
