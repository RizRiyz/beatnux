/* Mainframe: Beatnux's desktop.  It owns the screen (/dev/fb0) and the
 * keyboard (evdev, grabbed), draws the status bar, the launcher and the app
 * switcher with LVGL, and runs apps as their own processes: each draws into
 * a shared surface (a memfd) and says which rows changed, and the shell
 * copies those rows to the screen (desk/proto.h).
 *
 *   mainframe            start (on the screen's console, tty0)
 *   mainframe --reset    give the screen and keys back to the text console
 *
 * Keys: a tap of the loop key (KEY_LEFTMETA) is home, and on home the
 * switcher; Ctrl+Alt+Backspace leaves.  Everything else goes to the app.
 *
 * Settings it keeps (/etc/mainframe.conf, set in Settings): the theme, the
 * brightness, the screen going dark after a while without keys (the key that
 * wakes it does nothing else), key repeat, a 12- or 24-hour clock.
 *
 * Tests: with MAINFRAME_KEYFIFO=<path> the shell also takes key events from
 * that FIFO, one "code value" per line (evdev codes, value 1 down, 0 up), as
 * if typed; off unless the variable is set. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/kd.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include "lvgl.h"
#include "beats_logo.h"
#include "luakit.h"
#include "proto.h"
#include "ui.h"
#include "wallpaper.h"

#define LINK		"/sys/bus/platform/devices/50e00000.beat-link/"
#define MAX_RUN		5	/* apps kept running; the one used longest ago closes for a new one */
#define SLOTS		(MAX_RUN + 2)
#define CLOSE_GRACE_MS	2000
#define FIXED		5	/* poll slots before the apps' */

#define MAX_DEFS	32

struct app_def {
	char name[24], icon[8];
	const lv_image_dsc_t *logo;	/* instead of the icon */
	char cmd[16];		/* a built-in app */
	char dir[100];		/* a Lua app's folder (beat-lua runs it) */
};				/* neither: Console, leave the shell */

static const struct app_def builtins[] = {
	{ "Terminal", LV_SYMBOL_KEYBOARD, NULL, "beat-term", "" },
	{ "Beats", "", &beats_logo_22, "beat-beats", "" },
	{ "Files", LV_SYMBOL_DIRECTORY, NULL, "beat-files", "" },
	{ "Settings", LV_SYMBOL_SETTINGS, NULL, "beat-settings", "" },
};
static struct app_def defs[MAX_DEFS];	/* the built-ins, the Lua apps (by name), Console */
static int ndefs;

struct run {
	pid_t pid;		/* 0: free slot */
	int sock;
	int memfd;
	uint16_t *px;
	char key[100];		/* which app: its command or folder */
	char icon[8];
	const lv_image_dsc_t *logo;
	char title[32];
	unsigned long used;
	long long kill_at;	/* ms: SIGTERM then, if it is still here */
};

static struct run runs[SLOTS];
static unsigned long use_clock;
static enum { V_HOME, V_SWITCH, V_APP } view = V_HOME;
static int fg = -1;		/* runs[] on screen in V_APP */
static int home_sel, sw_sel;
static int fbfd = -1, ttyfd = -1, kbdfd = -1, sigfd = -1, testfd = -1;
static int mods;		/* BMOD_* held */
static volatile sig_atomic_t restored;
static long long test_key_ms;	/* tests: when the last FIFO key came, to time it to the screen */
static int clock24 = 1;
static int dark_after;		/* s without keys until the screen goes dark (0: never) */
static int dark;		/* the screen is dark */
static int saved_bl = 60;	/* the brightness before it went dark */
static unsigned swallow = ~0u;	/* the key that woke the screen: up to its release */
static long long last_input;

static uint16_t bar_px[BEAT_SCREEN_W * BEAT_BAR_H];
static uint16_t main_px[BEAT_W * BEAT_H];
static lv_display_t *dbar, *dmain;
static lv_obj_t *bar_title, *bar_status;
static lv_obj_t *home_scr, *sw_scr, *tiles[MAX_DEFS], *tile_dot[MAX_DEFS];
static int home_top;		/* the first row of tiles on screen */
static lv_obj_t *home_hint, *sw_hint;
/* the wallpaper behind home and the switcher (wallpaper.h); tiles let a little through */
static uint16_t wall_px[WALL_W * WALL_H];
static lv_image_dsc_t wall_dsc;
static int wall_on;
#define TILE_OPA	(wall_on ? 215 : LV_OPA_COVER)
static lv_obj_t *sw_list, *sw_empty;

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static uint32_t tick_ms(void)
{
	return (uint32_t)now_ms();
}

/* ---- the screen and the console ---- */

static long long now_ms(void);

static void fb_put(const uint16_t *src, int y, int rows)
{
	ssize_t n = pwrite(fbfd, src, (size_t)rows * BEAT_STRIDE, (off_t)y * BEAT_STRIDE);
	(void)n;
	if (test_key_ms && y >= BEAT_BAR_H) {
		fprintf(stderr, "mainframe: key -> rows %d-%d in the frame buffer in %lld ms\n",
			y, y + rows - 1, now_ms() - test_key_ms);
		test_key_ms = 0;
	}
}

static void restore_console(void)
{
	if (restored)
		return;
	restored = 1;
	if (kbdfd >= 0)
		ioctl(kbdfd, EVIOCGRAB, 0);
	if (ttyfd >= 0)
		ioctl(ttyfd, KDSETMODE, KD_TEXT);
}

