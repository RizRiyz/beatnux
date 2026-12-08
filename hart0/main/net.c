/* beat-hart0 M5: virtio-net over the Wi-Fi station; M7: and an access point.
 *
 * Linux sees a wireless card (device 2: our own virtio device, frames as
 * virtio-net's; beat-wlan makes it wlan0) and runs the IP stack and DHCP
 * itself; we only move frames and run the radio.  The radio is a station: what Linux
 * sends goes out with esp_wifi_internal_tx, what the station receives comes
 * in through its rx callback, waits in a short queue, and is copied into the
 * next receive buffer Linux has posted.  The frames carry the station's MAC,
 * which is the card's MAC.  The access point is a second card (device 4),
 * the same way, with the soft-AP's MAC; the radio then runs both (APSTA), and
 * the access point follows the station's channel while it is connected.
 *
 * The radio stays off until Linux asks (the wifi block of the link: scan,
 * connect, off).  Hart 0 stores nothing: no Wi-Fi NVS, no PHY calibration
 * data (sdkconfig.defaults), so no password lands in the flash behind Linux's
 * back (Linux saves one only if the user asks).  The password is copied out
 * of the link and wiped there; the driver keeps it in RAM for reconnects.
 *
 * Contexts: the wifi task owns the radio (commands, events); the virtio task
 * serves the queues; the driver's task calls rx_cb / rx_cb_ap.  They share
 * only each card's rxq and link flag, and the counters. */
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_eap_client.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_private/wifi.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "link.h"
#include "net.h"
#include "virtio.h"
#include "vring.h"

static struct beat_link *const L = (struct beat_link *)BEAT_SHARED_ADDR;

#define NET_F_MAC	(1u << 5)
#define NET_F_STATUS	(1u << 16)
#define NET_S_LINK_UP	1
#define NET_HDR		12		/* struct virtio_net_hdr_v1 */
#define FRAME_MAX	1518		/* Ethernet, with a VLAN tag */
#define RX_HELD		16		/* received frames waiting for Linux's buffers */
#define STATUS_DRIVER_OK 4
#define TRIES		3		/* a new connection: attempts before "failed" */
#define BACKOFF_MAX_S	30		/* a lost one: retried after 1, 2, 4 .. 30 s */

enum { N_CMD = 1, N_UP = 2, N_DOWN = 4, N_SCANNED = 8, N_RETRY = 16, N_AP = 32, N_AP_CLIENTS = 64,
       N_STA_START = 128 };

struct frame {
	void *buf;
	uint16_t len;
	void *eb;			/* the driver's buffer: give it back */
};

/* a card: the station (device 2) or the access point (device 4) */
struct nif {
	struct beat_vdev *v;
	unsigned vdev;			/* its link device number */
	wifi_interface_t ifx;
	QueueHandle_t rxq;
	struct frame next;		/* virtio task: out of rxq, waiting for a buffer */
	bool have_next;
	volatile bool link;		/* associated / started: frames flow */
	volatile unsigned int *rx, *tx, *rx_drop, *tx_drop;	/* the link's counters */
};

static struct nif s_sta, s_ap;
static TaskHandle_t s_wtask;
static esp_timer_handle_t s_retry;
static bool s_ap_want;			/* wifi task: the access point is asked for */
/* the AP runs (event task, in event order: a new config restarts it, and the
 * notification bits would lose the order of start, stop, start) */
static volatile bool s_ap_running;
/* the station is up (STA_START): a connect before it is lost without an
 * event (measured: a join on a cold radio stayed "connecting") */
static volatile bool s_sta_running;
static volatile uint32_t s_reason;
static bool s_started, s_want;		/* wifi task */
static unsigned s_tries, s_backoff;
static uint8_t s_txbuf[NET_HDR + FRAME_MAX];

/* ---- frames ---- */

static esp_err_t rx_frame(struct nif *n, void *buf, uint16_t len, void *eb)
{
	struct frame f = { buf, len, eb };

	if (!n->link || len > FRAME_MAX || xQueueSend(n->rxq, &f, 0) != pdTRUE) {
		esp_wifi_internal_free_rx_buffer(eb);
		(*n->rx_drop)++;
		return ESP_OK;
	}
	virtio_kick();
	return ESP_OK;
}

