/* Settings: Mainframe's built-in settings app.  Wi-Fi goes through the
 * kernel's Wi-Fi interface (nl80211: rootfs/wlan.c, as beat-wlan); the rest
 * through the system's own tools (beat-wifi for the hotspot, beat-bt,
 * beat-clock) and the board's sysfs files, so what it does is what those do
 * from Terminal.  Mainframe's own settings (theme, screen, keys, clock) go to
 * /etc/mainframe.conf and the shell is told (BM_PREFS).
 *
 * Passwords are typed here, on the board.  A Wi-Fi password goes to the
 * kernel and is saved (/etc/wifi.conf, root only) once the join worked; the
 * hotspot's goes to beat-wifi on its stdin, never on a command line. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <linux/input-event-codes.h>
#include "kit.h"
#include "ui.h"
#include "wallpaper.h"
#include "../rootfs/wlan.h"

#define LINK "/sys/bus/platform/devices/50e00000.beat-link/"
#define TZ_FILE "/etc/TZ"
#define AP_ADDR "192.168.4.1"

static struct beat_app app;

/* ---- small helpers ---- */

static long long mono_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* The first line of a small file (sysfs, /etc), kept for 300 ms: drawing a
 * page asks for the same few files many times, and each open costs. */
#define NCACHE 24
static struct { char path[64], line[96]; long long at; } lines[NCACHE];
static int next_line;

static void forget_lines(void)
{
	for (int i = 0; i < NCACHE; i++)
		lines[i].path[0] = 0;
}

static void read_line(const char *path, char *buf, size_t n)
{
	long long now = mono_ms();
	FILE *f;
	int i;

	for (i = 0; i < NCACHE; i++)
		if (!strcmp(lines[i].path, path) && now - lines[i].at < 300) {
			snprintf(buf, n, "%s", lines[i].line);
			return;
		}
	buf[0] = 0;
	if ((f = fopen(path, "r"))) {
		if (!fgets(buf, n, f))
			buf[0] = 0;
		fclose(f);
	}
	buf[strcspn(buf, "\n")] = 0;
	if (strlen(path) < sizeof(lines[0].path)) {
		i = next_line++ % NCACHE;
		snprintf(lines[i].path, sizeof(lines[i].path), "%s", path);
		snprintf(lines[i].line, sizeof(lines[i].line), "%s", buf);
		lines[i].at = now;
	}
}

static int write_str(const char *path, const char *s)
{
	FILE *f = fopen(path, "w");
	int ok;

	forget_lines();
	if (!f)
		return -1;
	ok = fputs(s, f) >= 0;
	return fclose(f) == 0 && ok ? 0 : -1;
}

static int exists(const char *path)
{
	return access(path, F_OK) == 0;
}

static void ip_of(const char *ifname, char *buf, size_t n)
{
	struct ifreq r;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	buf[0] = 0;
	memset(&r, 0, sizeof(r));
	snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", ifname);
	if (s >= 0 && !ioctl(s, SIOCGIFADDR, &r))
		snprintf(buf, n, "%s", inet_ntoa(((struct sockaddr_in *)&r.ifr_addr)->sin_addr));
	if (s >= 0)
		close(s);
}

static void disk(const char *path, char *buf, size_t n)
{
	struct statvfs s;
	char a[16], b[16];

	if (statvfs(path, &s) || !s.f_blocks) {
		snprintf(buf, n, "-");
		return;
	}
	kit_size(a, sizeof(a), (unsigned long long)s.f_bavail * s.f_frsize);
	kit_size(b, sizeof(b), (unsigned long long)s.f_blocks * s.f_frsize);
	snprintf(buf, n, "%s free of %s", a, b);
}

static int mounted(const char *dir)	/* (only /data is asked: kept for 2 s) */
{
	static long long at = -10000;
	static int m;
	char line[256], pat[64];
	FILE *f;

	if (mono_ms() - at < 2000)
		return m;
	at = mono_ms();
	m = 0;
	f = fopen("/proc/mounts", "r");
	snprintf(pat, sizeof(pat), " %s ", dir);
	while (f && fgets(line, sizeof(line), f))
		if (strstr(line, pat))
			m = 1;
	if (f)
		fclose(f);
	return m;
}

static long meminfo(const char *key)
{
	char line[128];
	long v = -1;
	FILE *f = fopen("/proc/meminfo", "r");

	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, key, strlen(key)))
			v = atol(line + strlen(key));
	if (f)
		fclose(f);
	return v;
}

/* the last line a command printed (its error, when it failed) */
static const char *last_line(char *out)
{
	char *e = out + strlen(out), *l;

	while (e > out && e[-1] == '\n')
		*--e = 0;
	l = strrchr(out, '\n');
	return l ? l + 1 : out;
}

/* the settings the shell keeps changed: tell it */
static void shell_prefs(unsigned what)
{
	beat_app_prefs(&app, what);
}

static int clock_set(void)
{
	return time(NULL) > 1767225600;	/* after 2026-01-01: beat-clock has run, or it was set here */
}

/* ---- the time zone: /etc/TZ holds a POSIX TZ ("UTC-7" is UTC+7, "UTC-5:30" UTC+5:30) ---- */

static int tz_minutes(void)
{
	char tz[32], *p;
	int sign = 1, h, m = 0;

	read_line(TZ_FILE, tz, sizeof(tz));
	if (strncmp(tz, "UTC", 3))
		return 0;
	p = tz + 3;
	if (*p == '-' || *p == '+')
		sign = *p++ == '-' ? 1 : -1;	/* (POSIX: the other way round) */
	h = atoi(p);
	if ((p = strchr(p, ':')))
		m = atoi(p + 1);
	return sign * (h * 60 + m);
}

static void tz_apply(void)
{
	char tz[32];

	read_line(TZ_FILE, tz, sizeof(tz));
	if (tz[0])
		setenv("TZ", tz, 1);
	else
		unsetenv("TZ");
	tzset();
}

static void tz_name(int min, char *buf, size_t n)
{
	int a = min < 0 ? -min : min;

	if (!min)
		snprintf(buf, n, "UTC");
	else if (a % 60)
		snprintf(buf, n, "UTC%c%d:%02d", min < 0 ? '-' : '+', a / 60, a % 60);
	else
		snprintf(buf, n, "UTC%c%d", min < 0 ? '-' : '+', a / 60);
}

static const struct { short min; const char *where; } zones[] = {
	{ -720, "Baker Island" }, { -660, "Pago Pago" }, { -600, "Honolulu" },
	{ -540, "Anchorage" }, { -480, "Los Angeles, Vancouver" }, { -420, "Denver, Phoenix" },
	{ -360, "Chicago, Mexico City" }, { -300, "New York, Toronto, Bogota" },
	{ -240, "Halifax, Santiago, Caracas" }, { -210, "Newfoundland" },
	{ -180, "Sao Paulo, Buenos Aires" }, { -120, "South Georgia" }, { -60, "Azores, Cape Verde" },
	{ 0, "London, Lisbon, Accra" }, { 60, "Paris, Berlin, Lagos" },
	{ 120, "Cairo, Athens, Johannesburg" }, { 180, "Moscow, Istanbul, Nairobi" },
	{ 210, "Tehran" }, { 240, "Dubai, Baku" }, { 270, "Kabul" }, { 300, "Karachi, Tashkent" },
	{ 330, "India, Sri Lanka" }, { 345, "Kathmandu" }, { 360, "Dhaka, Almaty" },
	{ 390, "Yangon" }, { 420, "Jakarta, Bangkok, Hanoi" },
	{ 480, "Singapore, Beijing, Perth" }, { 540, "Tokyo, Seoul, Jayapura" },
	{ 570, "Adelaide, Darwin" }, { 600, "Sydney, Brisbane, Guam" }, { 660, "Noumea, Solomon Is." },
	{ 720, "Auckland, Fiji" }, { 780, "Tonga, Samoa" }, { 840, "Kiribati (Line Is.)" },
};
#define NZONES (int)(sizeof(zones) / sizeof(zones[0]))


/* ---- pages ----
 *
 * No pop-ups for choices: a row with a value to pick shows it as
 * "<  value  >" and A/D (or the arrows) change it in place; Enter steps to
 * the next one.  What is going on, and what went wrong, shows in the line at
 * the bottom.  Something that cannot be undone (forget, restart) asks for
 * Enter a second time there.  Only typing (passwords, names) opens a box. */

