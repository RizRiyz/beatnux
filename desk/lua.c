/* beat-lua: Mainframe's Lua apps and games (docs/lua-apps.md).
 *
 *   beat-lua FOLDER     run FOLDER/main.lua as a Mainframe app (the launcher does)
 *
 * An app is a folder: app.lua (return { name = "Worm", kind = "game" }),
 * main.lua and its own files.  A game gets gfx, key and a loop (update, draw)
 * and draws into a back buffer; only the rows that changed go to the screen.
 * An app gets ui: pages with a list, labels, bars, a text editor and text
 * input, built on the kit Settings and Files use.
 *
 * Apps run sandboxed unless they are built in (/usr/share/mainframe/apps) and
 * ask for it (system = true in app.lua): files only inside their own folder
 * (links are not followed), no io, no os.execute, no compiled chunks, no
 * debug library.  This is Lua's own sandbox, inside one process: the app is
 * still a process of the user that runs it. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <linux/input-event-codes.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lvgl.h"
#include "app.h"
#include "kit.h"
#include "luakit.h"
#include "ui.h"

#define MEM_LIMIT	(3u << 20)	/* an app's Lua memory */
#define SLOW_MS		5000		/* one callback longer than this: an error */
#define MAX_FILE	(4u << 20)
#define FH		10
#define FW		6

static struct beat_app app;
static lua_State *L;
static int dfd = -1;			/* the app's folder */
static struct luakit_manifest man;
static size_t mem_used;
static char *err_text;			/* an error is on screen */
static long long cb_start;
static int cb_depth;

static long long now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static long long now_ms(void)
{
	return now_us() / 1000;
}

/* ---- the manifest (also read by the launcher, in a tiny state of its own) ---- */

static const struct { const char *name, *sym; } icons[] = {
	{ "play", LV_SYMBOL_PLAY }, { "list", LV_SYMBOL_LIST }, { "edit", LV_SYMBOL_EDIT },
	{ "file", LV_SYMBOL_FILE }, { "image", LV_SYMBOL_IMAGE }, { "audio", LV_SYMBOL_AUDIO },
	{ "video", LV_SYMBOL_VIDEO }, { "home", LV_SYMBOL_HOME }, { "bell", LV_SYMBOL_BELL },
	{ "folder", LV_SYMBOL_DIRECTORY }, { "save", LV_SYMBOL_SAVE },
	{ "settings", LV_SYMBOL_SETTINGS }, { "keyboard", LV_SYMBOL_KEYBOARD }, { "mail", LV_SYMBOL_ENVELOPE },
	{ "eye", LV_SYMBOL_EYE_OPEN }, { "charge", LV_SYMBOL_CHARGE }, { "gps", LV_SYMBOL_GPS },
	{ "wifi", LV_SYMBOL_WIFI }, { "warning", LV_SYMBOL_WARNING }, { "loop", LV_SYMBOL_LOOP },
	{ "trash", LV_SYMBOL_TRASH }, { "ok", LV_SYMBOL_OK }, { "plus", LV_SYMBOL_PLUS },
};

static const char *icon_sym(const char *name)
{
	for (unsigned i = 0; name && i < sizeof(icons) / sizeof(icons[0]); i++)
		if (!strcmp(icons[i].name, name))
			return icons[i].sym;
	return NULL;
}

struct cap { size_t used, limit; };

static void *cap_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
	struct cap *c = ud;

	if (!ptr)
		osize = 0;
	if (!nsize) {
		free(ptr);
		c->used -= osize;
		return NULL;
	}
	if (c->used - osize + nsize > c->limit)
		return NULL;
	void *p = realloc(ptr, nsize);
	if (p)
		c->used += nsize - osize;
	return p;
}

static void stop_hook(lua_State *l, lua_Debug *ar)
{
	(void)ar;
	luaL_error(l, "too long");
}

static char *read_at(int dir, const char *name, size_t max, size_t *len)
{
	int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	struct stat st;
	char *buf = NULL;

	if (fd < 0)
		return NULL;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (size_t)st.st_size <= max &&
	    (buf = malloc(st.st_size + 1))) {
		ssize_t n = read(fd, buf, st.st_size);
		if (n != st.st_size) {
			free(buf);
			buf = NULL;
		} else {
			buf[n] = 0;
			*len = n;
		}
	}
	close(fd);
	return buf;
}

int luakit_manifest(const char *dir, struct luakit_manifest *m)
{
	struct cap c = { 0, 64 * 1024 };
	int d = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	size_t len;
	char *src;
	lua_State *s;
	int ok = -1;

	memset(m, 0, sizeof(*m));
	if (d < 0)
		return -1;
	src = read_at(d, "app.lua", 8192, &len);
	if (src && faccessat(d, "main.lua", R_OK, 0) == 0 && (s = lua_newstate(cap_alloc, &c, 0))) {
		/* no libraries at all: a table of names, nothing to call */
		lua_sethook(s, stop_hook, LUA_MASKCOUNT, 100000);
		if (luaL_loadbufferx(s, src, len, "=app.lua", "t") == LUA_OK &&
		    lua_pcall(s, 0, 1, 0) == LUA_OK && lua_istable(s, -1)) {
			lua_getfield(s, -1, "name");
			if (lua_type(s, -1) == LUA_TSTRING)
				snprintf(m->name, sizeof(m->name), "%s", lua_tostring(s, -1));
			lua_getfield(s, -2, "kind");
			m->game = lua_type(s, -1) == LUA_TSTRING && !strcmp(lua_tostring(s, -1), "game");
			lua_getfield(s, -3, "fps");
			m->fps = lua_isinteger(s, -1) ? (int)lua_tointeger(s, -1) : 30;
			if (m->fps < 1 || m->fps > 60)
				m->fps = m->fps < 1 ? 1 : 60;
			lua_getfield(s, -4, "system");
			m->system = lua_toboolean(s, -1);
			lua_getfield(s, -5, "icon");
			const char *sym = lua_type(s, -1) == LUA_TSTRING ? icon_sym(lua_tostring(s, -1)) : NULL;
			snprintf(m->icon, sizeof(m->icon), "%s", sym ? sym : m->game ? LV_SYMBOL_PLAY : LV_SYMBOL_FILE);
			ok = m->name[0] ? 0 : -1;
		}
		lua_close(s);
	}
	free(src);
	close(d);
	return ok;
}

/* ---- calling into Lua ---- */

static void show_error(void);

static void fail(const char *msg)
{
	if (err_text)
		return;
	err_text = strdup(msg ? msg : "an error with no message");
	fprintf(stderr, "beat-lua %s: %s\n", man.name, err_text);
	show_error();
}

static int msgh(lua_State *l)
{
	const char *m = lua_tostring(l, 1);

	if (!m)
		m = luaL_tolstring(l, 1, NULL);
	luaL_traceback(l, l, m, 1);
	return 1;
}

static void slow_hook(lua_State *l, lua_Debug *ar)
{
	(void)ar;
	if (cb_start && now_ms() - cb_start > SLOW_MS)
		luaL_error(l, "this took over %d s (an endless loop?)", SLOW_MS / 1000);
}

/* call the function under nargs arguments on the stack: 0, or -1 (an error is on screen) */
static int call(int nargs, int nres)
{
	int base = lua_gettop(L) - nargs, r;

	if (err_text) {
		lua_pop(L, nargs + 1);
		return -1;
	}
	lua_pushcfunction(L, msgh);
	lua_insert(L, base);
	if (!cb_depth++)
		cb_start = now_ms();
	r = lua_pcall(L, nargs, nres, base);
	if (!--cb_depth)
		cb_start = 0;
	lua_remove(L, base);
	if (r != LUA_OK) {
		fail(lua_tostring(L, -1));
		lua_pop(L, 1);
		return -1;
	}
	return 0;
}

/* push global name if it is a function: 1, else 0 */
static int get_fn(const char *name)
{
	if (lua_getglobal(L, name) == LUA_TFUNCTION)
		return 1;
	lua_pop(L, 1);
	return 0;
}

static void quit(void)
{
	if (!err_text && get_fn("on_close"))
		call(0, 0);
	beat_app_bye(&app);
	exit(0);
}

/* ---- keys ---- */

