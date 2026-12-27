/* beat-hart0: hart 0 of Beatnux.
 *
 * Copy hart 1's images from the flash into PSRAM (OpenSBI, the device tree,
 * the kernel), set up the link (screen, keys: link.c) and the disks (virtio.c), and start hart 1 at
 * OpenSBI.  Hart 1 then owns UART0, so hart 0 goes quiet.
 *
 * The copy (flash bus) and the devices (the SPI bus: the panel's reset and
 * sleep-out waits, the SD card) don't share anything, so a second task sets
 * the devices up while this one copies: ~0.16 s off every boot. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "bootloader_random.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_serial_output.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "flash.h"
#include "hid.h"
#include "usbh.h"
#include "hart1.h"
#include "link.h"
#include "power.h"
#include "virtio.h"

static const char *TAG = "beat";

#ifndef BEAT_DEBUG_HART1
#define BEAT_DEBUG_HART1 0
#endif

/* Copy the first len bytes of a partition (all of it if len is 0) to dst. */
static size_t load(const char *name, uint32_t dst, size_t len)
{
	const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
							    ESP_PARTITION_SUBTYPE_ANY, name);
	if (!p) {
		ESP_LOGE(TAG, "no partition %s", name);
		return 0;
	}
	if (!len || len > p->size)
		len = p->size;
	/* Map the flash 1 MiB at a time and copy: faster than esp_partition_read. */
	for (size_t off = 0; off < len; off += 0x100000) {
		size_t n = len - off < 0x100000 ? len - off : 0x100000;
		const void *src;
		esp_partition_mmap_handle_t h;
		if (esp_partition_mmap(p, off, n, ESP_PARTITION_MMAP_DATA, &src, &h) != ESP_OK) {
			ESP_LOGE(TAG, "%s: mmap failed at %u", name, (unsigned)off);
			return 0;
		}
		memcpy((void *)(dst + off), src, n);
		esp_partition_munmap(h);
	}
	return len;
}

static uint32_t be32(const uint8_t *b)
{
	return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
}

/* The device tree's /chosen has a 64-byte slot, "beat,rng-seed-slot" (dts):
 * fill it from the chip's TRNG and rename it rng-seed, which Linux credits to
 * its random pool at boot.  Without it the pool was ready only at ~3.1 s, and
 * the first getrandom() (mkswap's) spun the CPU collecting timer jitter until
 * then, slowing the whole boot. */
#define SEED_SLOT "beat-linux rng seed slot: hart 0 fills it from the chip's TRNG."
static void seed_dtb(uint8_t *dtb, size_t len)
{
	uint8_t *v = memmem(dtb, len, SEED_SLOT, sizeof(SEED_SLOT));
	char *name = memmem(dtb, len, "beat,rng-seed-slot", sizeof("beat,rng-seed-slot"));

	if (!v || !name) {
		ESP_LOGW(TAG, "dtb: no rng-seed slot");
		return;
	}
	bootloader_random_enable();
	esp_fill_random(v, sizeof(SEED_SLOT));
	bootloader_random_disable();
	memcpy(name, "rng-seed", sizeof("rng-seed"));	/* the rest of the old name: unused bytes */
}

/* A cache error's panic says only "Cache access error"; the cache's fail
 * registers say which address and which master (hart 0 or hart 1 share the
 * cache), and the reset clears them: print them from inside the panic. */
#include "soc/cache_struct.h"
#include "esp_rom_sys.h"
static DRAM_ATTR const char CACHE_FMT[] = "cache fail: icache0 %08x/%08x icache1 %08x/%08x dcache %08x/%08x "
					  "l2 %08x/%08x (address/id+attr)\n";
void __real_esp_cache_err_get_panic_info(void *info);
void IRAM_ATTR __wrap_esp_cache_err_get_panic_info(void *info)
{
	esp_rom_printf(CACHE_FMT, CACHE.l1_icache0_acs_fail_addr.val, CACHE.l1_icache0_acs_fail_id_attr.val,
		       CACHE.l1_icache1_acs_fail_addr.val, CACHE.l1_icache1_acs_fail_id_attr.val,
		       CACHE.l1_dcache_acs_fail_addr.val, CACHE.l1_dcache_acs_fail_id_attr.val,
		       CACHE.l2_cache_acs_fail_addr.val, CACHE.l2_cache_acs_fail_id_attr.val);
	__real_esp_cache_err_get_panic_info(info);
}

/* Once hart 1 has the serial line, hart 0's log goes into the link's ring
 * (Linux: sysfs hart0_log), not the UART. */
static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static int log_to_link(const char *fmt, va_list ap)
{
	struct beat_link *L = (struct beat_link *)BEAT_SHARED_ADDR;
	char line[200];
	int n = vsnprintf(line, sizeof(line), fmt, ap);

	if (n <= 0)
		return n;
	if (n >= (int)sizeof(line))
		n = sizeof(line) - 1;
	portENTER_CRITICAL(&s_log_mux);
	unsigned int h = L->h0log_head;
	for (int i = 0; i < n; i++)
		L->h0log[(h + i) % BEAT_H0LOG] = line[i];
	__atomic_store_n(&L->h0log_head, h + n, __ATOMIC_RELEASE);
	portEXIT_CRITICAL(&s_log_mux);
	return n;
}