enum {
	P_MAIN, P_WIFI, P_NETS, P_HOTSPOT, P_BT, P_BTDEV, P_DISPLAY, P_THEME, P_KEYS, P_TIME,
	P_STORAGE, P_ABOUT, P_POWER, NPAGES
};

struct page {
	const char *title, *hint;
	lv_obj_t *obj;
	struct kit_list *list;
	int back;			/* the page Esc goes to */
	int live;			/* refreshed every second while on screen */
	int (*adjust)(int i, int dir);	/* A/D on row i: dir -1, +1; NEXT (Enter): the next, round */
};
#define NEXT 2

static struct page pages[NPAGES];
static int cur = P_MAIN;
static lv_obj_t *foot;			/* the bottom line: the page's keys, or news */
static lv_timer_t *foot_timer;
static int busy;			/* a command is running (one at a time) */
static int wjob;			/* a Wi-Fi scan or join is running (WJ_*) */
static int news;			/* the bottom line says something, not the keys */

static void show(int p);
static void refresh(void)
{
	kit_list_refresh(pages[cur].list);
}

static void foot_hint(void)
{
	lv_label_set_text(foot, pages[cur].hint);
	lv_obj_set_style_text_color(foot, UI_DIM, 0);
	news = 0;
}

static void foot_restore(lv_timer_t *t)
{
	(void)t;
	lv_timer_pause(foot_timer);
	if (!busy)
		foot_hint();
}

/* news in the bottom line: for a few seconds, or (secs 0) until a key */
static void say(const char *text, int secs)
{
	news = 1;
	lv_label_set_text(foot, text);
	lv_obj_set_style_text_color(foot, UI_ACCENT, 0);
	if (secs) {
		lv_timer_set_period(foot_timer, secs * 1000);
		lv_timer_reset(foot_timer);
		lv_timer_resume(foot_timer);
	} else
		lv_timer_pause(foot_timer);
}

/* Enter twice: the first time arms it (and says what it will do) */
static int armed_page = -1, armed_row = -1;

static int armed(int i, const char *what)
{
	char msg[96];

	if (armed_page == cur && armed_row == i) {
		armed_page = armed_row = -1;
		return 1;
	}
	armed_page = cur;
	armed_row = i;
	snprintf(msg, sizeof(msg), "Enter again to %s", what);
	say(msg, 0);
	return 0;
}

static void disarm(void)
{
	if (armed_page < 0)
		return;
	armed_page = armed_row = -1;
	if (!busy)
		foot_hint();
}

/* run a command in the background, saying what it does meanwhile */
static int run(const char *const argv[], const char *input, kit_done_fn done, void *ud, const char *doing)
{
	if (busy || wjob) {
		say("Still working: a moment...", 2);
		return -1;
	}
	busy = 1;
	if (doing)
		say(doing, 0);
	if (kit_run(argv, input, done, ud)) {
		busy = 0;
		say("That could not start.", 4);
		return -1;
	}
	return 0;
}

/* the command is done: the bottom line goes back to the keys, or says why it failed */
static void job_end(int status, char *out, const char *(*explain)(const char *))
{
	const char *l;

	busy = 0;
	forget_lines();		/* the command changed things: read them again */
	refresh();
	if (status == 0) {
		foot_hint();
		return;
	}
	l = last_line(out);
	if (explain)
		l = explain(l);
	say(l[0] ? l : "That did not work.", 0);	/* (until a key: it may come while no one looks) */
}

static void cmd_done(int status, char *out, void *ud)
{
	job_end(status, out, (const char *(*)(const char *))ud);
}

/* the next value of a choice of n: dir -1/+1 stops at the ends, NEXT goes round */
static int step(int now, int n, int dir)
{
	if (dir == NEXT)
		return (now + 1) % n;
	now += dir;
	return now < 0 ? 0 : now >= n ? n - 1 : now;
}

/* a value that A/D change */
static void choice(char *d, size_t dn, const char *value)
{
	snprintf(d, dn, LV_SYMBOL_LEFT "  %s  " LV_SYMBOL_RIGHT, value);
}

/* ---- Wi-Fi: wlan0 through nl80211 (rootfs/wlan.c), the hotspot through beat-wifi ---- */

static struct wlan wl;
static int wl_open;			/* wl is open (wlan0 exists) */
static struct wlan_link wlk;		/* the link, read at most every 300 ms */
static long long wlk_at;

/* what a scan or a join is waiting for (events, in wl_tick) */
enum { WJ_NONE, WJ_SCAN, WJ_JOIN, WJ_ADDR };
static long long wjob_until;
static lv_timer_t *wl_timer;

static const struct wlan_link *wl_link(void)
{
	long long now = mono_ms();

	if (!wl_open)
		wl_open = wlan_open(&wl) == 0;
	if (wl_open && now - wlk_at > 300) {
		if (wlan_get_link(&wl, &wlk) < 0)
			memset(&wlk, 0, sizeof(wlk));
		wlk_at = now;
	}
	return &wlk;
}

static void wl_forget(void)
{
	wlk_at = 0;
}

static int wifi_radio_on(void)
{
	return wl_link()->up;
}

static int wifi_connected(char *name, size_t n, int *rssi)
{
	const struct wlan_link *l = wl_link();

	if (!l->joined)
		return 0;
	if (name)
		snprintf(name, n, "%s", l->ssid);
	if (rssi)
		*rssi = l->rssi;
	return 1;
}

static const char *signal_word(int rssi)
{
	return rssi >= -55 ? "strong" : rssi >= -67 ? "good" : rssi >= -75 ? "fair" : "weak";
}

/* the hotspot: "off", "starting NAME", "on NAME N clients RX TX", "failed" */
static int ap_on(int *clients)
{
	char st[96], *last[4] = { 0 };

	read_line(LINK "wifi_ap", st, sizeof(st));
	if (strncmp(st, "on ", 3))
		return 0;
	/* (the name may hold spaces: the last four words are N clients RX TX) */
	for (char *t = strtok(st + 3, " "); t; t = strtok(NULL, " ")) {
		last[0] = last[1];
		last[1] = last[2];
		last[2] = last[3];
		last[3] = t;
	}
	if (clients)
		*clients = last[0] ? atoi(last[0]) : 0;
	return 1;
}

/* the first line of a saved network's file: its name (nothing else is read) */
static int saved_name(const char *file, char *buf, size_t n)
{
	read_line(file, buf, n);
	return buf[0] != 0;
}

static int saved_network(char *buf, size_t n)
{
	return saved_name("/etc/wifi-eap.conf", buf, n) || saved_name("/etc/wifi.conf", buf, n);
}

/* an enterprise join (beat-wifi on): hart 0's reasons in words */
static const char *wifi_explain(const char *l)
{
	static char msg[96];
	const char *r = strstr(l, "reason ");
	int n = r ? atoi(r + 7) : -1;

	if (n == 15 || n == 204 || n == 202 || n == 2 || n == 23)
		return "Could not join: is the login right?";
	if (n == 201 || n == 210 || n == 211 || n == 212)
		return "That network is not in range now.";
	if (n >= 0) {
		snprintf(msg, sizeof(msg), "Could not join (reason %d).", n);
		return msg;
	}
	return l;
}

static char join_ssid[33];
static char join_pass[64];
static int join_save;			/* a new network: save it once joined */

static void wifi_short(char *buf, size_t n)
{
	const struct wlan_link *l = wl_link();

	if (wjob == WJ_JOIN)
		snprintf(buf, n, "Joining...");
	else if (l->joined)
		snprintf(buf, n, "%s", l->ssid);
	else if (!l->up)
		snprintf(buf, n, "Off");
	else
		snprintf(buf, n, "Not connected");
}

/* networks from the last scan */
struct net {
	int rssi, sec;
	char ssid[33];
};
static struct net nets[32];
static int nnets;

enum { W_ONOFF, W_NETWORK, W_ADDRESS, W_FIND, W_SAVED, W_HOTSPOT, W_N };
static const char *const wifi_items[] = {
	"Wi-Fi", "Network", "Address", "Find networks", "Saved network", "Hotspot",
};

