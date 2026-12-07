/* beat-hart0: the flash "data" partition, raw, for Linux's MTD (include/beat_link.h). */
#pragma once
#include "freertos/FreeRTOS.h"

/* Find the partition and publish it in the link; call after link_init() and
 * before hart 1 starts. */
void flash_init(void);
/* Linux rang BEAT_EV_FLASH (task context / ISR). */
void flash_kick(void);
void flash_kick_from_isr(BaseType_t *woken);
