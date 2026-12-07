/* hart1-probe: what hart 1 of the ESP32-S31 can do for Linux (round 2).
 *
 * Known from round 1 (probe-round1.c): CLIC mode only, mideleg/mie/mip
 * hard-wired to 0, S-mode and Sv32 work once CPU_APM lets REE2 into PSRAM,
 * fence.i does not reach the instruction cache.  This round: what clock the
 * time CSR counts, whether it runs through wfi, injecting an S interrupt by
 * hand, and explicit cache maintenance through the ROM. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))

/* ESP-IDF's soc headers (esp32s31). */
#define UART0           0x2038A000u
#define UART_FIFO       (UART0 + 0x00)
#define UART_STATUS     (UART0 + 0x1c)
#define SYST            0x20399000u
#define SYST_CONF       (SYST + 0x00)
#define SYST_UNIT0_OP   (SYST + 0x04)
#define SYST_T1_HI      (SYST + 0x24)
#define SYST_T1_LO      (SYST + 0x28)
#define SYST_T1_CONF    (SYST + 0x38)
#define SYST_U0_HI      (SYST + 0x40)
#define SYST_U0_LO      (SYST + 0x44)
#define SYST_COMP1_LOAD (SYST + 0x54)
#define SYST_INT_ENA    (SYST + 0x64)
#define SYST_INT_CLR    (SYST + 0x6c)
#define INTMTX_CORE1    (0x20585000u + 0x800)
#define CLIC_CTRL(id)   (0x10801000u + 4 * (id))
#define SRC_SYSTIMER_T1 34
#define TIMER_ID        (16 + 2)

/* ROM (esp32s31.rom.ld, rom/cache.h). */
typedef int (*cache_all_fn)(uint32_t map);
#define Cache_WriteBack_All  ((cache_all_fn)0x2f800600)
#define Cache_Invalidate_All ((cache_all_fn)0x2f8005f8)
#define MAP_ICACHE1 (1u << 1)
#define MAP_DCACHE  (1u << 4)

static void putc_(char c)
{
	while (((REG(UART_STATUS) >> 16) & 0xff) >= 120)
		;
	REG(UART_FIFO) = (uint8_t)c;
}
static void puts_(const char *s)
{
	while (*s) {
		if (*s == '\n')
			putc_('\r');
		putc_(*s++);
	}
}
static void hex(uint32_t v)
{
	puts_("0x");
	for (int i = 28; i >= 0; i -= 4)
		putc_("0123456789abcdef"[(v >> i) & 15]);
}
static void dec(uint32_t v)
{
	char b[11];
	int i = 10;
	b[i] = 0;
	do {
		b[--i] = '0' + v % 10;
		v /= 10;
	} while (v);
	puts_(b + i);
}

#define csrr(n) ({ uint32_t _v; __asm__ volatile("csrr %0, " #n : "=r"(_v)); _v; })
#define csrw(n, v) __asm__ volatile("csrw " #n ", %0" ::"r"(v))
#define csrs(n, v) __asm__ volatile("csrs " #n ", %0" ::"r"(v))
#define csrc(n, v) __asm__ volatile("csrc " #n ", %0" ::"r"(v))

static volatile int m_timer_hits, s_timer_hits, inject, deferred;

static uint64_t systimer_now(void)
{
	REG(SYST_UNIT0_OP) = 1u << 30;
	while (!(REG(SYST_UNIT0_OP) & (1u << 29)))
		;
	return (uint64_t)REG(SYST_U0_HI) << 32 | REG(SYST_U0_LO);
}

static uint64_t rdtime64(void)
{
	uint32_t hi, lo, hi2;
	do {
		hi = csrr(timeh);
		lo = csrr(time);
		hi2 = csrr(timeh);
	} while (hi != hi2);
	return (uint64_t)hi << 32 | lo;
}

/* ESP-IDF's order: alarm off, target, load, alarm on. */
static void timer_arm(uint32_t us)
{
	uint64_t t = systimer_now() + (uint64_t)us * 16;
	REG(SYST_CONF) &= ~(1u << 23);
	REG(SYST_T1_CONF) = 0; /* unit 0, one shot */
	REG(SYST_T1_HI) = (uint32_t)(t >> 32);
	REG(SYST_T1_LO) = (uint32_t)t;
	REG(SYST_COMP1_LOAD) = 1;
	REG(SYST_INT_CLR) = 1u << 1;
	REG(SYST_INT_ENA) |= 1u << 1;
	REG(SYST_CONF) |= 1u << 23;
}