static void wifi_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	const struct wlan_link *l = wl_link();
	int clients = 0;

	(void)ud;
	snprintf(t, tn, "%s", wifi_items[i]);
	switch (i) {
	case W_ONOFF:
		*icon = LV_SYMBOL_WIFI;
		choice(d, dn, !l->up ? "Off" : wjob == WJ_JOIN ? "Joining" : "On");
		break;
	case W_NETWORK:
		if (l->joined && !l->carrier)
			snprintf(d, dn, "%.22s, reconnecting", l->ssid);
		else if (l->joined)
			snprintf(d, dn, "%.24s, %s", l->ssid, signal_word(l->rssi));
		else
			wifi_short(d, dn);
		break;
	case W_ADDRESS:
		ip_of(WLAN_IF, d, dn);
		if (!d[0])
			snprintf(d, dn, wjob == WJ_ADDR ? "Getting one..." : "-");
		break;
	case W_FIND:
		*icon = LV_SYMBOL_REFRESH;
		break;
	case W_SAVED:
		if (!saved_network(d, dn))
			snprintf(d, dn, "None");
		break;
	case W_HOTSPOT:
		*icon = LV_SYMBOL_UPLOAD;
		if (ap_on(&clients))
			snprintf(d, dn, "On, %d device%s", clients, clients == 1 ? "" : "s");
		else
			snprintf(d, dn, "Off");
		break;
	}
}

/* the network, for next boot: name and password, readable by root only */
static void join_remember(void)
{
	FILE *f;
	int fd = open("/etc/wifi.conf.new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

	if (fd < 0 || !(f = fdopen(fd, "w"))) {
		if (fd >= 0)
			close(fd);
		return;
	}
	fprintf(f, "%s\n%s\n", join_ssid, join_pass);
	fflush(f);
	fsync(fd);
	fclose(f);
	unlink("/etc/wifi-eap.conf");	/* (one saved network) */
	rename("/etc/wifi.conf.new", "/etc/wifi.conf");
	sync();
}

static void wjob_start(int job, int secs)
{
	struct wlan_ev ev;

	if (job == WJ_SCAN || job == WJ_JOIN)
		while (wlan_event(&wl, &ev) > 0)
			;	/* (old news: a scan or a join from elsewhere) */
	wjob = job;
	wjob_until = mono_ms() + secs * 1000LL;
	wl_forget();		/* (the radio may have just come on) */
	lv_timer_resume(wl_timer);
}

static void wjob_end(void)
{
	wjob = WJ_NONE;
	memset(join_pass, 0, sizeof(join_pass));
	lv_timer_pause(wl_timer);
	wl_forget();
	forget_lines();
	refresh();
}

static void scan_results(void)
{
	struct wlan_net found[32];
	int n = wlan_results(&wl, found, 32);

	nnets = 0;
	for (int i = 0; i < n; i++) {
		nets[nnets].rssi = found[i].rssi;
		nets[nnets].sec = found[i].sec;
		snprintf(nets[nnets].ssid, sizeof(nets[nnets].ssid), "%s", found[i].ssid);
		nnets++;
	}
	kit_list_set_count(pages[P_NETS].list, nnets);
	kit_list_set_sel(pages[P_NETS].list, 0);
}

static void wl_tick(lv_timer_t *t)
{
	struct wlan_ev ev;
	char msg[96], ip[40];

	(void)t;
	while (wlan_event(&wl, &ev) > 0) {
		wl_forget();
		if (wjob == WJ_SCAN && (ev.type == WLAN_EV_SCAN_DONE || ev.type == WLAN_EV_SCAN_FAILED)) {
			wjob_end();
			scan_results();
			foot_hint();
			show(P_NETS);
			if (ev.type == WLAN_EV_SCAN_FAILED)
				say("The scan was cut short: these are the networks found.", 5);
			return;
		}
		if (wjob == WJ_JOIN && ev.type == WLAN_EV_JOINED) {
			if (join_save)
				join_remember();
			memset(join_pass, 0, sizeof(join_pass));
			wjob_start(WJ_ADDR, 15);
			snprintf(msg, sizeof(msg), "Joined %.30s. Getting an address...", join_ssid);
			say(msg, 0);
			if (cur == P_NETS)
				show(P_WIFI);
			refresh();
		} else if (wjob == WJ_JOIN && ev.type == WLAN_EV_JOIN_FAILED) {
			if (ev.status == 15)
				snprintf(msg, sizeof(msg), "Wrong password for %.30s.", join_ssid);
			else if (ev.status == -1 && ev.timeout)
				snprintf(msg, sizeof(msg), "%.30s is not in range now.", join_ssid);
			else
				snprintf(msg, sizeof(msg), "Could not join %.30s: %s.", join_ssid, wlan_why(&ev));
			wjob_end();
			say(msg, 0);	/* (until a key) */
			return;
		} else if (ev.type == WLAN_EV_LEFT && ev.by_ap && wjob == WJ_NONE) {
			say("The network sent the board away.", 5);
		}
	}
	if (wjob == WJ_ADDR) {
		ip_of(WLAN_IF, ip, sizeof(ip));
		if (ip[0]) {
			snprintf(msg, sizeof(msg), "Connected to %.30s: %s", join_ssid, ip);
			wjob_end();
			say(msg, 6);
			return;
		}
	}
	if (wjob != WJ_NONE && mono_ms() > wjob_until) {
		int was = wjob;

		wjob_end();
		if (was == WJ_SCAN)
			say("The radio did not answer the scan. Try again.", 5);
		else if (was == WJ_JOIN)
			say("No answer from the network. Is it in range?", 0);
		else
			say("Joined, but no address yet (DHCP keeps trying).", 6);
	}
}

static int wifi_busy(void)
{
	if (!busy && wjob == WJ_NONE)
		return 0;
	say("Still working: a moment...", 2);
	return 1;
}

static void wifi_scan(void)
{
	int e;

	if (wifi_busy())
		return;
	wl_link();
	if (!wl_open) {
		say("No Wi-Fi card (wlan0).", 5);
		return;
	}
	if ((e = wlan_scan(&wl)) < 0) {
		say(strerror(-e), 5);
		return;
	}
	wjob_start(WJ_SCAN, 15);
	say("Finding networks...", 0);
	refresh();
}

/* join join_ssid with join_pass (wiped once the answer comes) */
static void join_go(int save)
{
	char msg[64];
	int e;

	if (wifi_busy())
		return;
	wl_link();
	if (!wl_open) {
		say("No Wi-Fi card (wlan0).", 5);
		return;
	}
	join_save = save;
	wjob_start(WJ_JOIN, 50);
	if ((e = wlan_connect(&wl, join_ssid, join_pass[0] ? join_pass : NULL)) < 0) {
		wjob_end();
		say(e == -EINVAL ? "That name or password is not one Wi-Fi takes." : strerror(-e), 5);
		return;
	}
	snprintf(msg, sizeof(msg), "Joining %.30s...", join_ssid);
	say(msg, 0);
	refresh();
}

static void join_password(const char *text, void *ud)
{
	(void)ud;
	if (!text)
		return;
	if (strlen(text) < 8) {
		say("A Wi-Fi password has at least 8 characters.", 5);
		return;
	}
	snprintf(join_pass, sizeof(join_pass), "%s", text);
	join_go(1);
}

static void nets_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	char now_on[40];

	(void)ud;
	*icon = LV_SYMBOL_WIFI;
	snprintf(t, tn, "%s", nets[i].ssid);
	if (wifi_connected(now_on, sizeof(now_on), NULL) && !strcmp(now_on, nets[i].ssid))
		snprintf(d, dn, "connected");
	else if (wjob == WJ_JOIN && !strcmp(join_ssid, nets[i].ssid))
		snprintf(d, dn, "joining...");
	else
		snprintf(d, dn, "%s, %s", signal_word(nets[i].rssi), wlan_sec_name(nets[i].sec));
}

static void nets_enter(int i)
{
	char title[80];

	if (nets[i].sec & WLAN_S_ENT) {
		say("Work/school network: use beat-wifi connect-eap", 6);
		return;
	}
	if (nets[i].sec == WLAN_S_WEP) {
		say("WEP is not safe and not supported.", 5);
		return;
	}
	snprintf(join_ssid, sizeof(join_ssid), "%s", nets[i].ssid);
	if (!nets[i].sec) {
		if (armed(i, "join this open network"))
			join_pass[0] = 0, join_go(1);
		return;
	}
	snprintf(title, sizeof(title), "Password for %.40s", join_ssid);
	kit_input(title, "", 1, join_password, NULL);
}

