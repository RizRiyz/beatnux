/* beat-hart0: the chip's own USB port as a host for Linux (usbh.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

/* Start the task (off until Linux asks); call after link_init(). */
void usbh_init(void);
/* Linux rang BEAT_EV_USBH (link task / doorbell interrupt). */
void usbh_kick(void);
void usbh_kick_from_isr(BaseType_t *woken);
/* The host library holds the port (the USB keyboard can't have it). */
bool usbh_is_on(void);
/* The storage device's sectors (512 bytes), for virtio.c's disk BEAT_USBH_VDEV. */
bool usbh_disk_rw(bool write, uint64_t sector, uint8_t *buf, uint32_t len);
bool usbh_disk_sync(void);
