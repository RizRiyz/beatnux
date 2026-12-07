/* beat-hart0: what the virtio devices share: split-ring layout and the check
 * that a buffer address from Linux lies in Linux's RAM. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "beat_layout.h"
#include "beat_link.h"

#define F_HI_VERSION_1		(1u << 0)	/* feature bit 32 */
#define DESC_F_NEXT		1
#define DESC_F_WRITE		2
#define VQ_NUM			32		/* ring entries we offer */

struct vdesc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags, next;
};

struct vused {
	uint32_t id, len;
};

static inline bool vr_in(uint64_t a, uint32_t len, uint32_t lo, uint32_t hi)
{
	return a >= lo && a <= hi && len <= hi - a;
}

/* Linux's RAM only (the PSRAM but the shared pool and OpenSBI, beat_layout.h):
 * a buffer address from Linux must not reach hart 0's own memory or the firmware */
static inline void *ram(uint64_t a, uint32_t len)
{
	if (vr_in(a, len, BEAT_PSRAM_BASE, BEAT_SHARED_ADDR) ||
	    vr_in(a, len, BEAT_SHARED_ADDR + BEAT_SHARED_SIZE, BEAT_SBI_ADDR) ||
	    vr_in(a, len, BEAT_SBI_ADDR + BEAT_SBI_SIZE, BEAT_PSRAM_BASE + BEAT_PSRAM_SIZE))
		return (void *)(uintptr_t)a;
	return NULL;
}

/* A queue's rings, checked to lie in Linux's RAM */
struct ring {
	const struct vdesc *desc;
	volatile uint16_t *avail, *used;
	struct vused *ue;
	unsigned num;
};

static inline bool ring_get(struct beat_vq *q, struct ring *r)
{
	r->num = q->num;
	if (!q->ready || !r->num || r->num > VQ_NUM)
		return false;
	r->desc = ram(q->desc[0], r->num * sizeof(struct vdesc));
	r->avail = ram(q->avail[0], 4 + 2 * r->num);
	r->used = ram(q->used[0], 4 + sizeof(struct vused) * r->num);
	if (!r->desc || !r->avail || !r->used)
		return false;
	r->ue = (struct vused *)(r->used + 2);
	return true;
}

/* Post a used entry at used index pos (the chain at head, len bytes written) */
static inline void put_used(struct ring *r, uint16_t pos, uint16_t head, uint32_t len)
{
	r->ue[pos % r->num].id = head;
	r->ue[pos % r->num].len = len;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	r->used[1] = pos + 1;
}