static void halt(void)
{
	puts_("PROBE HALT\n");
	for (;;)
		__asm__ volatile("wfi");
}

extern char s_vec[], m_vec[], pt[];

/* M-mode traps (CLIC mode: mcause also holds mpil, mpie, mpp). */
void m_trap(uint32_t cause, uint32_t epc, uint32_t tval, uint32_t *regs)
{
	uint32_t code = cause & 0xfff, from = (cause >> 28) & 3;

	if (cause & 0x80000000u) {
		if (code != TIMER_ID) {
			puts_("M: unexpected interrupt ");
			hex(cause);
			puts_("\n");
			REG(CLIC_CTRL(code)) &= ~(1u << 8);
			return;
		}
		REG(SYST_INT_CLR) = 1u << 1;
		m_timer_hits++;
		if (!inject)
			return;
		/* Inject a supervisor timer interrupt by hand: what the hardware would do. */
		uint32_t ss = csrr(sstatus);
		if (from == 1 && !(ss & 2)) {
			deferred++; /* S has interrupts off: not now */
			return;
		}
		csrw(sepc, epc);
		csrw(scause, 0x80000005u);
		csrw(stval, 0);
		ss = (ss & ~((1u << 8) | (1u << 5) | 2u)) | (from == 1 ? 1u << 8 : 0) | ((ss & 2) ? 1u << 5 : 0);
		csrw(sstatus, ss);
		csrw(mepc, csrr(stvec) & ~3u);
		uint32_t ms = csrr(mstatus);
		csrw(mstatus, (ms & ~(3u << 11)) | (1u << 11)); /* MPP = S */
		return;
	}
	uint16_t insn = *(volatile uint16_t *)epc;
	uint32_t len = (insn & 3) == 3 ? 4 : 2;
	if (code == 9) { /* ecall from S: a7 = function, a0 = argument */
		uint32_t fn = regs[11];
		if (fn == 3) {
			inject = 1;
			timer_arm(regs[4]);
		} else if (fn == 4) {
			regs[4] = (uint32_t)systimer_now();
		} else if (fn == 5) {
			/* What Linux's fence.i must become here. */
			Cache_WriteBack_All(MAP_DCACHE);
			Cache_Invalidate_All(MAP_ICACHE1);
		}
		csrw(mepc, epc + 4);
		return;
	}
	if (code == 4 || code == 6) {
		puts_("M: misaligned access trapped (OpenSBI emulates these)\n");
		csrw(mepc, epc + len);
		return;
	}
	puts_("M: exception mcause=");
	hex(cause);
	puts_(" mepc=");
	hex(epc);
	puts_(" mtval=");
	hex(tval);
	puts_("\n");
	halt();
}

extern uint32_t s_ecall(uint32_t arg, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t fn);
#define ECALL(fn, arg) s_ecall((arg), 0, 0, 0, 0, 0, 0, (fn))

void s_trap(uint32_t cause, uint32_t epc, uint32_t tval, uint32_t *regs)
{
	(void)regs;
	cause &= 0x80000fffu; /* CLIC mode: scause also mirrors spp, spie, spil */
	if (cause == (0x80000000u | 5)) {
		s_timer_hits++;
		return;
	}
	puts_("S: trap scause=");
	hex(cause);
	puts_(" sepc=");
	hex(epc);
	puts_(" stval=");
	hex(tval);
	puts_("\n");
	halt();
}

static int wait_for(volatile int *v, int want, uint32_t ms)
{
	uint64_t end = systimer_now() + (uint64_t)ms * 16000;
	while (systimer_now() < end)
		if (*v >= want)
			return 1;
	return 0;
}

static uint32_t code_buf[16] __attribute__((aligned(64)));

