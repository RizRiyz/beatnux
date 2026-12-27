/* The battery (beat_link.h: battery), for Linux's power supplies.
 *
 * The board's only power signal is VSYS on GPIO 42 through a 47k/47k divider:
 * no charger status, no fuel gauge.  The ADC reads up to 2 V at the pin, so
 * above ~4.0 V (a full cell, or USB) the plain reading clips; a second one with
 * the pin's internal pull-down on (about VSYS/4.4) is scaled by a factor
 * learned on battery between 3.4 and 4.0 V, where the plain reading is exact,
 * and kept in NVS.  Above 4.40 V is USB (a cell is at most ~4.2 V); back to
 * battery below 4.30 V.  Each reading waits for the pin to settle after the
 * pull-down switches and keeps the highest of several groups: VSYS sags under
 * the radio's and the backlight's pulses, and a sag is not the cell's level. */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "board.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "link.h"
#include "power.h"

static const char *TAG = "power";
#define L ((struct beat_link *)BEAT_SHARED_ADDR)
#define B (&L->battery)

#define RATIO		2.0f		/* VSYS / pin, pull-down off (47k/47k) */
#define CLIP_MV		4000		/* the VSYS where the plain reading clips */
#define K_ESTIMATE	4.4f		/* VSYS / pin, pull-down on, until learned (measured on these boards) */
#define K_MIN		2.2f
#define K_MAX		6.0f
#define USB_MV		4400
#define USB_OFF_MV	4300
#define AWAKE_S		5		/* between readings, screen on */
#define DARK_S		20		/* screen dark */

static float s_k = K_ESTIMATE, s_avg = -1;
static bool s_calibrated, s_usb, s_nvs;
static int s_stable, s_last_plain, s_since_unplug, s_saved_k, s_saved_pct = -1;
static int64_t s_saved_pct_t, s_hist_t;
/* the last 30 minutes on battery, for the time left */
#define TRACK_N 30
static float s_track_mv[TRACK_N];
static int64_t s_track_t[TRACK_N];
static int s_track_n;

static int curve_pct(int mv)
{
	static const struct { short mv, pct; } c[] = {
		{ 3300, 0 }, { 3450, 5 }, { 3550, 10 }, { 3650, 20 }, { 3720, 30 }, { 3770, 40 },
		{ 3810, 50 }, { 3870, 60 }, { 3940, 70 }, { 4020, 80 }, { 4100, 90 }, { 4180, 100 } };

	if (mv <= c[0].mv)
		return 0;
	for (size_t i = 1; i < sizeof(c) / sizeof(c[0]); i++)
		if (mv <= c[i].mv)
			return c[i - 1].pct + (c[i].pct - c[i - 1].pct) * (mv - c[i - 1].mv) / (c[i].mv - c[i - 1].mv);
	return 100;
}

static void nvs_put(const char *key, int v)
{
	nvs_handle_t h;

	if (!s_nvs || nvs_open("battery", NVS_READWRITE, &h) != ESP_OK)
		return;
	nvs_set_i32(h, key, v);
	nvs_commit(h);
	nvs_close(h);
}

static void save_k(void)
{
	int km = (int)(s_k * 1000);

	if (abs(km - s_saved_k) < 15)	/* real changes only: spare the flash */
		return;
	nvs_put("k", km);
	s_saved_k = km;
	ESP_LOGI(TAG, "pull-down factor learned: %d/1000", km);
}

static void forget_k(void)
{
	s_k = K_ESTIMATE;
	s_calibrated = false;
	s_saved_k = 0;
	nvs_put("k", 0);
	ESP_LOGW(TAG, "pull-down factor contradicted by a reading: learning it again");
}

static void remember(int pct)
{
	int64_t now = esp_timer_get_time();

	/* when it moved, at most every 5 minutes (or by 5 points) */
	if (pct == s_saved_pct || (now - s_saved_pct_t < 300000000LL && abs(pct - s_saved_pct) < 5))
		return;
	nvs_put("lastpct", pct);
	s_saved_pct = pct;
	s_saved_pct_t = now;
}

/* time left: least squares over the last 10-30 minutes on battery */
static void track(void)
{
	int64_t now = esp_timer_get_time();
	double sx = 0, sy = 0, sxx = 0, sxy = 0, n, den, slope;

	if (s_track_n && now - s_track_t[s_track_n - 1] < 60000000LL)
		return;
	if (s_track_n == TRACK_N) {
		memmove(s_track_mv, s_track_mv + 1, sizeof(s_track_mv[0]) * (TRACK_N - 1));
		memmove(s_track_t, s_track_t + 1, sizeof(s_track_t[0]) * (TRACK_N - 1));
		s_track_n--;
	}
	s_track_mv[s_track_n] = s_avg;
	s_track_t[s_track_n++] = now;
	B->minutes_left = -1;
	if (s_track_n < 10)
		return;
	for (int i = 0; i < s_track_n; i++) {
		double x = (s_track_t[i] - s_track_t[0]) / 60e6, y = curve_pct((int)s_track_mv[i]);
		sx += x, sy += y, sxx += x * x, sxy += x * y;
	}
	n = s_track_n;
	den = n * sxx - sx * sx;
	if (den <= 0)
		return;
	slope = (n * sxy - sx * sy) / den;	/* % a minute, below 0 while running down */
	if (slope < -0.005)
		B->minutes_left = (int)(B->pct / -slope);
}

