/* wlan: nl80211 over generic netlink (wlan.h).  The protocol: the kernel's
 * include/uapi/linux/nl80211.h and genetlink.h; each message is a netlink
 * header, a generic netlink header (command), then attributes. */
#include <errno.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include "wlan.h"

#define ADATA(a)	((void *)((char *)(a) + NLA_HDRLEN))
#define ALEN(a)		((int)(a)->nla_len - NLA_HDRLEN)

struct msg {
	char buf[512];
	size_t len;
};

static void msg_init(struct msg *m, int type, int flags, int cmd)
{
	struct nlmsghdr *h = (struct nlmsghdr *)m->buf;
	struct genlmsghdr *g = NLMSG_DATA(h);

	memset(m->buf, 0, sizeof(m->buf));
	h->nlmsg_type = type;
	h->nlmsg_flags = NLM_F_REQUEST | flags;
	g->cmd = cmd;
	g->version = 1;
	m->len = NLMSG_LENGTH(GENL_HDRLEN);
}

static void put(struct msg *m, int type, const void *data, size_t n)
{
	struct nlattr *a = (struct nlattr *)(m->buf + m->len);

	if (m->len + NLA_HDRLEN + NLA_ALIGN(n) > sizeof(m->buf))
		return;
	a->nla_type = type;
	a->nla_len = NLA_HDRLEN + n;
	if (n)
		memcpy(ADATA(a), data, n);
	m->len += NLA_ALIGN(a->nla_len);
}

static void put_u32(struct msg *m, int type, uint32_t v) { put(m, type, &v, 4); }
static void put_u16(struct msg *m, int type, uint16_t v) { put(m, type, &v, 2); }

/* attributes [p, p + len) into tb[0..max] */
static void parse(struct nlattr **tb, int max, void *p, int len)
{
	struct nlattr *a = p;

	memset(tb, 0, sizeof(*tb) * (max + 1));
	while (len >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= len) {
		int t = a->nla_type & NLA_TYPE_MASK;

		if (t <= max)
			tb[t] = a;
		len -= NLA_ALIGN(a->nla_len);
		a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len));
	}
}

static void parse_genl(struct nlattr **tb, int max, struct nlmsghdr *h)
{
	parse(tb, max, (char *)NLMSG_DATA(h) + GENL_HDRLEN, h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN));
}

static uint32_t u32_of(struct nlattr *a) { uint32_t v; memcpy(&v, ADATA(a), 4); return v; }
static uint16_t u16_of(struct nlattr *a) { uint16_t v; memcpy(&v, ADATA(a), 2); return v; }

typedef void (*reply_fn)(struct nlmsghdr *h, void *ctx);

/* send m; replies to cb until the ack (or the dump's end): 0 or -errno */
static int talk(struct wlan *w, struct msg *m, reply_fn cb, void *ctx)
{
	struct nlmsghdr *h = (struct nlmsghdr *)m->buf;
	static char buf[16384];

	h->nlmsg_len = m->len;
	h->nlmsg_seq = ++w->seq;
	if (send(w->req, m->buf, m->len, 0) < 0)
		return -errno;
	for (;;) {
		ssize_t n = recv(w->req, buf, sizeof(buf), 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_seq != w->seq)
				continue;
			if (h->nlmsg_type == NLMSG_ERROR)
				return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
			if (h->nlmsg_type == NLMSG_DONE)
				return 0;
			if (cb)
				cb(h, ctx);
		}
	}
}

/* ---- opening: the nl80211 family, its event groups ---- */

struct family {
	int id, scan, mlme;
};

