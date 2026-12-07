/*
 * Beatnux probe 3: do atomics work on PSRAM from hart 1?
 * Prints a letter before each step, so the last letter shows where it stopped.
 * Traps are reported by m_trap.
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define UART_FIFO   0x2038A000u
#define UART_STATUS 0x2038A01cu

static void putc_(char c)
{
	while (((REG(UART_STATUS) >> 16) & 0xff) >= 120)
		;
	REG(UART_FIFO) = (uint8_t)c;
}

static void puts_(const char *s)
{
	while (*s)
		putc_(*s++);
}

static void hex(uint32_t v)
{
	for (int i = 28; i >= 0; i -= 4)
		putc_("0123456789abcdef"[(v >> i) & 15]);
}

void m_trap(uint32_t cause, uint32_t epc, uint32_t tval, uint32_t *regs)
{
	puts_("\r\nAMO: trap cause ");
	hex(cause);
	puts_(" epc ");
	hex(epc);
	puts_(" tval ");
	hex(tval);
	puts_("\r\n");
	for (;;)
		__asm__ volatile("wfi");
}

void s_trap(uint32_t cause, uint32_t epc, uint32_t tval, uint32_t *regs) {}

static volatile uint32_t psram_word = 5;		/* in .data = PSRAM */
#define SRAM_WORD ((volatile uint32_t *)0x2f00bbccu)	/* hart1_mark[3] in beat-hart0 (unused slot) */

void main(void)
{
	uint32_t old, ok;

	puts_("\r\nAMO probe on hart 1\r\n");
	puts_("A plain store/load PSRAM: ");
	psram_word = 7;
	hex(psram_word);
	puts_("\r\nB amoswap.w internal SRAM: ");
	*SRAM_WORD = 1;
	__asm__ volatile("amoswap.w %0, %2, (%1)" : "=r"(old) : "r"(SRAM_WORD), "r"(9) : "memory");
	hex(old); putc_(' '); hex(*SRAM_WORD);
	puts_("\r\nC lr/sc internal SRAM: ");
	__asm__ volatile("1: lr.w %0, (%2)\n sc.w %1, %3, (%2)\n" : "=&r"(old), "=&r"(ok) : "r"(SRAM_WORD), "r"(11) : "memory");
	hex(old); putc_(' '); hex(ok); putc_(' '); hex(*SRAM_WORD);
	puts_("\r\nD amoswap.w PSRAM: ");
	__asm__ volatile("amoswap.w %0, %2, (%1)" : "=r"(old) : "r"(&psram_word), "r"(3) : "memory");
	hex(old); putc_(' '); hex(psram_word);
	puts_("\r\nE amoadd.w PSRAM: ");
	__asm__ volatile("amoadd.w %0, %2, (%1)" : "=r"(old) : "r"(&psram_word), "r"(1) : "memory");
	hex(old); putc_(' '); hex(psram_word);
	puts_("\r\nF lr/sc PSRAM: ");
	__asm__ volatile("lr.w %0, (%2)\n sc.w %1, %3, (%2)\n" : "=&r"(old), "=&r"(ok) : "r"(&psram_word), "r"(13) : "memory");
	hex(old); putc_(' '); hex(ok); putc_(' '); hex(psram_word);
	puts_("\r\nAMO DONE\r\n");
	for (;;)
		__asm__ volatile("wfi");
}
