// SPDX-License-Identifier: GPL-2.0
/*
 * beat-wlan: hart 0's Wi-Fi station as a standard wireless card, wlan0.
 *
 * Hart 0 runs the radio and its 802.11 stack (ESP-IDF's Wi-Fi driver, with
 * the WPA2/WPA3 handshakes); Linux sees a "full MAC" card: it asks for a
 * scan, a connection or a disconnection (cfg80211: nl80211, so iw, scripts
 * and Settings all use the kernel's own Wi-Fi interface), and the card does
 * it.  Frames are Ethernet frames, both ways.
 *
 * Two halves:
 *  - the frames: a virtio device of our own (BEAT_VIRTIO_ID_WLAN, beat_link.h)
 *    with virtio-net's queues and header, queue 0 receive and 1 transmit;
 *  - the control: the wifi block of the link (beat_link.h).  Requests go in
 *    wifi.cmd, numbered; hart 0 says it did one in wifi.cmd_done, and rings a
 *    config change on the device after each change (state, a scan, the link).
 *
 * A connection hart 0 had and lost is retried by hart 0 (1, 2, 4 .. 30 s):
 * meanwhile wlan0 stays associated for cfg80211 with no carrier, the way
 * cards that roam by themselves do.  A connection made by the wifi sysfs file
 * (an enterprise network, beat-wifi connect-eap) is reported when it comes up.
 *
 * Locking: cfg80211 calls the ops with the wiphy mutex held, and the work
 * (bw_news) runs under it too, so the state below is the wiphy's.  The rx
 * queue is NAPI's; the tx queue is under the netdev's tx lock.
 */
#include <linux/etherdevice.h>
#include <linux/hex.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_net.h>
#include <net/cfg80211.h>

#include "beat_link.h"
#include "beat.h"

#define BW_HDR		sizeof(struct virtio_net_hdr_v1)
#define BW_FRAME	1518			/* Ethernet, with a VLAN tag */
#define BW_BUF		(BW_HDR + BW_FRAME)
#define BW_SCAN_S	12			/* a scan that takes longer was lost */
#define BW_JOIN_S	45			/* hart 0 tries 3 times, ~10 s each */

struct bw {
	struct beat_link *link;
	struct virtio_device *vdev;
	struct virtqueue *rvq, *svq;
	struct net_device *dev;
	struct wireless_dev wdev;
	struct napi_struct napi;
	struct wiphy_delayed_work news;

	/* the wiphy's (its mutex) */
	unsigned int seq;			/* the last request's number */
	struct cfg80211_scan_request *scan_req;
	unsigned int scans_seen;
	unsigned long scan_until, join_until;
	bool joining;				/* connect() asked; no result yet */
	bool joined;				/* cfg80211 has it connected */
	bool secured;
	u8 bssid[ETH_ALEN];			/* the access point joined */
};

static struct bw *bw_of(struct net_device *dev)
{
	return *(struct bw **)netdev_priv(dev);
}

/* ---- the radio: channels and rates (2.4 GHz, 802.11b/g/n, one stream) ---- */

#define BW_CHAN(n) { .band = NL80211_BAND_2GHZ, .hw_value = (n), .max_power = 20, \
		     .center_freq = (n) == 14 ? 2484 : 2407 + 5 * (n) }
static struct ieee80211_channel bw_channels[] = {
	BW_CHAN(1), BW_CHAN(2), BW_CHAN(3), BW_CHAN(4), BW_CHAN(5), BW_CHAN(6), BW_CHAN(7),
	BW_CHAN(8), BW_CHAN(9), BW_CHAN(10), BW_CHAN(11), BW_CHAN(12), BW_CHAN(13), BW_CHAN(14),
};