static void fatal_signal(int sig)
{
	restore_console();
	signal(sig, SIG_DFL);
	raise(sig);
}

/* the console's font, for Terminal: /tmp/beat-font, 256 glyphs x 10 rows of 6 bits */
static void save_font(void)
{
	static unsigned char data[512 * 32];
	static unsigned char out[256 * 10];
	struct console_font_op op = { .op = KD_FONT_OP_GET, .width = 32, .height = 32,
				      .charcount = 512, .data = data };
	int fd;

	if (ioctl(ttyfd, KDFONTOP, &op) || op.width != 6 || op.height != 10 || op.charcount < 256)
		return;
	for (int c = 0; c < 256; c++)
		memcpy(out + c * 10, data + c * 32, 10);
	fd = open("/tmp/beat-font.new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	if (write(fd, out, sizeof(out)) == sizeof(out))
		rename("/tmp/beat-font.new", "/tmp/beat-font");
	close(fd);
}

static int open_keyboard(void)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int found = -1;

	while (d && (e = readdir(d))) {
		char path[300], name[64] = "";
		int fd;
		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGNAME(sizeof(name)), name);
		if (!strcmp(name, "Beatnux keyboard")) {
			found = fd;
			break;
		}
		close(fd);
	}
	if (d)
		closedir(d);
	return found;
}

/* ---- the status bar ---- */

/* the network's cards' links (rtnetlink): the bar follows them at once */
static int net_watch(void)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK };
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);

	if (fd >= 0 && bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

/* the kernel's device events, for the battery's (power_supply) changes */
static int power_watch(void)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);

	if (fd >= 0 && bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static int read_int(const char *path, int def);

/* the battery for the bar: its symbol and level ("" when there is no reading) */
static void battery_text(char *s, size_t n)
{
	static const char *const sym[] = { LV_SYMBOL_BATTERY_EMPTY, LV_SYMBOL_BATTERY_1, LV_SYMBOL_BATTERY_2,
					   LV_SYMBOL_BATTERY_3, LV_SYMBOL_BATTERY_FULL };
	int pct = read_int("/sys/class/power_supply/battery/capacity", -1);

	s[0] = 0;
	if (read_int("/sys/class/power_supply/usb/online", 0) == 1)
		snprintf(s, n, LV_SYMBOL_CHARGE "  ");	/* on USB: the level is not known */
	else if (pct >= 0)
		snprintf(s, n, "%s %d%%  ", sym[pct >= 88 ? 4 : pct >= 63 ? 3 : pct >= 38 ? 2 : pct >= 13 ? 1 : 0], pct);
}

/* Wi-Fi in use: wlan0 has a link (joined, frames flowing), or the hotspot is on */
static int wifi_up(void)
{
	char st[8] = "", ap[8] = "";
	FILE *f = fopen("/sys/class/net/wlan0/operstate", "r");

	if (f) {
		if (!fgets(st, sizeof(st), f))
			st[0] = 0;
		fclose(f);
	}
	if ((f = fopen(LINK "wifi_ap", "r"))) {
		if (!fgets(ap, sizeof(ap), f))
			ap[0] = 0;
		fclose(f);
	}
	return !strncmp(st, "up", 2) || !strncmp(ap, "on ", 3);
}

static int data_mounted(void)
{
	char line[256];
	int m = 0;
	FILE *f = fopen("/proc/mounts", "r");

	while (f && fgets(line, sizeof(line), f))
		if (strstr(line, " /data "))
			m = 1;
	if (f)
		fclose(f);
	return m;
}

/* the time zone Settings keeps in /etc/TZ (a POSIX TZ: "UTC-7" is UTC+7) */
static void tz_update(void)
{
	static char cur[32] = "?";
	char tz[32] = "";
	FILE *f = fopen("/etc/TZ", "r");

	if (f) {
		if (!fgets(tz, sizeof(tz), f))
			tz[0] = 0;
		fclose(f);
	}
	tz[strcspn(tz, "\n")] = 0;
	if (strcmp(tz, cur)) {
		snprintf(cur, sizeof(cur), "%s", tz);
		if (tz[0])
			setenv("TZ", tz, 1);
		else
			unsetenv("TZ");
		tzset();
	}
}

static void bar_update(void)
{
	char s[96] = "";
	time_t t = time(NULL);
	struct tm tm;
	struct stat st;

	if (wifi_up())
		strcat(s, LV_SYMBOL_WIFI "  ");
	if (!stat("/sys/class/bluetooth/hci0", &st))
		strcat(s, LV_SYMBOL_BLUETOOTH "  ");
	if (data_mounted())
		strcat(s, LV_SYMBOL_SD_CARD "  ");
	char bat[24];
	battery_text(bat, sizeof(bat));
	strcat(s, bat);
	tz_update();
	localtime_r(&t, &tm);
	if (tm.tm_year + 1900 >= 2026) {	/* the clock is set (beat-clock) */
		char c[16];
		ui_clock(c, sizeof(c), &tm, clock24);
		strcat(s, c);
	}
	lv_label_set_text(bar_status, s);
	lv_label_set_text(bar_title, view == V_APP && fg >= 0 ? runs[fg].title :
			  view == V_SWITCH ? "Running apps" : "Beatnux");
}

static void bar_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
	(void)px;
	fb_put(bar_px + a->y1 * BEAT_SCREEN_W, a->y1, a->y2 - a->y1 + 1);
	lv_display_flush_ready(d);
}