static esp_err_t rx_cb(void *buf, uint16_t len, void *eb)
{
	return rx_frame(&s_sta, buf, len, eb);
}

static esp_err_t rx_cb_ap(void *buf, uint16_t len, void *eb)
{
	return rx_frame(&s_ap, buf, len, eb);
}

static void drop_queued(struct nif *n)	/* (n->next is the virtio task's) */
{
	struct frame f;

	if (n->rxq)
		while (xQueueReceive(n->rxq, &f, 0) == pdTRUE)
			esp_wifi_internal_free_rx_buffer(f.eb);
}

static void drop_held(struct nif *n)
{
	if (n->have_next) {
		esp_wifi_internal_free_rx_buffer(n->next.eb);
		n->have_next = false;
	}
	drop_queued(n);
}

static void send(struct nif *n, const uint8_t *p, uint32_t len)
{
	/* the driver copies the frame; it says NO_MEM while its tx buffers are full */
	for (int i = 0; i < 20; i++) {
		esp_err_t e = esp_wifi_internal_tx(n->ifx, (void *)p, len);
		if (e == ESP_OK) {
			(*n->tx)++;
			return;
		}
		if (e != ESP_ERR_NO_MEM)
			break;
		vTaskDelay(1);
	}
	(*n->tx_drop)++;
}

/* Linux's frames: header + frame, device-readable, in one or more descriptors */
static bool serve_tx(struct nif *nf, struct beat_vq *q)
{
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
			if (!p || (d->flags & DESC_F_WRITE) || d->len > sizeof(s_txbuf) - n) {
				bad = true;
				break;
			}
			memcpy(s_txbuf + n, p, d->len);
			n += d->len;
			if (!(d->flags & DESC_F_NEXT))
				break;
		}
		if (!bad && n > NET_HDR + 14 && nf->link)
			send(nf, s_txbuf + NET_HDR, n - NET_HDR);
		else
			(*nf->tx_drop)++;
		put_used(&r, pos, head, 0);
		any = true;
	}
	return any;
}

/* One received frame into the buffer chain at head; the bytes written (0: it
 * did not fit, Linux drops the entry) */
static uint32_t put_frame(const struct ring *r, uint16_t head, const struct frame *f)
{
	uint8_t hdr[NET_HDR] = { 0 };
	hdr[10] = 1;			/* num_buffers */
	const uint8_t *src[2] = { hdr, f->buf };
	uint32_t left[2] = { NET_HDR, f->len }, done = 0;
	unsigned k = 0, hops = 0;

	for (uint16_t i = head; k < 2;) {
		if (i >= r->num || ++hops > r->num)
			return 0;
		const struct vdesc *d = &r->desc[i];
		uint8_t *p = ram(d->addr, d->len);
		if (!p || !(d->flags & DESC_F_WRITE))
			return 0;
		uint32_t room = d->len;
		while (room && k < 2) {
			uint32_t n = left[k] < room ? left[k] : room;
			memcpy(p, src[k], n);
			p += n;
			room -= n;
			src[k] += n;
			left[k] -= n;
			done += n;
			if (!left[k])
				k++;
		}
		if (k == 2)
			break;
		if (!(d->flags & DESC_F_NEXT))
			return 0;
		i = d->next;
	}
	return done;
}

static bool serve_rx(struct nif *nf, struct beat_vq *q)
{
	struct ring r;
	bool any = false;

	if (!ring_get(q, &r))
		return false;
	for (;;) {
		if (!nf->have_next) {
			if (xQueueReceive(nf->rxq, &nf->next, 0) != pdTRUE)
				break;
			nf->have_next = true;
		}
		uint16_t pos = r.used[1];
		if (r.avail[1] == pos)
			break;		/* no buffer yet: Linux notifies when it posts more */
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t head = r.avail[2 + pos % r.num];
		uint32_t n = put_frame(&r, head, &nf->next);
		esp_wifi_internal_free_rx_buffer(nf->next.eb);
		nf->have_next = false;
		if (n)
			(*nf->rx)++;
		else
			(*nf->rx_drop)++;
		put_used(&r, pos, head, n);
		any = true;
	}
	return any;
}