static struct ieee80211_rate bw_rates[] = {
	{ .bitrate = 10 }, { .bitrate = 20 }, { .bitrate = 55 }, { .bitrate = 110 },
	{ .bitrate = 60 }, { .bitrate = 90 }, { .bitrate = 120 }, { .bitrate = 180 },
	{ .bitrate = 240 }, { .bitrate = 360 }, { .bitrate = 480 }, { .bitrate = 540 },
};

static struct ieee80211_supported_band bw_band = {
	.band = NL80211_BAND_2GHZ,
	.channels = bw_channels,
	.n_channels = ARRAY_SIZE(bw_channels),
	.bitrates = bw_rates,
	.n_bitrates = ARRAY_SIZE(bw_rates),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 | IEEE80211_HT_CAP_SGI_20 |
		       IEEE80211_HT_CAP_SGI_40,
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.mcs = { .rx_mask = { 0xff }, .tx_params = IEEE80211_HT_MCS_TX_DEFINED },
	},
};

static const u32 bw_ciphers[] = {
	WLAN_CIPHER_SUITE_TKIP, WLAN_CIPHER_SUITE_CCMP, WLAN_CIPHER_SUITE_AES_CMAC,
	WLAN_CIPHER_SUITE_GCMP, WLAN_CIPHER_SUITE_GCMP_256, WLAN_CIPHER_SUITE_BIP_GMAC_256,
};

/* ---- requests to hart 0 ---- */

/* one request (BEAT_WIFI_CMD_*), numbered; with the wiphy mutex held */
static void bw_cmd(struct bw *bw, unsigned int op)
{
	struct beat_wifi *w = &bw->link->wifi;
	int i;

	/* one slot: wait (briefly) for hart 0 to take the one before */
	for (i = 0; i < 50 && READ_ONCE(w->cmd); i++)
		usleep_range(2000, 4000);
	bw->seq = (bw->seq + 1) & 0xffffff;
	if (!bw->seq)
		bw->seq = 1;
	smp_wmb();			/* ssid, pass before the request */
	WRITE_ONCE(w->cmd, BEAT_WIFI_CMD(op, bw->seq));
	beat_link_ring(BEAT_EV_WIFI);
}

/* hart 0 did the last request: the state is the new one */
static bool bw_settled(struct bw *bw)
{
	return smp_load_acquire(&bw->link->wifi.cmd_done) == bw->seq ||
	       !bw->seq;
}

/* ---- access points, for cfg80211's list ---- */

/* an RSN element: CCMP, the AKM suites given (00-0f-ac:N), and whether
 * management frames are protected (WPA3: required, WPA2/WPA3: capable) */
static size_t bw_rsn(u8 *ie, const u8 *akm, int nakm, u8 caps)
{
	static const u8 ccmp[] = { 0x00, 0x0f, 0xac, 4 };
	size_t n = 2;
	int i;

	ie[0] = WLAN_EID_RSN;
	ie[n++] = 1;			/* version */
	ie[n++] = 0;
	memcpy(ie + n, ccmp, 4);	/* group cipher */
	n += 4;
	ie[n++] = 1;			/* one pairwise cipher */
	ie[n++] = 0;
	memcpy(ie + n, ccmp, 4);
	n += 4;
	ie[n++] = nakm;
	ie[n++] = 0;
	for (i = 0; i < nakm; i++) {
		memcpy(ie + n, ccmp, 3);
		ie[n + 3] = akm[i];
		n += 4;
	}
	ie[n++] = caps;			/* RSN capabilities */
	ie[n++] = 0;
	ie[1] = n - 2;
	return n;
}