static const struct { uint16_t code; const char *name; } keys[] = {
	{ KEY_A, "a" }, { KEY_B, "b" }, { KEY_C, "c" }, { KEY_D, "d" }, { KEY_E, "e" }, { KEY_F, "f" },
	{ KEY_G, "g" }, { KEY_H, "h" }, { KEY_I, "i" }, { KEY_J, "j" }, { KEY_K, "k" }, { KEY_L, "l" },
	{ KEY_M, "m" }, { KEY_N, "n" }, { KEY_O, "o" }, { KEY_P, "p" }, { KEY_Q, "q" }, { KEY_R, "r" },
	{ KEY_S, "s" }, { KEY_T, "t" }, { KEY_U, "u" }, { KEY_V, "v" }, { KEY_W, "w" }, { KEY_X, "x" },
	{ KEY_Y, "y" }, { KEY_Z, "z" }, { KEY_0, "0" }, { KEY_1, "1" }, { KEY_2, "2" }, { KEY_3, "3" },
	{ KEY_4, "4" }, { KEY_5, "5" }, { KEY_6, "6" }, { KEY_7, "7" }, { KEY_8, "8" }, { KEY_9, "9" },
	{ KEY_SPACE, "space" }, { KEY_ENTER, "enter" }, { KEY_ESC, "esc" }, { KEY_BACKSPACE, "backspace" },
	{ KEY_TAB, "tab" }, { KEY_UP, "up" }, { KEY_DOWN, "down" }, { KEY_LEFT, "left" },
	{ KEY_RIGHT, "right" }, { KEY_DELETE, "delete" }, { KEY_HOME, "home" }, { KEY_END, "end" },
	{ KEY_MINUS, "minus" }, { KEY_EQUAL, "equal" }, { KEY_COMMA, "comma" }, { KEY_DOT, "dot" },
	{ KEY_SLASH, "slash" }, { KEY_SEMICOLON, "semicolon" }, { KEY_APOSTROPHE, "apostrophe" },
	{ KEY_LEFTBRACE, "leftbrace" }, { KEY_RIGHTBRACE, "rightbrace" }, { KEY_BACKSLASH, "backslash" },
	{ KEY_GRAVE, "grave" },
};

static const char *key_name(unsigned code)
{
	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		if (keys[i].code == code)
			return keys[i].name;
	return NULL;
}

static int key_code(lua_State *l, int arg)
{
	const char *n = luaL_checkstring(l, arg);

	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		if (!strcmp(keys[i].name, n))
			return keys[i].code;
	return luaL_error(l, "no key called \"%s\"", n);
}

/* ---- files: only inside the app's folder ---- */

static int good_name(const char *s, size_t n)
{
	if (!n || n > 64 || s[0] == '.')
		return 0;
	for (size_t i = 0; i < n; i++)
		if (!(s[i] >= 'a' && s[i] <= 'z') && !(s[i] >= 'A' && s[i] <= 'Z') &&
		    !(s[i] >= '0' && s[i] <= '9') && !strchr("._- ", s[i]))
			return 0;
	return 1;
}

