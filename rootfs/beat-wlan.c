/* beat-wlan: the board's Wi-Fi station (wlan0) through the kernel's Wi-Fi
 * interface (nl80211; rootfs/wlan.c).  beat-wifi uses it; so can you.
 *
 *   beat-wlan scan             networks in range: dBm, channel, security, name
 *   beat-wlan connect NAME     join; the password is read from stdin (a line,
 *                              not shown on a terminal; empty: open network)
 *   beat-wlan disconnect       leave the network (the radio stays on)
 *   beat-wlan up | down        the radio on or off
 *   beat-wlan status           "off", "on", "joined NAME -NN dBm" (+ ", no link"
 *                              while hart 0 finds the network again)
 *   beat-wlan wait [S]         print events for S seconds (default: until ^C)
 *
 * connect waits for the answer (up to 45 s): exit 0 joined, 1 not. */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "wlan.h"

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* the next event within ms (0: none came) */
static int next_event(struct wlan *w, struct wlan_ev *ev, int ms)
{
	long long until = now_ms() + ms;

	for (;;) {
		struct pollfd p = { wlan_fd(w), POLLIN, 0 };
		long long left = until - now_ms();

		if (wlan_event(w, ev) > 0)
			return 1;
		if (left <= 0)
			return 0;
		poll(&p, 1, left > 1000 ? 1000 : (int)left);
	}
}

static int fail(const char *what, int e)
{
	fprintf(stderr, "beat-wlan: %s: %s\n", what, strerror(-e));
	return 1;
}

static int scan(struct wlan *w)
{
	struct wlan_net nets[48];
	struct wlan_ev ev;
	int e, n;

	if ((e = wlan_scan(w)) < 0)
		return fail("scan", e);
	do {
		if (!next_event(w, &ev, 15000)) {
			fprintf(stderr, "beat-wlan: the radio did not answer\n");
			return 1;
		}
	} while (ev.type != WLAN_EV_SCAN_DONE && ev.type != WLAN_EV_SCAN_FAILED);
	if (ev.type == WLAN_EV_SCAN_FAILED)
		fprintf(stderr, "beat-wlan: the scan was cut short\n");
	if ((n = wlan_results(w, nets, 48)) < 0)
		return fail("results", n);
	printf("  dBm  ch  security   name\n");
	for (int i = 0; i < n; i++)
		printf("%5d %3d  %-10s %s%s\n", nets[i].rssi, nets[i].channel, wlan_sec_name(nets[i].sec),
		       nets[i].ssid, nets[i].joined ? "  (joined)" : "");
	return 0;
}

static void read_secret(char *buf, size_t n)
{
	struct termios t, quiet;
	int tty = tcgetattr(0, &t) == 0;

	if (tty) {
		quiet = t;
		quiet.c_lflag &= ~ECHO;
		tcsetattr(0, TCSANOW, &quiet);
	}
	if (!fgets(buf, n, stdin))
		buf[0] = 0;
	buf[strcspn(buf, "\r\n")] = 0;
	if (tty) {
		tcsetattr(0, TCSANOW, &t);
		putchar('\n');
	}
}

static int join(struct wlan *w, const char *ssid)
{
	char pass[80];
	struct wlan_ev ev;
	long long until;
	int e;

	if (isatty(0)) {
		printf("password for %s (empty if open): ", ssid);
		fflush(stdout);
	}
	read_secret(pass, sizeof(pass));
	e = wlan_connect(w, ssid, pass);
	memset(pass, 0, sizeof(pass));
	if (e == -EINVAL) {
		fprintf(stderr, "beat-wlan: a name of 1-32 characters, a password of 8-63 (or none)\n");
		return 1;
	}
	if (e < 0)
		return fail("connect", e);
	until = now_ms() + 45000;
	while (now_ms() < until) {
		if (!next_event(w, &ev, until - now_ms()))
			break;
		if (ev.type == WLAN_EV_JOINED) {
			printf("joined %s\n", ssid);
			return 0;
		}
		if (ev.type == WLAN_EV_JOIN_FAILED) {
			printf("could not join %s: %s\n", ssid, wlan_why(&ev));
			return 1;
		}
	}
	printf("could not join %s: no answer\n", ssid);
	return 1;
}

static int status(struct wlan *w)
{
	struct wlan_link l;
	int e;

	if ((e = wlan_get_link(w, &l)) < 0)
		return fail("status", e);
	if (!l.up)
		printf("off\n");
	else if (!l.joined)
		printf("on\n");
	else
		printf("joined %s %d dBm%s\n", l.ssid, l.rssi, l.carrier ? "" : ", no link");
	return 0;
}

static int watch(struct wlan *w, int secs)
{
	long long until = secs ? now_ms() + secs * 1000LL : 0;
	struct wlan_ev ev;

	for (;;) {
		long long left = until ? until - now_ms() : 1000;

		if (left <= 0)
			return 0;
		if (!next_event(w, &ev, left))
			continue;
		switch (ev.type) {
		case WLAN_EV_SCAN_DONE: printf("scan done\n"); break;
		case WLAN_EV_SCAN_FAILED: printf("scan cut short\n"); break;
		case WLAN_EV_JOINED: printf("joined\n"); break;
		case WLAN_EV_JOIN_FAILED: printf("join failed: %s\n", wlan_why(&ev)); break;
		case WLAN_EV_LEFT: printf("left: %s (reason %d)\n", wlan_why(&ev), ev.reason); break;
		}
		fflush(stdout);
	}
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "";
	struct wlan w;
	int e;

	if (!*cmd || !strcmp(cmd, "-h") || !strcmp(cmd, "help")) {
		fprintf(stderr, "usage: beat-wlan scan | connect NAME | disconnect | up | down | status | wait [S]\n");
		return 1;
	}
	if ((e = wlan_open(&w)) < 0)
		return fail(WLAN_IF, e);
	if (!strcmp(cmd, "scan"))
		return scan(&w);
	if (!strcmp(cmd, "connect") && argc > 2)
		return join(&w, argv[2]);
	if (!strcmp(cmd, "disconnect"))
		return (e = wlan_disconnect(&w)) < 0 ? fail("disconnect", e) : 0;
	if (!strcmp(cmd, "up") || !strcmp(cmd, "down"))
		return (e = wlan_set_up(&w, cmd[0] == 'u')) < 0 ? fail(cmd, e) : 0;
	if (!strcmp(cmd, "status"))
		return status(&w);
	if (!strcmp(cmd, "wait"))
		return watch(&w, argc > 2 ? atoi(argv[2]) : 0);
	fprintf(stderr, "beat-wlan: what is %s? (beat-wlan help)\n", cmd);
	return 1;
}
