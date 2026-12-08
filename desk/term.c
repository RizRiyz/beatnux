/* Terminal: a Mainframe app with a shell on a pty.  Our own small terminal:
 * the Linux console's escape sequences (TERM=linux) that BusyBox's sh, vi,
 * top and less use, drawn with the console's own 6x10 font (Mainframe
 * saves it to /tmp/beat-font at start).  53x22 characters. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <linux/input-event-codes.h>
#include "app.h"

#define FW	6
#define FH	10
#define COLS	(BEAT_W / FW)			/* 53 */
#define ROWS	(BEAT_H / FH)			/* 22 */
#define X0	((BEAT_W - COLS * FW) / 2)
#define Y0	((BEAT_H - ROWS * FH) / 2)

enum { A_BOLD = 1, A_REV = 2, A_UNDER = 4 };

struct cell {
	uint8_t ch, attr, fg, bg;
};

/* the Linux console's 16 colours, RGB565 */
#define RGB(r, g, b) (uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3))
static const uint16_t pal[16] = {
	RGB(0, 0, 0), RGB(170, 0, 0), RGB(0, 170, 0), RGB(170, 85, 0),
	RGB(0, 0, 170), RGB(170, 0, 170), RGB(0, 170, 170), RGB(170, 170, 170),
	RGB(85, 85, 85), RGB(255, 85, 85), RGB(85, 255, 85), RGB(255, 255, 85),
	RGB(85, 85, 255), RGB(255, 85, 255), RGB(85, 255, 255), RGB(255, 255, 255),
};
#define DEF_FG 7
#define DEF_BG 0

static uint8_t font[256][FH];
static struct cell scr[ROWS][COLS], alt[ROWS][COLS];
static int alt_on;
static int cx, cy, wrap_next, sx, sy;		/* cursor, pending wrap, saved cursor */
static int top, bot = ROWS - 1;			/* scroll region */
static uint8_t cattr, cfg = DEF_FG, cbg = DEF_BG, sattr, sfg = DEF_FG, sbg = DEF_BG;
static int cur_on = 1, autowrap = 1, appcursor, insert;
static uint32_t dirty;				/* one bit per row */
static int old_cx = -1, old_cy = -1;

static struct beat_app app;
static int pty = -1;
static pid_t child;

/* ---- the font ---- */

static void load_font(void)
{
	int fd = open("/tmp/beat-font", O_RDONLY);

	if (fd >= 0) {
		ssize_t n = read(fd, font, sizeof(font));
		close(fd);
		if (n == sizeof(font))
			return;
	}
	/* no font: boxes, so text still shows where it is */
	for (int c = 33; c < 256; c++)
		for (int y = 1; y < FH - 2; y++)
			font[c][y] = y == 1 || y == FH - 3 ? 0x78 : 0x48;
}

/* ---- drawing ---- */

static void draw_cell(int r, int c)
{
	const struct cell *e = &scr[r][c];
	int rev = !!(e->attr & A_REV) ^ (cur_on && r == cy && c == cx);
	uint16_t fg = pal[(e->fg & 7) | (e->attr & A_BOLD ? 8 : (e->fg & 8))];
	uint16_t bg = pal[e->bg & 15];
	const uint8_t *g = font[e->ch];
	uint16_t *p = app.px + (Y0 + r * FH) * BEAT_W + X0 + c * FW;

	if (rev) {
		uint16_t t = fg;
		fg = bg;
		bg = t;
	}
	for (int y = 0; y < FH; y++, p += BEAT_W) {
		uint8_t bits = g[y];
		if (y == FH - 1 && (e->attr & A_UNDER))
			bits = 0xfc;
		for (int x = 0; x < FW; x++)
			p[x] = bits & (0x80 >> x) ? fg : bg;
	}
}

static void touch(int r)
{
	dirty |= 1u << r;
}

