// SPDX-License-Identifier: BSD-2-Clause
/*
 * Beatnux: OpenSBI platform for hart 1 of the ESP32-S31.
 *
 * Hart 0 runs ESP-IDF and owns the devices; hart 1 runs this firmware and
 * Linux.  The hart is CLIC-only: mie/mip/mideleg are hard-wired to zero, so
 * the supervisor timer interrupt is delivered by hand (sbi_trap_redirect)
 * when the systimer alarm fires, and fence.i is done with the ROM cache
 * routines because it does not reach the instruction cache.
 *
 * Register facts come from ESP-IDF's soc headers and measurements on the
 * board.
 */

#include <sbi/riscv_asm.h>
#include <sbi/riscv_encoding.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_irqchip.h>
#include <sbi/sbi_platform.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_system.h>
#include <sbi/sbi_timer.h>
#include <sbi/sbi_tlb.h>
#include <sbi/sbi_trap.h>
#include <sbi/sbi_trap_ldst.h>
#include <sbi/sbi_unpriv.h>

#include "beat_link.h"

#define REG(a)			(*(volatile u32 *)(unsigned long)(a))

/* UART0: ESP-IDF set it up (115200 8N1) before starting this hart */
#define UART0			0x2038A000u
#define UART_FIFO		(UART0 + 0x00)
#define UART_INT_RAW		(UART0 + 0x04)
#define UART_INT_CLR		(UART0 + 0x10)
#define UART_STATUS		(UART0 + 0x1c)	/* rx count [7:0], tx count [23:16] */
#define UART_CONF0		(UART0 + 0x20)
#define UART_REG_UPDATE		(UART0 + 0x98)
#define UART_RXFIFO_OVF		(1u << 4)
#define UART_RXFIFO_RST		(1u << 22)

/* Systimer unit 0 (16 MHz); alarm 1 is ours (ESP-IDF runs single-core) */
#define SYST			0x20399000u
#define SYST_CONF		(SYST + 0x00)
#define SYST_UNIT0_OP		(SYST + 0x04)
#define SYST_T1_HI		(SYST + 0x24)
#define SYST_T1_LO		(SYST + 0x28)
#define SYST_T1_CONF		(SYST + 0x38)
#define SYST_U0_HI		(SYST + 0x40)
#define SYST_U0_LO		(SYST + 0x44)
#define SYST_COMP1_LOAD		(SYST + 0x54)
#define SYST_INT_ENA		(SYST + 0x64)
#define SYST_INT_RAW		(SYST + 0x68)
#define SYST_INT_CLR		(SYST + 0x6c)
#define SYST_T1_WORK_EN		(1u << 23)
#define SYST_T1_INT		(1u << 1)

/* Interrupt matrix (core 1 side) and this hart's CLIC */
#define INTMTX_CORE1		(0x20585000u + 0x800)
#define CLIC_CTRL(id)		(0x10801000u + 4 * (id))
#define CSR_MINTTHRESH		0x347
#define SRC_SYSTIMER_T1		34
#define SRC_FROM_CPU_3		68		/* hart 0's doorbell to Linux */
#define CLIC_TIMER_ID		(16 + 2)
#define CLIC_DOORBELL_ID	(16 + 3)
#define DOORBELL_TO_HART1	0x2058601cu	/* HP_SYSTEM_CPU_INT_FROM_CPU_3 */
#define CLIC_NUM_IDS		48

/* The time CSR counts CPU cycles: 320 MHz, 20 per systimer tick */
#define TIME_FREQ		320000000u
#define TIME_PER_SYST		20u
#define SMODE_RETRY		(20u * (TIME_FREQ / 1000000u))	/* 20 us */
#define INSN_WFI		0x10500073u

/* ROM cache routines (also used by hart 0's ESP-IDF) */
typedef int (*rom_cache_all_fn)(u32 map);
#define rom_cache_writeback_all		((rom_cache_all_fn)0x2f800600u)
#define rom_cache_invalidate_all	((rom_cache_all_fn)0x2f8005f8u)
#define CACHE_MAP_ICACHE1		(1u << 1)
#define CACHE_MAP_DCACHE		(1u << 4)