/* the saved network (/etc/wifi.conf: name, password), joined */
static int join_saved(void)
{
	FILE *f = fopen("/etc/wifi.conf", "r");
	int ok = 0;

	if (!f)
		return 0;
	if (fgets(join_ssid, sizeof(join_ssid), f)) {
		join_ssid[strcspn(join_ssid, "\n")] = 0;
		if (!fgets(join_pass, sizeof(join_pass), f))
			join_pass[0] = 0;
		join_pass[strcspn(join_pass, "\n")] = 0;
		ok = join_ssid[0] != 0;
	}
	fclose(f);
	if (ok)
		join_go(0);
	else
		memset(join_pass, 0, sizeof(join_pass));
	return ok;
}

static void wifi_power(int on)
{
	static const char *const eap[] = { "beat-wifi", "on", NULL };
	static const char *const down[] = { "beat-wifi", "off", NULL };
	char name[40], msg[64];

	if (!on) {
		if (wjob != WJ_NONE)
			wjob_end();
		run(down, NULL, cmd_done, NULL, ap_on(NULL) ? "Turning Wi-Fi and the hotspot off..." :
		    "Turning Wi-Fi off...");
	} else if (exists("/etc/wifi-eap.conf") && saved_network(name, sizeof(name))) {
		snprintf(msg, sizeof(msg), "Joining %.30s...", name);
		run(eap, NULL, cmd_done, (void *)wifi_explain, msg);
	} else if (!join_saved()) {
		wlan_set_up(&wl, 1);
		wifi_scan();	/* nothing saved: pick one */
	}
}

static int wifi_adjust(int i, int dir)
{
	int on = wifi_radio_on();

	if (i != W_ONOFF)
		return 0;
	if (dir == NEXT)
		wifi_power(!on);
	else if (dir < 0 && on)
		wifi_power(0);
	else if (dir > 0 && !wifi_connected(NULL, 0, NULL) && wjob == WJ_NONE)
		wifi_power(1);	/* (on but not joined: join the saved one) */
	return 1;
}

static void wifi_enter(int i)
{
	static const char *const forget[] = { "beat-wifi", "forget", NULL };
	char name[40], q[64];

	switch (i) {
	case W_NETWORK:
		if (!wifi_connected(NULL, 0, NULL))
			wifi_scan();
		break;
	case W_FIND:
		wifi_scan();
		break;
	case W_SAVED:
		if (!saved_network(name, sizeof(name))) {
			say("Nothing saved: joining a network saves it.", 4);
			break;
		}
		snprintf(q, sizeof(q), "forget %.30s", name);
		if (armed(i, q))
			run(forget, NULL, cmd_done, NULL, "Forgetting...");
		break;
	case W_HOTSPOT:
		show(P_HOTSPOT);
		break;
	}
}

/* ---- the hotspot ---- */

enum { H_ONOFF, H_SETUP, H_SHARE, H_ADDRESS, H_FORGET, H_N };
static const char *const ap_items[] = {
	"Hotspot", "Name and password", "Share the internet", "The board's address", "Forget the hotspot",
};
static char ap_name[33];
static char ap_pass[64];

static void hotspot_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	char name[40], v[24];
	int clients = 0;

	(void)ud;
	snprintf(t, tn, "%s", ap_items[i]);
	switch (i) {
	case H_ONOFF:
		*icon = LV_SYMBOL_UPLOAD;
		if (ap_on(&clients)) {
			snprintf(v, sizeof(v), "On, %d device%s", clients, clients == 1 ? "" : "s");
			choice(d, dn, v);
		} else
			choice(d, dn, "Off");
		break;
	case H_SETUP:
		*icon = LV_SYMBOL_EDIT;
		if (saved_name("/etc/wifi-ap.conf", name, sizeof(name)))
			snprintf(d, dn, "%.24s", name);
		else
			snprintf(d, dn, "Not set up");
		break;
	case H_SHARE:
		choice(d, dn, exists("/etc/wifi-share") ? "On" : "Off");
		break;
	case H_ADDRESS:
		snprintf(d, dn, "%s", ap_on(NULL) ? AP_ADDR : "-");
		break;
	}
}

static void ap_password(const char *text, void *ud)
{
	static const char *argv[] = { "beat-wifi", "ap", ap_name, NULL };
	char input[80];
	size_t n;

	(void)ud;
	if (!text)
		return;
	n = strlen(text);
	if (n && (n < 8 || n > 63)) {
		say("8 to 63 characters, or none (open).", 5);
		return;
	}
	snprintf(ap_pass, sizeof(ap_pass), "%s", text);
	/* kept, so the switch can start it again (and it starts at boot) */
	snprintf(input, sizeof(input), "%s\ny\n", ap_pass);
	memset(ap_pass, 0, sizeof(ap_pass));
	run(argv, input, cmd_done, NULL, n ? "Starting the hotspot..." : "Starting an open hotspot...");
	memset(input, 0, sizeof(input));
}

static void ap_named(const char *text, void *ud)
{
	(void)ud;
	if (!text)
		return;
	if (!text[0] || strlen(text) > 32) {
		say("A name has 1 to 32 characters.", 4);
		return;
	}
	snprintf(ap_name, sizeof(ap_name), "%s", text);
	kit_input("Password: 8 or more (empty: anyone can join)", "", 1, ap_password, NULL);
}

static void ap_setup(void)
{
	char def[40];

	if (!saved_name("/etc/wifi-ap.conf", def, sizeof(def)))
		gethostname(def, sizeof(def));
	kit_input("Hotspot name", def, 0, ap_named, NULL);
}

static void ap_power(int on)
{
	static const char *const up[] = { "beat-wifi", "ap-on", NULL };
	static const char *const down[] = { "beat-wifi", "ap-off", NULL };

	if (!on)
		run(down, NULL, cmd_done, NULL, "Stopping the hotspot...");
	else if (exists("/etc/wifi-ap.conf"))
		run(up, NULL, cmd_done, NULL, "Starting the hotspot...");
	else
		ap_setup();	/* first time: a name and a password */
}

static void share(int on)
{
	static const char *const up[] = { "beat-wifi", "share", "on", NULL };
	static const char *const down[] = { "beat-wifi", "share", "off", NULL };

	run(on ? up : down, NULL, cmd_done, NULL, NULL);
}

static int hotspot_adjust(int i, int dir)
{
	int on;

	if (i == H_ONOFF)
		on = ap_on(NULL);
	else if (i == H_SHARE)
		on = exists("/etc/wifi-share");
	else
		return 0;
	if (dir != NEXT && (dir > 0) == on)
		return 1;	/* already so */
	if (i == H_ONOFF)
		ap_power(!on);
	else
		share(!on);
	return 1;
}

static void hotspot_enter(int i)
{
	static const char *const forget[] = { "beat-wifi", "forget-ap", NULL };

	if (i == H_SETUP)
		ap_setup();
	else if (i == H_FORGET) {
		if (!exists("/etc/wifi-ap.conf"))
			say("No hotspot is saved.", 3);
		else if (armed(i, "forget the hotspot"))
			run(forget, NULL, cmd_done, NULL, "Forgetting...");
	}
}

/* ---- Bluetooth: beat-bt status, read on each visit and after each change ---- */

static char bt_addr[32], bt_name[64];
static int bt_on, bt_known;

static void bt_parse(int status, char *out, void *ud)
{
	char *l, *save = NULL;

	(void)ud;
	bt_addr[0] = bt_name[0] = 0;
	bt_on = 0;
	bt_known = 1;
	if (status == 0)
		for (l = strtok_r(out, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			if (!strncmp(l, "hci0 ", 5))
				snprintf(bt_addr, sizeof(bt_addr), "%.17s", l + 5);
			else if (!strncmp(l, "name: ", 6))
				snprintf(bt_name, sizeof(bt_name), "%s", l + 6);
			else if (!strncmp(l, "settings:", 9))
				bt_on = strstr(l, "powered") != NULL;
		}
	refresh();
}

static void bt_reload(void)
{
	static const char *const argv[] = { "beat-bt", "status", NULL };

	kit_run(argv, NULL, bt_parse, NULL);	/* (quietly, beside whatever runs) */
}

/* devices from the last scan: "le         -60 dBm  AA:BB:CC:DD:EE:FF  name" */
struct btdev {
	int rssi;
	char kind[12], addr[18], name[40];
};
static struct btdev btdevs[24];
static int nbtdevs;

enum { B_ONOFF, B_NAME, B_VISIBLE, B_FIND, B_ADDRESS, B_N };
static const char *const bt_items[] = {
	"Bluetooth", "Name", "Visible to others for 60 s", "Find devices nearby", "Address",
};

static void bt_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	(void)ud;
	snprintf(t, tn, "%s", bt_items[i]);
	if (i == B_ONOFF) {
		*icon = LV_SYMBOL_BLUETOOTH;
		if (!bt_known)
			snprintf(d, dn, "...");
		else if (!bt_addr[0])
			snprintf(d, dn, "Not found");
		else
			choice(d, dn, bt_on ? "On" : "Off");
	} else if (i == B_NAME) {
		*icon = LV_SYMBOL_EDIT;
		snprintf(d, dn, "%.28s", bt_name);
	} else if (i == B_FIND)
		*icon = LV_SYMBOL_REFRESH;
	else if (i == B_ADDRESS)
		snprintf(d, dn, "%s", bt_addr);
}