/* draw the dirty rows and the cursor's move, then tell the shell */
static void render(void)
{
	int lo = ROWS, hi = -1;

	if (old_cy != cy || old_cx != cx) {
		if (old_cy >= 0)
			touch(old_cy);
		touch(cy);
		old_cx = cx;
		old_cy = cy;
	}
	if (!dirty)
		return;
	for (int r = 0; r < ROWS; r++) {
		if (!(dirty & (1u << r)))
			continue;
		for (int c = 0; c < COLS; c++)
			draw_cell(r, c);
		if (r < lo)
			lo = r;
		hi = r;
	}
	dirty = 0;
	if (app.focused)
		beat_app_damage(&app, Y0 + lo * FH, Y0 + hi * FH + FH - 1);
}

/* ---- the screen model ---- */

static struct cell blank(void)
{
	return (struct cell){ ' ', 0, cfg, cbg };
}

/* (rows already blank are not redrawn: line editors clear to the end of the screen a lot) */
static void clear_cells(int r, int c0, int c1)
{
	struct cell b = blank();

	for (int c = c0 < 0 ? 0 : c0; c <= c1 && c < COLS; c++)
		if (memcmp(&scr[r][c], &b, sizeof(b))) {
			scr[r][c] = b;
			touch(r);
		}
}

static void scroll_up(int t, int b, int n)
{
	if (n > b - t + 1)
		n = b - t + 1;
	memmove(&scr[t], &scr[t + n], (b - t + 1 - n) * sizeof(scr[0]));
	for (int r = b - n + 1; r <= b; r++)
		clear_cells(r, 0, COLS - 1);
	for (int r = t; r <= b; r++)
		touch(r);
}

static void scroll_down(int t, int b, int n)
{
	if (n > b - t + 1)
		n = b - t + 1;
	memmove(&scr[t + n], &scr[t], (b - t + 1 - n) * sizeof(scr[0]));
	for (int r = t; r < t + n; r++)
		clear_cells(r, 0, COLS - 1);
	for (int r = t; r <= b; r++)
		touch(r);
}

static void newline(void)
{
	if (cy == bot)
		scroll_up(top, bot, 1);
	else if (cy < ROWS - 1)
		cy++;
}

static void put(uint8_t ch)
{
	if (wrap_next) {
		cx = 0;
		newline();
		wrap_next = 0;
	}
	if (insert) {
		memmove(&scr[cy][cx + 1], &scr[cy][cx], (COLS - cx - 1) * sizeof(struct cell));
	}
	scr[cy][cx] = (struct cell){ ch, cattr, cfg, cbg };
	touch(cy);
	if (cx == COLS - 1)
		wrap_next = autowrap;
	else
		cx++;
}

static void move_to(int r, int c)
{
	cy = r < 0 ? 0 : r >= ROWS ? ROWS - 1 : r;
	cx = c < 0 ? 0 : c >= COLS ? COLS - 1 : c;
	wrap_next = 0;
}

static void reset(void)
{
	cattr = 0;
	cfg = DEF_FG;
	cbg = DEF_BG;
	top = 0;
	bot = ROWS - 1;
	cur_on = autowrap = 1;
	appcursor = insert = 0;
	for (int r = 0; r < ROWS; r++)
		clear_cells(r, 0, COLS - 1);
	move_to(0, 0);
}

static void reply(const char *s)
{
	ssize_t n = write(pty, s, strlen(s));
	(void)n;
}

/* ---- the escape-sequence parser ---- */

enum { S_GROUND, S_ESC, S_CSI, S_OSC, S_OSC_ESC, S_SKIP1 };
static int state;
static int par[16], npar, priv;
static uint32_t uc;		/* UTF-8: the code point so far */
static int ulen;

static void sgr(void)
{
	if (!npar)
		npar = 1, par[0] = 0;
	for (int i = 0; i < npar; i++) {
		int p = par[i];
		if (p == 0) {
			cattr = 0;
			cfg = DEF_FG;
			cbg = DEF_BG;
		} else if (p == 1)
			cattr |= A_BOLD;
		else if (p == 4)
			cattr |= A_UNDER;
		else if (p == 7)
			cattr |= A_REV;
		else if (p == 22 || p == 21)
			cattr &= ~A_BOLD;
		else if (p == 24)
			cattr &= ~A_UNDER;
		else if (p == 27)
			cattr &= ~A_REV;
		else if (p >= 30 && p <= 37)
			cfg = p - 30;
		else if (p == 39)
			cfg = DEF_FG;
		else if (p >= 40 && p <= 47)
			cbg = p - 40;
		else if (p == 49)
			cbg = DEF_BG;
		else if (p >= 90 && p <= 97)
			cfg = p - 90 + 8;
		else if (p >= 100 && p <= 107)
			cbg = p - 100 + 8;
		else if ((p == 38 || p == 48) && i + 1 < npar)	/* 256/true colour: skip */
			i += par[i + 1] == 5 ? 2 : 4;
	}
}

