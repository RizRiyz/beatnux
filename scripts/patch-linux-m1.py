#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Beatnux M1 kernel changes (run inside the kernel tree; idempotent)."""
import sys

def sub(path, old, new):
    s = open(path).read()
    if new in s:
        return
    assert s.count(old) == 1, (path, old[:60], s.count(old))
    open(path, 'w').write(s.replace(old, new))

# Kconfig: the board option
sub('arch/riscv/Kconfig.socs', 'menu "SoC selection"\n', '''menu "SoC selection"

config BEAT_ESP32S31
	bool "Beatnux: ESP32-S31 hart 1"
	depends on MMU && !SMP && 32BIT
	help
	  Run on the second hart of an ESP32-S31, with OpenSBI's "beat"
	  platform and hart 0 running ESP-IDF.  This hart is CLIC-only:
	  trap vectors must be 64-byte aligned, scause carries mirrored
	  status bits above the cause code, and fence.i does not reach the
	  instruction cache, so it goes through the SBI.
''')

# entry.S: mask scause; 64-byte aligned vector
sub('arch/riscv/kernel/entry.S', '''	.section .irqentry.text, "ax"
''', '''	.section .irqentry.text, "ax"

/* Keep the interrupt flag and the cause code (CLIC harts mirror spp/spie above it) */
.macro cause_mask reg, tmp
#ifdef CONFIG_BEAT_ESP32S31
	srai	\\tmp, \\reg, __riscv_xlen - 1
	slli	\\tmp, \\tmp, __riscv_xlen - 1
	slli	\\reg, \\reg, __riscv_xlen - 12
	srli	\\reg, \\reg, __riscv_xlen - 12
	or	\\reg, \\reg, \\tmp
#endif
.endm
''')
s = open('arch/riscv/kernel/entry.S').read()
if 'cause_mask s4, s5' not in s:
    n = s.count('\tcsrr s4, CSR_CAUSE\n\tcsrr s5, CSR_SCRATCH\n')
    assert n == 2, n
    s = s.replace('\tcsrr s4, CSR_CAUSE\n\tcsrr s5, CSR_SCRATCH\n',
                  '\tcsrr s4, CSR_CAUSE\n\tcause_mask s4, s5\n\tcsrr s5, CSR_SCRATCH\n')
    open('arch/riscv/kernel/entry.S', 'w').write(s)
sub('arch/riscv/kernel/entry.S', '''	csrr 	a0, CSR_CAUSE
	/* Exclude IRQs */
	blt  	a0, zero, .Lnew_valid_map_cpus_restore_context_a0
''', '''	csrr 	a0, CSR_CAUSE
	/* Exclude IRQs */
	blt  	a0, zero, .Lnew_valid_map_cpus_restore_context_a0
#ifdef CONFIG_BEAT_ESP32S31
	slli	a0, a0, __riscv_xlen - 12
	srli	a0, a0, __riscv_xlen - 12
#endif
''')
sub('arch/riscv/kernel/entry.S', 'SYM_CODE_START(handle_exception)\n',
    '\t.balign 64\t/* CLIC: stvec ignores the low 6 bits */\nSYM_CODE_START(handle_exception)\n')

# head.S: every stvec target 64-byte aligned
sub('arch/riscv/kernel/head.S', '''	csrw CSR_SATP, a0
.align 2
1:''', '''	csrw CSR_SATP, a0
.align 6
1:''')
sub('arch/riscv/kernel/head.S', '.align 2\n.Lsecondary_park:', '.align 6\n.Lsecondary_park:')

# I-cache: through the SBI
sub('arch/riscv/include/asm/cacheflush.h', '''static inline void local_flush_icache_all(void)
{
	asm volatile ("fence.i" ::: "memory");
}''', '''#ifdef CONFIG_BEAT_ESP32S31
void beat_flush_icache(void);

static inline void local_flush_icache_all(void)
{
	beat_flush_icache();
}
#else
static inline void local_flush_icache_all(void)
{
	asm volatile ("fence.i" ::: "memory");
}
#endif''')
s = open('arch/riscv/mm/cacheflush.c').read()
if 'beat_flush_icache' not in s:
    s += '''
#ifdef CONFIG_BEAT_ESP32S31
#include <asm/sbi.h>

/*
 * fence.i does not reach this hart's instruction cache: the SBI writes
 * the data cache back and invalidates the instruction cache.
 */
void beat_flush_icache(void)
{
	sbi_ecall(SBI_EXT_RFENCE, SBI_EXT_RFENCE_REMOTE_FENCE_I,
		  0, -1UL, 0, 0, 0, 0);
}
EXPORT_SYMBOL(beat_flush_icache);
#endif
'''
    open('arch/riscv/mm/cacheflush.c', 'w').write(s)

# No sie/sip on this hart (CLIC mode): the accesses are illegal instructions
s = open('arch/riscv/kernel/head.S').read()
if 'BEAT_ESP32S31' not in s:
    old = '\tcsrw CSR_IE, zero\n\tcsrw CSR_IP, zero\n'
    assert s.count(old) == 2, s.count(old)
    s = s.replace(old, '#ifndef CONFIG_BEAT_ESP32S31\t/* no sie/sip: CLIC */\n' + old + '#endif\n')
    open('arch/riscv/kernel/head.S', 'w').write(s)
s = open('drivers/irqchip/irq-riscv-intc.c').read()
if 'BEAT_ESP32S31' not in s:
    for op in ('csr_clear(CSR_IE, BIT(d->hwirq));', 'csr_set(CSR_IE, BIT(d->hwirq));'):
        assert s.count(op) == 1, op
        s = s.replace(op, 'if (!IS_ENABLED(CONFIG_BEAT_ESP32S31))\t/* no sie: CLIC */\n\t\t\t' + op)
    open('drivers/irqchip/irq-riscv-intc.c', 'w').write(s)

# Idle with SIE on around wfi: interrupts are delivered by OpenSBI only while SIE is set
sub('arch/riscv/kernel/process.c', '''void noinstr arch_cpu_idle(void)
{
	cpu_do_idle();
}''', '''void noinstr arch_cpu_idle(void)
{
#ifdef CONFIG_BEAT_ESP32S31
	/*
	 * Interrupts reach S-mode only while SIE is set (OpenSBI delivers them
	 * by hand), so wait with SIE on, as x86 does with "sti; hlt".  OpenSBI
	 * steps over this wfi when an interrupt lands on it before it runs.
	 */
	mb();
	__asm__ __volatile__("csrs sstatus, %0\\n\\twfi\\n\\tcsrc sstatus, %0"
			     : : "r"(SR_SIE) : "memory");
#else
	cpu_do_idle();
#endif
}''')

# M2: drivers/soc/beat (beat-link: screen + keyboard over the link to hart 0)
import os, shutil
W = os.environ.get('BEAT_W', '/w')
os.makedirs('drivers/soc/beat', exist_ok=True)
for f in ('beat-link.c', 'Kconfig', 'Makefile'):
    shutil.copy(f'{W}/kernel/drivers/beat/{f}', f'drivers/soc/beat/{f}')
shutil.copy(f'{W}/include/beat_link.h', 'drivers/soc/beat/beat_link.h')
sub('drivers/soc/Kconfig', 'source "drivers/soc/apple/Kconfig"\n',
    'source "drivers/soc/apple/Kconfig"\nsource "drivers/soc/beat/Kconfig"\n')
sub('drivers/soc/Makefile', 'obj-y\t\t\t\t+= apple/\n', 'obj-y\t\t\t\t+= apple/\nobj-y\t\t\t\t+= beat/\n')
print("ok")