static void family_reply(struct nlmsghdr *h, void *ctx)
{
	struct family *f = ctx;
	struct nlattr *tb[CTRL_ATTR_MAX + 1], *g;
	int len;

	parse_genl(tb, CTRL_ATTR_MAX, h);
	if (tb[CTRL_ATTR_FAMILY_ID])
		f->id = u16_of(tb[CTRL_ATTR_FAMILY_ID]);
	if (!tb[CTRL_ATTR_MCAST_GROUPS])
		return;
	g = ADATA(tb[CTRL_ATTR_MCAST_GROUPS]);
	len = ALEN(tb[CTRL_ATTR_MCAST_GROUPS]);
	while (len >= NLA_HDRLEN && g->nla_len >= NLA_HDRLEN && g->nla_len <= len) {
		struct nlattr *gt[CTRL_ATTR_MCAST_GRP_MAX + 1];

		parse(gt, CTRL_ATTR_MCAST_GRP_MAX, ADATA(g), ALEN(g));
		if (gt[CTRL_ATTR_MCAST_GRP_NAME] && gt[CTRL_ATTR_MCAST_GRP_ID]) {
			const char *name = ADATA(gt[CTRL_ATTR_MCAST_GRP_NAME]);

			if (!strcmp(name, "scan"))
				f->scan = u32_of(gt[CTRL_ATTR_MCAST_GRP_ID]);
			else if (!strcmp(name, "mlme"))
				f->mlme = u32_of(gt[CTRL_ATTR_MCAST_GRP_ID]);
		}
		len -= NLA_ALIGN(g->nla_len);
		g = (struct nlattr *)((char *)g + NLA_ALIGN(g->nla_len));
	}
}

static int nl_socket(int flags)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | flags, NETLINK_GENERIC);

	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int wlan_open(struct wlan *w)
{
	struct family f = { 0 };
	struct msg m;
	int e;

	memset(w, 0, sizeof(*w));
	w->req = w->ev = -1;
	if (!(w->ifindex = if_nametoindex(WLAN_IF)))
		return -ENODEV;
	if ((w->req = nl_socket(0)) < 0 || (w->ev = nl_socket(SOCK_NONBLOCK)) < 0) {
		e = -errno;
		wlan_close(w);
		return e;
	}
	msg_init(&m, GENL_ID_CTRL, NLM_F_ACK, CTRL_CMD_GETFAMILY);
	put(&m, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	if ((e = talk(w, &m, family_reply, &f)) < 0 || !f.id) {
		wlan_close(w);
		return e < 0 ? e : -ENOENT;
	}
	w->family = f.id;
	setsockopt(w->ev, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &f.scan, sizeof(f.scan));
	setsockopt(w->ev, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &f.mlme, sizeof(f.mlme));
	return 0;
}

void wlan_close(struct wlan *w)
{
	if (w->req >= 0)
		close(w->req);
	if (w->ev >= 0)
		close(w->ev);
	w->req = w->ev = -1;
}

/* ---- the interface: up (the radio on) and running (frames flow) ---- */

static int if_flags(int *flags, int set, int on)
{
	struct ifreq ifr = { 0 };
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), r = 0;

	if (fd < 0)
		return -errno;
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", WLAN_IF);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0)
		r = -errno;
	else if (set) {
		if (on)
			ifr.ifr_flags |= IFF_UP;
		else
			ifr.ifr_flags &= ~IFF_UP;
		if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0)
			r = -errno;
	}
	if (flags)
		*flags = ifr.ifr_flags;
	close(fd);
	return r;
}

int wlan_set_up(struct wlan *w, int up)
{
	(void)w;
	return if_flags(NULL, 1, up);
}

static int ensure_up(void)
{
	int f;

	if (if_flags(&f, 0, 0) < 0)
		return -ENODEV;
	return f & IFF_UP ? 0 : if_flags(NULL, 1, 1);
}

/* ---- scans ---- */

int wlan_scan(struct wlan *w)
{
	struct msg m;
	int e = ensure_up();

	if (e)
		return e;
	msg_init(&m, w->family, NLM_F_ACK, NL80211_CMD_TRIGGER_SCAN);
	put_u32(&m, NL80211_ATTR_IFINDEX, w->ifindex);
	e = talk(w, &m, NULL, NULL);
	return e == -EBUSY ? 0 : e;	/* (one is running: its results come) */
}

