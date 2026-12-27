/* beat-hart0 M5: virtio-net over the Wi-Fi station (net.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "beat_link.h"

#define VIRTIO_ID_NET	1
#define NET_VDEV	2	/* the link's device 2: virtio@51000400 in the DT */
#define AP_VDEV		4	/* the access point: device 4, virtio@51000800 */

/* Fill both cards' registers (MAC, link down) and start the Wi-Fi task; the
 * radio stays off until Linux asks for a scan, a connection or the AP. */
void net_publish(struct beat_vdev *v, struct beat_vdev *ap);
/* Serve the queues (virtio task): send Linux's frames, hand it received ones.
 * True if a used entry was posted. */
bool net_serve(struct beat_vdev *v, uint32_t notify);
/* Linux rang BEAT_EV_WIFI (ISR) */
void net_wifi_kick_from_isr(BaseType_t *woken);
void net_wifi_kick(void);
/* the screen went dark / lit: Wi-Fi modem sleep while dark */
void net_screen_dark(bool dark);