/* the elements a beacon would carry: the name, the channel, the security */
static size_t bw_ies(const struct beat_wifi_ap *a, u8 *ie)
{
	static const u8 wpa_psk[] = { WLAN_EID_VENDOR_SPECIFIC, 22, 0x00, 0x50, 0xf2, 1, 1, 0,
				      0x00, 0x50, 0xf2, 2, 1, 0, 0x00, 0x50, 0xf2, 2, 1, 0,
				      0x00, 0x50, 0xf2, 2 };
	size_t sl = strnlen(a->ssid, IEEE80211_MAX_SSID_LEN), n = 0;

	ie[n++] = WLAN_EID_SSID;
	ie[n++] = sl;
	memcpy(ie + n, a->ssid, sl);
	n += sl;
	ie[n++] = WLAN_EID_DS_PARAMS;
	ie[n++] = 1;
	ie[n++] = a->channel;
	if (a->auth == 2 || a->auth == 4) {	/* WPA, WPA/WPA2 (hart 0's wifi_auth_mode_t) */
		memcpy(ie + n, wpa_psk, sizeof(wpa_psk));
		n += sizeof(wpa_psk);
	}
	switch (a->auth) {
	case 3: case 4:				/* WPA2 */
		n += bw_rsn(ie + n, (const u8[]){ 2 }, 1, 0);
		break;
	case 5:					/* WPA2 enterprise: 802.1X */
		n += bw_rsn(ie + n, (const u8[]){ 1 }, 1, 0);
		break;
	case 6:					/* WPA3: SAE */
		n += bw_rsn(ie + n, (const u8[]){ 8 }, 1, 0xc0);
		break;
	case 7:					/* WPA2/WPA3 */
		n += bw_rsn(ie + n, (const u8[]){ 2, 8 }, 2, 0x80);
		break;
	}
	return n;
}

static struct cfg80211_bss *bw_inform(struct bw *bw, const struct beat_wifi_ap *a)
{
	struct wiphy *wiphy = bw->wdev.wiphy;
	struct ieee80211_channel *ch;
	u8 ie[2 + 32 + 3 + 24 + 28];
	u16 cap = WLAN_CAPABILITY_ESS;

	if (a->channel < 1 || a->channel > 14)
		return NULL;
	ch = ieee80211_get_channel(wiphy, bw_channels[a->channel - 1].center_freq);
	if (!ch)
		return NULL;
	if (a->auth)
		cap |= WLAN_CAPABILITY_PRIVACY;
	return cfg80211_inform_bss(wiphy, ch, CFG80211_BSS_FTYPE_PRESP, a->bssid,
				   div_u64(ktime_get_boottime_ns(), 1000), cap, 100,
				   ie, bw_ies(a, ie), DBM_TO_MBM(a->rssi), GFP_KERNEL);
}

/* ---- what hart 0 reports ---- */

static void bw_scan_end(struct bw *bw, bool aborted)
{
	struct cfg80211_scan_info info = { .aborted = aborted };

	cfg80211_scan_done(bw->scan_req, &info);
	bw->scan_req = NULL;
}

static void bw_scanned(struct bw *bw)
{
	struct beat_wifi *w = &bw->link->wifi;
	unsigned int i, n = min_t(unsigned int, READ_ONCE(w->nscan), BEAT_WIFI_SCAN_MAX);

	for (i = 0; i < n; i++) {
		struct beat_wifi_ap a = w->scan[i];

		a.ssid[sizeof(a.ssid) - 1] = 0;
		cfg80211_put_bss(bw->wdev.wiphy, bw_inform(bw, &a));
	}
	bw_scan_end(bw, false);
}