static void main_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
	(void)px;
	if (view != V_APP)
		fb_put(main_px + a->y1 * BEAT_W, BEAT_BAR_H + a->y1, a->y2 - a->y1 + 1);
	lv_display_flush_ready(d);
}

/* ---- the launcher and the switcher ---- */

#define TILE_W	72
#define TILE_H	56
#define GAP	8
#define COLS	4
#define ROWS	3		/* on screen; more scroll */

static const char *def_key(int i)
{
	return defs[i].dir[0] ? defs[i].dir : defs[i].cmd;
}

static int cmp_def(const void *a, const void *b)
{
	return strcasecmp(((const struct app_def *)a)->name, ((const struct app_def *)b)->name);
}

static void scan_dir(const char *base)
{
	DIR *d = opendir(base);
	struct dirent *e;
	int first = ndefs;

	if (!d)
		return;
	while ((e = readdir(d)) && ndefs < MAX_DEFS - 1) {
		struct app_def *a = &defs[ndefs];
		struct luakit_manifest m;
		if (e->d_name[0] == '.' ||
		    snprintf(a->dir, sizeof(a->dir), "%s/%s", base, e->d_name) >= (int)sizeof(a->dir) ||
		    luakit_manifest(a->dir, &m))
			continue;
		memcpy(a->name, m.name, sizeof(a->name));
		memcpy(a->icon, m.icon, sizeof(a->icon));
		a->logo = NULL;
		a->cmd[0] = 0;
		ndefs++;
	}
	closedir(d);
	qsort(defs + first, ndefs - first, sizeof(defs[0]), cmp_def);
}

/* the apps again if a folder of Lua apps changed (or appeared): 1 if so */
static int scan_apps(void)
{
	static const char *const dirs[2] = { LUAKIT_APPS, LUAKIT_CARD };
	static long long seen[2] = { -1, -1 };
	int changed = 0;

	for (int i = 0; i < 2; i++) {
		struct stat st;
		long long m = stat(dirs[i], &st) ? 0 : st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
		if (m != seen[i])
			changed = 1;
		seen[i] = m;
	}
	if (!changed)
		return 0;
	ndefs = sizeof(builtins) / sizeof(builtins[0]);
	memcpy(defs, builtins, sizeof(builtins));
	scan_dir(LUAKIT_APPS);
	scan_dir(LUAKIT_CARD);
	memset(&defs[ndefs], 0, sizeof(defs[0]));
	snprintf(defs[ndefs].name, sizeof(defs[ndefs].name), "Console");
	snprintf(defs[ndefs].icon, sizeof(defs[ndefs].icon), LV_SYMBOL_POWER);
	ndefs++;
	if (home_sel >= ndefs)
		home_sel = ndefs - 1;
	return 1;
}

static void home_paint(void)
{
	int row = home_sel / COLS;

	if (row < home_top)
		home_top = row;
	else if (row >= home_top + ROWS)
		home_top = row - ROWS + 1;
	for (int i = 0; i < ndefs; i++) {
		int on = i == home_sel, running = 0, r = i / COLS - home_top;
		for (int k = 0; k < SLOTS; k++)
			if (runs[k].pid && !strcmp(runs[k].key, def_key(i)))
				running = 1;
		lv_obj_set_hidden(tiles[i], r < 0 || r >= ROWS);
		lv_obj_set_pos(tiles[i], 4 + (i % COLS) * (TILE_W + GAP), GAP + r * (TILE_H + GAP));
		/* an outline, drawn outside the tile: a border would take room inside it and move the icon */
		lv_obj_set_style_outline_width(tiles[i], on ? 2 : 0, 0);
		lv_obj_set_style_bg_color(tiles[i], on ? UI_SEL : UI_TILE, 0);
		lv_obj_set_hidden(tile_dot[i], !running);
	}
}

static void tiles_build(void)
{
	for (int i = 0; i < MAX_DEFS; i++)
		if (tiles[i]) {
			lv_obj_delete(tiles[i]);
			tiles[i] = tile_dot[i] = NULL;
		}
	for (int i = 0; i < ndefs; i++) {
		lv_obj_t *t = lv_obj_create(home_scr);
		lv_obj_remove_style_all(t);
		lv_obj_set_size(t, TILE_W, TILE_H);
		lv_obj_set_style_bg_opa(t, TILE_OPA, 0);
		lv_obj_set_style_radius(t, 10, 0);
		lv_obj_set_style_outline_color(t, UI_ACCENT, 0);
		lv_obj_set_scrollable(t, false);
		if (defs[i].logo) {
			lv_obj_align(ui_mask(t, defs[i].logo), LV_ALIGN_TOP_MID, 0, 8);
		} else {
			lv_obj_t *ic = lv_label_create(t);
			lv_label_set_text(ic, defs[i].icon);
			lv_obj_set_style_text_font(ic, &lv_font_montserrat_20, 0);
			lv_obj_set_style_text_color(ic, UI_TEXT, 0);
			lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 9);
		}
		lv_obj_t *nm = lv_label_create(t);
		lv_label_set_text(nm, defs[i].name);
		lv_obj_set_width(nm, TILE_W - 6);	/* long names end in dots, one line */
		lv_label_set_long_mode(nm, LV_LABEL_LONG_MODE_DOTS);
		lv_obj_set_style_text_align(nm, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_font(nm, &lv_font_montserrat_12, 0);
		lv_obj_set_style_text_color(nm, UI_TEXT, 0);
		lv_obj_align(nm, LV_ALIGN_BOTTOM_MID, 0, -6);
		lv_obj_t *dot = lv_obj_create(t);	/* running */
		lv_obj_remove_style_all(dot);
		lv_obj_set_size(dot, 6, 6);
		lv_obj_set_style_radius(dot, 3, 0);
		lv_obj_set_style_bg_color(dot, UI_ACCENT, 0);
		lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
		lv_obj_align(dot, LV_ALIGN_TOP_RIGHT, -6, 6);
		tiles[i] = t;
		tile_dot[i] = dot;
	}
}