/* walk rel's folders (no links): the folder's fd (dfd itself or one to close) and the last name */
static int walk(lua_State *l, const char *rel, char last[65])
{
	int cur = dfd, depth = 0;
	const char *p = rel;

	for (;;) {
		const char *sl = strchr(p, '/');
		size_t n = sl ? (size_t)(sl - p) : strlen(p);
		if (!good_name(p, n) || ++depth > 4) {
			if (cur != dfd)
				close(cur);
			return luaL_error(l, "\"%s\": a name in the app's folder (letters, digits, . _ - and space)", rel);
		}
		if (!sl) {
			memcpy(last, p, n);
			last[n] = 0;
			return cur;
		}
		char comp[65];
		memcpy(comp, p, n);
		comp[n] = 0;
		int nfd = openat(cur, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (cur != dfd)
			close(cur);
		if (nfd < 0)
			return -1;
		cur = nfd;
		p = sl + 1;
	}
}

static int fail_errno(lua_State *l, const char *name)
{
	lua_pushnil(l);
	lua_pushfstring(l, "%s: %s", name, strerror(errno));
	return 2;
}

static int f_read(lua_State *l)
{
	const char *name = luaL_checkstring(l, 1);
	char last[65];
	size_t len;
	int d = walk(l, name, last);
	char *buf;

	if (d < 0)
		return fail_errno(l, name);
	errno = 0;
	buf = read_at(d, last, MAX_FILE, &len);
	if (!buf && !errno)
		errno = EFBIG;
	int e = errno;
	if (d != dfd)
		close(d);
	if (!buf) {
		errno = e;
		return fail_errno(l, name);
	}
	lua_pushlstring(l, buf, len);
	free(buf);
	return 1;
}

static int f_write(lua_State *l)
{
	size_t len;
	const char *name = luaL_checkstring(l, 1), *data = luaL_checklstring(l, 2, &len);
	char last[65], tmp[72];
	int d = walk(l, name, last), fd, ok = 0;

	if (d < 0)
		return fail_errno(l, name);
	snprintf(tmp, sizeof(tmp), ".%s.new", last);	/* written whole, then renamed over */
	fd = openat(d, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd >= 0) {
		size_t done = 0;
		while (done < len) {
			ssize_t n = write(fd, data + done, len - done);
			if (n <= 0)
				break;
			done += n;
		}
		ok = done == len && !fsync(fd);
		close(fd);
		ok = ok && !renameat(d, tmp, d, last);
		if (!ok)
			unlinkat(d, tmp, 0);
	}
	int e = errno;
	if (d != dfd)
		close(d);
	if (!ok) {
		errno = e;
		return fail_errno(l, name);
	}
	lua_pushboolean(l, 1);
	return 1;
}

static int f_remove(lua_State *l)
{
	const char *name = luaL_checkstring(l, 1);
	char last[65];
	int d = walk(l, name, last), r;

	if (d < 0)
		return fail_errno(l, name);
	r = unlinkat(d, last, 0);
	if (r && errno == EISDIR)
		r = unlinkat(d, last, AT_REMOVEDIR);
	int e = errno;
	if (d != dfd)
		close(d);
	if (r) {
		errno = e;
		return fail_errno(l, name);
	}
	lua_pushboolean(l, 1);
	return 1;
}

static int f_mkdir(lua_State *l)
{
	const char *name = luaL_checkstring(l, 1);
	char last[65];
	int d = walk(l, name, last), r;

	if (d < 0)
		return fail_errno(l, name);
	r = mkdirat(d, last, 0755);
	int e = errno;
	if (d != dfd)
		close(d);
	if (r && e != EEXIST) {
		errno = e;
		return fail_errno(l, name);
	}
	lua_pushboolean(l, 1);
	return 1;
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static int f_list(lua_State *l)
{
	const char *sub = luaL_optstring(l, 1, NULL);
	char last[65];
	int d = dfd, fd;
	DIR *dir;
	struct dirent *e;
	char *names[512];
	int n = 0;

	if (sub && *sub) {
		d = walk(l, sub, last);
		if (d < 0)
			return fail_errno(l, sub);
		fd = openat(d, last, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (d != dfd)
			close(d);
	} else
		fd = dup(dfd);
	if (fd < 0 || !(dir = fdopendir(fd))) {
		if (fd >= 0)
			close(fd);
		return fail_errno(l, sub ? sub : ".");
	}
	while ((e = readdir(dir)) && n < 512) {
		if (e->d_name[0] == '.' || !good_name(e->d_name, strlen(e->d_name)))
			continue;
		char buf[70];
		snprintf(buf, sizeof(buf), "%s%s", e->d_name, e->d_type == DT_DIR ? "/" : "");
		names[n++] = strdup(buf);
	}
	closedir(dir);
	qsort(names, n, sizeof(names[0]), cmp_str);
	lua_createtable(l, n, 0);
	for (int i = 0; i < n; i++) {
		lua_pushstring(l, names[i]);
		lua_rawseti(l, -2, i + 1);
		free(names[i]);
	}
	return 1;
}

/* ---- colours ---- */

static uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
	return (r & 0xf8) << 8 | (g & 0xfc) << 3 | (b & 0xff) >> 3;
}

static int l_rgb(lua_State *l)
{
	if (lua_type(l, 1) == LUA_TSTRING) {
		const char *s = lua_tostring(l, 1);
		unsigned long v = strtoul(s + (s[0] == '#'), NULL, 16);
		lua_pushinteger(l, rgb565(v >> 16 & 255, v >> 8 & 255, v & 255));
	} else
		lua_pushinteger(l, rgb565(luaL_checkinteger(l, 1), luaL_checkinteger(l, 2), luaL_checkinteger(l, 3)));
	return 1;
}

static const struct { const char *name; uint32_t rgb; } pal[16] = {
	{ "black", 0x000000 }, { "white", 0xffffff }, { "red", 0xe53935 }, { "orange", 0xfb8c00 },
	{ "yellow", 0xfdd835 }, { "green", 0x43a047 }, { "darkgreen", 0x1b5e20 }, { "cyan", 0x26c6da },
	{ "blue", 0x1e88e5 }, { "navy", 0x1a237e }, { "purple", 0x8e24aa }, { "pink", 0xec407a },
	{ "brown", 0x6d4c41 }, { "gray", 0x9e9e9e }, { "darkgray", 0x424242 }, { "lightgray", 0xe0e0e0 },
};

static uint16_t color_arg(lua_State *l, int arg, uint16_t def)
{
	if (lua_isnoneornil(l, arg))
		return def;
	return (uint16_t)luaL_checkinteger(l, arg);
}

/* ======== games: gfx and key ======== */

static uint16_t back[BEAT_W * BEAT_H];
static uint8_t font[256][FH];
static int camx, camy;
static uint8_t kdown[KEY_MAX + 1], kpressed[KEY_MAX + 1];

static void load_font(void)
{
	int fd = open("/tmp/beat-font", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		ssize_t n = read(fd, font, sizeof(font));
		close(fd);
		if (n == sizeof(font))
			return;
	}
	for (int c = 33; c < 256; c++)
		for (int y = 1; y < FH - 2; y++)
			font[c][y] = y == 1 || y == FH - 3 ? 0x78 : 0x48;
}

static inline void px(int x, int y, uint16_t c)
{
	if ((unsigned)x < BEAT_W && (unsigned)y < BEAT_H)
		back[y * BEAT_W + x] = c;
}

static void fill(int x, int y, int w, int h, uint16_t c)
{
	if (x < 0) w += x, x = 0;
	if (y < 0) h += y, y = 0;
	if (x + w > BEAT_W) w = BEAT_W - x;
	if (y + h > BEAT_H) h = BEAT_H - y;
	for (int j = 0; j < h; j++) {
		uint16_t *p = back + (y + j) * BEAT_W + x;
		for (int i = 0; i < w; i++)
			p[i] = c;
	}
}

/* text at (x, y) (no camera), scale 1-4: its width */
static int text(int x, int y, const char *s, uint16_t c, int sc)
{
	int x0 = x, w = 0;

	for (; *s; s++) {
		if (*s == '\n') {
			x = x0;
			y += FH * sc;
			continue;
		}
		const uint8_t *g = font[(uint8_t)*s];
		for (int r = 0; r < FH; r++)
			for (int b = 0; b < FW; b++)
				if (g[r] & (0x80 >> b)) {
					if (sc == 1)
						px(x + b, y + r, c);
					else
						fill(x + b * sc, y + r * sc, sc, sc, c);
				}
		x += FW * sc;
		if (x - x0 > w)
			w = x - x0;
	}
	return w;
}

/* the frame to the surface: rows that changed only, runs of them (gaps of up to 8 merged) */
static void present(void)
{
	int y0 = -1, y1 = -1;

	for (int y = 0; y < BEAT_H; y++) {
		uint16_t *b = back + y * BEAT_W, *s = app.px + y * BEAT_W;
		if (!memcmp(b, s, BEAT_STRIDE))
			continue;
		memcpy(s, b, BEAT_STRIDE);
		if (y0 >= 0 && y - y1 > 8) {
			beat_app_damage(&app, y0, y1);
			y0 = -1;
		}
		if (y0 < 0)
			y0 = y;
		y1 = y;
	}
	if (y0 >= 0)
		beat_app_damage(&app, y0, y1);
}

static int g_clear(lua_State *l)
{
	fill(0, 0, BEAT_W, BEAT_H, color_arg(l, 1, 0));
	return 0;
}

static int g_pixel(lua_State *l)
{
	px(luaL_checkinteger(l, 1) - camx, luaL_checkinteger(l, 2) - camy, color_arg(l, 3, 0xffff));
	return 0;
}

static int g_fill(lua_State *l)
{
	fill(luaL_checkinteger(l, 1) - camx, luaL_checkinteger(l, 2) - camy, luaL_checkinteger(l, 3),
	     luaL_checkinteger(l, 4), color_arg(l, 5, 0xffff));
	return 0;
}

static int g_rect(lua_State *l)
{
	int x = luaL_checkinteger(l, 1) - camx, y = luaL_checkinteger(l, 2) - camy;
	int w = luaL_checkinteger(l, 3), h = luaL_checkinteger(l, 4);
	uint16_t c = color_arg(l, 5, 0xffff);

	if (w <= 0 || h <= 0)
		return 0;
	fill(x, y, w, 1, c);
	fill(x, y + h - 1, w, 1, c);
	fill(x, y, 1, h, c);
	fill(x + w - 1, y, 1, h, c);
	return 0;
}

static int g_line(lua_State *l)
{
	int x0 = luaL_checkinteger(l, 1) - camx, y0 = luaL_checkinteger(l, 2) - camy;
	int x1 = luaL_checkinteger(l, 3) - camx, y1 = luaL_checkinteger(l, 4) - camy;
	uint16_t c = color_arg(l, 5, 0xffff);
	int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
	int err = dx + dy, n = 0;

	for (;;) {
		px(x0, y0, c);
		if ((x0 == x1 && y0 == y1) || ++n > 4096)
			break;
		int e2 = 2 * err;
		if (e2 >= dy)
			err += dy, x0 += sx;
		if (e2 <= dx)
			err += dx, y0 += sy;
	}
	return 0;
}

static int g_circle(lua_State *l)
{
	int cx = luaL_checkinteger(l, 1) - camx, cy = luaL_checkinteger(l, 2) - camy;
	int r = luaL_checkinteger(l, 3);
	uint16_t c = color_arg(l, 4, 0xffff);
	int filled = lua_toboolean(l, 5);
	int x = r, y = 0, err = 1 - r;

	if (r < 0 || r > 1000)
		return 0;
	while (x >= y) {
		if (filled) {
			fill(cx - x, cy + y, 2 * x + 1, 1, c);
			fill(cx - x, cy - y, 2 * x + 1, 1, c);
			fill(cx - y, cy + x, 2 * y + 1, 1, c);
			fill(cx - y, cy - x, 2 * y + 1, 1, c);
		} else {
			px(cx + x, cy + y, c); px(cx - x, cy + y, c); px(cx + x, cy - y, c); px(cx - x, cy - y, c);
			px(cx + y, cy + x, c); px(cx - y, cy + x, c); px(cx + y, cy - x, c); px(cx - y, cy - x, c);
		}
		y++;
		if (err < 0)
			err += 2 * y + 1;
		else
			x--, err += 2 * (y - x) + 1;
	}
	return 0;
}

static int g_text(lua_State *l)
{
	lua_settop(l, 5);	/* (luaL_tolstring pushes: arguments first) */
	int x = luaL_checkinteger(l, 1), y = luaL_checkinteger(l, 2);
	const char *s = luaL_tolstring(l, 3, NULL);
	uint16_t c = color_arg(l, 4, 0xffff);
	int sc = luaL_optinteger(l, 5, 1);

	lua_pushinteger(l, text(x - camx, y - camy, s, c, sc < 1 ? 1 : sc > 4 ? 4 : sc));
	return 1;
}

static int g_camera(lua_State *l)
{
	int ox = camx, oy = camy;

	camx = luaL_optinteger(l, 1, 0);
	camy = luaL_optinteger(l, 2, 0);
	lua_pushinteger(l, ox);
	lua_pushinteger(l, oy);
	return 2;
}

/* sprites */
struct spr {
	int w, h, keyed;
	uint16_t key;
	uint16_t px[];
};

static struct spr *new_spr(lua_State *l, int w, int h)
{
	struct spr *s;

	if (w < 1 || h < 1 || w > BEAT_W * 4 || h > BEAT_H * 4)
		luaL_error(l, "a sprite of %dx%d?", w, h);
	s = lua_newuserdatauv(l, sizeof(*s) + (size_t)w * h * 2, 0);
	s->w = w;
	s->h = h;
	s->keyed = 0;
	luaL_setmetatable(l, "beat.sprite");
	return s;
}

/* gfx.sprite({ "..##..", ".#..#." }, { ["#"] = pal.red }): '.' and ' ' are see-through */
static int g_sprite(lua_State *l)
{
	int h, w = 0;
	struct spr *s;

	luaL_checktype(l, 1, LUA_TTABLE);
	luaL_checktype(l, 2, LUA_TTABLE);
	h = (int)lua_rawlen(l, 1);
	for (int y = 1; y <= h; y++) {
		lua_rawgeti(l, 1, y);
		size_t n;
		luaL_checklstring(l, -1, &n);
		if ((int)n > w)
			w = n;
		lua_pop(l, 1);
	}
	s = new_spr(l, w, h);
	s->keyed = 1;
	s->key = 0xf81f;
	for (int y = 0; y < h; y++) {
		size_t n;
		lua_rawgeti(l, 1, y + 1);
		const char *row = lua_tolstring(l, -1, &n);
		for (int x = 0; x < w; x++) {
			uint16_t c = s->key;
			if (x < (int)n && row[x] != '.' && row[x] != ' ') {
				char k[2] = { row[x], 0 };
				lua_getfield(l, 2, k);
				if (!lua_isinteger(l, -1))
					luaL_error(l, "gfx.sprite: no colour for '%c'", row[x]);
				c = (uint16_t)lua_tointeger(l, -1);
				if (c == s->key)
					c ^= 0x20;	/* (the see-through colour, one step off) */
				lua_pop(l, 1);
			}
			s->px[y * w + x] = c;
		}
		lua_pop(l, 1);
	}
	return 1;
}

/* gfx.load("worm.spr"): "BSPR", u16 width, height, flags (1: keyed), key, then RGB565 rows */
static int g_load(lua_State *l)
{
	const char *name = luaL_checkstring(l, 1);
	char last[65];
	size_t len;
	int d = walk(l, name, last);
	uint8_t *b;

	if (d < 0)
		return luaL_error(l, "%s: %s", name, strerror(errno));
	errno = 0;
	b = (uint8_t *)read_at(d, last, MAX_FILE, &len);
	if (d != dfd)
		close(d);
	if (!b)
		return luaL_error(l, "%s: %s", name, strerror(errno ? errno : EFBIG));
	int w = b[4] | b[5] << 8, h = b[6] | b[7] << 8;
	if (len < 12 || memcmp(b, "BSPR", 4) || len < 12 + (size_t)w * h * 2) {
		free(b);
		return luaL_error(l, "%s: not a sprite (tools/png2spr.py makes them)", name);
	}
	if (w < 1 || h < 1 || w > BEAT_W * 4 || h > BEAT_H * 4) {
		free(b);
		return luaL_error(l, "%s: a sprite of %dx%d?", name, w, h);
	}
	struct spr *s = new_spr(l, w, h);
	s->keyed = b[8] & 1;
	s->key = b[10] | b[11] << 8;
	for (int i = 0; i < w * h; i++)
		s->px[i] = b[12 + 2 * i] | b[13 + 2 * i] << 8;
	free(b);
	return 1;
}

static void blit(const struct spr *s, int x, int y, int fx, int fy)
{
	for (int j = 0; j < s->h; j++) {
		int ty = y + j;
		if ((unsigned)ty >= BEAT_H)
			continue;
		const uint16_t *src = s->px + (fy ? s->h - 1 - j : j) * s->w;
		uint16_t *dst = back + ty * BEAT_W;
		for (int i = 0; i < s->w; i++) {
			int tx = x + i;
			uint16_t c = src[fx ? s->w - 1 - i : i];
			if ((unsigned)tx < BEAT_W && !(s->keyed && c == s->key))
				dst[tx] = c;
		}
	}
}

static int g_draw(lua_State *l)
{
	struct spr *s = luaL_checkudata(l, 1, "beat.sprite");
	const char *flip = luaL_optstring(l, 4, "");

	blit(s, luaL_checkinteger(l, 2) - camx, luaL_checkinteger(l, 3) - camy, !!strchr(flip, 'x'),
	     !!strchr(flip, 'y'));
	return 0;
}

static int spr_index(lua_State *l)
{
	struct spr *s = luaL_checkudata(l, 1, "beat.sprite");
	const char *k = luaL_checkstring(l, 2);

	if (!strcmp(k, "w"))
		lua_pushinteger(l, s->w);
	else if (!strcmp(k, "h"))
		lua_pushinteger(l, s->h);
	else
		lua_pushnil(l);
	return 1;
}

/* gfx.map(rows, tiles, x, y, tw, th): rows of characters, tiles[char] = a sprite or a colour */
static int g_map(lua_State *l)
{
	int x0, y0, tw, th, h;

	luaL_checktype(l, 1, LUA_TTABLE);
	luaL_checktype(l, 2, LUA_TTABLE);
	x0 = luaL_optinteger(l, 3, 0) - camx;
	y0 = luaL_optinteger(l, 4, 0) - camy;
	tw = luaL_optinteger(l, 5, 8);
	th = luaL_optinteger(l, 6, tw);
	if (tw < 1 || th < 1)
		return 0;
	h = (int)lua_rawlen(l, 1);
	for (int r = 0; r < h; r++) {
		int ty = y0 + r * th;
		if (ty + th <= 0 || ty >= BEAT_H)
			continue;
		size_t n;
		lua_rawgeti(l, 1, r + 1);
		const char *row = lua_tolstring(l, -1, &n);
		for (int c = 0; row && c < (int)n; c++) {
			int tx = x0 + c * tw;
			if (tx + tw <= 0 || tx >= BEAT_W)
				continue;
			char k[2] = { row[c], 0 };
			int t = lua_getfield(l, 2, k);
			if (t == LUA_TNUMBER)
				fill(tx, ty, tw, th, (uint16_t)lua_tointeger(l, -1));
			else if (t == LUA_TUSERDATA) {
				struct spr *s = luaL_testudata(l, -1, "beat.sprite");
				if (s)
					blit(s, tx, ty, 0, 0);
			}
			lua_pop(l, 1);
		}
		lua_pop(l, 1);
	}
	return 0;
}

static int g_fps(lua_State *l)
{
	int f = luaL_checkinteger(l, 1);

	man.fps = f < 1 ? 1 : f > 60 ? 60 : f;
	return 0;
}

static int k_down(lua_State *l)
{
	lua_pushboolean(l, kdown[key_code(l, 1)]);
	return 1;
}

static int k_pressed(lua_State *l)
{
	lua_pushboolean(l, kpressed[key_code(l, 1)]);
	return 1;
}

static void game_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	(void)a;
	(void)mods;
	if (code > KEY_MAX || value == 2)
		return;
	if (code == KEY_ESC) {
		if (!value)
			return;
		if (!err_text && get_fn("back")) {
			if (call(0, 1) == 0) {
				int stay = lua_toboolean(L, -1);
				lua_pop(L, 1);
				if (stay)
					return;
			}
			if (err_text)
				return;
		}
		quit();
	}
	kdown[code] = !!value;
	if (value)
		kpressed[code] = 1;
	const char *n = key_name(code);
	if (n && get_fn("key_event")) {
		lua_pushstring(L, n);
		lua_pushboolean(L, !!value);
		call(2, 0);
	}
}

static void game_focus(struct beat_app *a, int on)
{
	(void)a;
	if (!on)	/* keys held while away would stay down */
		memset(kdown, 0, sizeof(kdown));
}

static int game_loop(void)
{
	long long frame, next = now_us(), last = next;
	int was_focused = app.focused;

	for (;;) {
		int t = -1;
		long long now = now_us();
		frame = 1000000 / man.fps;
		if (app.focused && !was_focused)	/* back on screen: no jump in time */
			last = next = now;
		was_focused = app.focused;
		if (app.focused && !err_text)
			t = next > now ? (int)((next - now + 999) / 1000) : 0;
		struct pollfd p = { app.fd, POLLIN, 0 };
		if (poll(&p, 1, t) < 0 && errno != EINTR)
			return 1;
		if (p.revents & (POLLHUP | POLLERR))
			return 0;
		if ((p.revents & POLLIN) && beat_app_dispatch(&app) < 0)
			return 0;
		now = now_us();
		if (!app.focused || err_text || now < next)
			continue;
		if (get_fn("update")) {
			lua_pushnumber(L, (now - last) / 1e6);
			call(1, 0);
		}
		memset(kpressed, 0, sizeof(kpressed));
		last = now;
		if (!err_text && get_fn("draw"))
			call(0, 0);
		if (!err_text)
			present();
		next += frame;
		if (next < now)
			next = now + frame;
	}
}

/* ======== apps: ui ======== */

#define MAX_STACK 16

struct page {
	lv_obj_t *obj, *hint;
	struct kit_list *list;
	int ref;		/* the page, kept: LVGL holds its objects */
	char title[32], hint_text[96];
	int news;
};

static struct page *stack[MAX_STACK];
static int depth;
static lv_obj_t *ed, *ed_box, *err_box;	/* the editor; the error */
static int ed_done = LUA_NOREF;
static char ed_title[32];

static struct page *top(void)
{
	return depth ? stack[depth - 1] : NULL;
}

/* push field k of page p's Lua table: its type */
static int page_get(struct page *p, const char *k)
{
	lua_rawgeti(L, LUA_REGISTRYINDEX, p->ref);
	lua_getiuservalue(L, -1, 1);
	int t = lua_getfield(L, -1, k);
	lua_remove(L, -2);
	lua_remove(L, -2);
	return t;
}

/* push the page's list spec field k: its type */
static int list_get(struct page *p, const char *k)
{
	if (page_get(p, "_list") != LUA_TTABLE) {
		lua_pop(L, 1);
		lua_pushnil(L);
		return LUA_TNIL;
	}
	int t = lua_getfield(L, -1, k);
	lua_remove(L, -2);
	return t;
}

static void page_title(struct page *p)
{
	beat_app_title(&app, p->title[0] ? p->title : man.name);
}

static void list_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	struct page *p = ud;

	*icon = NULL;
	t[0] = d[0] = 0;
	if (list_get(p, "row") != LUA_TFUNCTION) {
		lua_pop(L, 1);
		return;
	}
	lua_pushinteger(L, i + 1);
	if (call(1, 3))
		return;
	if (lua_type(L, -3) == LUA_TSTRING || lua_type(L, -3) == LUA_TNUMBER)
		snprintf(t, tn, "%s", lua_tostring(L, -3));
	if (lua_type(L, -2) == LUA_TSTRING || lua_type(L, -2) == LUA_TNUMBER)
		snprintf(d, dn, "%s", lua_tostring(L, -2));
	if (lua_type(L, -1) == LUA_TSTRING)
		*icon = icon_sym(lua_tostring(L, -1));
	lua_pop(L, 3);
}