static void set_mode(int on)
{
	for (int i = 0; i < npar; i++) {
		int p = par[i];
		if (!priv) {
			if (p == 4)
				insert = on;
			continue;
		}
		if (p == 25)
			cur_on = on, touch(cy);
		else if (p == 7)
			autowrap = on;
		else if (p == 1)
			appcursor = on;
		else if ((p == 1049 || p == 47 || p == 1047) && on != alt_on) {
			if (on) {
				memcpy(alt, scr, sizeof(scr));
				sx = cx, sy = cy;
				for (int r = 0; r < ROWS; r++)
					clear_cells(r, 0, COLS - 1);
			} else {
				memcpy(scr, alt, sizeof(scr));
				move_to(sy, sx);
				dirty = ~0u >> (32 - ROWS);
			}
			alt_on = on;
		}
	}
}

static void csi(uint8_t f)
{
	int p0 = npar > 0 ? par[0] : 0, n = p0 ? p0 : 1;

	switch (f) {
	case 'A': move_to(cy - n, cx); break;
	case 'B': case 'e': move_to(cy + n, cx); break;
	case 'C': case 'a': move_to(cy, cx + n); break;
	case 'D': move_to(cy, cx - n); break;
	case 'E': move_to(cy + n, 0); break;
	case 'F': move_to(cy - n, 0); break;
	case 'G': case '`': move_to(cy, n - 1); break;
	case 'd': move_to(n - 1, cx); break;
	case 'H': case 'f':
		move_to((p0 ? p0 : 1) - 1, (npar > 1 && par[1] ? par[1] : 1) - 1);
		break;
	case 'J':
		if (p0 == 0) {
			clear_cells(cy, cx, COLS - 1);
			for (int r = cy + 1; r < ROWS; r++)
				clear_cells(r, 0, COLS - 1);
		} else if (p0 == 1) {
			clear_cells(cy, 0, cx);
			for (int r = 0; r < cy; r++)
				clear_cells(r, 0, COLS - 1);
		} else
			for (int r = 0; r < ROWS; r++)
				clear_cells(r, 0, COLS - 1);
		break;
	case 'K':
		if (p0 == 0)
			clear_cells(cy, cx, COLS - 1);
		else if (p0 == 1)
			clear_cells(cy, 0, cx);
		else
			clear_cells(cy, 0, COLS - 1);
		break;
	case 'L':
		if (cy >= top && cy <= bot)
			scroll_down(cy, bot, n);
		break;
	case 'M':
		if (cy >= top && cy <= bot)
			scroll_up(cy, bot, n);
		break;
	case 'S': scroll_up(top, bot, n); break;
	case 'T': scroll_down(top, bot, n); break;
	case 'P':
		if (n > COLS - cx)
			n = COLS - cx;
		memmove(&scr[cy][cx], &scr[cy][cx + n], (COLS - cx - n) * sizeof(struct cell));
		clear_cells(cy, COLS - n, COLS - 1);
		break;
	case '@':
		if (n > COLS - cx)
			n = COLS - cx;
		memmove(&scr[cy][cx + n], &scr[cy][cx], (COLS - cx - n) * sizeof(struct cell));
		clear_cells(cy, cx, cx + n - 1);
		break;
	case 'X': clear_cells(cy, cx, cx + n - 1); break;
	case 'm': sgr(); break;
	case 'r': {
		int t = (p0 ? p0 : 1) - 1, b = (npar > 1 && par[1] ? par[1] : ROWS) - 1;
		if (t < b && b < ROWS) {
			top = t;
			bot = b;
			move_to(0, 0);
		}
		break;
	}
	case 'h': set_mode(1); break;
	case 'l': set_mode(0); break;
	case 's': sx = cx, sy = cy; break;
	case 'u': move_to(sy, sx); break;
	case 'n':
		if (p0 == 5)
			reply("\033[0n");
		else if (p0 == 6) {
			char b[24];
			snprintf(b, sizeof(b), "\033[%d;%dR", cy + 1, cx + 1);
			reply(b);
		}
		break;
	case 'c':
		if (!priv)
			reply("\033[?6c");
		break;
	}
}

