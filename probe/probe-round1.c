/* hart1-probe: what hart 1 of the ESP32-S31 can do for Linux.
 *
 * Prints, on UART0: the ISA and IDs, which CSRs exist, what M-mode can
 * delegate, how a CLIC interrupt arrives, then in S-mode: UART and PSRAM
 * access, injected timer and software interrupts, the Sv32 MMU, fence.i. */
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
#define TIMER_ID        (16 + 2) /* CLIC id: external line 2 */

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
static void kv(const char *k, uint32_t v)
{
	puts_(k);
	puts_(" = ");
	hex(v);
	puts_("\n");
}

#define csrr(n) ({ uint32_t _v; __asm__ volatile("csrr %0, " #n : "=r"(_v)); _v; })
#define csrw(n, v) __asm__ volatile("csrw " #n ", %0" ::"r"(v))
#define csrs(n, v) __asm__ volatile("csrs " #n ", %0" ::"r"(v))
#define csrc(n, v) __asm__ volatile("csrc " #n ", %0" ::"r"(v))

static volatile int probing, illegal, faults;
static volatile int m_timer_hits, s_timer_hits, s_soft_hits;
static volatile int inject_stip;
static volatile uint32_t last_mcause;

#define TRY_R(name, n)                                     \
	do {                                               \
		uint32_t _v = 0;                           \
		illegal = 0;                               \
		probing = 1;                               \
		__asm__ volatile("csrr %0, " #n : "=r"(_v)); \
		probing = 0;                               \
		puts_("  " name ": ");                     \
		if (illegal)                               \
			puts_("traps\n");                  \
		else {                                     \
			hex(_v);                           \
			puts_("\n");                       \
		}                                          \
	} while (0)

static uint64_t systimer_now(void)
{
	REG(SYST_UNIT0_OP) = 1u << 30;
	while (!(REG(SYST_UNIT0_OP) & (1u << 29)))
		;
	return (uint64_t)REG(SYST_U0_HI) << 32 | REG(SYST_U0_LO);
}

static void timer_arm(uint32_t us)
{
	uint64_t t = systimer_now() + (uint64_t)us * 16;
	REG(SYST_T1_CONF) = 0; /* unit 0, one shot */
	REG(SYST_T1_HI) = (uint32_t)(t >> 32);
	REG(SYST_T1_LO) = (uint32_t)t;
	REG(SYST_CONF) |= 1u << 23; /* target 1 works (before the load, or the load is lost) */
	REG(SYST_COMP1_LOAD) = 1;
	REG(SYST_INT_CLR) = 1u << 1;
	REG(SYST_INT_ENA) |= 1u << 1;
}

static void halt(void)
{
	puts_("PROBE HALT\n");
	for (;;)
		__asm__ volatile("wfi");
}

/* M-mode traps (CLIC mode: mcause also holds mpil, mpie, mpp). */
void m_trap(uint32_t cause, uint32_t epc, uint32_t tval, uint32_t *regs)
{
	uint32_t code = cause & 0xfff;

	last_mcause = cause;
	if (cause & 0x80000000u) {
		if (code == TIMER_ID) {
			REG(SYST_INT_CLR) = 1u << 1;
			m_timer_hits++;
			if (inject_stip)
				csrs(mip, 1u << 5);
			return;
		}
		puts_("M: unexpected interrupt ");
		hex(cause);
		puts_("\n");
		REG(CLIC_CTRL(code)) &= ~(1u << 8);
		return;
	}
	uint16_t insn = *(volatile uint16_t *)epc;
	uint32_t len = (insn & 3) == 3 ? 4 : 2;
	if (code == 2 && probing) { /* illegal instruction while probing a CSR */
		illegal = 1;
		csrw(mepc, epc + len);
		return;
	}
	if (code == 9) { /* ecall from S: a7 = function, a0 = argument */
		uint32_t fn = regs[11], arg = regs[4];
		if (fn == 1)
			csrs(mip, 1u << 5);
		else if (fn == 2)
			csrc(mip, 1u << 5);
		else if (fn == 3) {
			inject_stip = 1;
			timer_arm(arg);
		} else if (fn == 4)
			regs[4] = (uint32_t)systimer_now();
		csrw(mepc, epc + 4);
		return;
	}
	if ((code == 4 || code == 6) && probing) { /* misaligned: report and skip */
		faults = code;
		csrw(mepc, epc + len);
		return;
	}
	if (code == 2 && ((uint32_t)insn & 0x7f) == 0x73) { /* a CSR read from S that traps (time?) */
		illegal = 1;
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
	if (cause == (0x80000000u | 5)) {
		ECALL(2, 0); /* M clears STIP */
		s_timer_hits++;
		return;
	}
	if (cause == (0x80000000u | 1)) {
		csrc(sip, 1u << 1);
		s_soft_hits++;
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

extern char s_vec[], m_vec[], pt[];

static int wait_for(volatile int *v, int want)
{
	for (int i = 0; i < 20000000; i++)
		if (*v >= want)
			return 1;
	return 0;
}

static void s_main(void)
{
	puts_("S-mode: UART works from S\n");
	kv("S: PSRAM word at 0x50100000", *(volatile uint32_t *)0x50100000);

	/* An injected supervisor timer interrupt, by hand. */
	csrs(sie, (1u << 5) | (1u << 1) | (1u << 9));
	csrs(sstatus, 1u << 1);
	ECALL(1, 0);
	puts_(wait_for(&s_timer_hits, 1) ? "S: injected STIP arrives: yes\n" : "S: injected STIP arrives: NO\n");

	/* The real path: systimer -> CLIC (M) -> STIP -> S. */
	uint32_t t0 = ECALL(4, 0);
	ECALL(3, 1000);
	int ok = wait_for(&s_timer_hits, 2);
	uint32_t t1 = ECALL(4, 0);
	puts_(ok ? "S: timer via M arrives: yes, after " : "S: timer via M arrives: NO, ");
	dec((t1 - t0) / 16);
	puts_(" us\n");

	/* Supervisor software interrupt, set by S itself. */
	csrs(sip, 1u << 1);
	puts_(wait_for(&s_soft_hits, 1) ? "S: SSIP arrives: yes\n" : "S: SSIP arrives: NO\n");

	/* rdtime from S. */
	illegal = 0;
	uint32_t tm = csrr(time);
	puts_(illegal ? "S: rdtime traps to M\n" : "S: rdtime works: ");
	if (!illegal) {
		hex(tm);
		puts_("\n");
	}

	/* Sv32: identity megapages for PSRAM (0x50000000) and the peripherals (0x20000000). */
	uint32_t *root = (uint32_t *)pt;
	for (int i = 0; i < 1024; i++)
		root[i] = 0;
	for (uint32_t va = 0x50000000u; va < 0x51000000u; va += 0x400000u)
		root[va >> 22] = (va >> 12) << 10 | 0xcf; /* D A G X W R V */
	root[0x20000000u >> 22] = (0x20000000u >> 12) << 10 | 0xc7; /* D A W R V */
	root[0x20400000u >> 22] = (0x20400000u >> 12) << 10 | 0xc7;
	csrw(satp, 0x80000000u | ((uint32_t)root >> 12));
	__asm__ volatile("sfence.vma" ::: "memory");
	puts_("S: Sv32 MMU on, still printing\n");
	kv("S: PSRAM through the MMU", *(volatile uint32_t *)0x50100000);

	/* fence.i: write code into PSRAM (data cache), then run it (instruction cache). */
	static uint32_t code[2] __attribute__((aligned(64)));
	uint32_t (*fn)(void) = (uint32_t(*)(void))code;
	code[0] = 0x02a00513; /* li a0, 42 */
	code[1] = 0x00008067; /* ret */
	__asm__ volatile("fence.i" ::: "memory");
	uint32_t r1 = fn();
	code[0] = 0x02b00513; /* li a0, 43 */
	__asm__ volatile("fence.i" ::: "memory");
	uint32_t r2 = fn();
	puts_("S: fence.i: ran ");
	dec(r1);
	puts_(" then ");
	dec(r2);
	puts_(r1 == 42 && r2 == 43 ? " (coherent)\n" : " (STALE: needs cache maintenance)\n");

	/* Misaligned load. */
	static uint8_t buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	faults = 0;
	probing = 1;
	uint32_t mis = *(volatile uint32_t *)(buf + 1);
	probing = 0;
	puts_(faults ? "S: misaligned load traps to M\n" : "S: misaligned load works: ");
	if (!faults) {
		hex(mis);
		puts_("\n");
	}

	puts_("PROBE DONE\n");
	for (;;)
		;
}

void main(void)
{
	puts_("\n=== hart1-probe ===\n");
	uint32_t misa = csrr(misa);
	kv("misa", misa);
	puts_("  extensions: ");
	for (int i = 0; i < 26; i++)
		if (misa & (1u << i))
			putc_('A' + i);
	puts_("\n");
	kv("mhartid", csrr(mhartid));
	kv("mvendorid", csrr(mvendorid));
	kv("marchid", csrr(marchid));
	kv("mimpid", csrr(mimpid));
	kv("mstatus", csrr(mstatus));

	puts_("CSRs:\n");
	TRY_R("time", 0xc01);
	TRY_R("cycle", 0xc00);
	TRY_R("mcycle", 0xb00);
	TRY_R("satp", 0x180);
	TRY_R("stimecmp", 0x14d);
	TRY_R("menvcfg", 0x30a);
	TRY_R("mcounteren", 0x306);
	TRY_R("scounteren", 0x106);
	TRY_R("mtvt", 0x307);
	TRY_R("mintstatus", 0xfb1);
	TRY_R("mintthresh", 0x347);
	TRY_R("pmpcfg0", 0x3a0);
	TRY_R("mseccfg", 0x747);
	TRY_R("mtopi (AIA)", 0xfb0);

	csrw(mideleg, 0xffffffffu);
	kv("mideleg writable", csrr(mideleg));
	csrw(mideleg, 0);
	csrw(medeleg, 0xffffffffu);
	kv("medeleg writable", csrr(medeleg));
	csrw(medeleg, 0);
	csrw(mie, 0xffffffffu);
	kv("mie writable", csrr(mie));
	csrw(mie, 0);
	csrs(mip, (1u << 1) | (1u << 5) | (1u << 9));
	kv("mip after setting SSIP|STIP|SEIP", csrr(mip));
	csrc(mip, (1u << 1) | (1u << 5) | (1u << 9));

	/* PMP: count the entries, then one entry for everything so S-mode can run. */
	int npmp = 0;
	for (int i = 0; i < 16; i++) {
		uint32_t v;
		switch (i) {
#define P(n) case n: csrw(pmpaddr##n, 0xffffffffu); v = csrr(pmpaddr##n); csrw(pmpaddr##n, 0); break;
		P(0) P(1) P(2) P(3) P(4) P(5) P(6) P(7) P(8) P(9) P(10) P(11) P(12) P(13) P(14) P(15)
		}
		if (v)
			npmp++;
		if (i < 2)
			kv(i ? "  pmpaddr1 all-ones reads" : "  pmpaddr0 all-ones reads", v);
	}
	puts_("PMP entries: ");
	dec(npmp);
	puts_("\n");
	csrw(pmpaddr0, 0xffffffffu);
	csrw(pmpcfg0, 0x1f); /* NAPOT, R W X */
	kv("  pmpcfg0 now", csrr(pmpcfg0));
	kv("  pmpaddr0 now", csrr(pmpaddr0));

	/* A CLIC interrupt in M-mode: systimer alarm 1 -> core 1 line 2. */
	REG(INTMTX_CORE1 + 4 * SRC_SYSTIMER_T1) = TIMER_ID;
	REG(CLIC_CTRL(TIMER_ID)) = 0xffu << 24 | 1u << 8; /* top level, level-triggered, on */
	csrw(0x347, 0);                                   /* mintthresh */
	csrs(mstatus, 1u << 3);
	uint64_t a = systimer_now();
	timer_arm(1000);
	int got = wait_for(&m_timer_hits, 1);
	uint64_t b = systimer_now();
	puts_(got ? "M: CLIC timer interrupt: yes, mcause=" : "M: CLIC timer interrupt: NO, mcause=");
	hex(last_mcause);
	puts_(", waited ");
	dec((uint32_t)((b - a) / 16));
	puts_(" us\n");
	csrc(mstatus, 1u << 3);

	/* CLINT mode (mtvec mode 0): do the standard mie/mip/mideleg come alive? */
	csrw(mtvec, (uint32_t)m_vec);
	kv("CLINT mode: mtvec", csrr(mtvec));
	csrw(mideleg, 0xffffffffu);
	kv("CLINT mode: mideleg writable", csrr(mideleg));
	csrw(mideleg, 0);
	csrw(mie, 0xffffffffu);
	kv("CLINT mode: mie writable", csrr(mie));
	csrw(mie, 0);
	csrs(mip, (1u << 1) | (1u << 5) | (1u << 9));
	kv("CLINT mode: mip after SSIP|STIP|SEIP", csrr(mip));
	csrc(mip, (1u << 1) | (1u << 5) | (1u << 9));
	csrw(mie, 0xffffffffu);
	csrs(mstatus, 1u << 3);
	m_timer_hits = 0;
	last_mcause = 0;
	timer_arm(1000);
	got = wait_for(&m_timer_hits, 1);
	puts_(got ? "CLINT mode: timer interrupt: yes, mcause=" : "CLINT mode: timer interrupt: NO, mcause=");
	hex(last_mcause);
	puts_("\n");
	kv("CLINT mode: mip now", csrr(mip));
	csrc(mstatus, 1u << 3);
	csrw(mie, 0);
	/* Back to CLIC mode for the S-mode tests. */
	csrw(mtvec, (uint32_t)m_vec | 3);

	/* Into S-mode. */
	csrw(stvec, (uint32_t)s_vec);
	csrw(mideleg, (1u << 1) | (1u << 5) | (1u << 9));
	csrw(mcounteren, 7);
	uint32_t ms = csrr(mstatus);
	ms = (ms & ~(3u << 11)) | (1u << 11); /* MPP = S */
	csrw(mstatus, ms);
	csrw(mepc, (uint32_t)s_main);
	puts_("entering S-mode\n");
	__asm__ volatile("mret");
}