static void bt_cmd_done(int status, char *out, void *ud)
{
	job_end(status, out, NULL);
	bt_reload();
	if (status == 0 && ud)
		say(ud, 5);
}

static void bt_rename(const char *text, void *ud)
{
	static char name[64];
	static const char *argv[] = { "beat-bt", "name", name, NULL };

	(void)ud;
	if (!text || !text[0])
		return;
	snprintf(name, sizeof(name), "%s", text);
	run(argv, NULL, bt_cmd_done, NULL, "Renaming...");
}

static void btscan_done(int status, char *out, void *ud)
{
	char *l, *save = NULL;

	(void)ud;
	nbtdevs = 0;
	if (status != 0) {
		job_end(status, out, NULL);
		return;
	}
	for (l = strtok_r(out, "\n", &save); l && nbtdevs < 24; l = strtok_r(NULL, "\n", &save)) {
		struct btdev *b = &btdevs[nbtdevs];
		char kind[12], addr[20];
		int rssi, off = 0, dup = 0;
		if (sscanf(l, "%11s %d dBm %19s %n", kind, &rssi, addr, &off) < 3 || strlen(addr) != 17)
			continue;
		for (int k = 0; k < nbtdevs; k++)
			if (!strcmp(btdevs[k].addr, addr))
				dup = 1;
		if (dup)
			continue;
		snprintf(b->kind, sizeof(b->kind), "%s", kind);
		snprintf(b->addr, sizeof(b->addr), "%s", addr);
		snprintf(b->name, sizeof(b->name), "%s", off ? l + off : "");
		b->rssi = rssi;
		nbtdevs++;
	}
	busy = 0;
	kit_list_set_count(pages[P_BTDEV].list, nbtdevs);
	kit_list_set_sel(pages[P_BTDEV].list, 0);
	show(P_BTDEV);
}

static void btdev_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	(void)ud;
	*icon = LV_SYMBOL_BLUETOOTH;
	snprintf(t, tn, "%s", btdevs[i].name[0] ? btdevs[i].name : btdevs[i].addr);
	snprintf(d, dn, "%s", signal_word(btdevs[i].rssi));
}

static void btdev_enter(int i)
{
	char msg[96];

	snprintf(msg, sizeof(msg), "%s  %s, %d dBm (pairing: later)", btdevs[i].addr,
		 strcmp(btdevs[i].kind, "classic") ? "LE" : "Classic", btdevs[i].rssi);
	say(msg, 6);
}

static void bt_power(int on)
{
	static const char *up[] = { "beat-bt", "on", NULL };
	static const char *down[] = { "beat-bt", "off", NULL };

	run(on ? up : down, NULL, bt_cmd_done, NULL, on ? "Turning Bluetooth on..." : "Turning Bluetooth off...");
}

static int bt_adjust(int i, int dir)
{
	if (i != B_ONOFF)
		return 0;
	if (bt_known && !bt_addr[0])
		say("No Bluetooth controller found.", 4);
	else if (dir == NEXT || (dir > 0) != bt_on)
		bt_power(dir == NEXT ? !bt_on : dir > 0);
	return 1;
}

static void bt_enter(int i)
{
	static const char *vis[] = { "beat-bt", "visible", "60", NULL };
	static const char *scan[] = { "beat-bt", "scan", "8", NULL };

	if (bt_known && !bt_addr[0]) {
		say("No Bluetooth controller found.", 4);
		bt_reload();
		return;
	}
	switch (i) {
	case B_NAME:
		kit_input("The name others see", bt_name, 0, bt_rename, NULL);
		break;
	case B_VISIBLE:
		if (!bt_on)
			say("Turn Bluetooth on first.", 3);
		else
			run(vis, NULL, bt_cmd_done, "Visible for 60 s: others can find the board.", NULL);
		break;
	case B_FIND:
		if (!bt_on)
			say("Turn Bluetooth on first.", 3);
		else
			run(scan, NULL, btscan_done, NULL, "Looking for devices (8 s)...");
		break;
	}
}

/* ---- Display ---- */

static lv_obj_t *bl_bar;
static const int dark_secs[] = { 30, 60, 120, 300, 600, 0 };
static const char *const dark_names[] = { "30 s", "1 min", "2 min", "5 min", "10 min", "Never" };
#define NDARK 6

static int backlight(void)
{
	char v[16];

	read_line(LINK "backlight", v, sizeof(v));
	return v[0] ? atoi(v) : 60;
}

static int dark_index(void)
{
	int s = pref_int("screen_off", 120);

	for (int i = 0; i < NDARK; i++)
		if (dark_secs[i] == s)
			return i;
	return 2;
}

static void display_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	char v[8];

	(void)ud;
	if (i == 0) {
		*icon = LV_SYMBOL_EYE_OPEN;
		snprintf(t, tn, "Brightness");
		snprintf(v, sizeof(v), "%d %%", backlight());
		choice(d, dn, v);
	} else {
		*icon = LV_SYMBOL_EYE_CLOSE;
		snprintf(t, tn, "Screen off after");
		choice(d, dn, dark_names[dark_index()]);
	}
}

static void set_backlight(int v)
{
	char s[8];

	if (v < 10)
		v = 10;
	if (v > 100)
		v = 100;
	snprintf(s, sizeof(s), "%d", v);
	write_str(LINK "backlight", s);
	lv_bar_set_value(bl_bar, v, LV_ANIM_OFF);
}

static void save_backlight(void)
{
	if (pref_int("backlight", -1) != backlight())
		pref_set_int("backlight", backlight());
}

static int display_adjust(int i, int dir)
{
	if (i == 0) {
		int b = backlight();
		set_backlight(dir == NEXT ? (b >= 100 ? 10 : b + 10) : b + dir * 10);
	} else {
		pref_set_int("screen_off", dark_secs[step(dark_index(), NDARK, dir)]);
		shell_prefs(PREF_SHELL);
	}
	return 1;
}

/* ---- Theme ---- */

static int accent_index(void)
{
	char v[16];

	pref_get("accent", "Blue", v, sizeof(v));
	for (int k = 0; k < ui_naccents; k++)
		if (!strcmp(v, ui_accents[k].name))
			return k;
	return 0;
}

static int is_light(void)
{
	char v[16];

	return !strcmp(pref_get("theme", "dark", v, sizeof(v)), "light");
}

static void theme_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	(void)ud;
	*icon = LV_SYMBOL_TINT;
	if (i == 0) {
		snprintf(t, tn, "Look");
		choice(d, dn, is_light() ? "Light" : "Dark");
	} else if (i == 1) {
		snprintf(t, tn, "Accent colour");
		choice(d, dn, ui_accents[accent_index()].name);
	} else {
		char w[WALL_NAME];
		*icon = LV_SYMBOL_IMAGE;
		snprintf(t, tn, "Wallpaper");
		choice(d, dn, wall_label(wall_get(w, sizeof(w))));
	}
}

/* the next wallpaper: pictures are scaled once, here (a big photo takes a moment) */
static void wall_step(int dir)
{
	static char list[WALL_MAX][WALL_NAME];
	char now[WALL_NAME], why[64];
	int n = wall_choices(list, WALL_MAX), at = 0, to;

	wall_get(now, sizeof(now));
	for (int i = 0; i < n; i++)
		if (!strcmp(list[i], now))
			at = i;
	to = step(at, n, dir);
	if (to == at) {
		if (n == 1 + 4)
			say("Your own: JPEG or PNG pictures in " WALL_DIR, 4);
		return;
	}
	if (!strncmp(list[to], "pic:", 4)) {
		say("Fitting the picture to the screen...", 0);
		lv_refr_now(NULL);
		if (wall_prepare(list[to], why, sizeof(why))) {
			char msg[160];
			snprintf(msg, sizeof(msg), "%s: %s", wall_label(list[to]), why);
			say(msg, 5);
			return;
		}
		foot_hint();
	}
	pref_set("wallpaper", list[to]);
}