/* the RSN element's AKM suites: PSK, SAE, 802.1X */
static int rsn_sec(const unsigned char *p, int len)
{
	int sec = 0, n, off = 2 + 4;	/* version, group cipher */

	if (len < off + 2)
		return WLAN_S_PSK;
	n = p[off] | p[off + 1] << 8;
	off += 2 + 4 * n;
	if (len < off + 2)
		return WLAN_S_PSK;
	n = p[off] | p[off + 1] << 8;
	off += 2;
	for (int i = 0; i < n && off + 4 <= len; i++, off += 4) {
		if (memcmp(p + off, "\x00\x0f\xac", 3))
			continue;
		switch (p[off + 3]) {
		case 1: case 3: case 5: case 11: case 12: case 13: sec |= WLAN_S_ENT; break;
		case 2: case 4: case 6: sec |= WLAN_S_PSK; break;
		case 8: case 9: case 24: case 25: sec |= WLAN_S_SAE; break;
		}
	}
	return sec ? sec : WLAN_S_PSK;
}

struct results {
	struct wlan_net *out;
	int max, n;
};

static void scan_reply(struct nlmsghdr *h, void *ctx)
{
	struct results *r = ctx;
	struct nlattr *tb[NL80211_ATTR_MAX + 1], *bss[NL80211_BSS_MAX + 1], *ies;
	struct wlan_net net = { .rssi = -100 };
	const unsigned char *p;
	int len, i, freq;

	parse_genl(tb, NL80211_ATTR_MAX, h);
	if (!tb[NL80211_ATTR_BSS])
		return;
	parse(bss, NL80211_BSS_MAX, ADATA(tb[NL80211_ATTR_BSS]), ALEN(tb[NL80211_ATTR_BSS]));
	if (!bss[NL80211_BSS_BSSID] || !bss[NL80211_BSS_FREQUENCY])
		return;
	memcpy(net.bssid, ADATA(bss[NL80211_BSS_BSSID]), 6);
	freq = u32_of(bss[NL80211_BSS_FREQUENCY]);
	net.channel = freq == 2484 ? 14 : freq < 2484 ? (freq - 2407) / 5 : (freq - 5000) / 5;
	if (bss[NL80211_BSS_SIGNAL_MBM])
		net.rssi = (int32_t)u32_of(bss[NL80211_BSS_SIGNAL_MBM]) / 100;
	if (bss[NL80211_BSS_STATUS])
		net.joined = u32_of(bss[NL80211_BSS_STATUS]) == NL80211_BSS_STATUS_ASSOCIATED;
	if (bss[NL80211_BSS_CAPABILITY] && (u16_of(bss[NL80211_BSS_CAPABILITY]) & 0x10))
		net.sec = WLAN_S_WEP;	/* (privacy: WEP unless an RSN or WPA element says more) */
	ies = bss[NL80211_BSS_INFORMATION_ELEMENTS] ? bss[NL80211_BSS_INFORMATION_ELEMENTS]
						     : bss[NL80211_BSS_BEACON_IES];
	if (ies) {
		int sec = 0;

		p = ADATA(ies);
		len = ALEN(ies);
		while (len >= 2 && p[1] + 2 <= len) {
			if (p[0] == 0 && p[1] <= 32)
				memcpy(net.ssid, p + 2, p[1]);
			else if (p[0] == 48)
				sec |= rsn_sec(p + 2, p[1]);
			else if (p[0] == 221 && p[1] >= 4 && !memcmp(p + 2, "\x00\x50\xf2\x01", 4))
				sec |= WLAN_S_WPA;
			len -= p[1] + 2;
			p += p[1] + 2;
		}
		if (sec)
			net.sec = sec;
	}
	if (!net.ssid[0])
		return;		/* hidden */
	for (i = 0; i < r->n; i++)
		if (!strcmp(r->out[i].ssid, net.ssid)) {
			int joined = r->out[i].joined || net.joined;

			if (net.rssi > r->out[i].rssi)
				r->out[i] = net;
			r->out[i].joined = joined;
			return;
		}
	if (r->n < r->max)
		r->out[r->n++] = net;
}

static int by_signal(const void *a, const void *b)
{
	return ((const struct wlan_net *)b)->rssi - ((const struct wlan_net *)a)->rssi;
}