static int list_count(struct page *p)
{
	int t = list_get(p, "count"), n = 0;

	if (t == LUA_TNUMBER) {
		n = lua_tointeger(L, -1);
		lua_pop(L, 1);
	} else if (t == LUA_TFUNCTION) {
		if (call(0, 1) == 0) {
			n = lua_tointeger(L, -1);
			lua_pop(L, 1);
		}
	} else
		lua_pop(L, 1);
	return n < 0 ? 0 : n;
}

static struct page *check_page(lua_State *l, int i)
{
	return luaL_checkudata(l, i, "beat.page");
}

static void set_hint(struct page *p, const char *text)
{
	if (!p->hint)
		p->hint = kit_hint(p->obj, "");
	lv_label_set_text(p->hint, text);
}

/* ui.page{ title = "Notes", hint = "Enter  open     Esc  close" } */
static int u_page(lua_State *l)
{
	struct page *p;

	luaL_checktype(l, 1, LUA_TTABLE);
	p = lua_newuserdatauv(l, sizeof(*p), 1);
	memset(p, 0, sizeof(*p));
	luaL_setmetatable(l, "beat.page");
	lua_newtable(l);
	lua_setiuservalue(l, -2, 1);
	lua_getfield(l, 1, "title");
	snprintf(p->title, sizeof(p->title), "%s", lua_isstring(l, -1) ? lua_tostring(l, -1) : "");
	lua_getfield(l, 1, "hint");
	snprintf(p->hint_text, sizeof(p->hint_text), "%s", lua_isstring(l, -1) ? lua_tostring(l, -1) : "");
	lua_pop(l, 2);
	p->obj = kit_page();
	if (p->hint_text[0])
		set_hint(p, p->hint_text);
	lua_pushvalue(l, -1);
	p->ref = luaL_ref(l, LUA_REGISTRYINDEX);
	return 1;
}