/* ---- console ---- */

static void beat_putc(char ch)
{
	while (((REG(UART_STATUS) >> 16) & 0xff) >= 120)
		;
	REG(UART_FIFO) = (u8)ch;
}

static void uart_update(void)
{
	while (REG(UART_REG_UPDATE) & 1)
		;
	REG(UART_REG_UPDATE) = 1;
}

/* Linux polls the console (every 10 ms to 2 s), so a paste can overflow the
 * 128-byte RX FIFO; after that its count lags what it holds and each byte
 * received lets out an older one.  Reset the FIFO then (what ESP-IDF does). */
static void uart_rx_check(void)
{
	if (!(REG(UART_INT_RAW) & UART_RXFIFO_OVF))
		return;
	REG(UART_CONF0) |= UART_RXFIFO_RST;
	uart_update();
	REG(UART_CONF0) &= ~UART_RXFIFO_RST;
	uart_update();
	REG(UART_INT_CLR) = UART_RXFIFO_OVF;
}

static int beat_getc(void)
{
	uart_rx_check();
	if (!(REG(UART_STATUS) & 0xff))
		return -1;
	return REG(UART_FIFO) & 0xff;
}

static struct sbi_console_device beat_console = {
	.name = "beat-uart0",
	.console_putc = beat_putc,
	.console_getc = beat_getc,
};

/*
 * Debug counters for interrupt delivery (make ... BEAT_SBI_DEBUG=1): words at
 * pool + 0xf000, printed by hart 0's BEAT_DEBUG_VIRTIO build when the disks
 * go quiet.  The order is that print's.
 */
enum { D_DOORBELL, D_OK, D_NOCTX, D_PREV_M, D_SIE0, D_REDIR_FAIL, D_RETRY, D_TIMER_IRQ,
       D_LAST_MEPC, D_LAST_MSTATUS, D_ALARMS, D_A7, D_A6, D_RA, D_A0, D_OK_EXT, D_SMODE_RAISE };
#ifdef BEAT_SBI_DEBUG
#define DBG ((volatile u32 *)(0x50e00000u + 0xf000))
#define DBG_INC(i)	(DBG[i]++)
#define DBG_SET(i, v)	(DBG[i] = (v))
#else
#define DBG_INC(i)	do { } while (0)
#define DBG_SET(i, v)	do { } while (0)
#endif

/* ---- timer: time CSR for the clock, systimer alarm 1 for events ---- */

static u64 systimer_now(void)
{
	REG(SYST_UNIT0_OP) = 1u << 30;			/* update */
	while (!(REG(SYST_UNIT0_OP) & (1u << 29)))	/* value valid */
		;
	return (u64)REG(SYST_U0_HI) << 32 | REG(SYST_U0_LO);
}

/*
 * Alarm 1: unit 0, one shot, its interrupt enabled once (systimer_alarm_on):
 * SYST_INT_ENA holds hart 0's alarms too, and one hart writing back a stale
 * copy would undo the other's bit.  SYST_CONF is shared the same way, but
 * the comparator takes a new target only while the alarm is switched off
 * and on again (as ESP-IDF does it), so that read-modify-write stays, kept
 * to a few cycles.
 */
static void systimer_alarm_on(void)
{
	REG(SYST_T1_CONF) = 0;
	REG(SYST_INT_ENA) |= SYST_T1_INT;
}

static void systimer_alarm(u64 t)
{
	/*
	 * Clear first: a target already due fires as soon as it is loaded (the
	 * S31's comparator is "counter >= target"); a clear after the load
	 * wiped such an alarm out, and nothing fired until the next one
	 * (measured: alarms up to 56 ms late, the doorbell held as long).
	 */
	REG(SYST_INT_CLR) = SYST_T1_INT;
	REG(SYST_CONF) &= ~SYST_T1_WORK_EN;
	REG(SYST_T1_HI) = (u32)(t >> 32);
	REG(SYST_T1_LO) = (u32)t;
	REG(SYST_COMP1_LOAD) = 1;
	REG(SYST_CONF) |= SYST_T1_WORK_EN;
}

