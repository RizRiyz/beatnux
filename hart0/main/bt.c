/* beat-hart0 M7: virtio Bluetooth over the ESP-IDF controller (VHCI).
 *
 * Linux runs the whole Bluetooth host (hci0, BlueZ); we run only the
 * controller and move HCI packets.  Both sides use the H4 framing: one type
 * byte, then the packet.  Linux's commands, ACL and SCO data come in on the
 * transmit queue (vq 0); the controller's events and data go out on the
 * receive queue (vq 1), one packet per buffer Linux posts.
 *
 * The controller stays off until Linux sends its first packet (hci0 coming
 * up sends a Reset), then stays on.  Every packet from Linux is checked
 * (type, and the length its header gives) before the controller sees it: the
 * controller asserts on a malformed one, and root on Linux can send any.
 *
 * Contexts: the virtio task serves the queues; the bt task starts the
 * controller and feeds it; the controller's task calls host_recv.  They share
 * s_txq, s_rxq and the counters. */
#include <stdlib.h>
#include <string.h>
#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "bt.h"
#include "link.h"
#include "virtio.h"
#include "vring.h"

#define TAG		"bt"
#define STATUS_DRIVER_OK 4
#define PKT_MAX		1028		/* type + ACL header + 1021 (the BR/EDR buffer) */
#define RX_BUF		1000		/* what Linux posts (virtio_bt) */
#define HELD		32		/* packets waiting on either side */

enum { H4_CMD = 1, H4_ACL = 2, H4_SCO = 3, H4_EVT = 4 };

struct pkt {
	uint8_t *buf;
	uint16_t len;
};

static QueueHandle_t s_txq, s_rxq;	/* Linux -> controller, controller -> Linux */
static struct pkt s_next;		/* virtio task: out of s_rxq, waiting for a buffer */
static bool s_have_next;
static TaskHandle_t s_task;
static volatile bool s_on;
static volatile uint32_t s_tx, s_rx, s_tx_drop, s_rx_drop;

/* ---- controller -> Linux ---- */

#if UC_BT_CTRL_BR_EDR_IS_ENABLE
/* The S31 controller (ESP-IDF 6.1) runs Classic, but its LMP features page 0
 * has bit 37 "BR/EDR Not Supported" set, so Linux turns Classic off.  Clear
 * it in the two replies that carry page 0: Read Local Supported Features
 * (0x1003) and Read Local Extended Features (0x1004) for page 0.  (Measured:
 * byte 4 is 0xf8, and an Inquiry is accepted.) */
static void fix_features(uint8_t *p, uint16_t len)
{
	/* H4 event: 04 0e plen ncmd opcode(2) status params */
	if (len < 7 || p[0] != H4_EVT || p[1] != 0x0e || p[6] != 0)
		return;
	uint16_t op = p[4] | p[5] << 8;
	if (op == 0x1003 && len >= 15)
		p[7 + 4] &= ~0x20;
	else if (op == 0x1004 && len >= 17 && p[7] == 0)
		p[9 + 4] &= ~0x20;
}
#else
static void fix_features(uint8_t *p, uint16_t len) { (void)p; (void)len; }
#endif

static int host_recv(uint8_t *data, uint16_t len)
{
	struct pkt p = { NULL, len };

	if (len < 2 || len > RX_BUF || !(p.buf = malloc(len))) {
		s_rx_drop++;
		return 0;	/* taken: the controller frees its buffer either way */
	}
	memcpy(p.buf, data, len);
	fix_features(p.buf, len);
	if (xQueueSend(s_rxq, &p, 0) != pdTRUE) {
		free(p.buf);
		s_rx_drop++;
		return 0;
	}
	virtio_kick();
	return 0;
}

static void send_ready(void)
{
}

static const esp_vhci_host_callback_t s_cb = { send_ready, host_recv };

/* ---- Linux -> controller ---- */

/* A whole, well-formed H4 packet the controller accepts */
static bool valid(const uint8_t *p, uint32_t n)
{
	if (n < 4)
		return false;
	switch (p[0]) {
	case H4_CMD:	/* opcode(2) plen(1) */
		return n == 4u + p[3];
	case H4_ACL:	/* handle(2) dlen(2) */
		return n >= 5 && n == 5u + (p[3] | p[4] << 8);
	case H4_SCO:	/* handle(2) dlen(1) */
		return n == 4u + p[3];
	}
	return false;
}