bool net_serve(struct beat_vdev *v, uint32_t notify)
{
	struct nif *n = v == s_ap.v ? &s_ap : &s_sta;

	(void)notify;
	if (!n->rxq)
		return false;
	if (!(v->status & STATUS_DRIVER_OK)) {
		drop_held(n);
		return false;
	}
	bool any = serve_tx(n, &v->vq[1]);
	any |= serve_rx(n, &v->vq[0]);
	return any;
}

/* ---- the radio (wifi task) ---- */

/* a card's config-change interrupt: the link changed, or (the station) the
 * wifi block did: beat-wlan reads it again */
static void news(struct nif *n)
{
	struct beat_vdev *v = n->v;

	if (!v)
		return;
	__atomic_fetch_add(&v->config_generation, 1, __ATOMIC_SEQ_CST);
	__atomic_fetch_or(&v->isr, 2u, __ATOMIC_SEQ_CST);	/* configuration change */
	link_ring_linux(BEAT_EV_VDEV(n->vdev));
}

static void set_state(int st)
{
	__atomic_store_n(&L->wifi.state, st, __ATOMIC_RELEASE);
	news(&s_sta);
}

static void set_link(struct nif *n, bool up)
{
	struct beat_vdev *v = n->v;

	if (!v)
		return;
	n->link = up;
	v->config[6] = up ? NET_S_LINK_UP : 0;
	v->config[7] = 0;
	news(n);
}

static void set_ap_state(int st)
{
	__atomic_store_n(&L->wifi.ap_state, st, __ATOMIC_RELEASE);
}

static void refresh_rssi(void)
{
	wifi_ap_record_t ap;

	if (s_sta.link && esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
		L->wifi.rssi = L->wifi.cur.rssi = ap.rssi;
	L->wifi.heap_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	uint32_t bit = 0;

	if (id == WIFI_EVENT_STA_CONNECTED) {
		bit = N_UP;
	} else if (id == WIFI_EVENT_STA_DISCONNECTED) {
		s_reason = ((wifi_event_sta_disconnected_t *)data)->reason;
		bit = N_DOWN;
	} else if (id == WIFI_EVENT_SCAN_DONE) {
		bit = N_SCANNED;
	} else if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_STOP) {
		s_sta_running = id == WIFI_EVENT_STA_START;
		bit = N_STA_START;
	} else if (id == WIFI_EVENT_AP_START || id == WIFI_EVENT_AP_STOP) {
		s_ap_running = id == WIFI_EVENT_AP_START;
		bit = N_AP;
	} else if (id == WIFI_EVENT_AP_STACONNECTED || id == WIFI_EVENT_AP_STADISCONNECTED) {
		bit = N_AP_CLIENTS;
	}
	if (bit)
		xTaskNotify(s_wtask, bit, eSetBits);
}

static void retry_cb(void *arg)
{
	xTaskNotify(s_wtask, N_RETRY, eSetBits);
}

static bool radio_on(void)
{
	static bool inited;

	if (s_started)
		return true;
	if (!inited) {
		esp_err_t e = esp_event_loop_create_default();
		if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
			return false;
		wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
		cfg.nvs_enable = 0;
		if (esp_wifi_init(&cfg) != ESP_OK)
			return false;
		esp_wifi_set_storage(WIFI_STORAGE_RAM);
		esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
		/* until Linux asks for one, the access point's config is a hidden one
		 * nobody can join (a random password): switching a running radio to
		 * APSTA starts the AP before its real config can be set, and the
		 * driver's default is an open network */
		esp_wifi_set_mode(WIFI_MODE_APSTA);
		wifi_config_t ac = { 0 };
		memcpy(ac.ap.ssid, "beatnux", 7);
		ac.ap.ssid_len = 7;
		ac.ap.ssid_hidden = 1;
		ac.ap.channel = 1;
		ac.ap.max_connection = 1;
		ac.ap.authmode = WIFI_AUTH_WPA2_PSK;
		esp_fill_random(ac.ap.password, 63);
		for (int i = 0; i < 63; i++)
			ac.ap.password[i] = 'a' + ac.ap.password[i] % 26;
		esp_wifi_set_config(WIFI_IF_AP, &ac);
		memset(&ac, 0, sizeof(ac));
		const esp_timer_create_args_t ta = { .callback = retry_cb, .name = "wifi-retry" };
		esp_timer_create(&ta, &s_retry);
		inited = true;
	}
	esp_wifi_set_mode(s_ap_want ? WIFI_MODE_APSTA : WIFI_MODE_STA);
	if (esp_wifi_start() != ESP_OK)
		return false;
	s_started = true;
	set_state(BEAT_WIFI_IDLE);
	refresh_rssi();
	return true;
}