static int theme_adjust(int i, int dir)
{
	if (i == 0) {
		int light = step(is_light(), 2, dir);
		if (light == is_light())
			return 1;
		pref_set("theme", light ? "light" : "dark");
	} else if (i == 2) {
		char before[WALL_NAME], after[WALL_NAME];
		wall_get(before, sizeof(before));
		wall_step(dir);
		if (!strcmp(before, wall_get(after, sizeof(after))))
			return 1;
	} else {
		int a = step(accent_index(), ui_naccents, dir);
		if (a == accent_index())
			return 1;
		pref_set("accent", ui_accents[a].name);
	}
	shell_prefs(PREF_THEME);	/* the shell recolours itself, then every app (this one too) */
	return 1;
}

/* ---- Keyboard ---- */

static const char *const repeat_keys[] = { "off", "slow", "normal", "fast" };
static const char *const repeat_names[] = { "Off", "Slow", "Normal", "Fast" };

static int repeat_index(void)
{
	char v[16];

	pref_get("key_repeat", "normal", v, sizeof(v));
	for (int k = 0; k < 4; k++)
		if (!strcmp(v, repeat_keys[k]))
			return k;
	return 2;
}

static void keys_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	(void)ud;
	if (i == 0) {
		*icon = LV_SYMBOL_KEYBOARD;
		snprintf(t, tn, "Key repeat");
		choice(d, dn, repeat_names[repeat_index()]);
	} else if (i == 1) {
		*icon = LV_SYMBOL_EDIT;
		snprintf(t, tn, "Try typing");
	} else {
		*icon = LV_SYMBOL_LIST;
		snprintf(t, tn, "Fn and Shift");
		snprintf(d, dn, "tap, hold, tap twice");
	}
}

static int keys_adjust(int i, int dir)
{
	if (i != 0)
		return 0;
	pref_set("key_repeat", repeat_keys[step(repeat_index(), 4, dir)]);
	shell_prefs(PREF_SHELL);
	return 1;
}

static void typed(const char *text, void *ud)
{
	(void)text;
	(void)ud;
}

static void keys_enter(int i)
{
	if (i == 1)
		kit_input("Type anything (nothing is kept)", "", 0, typed, NULL);
	else if (i == 2)
		say("Tap: next key. Hold: while held. Twice: lock.", 6);
}

/* ---- Date & time ---- */

enum { T_TIME, T_DATE, T_NET, T_ZONE, T_24H, T_N };
static const char *const time_items[] = {
	"Time", "Date", "Set from the internet", "Time zone", "24-hour clock",
};

static int zone_index(void)
{
	int m = tz_minutes(), best = 13;

	for (int k = 0; k < NZONES; k++)
		if (zones[k].min == m)
			return k;
	for (int k = 0; k < NZONES; k++)
		if (zones[k].min <= m)
			best = k;
	return best;
}

static void time_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	time_t now = time(NULL);
	struct tm tm;
	int c24 = pref_int("clock24", 1);
	char v[48];

	(void)ud;
	localtime_r(&now, &tm);
	snprintf(t, tn, "%s", time_items[i]);
	switch (i) {
	case T_TIME:
		*icon = LV_SYMBOL_BELL;
		if (clock_set())
			ui_clock(d, dn, &tm, c24);
		else
			snprintf(d, dn, "Not set");
		break;
	case T_DATE:
		if (clock_set())
			strftime(d, dn, "%a %e %b %Y", &tm);
		else
			snprintf(d, dn, "-");
		break;
	case T_NET:
		*icon = LV_SYMBOL_REFRESH;
		break;
	case T_ZONE:
		tz_name(zones[zone_index()].min, v, sizeof(v));
		choice(d, dn, v);
		break;
	case T_24H:
		choice(d, dn, c24 ? "On" : "Off");
		break;
	}
}

/* set the clock to a local time */
static int clock_to(struct tm *tm)
{
	struct timespec ts = { 0 };

	tm->tm_isdst = -1;
	ts.tv_sec = mktime(tm);
	if (ts.tv_sec == (time_t)-1 || clock_settime(CLOCK_REALTIME, &ts))
		return -1;
	shell_prefs(PREF_SHELL);	/* the status bar's clock now */
	refresh();
	return 0;
}

static void time_typed(const char *text, void *ud)
{
	time_t now = time(NULL);
	struct tm tm;
	int h, m;
	char ap[4] = "";

	(void)ud;
	if (!text)
		return;
	localtime_r(&now, &tm);
	if (sscanf(text, "%d:%d %3s", &h, &m, ap) < 2 || m < 0 || m > 59 ||
	    (ap[0] && (h < 1 || h > 12))) {
		say("Type the time as 14:30 (or 2:30 pm).", 5);
		return;
	}
	if ((ap[0] | 32) == 'p' && h < 12)
		h += 12;
	else if ((ap[0] | 32) == 'a' && h == 12)
		h = 0;
	if (h < 0 || h > 23) {
		say("Type the time as 14:30 (or 2:30 pm).", 5);
		return;
	}
	if (!clock_set()) {	/* no date yet: one that makes sense, until it is set */
		tm.tm_year = 2026 - 1900;
		tm.tm_mon = 0;
		tm.tm_mday = 1;
	}
	tm.tm_hour = h;
	tm.tm_min = m;
	tm.tm_sec = 0;
	say(clock_to(&tm) ? "The clock could not be set." : "Time set.", 3);
}

static void date_typed(const char *text, void *ud)
{
	static const int mdays[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	time_t now = time(NULL);
	struct tm tm;
	int y, mo, d;

	(void)ud;
	if (!text)
		return;
	localtime_r(&now, &tm);
	if (sscanf(text, "%d-%d-%d", &y, &mo, &d) != 3 || y < 2026 || y > 2099 || mo < 1 || mo > 12 ||
	    d < 1 || d > mdays[mo - 1] || (mo == 2 && d == 29 && y % 4)) {
		say("Type the date as 2026-12-08.", 5);
		return;
	}
	if (!clock_set())
		tm.tm_hour = 12, tm.tm_min = 0, tm.tm_sec = 0;
	tm.tm_year = y - 1900;
	tm.tm_mon = mo - 1;
	tm.tm_mday = d;
	say(clock_to(&tm) ? "The clock could not be set." : "Date set.", 3);
}

static void clock_done(int status, char *out, void *ud)
{
	(void)ud;
	job_end(status, out, NULL);
	shell_prefs(PREF_SHELL);
	say(status ? "No answer from the internet. Is Wi-Fi on?" : "The clock is set.", 4);
}

static void zone_set(int k)
{
	char tz[24];
	int min = zones[k].min, a = min < 0 ? -min : min;

	/* POSIX: the sign is the other way round */
	if (!min)
		snprintf(tz, sizeof(tz), "UTC0\n");
	else if (a % 60)
		snprintf(tz, sizeof(tz), "UTC%c%d:%02d\n", min < 0 ? '+' : '-', a / 60, a % 60);
	else
		snprintf(tz, sizeof(tz), "UTC%c%d\n", min < 0 ? '+' : '-', a / 60);
	if (write_str(TZ_FILE, tz)) {
		say("The time zone could not be saved.", 4);
		return;
	}
	sync();
	tz_apply();
	shell_prefs(PREF_SHELL);
	say(zones[k].where, 3);
}

static int time_adjust(int i, int dir)
{
	if (i == T_ZONE) {
		int k = zone_index(), n = step(k, NZONES, dir);
		if (n != k)
			zone_set(n);
		else
			say(zones[k].where, 3);
		return 1;
	}
	if (i == T_24H) {
		int c = step(pref_int("clock24", 1), 2, dir);
		if (c != pref_int("clock24", 1)) {
			pref_set_int("clock24", c);
			shell_prefs(PREF_SHELL);
		}
		return 1;
	}
	return 0;
}

static void time_enter(int i)
{
	static const char *const argv[] = { "beat-clock", NULL };
	char now_s[16];
	time_t now = time(NULL);
	struct tm tm;

	localtime_r(&now, &tm);
	switch (i) {
	case T_TIME:
		strftime(now_s, sizeof(now_s), "%H:%M", &tm);
		kit_input("The time now (like 14:30)", clock_set() ? now_s : "", 0, time_typed, NULL);
		break;
	case T_DATE:
		strftime(now_s, sizeof(now_s), "%Y-%m-%d", &tm);
		kit_input("Today's date (year-month-day)", clock_set() ? now_s : "2026-", 0, date_typed, NULL);
		break;
	case T_NET:
		run(argv, NULL, clock_done, NULL, "Asking kernel.org for the time...");
		break;
	}
}

/* ---- Storage ---- */

static const char *const storage_items[] = {
	"SD card (/data)", "System (writable)", "Memory", "Swap (compressed)", "Temporary (/tmp)",
};

static void storage_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	char a[16], b[16];
	long tot, fr;

	(void)ud;
	snprintf(t, tn, "%s", storage_items[i]);
	switch (i) {
	case 0:
		*icon = LV_SYMBOL_SD_CARD;
		if (mounted("/data"))
			disk("/data", d, dn);
		else
			snprintf(d, dn, "No card");
		break;
	case 1:
		*icon = LV_SYMBOL_DRIVE;
		disk("/", d, dn);
		break;
	case 2:
		kit_size(a, sizeof(a), meminfo("MemAvailable:") * 1024ULL);
		kit_size(b, sizeof(b), meminfo("MemTotal:") * 1024ULL);
		snprintf(d, dn, "%s free of %s", a, b);
		break;
	case 3:
		tot = meminfo("SwapTotal:");
		fr = meminfo("SwapFree:");
		if (tot > 0) {
			kit_size(a, sizeof(a), (tot - fr) * 1024ULL);
			kit_size(b, sizeof(b), tot * 1024ULL);
			snprintf(d, dn, "%s used of %s", a, b);
		} else
			snprintf(d, dn, "Off");
		break;
	case 4:
		disk("/tmp", d, dn);
		break;
	}
}