static void beat_timer_event_start(u64 next_event)
{
	u64 now = sbi_timer_value();
	u32 delta, ticks;
	u64 t;

	if (next_event <= now)
		delta = 0;
	else if (next_event - now > 0xffffffffULL)
		delta = 0xffffffffu;	/* early wake-up; the event list re-arms */
	else
		delta = (u32)(next_event - now);

	DBG_INC(D_ALARMS);
	ticks = delta / TIME_PER_SYST + 1;	/* never early */
	t = systimer_now() + ticks;
	systimer_alarm(t);
}

/* no events: park the alarm ~19 hours out */
static void beat_timer_event_stop(void)
{
	systimer_alarm(systimer_now() + (1ULL << 40));
}

static struct sbi_timer_device beat_timer = {
	.name = "beat-systimer",
	.timer_freq = TIME_FREQ,
	.timer_event_start = beat_timer_event_start,
	.timer_event_stop = beat_timer_event_stop,
};

/*
 * Supervisor interrupts are delivered by hand (sbi_trap_redirect) from the
 * M-mode interrupt trap, so the trap context holds the interrupted S/U
 * state.  s_pending holds the ones waiting: BIT(IRQ_S_TIMER), BIT(IRQ_S_EXT).
 * One goes per trap; the rest, or all while S has interrupts off, are tried
 * again shortly (retry_ev).
 */
static ulong s_pending;
static struct sbi_timer_event retry_ev;


/* Deliver one pending interrupt if S can take it now; true when none is left */
static bool beat_deliver(void)
{
	struct sbi_trap_context *tcntx =
		sbi_trap_get_context(sbi_scratch_thishart_ptr());
	struct sbi_trap_info trap = { 0 };
	struct sbi_trap_regs *regs;
	ulong prev, irq;

	if (!s_pending)
		return true;
	if (!tcntx) {
		DBG_INC(D_NOCTX);
		return false;
	}
	regs = &tcntx->regs;
	prev = (regs->mstatus & MSTATUS_MPP) >> MSTATUS_MPP_SHIFT;
	DBG_SET(D_LAST_MEPC, regs->mepc);
	DBG_SET(D_LAST_MSTATUS, regs->mstatus);
	DBG_SET(D_A7, regs->a7);
	DBG_SET(D_A6, regs->a6);
	DBG_SET(D_RA, regs->ra);
	DBG_SET(D_A0, regs->a0);
	if (prev == PRV_M) {
		DBG_INC(D_PREV_M);
		return false;
	}
	if (prev == PRV_S && !(regs->mstatus & MSTATUS_SIE)) {
		DBG_INC(D_SIE0);
		return false;
	}

	/*
	 * Linux idles with "SIE on; wfi; SIE off".  If the interrupt lands on
	 * the wfi before it ran, step over it so the handler's work is seen
	 * instead of sleeping on until the next interrupt.
	 */
	if (prev == PRV_S) {
		struct sbi_trap_info uptrap = { 0 };
		ulong insn = sbi_get_insn(regs->mepc, &uptrap);

		if (!uptrap.cause && insn == INSN_WFI)
			regs->mepc += 4;
	}

	/* The doorbell first: it is rare and short; the timer, due every
	 * tick, would otherwise win every window S opens and starve it. */
	irq = (s_pending & BIT(IRQ_S_EXT)) ? IRQ_S_EXT : IRQ_S_TIMER;
	trap.cause = MCAUSE_IRQ_MASK | irq;
	if (sbi_trap_redirect(regs, &trap)) {
		DBG_INC(D_REDIR_FAIL);
		return false;
	}
	DBG_INC(D_OK);
	if (irq == IRQ_S_EXT)
		DBG_INC(D_OK_EXT);
	s_pending &= ~BIT(irq);
	return !s_pending;
}

static void beat_retry(struct sbi_timer_event *ev, struct sbi_timer_event_restart *restart)
{
	DBG_INC(D_RETRY);
	if (!beat_deliver()) {
		restart->required = true;
		restart->next_event = sbi_timer_value() + SMODE_RETRY;
	}
}