static void radio_off(void)
{
	s_want = false;
	s_ap_want = false;
	if (s_retry)
		esp_timer_stop(s_retry);
	if (s_sta.link)
		set_link(&s_sta, false);
	if (s_ap.link)
		set_link(&s_ap, false);
	if (s_started) {
		esp_wifi_disconnect();
		esp_wifi_stop();
		s_started = false;
	}
	L->wifi.ap_clients = 0;
	set_state(BEAT_WIFI_OFF);
	set_ap_state(BEAT_AP_OFF);
}

static void wipe(volatile char *p, size_t n)
{
	while (n--)
		*p++ = 0;
}

/* An enterprise network's credentials, from the link into the supplicant
 * (which keeps its own copies).  Hart 0 has no clock, so certificates are
 * checked against the CA and the domain, not against their dates. */
static void eap_setup(struct beat_wifi *w)
{
	static const esp_eap_ttls_phase2_types p2[] = {
		[BEAT_EAP_P2_MSCHAPV2] = ESP_EAP_TTLS_PHASE2_MSCHAPV2,
		[BEAT_EAP_P2_PAP] = ESP_EAP_TTLS_PHASE2_PAP,
		[BEAT_EAP_P2_CHAP] = ESP_EAP_TTLS_PHASE2_CHAP,
		[BEAT_EAP_P2_MSCHAP] = ESP_EAP_TTLS_PHASE2_MSCHAP,
	};
	const char *id = w->eap_identity[0] ? w->eap_identity : w->eap_user;
	unsigned ca = w->ca_len < sizeof(w->ca) ? w->ca_len : 0;

	esp_eap_client_clear_identity();
	esp_eap_client_clear_username();
	esp_eap_client_clear_password();
	esp_eap_client_clear_ca_cert();
	esp_eap_client_set_identity((const unsigned char *)id, strnlen(id, sizeof(w->eap_identity)));
	esp_eap_client_set_username((const unsigned char *)w->eap_user, strnlen(w->eap_user, sizeof(w->eap_user)));
	esp_eap_client_set_password((const unsigned char *)w->eap_pass, strnlen(w->eap_pass, sizeof(w->eap_pass)));
	if (ca) {
		w->ca[ca] = 0;		/* PEM: the length counts the NUL */
		esp_eap_client_set_ca_cert((const unsigned char *)w->ca, ca + 1);
	}
	esp_eap_client_set_domain_name(w->eap_domain[0] ? w->eap_domain : NULL);
	esp_eap_client_set_disable_time_check(true);
	if (w->eap_method == BEAT_EAP_TTLS) {
		esp_eap_client_set_eap_methods(ESP_EAP_TYPE_TTLS);
		if (w->eap_phase2 < sizeof(p2) / sizeof(p2[0]) && w->eap_phase2)
			esp_eap_client_set_ttls_phase2_method(p2[w->eap_phase2]);
	} else {
		esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP);
	}
}

/* ---- the access point (wifi task) ---- */

