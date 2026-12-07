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

/*
 * Probe 4: can the CLIC deliver an interrupt straight to S-mode
 * (clicintattr.mode = S), and does a pending one fire when S sets SIE?
 */
static volatile uint32_t last_scause, csr_missing, s_hits18, m_hits18;

void m_trap(uint32_t cause, uint32_t epc, uint32_t tval, uint32_t *regs)
{
	uint32_t code = cause & 0xfff;

	if (cause & 0x80000000u) {
		if (code == TIMER_ID) {
			REG(SYST_INT_CLR) = 1u << 1;
			m_hits18++;
			return;
		}
		puts_("M: unexpected interrupt ");
		hex(cause);
		puts_("\n");
		REG(CLIC_CTRL(code)) &= ~(1u << 8);
		return;
	}
	if (code == 2) { /* illegal instruction: a CSR probe */
		csr_missing = 1;
		csrw(mepc, epc + 4);
		return;
	}
	if (code == 9) {
		uint32_t fn = regs[11];
		if (fn == 3)
			timer_arm(regs[4]);
		else if (fn == 4)
			regs[4] = (uint32_t)systimer_now();
		csrw(mepc, epc + 4);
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
	last_scause = cause;
	if ((cause & 0x80000fffu) == (0x80000000u | TIMER_ID)) {
		REG(SYST_INT_CLR) = 1u << 1; /* S clears the source itself */
		s_hits18++;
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

static void spin_us(uint32_t us)
{
	uint32_t t0 = ECALL(4, 0);
	while (ECALL(4, 0) - t0 < us * 16)
		;
}

static void s_main(void)
{
	puts_("S-mode up\n");

	csrs(sstatus, 2u);
	ECALL(3, 500);
	spin_us(2000);
	puts_("S: SIE on, alarm 500 us: S got ");
	dec(s_hits18);
	puts_(", M got ");
	dec(m_hits18);
	puts_(", scause ");
	hex(last_scause);
	puts_("\n");

	/* Pending while SIE is off, through wfi; then turn SIE on. */
	uint32_t s0 = s_hits18, m0 = m_hits18;
	csrc(sstatus, 2u);
	ECALL(3, 300);
	__asm__ volatile("wfi");
	uint32_t s_after_wfi = s_hits18 - s0, m_after_wfi = m_hits18 - m0;
	csrs(sstatus, 2u);
	__asm__ volatile("nop");
	uint32_t s_after_sie = s_hits18 - s0;
	puts_("S: SIE off + wfi: woke; S got ");
	dec(s_after_wfi);
	puts_(" (M ");
	dec(m_after_wfi);
	puts_("), right after SIE on: S got ");
	dec(s_after_sie);
	puts_("\n");

	puts_("PROBE DONE\n");
	for (;;)
		__asm__ volatile("wfi");
}

#define TRY_READ(name, num) do { csr_missing = 0; uint32_t _v = csrr(num); \
	puts_(name); puts_(csr_missing ? " missing" : " = "); if (!csr_missing) hex(_v); puts_("\n"); } while (0)

extern char _bss_start[], _bss_end[];

void main(void)
{
	for (char *p = _bss_start; p < _bss_end; p++)
		*p = 0;
	puts_("\n=== hart1-probe 4 ===\n");

	TRY_READ("mintstatus 0xfb1", 0xfb1);
	TRY_READ("mintthresh 0x347", 0x347);
	TRY_READ("mtvt 0x307", 0x307);
	TRY_READ("sintstatus 0xdb1", 0xdb1);
	TRY_READ("sintthresh 0x147", 0x147);
	TRY_READ("stvt 0x107", 0x107);
	TRY_READ("sie 0x104", 0x104);
	TRY_READ("mideleg 0x303", 0x303);

	REG(INTMTX_CORE1 + 4 * SRC_SYSTIMER_T1) = TIMER_ID;
	static const uint32_t attrs[] = {0x00, 0xc0, 0x40, 0x80, 0x42};
	for (unsigned i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
		REG(CLIC_CTRL(TIMER_ID)) = 0xffu << 24 | attrs[i] << 16;
		puts_("CLIC_CTRL attr ");
		hex(attrs[i]);
		puts_(" reads ");
		hex(REG(CLIC_CTRL(TIMER_ID)));
		puts_("\n");
	}
	/* Supervisor mode, level, enabled */
	REG(CLIC_CTRL(TIMER_ID)) = 0xffu << 24 | 0x40u << 16 | 1u << 8;
	csrw(0x347, 0);
	csr_missing = 0;
	csrw(0x147, 0); /* sintthresh, if present */
	puts_("CLIC_CTRL now ");
	hex(REG(CLIC_CTRL(TIMER_ID)));
	puts_("\n");

	csrw(pmpaddr0, 0xffffffffu);
	csrw(pmpcfg0, 0x1f);
	csrw(stvec, (uint32_t)s_vec);
	csrw(mcounteren, 7);
	uint32_t ms = csrr(mstatus);
	ms = (ms & ~(3u << 11)) | (1u << 11);
	csrw(mstatus, ms);
	csrw(mepc, (uint32_t)s_main);
	__asm__ volatile("mret");
}