int wlan_results(struct wlan *w, struct wlan_net *out, int max)
{
	struct results r = { out, max, 0 };
	struct msg m;
	int e;

	msg_init(&m, w->family, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	put_u32(&m, NL80211_ATTR_IFINDEX, w->ifindex);
	if ((e = talk(w, &m, scan_reply, &r)) < 0)
		return e;
	qsort(out, r.n, sizeof(*out), by_signal);
	return r.n;
}

/* ---- joining ---- */

int wlan_disconnect(struct wlan *w)
{
	struct msg m;
	int e;

	msg_init(&m, w->family, NLM_F_ACK, NL80211_CMD_DISCONNECT);
	put_u32(&m, NL80211_ATTR_IFINDEX, w->ifindex);
	put_u16(&m, NL80211_ATTR_REASON_CODE, 3);	/* leaving */
	e = talk(w, &m, NULL, NULL);
	return e == -ENOTCONN ? 0 : e;
}

/* wait up to ms for a join failure or a leave, and drop it with what came before */
static void drain_one(struct wlan *w, int ms)
{
	struct wlan_ev ev;

	for (int t = 0; t < ms; t += 20) {
		while (wlan_event(w, &ev) > 0)
			if (ev.type == WLAN_EV_LEFT || ev.type == WLAN_EV_JOIN_FAILED)
				return;
		usleep(20000);
	}
}

int wlan_connect(struct wlan *w, const char *ssid, const char *pass)
{
	size_t sl = strlen(ssid), pl = pass ? strlen(pass) : 0;
	struct msg m;
	int e, tries;

	if (!sl || sl > 32 || (pl && (pl < 8 || pl > 64)))
		return -EINVAL;
	if ((e = ensure_up()))
		return e;
	for (tries = 0; tries < 2; tries++) {
		msg_init(&m, w->family, NLM_F_ACK, NL80211_CMD_CONNECT);
		put_u32(&m, NL80211_ATTR_IFINDEX, w->ifindex);
		put(&m, NL80211_ATTR_SSID, ssid, sl);
		if (pl) {
			put(&m, NL80211_ATTR_SAE_PASSWORD, pass, pl);
			put(&m, NL80211_ATTR_PRIVACY, NULL, 0);
		}
		e = talk(w, &m, NULL, NULL);
		memset(m.buf, 0, sizeof(m.buf));	/* (the password) */
		if (e != -EALREADY)
			break;
		/* joined (or joining) another: leave it first, and take the event that
		 * says so (a "left" or a "join failed": not this join's answer) */
		if (wlan_disconnect(w) == 0)
			drain_one(w, 1000);
	}
	return e;
}

/* ---- the link ---- */

static void iface_reply(struct nlmsghdr *h, void *ctx)
{
	struct wlan_link *l = ctx;
	struct nlattr *tb[NL80211_ATTR_MAX + 1];

	parse_genl(tb, NL80211_ATTR_MAX, h);
	if (tb[NL80211_ATTR_SSID] && ALEN(tb[NL80211_ATTR_SSID]) <= 32) {
		memset(l->ssid, 0, sizeof(l->ssid));
		memcpy(l->ssid, ADATA(tb[NL80211_ATTR_SSID]), ALEN(tb[NL80211_ATTR_SSID]));
	}
}

static void station_reply(struct nlmsghdr *h, void *ctx)
{
	struct wlan_link *l = ctx;
	struct nlattr *tb[NL80211_ATTR_MAX + 1], *si[NL80211_STA_INFO_MAX + 1];

	parse_genl(tb, NL80211_ATTR_MAX, h);
	l->joined = 1;
	if (!tb[NL80211_ATTR_STA_INFO])
		return;
	parse(si, NL80211_STA_INFO_MAX, ADATA(tb[NL80211_ATTR_STA_INFO]), ALEN(tb[NL80211_ATTR_STA_INFO]));
	if (si[NL80211_STA_INFO_SIGNAL])
		l->rssi = *(int8_t *)ADATA(si[NL80211_STA_INFO_SIGNAL]);
}

int wlan_get_link(struct wlan *w, struct wlan_link *l)
{
	struct msg m;
	int flags = 0, e;

	memset(l, 0, sizeof(*l));
	if ((e = if_flags(&flags, 0, 0)) < 0)
		return e;
	l->up = !!(flags & IFF_UP);
	l->carrier = !!(flags & IFF_RUNNING);
	if (!l->up)
		return 0;
	msg_init(&m, w->family, NLM_F_ACK, NL80211_CMD_GET_INTERFACE);
	put_u32(&m, NL80211_ATTR_IFINDEX, w->ifindex);
	if ((e = talk(w, &m, iface_reply, l)) < 0)
		return e;
	msg_init(&m, w->family, NLM_F_DUMP, NL80211_CMD_GET_STATION);
	put_u32(&m, NL80211_ATTR_IFINDEX, w->ifindex);
	return talk(w, &m, station_reply, l);
}

/* ---- events ---- */

int wlan_event(struct wlan *w, struct wlan_ev *ev)
{
	static char buf[8192];

	for (;;) {
		struct nlattr *tb[NL80211_ATTR_MAX + 1];
		ssize_t n = recv(w->ev, buf, sizeof(buf), 0);
		struct nlmsghdr *h = (struct nlmsghdr *)buf;
		struct genlmsghdr *g;

		if (n < 0)
			return errno == EINTR ? -EINTR : 0;	/* (EAGAIN: none; ENOBUFS: lost some) */
		if (!NLMSG_OK(h, (size_t)n) || h->nlmsg_type != w->family)
			continue;
		g = NLMSG_DATA(h);
		parse_genl(tb, NL80211_ATTR_MAX, h);
		if (!tb[NL80211_ATTR_IFINDEX] || (int)u32_of(tb[NL80211_ATTR_IFINDEX]) != w->ifindex)
			continue;
		memset(ev, 0, sizeof(*ev));
		switch (g->cmd) {
		case NL80211_CMD_NEW_SCAN_RESULTS:
			ev->type = WLAN_EV_SCAN_DONE;
			return 1;
		case NL80211_CMD_SCAN_ABORTED:
			ev->type = WLAN_EV_SCAN_FAILED;
			return 1;
		case NL80211_CMD_CONNECT:
			ev->status = tb[NL80211_ATTR_STATUS_CODE] ? u16_of(tb[NL80211_ATTR_STATUS_CODE]) : 1;
			if (tb[NL80211_ATTR_TIMED_OUT]) {
				ev->status = -1;
				ev->timeout = tb[NL80211_ATTR_TIMEOUT_REASON] &&
					      u32_of(tb[NL80211_ATTR_TIMEOUT_REASON]) == NL80211_TIMEOUT_SCAN;
			}
			ev->type = ev->status == 0 ? WLAN_EV_JOINED : WLAN_EV_JOIN_FAILED;
			return 1;
		case NL80211_CMD_DISCONNECT:
			ev->type = WLAN_EV_LEFT;
			ev->reason = tb[NL80211_ATTR_REASON_CODE] ? u16_of(tb[NL80211_ATTR_REASON_CODE]) : 0;
			ev->by_ap = tb[NL80211_ATTR_DISCONNECTED_BY_AP] != NULL;
			return 1;
		}
	}
}

/* ---- words ---- */

const char *wlan_sec_name(int sec)
{
	if (sec & WLAN_S_ENT)
		return "enterprise";
	if ((sec & WLAN_S_SAE) && (sec & WLAN_S_PSK))
		return "WPA2/WPA3";
	if (sec & WLAN_S_SAE)
		return "WPA3";
	if ((sec & WLAN_S_WPA) && (sec & WLAN_S_PSK))
		return "WPA/WPA2";	/* (an RSN element: WPA2) */
	if (sec & WLAN_S_WPA)
		return "WPA";
	if (sec & WLAN_S_PSK)
		return "WPA2";
	if (sec & WLAN_S_WEP)
		return "WEP";
	return "open";
}

const char *wlan_why(const struct wlan_ev *ev)
{
	static char buf[64];

	if (ev->type == WLAN_EV_LEFT)
		return ev->by_ap ? "the network sent the board away" : "disconnected";
	if (ev->status == 15)
		return "wrong password";
	if (ev->status == -1)
		return ev->timeout ? "network not found (out of range?)" : "no answer from the network";
	snprintf(buf, sizeof(buf), "the network refused (status %d)", ev->status);
	return buf;
}