static void home_build(void)
{
	home_scr = lv_display_get_screen_active(dmain);
	ui_screen(home_scr);
	scan_apps();
	tiles_build();
	lv_obj_t *h = home_hint = lv_label_create(home_scr);
	lv_label_set_text(h, "WASD  move     Enter  open     " LV_SYMBOL_REFRESH "  apps");
	lv_obj_set_style_text_font(h, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(h, UI_DIM, 0);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -4);
	home_paint();
}

static int running_list(int *idx)
{
	int n = 0;

	for (int r = 0; r < SLOTS; r++)
		if (runs[r].pid)
			idx[n++] = r;
	return n;
}

static void sw_paint(void)
{
	int idx[SLOTS], n = running_list(idx);

	lv_obj_clean(sw_list);
	if (sw_sel >= n)
		sw_sel = n ? n - 1 : 0;
	if (!n)
		lv_obj_set_hidden(sw_empty, false);
	else
		lv_obj_set_hidden(sw_empty, true);
	for (int i = 0; i < n; i++) {
		struct run *r = &runs[idx[i]];
		lv_obj_t *row = lv_obj_create(sw_list);
		lv_obj_remove_style_all(row);
		lv_obj_set_size(row, BEAT_W - 16, 30);
		lv_obj_set_pos(row, 2, 2 + i * 34);
		lv_obj_set_style_radius(row, 8, 0);
		lv_obj_set_style_bg_opa(row, TILE_OPA, 0);
		lv_obj_set_style_bg_color(row, i == sw_sel ? UI_SEL : UI_TILE, 0);
		lv_obj_set_style_outline_color(row, UI_ACCENT, 0);
		lv_obj_set_style_outline_width(row, i == sw_sel ? 2 : 0, 0);
		if (r->logo) {
			lv_obj_align(ui_mask(row, r->logo), LV_ALIGN_LEFT_MID, 8, 0);
		} else {
			lv_obj_t *ic = lv_label_create(row);
			lv_label_set_text(ic, r->icon);
			lv_obj_set_style_text_color(ic, UI_TEXT, 0);
			lv_obj_align(ic, LV_ALIGN_LEFT_MID, 10, 0);
		}
		lv_obj_t *t = lv_label_create(row);
		lv_label_set_text(t, r->title);
		lv_obj_set_style_text_color(t, UI_TEXT, 0);
		lv_obj_align(t, LV_ALIGN_LEFT_MID, 38, 0);
	}
}

static void sw_build(void)
{
	sw_scr = lv_obj_create(NULL);
	ui_screen(sw_scr);
	sw_list = lv_obj_create(sw_scr);
	lv_obj_remove_style_all(sw_list);
	lv_obj_set_size(sw_list, BEAT_W - 12, BEAT_H - 36);
	lv_obj_set_pos(sw_list, 6, 6);
	lv_obj_set_scrollable(sw_list, false);
	sw_empty = lv_label_create(sw_scr);
	lv_label_set_text(sw_empty, "No apps running");
	lv_obj_set_style_text_color(sw_empty, UI_DIM, 0);
	lv_obj_align(sw_empty, LV_ALIGN_CENTER, 0, -10);
	lv_obj_t *h = sw_hint = lv_label_create(sw_scr);
	lv_label_set_text(h, "Enter  open     X  close     " LV_SYMBOL_REFRESH "  home");
	lv_obj_set_style_text_font(h, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(h, UI_DIM, 0);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -4);
}

/* words straight on the wallpaper get a dim pill behind them */
static void pill(lv_obj_t *l)
{
	lv_obj_set_style_bg_color(l, UI_BG, 0);
	lv_obj_set_style_bg_opa(l, wall_on ? 170 : LV_OPA_TRANSP, 0);
	lv_obj_set_style_radius(l, 9, 0);
	lv_obj_set_style_pad_hor(l, 8, 0);
	lv_obj_set_style_pad_ver(l, 2, 0);
}

/* the wallpaper for the setting and the theme now (at start, and when either changes) */
static void wall_apply(void)
{
	char w[WALL_NAME];
	long long t0 = now_ms();

	wall_on = !wall_render(wall_get(w, sizeof(w)), wall_px);
	fprintf(stderr, "mainframe: wallpaper %s%s in %lld ms\n", w, wall_on ? "" : " (none)", now_ms() - t0);
	wall_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
	wall_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
	wall_dsc.header.w = WALL_W;
	wall_dsc.header.h = WALL_H;
	wall_dsc.header.stride = WALL_W * 2;
	wall_dsc.data = (const uint8_t *)wall_px;
	wall_dsc.data_size = sizeof(wall_px);
	lv_obj_t *scrs[2] = { home_scr, sw_scr };
	for (int i = 0; i < 2; i++) {
		lv_obj_set_style_bg_image_src(scrs[i], wall_on ? &wall_dsc : NULL, 0);
		lv_obj_invalidate(scrs[i]);
	}
	for (int i = 0; i < ndefs; i++)
		if (tiles[i])
			lv_obj_set_style_bg_opa(tiles[i], TILE_OPA, 0);
	pill(home_hint);
	pill(sw_hint);
	pill(sw_empty);
}