/* one reading: the codes without and with the pull-down */
static void sample(int raw_plain, int raw_pd, int dt_s)
{
	int vsys, pin_pd = board_adc_pin_mv(raw_pd);
	bool clipped = board_adc_saturated(raw_plain), was_usb = s_usb;

	if (raw_plain < 0 || raw_pd < 0)
		return;
	if (!clipped) {
		vsys = (int)(board_adc_pin_mv(raw_plain) * RATIO);
		if (vsys < 2500) {	/* nothing on VSYS to read */
			B->flags &= ~BEAT_BAT_VALID;
			return;
		}
		/* steady readings in the exact range: learn the factor */
		s_stable = abs(vsys - s_last_plain) < 40 ? s_stable + 1 : 0;
		s_last_plain = vsys;
		if (pin_pd > 300 && s_stable >= 3 && vsys >= 3400 && vsys <= CLIP_MV - 20) {
			float k = (float)vsys / (float)pin_pd;
			if (k > K_MIN && k < K_MAX) {
				s_k = s_calibrated ? s_k * 0.8f + k * 0.2f : k;
				s_calibrated = true;
				save_k();
			}
		}
	} else {
		s_stable = 0;
		if (s_calibrated && pin_pd > 0 && pin_pd * s_k < CLIP_MV - 100)
			forget_k();	/* it clipped, so VSYS is at least CLIP_MV: the factor is wrong */
		vsys = pin_pd > 0 ? (int)(pin_pd * s_k) : CLIP_MV;
		if (vsys < CLIP_MV)
			vsys = CLIP_MV;
	}
	s_usb = clipped && (vsys > USB_MV || (s_usb && vsys > USB_OFF_MV));
	B->flags = BEAT_BAT_VALID | (s_usb ? BEAT_BAT_USB : 0) | (s_calibrated ? BEAT_BAT_CALIBRATED : 0);
	B->k_milli = (unsigned)(s_k * 1000);
	if (s_usb) {		/* VSYS is the charger's: the cell's level waits for unplugging */
		B->mv = vsys;
		B->pct = -1;
		B->minutes_left = -1;
		s_avg = -1;
		s_track_n = 0;
		return;
	}
	/* smoothing starts again only when unplugged (one odd reading must not
	 * snap the level): quick for the first 20 s, then a ~40 s time constant */
	if (was_usb || s_avg < 0) {
		s_avg = vsys;
		s_since_unplug = 0;
	} else {
		float a = s_since_unplug < 20 ? 0.5f : (float)dt_s / (dt_s + 40);
		s_avg = s_avg * (1 - a) + vsys * a;
	}
	s_since_unplug += dt_s;
	B->mv = (unsigned)s_avg;
	int pct = curve_pct(B->mv);
	if (B->pct >= 0 && abs(pct - B->pct) < 2)	/* steps of 2 or more: no flicker */
		pct = B->pct;
	B->pct = pct;
	B->last_pct = pct;
	remember(pct);
	track();
}

static void battery_task(void *arg)
{
	int shown_pct = -2, shown_mv = -1;
	unsigned shown_flags = ~0u;

	(void)arg;
	for (;;) {
		int dt = L->backlight ? AWAKE_S : DARK_S;
		int plain = board_vsys_raw(false), pd = board_vsys_raw(true);
		int64_t now = esp_timer_get_time();

		B->raw_plain = plain;
		B->raw_pd = pd;
		if (++B->samples > 3)	/* the ADC's first readings after power-up are off */
			sample(plain, pd, dt);
		if ((B->flags & BEAT_BAT_VALID) && (!s_hist_t || now - s_hist_t >= 60000000LL)) {
			s_hist_t = now;
			B->hist[B->hist_head % BEAT_BAT_HIST] = (B->mv & 0x7fff) | (s_usb ? BEAT_BAT_HIST_USB : 0);
			__atomic_store_n(&B->hist_head, B->hist_head + 1, __ATOMIC_RELEASE);
		}
		/* tell Linux when what it shows changed: USB, the level, ~50 mV */
		int mv50 = (int)(B->mv + 25) / 50;
		if (B->flags != shown_flags || B->pct != shown_pct || mv50 != shown_mv) {
			shown_flags = B->flags;
			shown_pct = B->pct;
			shown_mv = mv50;
			link_ring_linux(BEAT_EV_BATTERY);
		}
		vTaskDelay(pdMS_TO_TICKS(dt * 1000));
	}
}

void power_init(void)
{
	nvs_handle_t h;
	int32_t v;

	memset(B, 0, sizeof(*B));
	B->pct = B->last_pct = B->minutes_left = -1;
	B->k_milli = (unsigned)(K_ESTIMATE * 1000);
	/* (no erasing: an NVS that will not open just means nothing is kept) */
	s_nvs = nvs_flash_init() == ESP_OK;
	if (s_nvs && nvs_open("battery", NVS_READONLY, &h) == ESP_OK) {
		if (nvs_get_i32(h, "k", &v) == ESP_OK && v > K_MIN * 1000 && v < K_MAX * 1000) {
			s_k = v / 1000.0f;
			s_saved_k = v;
			s_calibrated = true;
		}
		if (nvs_get_i32(h, "lastpct", &v) == ESP_OK && v >= 0 && v <= 100)
			B->last_pct = s_saved_pct = v;
		nvs_close(h);
	}
	xTaskCreate(battery_task, "battery", 3072, NULL, 2, NULL);
}