static void ap_on(struct beat_wifi *w)
{
	wifi_config_t ac = { 0 };
	size_t sl = strnlen(w->ap_ssid, sizeof(w->ap_ssid) - 1);
	size_t pl = strnlen((const char *)w->ap_pass, sizeof(w->ap_pass) - 1);

	memcpy(ac.ap.ssid, w->ap_ssid, sl);
	ac.ap.ssid_len = sl;
	memcpy(ac.ap.password, (const char *)w->ap_pass, pl);
	wipe(w->ap_pass, sizeof(w->ap_pass));
	ac.ap.channel = w->ap_channel >= 1 && w->ap_channel <= 13 ? w->ap_channel : 6;
	ac.ap.max_connection = BEAT_AP_CLIENTS_MAX;
	ac.ap.authmode = pl ? WIFI_AUTH_WPA2_WPA3_PSK : WIFI_AUTH_OPEN;
	ac.ap.pmf_cfg.capable = true;
	ac.ap.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
	if (!sl || (pl && pl < 8)) {
		wipe((volatile char *)&ac, sizeof(ac));
		set_ap_state(BEAT_AP_FAILED);
		return;
	}
	s_ap_want = true;
	set_ap_state(BEAT_AP_STARTING);
	if (s_started)
		esp_wifi_set_mode(WIFI_MODE_APSTA);	/* (a running AP restarts with the new config) */
	if (!radio_on() || esp_wifi_set_config(WIFI_IF_AP, &ac) != ESP_OK) {
		wipe((volatile char *)&ac, sizeof(ac));
		s_ap_want = false;
		set_ap_state(BEAT_AP_FAILED);
		return;
	}
	wipe((volatile char *)&ac, sizeof(ac));
	esp_wifi_set_ps(WIFI_PS_NONE);
}

static void ap_off(void)
{
	s_ap_want = false;
	if (s_ap.link)
		set_link(&s_ap, false);
	if (s_started)
		esp_wifi_set_mode(WIFI_MODE_STA);	/* the station stays as it was */
	drop_queued(&s_ap);
	L->wifi.ap_clients = 0;
	set_ap_state(BEAT_AP_OFF);
}

/* the AP started or stopped: follow what it is now */
static void on_ap(void)
{
	if (s_ap_running && s_ap_want) {
		esp_wifi_internal_reg_rxcb(WIFI_IF_AP, rx_cb_ap);
		if (!s_ap.link)
			set_link(&s_ap, true);
		set_ap_state(BEAT_AP_ON);
		return;
	}
	if (s_ap.link)
		set_link(&s_ap, false);
	L->wifi.ap_clients = 0;
	if (L->wifi.ap_state != BEAT_AP_FAILED)
		set_ap_state(s_ap_want ? BEAT_AP_STARTING : BEAT_AP_OFF);
}

static void on_ap_clients(void)
{
	wifi_sta_list_t list;

	if (esp_wifi_ap_get_sta_list(&list) == ESP_OK)
		L->wifi.ap_clients = list.num;
}