/* show the shell's own screen (home or switcher) right away */
static void show_ui(void)
{
	lv_obj_t *scr = view == V_SWITCH ? sw_scr : home_scr;

	if (view == V_SWITCH)
		sw_paint();
	else {
		if (scan_apps())	/* (an app was added or removed) */
			tiles_build();
		home_paint();
	}
	if (lv_display_get_screen_active(dmain) != scr)
		lv_screen_load(scr);
	lv_obj_invalidate(scr);
	bar_update();
	lv_refr_now(NULL);
}

/* ---- apps ---- */

static void send_to(struct run *r, uint16_t type, uint16_t a, uint32_t b, uint32_t c)
{
	struct beat_msg m = { .type = type, .a = a, .b = b, .c = c };

	send(r->sock, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void send_surface(struct run *r)
{
	struct beat_msg m = { .type = BM_SURFACE, .a = BEAT_W, .b = BEAT_H, .c = BEAT_STRIDE };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { &m, sizeof(m) };
	struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1,
			    .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&h);

	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &r->memfd, sizeof(int));
	sendmsg(r->sock, &h, MSG_NOSIGNAL);
}

static void go_home(void)
{
	if (view == V_APP && fg >= 0 && runs[fg].pid)
		send_to(&runs[fg], BM_FOCUS, 0, 0, 0);
	fg = -1;
	view = V_HOME;
	show_ui();
}

static void switch_to(int i)
{
	if (view == V_APP && fg >= 0 && fg != i && runs[fg].pid)
		send_to(&runs[fg], BM_FOCUS, 0, 0, 0);
	fg = i;
	view = V_APP;
	runs[i].used = ++use_clock;
	send_to(&runs[i], BM_FOCUS, 1, 0, 0);
	fb_put(runs[i].px, BEAT_BAR_H, BEAT_H);
	bar_update();
	lv_refr_now(dbar);
}

static void close_app(int i)
{
	if (!runs[i].pid || runs[i].kill_at)
		return;
	send_to(&runs[i], BM_CLOSE, 0, 0, 0);
	runs[i].kill_at = now_ms() + CLOSE_GRACE_MS;
}

static void drop_app(int i)
{
	struct run *r = &runs[i];

	if (r->sock >= 0)
		close(r->sock);
	if (r->px)
		munmap(r->px, BEAT_SURFACE_SIZE);
	if (r->memfd >= 0)
		close(r->memfd);
	memset(r, 0, sizeof(*r));
	r->sock = r->memfd = -1;
	if (fg == i)
		go_home();
	else if (view != V_APP)
		show_ui();
}

static void quit(int code);
static void quit_why(int code, const char *why);
static void write_int(const char *path, int v);