/* ---- About ---- */

static const char *const about_items[] = { "Name", "Board", "Kernel", "CPU", "Memory", "Desktop", "Up" };

static void about_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	struct utsname u;
	struct sysinfo si;
	char a[16];

	(void)ud;
	snprintf(t, tn, "%s", about_items[i]);
	uname(&u);
	switch (i) {
	case 0:
		*icon = LV_SYMBOL_EDIT;
		snprintf(d, dn, "%s", u.nodename);
		break;
	case 1: read_line("/proc/device-tree/model", d, dn); break;
	case 2: snprintf(d, dn, "Linux %s", u.release); break;
	case 3: snprintf(d, dn, "%s", u.machine); break;
	case 4:
		kit_size(a, sizeof(a), meminfo("MemTotal:") * 1024ULL);
		snprintf(d, dn, "%s", a);
		break;
	case 5: snprintf(d, dn, "Mainframe"); break;
	case 6:
		sysinfo(&si);
		if (si.uptime < 3600)
			snprintf(d, dn, "%ld min", si.uptime / 60);
		else
			snprintf(d, dn, "%ld h %02ld min", si.uptime / 3600, si.uptime / 60 % 60);
		break;
	}
}

static void renamed(int status, char *out, void *ud)
{
	(void)ud;
	job_end(status, out, NULL);
	say("Renamed (new Terminals show it).", 4);
}

static void rename_board(const char *text, void *ud)
{
	/* the network's name for the board (name.local): mdnsd starts again to take it */
	static const char *const argv[] = {
		"sh", "-c", "killall mdnsd 2>/dev/null; beat-run mdnsd </dev/null >/dev/null 2>&1", NULL
	};
	char line[40];
	size_t n;

	(void)ud;
	if (!text)
		return;
	n = strlen(text);
	if (n < 1 || n > 32 || text[0] == '-' || text[n - 1] == '-' ||
	    strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != n) {
		say("1 to 32 letters, digits or - (not at the ends).", 5);
		return;
	}
	snprintf(line, sizeof(line), "%s\n", text);
	if (write_str("/etc/hostname", line) || sethostname(text, n)) {
		say("The name could not be saved.", 4);
		return;
	}
	sync();
	run(argv, NULL, renamed, NULL, "Renaming...");
}

static void about_enter(int i)
{
	struct utsname u;

	if (i == 0) {
		uname(&u);
		kit_input("The board's name (name.local on the network)", u.nodename, 0, rename_board, NULL);
	}
}

/* ---- Power ---- */

/* the battery (/sys/class/power_supply: hart 0 measures VSYS; no charger status) */
#define PSY "/sys/class/power_supply/"
enum { PW_BATTERY, PW_VOLTS, PW_LEFT, PW_RESTART, PW_OFF, PW_N };

static int psy_int(const char *file, int def)
{
	char b[32] = "";

	read_line(file, b, sizeof(b));
	return b[0] >= '0' && b[0] <= '9' ? atoi(b) : def;
}

static void power_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	int usb = psy_int(PSY "usb/online", 0) == 1, pct = psy_int(PSY "battery/capacity", -1);
	int uv = psy_int(PSY "battery/voltage_now", -1), left = psy_int(PSY "battery/time_to_empty_avg", -1);

	(void)ud;
	switch (i) {
	case PW_BATTERY:
		*icon = usb ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_2;
		snprintf(t, tn, "Battery");
		if (usb)
			snprintf(d, dn, "on USB (level when unplugged)");
		else if (pct >= 0)
			snprintf(d, dn, "%d %%", pct);
		else
			snprintf(d, dn, "measuring...");
		break;
	case PW_VOLTS:
		*icon = LV_SYMBOL_CHARGE;
		snprintf(t, tn, usb ? "USB supply" : "Voltage");
		if (uv > 0)
			snprintf(d, dn, "%d.%02d V", uv / 1000000, uv / 10000 % 100);
		break;
	case PW_LEFT:
		*icon = LV_SYMBOL_BELL;
		snprintf(t, tn, "Time left");
		if (usb)
			snprintf(d, dn, "-");
		else if (left >= 0)
			snprintf(d, dn, "about %d h %02d min", left / 3600, left / 60 % 60);
		else
			snprintf(d, dn, "after 10 min on battery");
		break;
	default:
		*icon = i == PW_OFF ? LV_SYMBOL_POWER : LV_SYMBOL_REFRESH;
		snprintf(t, tn, "%s", i == PW_OFF ? "Power off" : "Restart");
		if (i == PW_OFF)
			snprintf(d, dn, "any key starts it");
	}
}

static void power_enter(int i)
{
	static const char *const reboot[] = { "reboot", NULL };
	static const char *const off[] = { "poweroff", NULL };

	if (i < PW_RESTART)
		return;
	i = i == PW_OFF;
	if (!armed(i + PW_RESTART, i ? "power off" : "restart"))
		return;
	sync();
	run(i ? off : reboot, NULL, cmd_done, NULL, i ? "Powering off..." : "Restarting...");
}

/* ---- the main page ---- */

static const struct { const char *name, *icon; int page; } mains[] = {
	{ "Wi-Fi", LV_SYMBOL_WIFI, P_WIFI },
	{ "Bluetooth", LV_SYMBOL_BLUETOOTH, P_BT },
	{ "Display", LV_SYMBOL_EYE_OPEN, P_DISPLAY },
	{ "Theme", LV_SYMBOL_TINT, P_THEME },
	{ "Keyboard", LV_SYMBOL_KEYBOARD, P_KEYS },
	{ "Date & time", LV_SYMBOL_BELL, P_TIME },
	{ "Storage", LV_SYMBOL_SD_CARD, P_STORAGE },
	{ "About", LV_SYMBOL_LIST, P_ABOUT },
	{ "Power", LV_SYMBOL_POWER, P_POWER },
};
#define NMAINS (int)(sizeof(mains) / sizeof(mains[0]))

