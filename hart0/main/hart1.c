/* Hart 1: ESP-IDF's single-core mode keeps it in reset with its clocks off.
 * Give it the instruction bus of the cache (the data cache is shared by both
 * harts), point the ROM at our entry, and let it run. */
#include "hart1.h"
#include "beat_layout.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "hal/cache_hal.h"
#include "hal/cache_ll.h"
#include "hal/cpu_utility_ll.h"
#include "riscv/csr.h"
#include "esp32s31/rom/cache.h"
#include "esp32s31/rom/ets_sys.h"
#include "heap_memory_layout.h"
#include "soc/soc.h"
#include "soc/hp_system_reg.h"

/* Hart 1 comes out of reset in the ROM, which runs on its ROM stack before it
 * jumps to hart1_stub.  ESP-IDF gives the ROM's area of internal RAM to the
 * heap once its own start-up is over (heap/port/esp32s31/memory_layout.c), so
 * hart 1's first steps would write over whatever the heap put there (it was
 * FatFs's volume: the SD card failed with EIO).  Keep the area out of the heap. */
/* The ROM stacks, 8 KiB each below and above SOC_ROM_STACK_START (the ROM's own
 * data above them is reserved by ESP-IDF already). */
SOC_RESERVE_MEMORY_REGION(SOC_ROM_STACK_START - SOC_ROM_STACK_SIZE, SOC_ROM_STACK_START + SOC_ROM_STACK_SIZE,
			  beat_hart1_rom);

/* What ESP-IDF's multi-core start does: the cache is off while the bus
 * changes.  Interrupts too: with the cache off, an interrupt's entry or the
 * task it wakes runs flash code (FreeRTOS's pxPortGetCoprocArea, a task
 * resuming in xQueueReceive) and hart 0 locked up (rst 0x1a, a cache access
 * error at that code; one boot in two, or every boot, by code layout). */
static void IRAM_ATTR __attribute__((noinline)) hart1_cache_bus_on(void)
{
	unsigned long mstatus = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);

	cache_hal_disable(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_ALL);
	cache_ll_l1_enable_bus(1, cache_ll_l1_get_enabled_bus(0));
	cache_hal_enable(CACHE_LL_LEVEL_EXT_MEM, CACHE_TYPE_ALL);
	if (mstatus & MSTATUS_MIE)
		RV_SET_CSR(mstatus, MSTATUS_MIE);
}

/* Hart 1 starts here, in internal RAM: a marker for hart 0, then the entry. */
volatile uint32_t DRAM_ATTR hart1_mark[36];
volatile uint32_t DRAM_ATTR hart1_entry;
volatile uint32_t DRAM_ATTR hart1_fdt = BEAT_DTB_ADDR;
void IRAM_ATTR __attribute__((naked, noinline)) hart1_stub(void)
{
	__asm__ volatile(
		"la t0, hart1_mark\n"
		"li t1, 0x1111\n"
		"sw t1, 0(t0)\n"
		"csrr t1, misa\n"
		"sw t1, 4(t0)\n"
		"csrr t1, mhartid\n"
		"sw t1, 8(t0)\n"
		/* What the ROM left in the PMA (custom CSRs 0xbc0 cfg, 0xbd0 addr). */
#define PMA_SAVE(x, i) "csrr t1, 0xbc" #x "\n sw t1, " #i "*4+16(t0)\n csrr t1, 0xbd" #x "\n sw t1, " #i "*4+80(t0)\n"
		PMA_SAVE(0, 0) PMA_SAVE(1, 1) PMA_SAVE(2, 2) PMA_SAVE(3, 3) PMA_SAVE(4, 4) PMA_SAVE(5, 5)
		PMA_SAVE(6, 6) PMA_SAVE(7, 7) PMA_SAVE(8, 8) PMA_SAVE(9, 9) PMA_SAVE(a, 10) PMA_SAVE(b, 11)
		PMA_SAVE(c, 12) PMA_SAVE(d, 13) PMA_SAVE(e, 14) PMA_SAVE(f, 15)
		/* As ESP-IDF does on hart 0: PSRAM (0x50000000, 64 MiB window) read, write, execute
		 * (PMA entry 7, NAPOT; not locked, so OpenSBI may refine it). */
		"csrw 0xbc7, zero\n"
		"li t1, 0x147fffff\n"
		"csrw 0xbd7, t1\n"
		"li t1, 0xc000001d\n"
		"csrw 0xbc7, t1\n"
		/* Boot protocol of the next stage: a0 = hart id, a1 = device tree, a2 = 0 */
		"csrr a0, mhartid\n"
		"la t0, hart1_fdt\n"
		"lw a1, 0(t0)\n"
		"li a2, 0\n"
		"la t0, hart1_entry\n"
		"lw t0, 0(t0)\n"
		"jr t0\n");
}

/* CPU_APM guards flash and PSRAM (0x40000000-0x5fffffff) and lets only TEE
 * mode in.  Hart 1 below M-mode runs as REE2 (TEE_M1_MODE = 3): open PSRAM,
 * and only PSRAM, to it in region 1.  Flash and hart 0's RAM stay closed. */
#define CPU_APM_BASE 0x20504C00u
#define CPU_APM_REG(o) (*(volatile uint32_t *)(CPU_APM_BASE + (o)))
static void hart1_apm_open_psram(void)
{
	/* Region 0 (TEE only) covers flash and PSRAM, and a matching region 0 wins over
	 * region 1: shrink it to the flash window. */
	CPU_APM_REG(0x08) = 0x4fffffffu;  /* region 0 end */
	CPU_APM_REG(0x10) = 0x50000000u;  /* region 1 start */
	CPU_APM_REG(0x14) = 0x50ffffffu;  /* region 1 end */
	CPU_APM_REG(0x18) = 0x7700u;      /* TEE and REE2: read, write, execute */
	CPU_APM_REG(0x00) |= 1u << 1;     /* region 1 on */
}

uint32_t hart1_apm_reg(uint32_t off)
{
	return CPU_APM_REG(off);
}

/* The cores' bus timeouts: a load that waits longer than the threshold faults.
 * Hart 1 runs from PSRAM behind the shared cache, and while hart 0 writes the
 * flash a cache miss can wait for the flash to suspend its erase or program:
 * a wait, not an error.  Turn the timeouts off (both cores share them). */
static void hart1_bus_timeouts_off(void)
{
	REG_CLR_BIT(HP_SYSTEM_CORE_IBUS_TIMEOUT_CONF_REG, HP_SYSTEM_CORE_IBUS_TIMEOUT_PROTECT_EN);
	REG_CLR_BIT(HP_SYSTEM_CORE_DBUS_TIMEOUT_CONF_REG, HP_SYSTEM_CORE_DBUS_TIMEOUT_PROTECT_EN);
}

void hart1_start(uint32_t entry)
{
	hart1_entry = entry;
	hart1_bus_timeouts_off();
	hart1_apm_open_psram();
	/* Hart 1 fetches through its own instruction cache, straight from PSRAM:
	 * what hart 0 wrote must be out of the data cache first. */
	Cache_WriteBack_All(CACHE_MAP_L1_DCACHE);
	hart1_cache_bus_on();
	ets_set_appcpu_boot_addr((uint32_t)hart1_stub);
	esp_cpu_unstall(1);
	cpu_utility_ll_enable_clock_and_reset_app_cpu();
	ets_set_appcpu_boot_addr((uint32_t)hart1_stub);
}
