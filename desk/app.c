/* libbeatapp: the app side of Mainframe's protocol (desk/proto.h), and the
 * LVGL glue for apps that draw with LVGL. */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <linux/input-event-codes.h>
#include "lvgl.h"
#include "app.h"
#include "ui.h"

static void send_msg(struct beat_app *a, const struct beat_msg *m)
{
	while (send(a->fd, m, sizeof(*m), MSG_NOSIGNAL) < 0 && errno == EINTR)
		;
}

/* one message, and the fd that came with it (or -1) */
static int recv_msg(int fd, struct beat_msg *m, int *passed)
{
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { m, sizeof(*m) };
	struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1,
			    .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	ssize_t n;

	*passed = -1;
	do
		n = recvmsg(fd, &h, MSG_CMSG_CLOEXEC);
	while (n < 0 && errno == EINTR);
	if (n <= 0)
		return n < 0 && errno == EAGAIN ? 0 : -1;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&h); c; c = CMSG_NXTHDR(&h, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
			memcpy(passed, CMSG_DATA(c), sizeof(int));
	return n == sizeof(*m) ? 1 : 0;
}

int beat_app_open(struct beat_app *a, const char *name)
{
	const char *e = getenv("MAINFRAME_FD");
	struct beat_msg m = { .type = BM_HELLO, .a = BEAT_PROTO };
	int memfd;

	if (!e) {
		fprintf(stderr, "%s: a Mainframe app: start it from Mainframe's launcher\n", name);
		return -1;
	}
	a->fd = atoi(e);
	unsetenv("MAINFRAME_FD");
	snprintf(m.text, sizeof(m.text), "%s", name);
	send_msg(a, &m);
	for (;;) {
		int r = recv_msg(a->fd, &m, &memfd);
		if (r < 0)
			return -1;
		if (r && m.type == BM_SURFACE && memfd >= 0)
			break;
		if (memfd >= 0)
			close(memfd);
	}
	if (m.a != BEAT_W || m.b != BEAT_H || m.c != BEAT_STRIDE) {
		close(memfd);
		return -1;
	}
	a->px = mmap(NULL, BEAT_SURFACE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	close(memfd);
	if (a->px == MAP_FAILED)
		return -1;
	a->focused = 1;
	return 0;
}

void beat_app_damage(struct beat_app *a, int y0, int y1)
{
	struct beat_msg m = { .type = BM_DAMAGE };

	if (y0 < 0)
		y0 = 0;
	if (y1 >= BEAT_H)
		y1 = BEAT_H - 1;
	if (y1 < y0)
		return;
	m.a = y0;
	m.b = y1;
	send_msg(a, &m);
}

void beat_app_title(struct beat_app *a, const char *title)
{
	struct beat_msg m = { .type = BM_TITLE };

	snprintf(m.text, sizeof(m.text), "%s", title);
	send_msg(a, &m);
}

void beat_app_bye(struct beat_app *a)
{
	struct beat_msg m = { .type = BM_BYE };

	send_msg(a, &m);
}

void beat_app_prefs(struct beat_app *a, unsigned what)
{
	struct beat_msg m = { .type = BM_PREFS, .a = what };

	send_msg(a, &m);
}

static int key_seen;		/* a key came: draw now, not at the next refresh tick */

int beat_app_dispatch(struct beat_app *a)
{
	struct beat_msg m;
	int fd, r;

	while ((r = recv_msg(a->fd, &m, &fd)) != 0) {
		if (r < 0)
			return -1;
		if (fd >= 0)
			close(fd);
		switch (m.type) {
		case BM_KEY:
			if (m.b)
				key_seen = 1;
			a->synth = (m.c & BMOD_SYNTH) != 0;
			if (a->on_key)
				a->on_key(a, m.a, m.b, m.c & ~BMOD_SYNTH);
			break;
		case BM_FOCUS:
			a->focused = m.a;
			if (a->on_focus)
				a->on_focus(a, m.a);
			break;
		case BM_PREFS:
			if (a->on_theme)
				a->on_theme(a);
			break;
		case BM_CLOSE:
			if (a->on_close)
				a->on_close(a);
			beat_app_bye(a);
			exit(0);
		}
		if (recv(a->fd, &m, 0, MSG_PEEK | MSG_DONTWAIT) < 0)
			break;		/* nothing more queued */
	}
	return 0;
}

/* ---- keys -> characters ---- */

static const struct { uint16_t code; char plain, shifted; } keymap[] = {
	{ KEY_1, '1', '!' }, { KEY_2, '2', '@' }, { KEY_3, '3', '#' }, { KEY_4, '4', '$' },
	{ KEY_5, '5', '%' }, { KEY_6, '6', '^' }, { KEY_7, '7', '&' }, { KEY_8, '8', '*' },
	{ KEY_9, '9', '(' }, { KEY_0, '0', ')' }, { KEY_MINUS, '-', '_' }, { KEY_EQUAL, '=', '+' },
	{ KEY_LEFTBRACE, '[', '{' }, { KEY_RIGHTBRACE, ']', '}' }, { KEY_BACKSLASH, '\\', '|' },
	{ KEY_SEMICOLON, ';', ':' }, { KEY_APOSTROPHE, '\'', '"' }, { KEY_COMMA, ',', '<' },
	{ KEY_DOT, '.', '>' }, { KEY_SLASH, '/', '?' }, { KEY_GRAVE, '`', '~' },
	{ KEY_SPACE, ' ', ' ' },
	{ KEY_Q, 'q', 'Q' }, { KEY_W, 'w', 'W' }, { KEY_E, 'e', 'E' }, { KEY_R, 'r', 'R' },
	{ KEY_T, 't', 'T' }, { KEY_Y, 'y', 'Y' }, { KEY_U, 'u', 'U' }, { KEY_I, 'i', 'I' },
	{ KEY_O, 'o', 'O' }, { KEY_P, 'p', 'P' }, { KEY_A, 'a', 'A' }, { KEY_S, 's', 'S' },
	{ KEY_D, 'd', 'D' }, { KEY_F, 'f', 'F' }, { KEY_G, 'g', 'G' }, { KEY_H, 'h', 'H' },
	{ KEY_J, 'j', 'J' }, { KEY_K, 'k', 'K' }, { KEY_L, 'l', 'L' }, { KEY_Z, 'z', 'Z' },
	{ KEY_X, 'x', 'X' }, { KEY_C, 'c', 'C' }, { KEY_V, 'v', 'V' }, { KEY_B, 'b', 'B' },
	{ KEY_N, 'n', 'N' }, { KEY_M, 'm', 'M' },
};

int beat_key_char(unsigned code, unsigned mods)
{
	for (unsigned i = 0; i < sizeof(keymap) / sizeof(keymap[0]); i++)
		if (keymap[i].code == code)
			return mods & BMOD_SHIFT ? keymap[i].shifted : keymap[i].plain;
	return 0;
}

/* ---- LVGL ---- */

lv_indev_t *beat_app_keypad;
static struct beat_app *lv_app;
static int dmg0 = BEAT_H, dmg1 = -1;
static struct { uint32_t key; lv_indev_state_t st; } kq[32];
static unsigned kq_head, kq_tail;

static uint32_t tick_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000u + t.tv_nsec / 1000000u;
}

