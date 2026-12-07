/* beat-hart0: the board as a USB keyboard for Linux (beat-hid).
 *
 * The board component's driver does the USB (board_usbkbd: TinyUSB, a boot keyboard on the
 * chip's own USB port, slide switch S1 on "ED"); here Linux's requests come
 * in from the link (include/beat_link.h, struct beat_usbkbd): on, off, and
 * taps through a ring.  One task: it wakes when Linux rings, when the driver
 * says a computer took or let go of the keyboard, and, while taps wait for
 * room in the driver's queue (16 taps), every tick.  No computer: taps are
 * dropped (Linux checks the state before it writes them). */
#include <stdio.h>
#include <string.h>
#include "board_usbkbd.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "hid.h"
#include "usbh.h"

#define TAG "hid"

static struct beat_link *const L = (struct beat_link *)BEAT_SHARED_ADDR;
static TaskHandle_t s_task;
static bool s_failed;

/* the driver's callback (TinyUSB's task): a computer took the keyboard, let it go or put it to sleep */
static void changed(void)
{
	xTaskNotifyGive(s_task);
}

static void update_state(void)
{
	int st = s_failed ? BEAT_USBKBD_FAILED : !board_usbkbd_is_on() ? BEAT_USBKBD_OFF :
		 board_usbkbd_connected() ? BEAT_USBKBD_CONNECTED : BEAT_USBKBD_WAITING;
	__atomic_store_n(&L->usbkbd.state, st, __ATOMIC_RELEASE);
}

static void hid_task(void *arg)
{
	struct beat_usbkbd *k = &L->usbkbd;
	TickType_t wait = portMAX_DELAY;

	for (;;) {
		ulTaskNotifyTake(pdTRUE, wait);
		uint32_t cmd = __atomic_exchange_n(&k->cmd, BEAT_USBKBD_CMD_NONE, __ATOMIC_SEQ_CST);
		if (cmd == BEAT_USBKBD_CMD_ON) {
			char err[sizeof(k->err)] = "";
			if (usbh_is_on()) {	/* one port: the USB host has it */
				snprintf(err, sizeof(err), "the port is a USB host now (beat-usb off)");
				s_failed = true;
			} else
				s_failed = !board_usbkbd_on(changed, err, sizeof(err));
			memcpy(k->err, err, sizeof(k->err));
			if (s_failed)
				ESP_LOGE(TAG, "%s", err);
		} else if (cmd == BEAT_USBKBD_CMD_OFF) {
			board_usbkbd_off();
			s_failed = false;
		}
		update_state();
		wait = portMAX_DELAY;
		uint32_t head = __atomic_load_n(&k->head, __ATOMIC_ACQUIRE), tail = k->tail;
		while (tail != head) {
			if (!board_usbkbd_connected()) {
				tail = head;		/* nobody to type to */
				break;
			}
			uint16_t t = k->taps[tail % BEAT_USBKBD_TAPS];
			if (!board_usbkbd_tap(t >> 8, t & 0xff)) {
				wait = 1;		/* its queue is full: again next tick */
				break;
			}
			tail++;
			k->sent++;
		}
		__atomic_store_n(&k->tail, tail, __ATOMIC_RELEASE);
	}
}

void hid_init(void)
{
	memset(&L->usbkbd, 0, sizeof(L->usbkbd));
	xTaskCreate(hid_task, "hid", 3072, NULL, 5, &s_task);
}

void hid_kick(void)
{
	if (s_task)
		xTaskNotifyGive(s_task);
}

void IRAM_ATTR hid_kick_from_isr(BaseType_t *woken)
{
	if (s_task)
		vTaskNotifyGiveFromISR(s_task, woken);
}
