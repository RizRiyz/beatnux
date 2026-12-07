/* beat-hart0: the link to Linux (screen, keys); see include/beat_link.h. */
#pragma once
#include <stdint.h>

/* Set up the shared pool, the screen and the keyboard; call before hart 1 starts. */
void link_init(void);
/* Set BEAT_EV_* bits in Linux's pending word and ring its doorbell. */
void link_ring_linux(uint32_t ev);