static void flush(lv_display_t *d, const lv_area_t *area, uint8_t *px)
{
	(void)px;
	if (area->y1 < dmg0)
		dmg0 = area->y1;
	if (area->y2 > dmg1)
		dmg1 = area->y2;
	if (lv_display_flush_is_last(d)) {
		if (lv_app->focused)
			beat_app_damage(lv_app, dmg0, dmg1);
		dmg0 = BEAT_H;
		dmg1 = -1;
	}
	lv_display_flush_ready(d);
}

static void keypad_read(lv_indev_t *in, lv_indev_data_t *data)
{
	(void)in;
	if (kq_head == kq_tail) {
		data->state = LV_INDEV_STATE_RELEASED;
		return;
	}
	data->key = kq[kq_tail % 32].key;
	data->state = kq[kq_tail % 32].st;
	kq_tail++;
}

/* evdev code -> an LVGL key (0: none) */
static uint32_t lv_key(unsigned code, unsigned mods)
{
	static const char letters[] = "qwertyuiop" "asdfghjkl" "zxcvbnm";
	static const unsigned short lcodes[] = {
		KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P,
		KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L,
		KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M,
	};

	switch (code) {
	case KEY_UP:		return LV_KEY_UP;
	case KEY_DOWN:		return LV_KEY_DOWN;
	case KEY_LEFT:		return LV_KEY_LEFT;
	case KEY_RIGHT:		return LV_KEY_RIGHT;
	case KEY_ENTER:		return LV_KEY_ENTER;
	case KEY_ESC:		return LV_KEY_ESC;
	case KEY_BACKSPACE:	return LV_KEY_BACKSPACE;
	case KEY_DELETE:	return LV_KEY_DEL;
	case KEY_HOME:		return LV_KEY_HOME;
	case KEY_END:		return LV_KEY_END;
	case KEY_TAB:		return mods & BMOD_SHIFT ? LV_KEY_PREV : LV_KEY_NEXT;
	case KEY_SPACE:		return ' ';
	}
	for (unsigned i = 0; i < sizeof(lcodes) / sizeof(lcodes[0]); i++)
		if (lcodes[i] == code)
			return mods & BMOD_SHIFT ? letters[i] - 32 : letters[i];
	return 0;
}

