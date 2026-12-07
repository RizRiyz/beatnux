/* beat-hart0 M8: the J7 header for Linux: virtio GPIO and virtio I2C (io.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "beat_link.h"

#define VIRTIO_ID_I2C	34	/* include/uapi/linux/virtio_ids.h: VIRTIO_ID_I2C_ADAPTER */
#define VIRTIO_ID_GPIO	41
#define GPIO_VDEV	5	/* the link's device 5: virtio@51000a00 in the DT */
#define I2C_VDEV	6	/* device 6: virtio@51000c00 */

/* Fill the two devices' registers (the pins are not touched until Linux
 * asks for them). */
void io_publish(struct beat_vdev *gpio, struct beat_vdev *i2c);
/* Serve a device's queues (virtio task).  True if a used entry was posted. */
bool gpio_serve(struct beat_vdev *v);
bool i2c_serve(struct beat_vdev *v);