static void s_main(void)
{
	puts_("S-mode up\n");

	/* An injected supervisor timer interrupt: systimer -> CLIC (M) -> by hand -> S. */
	csrs(sstatus, 2u);
	uint32_t t0 = ECALL(4, 0);
	ECALL(3, 500);
	int ok = wait_for(&s_timer_hits, 1, 100);
	uint32_t t1 = ECALL(4, 0);
	puts_(ok ? "S: injected timer interrupt arrives: yes, " : "S: injected timer interrupt: NO, ");
	dec((t1 - t0) / 16);
	puts_(" us after arming 500\n");

	/* With S interrupts off the injection must wait. */
	csrc(sstatus, 2u);
	deferred = 0;
	ECALL(3, 200);
	for (volatile int i = 0; i < 400000; i++)
		;
	puts_("S: with SIE off: deferred ");
	dec(deferred);
	puts_(", delivered ");
	dec(s_timer_hits - 1);
	puts_("\n");
	csrs(sstatus, 2u);

	/* Self-modifying code with explicit cache maintenance (ecall 5 instead of fence.i). */
	uint32_t (*fn)(void) = (uint32_t(*)(void))code_buf;
	code_buf[0] = 0x02a00513; /* li a0, 42 */
	code_buf[1] = 0x00008067; /* ret */
	ECALL(5, 0);
	uint32_t r1 = fn();
	code_buf[0] = 0x02b00513; /* li a0, 43 */
	ECALL(5, 0);
	uint32_t r2 = fn();
	puts_("S: code write + ROM writeback/invalidate: ran ");
	dec(r1);
	puts_(" then ");
	dec(r2);
	puts_(r1 == 42 && r2 == 43 ? " (works)\n" : " (STILL STALE)\n");
	uint64_t a = systimer_now();
	ECALL(5, 0);
	uint64_t b = systimer_now();
	puts_("S: one flush takes ");
	dec((uint32_t)(b - a) * 1000u / 16u);
	puts_(" ns\n");

	puts_("PROBE DONE\n");
	for (;;)
		__asm__ volatile("wfi");
}

extern char _bss_start[], _bss_end[];

void main(void)
{
	for (char *p = _bss_start; p < _bss_end; p++)
		*p = 0;
	puts_("\n=== hart1-probe 2 ===\n");

	/* The time CSR against the 16 MHz systimer, busy and through wfi. */
	uint64_t s0 = systimer_now(), r0 = rdtime64();
	while (systimer_now() < s0 + 160000) /* 10 ms */
		;
	uint64_t s1 = systimer_now(), r1 = rdtime64();
	puts_("time CSR: ");
	dec((uint32_t)(r1 - r0) * 16u / (uint32_t)(s1 - s0) * 1000u);
	puts_(" kHz while busy (approx.)\n");

	REG(INTMTX_CORE1 + 4 * SRC_SYSTIMER_T1) = TIMER_ID;
	REG(CLIC_CTRL(TIMER_ID)) = 0xffu << 24 | 1u << 8; /* top level, level-triggered, on */
	csrw(0x347, 0);                                   /* mintthresh */
	s0 = systimer_now();
	r0 = rdtime64();
	timer_arm(10000);
	csrs(mstatus, 1u << 3);
	while (!m_timer_hits)
		__asm__ volatile("wfi");
	csrc(mstatus, 1u << 3);
	s1 = systimer_now();
	r1 = rdtime64();
	puts_("time CSR: ");
	dec((uint32_t)(r1 - r0) * 16u / (uint32_t)(s1 - s0) * 1000u);
	puts_(" kHz across a 10 ms wfi; the M timer interrupt woke it after ");
	dec((uint32_t)(s1 - s0) / 16u);
	puts_(" us\n");

	/* PMP: everything for S; then S-mode. */
	csrw(pmpaddr0, 0xffffffffu);
	csrw(pmpcfg0, 0x1f);
	csrw(stvec, (uint32_t)s_vec);
	puts_("stvec: wrote ");
	hex((uint32_t)s_vec);
	puts_(", reads ");
	hex(csrr(stvec));
	puts_("\n");
	csrw(mcounteren, 7);
	uint32_t ms = csrr(mstatus);
	ms = (ms & ~(3u << 11)) | (1u << 11);
	csrw(mstatus, ms);
	csrw(mepc, (uint32_t)s_main);
	__asm__ volatile("mret");
}
