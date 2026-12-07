/* beat-hart0: the board as a USB keyboard for Linux (hid.c). */
#pragma once
#include "freertos/FreeRTOS.h"

/* Start the task (off until Linux asks); call after link_init(). */
void hid_init(void);
/* Linux rang BEAT_EV_USBKBD (link task / doorbell interrupt). */
void hid_kick(void);
void hid_kick_from_isr(BaseType_t *woken);