/* sbi_timer_process(): the S timer is due */
u64 sbi_timer_smode_raise(void)
{
	/*
	 * Retry only while the timer itself waits.  If the doorbell is what is
	 * left, retry_ev already carries it; re-raising the timer here would
	 * keep a timer pending forever and starve the doorbell (the timer goes
	 * first in beat_deliver).
	 */
	DBG_INC(D_SMODE_RAISE);
	s_pending |= BIT(IRQ_S_TIMER);
	beat_deliver();
	return (s_pending & BIT(IRQ_S_TIMER)) ? SMODE_RETRY : 0;
}

/* Linux set a new S timer: a stale one must not be delivered */
void sbi_timer_smode_lower(void)
{
	s_pending &= ~BIT(IRQ_S_TIMER);
}

/* hart 0 rang: a supervisor external interrupt (Linux's beat-link) */
static void beat_doorbell(void)
{
	REG(DOORBELL_TO_HART1) = 0;
	DBG_INC(D_DOORBELL);
	s_pending |= BIT(IRQ_S_EXT);
	if (!beat_deliver())
		sbi_timer_event_start(&retry_ev, sbi_timer_value() + SMODE_RETRY);
}

/* ---- instruction fence ---- */

void sbi_hart_fence_i(void)
{
	rom_cache_writeback_all(CACHE_MAP_DCACHE);
	rom_cache_invalidate_all(CACHE_MAP_ICACHE1);
}

/* ---- CLIC ---- */

static int beat_clic_process(struct sbi_irqchip_device *chip)
{
	u32 id = csr_read(CSR_MCAUSE) & 0xfff;

	if (id == CLIC_TIMER_ID) {
		REG(SYST_INT_CLR) = SYST_T1_INT;
		sbi_timer_process();
		return 0;
	}
	if (id == CLIC_DOORBELL_ID) {
		beat_doorbell();
		return 0;
	}
	return sbi_irqchip_process_hwirq(chip, id);
}

static int beat_clic_warm_init(struct sbi_irqchip_device *chip)
{
	REG(INTMTX_CORE1 + 4 * SRC_SYSTIMER_T1) = CLIC_TIMER_ID;
	REG(CLIC_CTRL(CLIC_TIMER_ID)) = 0xffu << 24 | 1u << 8;	/* top level, on */
	REG(INTMTX_CORE1 + 4 * SRC_FROM_CPU_3) = CLIC_DOORBELL_ID;
	REG(CLIC_CTRL(CLIC_DOORBELL_ID)) = 0xffu << 24 | 1u << 8;
	csr_write(CSR_MINTTHRESH, 0);
	return 0;
}

static struct sbi_irqchip_device beat_clic = {
	.id = 0,
	.caps = SBI_IRQCHIP_CAPS_WIRED,
	.num_hwirq = CLIC_NUM_IDS,
	.warm_init = beat_clic_warm_init,
	.process_hwirqs = beat_clic_process,
};

/* ---- virtio-mmio registers, kept in the shared pool for hart 0 ---- */

#define SHARED_POOL		0x50e00000u	/* hart0/main/beat_layout.h */
#define VIRTIO_MAGIC		0x74726976u	/* "virt" */
#define VIRTIO_VENDOR		0x54414542u	/* "BEAT" */
#define LINK			((struct beat_link *)(unsigned long)SHARED_POOL)

static void beat_ring_hart0(struct beat_vdev *d, u32 bits)
{
	__atomic_fetch_or(&d->notify, bits, __ATOMIC_SEQ_CST);
	__atomic_fetch_or(&LINK->to_hart0, BEAT_EV_VIRTIO, __ATOMIC_SEQ_CST);
	REG(BEAT_DOORBELL_TO_HART0) = 1;
}

/*
 * The trap gives Linux's virtual address (stval); the windows are physical.
 * Walk Linux's Sv32 tables (physical memory: M mode runs untranslated).
 */