/* hart 0 is connected: tell cfg80211 (the answer to connect(), or news) */
static void bw_up(struct bw *bw)
{
	struct beat_wifi_ap a = bw->link->wifi.cur;
	struct cfg80211_bss *bss;

	a.ssid[sizeof(a.ssid) - 1] = 0;
	bss = bw_inform(bw, &a);
	if (!bss) {		/* (channel 14 outside Japan, say) */
		if (bw->joining)
			cfg80211_connect_timeout(bw->dev, NULL, NULL, 0, GFP_KERNEL,
						 NL80211_TIMEOUT_UNSPECIFIED);
		bw->joining = false;
		return;
	}
	ether_addr_copy(bw->bssid, a.bssid);
	bw->secured = a.auth != 0;
	cfg80211_connect_bss(bw->dev, a.bssid, bss, NULL, 0, NULL, 0, WLAN_STATUS_SUCCESS,
			     GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
	if (bw->secured)	/* hart 0 did the 4-way handshake */
		cfg80211_port_authorized(bw->dev, a.bssid, NULL, 0, GFP_KERNEL);
	bw->joining = false;
	bw->joined = true;
}

/* hart 0 gave up: why, for whoever asked (hart 0's reason codes) */
static void bw_join_failed(struct bw *bw, unsigned int reason)
{
	switch (reason) {
	case 201: case 210: case 211: case 212:	/* no such network (in range) */
		cfg80211_connect_timeout(bw->dev, NULL, NULL, 0, GFP_KERNEL, NL80211_TIMEOUT_SCAN);
		break;
	case 2: case 15: case 23: case 202: case 204:	/* the key or the login was refused */
		cfg80211_connect_result(bw->dev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_CHALLENGE_FAIL, GFP_KERNEL);
		break;
	default:
		cfg80211_connect_result(bw->dev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
	}
	netdev_info(bw->dev, "could not join (reason %u)\n", reason);
	bw->joining = false;
}

static bool bw_link_up(struct bw *bw)
{
	u16 st = 0;

	virtio_cread_le(bw->vdev, struct virtio_net_config, status, &st);
	return st & VIRTIO_NET_S_LINK_UP;
}

static void bw_news(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct bw *bw = wiphy_priv(wiphy);
	struct beat_wifi *w = &bw->link->wifi;
	bool carrier;
	int st;

	if (bw->scan_req) {
		if (smp_load_acquire(&w->scans) != bw->scans_seen)
			bw_scanned(bw);
		else if (time_after(jiffies, bw->scan_until))
			bw_scan_end(bw, true);
	}

	st = smp_load_acquire(&w->state);
	if (bw_settled(bw) && netif_running(bw->dev)) {
		if (bw->joining) {
			if (st == BEAT_WIFI_CONNECTED)
				bw_up(bw);
			else if (st != BEAT_WIFI_CONNECTING && st != BEAT_WIFI_SCANNING)
				bw_join_failed(bw, READ_ONCE(w->reason));
		} else if (bw->joined) {
			if (st == BEAT_WIFI_CONNECTED &&
			    !ether_addr_equal(bw->bssid, w->cur.bssid)) {
				/* hart 0 found the network again at another access point */
				struct beat_wifi_ap a = w->cur;
				struct cfg80211_roam_info info = {};

				a.ssid[sizeof(a.ssid) - 1] = 0;
				info.links[0].bss = bw_inform(bw, &a);
				if (info.links[0].bss) {
					ether_addr_copy(bw->bssid, a.bssid);
					cfg80211_roamed(bw->dev, &info, GFP_KERNEL);
				}
			} else if (st != BEAT_WIFI_CONNECTED && st != BEAT_WIFI_CONNECTING) {
				/* (CONNECTING: hart 0 is retrying, no carrier meanwhile) */
				cfg80211_disconnected(bw->dev, READ_ONCE(w->reason) ?: WLAN_REASON_UNSPECIFIED,
						      NULL, 0, false, GFP_KERNEL);
				bw->joined = false;
			}
		} else if (st == BEAT_WIFI_CONNECTED) {
			bw_up(bw);	/* a join through the wifi sysfs file */
		}
	}
	if (bw->joining && time_after(jiffies, bw->join_until)) {
		bw_cmd(bw, BEAT_WIFI_CMD_DISCONNECT);
		cfg80211_connect_timeout(bw->dev, NULL, NULL, 0, GFP_KERNEL,
					 NL80211_TIMEOUT_UNSPECIFIED);
		bw->joining = false;
	}

	carrier = bw->joined && st == BEAT_WIFI_CONNECTED && bw_link_up(bw);
	if (carrier != netif_carrier_ok(bw->dev)) {
		if (carrier)
			netif_carrier_on(bw->dev);
		else
			netif_carrier_off(bw->dev);
	}
	if (bw->scan_req || bw->joining)	/* (for the time limits) */
		wiphy_delayed_work_queue(wiphy, &bw->news, HZ);
}

/* hart 0's config change: the link, or the wifi block (any context) */
static void bw_config_changed(struct virtio_device *vdev)
{
	struct bw *bw = vdev->priv;

	wiphy_delayed_work_queue(bw->wdev.wiphy, &bw->news, 0);
}

/* ---- cfg80211 ---- */

static int bw_scan(struct wiphy *wiphy, struct cfg80211_scan_request *req)
{
	struct bw *bw = wiphy_priv(wiphy);

	if (bw->scan_req)
		return -EBUSY;
	bw->scan_req = req;
	bw->scans_seen = smp_load_acquire(&bw->link->wifi.scans);
	bw->scan_until = jiffies + BW_SCAN_S * HZ;
	bw_cmd(bw, BEAT_WIFI_CMD_SCAN);
	wiphy_delayed_work_queue(wiphy, &bw->news, HZ);
	return 0;
}

static void bw_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct bw *bw = wiphy_priv(wiphy);

	if (bw->scan_req)
		bw_scan_end(bw, true);
}

/*
 * The key: a passphrase (NL80211_ATTR_SAE_PASSWORD, for WPA2 and WPA3 alike:
 * hart 0 runs the handshake either way) or WPA2's PMK (NL80211_ATTR_PMK, what
 * wpa_supplicant sends); hart 0 takes 64 hex digits for a PMK.
 */
static int bw_connect(struct wiphy *wiphy, struct net_device *dev,
		      struct cfg80211_connect_params *sme)
{
	struct bw *bw = wiphy_priv(wiphy);
	struct beat_wifi *w = &bw->link->wifi;

	if (!sme->ssid || !sme->ssid_len || sme->ssid_len >= sizeof(w->ssid))
		return -EINVAL;
	if (sme->key_len)
		return -EOPNOTSUPP;		/* WEP */
	if (sme->crypto.sae_pwd && (sme->crypto.sae_pwd_len < 8 ||
				    sme->crypto.sae_pwd_len >= sizeof(w->pass)))
		return -EINVAL;

	memset(w->ssid, 0, sizeof(w->ssid));
	memcpy(w->ssid, sme->ssid, sme->ssid_len);
	memzero_explicit(w->pass, sizeof(w->pass));
	if (sme->crypto.sae_pwd)
		memcpy(w->pass, sme->crypto.sae_pwd, sme->crypto.sae_pwd_len);
	else if (sme->crypto.psk)
		bin2hex(w->pass, sme->crypto.psk, WLAN_PMK_LEN);
	bw->joined = false;
	bw->joining = true;
	bw->join_until = jiffies + BW_JOIN_S * HZ;
	netif_carrier_off(dev);
	bw_cmd(bw, BEAT_WIFI_CMD_CONNECT);	/* (hart 0 wipes the password) */
	wiphy_delayed_work_queue(wiphy, &bw->news, HZ);
	return 0;
}

static int bw_disconnect(struct wiphy *wiphy, struct net_device *dev, u16 reason)
{
	struct bw *bw = wiphy_priv(wiphy);

	bw_cmd(bw, BEAT_WIFI_CMD_DISCONNECT);
	netif_carrier_off(dev);
	if (bw->joining)
		cfg80211_connect_timeout(dev, NULL, NULL, 0, GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
	if (bw->joined)
		cfg80211_disconnected(dev, reason, NULL, 0, true, GFP_KERNEL);
	bw->joining = bw->joined = false;
	return 0;
}

static int bw_get_station(struct wiphy *wiphy, struct wireless_dev *wdev, const u8 *mac,
			  struct station_info *sinfo)
{
	struct bw *bw = wiphy_priv(wiphy);
	struct beat_wifi *w = &bw->link->wifi;

	if (!bw->joined || !ether_addr_equal(mac, bw->bssid))
		return -ENOENT;
	sinfo->filled = BIT_ULL(NL80211_STA_INFO_SIGNAL) | BIT_ULL(NL80211_STA_INFO_RX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_TX_PACKETS) | BIT_ULL(NL80211_STA_INFO_TX_FAILED);
	sinfo->signal = READ_ONCE(w->rssi);
	sinfo->rx_packets = READ_ONCE(w->rx);
	sinfo->tx_packets = READ_ONCE(w->tx);
	sinfo->tx_failed = READ_ONCE(w->tx_drop);
	beat_link_ring(BEAT_EV_WIFI);	/* no request: hart 0 reads the signal again */
	return 0;
}

static int bw_dump_station(struct wiphy *wiphy, struct wireless_dev *wdev, int idx, u8 *mac,
			   struct station_info *sinfo)
{
	struct bw *bw = wiphy_priv(wiphy);

	if (idx || !bw->joined)
		return -ENOENT;
	ether_addr_copy(mac, bw->bssid);
	return bw_get_station(wiphy, wdev, mac, sinfo);
}

static const struct cfg80211_ops bw_ops = {
	.scan = bw_scan,
	.abort_scan = bw_abort_scan,
	.connect = bw_connect,
	.disconnect = bw_disconnect,
	.get_station = bw_get_station,
	.dump_station = bw_dump_station,
};

/* ---- frames ---- */

static int bw_rx_add(struct bw *bw, gfp_t gfp)
{
	struct sk_buff *skb = __netdev_alloc_skb(bw->dev, BW_BUF + 2, gfp);
	struct scatterlist sg;
	int err;

	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, 2);	/* header 12 + Ethernet 14: the IP header lands aligned */
	sg_init_one(&sg, skb->data, BW_BUF);
	err = virtqueue_add_inbuf(bw->rvq, &sg, 1, skb, gfp);
	if (err)
		dev_kfree_skb_any(skb);
	return err;
}

static void bw_rx_fill(struct bw *bw, gfp_t gfp)
{
	bool any = false;

	while (bw->rvq->num_free && !bw_rx_add(bw, gfp))
		any = true;
	if (any)
		virtqueue_kick(bw->rvq);
}

static void bw_tx_clean(struct bw *bw)
{
	struct sk_buff *skb;
	unsigned int len;

	netif_tx_lock(bw->dev);
	while ((skb = virtqueue_get_buf(bw->svq, &len)))
		napi_consume_skb(skb, 1);
	if (netif_queue_stopped(bw->dev) && bw->svq->num_free)
		netif_wake_queue(bw->dev);
	netif_tx_unlock(bw->dev);
}

static int bw_poll(struct napi_struct *napi, int budget)
{
	struct bw *bw = container_of(napi, struct bw, napi);
	struct net_device *dev = bw->dev;
	struct sk_buff *skb;
	unsigned int len;
	int done = 0;

	bw_tx_clean(bw);
	while (done < budget && (skb = virtqueue_get_buf(bw->rvq, &len))) {
		done++;
		if (len <= BW_HDR + ETH_HLEN || len > BW_BUF) {
			DEV_STATS_INC(dev, rx_length_errors);
			dev_kfree_skb_any(skb);
			continue;
		}
		skb_put(skb, len);
		skb_pull(skb, BW_HDR);
		skb->protocol = eth_type_trans(skb, dev);
		DEV_STATS_INC(dev, rx_packets);
		DEV_STATS_ADD(dev, rx_bytes, skb->len);
		napi_gro_receive(napi, skb);
	}
	bw_rx_fill(bw, GFP_ATOMIC);
	if (done < budget && napi_complete_done(napi, done)) {
		bool more = !virtqueue_enable_cb(bw->rvq);

		more |= !virtqueue_enable_cb(bw->svq);
		if (more && napi_schedule_prep(napi)) {
			virtqueue_disable_cb(bw->rvq);
			virtqueue_disable_cb(bw->svq);
			__napi_schedule(napi);
		}
	}
	return done;
}

static void bw_vq_done(struct virtqueue *vq)
{
	struct bw *bw = vq->vdev->priv;

	virtqueue_disable_cb(vq);
	napi_schedule(&bw->napi);
}

static netdev_tx_t bw_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct bw *bw = bw_of(dev);
	struct scatterlist sg;

	if (skb_linearize(skb) || skb_cow_head(skb, BW_HDR))
		goto drop;
	memset(skb_push(skb, BW_HDR), 0, BW_HDR);
	sg_init_one(&sg, skb->data, skb->len);
	if (virtqueue_add_outbuf(bw->svq, &sg, 1, skb, GFP_ATOMIC))
		goto drop;
	DEV_STATS_INC(dev, tx_packets);
	DEV_STATS_ADD(dev, tx_bytes, skb->len - BW_HDR);
	if (!bw->svq->num_free)
		netif_stop_queue(dev);	/* bw_tx_clean wakes it */
	virtqueue_kick(bw->svq);
	return NETDEV_TX_OK;
drop:
	DEV_STATS_INC(dev, tx_dropped);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

/* up: frames flow (the radio turns on with the first scan or connect) */
static int bw_open(struct net_device *dev)
{
	struct bw *bw = bw_of(dev);

	napi_enable(&bw->napi);
	napi_schedule(&bw->napi);	/* (frames that came while it was down) */
	netif_start_queue(dev);
	wiphy_delayed_work_queue(bw->wdev.wiphy, &bw->news, 0);
	return 0;
}

/* down: the radio off (cfg80211 disconnected it already), unless the
 * access point uses it */
static int bw_stop(struct net_device *dev)
{
	struct bw *bw = bw_of(dev);
	struct wiphy *wiphy = bw->wdev.wiphy;

	netif_stop_queue(dev);
	napi_disable(&bw->napi);
	netif_carrier_off(dev);
	guard(wiphy)(wiphy);
	if (bw->scan_req)
		bw_scan_end(bw, true);
	if (bw->joining)
		cfg80211_connect_timeout(dev, NULL, NULL, 0, GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
	bw->joining = bw->joined = false;
	bw_cmd(bw, READ_ONCE(bw->link->wifi.ap_state) == BEAT_AP_OFF ?
		   BEAT_WIFI_CMD_OFF : BEAT_WIFI_CMD_DISCONNECT);
	return 0;
}

static const struct net_device_ops bw_netdev_ops = {
	.ndo_open = bw_open,
	.ndo_stop = bw_stop,
	.ndo_start_xmit = bw_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

/* ---- the device ---- */

static int bw_probe(struct virtio_device *vdev)
{
	struct virtqueue_info info[] = { { "rx", bw_vq_done }, { "tx", bw_vq_done } };
	struct beat_link *link = beat_link_get();
	struct virtqueue *vqs[2];
	struct net_device *dev;
	struct wiphy *wiphy;
	struct bw *bw;
	u8 mac[ETH_ALEN];
	int err;

	if (!link)
		return -EPROBE_DEFER;
	wiphy = wiphy_new(&bw_ops, sizeof(*bw));
	if (!wiphy)
		return -ENOMEM;
	bw = wiphy_priv(wiphy);
	bw->link = link;
	bw->vdev = vdev;
	vdev->priv = bw;
	wiphy_delayed_work_init(&bw->news, bw_news);

	dev = alloc_netdev(sizeof(struct bw *), "wlan%d", NET_NAME_ENUM, ether_setup);
	if (!dev) {
		err = -ENOMEM;
		goto free_wiphy;
	}
	*(struct bw **)netdev_priv(dev) = bw;
	bw->dev = dev;
	dev->netdev_ops = &bw_netdev_ops;
	dev->max_mtu = ETH_DATA_LEN;
	dev->needed_headroom = BW_HDR;
	SET_NETDEV_DEV(dev, &vdev->dev);
	virtio_cread_bytes(vdev, offsetof(struct virtio_net_config, mac), mac, ETH_ALEN);
	eth_hw_addr_set(dev, mac);

	bw->wdev.wiphy = wiphy;
	bw->wdev.iftype = NL80211_IFTYPE_STATION;
	bw->wdev.netdev = dev;
	dev->ieee80211_ptr = &bw->wdev;

	set_wiphy_dev(wiphy, &vdev->dev);
	memcpy(wiphy->perm_addr, mac, ETH_ALEN);
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	wiphy->bands[NL80211_BAND_2GHZ] = &bw_band;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy->max_scan_ssids = 1;		/* (the broadcast name: no hidden networks) */
	wiphy->max_scan_ie_len = 0;
	wiphy->cipher_suites = bw_ciphers;
	wiphy->n_cipher_suites = ARRAY_SIZE(bw_ciphers);
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK);
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_SAE_OFFLOAD);

	netif_napi_add(dev, &bw->napi, bw_poll);
	err = virtio_find_vqs(vdev, 2, vqs, info, NULL);
	if (err)
		goto free_netdev;
	bw->rvq = vqs[0];
	bw->svq = vqs[1];

	err = wiphy_register(wiphy);
	if (err)
		goto del_vqs;
	virtio_device_ready(vdev);
	bw_rx_fill(bw, GFP_KERNEL);

	rtnl_lock();
	wiphy_lock(wiphy);
	err = cfg80211_register_netdevice(dev);
	wiphy_unlock(wiphy);
	rtnl_unlock();
	if (err)
		goto unregister;
	netif_carrier_off(dev);
	dev_info(&vdev->dev, "%s: hart 0's Wi-Fi station, %pM\n", dev->name, mac);
	return 0;

unregister:
	virtio_reset_device(vdev);
	wiphy_unregister(wiphy);
del_vqs:
	vdev->config->del_vqs(vdev);
free_netdev:
	netif_napi_del(&bw->napi);
	free_netdev(dev);
free_wiphy:
	wiphy_free(wiphy);
	return err;
}

static void bw_remove(struct virtio_device *vdev)
{
	struct bw *bw = vdev->priv;
	struct wiphy *wiphy = bw->wdev.wiphy;
	struct sk_buff *skb;

	rtnl_lock();
	wiphy_lock(wiphy);
	cfg80211_unregister_netdevice(bw->dev);
	wiphy_unlock(wiphy);
	rtnl_unlock();
	wiphy_delayed_work_cancel(wiphy, &bw->news);
	virtio_reset_device(vdev);
	while ((skb = virtqueue_detach_unused_buf(bw->rvq)))
		dev_kfree_skb(skb);
	while ((skb = virtqueue_detach_unused_buf(bw->svq)))
		dev_kfree_skb(skb);
	vdev->config->del_vqs(vdev);
	wiphy_unregister(wiphy);
	netif_napi_del(&bw->napi);
	free_netdev(bw->dev);
	wiphy_free(wiphy);
}

static const struct virtio_device_id bw_ids[] = {
	{ BEAT_VIRTIO_ID_WLAN, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static unsigned int bw_features[] = { VIRTIO_NET_F_MAC, VIRTIO_NET_F_STATUS };

static struct virtio_driver bw_driver = {
	.driver.name = "beat-wlan",
	.id_table = bw_ids,
	.feature_table = bw_features,
	.feature_table_size = ARRAY_SIZE(bw_features),
	.probe = bw_probe,
	.remove = bw_remove,
	.config_changed = bw_config_changed,
};
module_virtio_driver(bw_driver);

MODULE_DESCRIPTION("Beatnux: hart 0's Wi-Fi station as a cfg80211 card");
MODULE_LICENSE("GPL");