static void do_cmd(void)
{
	struct beat_wifi *w = &L->wifi;
	uint32_t req = __atomic_exchange_n(&w->cmd, BEAT_WIFI_CMD_NONE, __ATOMIC_SEQ_CST);
	uint32_t cmd = req & 0xff;

	switch (cmd) {
	case BEAT_WIFI_CMD_SCAN:
		if (!radio_on()) {
			w->scans++;
			break;
		}
		if (w->state == BEAT_WIFI_IDLE || w->state == BEAT_WIFI_FAILED)
			set_state(BEAT_WIFI_SCANNING);
		if (esp_wifi_scan_start(NULL, false) != ESP_OK) {
			w->nscan = 0;
			w->scans++;		/* busy (connecting): an empty answer, not a hang */
			if (w->state == BEAT_WIFI_SCANNING)
				set_state(BEAT_WIFI_IDLE);
		}
		break;
	case BEAT_WIFI_CMD_CONNECT:
	case BEAT_WIFI_CMD_CONNECT_EAP: {
		bool eap = cmd == BEAT_WIFI_CMD_CONNECT_EAP;
		wifi_config_t wc = { 0 };
		memcpy(wc.sta.ssid, w->ssid, sizeof(wc.sta.ssid));
		if (eap)
			eap_setup(w);		/* copies the credentials into the supplicant */
		else
			memcpy(wc.sta.password, (const char *)w->pass, sizeof(wc.sta.password));
		wipe(w->pass, sizeof(w->pass));
		wipe(w->eap_pass, sizeof(w->eap_pass));
		wc.sta.pmf_cfg.capable = true;
		wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
		if (!radio_on()) {
			wipe((volatile char *)&wc, sizeof(wc));
			w->reason = 0;
			set_state(BEAT_WIFI_FAILED);
			break;
		}
		s_want = false;
		esp_timer_stop(s_retry);
		if (s_sta.link)
			set_link(&s_sta, false);	/* its "disconnected" then counts as a try */
		esp_wifi_disconnect();
		if (eap)
			esp_wifi_sta_enterprise_enable();
		else
			esp_wifi_sta_enterprise_disable();
		esp_wifi_set_config(WIFI_IF_STA, &wc);
		wipe((volatile char *)&wc, sizeof(wc));
		s_want = true;
		s_tries = 0;
		s_backoff = 0;
		set_state(BEAT_WIFI_CONNECTING);
		if (s_sta_running)
			esp_wifi_connect();	/* (otherwise at STA_START: on_sta_start) */
		break;
	}
	case BEAT_WIFI_CMD_OFF:
		radio_off();
		drop_queued(&s_sta);
		drop_queued(&s_ap);
		break;
	case BEAT_WIFI_CMD_DISCONNECT:	/* leave the network; the radio (and the AP) stay */
		s_want = false;
		if (s_retry)
			esp_timer_stop(s_retry);
		if (s_sta.link)
			set_link(&s_sta, false);
		if (s_started) {
			esp_wifi_disconnect();
			w->reason = 0;
			set_state(BEAT_WIFI_IDLE);
		}
		drop_queued(&s_sta);
		break;
	case BEAT_WIFI_CMD_AP_ON:
		ap_on(w);
		break;
	case BEAT_WIFI_CMD_AP_OFF:
		ap_off();
		break;
	}
	refresh_rssi();
	if (req >> 8) {			/* done: its state is set (beat-wlan waits for it) */
		__atomic_store_n(&w->cmd_done, req >> 8, __ATOMIC_RELEASE);
		news(&s_sta);
	}
}

static void on_up(void)
{
	/* awake: in modem sleep the station missed the access point's broadcasts
	 * (ARP requests: nobody could reach the board first) */
	struct beat_wifi_ap *c = &L->wifi.cur;
	wifi_ap_record_t ap;

	esp_wifi_set_ps(WIFI_PS_NONE);
	esp_wifi_internal_reg_rxcb(WIFI_IF_STA, rx_cb);
	if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {	/* (before "connected": beat-wlan reports it) */
		memset(c->ssid, 0, sizeof(c->ssid));
		memcpy(c->ssid, ap.ssid, sizeof(c->ssid) - 1);
		memcpy(c->bssid, ap.bssid, 6);
		c->rssi = ap.rssi;
		c->channel = ap.primary;
		c->auth = ap.authmode;
	}
	s_tries = 0;
	s_backoff = 0;
	set_link(&s_sta, true);
	refresh_rssi();
	set_state(BEAT_WIFI_CONNECTED);
}

/* The network refused the password: trying it again gets the same answer
 * (~7 s each); a new connection stops at once, "wrong password" */
static bool key_refused(uint32_t reason)
{
	return reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_AUTH_FAIL ||
	       reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
}

static void on_down(void)
{
	bool was = s_sta.link;

	if (was)
		set_link(&s_sta, false);
	L->wifi.reason = s_reason;
	if (!s_want) {
		if (s_started && L->wifi.state != BEAT_WIFI_FAILED)
			set_state(BEAT_WIFI_IDLE);
		return;
	}
	if (was || s_backoff) {
		/* a connection we had: keep trying, less and less often */
		s_backoff = s_backoff ? s_backoff * 2 : 1;
		if (s_backoff > BACKOFF_MAX_S)
			s_backoff = BACKOFF_MAX_S;
		set_state(BEAT_WIFI_CONNECTING);
		esp_timer_start_once(s_retry, (uint64_t)s_backoff * 1000000);
	} else if (++s_tries < TRIES && !key_refused(s_reason)) {
		esp_wifi_connect();
	} else {
		s_want = false;
		set_state(BEAT_WIFI_FAILED);
	}
}

/* The station came up: a join asked for while it was starting goes now */
static void on_sta_start(void)
{
	if (s_sta_running && s_want && L->wifi.state == BEAT_WIFI_CONNECTING && !s_sta.link)
		esp_wifi_connect();
}