/* p:list{ count = n or function, row = function(i) return text, detail, icon end,
 *         pick = function(i), adjust = function(i, step), empty = "Nothing yet" } */
static int p_list(lua_State *l)
{
	struct page *p = check_page(l, 1);
	int y, h;

	luaL_checktype(l, 2, LUA_TTABLE);
	if (p->list)
		return luaL_error(l, "a page has one list");
	lua_getiuservalue(l, 1, 1);
	lua_pushvalue(l, 2);
	lua_setfield(l, -2, "_list");
	lua_pop(l, 1);
	lua_getfield(l, 2, "y");
	y = luaL_optinteger(l, -1, 6);
	lua_getfield(l, 2, "h");
	h = luaL_optinteger(l, -1, BEAT_H - 24 - y);
	lua_getfield(l, 2, "empty");
	p->list = kit_list_create(p->obj, y, h, list_row, p);
	if (lua_isstring(l, -1))
		kit_list_set_empty(p->list, lua_tostring(l, -1));
	lua_pop(l, 3);
	kit_list_set_count(p->list, list_count(p));
	return 0;
}

static int p_refresh(lua_State *l)
{
	struct page *p = check_page(l, 1);

	if (p->list)
		kit_list_set_count(p->list, list_count(p));
	return 0;
}

static int p_selected(lua_State *l)
{
	struct page *p = check_page(l, 1);
	int i = p->list ? kit_list_sel(p->list) : -1;

	if (i < 0)
		lua_pushnil(l);
	else
		lua_pushinteger(l, i + 1);
	return 1;
}

static int p_select(lua_State *l)
{
	struct page *p = check_page(l, 1);

	if (p->list)
		kit_list_set_sel(p->list, luaL_checkinteger(l, 2) - 1);
	return 0;
}

static int p_hint(lua_State *l)
{
	struct page *p = check_page(l, 1);

	snprintf(p->hint_text, sizeof(p->hint_text), "%s", luaL_checkstring(l, 2));
	if (!p->news)
		set_hint(p, p->hint_text);
	return 0;
}

/* p:news("Saved"): in the hint line until the next key */
static int p_news(lua_State *l)
{
	struct page *p = check_page(l, 1);

	set_hint(p, luaL_checkstring(l, 2));
	lv_obj_set_style_text_color(p->hint, UI_ACCENT, 0);
	p->news = 1;
	return 0;
}

static void news_done(struct page *p)
{
	if (!p->news)
		return;
	p->news = 0;
	set_hint(p, p->hint_text);
	lv_obj_set_style_text_color(p->hint, UI_DIM, 0);
}

static int p_title(lua_State *l)
{
	struct page *p = check_page(l, 1);

	snprintf(p->title, sizeof(p->title), "%s", luaL_checkstring(l, 2));
	if (top() == p && !ed)
		page_title(p);
	return 0;
}

static lv_obj_t **new_widget(lua_State *l, lv_obj_t *o)
{
	lv_obj_t **w = lua_newuserdatauv(l, sizeof(*w), 0);

	*w = o;
	luaL_setmetatable(l, "beat.widget");
	return w;
}

static lv_color_t ui_color(const char *name)
{
	if (name && !strcmp(name, "dim"))
		return UI_DIM;
	if (name && !strcmp(name, "accent"))
		return UI_ACCENT;
	return UI_TEXT;
}

/* p:label{ x =, y =, text =, size = 12 | 14 | 20, color = "text" | "dim" | "accent", w = (wraps) } */
static int p_label(lua_State *l)
{
	struct page *p = check_page(l, 1);
	lv_obj_t *o;

	luaL_checktype(l, 2, LUA_TTABLE);
	o = lv_label_create(p->obj);
	lua_getfield(l, 2, "text");
	lv_label_set_text(o, lua_isstring(l, -1) ? lua_tostring(l, -1) : "");
	lua_getfield(l, 2, "size");
	int sz = luaL_optinteger(l, -1, 14);
	lv_obj_set_style_text_font(o, sz <= 12 ? &lv_font_montserrat_12 : sz >= 20 ? &lv_font_montserrat_20 :
					      &lv_font_montserrat_14, 0);
	lua_getfield(l, 2, "color");
	lv_obj_set_style_text_color(o, ui_color(lua_tostring(l, -1)), 0);
	lua_getfield(l, 2, "w");
	if (lua_isinteger(l, -1)) {
		lv_obj_set_width(o, lua_tointeger(l, -1));
		lv_label_set_long_mode(o, LV_LABEL_LONG_MODE_WRAP);
	}
	lua_getfield(l, 2, "x");
	lua_getfield(l, 2, "y");
	lv_obj_set_pos(o, luaL_optinteger(l, -2, 10), luaL_optinteger(l, -1, 10));
	lua_pop(l, 6);
	new_widget(l, o);
	return 1;
}