static void lv_on_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	uint32_t k = lv_key(code, mods);

	(void)a;
	if (!k || kq_head - kq_tail > 30)
		return;
	if (value == 0) {
		kq[kq_head % 32].key = k;
		kq[kq_head % 32].st = LV_INDEV_STATE_RELEASED;
		kq_head++;
	} else {
		if (value == 2) {	/* a repeat: release, press again */
			kq[kq_head % 32].key = k;
			kq[kq_head % 32].st = LV_INDEV_STATE_RELEASED;
			kq_head++;
		}
		kq[kq_head % 32].key = k;
		kq[kq_head % 32].st = LV_INDEV_STATE_PRESSED;
		kq_head++;
	}
	while (kq_head != kq_tail)
		lv_indev_read(beat_app_keypad);
}

/* the theme changed: everything this app made takes the new colours */
static void lv_on_theme(struct beat_app *a)
{
	(void)a;
	ui_load();
	ui_retheme(lv_screen_active());
	ui_retheme(lv_layer_top());
}

lv_display_t *beat_app_lvgl(struct beat_app *a)
{
	lv_display_t *d;

	lv_app = a;
	lv_init();
	lv_tick_set_cb(tick_ms);
	d = lv_display_create(BEAT_W, BEAT_H);
	lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
	lv_display_set_buffers(d, a->px, NULL, BEAT_SURFACE_SIZE, LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(d, flush);
	beat_app_keypad = lv_indev_create();
	lv_indev_set_type(beat_app_keypad, LV_INDEV_TYPE_KEYPAD);
	lv_indev_set_read_cb(beat_app_keypad, keypad_read);
	lv_indev_set_mode(beat_app_keypad, LV_INDEV_MODE_EVENT);
	ui_load();
	if (!a->on_theme)
		a->on_theme = lv_on_theme;
	if (!a->on_key)		/* (the surface is always current: the shell copies it all back on focus) */
		a->on_key = lv_on_key;
	return d;
}

#define MAX_WATCH 8
static struct { int fd; void (*cb)(int, void *); void *ud; } watch[MAX_WATCH];
static int nwatch;

int beat_app_watch(int fd, void (*cb)(int fd, void *ud), void *ud)
{
	if (nwatch == MAX_WATCH)
		return -1;
	watch[nwatch].fd = fd;
	watch[nwatch].cb = cb;
	watch[nwatch].ud = ud;
	nwatch++;
	return 0;
}

void beat_app_unwatch(int fd)
{
	for (int i = 0; i < nwatch; i++)
		if (watch[i].fd == fd) {
			watch[i] = watch[--nwatch];
			return;
		}
}

int beat_app_lvgl_run(struct beat_app *a)
{
	for (;;) {
		struct pollfd p[1 + MAX_WATCH];
		int n = nwatch, fds[MAX_WATCH];
		uint32_t next = lv_timer_handler();
		int t = next == LV_NO_TIMER_READY ? -1 : (int)next;

		p[0].fd = a->fd;
		p[0].events = POLLIN;
		for (int i = 0; i < n; i++) {
			fds[i] = watch[i].fd;
			p[1 + i].fd = watch[i].fd;
			p[1 + i].events = POLLIN;
		}
		if (poll(p, 1 + n, t) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (p[0].revents & (POLLHUP | POLLERR))
			return 0;
		if ((p[0].revents & POLLIN) && beat_app_dispatch(a) < 0)
			return 0;
		if (key_seen) {		/* (LVGL would wait for its refresh timer, up to 15 ms) */
			key_seen = 0;
			lv_refr_now(NULL);
		}
		/* (a callback may unwatch: find each fd again) */
		for (int i = 0; i < n; i++) {
			if (!p[1 + i].revents)
				continue;
			for (int w = 0; w < nwatch; w++)
				if (watch[w].fd == fds[i]) {
					watch[w].cb(fds[i], watch[w].ud);
					break;
				}
		}
	}
}
