/* SPDX-License-Identifier: GPL-2.0 */
/* Beatnux: what beat-link offers the board's other drivers */
#ifndef BEAT_H
#define BEAT_H
#include <linux/types.h>

struct beat_link;

/* the link to hart 0 (beat_link.h), NULL until beat-link is up */
struct beat_link *beat_link_get(void);
/* ring hart 0's doorbell with BEAT_EV_* bits */
void beat_link_ring(u32 ev);

#endif