static bool start(void)
{
	esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
	esp_err_t e = esp_bt_controller_init(&cfg);

	if (e == ESP_OK)
		e = esp_bt_controller_enable(BTDM_CONTROLLER_MODE_EFF);
	if (e == ESP_OK)
		e = esp_vhci_host_register_callback(&s_cb);
	if (e != ESP_OK) {
		ESP_LOGE(TAG, "controller: %s", esp_err_to_name(e));
		return false;
	}
	ESP_LOGI(TAG, "controller on (%u bytes free)", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
	return true;
}

static void bt_task(void *arg)
{
	struct pkt p;
	bool failed = false;

	for (;;) {
		xQueueReceive(s_txq, &p, portMAX_DELAY);
		if (!s_on && !failed) {
			s_on = start();
			failed = !s_on;
		}
		if (s_on) {
			esp_vhci_host_send_packet(p.buf, p.len);
			s_tx++;
		} else {
			s_tx_drop++;
		}
		free(p.buf);
	}
}

/* ---- the queues (virtio task) ---- */

/* Linux's packets: H4, device-readable, in one or more descriptors */
static bool serve_tx(struct beat_vq *q)
{
	static uint8_t buf[PKT_MAX];
	struct ring r;
	bool any = false;

	if (!ring_get(q, &r))
		return false;
	for (;;) {
		uint16_t pos = r.used[1];
		if (r.avail[1] == pos)
			break;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t head = r.avail[2 + pos % r.num];
		uint32_t n = 0;
		bool bad = false;
		unsigned hops = 0;
		for (uint16_t i = head;; i = r.desc[i].next) {
			if (i >= r.num || ++hops > r.num) {
				bad = true;
				break;
			}
			const struct vdesc *d = &r.desc[i];
			const uint8_t *p = ram(d->addr, d->len);
			if (!p || (d->flags & DESC_F_WRITE) || d->len > sizeof(buf) - n) {
				bad = true;
				break;
			}
			memcpy(buf + n, p, d->len);
			n += d->len;
			if (!(d->flags & DESC_F_NEXT))
				break;
		}
		struct pkt pk = { NULL, n };
		if (!bad && valid(buf, n) && (pk.buf = malloc(n))) {
			memcpy(pk.buf, buf, n);
			if (xQueueSend(s_txq, &pk, 0) != pdTRUE) {
				free(pk.buf);
				s_tx_drop++;
			}
		} else {
			s_tx_drop++;
		}
		put_used(&r, pos, head, 0);
		any = true;
	}
	return any;
}

/* One packet into the buffer at head (one device-writable descriptor of
 * RX_BUF bytes; 0: it did not fit) */
static uint32_t put_pkt(const struct ring *r, uint16_t head, const struct pkt *p)
{
	if (head >= r->num)
		return 0;
	const struct vdesc *d = &r->desc[head];
	uint8_t *dst = ram(d->addr, d->len);
	if (!dst || !(d->flags & DESC_F_WRITE) || d->len < p->len)
		return 0;
	memcpy(dst, p->buf, p->len);
	return p->len;
}

static bool serve_rx(struct beat_vq *q)
{
	struct ring r;
	bool any = false;

	if (!ring_get(q, &r))
		return false;
	for (;;) {
		if (!s_have_next) {
			if (xQueueReceive(s_rxq, &s_next, 0) != pdTRUE)
				break;
			s_have_next = true;
		}
		uint16_t pos = r.used[1];
		if (r.avail[1] == pos)
			break;		/* no buffer yet: Linux notifies when it posts more */
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t head = r.avail[2 + pos % r.num];
		uint32_t n = put_pkt(&r, head, &s_next);
		free(s_next.buf);
		s_have_next = false;
		if (n)
			s_rx++;
		else
			s_rx_drop++;
		put_used(&r, pos, head, n);
		any = true;
	}
	return any;
}

static void drop_held(void)
{
	struct pkt p;

	if (s_have_next) {
		free(s_next.buf);
		s_have_next = false;
	}
	while (xQueueReceive(s_rxq, &p, 0) == pdTRUE)
		free(p.buf);
}

bool bt_serve(struct beat_vdev *v, uint32_t notify)
{
	(void)notify;
	if (!(v->status & STATUS_DRIVER_OK)) {
		drop_held();
		return false;
	}
	bool any = serve_tx(&v->vq[0]);
	any |= serve_rx(&v->vq[1]);
	return any;
}

void bt_publish(struct beat_vdev *v)
{
	memset(v->config, 0, sizeof(v->config));	/* type 0: primary controller */
	v->features[0] = 0;				/* no vendor extensions */
	v->features[1] = F_HI_VERSION_1;
	v->vq[0].num_max = VQ_NUM;			/* transmit */
	v->vq[1].num_max = VQ_NUM;			/* receive */
	s_txq = xQueueCreate(HELD, sizeof(struct pkt));
	s_rxq = xQueueCreate(HELD, sizeof(struct pkt));
	xTaskCreate(bt_task, "bt", 4096, NULL, 7, &s_task);
	__atomic_store_n(&v->device_id, VIRTIO_ID_BT, __ATOMIC_RELEASE);
	ESP_LOGI(TAG, "hci0: Bluetooth controller (off until Linux uses it)");
}
