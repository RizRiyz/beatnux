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
 * only each card's rxq and link flag, the counters, and what the virtio task
 * learns for the announcements (under s_ann_mux). */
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
#define JOIN_SILENT_S	20		/* a join with no answer this long is started again */

enum { N_CMD = 1, N_UP = 2, N_DOWN = 4, N_SCANNED = 8, N_RETRY = 16, N_AP = 32, N_AP_CLIENTS = 64,
       N_STA_START = 128, N_DARK = 256, N_ANNOUNCE = 512, N_JOIN_SILENT = 1024 };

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
static esp_timer_handle_t s_retry, s_join;
static bool s_join_at_start;		/* wifi task: a join waits for STA_START */
static bool s_leaving;			/* wifi task: our own disconnect's event is still to come */
static bool s_hnp_tried, s_eap;		/* wifi task: this join's WPA3 fallback (on_down) */
static bool s_ap_want;			/* wifi task: the access point is asked for */
/* the AP runs (event task, in event order: a new config restarts it, and the
 * notification bits would lose the order of start, stop, start) */
static volatile bool s_ap_running;
/* the station is up (STA_START): a connect before it is lost without an
 * event (measured: a join on a cold radio stayed "connecting") */
static volatile bool s_sta_running;
static volatile uint32_t s_reason;
static bool s_started, s_want;		/* wifi task */
static volatile bool s_dark;		/* the screen is dark (link task) */
static void apply_ps(void);
static void snoop(const uint8_t *f, uint32_t len);
static unsigned s_tries, s_backoff;
/* the announcements while the radio sleeps (announce()) */
#define ANN_S		15		/* a gratuitous ARP this often */
#define MDNS_EVERY	4		/* and the mDNS announcement every 4th time (60 s) */
#define MDNS_MAX	600
static esp_timer_handle_t s_ann;
static unsigned s_ann_n;		/* wifi task */
static portMUX_TYPE s_ann_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_ip[4], s_mac[6];	/* the station's address, as Linux uses it */
static bool s_have_ip;
static uint8_t s_mdns[MDNS_MAX];	/* mdnsd's last announcement, the whole frame */
static uint16_t s_mdns_len;
#define IP6_MAX		3		/* IPv6 addresses (link-local, global..) */
static uint8_t s_ip6[IP6_MAX][16];
static unsigned s_nip6;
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
		if (!bad && n > NET_HDR + 14 && nf->link) {
			if (nf == &s_sta)
				snoop(s_txbuf + NET_HDR, n - NET_HDR);
			send(nf, s_txbuf + NET_HDR, n - NET_HDR);
		}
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

static void announce_cb(void *arg)
{
	xTaskNotify(s_wtask, N_ANNOUNCE, eSetBits);
}

static void join_silent_cb(void *arg)
{
	xTaskNotify(s_wtask, N_JOIN_SILENT, eSetBits);
}

/* Every join goes through here.  The driver answers one with "connected" or
 * "disconnected"; measured, it sometimes says neither (a second connect while
 * one was going on was refused, "sta is connecting", and the first never
 * finished), and the board stayed "connecting" for good, a lost network never
 * found again.  So a join that stays silent is ended (its "disconnected" then
 * goes the usual way: another try, or the backoff). */
static void join(void)
{
	esp_wifi_connect();
	if (s_join) {
		esp_timer_stop(s_join);
		esp_timer_start_once(s_join, (uint64_t)JOIN_SILENT_S * 1000000);
	}
}

static void join_answered(void)
{
	if (s_join)
		esp_timer_stop(s_join);
}

