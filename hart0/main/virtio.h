/* beat-hart0: the virtio devices Linux sees (disks); see include/beat_link.h. */
#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"

/* Pick the disks (SD images win over the flash root) and fill the link's
 * device registers; call after link_init() and before hart 1 starts. */
void virtio_init(void);
/* A device was notified or changed status: serve it (task context / ISR). */
void virtio_kick(void);
void virtio_kick_from_isr(BaseType_t *woken);
/* Before a reset: what was written to the card is on it. */
void virtio_sync(void);
/* The USB host's storage device came (its sectors) or went (0). */
void virtio_usb_disk(uint64_t sectors);
