/* beat-hart0: serve Linux's screen and keys over the link (include/beat_link.h).
 *
 * Event driven: Linux rings our doorbell (HP_SYSTEM_CPU_INT_FROM_CPU_2) after it
 * marks rows dirty; the keys task of the keyboard driver calls on_key(), which
 * rings Linux's.  No polling here.  The screen and keyboard drivers are in
 * components/board. */
#include <string.h>
#include <sys/time.h>
#include "board.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp32s31/rom/cache.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/interrupts.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "link.h"
#include "flash.h"
#include "hid.h"
#include "usbh.h"
#include "net.h"
#include "virtio.h"
#include "power.h"

#define REG(a) (*(volatile uint32_t *)(a))
#define BAND_ROWS 24 /* 15 KB per band: two in internal RAM, one filling while one goes out */

static const char *TAG = "link";
static struct beat_link *const L = (struct beat_link *)BEAT_SHARED_ADDR;
static const uint16_t *const FB = (const uint16_t *)(BEAT_SHARED_ADDR + BEAT_FB_OFFSET);
static TaskHandle_t s_task;
static SemaphoreHandle_t s_free; /* bands not on the wire */
static uint16_t *s_band[2];

static void IRAM_ATTR doorbell_isr(void *arg)
{
	BaseType_t woken = pdFALSE;

	REG(BEAT_DOORBELL_TO_HART0) = 0;
	/* disks go straight to their own task, not behind a frame being drawn */
	if (__atomic_fetch_and(&L->to_hart0, ~(BEAT_EV_VIRTIO | BEAT_EV_INSTALL), __ATOMIC_SEQ_CST) &
	    (BEAT_EV_VIRTIO | BEAT_EV_INSTALL))
		virtio_kick_from_isr(&woken);
	if (__atomic_fetch_and(&L->to_hart0, ~BEAT_EV_WIFI, __ATOMIC_SEQ_CST) & BEAT_EV_WIFI)
		net_wifi_kick_from_isr(&woken);
	if (__atomic_fetch_and(&L->to_hart0, ~BEAT_EV_FLASH, __ATOMIC_SEQ_CST) & BEAT_EV_FLASH)
		flash_kick_from_isr(&woken);
	if (__atomic_fetch_and(&L->to_hart0, ~BEAT_EV_USBKBD, __ATOMIC_SEQ_CST) & BEAT_EV_USBKBD)
		hid_kick_from_isr(&woken);
	if (__atomic_fetch_and(&L->to_hart0, ~BEAT_EV_USBH, __ATOMIC_SEQ_CST) & BEAT_EV_USBH)
		usbh_kick_from_isr(&woken);
	vTaskNotifyGiveFromISR(s_task, &woken);
	portYIELD_FROM_ISR(woken);
}

void link_ring_linux(uint32_t ev)
{
	__atomic_fetch_or(&L->to_linux, ev, __ATOMIC_SEQ_CST);
	REG(BEAT_DOORBELL_TO_HART1) = 1;
}

/* the keyboard driver's keys task: one matrix event */
static void on_key(int row, int col, bool pressed)
{
	uint32_t head = L->key_head;

	if (head - __atomic_load_n(&L->key_tail, __ATOMIC_ACQUIRE) >= BEAT_KEYS)
		return; /* Linux is not reading: drop rather than block the keys task */
	L->keys[head % BEAT_KEYS] = BEAT_KEY(row, col, pressed);
	__atomic_store_n(&L->key_head, head + 1, __ATOMIC_RELEASE);
	link_ring_linux(BEAT_EV_KEYS);
}

static bool IRAM_ATTR band_sent(void *ctx)
{
	BaseType_t woken = pdFALSE;

	xSemaphoreGiveFromISR(s_free, &woken);
	return woken == pdTRUE;
}

/* rows y0..y1 (inclusive) from the frame buffer to the panel, byte-swapped */
static void push_rows(int y0, int y1)
{
	static int cur;

	for (int y = y0; y <= y1; y += BAND_ROWS) {
		int n = y1 - y + 1 < BAND_ROWS ? y1 - y + 1 : BAND_ROWS;
		const uint16_t *src = FB + y * BEAT_FB_WIDTH;
		uint16_t *b = s_band[cur];

		xSemaphoreTake(s_free, portMAX_DELAY);
		for (int i = 0; i < n * (int)BEAT_FB_WIDTH; i++)
			b[i] = __builtin_bswap16(src[i]);
		board_lcd_draw(0, y, BEAT_FB_WIDTH - 1, y + n - 1, b);
		cur ^= 1;
	}
}