static ulong beat_va_to_pa(ulong va)
{
	ulong satp = csr_read(CSR_SATP);
	u32 *table, pte;

	if (!(satp >> 31))				/* Bare */
		return va;
	table = (u32 *)((satp & 0x3fffff) << 12);
	pte = table[va >> 22];
	if (!(pte & 1))
		return -1UL;
	if (pte & 0xa)					/* leaf (R or X): 4 MiB page */
		return ((pte >> 20) << 22) | (va & 0x3fffff);
	table = (u32 *)((pte >> 10) << 12);
	pte = table[(va >> 12) & 0x3ff];
	if (!(pte & 1) || !(pte & 0xa))
		return -1UL;
	return ((pte >> 10) << 12) | (va & 0xfff);
}

static struct beat_vdev *beat_vdev_at(ulong va, u32 *off)
{
	ulong addr = beat_va_to_pa(va);
	ulong rel = addr - BEAT_VIRTIO_BASE;

	if (addr < BEAT_VIRTIO_BASE || rel >= BEAT_VIRTIO_MAX * BEAT_VIRTIO_STRIDE)
		return NULL;
	*off = rel % BEAT_VIRTIO_STRIDE;
	return &LINK->vdev[rel / BEAT_VIRTIO_STRIDE];
}

static u32 beat_virtio_read(struct beat_vdev *d, u32 off, int len)
{
	struct beat_vq *q = &d->vq[d->sel_queue < BEAT_VQ_MAX ? d->sel_queue : 0];
	bool qok = d->sel_queue < BEAT_VQ_MAX;
	u32 v = 0;

	if (off >= 0x100) {				/* device config space */
		off -= 0x100;
		if (off + len > BEAT_VCONFIG)
			return 0;
		for (int i = 0; i < len; i++)
			v |= (u32)d->config[off + i] << (8 * i);
		return v;
	}
	switch (off) {
	case 0x000: return VIRTIO_MAGIC;
	case 0x004: return 2;				/* version: modern */
	case 0x008: return d->device_id;
	case 0x00c: return VIRTIO_VENDOR;
	case 0x010: return d->sel_features < 2 ? d->features[d->sel_features] : 0;
	case 0x034: return qok ? q->num_max : 0;
	case 0x044: return qok ? q->ready : 0;
	case 0x060: return __atomic_load_n(&d->isr, __ATOMIC_ACQUIRE);
	case 0x070: return d->status;
	case 0x0fc: return d->config_generation;
	default: return 0;
	}
}

static void beat_virtio_write(struct beat_vdev *d, u32 off, u32 v)
{
	struct beat_vq *q = &d->vq[d->sel_queue < BEAT_VQ_MAX ? d->sel_queue : 0];
	bool qok = d->sel_queue < BEAT_VQ_MAX;

	switch (off) {
	case 0x014: d->sel_features = v; break;
	case 0x020: if (d->sel_driver_features < 2) d->driver_features[d->sel_driver_features] = v; break;
	case 0x024: d->sel_driver_features = v; break;
	case 0x030: d->sel_queue = v; break;
	case 0x038: if (qok) q->num = v; break;
	case 0x044: if (qok) q->ready = v; break;
	case 0x050: if (v < BEAT_VQ_MAX) beat_ring_hart0(d, 1u << v); break;
	case 0x064: __atomic_fetch_and(&d->isr, ~v, __ATOMIC_SEQ_CST); break;
	case 0x070:
		if (!v) {				/* reset */
			for (int i = 0; i < BEAT_VQ_MAX; i++) {
				d->vq[i].ready = 0;
				d->vq[i].num = 0;
			}
			d->driver_features[0] = d->driver_features[1] = 0;
			d->isr = 0;
		}
		d->status = v;
		beat_ring_hart0(d, BEAT_NOTIFY_STATUS);
		break;
	case 0x080: if (qok) q->desc[0] = v; break;
	case 0x084: if (qok) q->desc[1] = v; break;
	case 0x090: if (qok) q->avail[0] = v; break;
	case 0x094: if (qok) q->avail[1] = v; break;
	case 0x0a0: if (qok) q->used[0] = v; break;
	case 0x0a4: if (qok) q->used[1] = v; break;
	default: break;				/* config writes: not supported */
	}
}