static void on_join_silent(void)
{
	if (!s_want || s_sta.link)
		return;
	ESP_LOGW("net", "the join had no answer in %d s: again", JOIN_SILENT_S);
	esp_wifi_disconnect();
	if (s_join)	/* (and if even that stays silent, again later) */
		esp_timer_start_once(s_join, (uint64_t)JOIN_SILENT_S * 1000000);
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
		const esp_timer_create_args_t tn = { .callback = announce_cb, .name = "wifi-announce" };
		esp_timer_create(&tn, &s_ann);
		const esp_timer_create_args_t tj = { .callback = join_silent_cb, .name = "wifi-join" };
		esp_timer_create(&tj, &s_join);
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
	join_answered();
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
	apply_ps();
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
	apply_ps();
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
		join_answered();
		if (s_sta.link)
			set_link(&s_sta, false);
		/* leaving the one before: its "disconnected" (reason 8 or 36) comes
		 * after the new join started, and is not that join's answer */
		s_leaving = esp_wifi_disconnect() == ESP_OK;
		if (eap)
			esp_wifi_sta_enterprise_enable();
		else
			esp_wifi_sta_enterprise_disable();
		esp_wifi_set_config(WIFI_IF_STA, &wc);
		wipe((volatile char *)&wc, sizeof(wc));
		s_want = true;
		s_tries = 0;
		s_backoff = 0;
		s_hnp_tried = false;
		s_eap = eap;
		set_state(BEAT_WIFI_CONNECTING);
		s_join_at_start = !s_sta_running;
		if (s_sta_running)
			join();		/* (otherwise at STA_START: on_sta_start) */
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
		join_answered();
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

/* Modem sleep (the radio wakes for the access point's beacons) only while the
 * screen is dark: lit, answers come at once; dark, the battery matters more
 * than a ping's 100-300 ms.  Not with the AP on (its clients need it awake). */
static bool sleeping(void)
{
	return s_sta.link && s_dark && !s_ap_running && !s_ap_want;
}

static void apply_ps(void)
{
	if (s_sta.link && !s_ap_running && !s_ap_want)
		esp_wifi_set_ps(s_dark ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
	if (!s_ann)
		return;
	if (sleeping() && !esp_timer_is_active(s_ann)) {
		s_ann_n = 1;		/* the first mDNS one a minute in: the caches are fresh */
		esp_timer_start_periodic(s_ann, (uint64_t)ANN_S * 1000000);
	} else if (!sleeping() && esp_timer_is_active(s_ann)) {
		esp_timer_stop(s_ann);
	}
}

/* ---- saying where the board is, while it sleeps ----
 * In modem sleep the radio misses most broadcasts and multicasts (measured,
 * screen dark: 1-2 of 20 broadcasts came in, every unicast did; a longer
 * wait for broadcast data after the beacon changed nothing).  Whoever knows
 * the board still reaches it, but nobody can look it up: an ARP request
 * ("who has 192.168.1.10?") or an mDNS query (beatnux.local) goes unanswered
 * once the other side's cache runs out.  IPv6 is the same (neighbor
 * solicitations are multicast), and a Mac tries beatnux.local's IPv6 first:
 * ssh waited out each IPv6 address before trying IPv4.  So while it sleeps
 * the board says where it is itself: a gratuitous ARP and an unsolicited
 * neighbor advertisement per IPv6 address every ANN_S seconds, and every
 * MDNS_EVERY-th time Linux's own last mDNS announcement again (mdnsd's
 * address record lives 120 s).  All learned from Linux's frames: the
 * addresses from what it sends, the announcement from mdnsd's answers. */
static uint16_t be16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

/* an mDNS answer worth repeating: every record alive (never a goodbye), one
 * of them the A record of the sender's address */
static bool mdns_ours(const uint8_t *d, uint32_t n, const uint8_t *ip)
{
	if (n < 12 || !(d[2] & 0x80))
		return false;
	unsigned qd = be16(d + 4), all = qd + be16(d + 6) + be16(d + 8) + be16(d + 10);
	uint32_t i = 12;
	bool a = false;

	for (unsigned k = 0; k < all; k++) {
		for (;;) {			/* the name: labels, ended by 0 or a pointer */
			if (i >= n)
				return false;
			uint8_t l = d[i];
			if (l >= 0xc0) {
				i += 2;
				break;
			}
			if (l > 63)
				return false;
			i += 1 + l;
			if (!l)
				break;
		}
		if (k < qd) {
			i += 4;
			continue;
		}
		if (i + 10 > n)
			return false;
		uint16_t type = be16(d + i), rdl = be16(d + i + 8);
		bool alive = d[i + 4] | d[i + 5] | d[i + 6] | d[i + 7];
		i += 10;
		if (!alive || i + rdl > n)
			return false;
		if (type == 1 && rdl == 4 && !memcmp(d + i, ip, 4))
			a = true;
		i += rdl;
	}
	return a;
}

/* virtio task: an IPv6 frame Linux sends; its source address, kept */
static void snoop6(const uint8_t *f, uint32_t len)
{
	static const uint8_t none[16];
	const uint8_t *src = f + 22;
	unsigned i;

	if (len < 54 || src[0] == 0xff || !memcmp(src, none, 16))
		return;
	for (i = 0; i < s_nip6; i++)
		if (!memcmp(s_ip6[i], src, 16))
			return;
	taskENTER_CRITICAL(&s_ann_mux);
	if (s_nip6 == IP6_MAX) {		/* the oldest goes */
		memmove(s_ip6[0], s_ip6[1], sizeof(s_ip6) - 16);
		s_nip6--;
	}
	memcpy(s_ip6[s_nip6++], src, 16);
	memcpy(s_mac, f + 6, 6);
	taskEXIT_CRITICAL(&s_ann_mux);
}

/* virtio task: a frame Linux sends out of the station */
static void snoop(const uint8_t *f, uint32_t len)
{
	static const uint8_t mdns_group[4] = { 224, 0, 0, 251 };

	if (len >= 14 && f[12] == 0x86 && f[13] == 0xdd) {
		snoop6(f, len);
		return;
	}
	if (len < 34 || f[12] != 0x08 || f[13] != 0x00 || (f[14] >> 4) != 4)
		return;
	const uint8_t *ip = f + 14, *src = ip + 12;
	uint32_t ihl = (ip[0] & 15) * 4u;
	if (!src[0] || src[0] == 127 || src[0] >= 224)	/* 0.0.0.0: DHCP asking */
		return;
	bool mdns = len <= MDNS_MAX && ihl >= 20 && len >= 14 + ihl + 8 && ip[9] == 17 &&
		    !memcmp(ip + 16, mdns_group, 4) && be16(ip + ihl) == 5353 &&
		    be16(ip + ihl + 2) == 5353 && mdns_ours(ip + ihl + 8, len - 14 - ihl - 8, src);
	if (!mdns && s_have_ip && !memcmp(s_ip, src, 4))
		return;
	taskENTER_CRITICAL(&s_ann_mux);
	if (!s_have_ip || memcmp(s_ip, src, 4)) {	/* a new address: the old announcement goes */
		memcpy(s_ip, src, 4);
		memcpy(s_mac, f + 6, 6);
		s_have_ip = true;
		s_mdns_len = 0;
	}
	if (mdns) {
		memcpy(s_mdns, f, len);
		s_mdns_len = (uint16_t)len;
	}
	taskEXIT_CRITICAL(&s_ann_mux);
}

static void forget_address(void)
{
	taskENTER_CRITICAL(&s_ann_mux);
	s_have_ip = false;
	s_mdns_len = 0;
	s_nip6 = 0;
	taskEXIT_CRITICAL(&s_ann_mux);
}

/* an unsolicited neighbor advertisement for ip6 (RFC 4861 7.2.6): to all
 * nodes, override set, our MAC as the target's link-layer address */
static void advertise6(const uint8_t *ip6, const uint8_t *mac)
{
	static const uint8_t all_nodes[16] = { 0xff, 2, [15] = 1 };
	uint8_t f[86] = { 0x33, 0x33, 0, 0, 0, 1 };
	uint8_t *ip = f + 14, *icmp = ip + 40;
	uint32_t sum = 32 + 58;			/* the pseudo-header's length and next header */

	memcpy(f + 6, mac, 6);
	f[12] = 0x86;
	f[13] = 0xdd;
	ip[0] = 0x60;
	ip[5] = 32;				/* payload length */
	ip[6] = 58;				/* ICMPv6 */
	ip[7] = 255;				/* hop limit: receivers check it */
	memcpy(ip + 8, ip6, 16);
	memcpy(ip + 24, all_nodes, 16);
	icmp[0] = 136;				/* neighbor advertisement */
	icmp[4] = 0x20;				/* override */
	memcpy(icmp + 8, ip6, 16);
	icmp[24] = 2;				/* target link-layer address */
	icmp[25] = 1;
	memcpy(icmp + 26, mac, 6);
	for (int i = 8; i < 40; i += 2)		/* source and destination */
		sum += be16(ip + i);
	for (int i = 0; i < 32; i += 2)
		sum += be16(icmp + i);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	sum = ~sum & 0xffff;
	icmp[2] = sum >> 8;
	icmp[3] = sum & 0xff;
	esp_wifi_internal_tx(WIFI_IF_STA, f, sizeof(f));
}

/* wifi task, every ANN_S seconds while sleeping */
static void announce(void)
{
	static uint8_t m[MDNS_MAX];
	uint8_t arp[42], ip[4], mac[6], ip6[IP6_MAX][16];
	uint16_t ml = 0;
	unsigned n6;
	bool have;

	if (!sleeping()) {
		esp_timer_stop(s_ann);
		return;
	}
	bool with_mdns = s_ann_n++ % MDNS_EVERY == 0;
	taskENTER_CRITICAL(&s_ann_mux);
	have = s_have_ip;
	memcpy(ip, s_ip, 4);
	memcpy(mac, s_mac, 6);
	n6 = s_nip6;
	memcpy(ip6, s_ip6, sizeof(ip6));
	if (with_mdns) {
		ml = s_mdns_len;
		memcpy(m, s_mdns, ml);
	}
	taskEXIT_CRITICAL(&s_ann_mux);
	for (unsigned i = 0; i < n6; i++)
		advertise6(ip6[i], mac);
	if (!have)
		return;
	/* who has <ip>? tell <ip>: everyone who hears it notes the board's MAC */
	static const uint8_t arp_hdr[8] = { 0, 1, 8, 0, 6, 4, 0, 1 };
	memset(arp, 0xff, 6);
	memcpy(arp + 6, mac, 6);
	arp[12] = 0x08;
	arp[13] = 0x06;
	memcpy(arp + 14, arp_hdr, 8);
	memcpy(arp + 22, mac, 6);
	memcpy(arp + 28, ip, 4);
	memset(arp + 32, 0, 6);
	memcpy(arp + 38, ip, 4);
	esp_wifi_internal_tx(WIFI_IF_STA, arp, sizeof(arp));
	if (ml)
		esp_wifi_internal_tx(WIFI_IF_STA, m, ml);
}

static void on_up(void)
{
	/* awake: in modem sleep the station missed the access point's broadcasts
	 * (ARP requests: nobody could reach the board first) */
	struct beat_wifi_ap *c = &L->wifi.cur;
	wifi_ap_record_t ap;

	join_answered();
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
	if (s_backoff)
		ESP_LOGW("net", "back on the network");
	s_tries = 0;
	s_backoff = 0;
	set_link(&s_sta, true);
	apply_ps();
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

	if (s_leaving && !was && (s_reason == WIFI_REASON_ASSOC_LEAVE || s_reason == WIFI_REASON_STA_LEAVING)) {
		s_leaving = false;	/* our own leaving: the join goes on */
		return;
	}
	s_leaving = false;
	join_answered();
	if (was) {
		set_link(&s_sta, false);
		forget_address();
		ESP_LOGW("net", "lost the network (reason %u)%s", (unsigned)s_reason, s_dark ? ", screen dark" : "");
	} else if (s_want) {
		ESP_LOGW("net", "the join failed (reason %u, try %u)", (unsigned)s_reason, s_tries + 1);
	}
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
	} else if (key_refused(s_reason) && !s_hnp_tried && !s_eap) {
		/* WPA3's handshake (SAE) derives the password's element by hash-to-element
		 * when the network offers it: measured, a phone's hotspot (WPA2/WPA3)
		 * never finished that one with the right password (204 every time), and
		 * took the older hunt-and-peck at once.  So a refused password gets one
		 * more try that way before it counts as wrong. */
		wifi_config_t wc;
		s_hnp_tried = true;
		if (esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK) {
			wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_HUNT_AND_PECK;
			esp_wifi_set_config(WIFI_IF_STA, &wc);
			wipe((volatile char *)&wc, sizeof(wc));
			ESP_LOGW("net", "the password was refused: once more with WPA3's hunt-and-peck");
			join();
		} else {
			s_want = false;
			set_state(BEAT_WIFI_FAILED);
		}
	} else if (++s_tries < TRIES && !key_refused(s_reason)) {
		join();
	} else {
		s_want = false;
		set_state(BEAT_WIFI_FAILED);
	}
}

/* The station came up: a join asked for while it was starting goes now */
static void on_sta_start(void)
{
	/* (only if the join could not go yet: a second connect is refused, and the
	 * first then never finished) */
	if (s_sta_running && s_want && s_join_at_start && L->wifi.state == BEAT_WIFI_CONNECTING && !s_sta.link) {
		s_join_at_start = false;
		join();
	}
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
		if ((bits & (N_UP | N_DOWN)) == (N_UP | N_DOWN)) {
			/* both came: which happened last is lost, so ask the driver */
			wifi_ap_record_t ap;
			bits &= ~(N_UP | N_DOWN);
			bits |= esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? N_UP : N_DOWN;
		}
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
			join();
		if (bits & N_JOIN_SILENT)
			on_join_silent();
		if (bits & N_CMD)
			do_cmd();
		if (bits & N_DARK)
			apply_ps();
		if (bits & N_ANNOUNCE)
			announce();
	}
}

void net_wifi_kick(void)
{
	if (s_wtask)
		xTaskNotify(s_wtask, N_CMD, eSetBits);
}

void net_screen_dark(bool dark)
{
	s_dark = dark;
	if (s_wtask)
		xTaskNotify(s_wtask, N_DARK, eSetBits);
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