static void push_dirty(void)
{
	uint32_t rows[sizeof(L->fb_rows) / sizeof(L->fb_rows[0])];
	int start = -1;

	for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
		rows[i] = __atomic_exchange_n(&L->fb_rows[i], 0, __ATOMIC_SEQ_CST);
	for (int y = 0; y <= (int)BEAT_FB_HEIGHT; y++) {
		bool dirty = y < (int)BEAT_FB_HEIGHT && (rows[y / 32] >> (y % 32) & 1);
		if (dirty && start < 0)
			start = y;
		else if (!dirty && start >= 0) {
			push_rows(start, y - 1);
			start = -1;
		}
	}
	/* both bands back: the frame is on the panel */
	xSemaphoreTake(s_free, portMAX_DELAY);
	xSemaphoreTake(s_free, portMAX_DELAY);
	xSemaphoreGive(s_free);
	xSemaphoreGive(s_free);
	L->fb_frames++;
}

/* Linux is done (reboot, poweroff): its disks were unmounted or remounted
 * read-only and flushed.  Sync the card once more, then reset, or sleep for
 * good (off: deep sleep with no wake-up; the reset button starts it). */
/* Why the boot before this one ended, kept over a reset in RTC memory: a
 * software reset is a reboot unless the note says panic or watchdog. */
#define NOTE_MAGIC 0x42540000u
static RTC_NOINIT_ATTR uint32_t s_note;

static void note(uint32_t why)
{
	s_note = NOTE_MAGIC | why;
}

static uint32_t last_reset(void)
{
	uint32_t n = (s_note & 0xffff0000u) == NOTE_MAGIC ? s_note & 0xffffu : BEAT_RESET_REBOOT;

	s_note = 0;
	switch (esp_reset_reason()) {
	case ESP_RST_SW:
		return n;
	case ESP_RST_PANIC: case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT:
	case ESP_RST_CPU_LOCKUP:
		return BEAT_RESET_HART0;
	case ESP_RST_BROWNOUT: case ESP_RST_PWR_GLITCH:
		return BEAT_RESET_BROWNOUT;
	case ESP_RST_POWERON: case ESP_RST_EXT: case ESP_RST_DEEPSLEEP:
		return BEAT_RESET_POWERON;
	default:
		return BEAT_RESET_OTHER;
	}
}

/* Before any reset: what Linux wrote is in PSRAM, not only in the data cache
 * both harts share (the crash log, ramoops, lives there). */
static void reset_chip(uint32_t why)
{
	note(why);
	Cache_WriteBack_All(CACHE_MAP_L1_DCACHE);
	esp_restart();
}

/* The watchdog: no ping from Linux within its timeout */
static esp_timer_handle_t s_wdt;

static void wdt_fired(void *arg)
{
	reset_chip(BEAT_RESET_WATCHDOG);
}

static void wdt_kick(void)
{
	uint32_t s = L->wdt.timeout;

	esp_timer_stop(s_wdt);
	if (s)
		esp_timer_start_once(s_wdt, (uint64_t)s * 1000000u);
}

#define KEY_INT_GPIO	7

static void power(void)
{
	uint32_t what = L->power;

	ESP_LOGI(TAG, "Linux asked for %s", what == BEAT_POWER_OFF ? "power off" : "a reset");
	esp_timer_stop(s_wdt);
	virtio_sync();
	if (what == BEAT_POWER_OFF) {
		board_backlight(0);
		board_lcd_sleep(true);
		note(BEAT_RESET_POWERON);	/* the next start is a new one */
		esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
		/* any key starts it again: the keyboard's INT (GPIO 7, one of the
		 * low-power pins) goes low on a key press; it needs its pull-up kept
		 * through deep sleep.  (Without that, the reset button.) */
		if (board_keyboard_quiet()) {
			rtc_gpio_pullup_en(KEY_INT_GPIO);
			rtc_gpio_pulldown_dis(KEY_INT_GPIO);
			esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
			esp_sleep_enable_ext1_wakeup_io(1ULL << KEY_INT_GPIO, ESP_EXT1_WAKEUP_ANY_LOW);
		} else
			ESP_LOGW(TAG, "the keyboard's INT stays low: only the reset button starts the board");
		esp_deep_sleep_start();
	}
	reset_chip(L->wdt.panic ? BEAT_RESET_PANIC : BEAT_RESET_REBOOT);
}

