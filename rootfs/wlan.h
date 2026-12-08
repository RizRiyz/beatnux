/* wlan: a small client of the kernel's Wi-Fi interface (nl80211, over
 * generic netlink; no libnl), for beat-wlan and Settings.
 *
 * Requests (scan, connect, disconnect) return at once; what follows comes as
 * events on wlan_fd(): poll it, then read them with wlan_event().  The card is
 * hart 0's station, wlan0 (the kernel's beat-wlan), which runs the WPA2/WPA3
 * handshake itself: a connection takes the passphrase. */
#ifndef BEAT_WLAN_H
#define BEAT_WLAN_H

#define WLAN_IF		"wlan0"

/* security, from a network's beacon: bits */
enum { WLAN_S_WEP = 1, WLAN_S_WPA = 2, WLAN_S_PSK = 4, WLAN_S_SAE = 8, WLAN_S_ENT = 16 };

struct wlan_net {
	char ssid[33];
	unsigned char bssid[6];
	int rssi;			/* dBm */
	int channel;
	int sec;			/* WLAN_S_*; 0: open */
	int joined;			/* the one wlan0 is associated with */
};

struct wlan_link {
	int up;				/* wlan0 is up (the radio is on) */
	int joined;			/* associated (cfg80211) */
	int carrier;			/* frames flow (not while hart 0 rejoins) */
	char ssid[33];			/* joined, or being joined */
	int rssi;			/* dBm, when joined */
};

enum { WLAN_EV_NONE, WLAN_EV_SCAN_DONE, WLAN_EV_SCAN_FAILED, WLAN_EV_JOINED, WLAN_EV_JOIN_FAILED,
       WLAN_EV_LEFT };

struct wlan_ev {
	int type;			/* WLAN_EV_* */
	int status;			/* JOIN_FAILED: 802.11 status (15: the key was refused), -1: timed out */
	int timeout;			/* JOIN_FAILED, timed out: 1 the network was not found */
	int reason;			/* LEFT: 802.11 reason */
	int by_ap;			/* LEFT: the access point sent us away */
};

struct wlan {
	int req, ev;			/* netlink sockets: requests, events */
	int family, ifindex;
	unsigned seq;
};

/* 0, or -errno (no wlan0: -ENODEV) */
int wlan_open(struct wlan *w);
void wlan_close(struct wlan *w);
static inline int wlan_fd(const struct wlan *w) { return w->ev; }

int wlan_set_up(struct wlan *w, int up);	/* the radio on or off */
int wlan_scan(struct wlan *w);			/* events: SCAN_DONE or SCAN_FAILED */
/* the networks found (strongest first, one per name, hidden ones left out) */
int wlan_results(struct wlan *w, struct wlan_net *out, int max);
/* join; pass NULL or "" for an open network.  Events: JOINED or JOIN_FAILED */
int wlan_connect(struct wlan *w, const char *ssid, const char *pass);
int wlan_disconnect(struct wlan *w);
int wlan_get_link(struct wlan *w, struct wlan_link *l);
/* the next event, without waiting: 1, or 0 when there is none */
int wlan_event(struct wlan *w, struct wlan_ev *ev);

/* "WPA2", "WPA2/WPA3", "open", ... */
const char *wlan_sec_name(int sec);
/* a failed join or a drop, in words */
const char *wlan_why(const struct wlan_ev *ev);

#endif