static uint8_t glyph(uint32_t u)
{
	if (u < 0x80)
		return u;
	switch (u) {		/* box drawing, so menus and trees still line up */
	case 0x2500: case 0x2501: return '-';
	case 0x2502: case 0x2503: return '|';
	case 0x250c: case 0x2510: case 0x2514: case 0x2518: case 0x251c:
	case 0x2524: case 0x252c: case 0x2534: case 0x253c: return '+';
	case 0xb7: case 0x2022: return '*';
	}
	return '?';
}

static void feed(uint8_t b)
{
	if (state == S_GROUND && ulen) {	/* inside a UTF-8 sequence */
		if ((b & 0xc0) == 0x80) {
			uc = uc << 6 | (b & 0x3f);
			if (--ulen == 0)
				put(glyph(uc));
			return;
		}
		ulen = 0;
		put('?');
	}
	if (b < 0x20 || b == 0x7f) {		/* controls work in every state */
		switch (b) {
		case 0x1b:
			state = S_ESC;
			return;
		case '\r': cx = 0; wrap_next = 0; break;
		case '\n': case '\v': case '\f': newline(); wrap_next = 0; break;
		case '\b': if (cx > 0) cx--; wrap_next = 0; break;
		case '\t': cx = (cx / 8 + 1) * 8; if (cx >= COLS) cx = COLS - 1; break;
		case 0x07:
			if (state == S_OSC || state == S_OSC_ESC)
				state = S_GROUND;
			break;
		case 0x18: case 0x1a: state = S_GROUND; break;
		}
		return;
	}
	switch (state) {
	case S_GROUND:
		if (b < 0x80)
			put(b);
		else if ((b & 0xe0) == 0xc0)
			uc = b & 0x1f, ulen = 1;
		else if ((b & 0xf0) == 0xe0)
			uc = b & 0x0f, ulen = 2;
		else if ((b & 0xf8) == 0xf0)
			uc = b & 0x07, ulen = 3;
		else
			put('?');
		break;
	case S_ESC:
		state = S_GROUND;
		switch (b) {
		case '[':
			state = S_CSI;
			npar = 0;
			priv = 0;
			memset(par, 0, sizeof(par));
			break;
		case ']': state = S_OSC; break;
		case '(': case ')': case '#': case '%': state = S_SKIP1; break;
		case '7': sx = cx, sy = cy, sattr = cattr, sfg = cfg, sbg = cbg; break;
		case '8': move_to(sy, sx); cattr = sattr, cfg = sfg, cbg = sbg; break;
		case 'D': newline(); break;
		case 'E': cx = 0; newline(); break;
		case 'M':
			if (cy == top)
				scroll_down(top, bot, 1);
			else if (cy > 0)
				cy--;
			break;
		case 'c': reset(); break;
		}
		break;
	case S_CSI:
		if (b >= '0' && b <= '9') {
			if (!npar)
				npar = 1;
			par[npar - 1] = par[npar - 1] * 10 + (b - '0');
			if (par[npar - 1] > 9999)
				par[npar - 1] = 9999;
		} else if (b == ';') {
			if (!npar)
				npar = 1;
			if (npar < 16)
				npar++;
		} else if (b == '?' || b == '>' || b == '=') {
			priv = b;
		} else if (b >= 0x40 && b <= 0x7e) {
			state = S_GROUND;
			csi(b);
		}
		break;
	case S_OSC:		/* titles and the like: ignored */
		break;
	case S_SKIP1:
		state = S_GROUND;
		break;
	}
}

/* ---- keys -> bytes for the pty ---- */

