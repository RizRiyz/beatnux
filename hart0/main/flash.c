/* beat-hart0: the flash "data" partition as a raw NOR flash for Linux.
 *
 * Linux runs UBI and UBIFS on it (its MTD layer); we only read, program and
 * erase what it asks for, one request at a time (include/beat_link.h).  The
 * flash is written while hart 1 runs from PSRAM: flash auto-suspend
 * (sdkconfig.defaults) keeps the cache on, so hart 1 only waits on a miss.
 *
 * Reads come through a cache mapping of the whole partition, made once
 * before hart 1 starts (a new mapping later would disturb the cache it runs
 * behind): ~3x faster than reading over SPI.  ESP-IDF invalidates the mapped
 * pages a write or an erase touches, so a read never sees stale data. */
#include <errno.h>
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "flash.h"
#include "link.h"

#define ERASE_BLOCK 65536u /* UBI wants blocks of 15 KiB or more; the flash erases 64 KiB at once */

static const char *TAG = "flash";
static struct beat_link *const L = (struct beat_link *)BEAT_SHARED_ADDR;
static const esp_partition_t *s_part;
static const uint8_t *s_map;	/* the partition, mapped (NULL: read over SPI) */
static TaskHandle_t s_task;

static int serve(uint32_t cmd, uint32_t addr, uint32_t len)
{
	struct beat_flash *f = &L->flash;
	esp_err_t e;

	if (addr > f->size || len > f->size - addr)
		return -EINVAL;
	switch (cmd) {
	case BEAT_FLASH_READ:
		if (len > BEAT_FLASH_BUF)
			return -EINVAL;
		f->reads++;
		if (s_map) {
			memcpy(f->buf, s_map + addr, len);
			return 0;
		}
		e = esp_partition_read(s_part, addr, f->buf, len);
		break;
	case BEAT_FLASH_WRITE:
		if (len > BEAT_FLASH_BUF)
			return -EINVAL;
		f->writes++;
		e = esp_partition_write(s_part, addr, f->buf, len);
		break;
	case BEAT_FLASH_ERASE:
		if (addr % ERASE_BLOCK || len % ERASE_BLOCK)
			return -EINVAL;
		f->erases++;
		e = esp_partition_erase_range(s_part, addr, len);
		break;
	default:
		return -EINVAL;
	}
	if (e != ESP_OK)
		ESP_LOGW(TAG, "cmd %u at 0x%lx+%lu: %s", (unsigned)cmd, (unsigned long)addr, (unsigned long)len,
			 esp_err_to_name(e));
	return e == ESP_OK ? 0 : -EIO;
}

static void flash_task(void *arg)
{
	struct beat_flash *f = &L->flash;

	for (;;) {
		ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
		uint32_t cmd = __atomic_exchange_n(&f->cmd, BEAT_FLASH_NONE, __ATOMIC_ACQUIRE);
		if (cmd == BEAT_FLASH_NONE)
			continue;
		int64_t t0 = esp_timer_get_time();
		f->result = serve(cmd, f->addr, f->len);
		f->busy_us += (uint32_t)(esp_timer_get_time() - t0);
		link_ring_linux(BEAT_EV_FLASH_DONE); /* a seq-cst OR: result is out first */
	}
}

void flash_kick(void)
{
	if (s_task)
		xTaskNotifyGive(s_task);
}

void flash_kick_from_isr(BaseType_t *woken)
{
	if (s_task)
		vTaskNotifyGiveFromISR(s_task, woken);
}

void flash_init(void)
{
	s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "data");
	if (!s_part || s_part->address % ERASE_BLOCK || s_part->size % ERASE_BLOCK) {
		ESP_LOGW(TAG, "no data partition in whole 64 KiB blocks: no raw flash for Linux");
		return;
	}
	esp_partition_mmap_handle_t h;
	const void *m;
	if (esp_partition_mmap(s_part, 0, s_part->size, ESP_PARTITION_MMAP_DATA, &m, &h) == ESP_OK)
		s_map = m;
	else
		ESP_LOGW(TAG, "data partition not mapped: reads over SPI");
	L->flash.erasesize = ERASE_BLOCK;
	/* Linux waits on each request: as urgent as the disks */
	xTaskCreate(flash_task, "flash", 3072, NULL, 11, &s_task);
	L->flash.size = s_part->size; /* last: Linux looks at size */
	ESP_LOGI(TAG, "data partition: %lu KiB raw", (unsigned long)(s_part->size / 1024));
}