static void on_scanned(void)
{
	struct beat_wifi *w = &L->wifi;
	uint16_t n = BEAT_WIFI_SCAN_MAX;
	wifi_ap_record_t *recs = calloc(n, sizeof(*recs));

	if (!recs || esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK)
		n = 0;
	for (unsigned i = 0; i < n; i++) {
		struct beat_wifi_ap *a = &w->scan[i];
		memset(a->ssid, 0, sizeof(a->ssid));
		memcpy(a->ssid, recs[i].ssid, sizeof(a->ssid) - 1);
		memcpy(a->bssid, recs[i].bssid, 6);
		a->rssi = recs[i].rssi;
		a->channel = recs[i].primary;
		a->auth = recs[i].authmode;
	}
	free(recs);
	if (!n)
		esp_wifi_clear_ap_list();
	w->nscan = n;
	__atomic_fetch_add(&w->scans, 1, __ATOMIC_RELEASE);
	if (w->state == BEAT_WIFI_SCANNING)
		set_state(BEAT_WIFI_IDLE);
	else
		news(&s_sta);
}

static void wifi_task(void *arg)
{
	for (;;) {
		uint32_t bits = 0;
		xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);
		if (bits & N_UP)
			on_up();
		if (bits & N_DOWN)
			on_down();
		if (bits & N_SCANNED)
			on_scanned();
		if (bits & N_AP)
			on_ap();
		if (bits & N_AP_CLIENTS)
			on_ap_clients();
		if (bits & N_STA_START)
			on_sta_start();
		if ((bits & N_RETRY) && s_want)
			esp_wifi_connect();
		if (bits & N_CMD)
			do_cmd();
	}
}

void net_wifi_kick(void)
{
	if (s_wtask)
		xTaskNotify(s_wtask, N_CMD, eSetBits);
}

void IRAM_ATTR net_wifi_kick_from_isr(BaseType_t *woken)
{
	if (s_wtask)
		xTaskNotifyFromISR(s_wtask, N_CMD, eSetBits, woken);
}

static void nif_init(struct nif *n, struct beat_vdev *v, unsigned vdev, wifi_interface_t ifx, esp_mac_type_t mt)
{
	uint8_t mac[6];

	n->v = v;
	n->vdev = vdev;
	n->ifx = ifx;
	esp_read_mac(mac, mt);
	memcpy(v->config, mac, 6);
	v->config[6] = v->config[7] = 0;	/* link down */
	v->features[0] = NET_F_MAC | NET_F_STATUS;
	v->features[1] = F_HI_VERSION_1;
	v->vq[0].num_max = VQ_NUM;		/* receive */
	v->vq[1].num_max = VQ_NUM;		/* transmit */
	n->rxq = xQueueCreate(RX_HELD, sizeof(struct frame));
}

void net_publish(struct beat_vdev *v, struct beat_vdev *ap)
{
	struct beat_wifi *w = &L->wifi;

	nif_init(&s_sta, v, NET_VDEV, WIFI_IF_STA, ESP_MAC_WIFI_STA);
	s_sta.rx = &w->rx, s_sta.tx = &w->tx, s_sta.rx_drop = &w->rx_drop, s_sta.tx_drop = &w->tx_drop;
	nif_init(&s_ap, ap, AP_VDEV, WIFI_IF_AP, ESP_MAC_WIFI_SOFTAP);
	s_ap.rx = &w->ap_rx, s_ap.tx = &w->ap_tx, s_ap.rx_drop = &w->ap_rx_drop, s_ap.tx_drop = &w->ap_tx_drop;
	w->state = BEAT_WIFI_OFF;
	w->ap_state = BEAT_AP_OFF;
	xTaskCreate(wifi_task, "wifi", 4096, NULL, 6, &s_wtask);
	__atomic_store_n(&v->device_id, BEAT_VIRTIO_ID_WLAN, __ATOMIC_RELEASE);
	__atomic_store_n(&ap->device_id, VIRTIO_ID_NET, __ATOMIC_RELEASE);
	ESP_LOGI("net", "wlan0: Wi-Fi station, ap0: access point (radio off until asked)");
}