/* p:bar{ x =, y =, w =, h =, max = 100 } */
static int p_bar(lua_State *l)
{
	struct page *p = check_page(l, 1);
	lv_obj_t *o;

	luaL_checktype(l, 2, LUA_TTABLE);
	o = lv_bar_create(p->obj);
	lua_getfield(l, 2, "x");
	lua_getfield(l, 2, "y");
	lua_getfield(l, 2, "w");
	lua_getfield(l, 2, "h");
	lua_getfield(l, 2, "max");
	lv_obj_set_pos(o, luaL_optinteger(l, -5, 20), luaL_optinteger(l, -4, 20));
	lv_obj_set_size(o, luaL_optinteger(l, -3, BEAT_W - 40), luaL_optinteger(l, -2, 10));
	lv_bar_set_range(o, 0, luaL_optinteger(l, -1, 100));
	lua_pop(l, 5);
	lv_obj_set_style_bg_color(o, UI_TILE, 0);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(o, 5, 0);
	lv_obj_set_style_bg_color(o, UI_ACCENT, LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_radius(o, 5, LV_PART_INDICATOR);
	new_widget(l, o);
	return 1;
}

static int w_set(lua_State *l)
{
	lv_obj_t *o = *(lv_obj_t **)luaL_checkudata(l, 1, "beat.widget");

	if (lv_obj_check_type(o, &lv_bar_class))
		lv_bar_set_value(o, luaL_checkinteger(l, 2), LV_ANIM_OFF);
	else
		lv_label_set_text(o, luaL_tolstring(l, 2, NULL));
	return 0;
}

static int w_show(lua_State *l)
{
	lv_obj_t *o = *(lv_obj_t **)luaL_checkudata(l, 1, "beat.widget");

	lv_obj_set_hidden(o, !lua_toboolean(l, 2));
	return 0;
}

static void show_top(void)
{
	struct page *p = top();

	if (!p)
		return;
	kit_show(p->obj);
	page_title(p);
}

/* ui.show(p): p on screen, on top of the pages before it (Esc goes back) */
static int u_show(lua_State *l)
{
	struct page *p = check_page(l, 1);
	int i;

	for (i = 0; i < depth && stack[i] != p; i++)
		;
	if (i < depth)
		depth = i + 1;
	else if (depth < MAX_STACK)
		stack[depth++] = p;
	else
		return luaL_error(l, "more than %d pages deep", MAX_STACK);
	if (p->list)
		kit_list_refresh(p->list);
	if (!ed)
		show_top();
	return 0;
}

static void ui_back(void)
{
	struct page *p = top();

	if (p && page_get(p, "back") == LUA_TFUNCTION) {
		if (call(0, 1) == 0) {
			int stay = lua_toboolean(L, -1);
			lua_pop(L, 1);
			if (stay)
				return;
		}
		if (err_text)
			return;
	} else if (p)
		lua_pop(L, 1);
	if (depth <= 1)
		quit();
	depth--;
	show_top();
}

static int u_back(lua_State *l)
{
	(void)l;
	ui_back();
	return 0;
}

static void input_done(const char *text, void *ud)
{
	int ref = (int)(intptr_t)ud;

	lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
	luaL_unref(L, LUA_REGISTRYINDEX, ref);
	if (text)
		lua_pushstring(L, text);
	else
		lua_pushnil(L);
	call(1, 0);
}

/* ui.input("Name", "start text", function(text) end): text is nil if cancelled */
static int u_input(lua_State *l)
{
	const char *title = luaL_checkstring(l, 1), *init = luaL_optstring(l, 2, "");

	luaL_checktype(l, 3, LUA_TFUNCTION);
	lua_pushvalue(l, 3);
	kit_input(title, init, 0, input_done, (void *)(intptr_t)luaL_ref(l, LUA_REGISTRYINDEX));
	return 0;
}

static void ed_close(int keep)
{
	char *t = keep ? strdup(lv_textarea_get_text(ed)) : NULL;
	int ref = ed_done;

	lv_obj_delete(ed_box);
	ed = ed_box = NULL;
	ed_done = LUA_NOREF;
	show_top();
	lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
	luaL_unref(L, LUA_REGISTRYINDEX, ref);
	if (t)
		lua_pushstring(L, t);
	else
		lua_pushnil(L);
	free(t);
	call(1, 0);
}

/* ui.editor{ title =, text =, done = function(text) end }: a full page of text; Esc ends it */
static int u_editor(lua_State *l)
{
	luaL_checktype(l, 1, LUA_TTABLE);
	if (ed)
		return luaL_error(l, "one editor at a time");
	lua_getfield(l, 1, "done");
	luaL_checktype(l, -1, LUA_TFUNCTION);
	ed_done = luaL_ref(l, LUA_REGISTRYINDEX);
	lua_getfield(l, 1, "title");
	snprintf(ed_title, sizeof(ed_title), "%s", lua_isstring(l, -1) ? lua_tostring(l, -1) : man.name);
	lua_getfield(l, 1, "text");
	const char *t = lua_isstring(l, -1) ? lua_tostring(l, -1) : "";

	ed_box = lv_obj_create(lv_screen_active());
	lv_obj_remove_style_all(ed_box);
	lv_obj_set_size(ed_box, BEAT_W, BEAT_H);
	lv_obj_set_style_bg_color(ed_box, UI_BG, 0);
	lv_obj_set_style_bg_opa(ed_box, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(ed_box, false);
	ed = lv_textarea_create(ed_box);
	lv_textarea_set_max_length(ed, 32 * 1024);
	lv_textarea_set_text(ed, t);
	lv_obj_set_size(ed, BEAT_W - 8, BEAT_H - 26);
	lv_obj_set_pos(ed, 4, 4);
	lv_obj_set_style_bg_color(ed, UI_BG, 0);
	lv_obj_set_style_bg_opa(ed, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(ed, UI_TEXT, 0);
	lv_obj_set_style_border_color(ed, UI_LINE, 0);
	lv_obj_set_style_border_width(ed, 1, 0);
	lv_obj_set_style_radius(ed, 6, 0);
	lv_obj_set_style_pad_all(ed, 6, 0);
	lv_obj_set_style_anim_duration(ed, 0, LV_PART_CURSOR);
	lv_obj_set_style_border_color(ed, UI_TEXT, LV_PART_CURSOR);
	lv_obj_set_style_border_width(ed, 1, LV_PART_CURSOR);
	lv_obj_set_style_border_side(ed, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
	lv_obj_add_state(ed, LV_STATE_FOCUSED);
	lv_obj_set_style_width(ed, 6, LV_PART_SCROLLBAR);
	kit_hint(ed_box, "Esc  done");
	lua_pop(l, 2);
	beat_app_title(&app, ed_title);
	return 0;
}

static void ed_key(unsigned code, unsigned mods)
{
	switch (code) {
	case KEY_ESC:		ed_close(1); return;
	case KEY_ENTER:		lv_textarea_add_char(ed, '\n'); return;
	case KEY_BACKSPACE:	lv_textarea_delete_char(ed); return;
	case KEY_DELETE:	lv_textarea_delete_char_forward(ed); return;
	case KEY_LEFT:		lv_textarea_cursor_left(ed); return;
	case KEY_RIGHT:		lv_textarea_cursor_right(ed); return;
	case KEY_UP:		lv_textarea_cursor_up(ed); return;
	case KEY_DOWN:		lv_textarea_cursor_down(ed); return;
	case KEY_HOME:		lv_textarea_set_cursor_pos(ed, 0); return;
	case KEY_END:		lv_textarea_set_cursor_pos(ed, LV_TEXTAREA_CURSOR_LAST); return;
	case KEY_TAB:		lv_textarea_add_text(ed, "  "); return;
	}
	int c = beat_key_char(code, mods);
	if (c && !(mods & (BMOD_CTRL | BMOD_ALT)))
		lv_textarea_add_char(ed, c);
}

/* a timer keeps its Lua object (and function) referenced while it runs */
struct timer { lv_timer_t *t; int fn, self, once; };

static void timer_end(struct timer *tm)
{
	lv_timer_delete(tm->t);
	tm->t = NULL;
	luaL_unref(L, LUA_REGISTRYINDEX, tm->fn);
	luaL_unref(L, LUA_REGISTRYINDEX, tm->self);
}

static void timer_cb(lv_timer_t *lt)
{
	struct timer *tm = lv_timer_get_user_data(lt);

	lua_rawgeti(L, LUA_REGISTRYINDEX, tm->fn);
	if (tm->once)
		timer_end(tm);
	call(0, 0);
}

static int add_timer(lua_State *l, int once)
{
	int ms = luaL_checkinteger(l, 1);
	struct timer *tm;

	luaL_checktype(l, 2, LUA_TFUNCTION);
	tm = lua_newuserdatauv(l, sizeof(*tm), 0);
	luaL_setmetatable(l, "beat.timer");
	lua_pushvalue(l, 2);
	tm->fn = luaL_ref(l, LUA_REGISTRYINDEX);
	lua_pushvalue(l, -1);
	tm->self = luaL_ref(l, LUA_REGISTRYINDEX);
	tm->once = once;
	tm->t = lv_timer_create(timer_cb, ms < 1 ? 1 : ms, tm);
	return 1;
}

static int u_every(lua_State *l) { return add_timer(l, 0); }
static int u_after(lua_State *l) { return add_timer(l, 1); }

static int t_stop(lua_State *l)
{
	struct timer *tm = luaL_checkudata(l, 1, "beat.timer");

	if (tm->t)
		timer_end(tm);
	return 0;
}

static void ui_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	struct page *p = top();
	const char *n;
	int i;

	(void)a;
	if (err_text) {
		if (value == 1 && code == KEY_ESC)
			quit();
		return;
	}
	if (ed) {
		if (value)
			ed_key(code, mods);
		return;
	}
	if (kit_key(code, value, mods) || !value || !p)
		return;
	news_done(p);
	if (p->list && kit_list_key(p->list, code))
		return;
	n = key_name(code);
	if (n && page_get(p, "on_key") == LUA_TFUNCTION) {
		int c = beat_key_char(code, mods);
		char s[2] = { (char)c, 0 };
		lua_pushstring(L, n);
		if (c && !(mods & (BMOD_CTRL | BMOD_ALT)))
			lua_pushstring(L, s);
		else
			lua_pushnil(L);
		if (call(2, 1) || err_text)
			return;
		int took = lua_toboolean(L, -1);
		lua_pop(L, 1);
		if (took)
			return;
	} else if (n)
		lua_pop(L, 1);
	i = p->list ? kit_list_sel(p->list) : -1;
	if (i >= 0 && (code == KEY_A || code == KEY_D || code == KEY_LEFT || code == KEY_RIGHT)) {
		if (list_get(p, "adjust") == LUA_TFUNCTION) {
			lua_pushinteger(L, i + 1);
			lua_pushinteger(L, code == KEY_A || code == KEY_LEFT ? -1 : 1);
			if (call(2, 0) == 0)
				kit_list_refresh(p->list);
		} else
			lua_pop(L, 1);
		return;
	}
	if (i >= 0 && (code == KEY_ENTER || code == KEY_SPACE)) {
		if (list_get(p, "pick") == LUA_TFUNCTION) {
			lua_pushinteger(L, i + 1);
			call(1, 0);
		} else
			lua_pop(L, 1);
		return;
	}
	if (code == KEY_ESC || code == KEY_BACKSPACE)
		ui_back();
}

/* ======== both ======== */

static void show_error(void)
{
	char buf[1600];

	/* the message and the lines of the app's own files in the traceback */
	snprintf(buf, sizeof(buf), "%s", err_text);
	if (man.game) {
		int y = 4, col = 0, x = 4;
		fill(0, 0, BEAT_W, BEAT_H, rgb565(0x50, 0x10, 0x10));
		text(4, 4, "Error", 0xffff, 2);
		y += 2 * FH + 4;
		for (const char *s = buf; *s && y < BEAT_H - 2 * FH; s++) {
			if (*s == '\n' || col == 52) {
				y += FH + 1;
				col = 0;
				x = 4;
				if (*s == '\n')
					continue;
			}
			char c[2] = { *s == '\t' ? ' ' : *s, 0 };
			text(x, y, c, 0xffff, 1);
			x += FW;
			col++;
		}
		text(4, BEAT_H - FH - 4, "Esc  close", rgb565(0xc0, 0xc0, 0xc0), 1);
		if (app.focused)
			present();
		return;
	}
	if (ed) {
		lv_obj_delete(ed_box);
		ed = ed_box = NULL;
	}
	err_box = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(err_box);
	lv_obj_set_size(err_box, BEAT_W, BEAT_H);
	lv_obj_set_style_bg_color(err_box, lv_color_hex(0x501010), 0);
	lv_obj_set_style_bg_opa(err_box, LV_OPA_COVER, 0);
	lv_obj_t *t = lv_label_create(err_box);
	lv_label_set_text(t, "Error");
	lv_obj_set_style_text_font(t, &lv_font_montserrat_20, 0);
	lv_obj_set_style_text_color(t, lv_color_white(), 0);
	lv_obj_set_pos(t, 8, 6);
	lv_obj_t *m = lv_label_create(err_box);
	lv_label_set_text(m, buf);
	lv_obj_set_width(m, BEAT_W - 16);
	lv_label_set_long_mode(m, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_set_style_text_font(m, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(m, lv_color_white(), 0);
	lv_obj_set_pos(m, 8, 36);
	lv_obj_t *h = lv_label_create(err_box);
	lv_label_set_text(h, "Esc  close");
	lv_obj_set_style_text_font(h, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(h, lv_color_hex(0xc0c0c0), 0);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -5);
	beat_app_title(&app, man.name);
}

static int l_print(lua_State *l)
{
	int n = lua_gettop(l);

	fprintf(stderr, "%s:", man.name);
	for (int i = 1; i <= n; i++)
		fprintf(stderr, " %s", luaL_tolstring(l, i, NULL)), lua_pop(l, 1);
	fputc('\n', stderr);
	return 0;
}

static int a_quit(lua_State *l)
{
	(void)l;
	quit();
	return 0;
}

static int a_title(lua_State *l)
{
	beat_app_title(&app, luaL_checkstring(l, 1));
	return 0;
}

static int a_ms(lua_State *l)
{
	lua_pushinteger(l, now_ms());
	return 1;
}

/* app.shown(): whether the app is on the screen (timers still run while it is not) */
static int a_shown(lua_State *l)
{
	lua_pushboolean(l, app.focused);
	return 1;
}

/* load() for sandboxed apps: text only (compiled chunks can break out) */
static int l_load_text(lua_State *l)
{
	lua_settop(l, 4);
	lua_pushliteral(l, "t");
	lua_replace(l, 3);
	lua_pushvalue(l, lua_upvalueindex(1));
	lua_insert(l, 1);
	lua_call(l, 4, LUA_MULTRET);
	return lua_gettop(l);
}

static const char prelude[] =
	"local file, load, pcall, type, pairs, fmt, concat, error = "
	"  file, load, pcall, type, pairs, string.format, table.concat, error\n"
	"local function ser(v, out, seen)\n"
	"  local t = type(v)\n"
	"  if t == 'table' then\n"
	"    if seen[v] then error('store.save: a table inside itself', 3) end\n"
	"    seen[v] = true; out[#out + 1] = '{'\n"
	"    for k, x in pairs(v) do\n"
	"      local tk, tx = type(k), type(x)\n"
	"      if (tk == 'string' or tk == 'number' or tk == 'boolean') and\n"
	"         (tx == 'string' or tx == 'number' or tx == 'boolean' or tx == 'table') then\n"
	"        out[#out + 1] = '['; ser(k, out, seen); out[#out + 1] = ']='\n"
	"        ser(x, out, seen); out[#out + 1] = ','\n"
	"      end\n"
	"    end\n"
	"    out[#out + 1] = '}'; seen[v] = nil\n"
	"  else out[#out + 1] = fmt('%q', v) end\n"
	"end\n"
	"store = {}\n"
	"function store.save(t)\n"
	"  local out = { 'return ' }; ser(t, out, {})\n"
	"  return file.write('save.dat', concat(out))\n"
	"end\n"
	"function store.load()\n"
	"  local s = file.read('save.dat'); if not s then return nil end\n"
	"  local f = load(s, '=save.dat', 't', {}); if not f then return nil end\n"
	"  local ok, v = pcall(f); if ok then return v end\n"
	"end\n"
	"local loaded, G = {}, _ENV\n"
	"function require(name)\n"
	"  if loaded[name] ~= nil then return loaded[name] end\n"
	"  if type(name) ~= 'string' or not name:match('^[%w_]+$') then\n"
	"    error('require: a module of this app, by name (\"enemies\" for enemies.lua)', 2) end\n"
	"  local src, err = file.read(name .. '.lua'); if not src then error(err, 2) end\n"
	"  local f = assert(load(src, '@' .. name .. '.lua', 't', G))\n"
	"  local r = f(name); if r == nil then r = true end\n"
	"  loaded[name] = r; return r\n"
	"end\n";

static void reg(const char *name, const luaL_Reg *fns)
{
	lua_newtable(L);
	luaL_setfuncs(L, fns, 0);
	lua_setglobal(L, name);
}

static void *app_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
	(void)ud;
	if (!ptr)
		osize = 0;
	if (!nsize) {
		free(ptr);
		mem_used -= osize;
		return NULL;
	}
	if (mem_used - osize + nsize > MEM_LIMIT)
		return NULL;
	void *p = realloc(ptr, nsize);
	if (p)
		mem_used += nsize - osize;
	return p;
}

static void setup(const char *dir, int sandboxed)
{
	static const luaL_Reg file_fns[] = {
		{ "read", f_read }, { "write", f_write }, { "remove", f_remove },
		{ "list", f_list }, { "mkdir", f_mkdir }, { NULL, NULL } };
	static const luaL_Reg app_fns[] = {
		{ "quit", a_quit }, { "title", a_title }, { "ms", a_ms }, { "shown", a_shown },
		{ NULL, NULL } };
	static const luaL_Reg gfx_fns[] = {
		{ "clear", g_clear }, { "pixel", g_pixel }, { "line", g_line }, { "rect", g_rect },
		{ "fill", g_fill }, { "circle", g_circle }, { "text", g_text }, { "camera", g_camera },
		{ "sprite", g_sprite }, { "load", g_load }, { "draw", g_draw }, { "map", g_map },
		{ "fps", g_fps }, { NULL, NULL } };
	static const luaL_Reg key_fns[] = { { "down", k_down }, { "pressed", k_pressed }, { NULL, NULL } };
	static const luaL_Reg ui_fns[] = {
		{ "page", u_page }, { "show", u_show }, { "back", u_back }, { "input", u_input },
		{ "editor", u_editor }, { "every", u_every }, { "after", u_after }, { NULL, NULL } };
	static const luaL_Reg page_fns[] = {
		{ "list", p_list }, { "refresh", p_refresh }, { "selected", p_selected },
		{ "select", p_select }, { "hint", p_hint }, { "news", p_news }, { "title", p_title },
		{ "label", p_label }, { "bar", p_bar }, { NULL, NULL } };
	static const luaL_Reg widget_fns[] = { { "set", w_set }, { "show", w_show }, { NULL, NULL } };

	L = lua_newstate(app_alloc, NULL, (unsigned)now_us());
	if (!L) {
		fprintf(stderr, "beat-lua: no memory\n");
		exit(1);
	}
	lua_sethook(L, slow_hook, LUA_MASKCOUNT, 1000000);
	luaL_openselectedlibs(L, LUA_GLIBK | LUA_COLIBK | LUA_MATHLIBK | LUA_STRLIBK | LUA_TABLIBK |
				  LUA_UTF8LIBK | LUA_OSLIBK | (sandboxed ? 0 : LUA_IOLIBK), 0);
	if (sandboxed) {
		static const char *const gone[] = { "dofile", "loadfile", NULL };
		static const char *const os_gone[] = { "execute", "exit", "getenv", "remove", "rename",
						       "tmpname", "setlocale", NULL };
		for (int i = 0; gone[i]; i++) {
			lua_pushnil(L);
			lua_setglobal(L, gone[i]);
		}
		lua_getglobal(L, "os");
		for (int i = 0; os_gone[i]; i++) {
			lua_pushnil(L);
			lua_setfield(L, -2, os_gone[i]);
		}
		lua_pop(L, 1);
		lua_getglobal(L, "string");
		lua_pushnil(L);
		lua_setfield(L, -2, "dump");
		lua_pop(L, 1);
		lua_getglobal(L, "load");
		lua_pushcclosure(L, l_load_text, 1);
		lua_setglobal(L, "load");
	}
	lua_register(L, "print", l_print);
	lua_register(L, "rgb", l_rgb);
	lua_createtable(L, 16, 16);
	for (int i = 0; i < 16; i++) {
		lua_pushinteger(L, rgb565(pal[i].rgb >> 16, pal[i].rgb >> 8 & 255, pal[i].rgb & 255));
		lua_pushvalue(L, -1);
		lua_setfield(L, -3, pal[i].name);
		lua_rawseti(L, -2, i + 1);
	}
	lua_setglobal(L, "pal");
	reg("file", file_fns);
	reg("app", app_fns);
	lua_getglobal(L, "app");
	lua_pushstring(L, man.name);
	lua_setfield(L, -2, "name");
	if (!sandboxed) {
		lua_pushstring(L, dir);
		lua_setfield(L, -2, "dir");
	}
	lua_pop(L, 1);
	if (man.game) {
		reg("gfx", gfx_fns);
		lua_getglobal(L, "gfx");
		lua_pushinteger(L, BEAT_W);
		lua_setfield(L, -2, "width");
		lua_pushinteger(L, BEAT_H);
		lua_setfield(L, -2, "height");
		lua_pop(L, 1);
		reg("key", key_fns);
		luaL_newmetatable(L, "beat.sprite");
		lua_pushcfunction(L, spr_index);
		lua_setfield(L, -2, "__index");
		lua_pop(L, 1);
	} else {
		reg("ui", ui_fns);
		luaL_newmetatable(L, "beat.page");
		luaL_newlib(L, page_fns);
		lua_setfield(L, -2, "_methods");
		lua_pop(L, 1);
		luaL_newmetatable(L, "beat.widget");
		luaL_newlib(L, widget_fns);
		lua_setfield(L, -2, "__index");
		lua_pop(L, 1);
		luaL_newmetatable(L, "beat.timer");
		lua_newtable(L);
		lua_pushcfunction(L, t_stop);
		lua_setfield(L, -2, "stop");
		lua_setfield(L, -2, "__index");
		lua_pop(L, 1);
	}
	if (luaL_loadbufferx(L, prelude, sizeof(prelude) - 1, "=prelude", "t") || lua_pcall(L, 0, 0, 0)) {
		fprintf(stderr, "beat-lua: %s\n", lua_tostring(L, -1));
		exit(1);
	}
}

/* pages: methods first, then the page's own fields (its callbacks) */
static int page_index(lua_State *l)
{
	lua_getfield(l, lua_upvalueindex(1), luaL_checkstring(l, 2));
	if (!lua_isnil(l, -1))
		return 1;
	lua_getiuservalue(l, 1, 1);
	lua_pushvalue(l, 2);
	lua_rawget(l, -2);
	return 1;
}

static int page_newindex(lua_State *l)
{
	lua_getiuservalue(l, 1, 1);
	lua_pushvalue(l, 2);
	lua_pushvalue(l, 3);
	lua_rawset(l, -3);
	return 0;
}

static void on_close(struct beat_app *a)
{
	(void)a;
	if (!err_text && get_fn("on_close"))
		call(0, 0);
}

int lua_app_main(int argc, char **argv)
{
	char dir[PATH_MAX];
	size_t len;
	char *src;
	long long t0 = now_ms();

	if (argc < 2 || !realpath(argv[1], dir)) {
		fprintf(stderr, "usage: beat-lua FOLDER   (a Lua app: FOLDER/app.lua, FOLDER/main.lua)\n");
		return 2;
	}
	if (luakit_manifest(dir, &man)) {
		fprintf(stderr, "beat-lua: %s: no app here (app.lua returning { name = ... } and main.lua)\n", dir);
		return 1;
	}
	dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0 || beat_app_open(&app, man.name))
		return 1;
	app.on_close = on_close;
	/* the system's own apps may ask for the whole library */
	int builtin = !strncmp(dir, LUAKIT_APPS "/", strlen(LUAKIT_APPS) + 1);
	setup(dir, !(builtin && man.system));
	if (!man.game) {
		lua_getfield(L, LUA_REGISTRYINDEX, "beat.page");
		lua_getfield(L, -1, "_methods");
		lua_pushcclosure(L, page_index, 1);
		lua_setfield(L, -2, "__index");
		lua_pushcfunction(L, page_newindex);
		lua_setfield(L, -2, "__newindex");
		lua_pop(L, 1);
		beat_app_lvgl(&app);
		app.on_key = ui_key;
		kit_init(&app);
	} else {
		load_font();
		app.on_key = game_key;
		app.on_focus = game_focus;
		memcpy(back, app.px, sizeof(back));
	}
	beat_app_title(&app, man.name);
	src = read_at(dfd, "main.lua", MAX_FILE, &len);
	lua_pushcfunction(L, msgh);
	if (!src)
		fail("main.lua: cannot be read");
	else if (luaL_loadbufferx(L, src, len, "@main.lua", "t") != LUA_OK) {
		fail(lua_tostring(L, -1));
		lua_pop(L, 1);
	} else
		call(0, 0);
	lua_pop(L, 1);
	free(src);
	if (!err_text && get_fn("init"))
		call(0, 0);
	if (man.game) {
		if (!err_text && get_fn("draw") && call(0, 0) == 0)
			present();
		fprintf(stderr, "beat-lua %s: first frame in %lld ms, %zu KB of Lua\n", man.name,
			now_ms() - t0, mem_used / 1024);
		return game_loop();
	}
	if (!err_text && !depth) {	/* no page shown: an empty one, so Esc still closes */
		lua_settop(L, 0);
		lua_newtable(L);
		u_page(L);
		lua_remove(L, 1);
		u_show(L);
		lua_settop(L, 0);
	}
	lv_refr_now(NULL);
	fprintf(stderr, "beat-lua %s: on screen in %lld ms, %zu KB of Lua\n", man.name, now_ms() - t0,
		mem_used / 1024);
	return beat_app_lvgl_run(&app);
}