static void on_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	char buf[8];
	const char *s = NULL;
	int n = 0;

	(void)a;
	if (!value || pty < 0)
		return;
	switch (code) {
	case KEY_ENTER:		s = "\r"; break;
	case KEY_BACKSPACE:	s = "\177"; break;
	case KEY_TAB:		s = "\t"; break;
	case KEY_ESC:		s = "\033"; break;
	case KEY_UP:		s = appcursor ? "\033OA" : "\033[A"; break;
	case KEY_DOWN:		s = appcursor ? "\033OB" : "\033[B"; break;
	case KEY_RIGHT:		s = appcursor ? "\033OC" : "\033[C"; break;
	case KEY_LEFT:		s = appcursor ? "\033OD" : "\033[D"; break;
	case KEY_HOME:		s = "\033[1~"; break;
	case KEY_END:		s = "\033[4~"; break;
	case KEY_PAGEUP:	s = "\033[5~"; break;
	case KEY_PAGEDOWN:	s = "\033[6~"; break;
	case KEY_DELETE:	s = "\033[3~"; break;
	}
	if (mods & BMOD_ALT)
		buf[n++] = '\033';
	if (s) {
		while (*s && n < (int)sizeof(buf))
			buf[n++] = *s++;
	} else {
		char c = beat_key_char(code, mods);
		if (!c)
			return;
		if (mods & BMOD_CTRL) {
			if (c >= 'a' && c <= 'z')
				c -= 'a' - 1;
			else if (c >= 'A' && c <= 'Z')
				c -= 'A' - 1;
			else if (c == ' ' || c == '@' || c == '2')
				c = 0;
			else if (c == '[')
				c = 0x1b;
			else if (c == '\\')
				c = 0x1c;
			else if (c == ']')
				c = 0x1d;
			else if (c == '/' || c == '_')
				c = 0x1f;
		}
		buf[n++] = c;
	}
	ssize_t w = write(pty, buf, n);
	(void)w;
}

static void on_close(struct beat_app *a)
{
	(void)a;
	if (child > 0)
		kill(-child, SIGHUP);
}

int term_main(int argc, char **argv)
{
	struct winsize ws = { .ws_row = ROWS, .ws_col = COLS,
			      .ws_xpixel = COLS * FW, .ws_ypixel = ROWS * FH };
	(void)argc;
	(void)argv;

	if (beat_app_open(&app, "Terminal"))
		return 1;
	app.on_key = on_key;
	app.on_close = on_close;
	beat_app_title(&app, "Terminal");
	load_font();
	for (int i = 0; i < BEAT_W * BEAT_H; i++)
		app.px[i] = pal[DEF_BG];
	reset();

	child = forkpty(&pty, NULL, NULL, &ws);
	if (child < 0)
		return 1;
	if (child == 0) {
		setenv("TERM", "linux", 1);
		if (!getenv("HOME"))
			setenv("HOME", "/root", 1);
		chdir(getenv("HOME"));
		signal(SIGPIPE, SIG_DFL);
		execl("/bin/sh", "-sh", (char *)NULL);
		_exit(127);
	}
	fcntl(pty, F_SETFL, O_NONBLOCK);
	render();
	beat_app_damage(&app, 0, BEAT_H - 1);

	struct pollfd p[2] = { { .fd = pty, .events = POLLIN }, { .fd = app.fd, .events = POLLIN } };
	for (;;) {
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents & (POLLHUP | POLLERR))
			break;
		if ((p[1].revents & POLLIN) && beat_app_dispatch(&app) < 0)
			break;
		if (p[0].revents & POLLIN) {
			uint8_t buf[4096];
			ssize_t n;
			int total = 0;
			/* take what is there (up to 64 KB), then draw once */
			while (total < 65536 && (n = read(pty, buf, sizeof(buf))) > 0) {
				for (ssize_t i = 0; i < n; i++)
					feed(buf[i]);
				total += n;
			}
			render();
		} else if (p[0].revents & (POLLHUP | POLLERR))
			break;	/* the shell exited */
		else if (p[1].revents & POLLIN)
			render();	/* (a key may have moved nothing, but keep the cursor right) */
	}
	if (child > 0) {
		kill(-child, SIGHUP);
		waitpid(child, NULL, WNOHANG);
	}
	beat_app_bye(&app);
	return 0;
}