static void launch(int def)
{
	int sv[2], slot = -1, n = 0, lru = -1;
	struct run *r;
	pid_t pid;

	if (!defs[def].cmd[0] && !defs[def].dir[0]) {
		quit_why(0, "Console");
		return;
	}
	for (int i = 0; i < SLOTS; i++) {
		if (runs[i].pid && !strcmp(runs[i].key, def_key(def))) {	/* one of each: go to it */
			switch_to(i);
			return;
		}
		if (runs[i].pid) {
			n++;
			if (!runs[i].kill_at && (lru < 0 || runs[i].used < runs[lru].used))
				lru = i;
		} else if (slot < 0)
			slot = i;
	}
	if (n >= MAX_RUN && lru >= 0)
		close_app(lru);
	if (slot < 0)
		return;
	r = &runs[slot];
	r->memfd = memfd_create("beat-surface", MFD_CLOEXEC);
	if (r->memfd < 0 || ftruncate(r->memfd, BEAT_SURFACE_SIZE))
		goto fail;
	r->px = mmap(NULL, BEAT_SURFACE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, r->memfd, 0);
	if (r->px == MAP_FAILED) {
		r->px = NULL;
		goto fail;
	}
	uint16_t bg = lv_color_to_u16(UI_BG);
	for (int i = 0; i < BEAT_W * BEAT_H; i++)
		r->px[i] = bg;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv))
		goto fail;
	pid = fork();
	if (pid < 0) {
		close(sv[0]);
		close(sv[1]);
		goto fail;
	}
	if (pid == 0) {
		sigset_t all;
		sigemptyset(&all);
		sigprocmask(SIG_SETMASK, &all, NULL);
		dup2(sv[1], 3);
		setenv("MAINFRAME_FD", "3", 1);
		setsid();
		if (defs[def].dir[0])
			execlp("beat-lua", "beat-lua", defs[def].dir, (char *)NULL);
		else
			execlp(defs[def].cmd, defs[def].cmd, (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	r->sock = sv[0];
	r->pid = pid;
	snprintf(r->key, sizeof(r->key), "%s", def_key(def));
	memcpy(r->icon, defs[def].icon, sizeof(r->icon));
	r->logo = defs[def].logo;
	snprintf(r->title, sizeof(r->title), "%s", defs[def].name);
	switch_to(slot);
	return;
fail:
	if (r->px)
		munmap(r->px, BEAT_SURFACE_SIZE);
	if (r->memfd >= 0)
		close(r->memfd);
	memset(r, 0, sizeof(*r));
	r->sock = r->memfd = -1;
}

static void prefs_changed(unsigned what);

static void app_input(int i)
{
	struct run *r = &runs[i];
	struct beat_msg m;
	ssize_t n;

	while ((n = recv(r->sock, &m, sizeof(m), MSG_DONTWAIT)) > 0) {
		if (n != sizeof(m))
			continue;
		switch (m.type) {
		case BM_HELLO:
			if (m.a == BEAT_PROTO)
				send_surface(r);
			break;
		case BM_DAMAGE:
			if (view == V_APP && fg == i && m.a <= m.b && m.b < BEAT_H)
				fb_put(r->px + m.a * BEAT_W, BEAT_BAR_H + m.a, m.b - m.a + 1);
			break;
		case BM_PREFS:
			prefs_changed(m.a);
			break;
		case BM_TITLE:
			memcpy(r->title, m.text, sizeof(r->title));
			r->title[sizeof(r->title) - 1] = 0;
			if (fg == i)
				bar_update();
			break;
		}
	}
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
		close(r->sock);	/* gone: the slot is freed when the process is reaped */
		r->sock = -1;
		if (!r->kill_at)
			r->kill_at = now_ms() + CLOSE_GRACE_MS;
		if (fg == i)
			go_home();
	}
}

static void reap(void)
{
	pid_t pid;
	int st;

	while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
		for (int i = 0; i < SLOTS; i++)
			if (runs[i].pid == pid) {
				if (WIFSIGNALED(st))
					fprintf(stderr, "mainframe: %s ended by signal %d\n",
						runs[i].key, WTERMSIG(st));
				drop_app(i);
			}
}

static void quit_why(int code, const char *why)
{
	fprintf(stderr, "mainframe: leaving (%s)\n", why);
	quit(code);
}

static void quit(int code)
{
	if (dark)
		write_int(LINK "backlight", saved_bl);
	for (int i = 0; i < SLOTS; i++)
		if (runs[i].pid)
			kill(runs[i].pid, SIGTERM);
	restore_console();
	exit(code);
}

/* ---- settings ---- */

static int read_int(const char *path, int def)
{
	char v[16] = "";
	FILE *f = fopen(path, "r");

	if (f) {
		if (!fgets(v, sizeof(v), f))
			v[0] = 0;
		fclose(f);
	}
	return v[0] ? atoi(v) : def;
}

static void write_int(const char *path, int v)
{
	FILE *f = fopen(path, "w");

	if (f) {
		fprintf(f, "%d\n", v);
		fclose(f);
	}
}

/* the settings that are the shell's: at start, and when Settings says so */
static void prefs_apply(void)
{
	char r[16];
	/* key repeat: delay, period (ms); a delay of 0 turns it off */
	unsigned int rep[2] = { 250, 33 };

	pref_reload();
	clock24 = pref_int("clock24", 1);
	dark_after = pref_int("screen_off", 120);
	pref_get("key_repeat", "normal", r, sizeof(r));
	if (!strcmp(r, "off"))
		rep[0] = 0;
	else if (!strcmp(r, "slow"))
		rep[0] = 500, rep[1] = 80;
	else if (!strcmp(r, "fast"))
		rep[0] = 200, rep[1] = 20;
	ioctl(kbdfd, EVIOCSREP, rep);
}

static void screen_sleep(void)
{
	saved_bl = read_int(LINK "backlight", 60);
	if (saved_bl < 10)
		saved_bl = pref_int("backlight", 60);
	write_int(LINK "backlight", 0);
	dark = 1;
	fprintf(stderr, "mainframe: screen dark after %d s without keys\n", dark_after);
}

static void screen_wake(void)
{
	dark = 0;
	write_int(LINK "backlight", saved_bl);
}

/* an app changed the saved settings (BM_PREFS) */
static void prefs_changed(unsigned what)
{
	if (what & PREF_SHELL) {
		prefs_apply();
		bar_update();
	}
	if (what & PREF_THEME) {
		ui_load();
		ui_retheme(lv_display_get_screen_active(dbar));
		ui_retheme(home_scr);
		ui_retheme(sw_scr);
		wall_apply();
		for (int i = 0; i < SLOTS; i++)
			if (runs[i].pid && runs[i].sock >= 0)
				send_to(&runs[i], BM_PREFS, PREF_THEME, 0, 0);
		if (view != V_APP)
			show_ui();
		else
			lv_refr_now(dbar);
	}
}

/* ---- keys ---- */

static void nav_key(unsigned code)
{
	if (view == V_HOME) {
		int s = home_sel;
		switch (code) {
		case KEY_W: case KEY_UP:	s -= COLS; break;
		case KEY_S: case KEY_DOWN:	s += COLS; break;
		case KEY_A: case KEY_LEFT:	s -= 1; break;
		case KEY_D: case KEY_RIGHT:	s += 1; break;
		case KEY_ENTER: case KEY_SPACE:	launch(home_sel); return;
		default: return;
		}
		if (s >= ndefs && s / COLS > home_sel / COLS)	/* down into a short last row */
			s = ndefs - 1;
		if (s >= 0 && s < ndefs && s != home_sel) {
			home_sel = s;
			home_paint();
		}
		return;
	}
	int idx[SLOTS], n = running_list(idx);
	switch (code) {
	case KEY_W: case KEY_UP:
		if (sw_sel > 0)
			sw_sel--, sw_paint();
		break;
	case KEY_S: case KEY_DOWN:
		if (sw_sel + 1 < n)
			sw_sel++, sw_paint();
		break;
	case KEY_ENTER: case KEY_SPACE:
		if (n)
			switch_to(idx[sw_sel]);
		break;
	case KEY_X:
		if (n)
			close_app(idx[sw_sel]);
		break;
	case KEY_ESC:
		go_home();
		break;
	}
}

static int key_synth;	/* the key being handled came from the tests' FIFO */
static void key_event(const struct input_event *ev)
{
	int bit = 0;

	last_input = now_ms();
	if (dark) {		/* this key only wakes the screen */
		screen_wake();
		if (ev->value)
			swallow = ev->code;
		return;
	}
	if (ev->code == swallow) {
		if (!ev->value)
			swallow = ~0u;
		return;
	}

	switch (ev->code) {
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: bit = BMOD_SHIFT; break;
	case KEY_LEFTCTRL: case KEY_RIGHTCTRL: bit = BMOD_CTRL; break;
	case KEY_LEFTALT: case KEY_RIGHTALT: bit = BMOD_ALT; break;
	}
	if (bit) {
		mods = ev->value ? mods | bit : mods & ~bit;
		return;		/* apps get the modifiers with each key */
	}
	if (ev->code == KEY_LEFTMETA || ev->code == KEY_RIGHTMETA) {
		if (ev->value != 1)
			return;
		if (view == V_HOME) {
			view = V_SWITCH;
			sw_sel = 0;
			show_ui();
		} else
			go_home();
		return;
	}
	if (ev->value && ev->code == KEY_BACKSPACE && (mods & BMOD_CTRL) && (mods & BMOD_ALT))
		quit_why(0, "Ctrl+Alt+Backspace");
	if (view == V_APP && fg >= 0) {
		if (runs[fg].sock >= 0)
			send_to(&runs[fg], BM_KEY, ev->code, ev->value, mods | (key_synth ? BMOD_SYNTH : 0));
		return;
	}
	if (ev->value)
		nav_key(ev->code);
}

/* ---- main ---- */

static int ms_to_next_minute(void)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	return (int)(60000 - (t.tv_sec % 60) * 1000 - t.tv_nsec / 1000000) + 20;
}