static void main_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	char v[16];
	struct statvfs s;

	(void)ud;
	*icon = mains[i].icon;
	snprintf(t, tn, "%s", mains[i].name);
	switch (mains[i].page) {
	case P_WIFI:
		wifi_short(d, dn);
		if (ap_on(NULL))
			snprintf(d + strlen(d), dn - strlen(d), ", hotspot");
		break;
	case P_BT:
		snprintf(d, dn, "%s", !bt_known ? "" : !bt_addr[0] ? "Not found" : bt_on ? "On" : "Off");
		break;
	case P_DISPLAY:
		snprintf(d, dn, "%d %%", backlight());
		break;
	case P_THEME:
		snprintf(d, dn, "%s, %s", is_light() ? "Light" : "Dark", ui_accents[accent_index()].name);
		break;
	case P_KEYS:
		snprintf(d, dn, "Repeat %s", repeat_keys[repeat_index()]);
		break;
	case P_TIME:
		if (clock_set()) {
			time_t now = time(NULL);
			struct tm tm;
			localtime_r(&now, &tm);
			ui_clock(d, dn, &tm, pref_int("clock24", 1));
		} else
			snprintf(d, dn, "Not set");
		break;
	case P_STORAGE:
		if (mounted("/data") && !statvfs("/data", &s) && s.f_blocks) {
			kit_size(v, sizeof(v), (unsigned long long)s.f_bavail * s.f_frsize);
			snprintf(d, dn, "%s free", v);
		}
		break;
	case P_ABOUT:
		gethostname(d, dn);
		break;
	}
}

/* ---- navigation ---- */

static void show(int p)
{
	if (cur == P_DISPLAY && p != P_DISPLAY)
		save_backlight();	/* the brightness is kept when leaving the page */
	cur = p;
	armed_page = armed_row = -1;
	kit_show(pages[p].obj);
	beat_app_title(&app, pages[p].title);
	refresh();
	if (!busy)
		foot_hint();
	if (p == P_DISPLAY)
		lv_bar_set_value(bl_bar, backlight(), LV_ANIM_OFF);
	if (p == P_BT)
		bt_reload();
}

static void enter(void)
{
	int i = kit_list_sel(pages[cur].list);

	if (i < 0)
		return;
	if (pages[cur].adjust && pages[cur].adjust(i, NEXT)) {
		refresh();
		return;
	}
	switch (cur) {
	case P_MAIN: show(mains[i].page); break;
	case P_WIFI: wifi_enter(i); break;
	case P_NETS: nets_enter(i); break;
	case P_HOTSPOT: hotspot_enter(i); break;
	case P_BT: bt_enter(i); break;
	case P_BTDEV: btdev_enter(i); break;
	case P_KEYS: keys_enter(i); break;
	case P_TIME: time_enter(i); break;
	case P_ABOUT: about_enter(i); break;
	case P_POWER: power_enter(i); break;
	}
}

static void on_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	int i;

	(void)a;
	if (kit_key(code, value, mods) || !value)
		return;
	if (code != KEY_ENTER && code != KEY_SPACE)
		disarm();
	if (news && !busy && armed_page < 0)	/* a key: the news was seen */
		foot_hint();
	if (kit_list_key(pages[cur].list, code))
		return;
	i = kit_list_sel(pages[cur].list);
	if (code == KEY_A || code == KEY_D || code == KEY_LEFT || code == KEY_RIGHT) {
		if (i >= 0 && pages[cur].adjust &&
		    pages[cur].adjust(i, code == KEY_A || code == KEY_LEFT ? -1 : 1))
			refresh();
		return;
	}
	if (code == KEY_ENTER || code == KEY_SPACE)
		enter();
	else if (code == KEY_ESC || (code == KEY_BACKSPACE && cur != P_MAIN)) {
		if (cur == P_MAIN) {
			save_backlight();
			beat_app_bye(&app);
			exit(0);
		}
		show(pages[cur].back);
	}
}

static lv_timer_t *live;

static void live_tick(lv_timer_t *t)
{
	(void)t;
	if (pages[cur].live && !kit_dialog_open())
		refresh();
}

static void on_focus(struct beat_app *a, int on)
{
	(void)a;
	if (on) {
		tz_apply();
		refresh();
		lv_timer_resume(live);
	} else {
		lv_timer_pause(live);	/* nothing on screen: no wake-ups */
		save_backlight();
	}
}

static void on_close(struct beat_app *a)
{
	(void)a;
	save_backlight();
}

static void make_page(int p, const char *title, int n, kit_row_fn row, const char *hint, int back,
		      int is_live, int (*adjust)(int, int))
{
	pages[p].title = title;
	pages[p].hint = hint;
	pages[p].obj = kit_page();
	pages[p].list = kit_list_create(pages[p].obj, 6, BEAT_H - 30, row, NULL);
	pages[p].back = back;
	pages[p].live = is_live;
	pages[p].adjust = adjust;
	kit_list_set_count(pages[p].list, n);
}

int settings_main(int argc, char **argv)
{
	const char *pick = "WS move   AD change   Enter pick   Esc back";
	const char *view = "WS  move     Esc  back";

	(void)argc;
	(void)argv;
	if (beat_app_open(&app, "Settings"))
		return 1;
	beat_app_lvgl(&app);
	app.on_key = on_key;
	app.on_focus = on_focus;
	app.on_close = on_close;
	kit_init(&app);
	tz_apply();

	make_page(P_MAIN, "Settings", NMAINS, main_row, "WS  move     Enter  open     Esc  close", P_MAIN, 1, NULL);
	make_page(P_WIFI, "Wi-Fi", W_N, wifi_row, pick, P_MAIN, 1, wifi_adjust);
	make_page(P_NETS, "Networks", 0, nets_row, "WS  move     Enter  join     Esc  back", P_WIFI, 1, NULL);
	kit_list_set_empty(pages[P_NETS].list, "No networks found");
	make_page(P_HOTSPOT, "Hotspot", H_N, hotspot_row, pick, P_WIFI, 1, hotspot_adjust);
	make_page(P_BT, "Bluetooth", B_N, bt_row, pick, P_MAIN, 0, bt_adjust);
	make_page(P_BTDEV, "Devices nearby", 0, btdev_row, "WS  move     Enter  details     Esc  back",
		  P_BT, 0, NULL);
	kit_list_set_empty(pages[P_BTDEV].list, "No devices found");
	make_page(P_DISPLAY, "Display", 2, display_row, "WS  move     AD  change     Esc  back", P_MAIN, 0,
		  display_adjust);
	bl_bar = lv_bar_create(pages[P_DISPLAY].obj);
	lv_obj_set_size(bl_bar, BEAT_W - 40, 10);
	lv_obj_set_pos(bl_bar, 20, 6 + 2 * KIT_ROW_H + 16);
	lv_bar_set_range(bl_bar, 0, 100);
	lv_bar_set_value(bl_bar, backlight(), LV_ANIM_OFF);
	lv_obj_set_style_bg_color(bl_bar, UI_TILE, 0);
	lv_obj_set_style_bg_opa(bl_bar, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(bl_bar, 5, 0);
	lv_obj_set_style_bg_color(bl_bar, UI_ACCENT, LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(bl_bar, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_radius(bl_bar, 5, LV_PART_INDICATOR);
	make_page(P_THEME, "Theme", 3, theme_row, "WS  move     AD  change     Esc  back", P_MAIN, 0,
		  theme_adjust);
	make_page(P_KEYS, "Keyboard", 3, keys_row, pick, P_MAIN, 0, keys_adjust);
	make_page(P_TIME, "Date & time", T_N, time_row, pick, P_MAIN, 1, time_adjust);
	make_page(P_STORAGE, "Storage", 5, storage_row, view, P_MAIN, 1, NULL);
	make_page(P_ABOUT, "About", 7, about_row, "WS  move     Enter on Name  rename     Esc  back",
		  P_MAIN, 1, NULL);
	make_page(P_POWER, "Power", PW_N, power_row, "WS  move     Enter  choose     Esc  back", P_MAIN, 1, NULL);

	/* the bottom line, over every page */
	foot = lv_label_create(lv_screen_active());
	lv_obj_set_size(foot, BEAT_W - 16, 16);
	lv_obj_set_style_text_font(foot, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_align(foot, LV_TEXT_ALIGN_CENTER, 0);
	lv_label_set_long_mode(foot, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -5);
	foot_timer = lv_timer_create(foot_restore, 4000, NULL);
	lv_timer_pause(foot_timer);
	live = lv_timer_create(live_tick, 1000, NULL);
	wl_timer = lv_timer_create(wl_tick, 100, NULL);
	lv_timer_pause(wl_timer);
	bt_reload();
	show(P_MAIN);
	return beat_app_lvgl_run(&app);
}