static SemaphoreHandle_t s_devices_ready;

/* Higher priority than app_main: it runs while the panel and the card are
 * busy, and the copy fills the waits. */
static void devices_task(void *arg)
{
	link_init();
	power_init();
	virtio_init();
	flash_init();
	hid_init();
	usbh_init();
	xSemaphoreGive(s_devices_ready);
	vTaskDelete(NULL);
}

void app_main(void)
{
	/* ESP-IDF says only warnings (sdkconfig.defaults); our own lines stay */
	esp_log_level_set("beat", ESP_LOG_INFO);
	esp_log_level_set("link", ESP_LOG_INFO);
	esp_log_level_set("virtio", ESP_LOG_INFO);
	esp_log_level_set("board", ESP_LOG_INFO);
	ESP_LOGI(TAG, "Beatnux hart 0: PSRAM %u KiB", (unsigned)(esp_psram_get_size() / 1024));

	s_devices_ready = xSemaphoreCreateBinary();
	xTaskCreate(devices_task, "devices", 6144, NULL, 5, NULL);

	size_t sbi = load("opensbi", BEAT_SBI_ADDR, BEAT_SBI_SIZE);	/* its slot, not the partition */
	/* The device tree and the kernel say how long they are. */
	size_t dtb = 0, kernel = 0;
	if (load("dtb", BEAT_DTB_ADDR, 64)) {
		uint32_t magic = be32((const uint8_t *)BEAT_DTB_ADDR);
		if (magic == 0xd00dfeed)
			dtb = load("dtb", BEAT_DTB_ADDR, be32((const uint8_t *)BEAT_DTB_ADDR + 4));
		if (dtb)
			seed_dtb((uint8_t *)BEAT_DTB_ADDR, dtb);
	}
	if (load("kernel", BEAT_KERNEL_ADDR, 64)) {
		const uint8_t *h = (const uint8_t *)BEAT_KERNEL_ADDR;
		/* RISC-V Image header: magic "RISCV\0\0\0" at 48, size (u64) at 16. */
		if (!memcmp(h + 48, "RISCV\0\0\0", 8)) {
			uint32_t size = h[16] | h[17] << 8 | h[18] << 16 | (uint32_t)h[19] << 24;
			kernel = load("kernel", BEAT_KERNEL_ADDR, size);
		}
	}
	ESP_LOGI(TAG, "opensbi %u B, dtb %u B, kernel %u B", (unsigned)sbi, (unsigned)dtb, (unsigned)kernel);
	xSemaphoreTake(s_devices_ready, portMAX_DELAY);
	if (!sbi)
		return;
	ESP_LOGI(TAG, "starting hart 1 at 0x%08x; UART0 is its console now", (unsigned)BEAT_SBI_ADDR);
	esp_rom_output_tx_wait_idle(0); /* the line above out of the FIFO (was a 20 ms wait) */
#if BEAT_DEBUG_HART1
	/* Watch hart 1 from here: CPU_APM keeps the last access it refused.
	 * Output mixes with hart 1's. */
	volatile uint32_t *capm = (volatile uint32_t *)(0x20504C00 + 0xc4);
	volatile uint32_t *sbiw = (volatile uint32_t *)BEAT_SBI_ADDR;
	hart1_start(BEAT_SBI_ADDR);
	volatile uint32_t *st = (volatile uint32_t *)0x20399000;	/* systimer */
	for (int i = 0; i < 12; i++) {
		vTaskDelay(pdMS_TO_TICKS(i < 2 ? 100 : 1500));
		st[1] = 1u << 30;	/* unit 0 update */
		while (!(st[1] & (1u << 29)))
			;
		ESP_LOGI(TAG, "h1 rw %08x | syst conf %08x t1 %08x:%08x t1conf %08x ena %08x raw %08x now %08x:%08x mtx34 %08x",
			 (unsigned)sbiw[0x20004 / 4], (unsigned)st[0], (unsigned)st[0x24 / 4], (unsigned)st[0x28 / 4],
			 (unsigned)st[0x38 / 4], (unsigned)st[0x64 / 4], (unsigned)st[0x68 / 4],
			 (unsigned)st[0x40 / 4], (unsigned)st[0x44 / 4],
			 (unsigned)*(volatile uint32_t *)(0x20585000 + 0x800 + 4 * 34));
	}
	(void)capm;
#else
	/* from here hart 0 logs into the link: warnings, and the USB host's lines */
	esp_log_set_vprintf(log_to_link);
	esp_log_level_set("*", ESP_LOG_WARN);
	esp_log_level_set("usbh", ESP_LOG_INFO);
	hart1_start(BEAT_SBI_ADDR);
#endif

	for (;;)
		vTaskDelay(portMAX_DELAY);
}