int shell_main(int argc, char **argv)
{
	long long t0 = now_ms();
	struct fb_var_screeninfo vi;
	sigset_t set;

	ttyfd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
	if (argc > 1 && !strcmp(argv[1], "--reset")) {
		if (ttyfd < 0 || ioctl(ttyfd, KDSETMODE, KD_TEXT))
			return perror("mainframe: /dev/tty0"), 1;
		return 0;
	}
	fbfd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fbfd < 0 || ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) ||
	    vi.xres != BEAT_SCREEN_W || vi.yres != BEAT_SCREEN_H || vi.bits_per_pixel != 16) {
		fprintf(stderr, "mainframe: /dev/fb0 is not the 320x240 RGB565 screen\n");
		return 1;
	}
	if (ttyfd < 0)
		return perror("mainframe: /dev/tty0"), 1;
	kbdfd = open_keyboard();
	if (kbdfd < 0) {
		fprintf(stderr, "mainframe: no \"Beatnux keyboard\" in /dev/input\n");
		return 1;
	}
	if (ioctl(kbdfd, EVIOCGRAB, 1)) {
		perror("mainframe: the keyboard is in use (another mainframe?)");
		return 1;
	}
	save_font();
	ui_load();
	prefs_apply();
	if (pref_int("backlight", 0) >= 10)	/* the brightness Settings saved */
		write_int(LINK "backlight", pref_int("backlight", 60));
	last_input = now_ms();
	for (int i = 0; i < SLOTS; i++)
		runs[i].sock = runs[i].memfd = -1;

	/* the console back however we leave */
	signal(SIGSEGV, fatal_signal);
	signal(SIGBUS, fatal_signal);
	signal(SIGILL, fatal_signal);
	signal(SIGFPE, fatal_signal);
	signal(SIGABRT, fatal_signal);
	signal(SIGPIPE, SIG_IGN);
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	sigprocmask(SIG_BLOCK, &set, NULL);
	sigfd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
	if (ioctl(ttyfd, KDSETMODE, KD_GRAPHICS)) {
		perror("mainframe: KD_GRAPHICS");
		restore_console();
		return 1;
	}

	lv_init();
	lv_tick_set_cb(tick_ms);
	dbar = lv_display_create(BEAT_SCREEN_W, BEAT_BAR_H);
	lv_display_set_color_format(dbar, LV_COLOR_FORMAT_RGB565);
	lv_display_set_buffers(dbar, bar_px, NULL, sizeof(bar_px), LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(dbar, bar_flush);
	dmain = lv_display_create(BEAT_W, BEAT_H);
	lv_display_set_color_format(dmain, LV_COLOR_FORMAT_RGB565);
	lv_display_set_buffers(dmain, main_px, NULL, sizeof(main_px), LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(dmain, main_flush);

	lv_obj_t *bs = lv_display_get_screen_active(dbar);
	lv_obj_set_style_bg_color(bs, UI_BAR, 0);
	lv_obj_set_style_bg_opa(bs, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(bs, false);
	bar_title = lv_label_create(bs);
	lv_obj_set_style_text_font(bar_title, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(bar_title, UI_TEXT, 0);
	lv_obj_align(bar_title, LV_ALIGN_LEFT_MID, 6, 0);
	bar_status = lv_label_create(bs);
	lv_obj_set_style_text_font(bar_status, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(bar_status, UI_TEXT, 0);
	lv_obj_align(bar_status, LV_ALIGN_RIGHT_MID, -6, 0);

	lv_display_set_default(dmain);
	home_build();
	sw_build();
	wall_apply();
	show_ui();
	fprintf(stderr, "mainframe: launcher on screen in %lld ms\n", now_ms() - t0);

	const char *fifo = getenv("MAINFRAME_KEYFIFO");
	if (fifo) {
		unlink(fifo);
		if (!mkfifo(fifo, 0600))
			testfd = open(fifo, O_RDWR | O_NONBLOCK | O_CLOEXEC);	/* (RDWR: never EOF) */
		unsetenv("MAINFRAME_KEYFIFO");
	}

	struct pollfd p[FIXED + SLOTS];
	int netfd = net_watch(), powerfd = power_watch();
	long long next_minute = now_ms() + ms_to_next_minute();
	for (;;) {
		uint32_t lv = lv_timer_handler();
		long long now = now_ms(), deadline = next_minute;
		int np = FIXED, map[SLOTS];

		for (int i = 0; i < SLOTS; i++) {
			if (!runs[i].pid)
				continue;
			if (runs[i].kill_at && now >= runs[i].kill_at) {
				kill(runs[i].pid, SIGTERM);
				runs[i].kill_at = now + 10 * CLOSE_GRACE_MS;	/* (then once more) */
			}
			if (runs[i].kill_at && runs[i].kill_at < deadline)
				deadline = runs[i].kill_at;
			if (runs[i].sock >= 0) {
				p[np].fd = runs[i].sock;
				p[np].events = POLLIN;
				map[np - FIXED] = i;
				np++;
			}
		}
		if (dark_after > 0 && !dark && last_input + dark_after * 1000LL < deadline)
			deadline = last_input + dark_after * 1000LL;
		long long to = deadline - now;
		if (lv != LV_NO_TIMER_READY && lv < to)
			to = lv;
		if (to < 0)
			to = 0;
		p[0].fd = kbdfd;
		p[0].events = POLLIN;
		p[1].fd = sigfd;
		p[1].events = POLLIN;
		p[2].fd = testfd;	/* (-1: ignored) */
		p[2].events = POLLIN;
		p[3].fd = netfd;	/* (-1: ignored) */
		p[3].events = POLLIN;
		p[4].fd = powerfd;	/* (-1: ignored) */
		p[4].events = POLLIN;
		if (poll(p, np, (int)to) < 0 && errno != EINTR) {
			perror("mainframe: poll");
			break;
		}
		if (dark_after > 0 && !dark && now_ms() >= last_input + dark_after * 1000LL)
			screen_sleep();
		if (now_ms() >= next_minute) {
			bar_update();
			next_minute = now_ms() + ms_to_next_minute();
		}
		if (p[3].revents & POLLIN) {	/* a card's link came or went: the Wi-Fi icon */
			char nb[4096];
			while (recv(netfd, nb, sizeof(nb), MSG_DONTWAIT) > 0)
				;
			bar_update();
		}
		if (p[4].revents & POLLIN) {	/* the battery or USB power changed */
			char ub[2048];
			int changed = 0;
			ssize_t n;
			while ((n = recv(powerfd, ub, sizeof(ub) - 1, MSG_DONTWAIT)) > 0) {
				ub[n] = 0;
				changed |= !!memmem(ub, n, "SUBSYSTEM=power_supply", 22);
			}
			if (changed)
				bar_update();
		}
		if (p[1].revents & POLLIN) {
			struct signalfd_siginfo si;
			while (read(sigfd, &si, sizeof(si)) == sizeof(si)) {
				if (si.ssi_signo == SIGCHLD)
					reap();
				else {
					char why[48];
					snprintf(why, sizeof(why), "signal %u from pid %u", si.ssi_signo, si.ssi_pid);
					quit_why(0, why);
				}
			}
		}
		if (p[0].revents & POLLIN) {
			struct input_event ev[16];
			ssize_t n;
			while ((n = read(kbdfd, ev, sizeof(ev))) > 0)
				for (int i = 0; i < n / (ssize_t)sizeof(ev[0]); i++)
					if (ev[i].type == EV_KEY)
						key_event(&ev[i]);
		}
		if (p[0].revents & (POLLERR | POLLHUP)) {
			fprintf(stderr, "mainframe: the keyboard went away\n");
			break;
		}
		if (p[2].revents & POLLIN) {
			static char tb[256];
			static size_t tn;
			ssize_t n = read(testfd, tb + tn, sizeof(tb) - 1 - tn);
			char *line, *nl;
			if (n > 0)
				tn += n;
			tb[tn] = 0;
			for (line = tb; (nl = strchr(line, '\n')); line = nl + 1) {
				struct input_event ev = { .type = EV_KEY };
				char *e;
				*nl = 0;
				ev.code = strtoul(line, &e, 10);
				if (e != line && *e == ' ') {
					ev.value = strtoul(e + 1, NULL, 10);
					if (ev.value)
						test_key_ms = now_ms();
					key_synth = 1;
					key_event(&ev);
					key_synth = 0;
				}
			}
			tn -= line - tb;
			memmove(tb, line, tn);
			if (tn == sizeof(tb) - 1)
				tn = 0;
		}
		for (int k = FIXED; k < np; k++)
			if (p[k].revents && runs[map[k - FIXED]].sock == p[k].fd)
				app_input(map[k - FIXED]);
		if (p[0].revents || p[2].revents)
			lv_refr_now(NULL);	/* keys: draw now, not at the next refresh tick */
	}
	quit(1);
	return 1;
}