static int beat_emulate_load(ulong insn, int rlen, ulong addr, union sbi_ldst_data *out,
			     struct sbi_trap_context *tcntx)
{
	struct beat_vdev *d;
	u32 off;

	d = beat_vdev_at(addr, &off);
	if (!d || rlen > 4)
		return SBI_EINVAL;
	out->data_ulong = beat_virtio_read(d, off, rlen);
	return rlen;
}

static int beat_emulate_store(ulong insn, int wlen, ulong addr, union sbi_ldst_data in,
			      struct sbi_trap_context *tcntx)
{
	struct beat_vdev *d;
	u32 off;

	d = beat_vdev_at(addr, &off);
	if (!d || wlen != 4)
		return SBI_EINVAL;
	beat_virtio_write(d, off, in.data_u32);
	return wlen;
}

/* ---- reboot and poweroff: hart 0 does them (beat_link.h, power) ---- */

static int beat_reset_check(u32 type, u32 reason)
{
	return type == SBI_SRST_RESET_TYPE_SHUTDOWN || type == SBI_SRST_RESET_TYPE_COLD_REBOOT ||
	       type == SBI_SRST_RESET_TYPE_WARM_REBOOT;
}

static void beat_reset(u32 type, u32 reason)
{
	LINK->power = type == SBI_SRST_RESET_TYPE_SHUTDOWN ? BEAT_POWER_OFF : BEAT_POWER_RESET;
	__atomic_fetch_or(&LINK->to_hart0, BEAT_EV_POWER, __ATOMIC_SEQ_CST);
	REG(BEAT_DOORBELL_TO_HART0) = 1;
	/* returns: OpenSBI parks this hart until hart 0 resets the chip */
}

static struct sbi_system_reset_device beat_reset_dev = {
	.name = "beat-hart0",
	.system_reset_check = beat_reset_check,
	.system_reset = beat_reset,
};

/* ---- platform ---- */

static int beat_early_init(bool cold_boot)
{
	if (!cold_boot)
		return 0;
	sbi_console_set_device(&beat_console);
	sbi_system_reset_add_device(&beat_reset_dev);
	/* the virtio windows: M only, so S-mode accesses trap to beat_emulate_*() */
	return sbi_domain_root_add_memrange(BEAT_VIRTIO_BASE, 0x1000, 0x1000,
					    SBI_DOMAIN_MEMREGION_MMIO |
					    SBI_DOMAIN_MEMREGION_M_READABLE |
					    SBI_DOMAIN_MEMREGION_M_WRITABLE);
}

static int beat_irqchip_init(void)
{
	sbi_hartmask_set_hartindex(0, &beat_clic.target_harts);
	return sbi_irqchip_add_device(&beat_clic);
}

static int beat_timer_init(void)
{
	SBI_INIT_TIMER_EVENT(&retry_ev, beat_retry, NULL, NULL);
	systimer_alarm_on();
	systimer_alarm(systimer_now() + (1ULL << 40));
	sbi_timer_set_device(&beat_timer);
	return 0;
}

static const u32 beat_hart_ids[1] = { 1 };

const struct sbi_platform_operations platform_ops = {
	.early_init	= beat_early_init,
	.irqchip_init	= beat_irqchip_init,
	.timer_init	= beat_timer_init,
	.emulate_load	= beat_emulate_load,
	.emulate_store	= beat_emulate_store,
};

const struct sbi_platform platform = {
	.opensbi_version	= OPENSBI_VERSION,
	.platform_version	= SBI_PLATFORM_VERSION(0x0, 0x01),
	.name			= "Beatnux ESP32-S31",
	.features		= SBI_PLATFORM_DEFAULT_FEATURES,
	.hart_count		= 1,
	.hart_index2id		= beat_hart_ids,
	.hart_stack_size	= SBI_PLATFORM_DEFAULT_HART_STACK_SIZE,
	.heap_size		= SBI_PLATFORM_DEFAULT_HEAP_SIZE(1),
	.platform_ops_addr	= (unsigned long)&platform_ops,
};