/* The wall clock (ESP-IDF's time keeps counting over a software reset, in the
 * RTC timer): Linux's rtc0.  Times before 2026 are a clock never set. */
#define CLOCK_SET_AFTER 1767225600	/* 2026-01-01 */
static esp_timer_handle_t s_clock;

static void clock_tick(void *arg)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	L->clock_s = tv.tv_sec > CLOCK_SET_AFTER ? (uint32_t)tv.tv_sec : 0;
}

static void clock_kick(void)
{
	struct timeval tv = { .tv_sec = L->clock_set };

	if (tv.tv_sec > CLOCK_SET_AFTER)
		settimeofday(&tv, NULL);
	clock_tick(NULL);
}

static void link_task(void *arg)
{
	for (;;) {
		ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
		uint32_t ev = __atomic_exchange_n(&L->to_hart0, 0, __ATOMIC_SEQ_CST);
		if (ev & BEAT_EV_FB_DIRTY)
			push_dirty();
		if (ev & BEAT_EV_BACKLIGHT) {	/* dark: the panel sleeps too */
			if (L->backlight)
				board_lcd_sleep(false);
			board_backlight((int)L->backlight);
			if (!L->backlight)
				board_lcd_sleep(true);
			net_screen_dark(!L->backlight);
		}
		if (ev & (BEAT_EV_VIRTIO | BEAT_EV_INSTALL)) /* raced past the doorbell's check */
			virtio_kick();
		if (ev & BEAT_EV_WIFI)
			net_wifi_kick();
		if (ev & BEAT_EV_FLASH)
			flash_kick();
		if (ev & BEAT_EV_USBKBD)
			hid_kick();
		if (ev & BEAT_EV_USBH)
			usbh_kick();
		if (ev & BEAT_EV_WDT)
			wdt_kick();
		if (ev & BEAT_EV_CLOCK)		/* (before power: Linux sets it as it goes down) */
			clock_kick();
		if (ev & BEAT_EV_POWER)
			power();
	}
}

_Static_assert(sizeof(struct beat_link) <= BEAT_FB_OFFSET, "the link runs into the frame buffer");
_Static_assert(BEAT_FB_OFFSET + BEAT_FB_STRIDE * BEAT_FB_HEIGHT <= BEAT_SHARED_SIZE, "the frame buffer runs out of the pool");

void link_init(void)
{
	memset(L, 0, sizeof(*L));
	memset((void *)FB, 0, BEAT_FB_STRIDE * BEAT_FB_HEIGHT);
	L->backlight = 60;
	L->version = BEAT_LINK_VERSION;
	L->last_reset = last_reset();
	const esp_timer_create_args_t wa = { .callback = wdt_fired, .name = "linux-wdt" };
	ESP_ERROR_CHECK(esp_timer_create(&wa, &s_wdt));
	clock_tick(NULL);	/* before Linux starts: it reads the time at boot */
	const esp_timer_create_args_t ca = { .callback = clock_tick, .name = "clock" };
	ESP_ERROR_CHECK(esp_timer_create(&ca, &s_clock));
	ESP_ERROR_CHECK(esp_timer_start_periodic(s_clock, 1000000));

	board_init();
	for (int i = 0; i < 2; i++)
		s_band[i] = heap_caps_malloc(BEAT_FB_WIDTH * BAND_ROWS * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
	s_free = xSemaphoreCreateCounting(2, 2);
	board_lcd_set_flush_cb(band_sent, NULL);
	board_backlight((int)L->backlight);

	xTaskCreate(link_task, "link", 3072, NULL, 12, &s_task);
	ESP_ERROR_CHECK(esp_intr_alloc(ETS_CPU_INTR_FROM_CPU_2_SOURCE, ESP_INTR_FLAG_IRAM, doorbell_isr, NULL, NULL));
	board_keyboard_start(on_key);
	__atomic_store_n(&L->magic, BEAT_LINK_MAGIC, __ATOMIC_RELEASE);
	ESP_LOGI(TAG, "screen %ux%u, keys, doorbells ready", BEAT_FB_WIDTH, BEAT_FB_HEIGHT);
}
