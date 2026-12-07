/* beat-hart0 M7: virtio Bluetooth over the controller's VHCI (bt.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "beat_link.h"

#define VIRTIO_ID_BT	40	/* include/uapi/linux/virtio_ids.h */
#define BT_VDEV		3	/* the link's device 3: virtio@51000600 in the DT */

/* Fill the device registers and start the bt task; the controller stays off
 * until Linux sends its first packet. */
void bt_publish(struct beat_vdev *v);
/* Serve the queues (virtio task).  True if a used entry was posted. */
bool bt_serve(struct beat_vdev *v, uint32_t notify);
