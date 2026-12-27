/* beats: the AI agent's engine.  The agent itself is Lua (/usr/lib/beats,
 * or $BEATS_LIB); this is the program that runs it (as the links "beats" and
 * "mainframe beats") and "bsys", the C it needs: JSON, processes with a time
 * limit and another user, poll, files, the terminal, and a PNG of the screen.
 *
 * Processes: spawn() starts argv in a session of its own (so kill(-pid) ends
 * everything it started), as another uid/gid if asked, with limits; its
 * stdout and stderr come back on one non-blocking pipe.  Data for fd 3 goes
 * through a pipe filled before the child starts (curl reads its headers, with
 * the key, from there: never on a command line). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#define BEATS_LIB	"/usr/lib/beats"

static volatile sig_atomic_t s_sigint;
static int s_null_ref;		/* bsys.null */
static int s_array_ref;		/* the metatable that marks a JSON array */

/* ---------------- JSON ---------------- */

struct jd {
	lua_State *L;
	const char *p, *end, *start;
	int depth;
};

static void jd_ws(struct jd *d)
{
	while (d->p < d->end && (*d->p == ' ' || *d->p == '\t' || *d->p == '\n' || *d->p == '\r'))
		d->p++;
}

static int jd_fail(struct jd *d, const char *what)
{
	return luaL_error(d->L, "JSON: %s at byte %d", what, (int)(d->p - d->start));
}

static void utf8_put(luaL_Buffer *b, unsigned c)
{
	if (c < 0x80)
		luaL_addchar(b, (char)c);
	else if (c < 0x800) {
		luaL_addchar(b, (char)(0xC0 | (c >> 6)));
		luaL_addchar(b, (char)(0x80 | (c & 0x3F)));
	} else if (c < 0x10000) {
		luaL_addchar(b, (char)(0xE0 | (c >> 12)));
		luaL_addchar(b, (char)(0x80 | ((c >> 6) & 0x3F)));
		luaL_addchar(b, (char)(0x80 | (c & 0x3F)));
	} else {
		luaL_addchar(b, (char)(0xF0 | (c >> 18)));
		luaL_addchar(b, (char)(0x80 | ((c >> 12) & 0x3F)));
		luaL_addchar(b, (char)(0x80 | ((c >> 6) & 0x3F)));
		luaL_addchar(b, (char)(0x80 | (c & 0x3F)));
	}
}

static int hex4(const char *p)
{
	int v = 0;
	for (int i = 0; i < 4; i++) {
		char c = p[i];
		v <<= 4;
		if (c >= '0' && c <= '9') v |= c - '0';
		else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
		else return -1;
	}
	return v;
}

static void jd_value(struct jd *d);

static void jd_string(struct jd *d)
{
	luaL_Buffer b;
	d->p++;				/* the quote */
	luaL_buffinit(d->L, &b);
	for (;;) {
		const char *s = d->p;
		while (d->p < d->end && *d->p != '"' && *d->p != '\\')
			d->p++;
		luaL_addlstring(&b, s, d->p - s);
		if (d->p >= d->end)
			jd_fail(d, "unfinished string");
		if (*d->p == '"') {
			d->p++;
			break;
		}
		d->p++;			/* the backslash */
		if (d->p >= d->end)
			jd_fail(d, "unfinished string");
		char c = *d->p++;
		switch (c) {
		case 'n': luaL_addchar(&b, '\n'); break;
		case 't': luaL_addchar(&b, '\t'); break;
		case 'r': luaL_addchar(&b, '\r'); break;
		case 'b': luaL_addchar(&b, '\b'); break;
		case 'f': luaL_addchar(&b, '\f'); break;
		case 'u': {
			if (d->end - d->p < 4 || hex4(d->p) < 0)
				jd_fail(d, "bad \\u");
			unsigned u = hex4(d->p);
			d->p += 4;
			if (u >= 0xD800 && u < 0xDC00 && d->end - d->p >= 6 && d->p[0] == '\\' &&
			    d->p[1] == 'u' && hex4(d->p + 2) >= 0xDC00 && hex4(d->p + 2) < 0xE000) {
				u = 0x10000 + ((u - 0xD800) << 10) + (hex4(d->p + 2) - 0xDC00);
				d->p += 6;
			} else if (u >= 0xD800 && u < 0xE000)
				u = 0xFFFD;
			utf8_put(&b, u);
			break;
		}
		default: luaL_addchar(&b, c); break;	/* " \ / */
		}
	}
	luaL_pushresult(&b);
}

static void jd_value(struct jd *d)
{
	lua_State *L = d->L;
	jd_ws(d);
	if (d->p >= d->end)
		jd_fail(d, "nothing");
	if (++d->depth > 200)
		jd_fail(d, "too deep");
	luaL_checkstack(L, 4, "JSON");
	char c = *d->p;
	if (c == '{') {
		d->p++;
		lua_newtable(L);
		jd_ws(d);
		if (d->p < d->end && *d->p == '}')
			d->p++;
		else
			for (;;) {
				jd_ws(d);
				if (d->p >= d->end || *d->p != '"')
					jd_fail(d, "expected a key");
				jd_string(d);
				jd_ws(d);
				if (d->p >= d->end || *d->p != ':')
					jd_fail(d, "expected :");
				d->p++;
				jd_value(d);
				lua_rawset(L, -3);
				jd_ws(d);
				if (d->p < d->end && *d->p == ',') {
					d->p++;
					continue;
				}
				if (d->p < d->end && *d->p == '}') {
					d->p++;
					break;
				}
				jd_fail(d, "expected , or }");
			}
	} else if (c == '[') {
		d->p++;
		lua_newtable(L);
		lua_rawgeti(L, LUA_REGISTRYINDEX, s_array_ref);
		lua_setmetatable(L, -2);
		jd_ws(d);
		if (d->p < d->end && *d->p == ']')
			d->p++;
		else
			for (lua_Integer i = 1;; i++) {
				jd_value(d);
				lua_rawseti(L, -2, i);
				jd_ws(d);
				if (d->p < d->end && *d->p == ',') {
					d->p++;
					continue;
				}
				if (d->p < d->end && *d->p == ']') {
					d->p++;
					break;
				}
				jd_fail(d, "expected , or ]");
			}
	} else if (c == '"') {
		jd_string(d);
	} else if (c == 't' && d->end - d->p >= 4 && !memcmp(d->p, "true", 4)) {
		d->p += 4;
		lua_pushboolean(L, 1);
	} else if (c == 'f' && d->end - d->p >= 5 && !memcmp(d->p, "false", 5)) {
		d->p += 5;
		lua_pushboolean(L, 0);
	} else if (c == 'n' && d->end - d->p >= 4 && !memcmp(d->p, "null", 4)) {
		d->p += 4;
		lua_rawgeti(L, LUA_REGISTRYINDEX, s_null_ref);
	} else if (c == '-' || (c >= '0' && c <= '9')) {
		char num[64];
		const char *s = d->p;
		int fl = 0;
		while (d->p < d->end && strchr("+-0123456789.eE", *d->p)) {
			if (*d->p == '.' || *d->p == 'e' || *d->p == 'E')
				fl = 1;
			d->p++;
		}
		size_t n = d->p - s;
		if (n >= sizeof(num))
			jd_fail(d, "number too long");
		memcpy(num, s, n);
		num[n] = 0;
		if (!fl) {
			char *e;
			errno = 0;
			long long v = strtoll(num, &e, 10);
			if (!errno && !*e) {
				lua_pushinteger(L, (lua_Integer)v);
				d->depth--;
				return;
			}
		}
		lua_pushnumber(L, strtod(num, NULL));
	} else
		jd_fail(d, "unexpected character");
	d->depth--;
}

static int l_json_decode(lua_State *L)
{
	size_t n;
	const char *s = luaL_checklstring(L, 1, &n);
	struct jd d = { L, s, s + n, s, 0 };
	jd_value(&d);
	jd_ws(&d);
	if (d.p != d.end)
		jd_fail(&d, "text after the value");
	return 1;
}

/* is the table at idx an array: marked, or 1..n with nothing else (not empty) */
static int is_array(lua_State *L, int idx, lua_Integer *n)
{
	*n = (lua_Integer)lua_rawlen(L, idx);
	if (lua_getmetatable(L, idx)) {
		lua_rawgeti(L, LUA_REGISTRYINDEX, s_array_ref);
		int m = lua_rawequal(L, -1, -2);
		lua_pop(L, 2);
		if (m)
			return 1;
	}
	if (*n == 0)
		return 0;
	lua_Integer count = 0;
	lua_pushnil(L);
	while (lua_next(L, idx)) {
		lua_pop(L, 1);
		if (lua_type(L, -1) != LUA_TNUMBER || !lua_isinteger(L, -1)) {
			lua_pop(L, 1);
			return 0;
		}
		count++;
	}
	return count == *n;
}

/* the encoder's output: a growing C buffer, owned by a userdata (freed by
 * its __gc if an error jumps out) */
struct sb {
	char *p;
	size_t n, cap;
};

static int sb_gc(lua_State *L)
{
	struct sb *b = lua_touserdata(L, 1);
	free(b->p);
	b->p = NULL;
	return 0;
}

static void sb_grow(lua_State *L, struct sb *b, size_t more)
{
	if (b->n + more <= b->cap)
		return;
	size_t cap = b->cap ? b->cap : 1024;
	while (cap < b->n + more)
		cap *= 2;
	char *p = realloc(b->p, cap);
	if (!p)
		luaL_error(L, "JSON: no memory");
	b->p = p;
	b->cap = cap;
}

static void sb_add(lua_State *L, struct sb *b, const char *s, size_t n)
{
	sb_grow(L, b, n);
	memcpy(b->p + b->n, s, n);
	b->n += n;
}

#define sb_str(L, b, s)	sb_add(L, b, s, strlen(s))
#define sb_ch(L, b, c)	do { char c_ = (c); sb_add(L, b, &c_, 1); } while (0)

/* a string as JSON; bytes that aren't UTF-8 become U+FFFD (servers refuse them) */
static void je_string(lua_State *L, struct sb *b, const char *s, size_t n)
{
	static const char hx[] = "0123456789abcdef";
	sb_grow(L, b, n + 2);
	sb_ch(L, b, '"');
	for (size_t i = 0; i < n;) {
		unsigned char c = (unsigned char)s[i];
		if (c == '"' || c == '\\') {
			char e[2] = { '\\', (char)c };
			sb_add(L, b, e, 2);
			i++;
		} else if (c < 0x20) {
			switch (c) {
			case '\n': sb_str(L, b, "\\n"); break;
			case '\t': sb_str(L, b, "\\t"); break;
			case '\r': sb_str(L, b, "\\r"); break;
			default: {
				char e[6] = { '\\', 'u', '0', '0', hx[c >> 4], hx[c & 15] };
				sb_add(L, b, e, 6);
			}
			}
			i++;
		} else if (c < 0x80) {
			size_t j = i;
			while (j < n && (unsigned char)s[j] >= 0x20 && (unsigned char)s[j] < 0x80 &&
			       s[j] != '"' && s[j] != '\\')
				j++;
			sb_add(L, b, s + i, j - i);
			i = j;
		} else {
			int len = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
			int ok = len && i + len <= n;
			for (int k = 1; ok && k < len; k++)
				ok = ((unsigned char)s[i + k] & 0xC0) == 0x80;
			if (ok && len == 3 && c == 0xE0 && (unsigned char)s[i + 1] < 0xA0) ok = 0;
			if (ok && len == 3 && c == 0xED && (unsigned char)s[i + 1] >= 0xA0) ok = 0;
			if (ok && len == 4 && c == 0xF0 && (unsigned char)s[i + 1] < 0x90) ok = 0;
			if (ok && len == 4 && c == 0xF4 && (unsigned char)s[i + 1] >= 0x90) ok = 0;
			if (ok) {
				sb_add(L, b, s + i, len);
				i += len;
			} else {
				sb_str(L, b, "\xEF\xBF\xBD");
				i++;
			}
		}
	}
	sb_ch(L, b, '"');
}

static void je_value(lua_State *L, struct sb *b, int idx, int depth)
{
	if (depth > 100)
		luaL_error(L, "JSON: too deep");
	luaL_checkstack(L, 6, "JSON");
	switch (lua_type(L, idx)) {
	case LUA_TNIL:
	case LUA_TLIGHTUSERDATA:
		sb_str(L, b, "null");
		break;
	case LUA_TBOOLEAN:
		sb_str(L, b, lua_toboolean(L, idx) ? "true" : "false");
		break;
	case LUA_TNUMBER: {
		char num[48];
		if (lua_isinteger(L, idx))
			snprintf(num, sizeof(num), "%lld", (long long)lua_tointeger(L, idx));
		else {
			double v = lua_tonumber(L, idx);
			if (isnan(v) || isinf(v))
				strcpy(num, "null");
			else
				snprintf(num, sizeof(num), "%.14g", v);
		}
		sb_str(L, b, num);
		break;
	}
	case LUA_TSTRING: {
		size_t n;
		const char *s = lua_tolstring(L, idx, &n);
		je_string(L, b, s, n);
		break;
	}
	case LUA_TTABLE: {
		lua_Integer n;
		if (is_array(L, idx, &n)) {
			sb_ch(L, b, '[');
			for (lua_Integer i = 1; i <= n; i++) {
				if (i > 1)
					sb_ch(L, b, ',');
				lua_rawgeti(L, idx, i);
				je_value(L, b, lua_gettop(L), depth + 1);
				lua_pop(L, 1);
			}
			sb_ch(L, b, ']');
		} else {
			int first = 1;
			sb_ch(L, b, '{');
			lua_pushnil(L);
			while (lua_next(L, idx)) {
				int t = lua_type(L, -2);
				if (t == LUA_TSTRING || t == LUA_TNUMBER) {
					if (!first)
						sb_ch(L, b, ',');
					first = 0;
					size_t kn;
					lua_pushvalue(L, -2);
					const char *k = lua_tolstring(L, -1, &kn);
					je_string(L, b, k, kn);
					lua_pop(L, 1);
					sb_ch(L, b, ':');
					je_value(L, b, lua_gettop(L), depth + 1);
				}
				lua_pop(L, 1);
			}
			sb_ch(L, b, '}');
		}
		break;
	}
	default:
		luaL_error(L, "JSON: can't encode a %s", luaL_typename(L, idx));
	}
}

static int l_json_encode(lua_State *L)
{
	lua_settop(L, 1);
	struct sb *b = lua_newuserdatauv(L, sizeof(*b), 0);
	memset(b, 0, sizeof(*b));
	if (luaL_newmetatable(L, "beats.sb")) {
		lua_pushcfunction(L, sb_gc);
		lua_setfield(L, -2, "__gc");
	}
	lua_setmetatable(L, -2);
	je_value(L, b, 1, 0);
	lua_pushlstring(L, b->p ? b->p : "", b->n);
	free(b->p);
	b->p = NULL;
	return 1;
}

static int l_array(lua_State *L)
{
	if (lua_isnoneornil(L, 1))
		lua_newtable(L);
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_settop(L, 1);
	lua_rawgeti(L, LUA_REGISTRYINDEX, s_array_ref);
	lua_setmetatable(L, 1);
	return 1;
}

static int l_is_array(lua_State *L)
{
	lua_Integer n;
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_pushboolean(L, is_array(L, 1, &n));
	return 1;
}

/* ---------------- processes ---------------- */

static int opt_int(lua_State *L, int t, const char *k, int def)
{
	lua_getfield(L, t, k);
	int v = lua_isnil(L, -1) ? def : (int)lua_tointeger(L, -1);
	lua_pop(L, 1);
	return v;
}

/* spawn(argv, {uid=, gid=, cwd=, env={"K=V",...}, fd3=data, mem=bytes, cpu=s,
 *        nproc=, fsize=bytes, stdin=bool, stderr=bool (default true)})
 * -> pid, out_fd, in_fd (in_fd: only with stdin=true) */
static int l_spawn(lua_State *L)
{
	luaL_checktype(L, 1, LUA_TTABLE);
	int o = lua_istable(L, 2) ? 2 : 0;
	int argc = (int)lua_rawlen(L, 1);
	if (argc < 1 || argc > 64)
		return luaL_error(L, "spawn: argv");
	const char *argv[65];
	for (int i = 0; i < argc; i++) {
		lua_rawgeti(L, 1, i + 1);
		argv[i] = luaL_checkstring(L, -1);
		lua_pop(L, 1);	/* (still in the table) */
	}
	argv[argc] = NULL;
	const char *envp[65];
	int envc = -1;
	int uid = -1, gid = -1, mem = 0, cpu = 0, nproc = 0, fsize = 0, want_in = 0, want_err = 1;
	const char *cwd = NULL, *fd3 = NULL;
	size_t fd3n = 0;
	if (o) {
		uid = opt_int(L, o, "uid", -1);
		gid = opt_int(L, o, "gid", uid);
		mem = opt_int(L, o, "mem", 0);
		cpu = opt_int(L, o, "cpu", 0);
		nproc = opt_int(L, o, "nproc", 0);
		fsize = opt_int(L, o, "fsize", 0);
		lua_getfield(L, o, "stdin");
		want_in = lua_toboolean(L, -1);
		lua_pop(L, 1);
		lua_getfield(L, o, "stderr");
		if (!lua_isnil(L, -1))
			want_err = lua_toboolean(L, -1);
		lua_pop(L, 1);
		lua_getfield(L, o, "cwd");
		cwd = lua_tostring(L, -1);
		lua_pop(L, 1);	/* (the table keeps it) */
		lua_getfield(L, o, "fd3");
		fd3 = lua_tolstring(L, -1, &fd3n);
		lua_pop(L, 1);
		lua_getfield(L, o, "env");
		if (lua_istable(L, -1)) {
			envc = (int)lua_rawlen(L, -1);
			if (envc > 64)
				envc = 64;
			for (int i = 0; i < envc; i++) {
				lua_rawgeti(L, -1, i + 1);
				envp[i] = lua_tostring(L, -1);
				lua_pop(L, 1);
			}
			envp[envc] = NULL;
		}
		lua_pop(L, 1);
	}
	if (fd3 && fd3n > 60000)
		return luaL_error(L, "spawn: fd3 data too big");
	int out[2], in[2] = { -1, -1 }, p3[2] = { -1, -1 }, ep[2];
	if (pipe2(out, O_CLOEXEC))
		goto fail0;
	if (want_in && pipe2(in, O_CLOEXEC))
		goto fail1;
	if (fd3) {
		if (pipe2(p3, O_CLOEXEC))
			goto fail2;
		if (write(p3[1], fd3, fd3n) != (ssize_t)fd3n)
			goto fail3;
		close(p3[1]);
		p3[1] = -1;
	}
	if (pipe2(ep, O_CLOEXEC))	/* exec's error comes back here */
		goto fail3;
	pid_t pid = fork();
	if (pid < 0) {
		close(ep[0]);
		close(ep[1]);
		goto fail3;
	}
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);
		setsid();
		signal(SIGPIPE, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGCHLD, SIG_DFL);
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		/* fds: 0 1 2 (3), the rest closed by CLOEXEC */
		if (p3[0] >= 0 && p3[0] < 3) {
			int t = fcntl(p3[0], F_DUPFD_CLOEXEC, 10);
			p3[0] = t;
		}
		dup2(want_in ? in[0] : nul, 0);
		dup2(out[1], 1);
		dup2(want_err ? out[1] : nul, 2);
		if (p3[0] >= 0)
			dup2(p3[0], 3);
		struct rlimit r;
		if (mem) { r.rlim_cur = r.rlim_max = (rlim_t)mem; setrlimit(RLIMIT_AS, &r); }
		if (cpu) { r.rlim_cur = cpu; r.rlim_max = cpu + 2; setrlimit(RLIMIT_CPU, &r); }
		if (fsize) { r.rlim_cur = r.rlim_max = (rlim_t)fsize; setrlimit(RLIMIT_FSIZE, &r); }
		if (nproc) { r.rlim_cur = r.rlim_max = nproc; setrlimit(RLIMIT_NPROC, &r); }
		if (uid > 0) {
			if (setgroups(0, NULL) || setgid(gid) || setuid(uid) || setuid(0) == 0) {
				int e = EPERM;
				(void)!write(ep[1], &e, sizeof(e));
				_exit(126);
			}
		}
		if (cwd && chdir(cwd) && chdir("/")) { }
		if (envc >= 0) {
			extern char **environ;
			environ = (char **)envp;
		}
		execvp(argv[0], (char **)argv);
		int e = errno;
		(void)!write(ep[1], &e, sizeof(e));
		_exit(127);
	}
	close(ep[1]);
	close(out[1]);
	if (want_in)
		close(in[0]);
	if (p3[0] >= 0)
		close(p3[0]);
	int e = 0;
	ssize_t r;
	while ((r = read(ep[0], &e, sizeof(e))) < 0 && errno == EINTR) { }
	close(ep[0]);
	if (r == sizeof(e)) {
		waitpid(pid, NULL, 0);
		close(out[0]);
		if (want_in)
			close(in[1]);
		lua_pushnil(L);
		lua_pushstring(L, strerror(e));
		return 2;
	}
	fcntl(out[0], F_SETFL, O_NONBLOCK);
	lua_pushinteger(L, pid);
	lua_pushinteger(L, out[0]);
	if (want_in) {
		lua_pushinteger(L, in[1]);
		return 3;
	}
	return 2;
fail3:
	if (p3[0] >= 0) close(p3[0]);
	if (p3[1] >= 0) close(p3[1]);
fail2:
	if (in[0] >= 0) { close(in[0]); close(in[1]); }
fail1:
	close(out[0]);
	close(out[1]);
fail0:
	lua_pushnil(L);
	lua_pushstring(L, strerror(errno));
	return 2;
}

/* read(fd [, max]) -> data, "" at the end, or nil when nothing is there yet */
static int l_read(lua_State *L)
{
	int fd = (int)luaL_checkinteger(L, 1);
	lua_Integer max = luaL_optinteger(L, 2, 16384);
	if (max < 1 || max > 1 << 20)
		max = 16384;
	luaL_Buffer b;
	char *p = luaL_buffinitsize(L, &b, (size_t)max);
	ssize_t n;
	while ((n = read(fd, p, (size_t)max)) < 0 && errno == EINTR) { }
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			lua_pushnil(L);
			return 1;
		}
		n = 0;		/* an error ends it like EOF */
	}
	luaL_pushresultsize(&b, (size_t)n);
	return 1;
}

static int l_write(lua_State *L)
{
	int fd = (int)luaL_checkinteger(L, 1);
	size_t n;
	const char *s = luaL_checklstring(L, 2, &n);
	size_t done = 0;
	while (done < n) {
		ssize_t w = write(fd, s + done, n - done);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				struct pollfd p = { fd, POLLOUT, 0 };
				poll(&p, 1, 1000);
				continue;
			}
			lua_pushnil(L);
			lua_pushstring(L, strerror(errno));
			return 2;
		}
		done += (size_t)w;
	}
	lua_pushinteger(L, (lua_Integer)done);
	return 1;
}

static int l_close(lua_State *L)
{
	close((int)luaL_checkinteger(L, 1));
	return 0;
}

/* poll({fd,...}, ms) -> {fd=true,...} of the ones readable (or closed) */
static int l_poll(lua_State *L)
{
	luaL_checktype(L, 1, LUA_TTABLE);
	int ms = (int)luaL_optinteger(L, 2, -1);
	int n = (int)lua_rawlen(L, 1);
	if (n > 32)
		n = 32;
	struct pollfd p[32];
	for (int i = 0; i < n; i++) {
		lua_rawgeti(L, 1, i + 1);
		p[i].fd = (int)lua_tointeger(L, -1);
		p[i].events = POLLIN;
		p[i].revents = 0;
		lua_pop(L, 1);
	}
	int r = poll(p, n, ms);
	lua_newtable(L);
	if (r > 0)
		for (int i = 0; i < n; i++)
			if (p[i].revents) {
				lua_pushboolean(L, 1);
				lua_rawseti(L, -2, p[i].fd);
			}
	return 1;
}

/* wait(pid [, block]) -> nil while it runs; else its exit code (128+signal) */
static int l_wait(lua_State *L)
{
	pid_t pid = (pid_t)luaL_checkinteger(L, 1);
	int block = lua_toboolean(L, 2);
	int st;
	pid_t r;
	while ((r = waitpid(pid, &st, block ? 0 : WNOHANG)) < 0 && errno == EINTR) { }
	if (r == 0)
		return 0;
	if (r < 0) {
		lua_pushinteger(L, -1);
		return 1;
	}
	lua_pushinteger(L, WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
	return 1;
}

static int l_kill(lua_State *L)
{
	lua_pushboolean(L, kill((pid_t)luaL_checkinteger(L, 1), (int)luaL_optinteger(L, 2, SIGTERM)) == 0);
	return 1;
}

static int l_now(lua_State *L)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	lua_pushinteger(L, (lua_Integer)t.tv_sec * 1000 + t.tv_nsec / 1000000);
	return 1;
}

static int l_time(lua_State *L)
{
	lua_pushinteger(L, (lua_Integer)time(NULL));
	return 1;
}

static int l_sleep(lua_State *L)
{
	int ms = (int)luaL_checkinteger(L, 1);
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&t, &t) && errno == EINTR && !s_sigint) { }
	return 0;
}

/* ---------------- files ---------------- */

static int push_err(lua_State *L)
{
	int e = errno;
	lua_pushnil(L);
	lua_pushstring(L, strerror(e));
	lua_pushinteger(L, e);
	return 3;
}

static int push_stat(lua_State *L, const struct stat *st)
{
	lua_createtable(L, 0, 6);
	const char *t = S_ISREG(st->st_mode) ? "file" : S_ISDIR(st->st_mode) ? "dir" :
			S_ISLNK(st->st_mode) ? "link" : "other";
	lua_pushstring(L, t);
	lua_setfield(L, -2, "type");
	lua_pushinteger(L, (lua_Integer)st->st_size);
	lua_setfield(L, -2, "size");
	lua_pushinteger(L, st->st_mode & 07777);
	lua_setfield(L, -2, "mode");
	lua_pushinteger(L, st->st_uid);
	lua_setfield(L, -2, "uid");
	lua_pushinteger(L, st->st_gid);
	lua_setfield(L, -2, "gid");
	lua_pushinteger(L, (lua_Integer)st->st_mtime);
	lua_setfield(L, -2, "mtime");
	return 1;
}

static int l_stat(lua_State *L)
{
	struct stat st;
	if (stat(luaL_checkstring(L, 1), &st))
		return push_err(L);
	return push_stat(L, &st);
}

static int l_lstat(lua_State *L)
{
	struct stat st;
	if (lstat(luaL_checkstring(L, 1), &st))
		return push_err(L);
	return push_stat(L, &st);
}

static int l_realpath(lua_State *L)
{
	char buf[PATH_MAX];
	if (!realpath(luaL_checkstring(L, 1), buf))
		return push_err(L);
	lua_pushstring(L, buf);
	return 1;
}

static int l_listdir(lua_State *L)
{
	DIR *d = opendir(luaL_checkstring(L, 1));
	if (!d)
		return push_err(L);
	lua_newtable(L);
	int i = 0;
	struct dirent *e;
	while ((e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
			lua_pushstring(L, e->d_name);
			lua_rawseti(L, -2, ++i);
		}
	closedir(d);
	return 1;
}

/* mkdirs(path, mode [, uid, gid]): every missing folder, new ones owned by uid:gid */
static int l_mkdirs(lua_State *L)
{
	char p[PATH_MAX];
	const char *s = luaL_checkstring(L, 1);
	int mode = (int)luaL_optinteger(L, 2, 0755);
	int uid = (int)luaL_optinteger(L, 3, -1), gid = (int)luaL_optinteger(L, 4, -1);
	if (strlen(s) >= sizeof(p))
		return luaL_error(L, "path too long");
	strcpy(p, s);
	for (char *c = p + 1;; c++) {
		if (*c != '/' && *c)
			continue;
		char save = *c;
		*c = 0;
		if (!mkdir(p, mode)) {
			if (uid >= 0 && chown(p, uid, gid)) { }
		} else if (errno != EEXIST)
			return push_err(L);
		*c = save;
		if (!save)
			break;
	}
	struct stat st;
	if (stat(p, &st))
		return push_err(L);
	if (!S_ISDIR(st.st_mode)) {
		errno = ENOTDIR;
		return push_err(L);
	}
	lua_pushboolean(L, 1);
	return 1;
}

static int l_chown(lua_State *L)
{
	if (chown(luaL_checkstring(L, 1), (uid_t)luaL_checkinteger(L, 2), (gid_t)luaL_checkinteger(L, 3)))
		return push_err(L);
	lua_pushboolean(L, 1);
	return 1;
}

static int l_chmod(lua_State *L)
{
	if (chmod(luaL_checkstring(L, 1), (mode_t)luaL_checkinteger(L, 2)))
		return push_err(L);
	lua_pushboolean(L, 1);
	return 1;
}

static int l_rename(lua_State *L)
{
	if (rename(luaL_checkstring(L, 1), luaL_checkstring(L, 2)))
		return push_err(L);
	lua_pushboolean(L, 1);
	return 1;
}

static int l_unlink(lua_State *L)
{
	if (unlink(luaL_checkstring(L, 1)))
		return push_err(L);
	lua_pushboolean(L, 1);
	return 1;
}

/* write a whole file safely: a temporary next to it, fsync, rename.  mode,
 * and the owner (uid, gid; -1 keeps the old file's, or root's) */
static int l_writefile(lua_State *L)
{
	const char *path = luaL_checkstring(L, 1);
	size_t n;
	const char *data = luaL_checklstring(L, 2, &n);
	int mode = (int)luaL_optinteger(L, 3, -1);
	int uid = (int)luaL_optinteger(L, 4, -1), gid = (int)luaL_optinteger(L, 5, -1);
	char tmp[PATH_MAX];
	struct stat old;
	int had = !stat(path, &old);
	if (mode < 0)
		mode = had ? (int)(old.st_mode & 07777) : 0644;
	if (uid < 0 && had) {
		uid = (int)old.st_uid;
		gid = (int)old.st_gid;
	}
	if (snprintf(tmp, sizeof(tmp), "%s.beats-%d", path, (int)getpid()) >= (int)sizeof(tmp))
		return luaL_error(L, "path too long");
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0)
		return push_err(L);
	size_t done = 0;
	while (done < n) {
		ssize_t w = write(fd, data + done, n - done);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0) {
			int e = errno ? errno : ENOSPC;
			close(fd);
			unlink(tmp);
			errno = e;
			return push_err(L);
		}
		done += (size_t)w;
	}
	if (fsync(fd) || close(fd)) {
		int e = errno;
		unlink(tmp);
		errno = e;
		return push_err(L);
	}
	fchmodat(AT_FDCWD, tmp, mode, 0);
	if (uid >= 0 && chown(tmp, uid, gid)) { }
	if (rename(tmp, path)) {
		int e = errno;
		unlink(tmp);
		errno = e;
		return push_err(L);
	}
	lua_pushboolean(L, 1);
	return 1;
}

static int l_readfile(lua_State *L)
{
	const char *path = luaL_checkstring(L, 1);
	lua_Integer max = luaL_optinteger(L, 2, 1 << 20);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return push_err(L);
	struct stat st;
	if (fstat(fd, &st) || S_ISDIR(st.st_mode)) {
		close(fd);
		errno = S_ISDIR(st.st_mode) ? EISDIR : errno;
		return push_err(L);
	}
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	lua_Integer total = 0;
	char buf[4096];
	ssize_t r;
	while (total < max && (r = read(fd, buf, sizeof(buf) < (size_t)(max - total) ? sizeof(buf) : (size_t)(max - total))) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return push_err(L);
		}
		luaL_addlstring(&b, buf, (size_t)r);
		total += r;
	}
	int more = total >= max && read(fd, buf, 1) > 0;
	close(fd);
	luaL_pushresult(&b);
	lua_pushboolean(L, more);
	return 2;
}

/* access(path, "r"|"w"|"x") for the effective user now */
static int l_access(lua_State *L)
{
	const char *m = luaL_optstring(L, 2, "r");
	int mode = strchr(m, 'w') ? W_OK : strchr(m, 'x') ? X_OK : R_OK;
	lua_pushboolean(L, faccessat(AT_FDCWD, luaL_checkstring(L, 1), mode, AT_EACCESS) == 0);
	return 1;
}

static int l_seteuid(lua_State *L)
{
	int uid = (int)luaL_checkinteger(L, 1), gid = (int)luaL_optinteger(L, 2, uid);
	int ok;
	if (uid == 0)
		ok = !seteuid(0) && !setegid(0);
	else {
		if (geteuid() == 0)
			setgroups(0, NULL);	/* (root's groups would still count) */
		ok = !setegid(gid) && !seteuid(uid);
	}
	lua_pushboolean(L, ok);
	return 1;
}

static int l_statvfs(lua_State *L)
{
	struct statvfs v;
	if (statvfs(luaL_checkstring(L, 1), &v))
		return push_err(L);
	lua_pushinteger(L, (lua_Integer)((unsigned long long)v.f_bavail * v.f_frsize));
	lua_pushinteger(L, (lua_Integer)((unsigned long long)v.f_blocks * v.f_frsize));
	return 2;
}

static int l_getuid(lua_State *L)
{
	lua_pushinteger(L, getuid());
	lua_pushinteger(L, geteuid());
	return 2;
}

/* ---------------- the terminal ---------------- */

static int l_isatty(lua_State *L)
{
	lua_pushboolean(L, isatty((int)luaL_optinteger(L, 1, 0)));
	return 1;
}

/* a line from fd (default stdin) with the echo off: for keys */
static int l_getpass(lua_State *L)
{
	const char *prompt = luaL_optstring(L, 1, "");
	int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
	int in = fd >= 0 ? fd : 0;
	struct termios t, old;
	int tty = !tcgetattr(in, &old);
	if (fd >= 0)
		(void)!write(fd, prompt, strlen(prompt));
	else
		fputs(prompt, stderr);
	if (tty) {
		t = old;
		t.c_lflag &= ~(ECHO | ECHONL);
		t.c_lflag |= ICANON;
		tcsetattr(in, TCSAFLUSH, &t);
	}
	char buf[1024];
	size_t n = 0;
	char c;
	ssize_t r;
	while (n < sizeof(buf) - 1 && (r = read(in, &c, 1)) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				break;
			break;
		}
		if (c == '\n' || c == '\r')
			break;
		buf[n++] = c;
	}
	buf[n] = 0;
	if (tty)
		tcsetattr(in, TCSAFLUSH, &old);
	if (fd >= 0) {
		(void)!write(fd, "\n", 1);
		close(fd);
	}
	lua_pushstring(L, buf);
	memset(buf, 0, sizeof(buf));
	return 1;
}

/* a line typed at the terminal (cooked mode: the line discipline edits it);
 * nil at the end of input; "\3" when Ctrl+C came while waiting */
static int l_readline(lua_State *L)
{
	const char *prompt = luaL_optstring(L, 1, NULL);
	int fd = (int)luaL_optinteger(L, 2, 0);
	if (prompt) {
		fputs(prompt, stdout);
		fflush(stdout);
	}
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	size_t n = 0;
	for (;;) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r < 0 && errno == EINTR) {
			if (s_sigint) {
				s_sigint = 0;
				lua_pushstring(L, "\3");
				return 1;
			}
			continue;
		}
		if (r <= 0) {
			if (!n)
				return 0;
			break;
		}
		if (c == '\n')
			break;
		luaL_addchar(&b, c);
		n++;
	}
	luaL_pushresult(&b);
	return 1;
}

static void on_sigint(int s)
{
	(void)s;
	s_sigint = 1;
}

/* trap_sigint(true): Ctrl+C sets a flag (sigint() reads and clears it) */
static int l_trap_sigint(lua_State *L)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = lua_toboolean(L, 1) ? on_sigint : SIG_DFL;
	sigaction(SIGINT, &sa, NULL);	/* no SA_RESTART: reads stop */
	return 0;
}

static int l_sigint(lua_State *L)
{
	lua_pushboolean(L, s_sigint);
	s_sigint = 0;
	return 1;
}

/* ---------------- a PNG of the screen ---------------- */

static uint32_t crc_tab[256];

static uint32_t crc32_upd(uint32_t c, const unsigned char *p, size_t n)
{
	if (!crc_tab[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t v = i;
			for (int k = 0; k < 8; k++)
				v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
			crc_tab[i] = v;
		}
	c = ~c;
	while (n--)
		c = crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
	return ~c;
}

static void be32(unsigned char *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static void png_chunk(luaL_Buffer *b, const char *type, const unsigned char *data, size_t n)
{
	unsigned char h[8];
	be32(h, (uint32_t)n);
	memcpy(h + 4, type, 4);
	luaL_addlstring(b, (const char *)h, 8);
	if (n)
		luaL_addlstring(b, (const char *)data, n);
	uint32_t c = crc32_upd(0, (const unsigned char *)type, 4);
	c = crc32_upd(c, data, n);
	be32(h, c);
	luaL_addlstring(b, (const char *)h, 4);
}

/* png565(pixels, w, h, stride): RGB565 rows -> a PNG (RGB, stored deflate: no
 * compression, so it's quick and small in code; ~230 KB for the screen) */
static int l_png565(lua_State *L)
{
	size_t n;
	const unsigned char *px = (const unsigned char *)luaL_checklstring(L, 1, &n);
	int w = (int)luaL_checkinteger(L, 2), h = (int)luaL_checkinteger(L, 3);
	int stride = (int)luaL_optinteger(L, 4, w * 2);
	if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || (size_t)stride * (h - 1) + w * 2 > n)
		return luaL_error(L, "png565: size");
	size_t row = 1 + (size_t)w * 3, raw = row * h;
	unsigned char *z = malloc(raw + raw / 65535 * 5 + 5 + 6 + 32);
	unsigned char *rb = malloc(raw);
	if (!z || !rb) {
		free(z);
		free(rb);
		return luaL_error(L, "png565: no memory");
	}
	for (int y = 0; y < h; y++) {
		unsigned char *o = rb + row * y;
		const uint16_t *s = (const uint16_t *)(px + (size_t)stride * y);
		*o++ = 0;
		for (int x = 0; x < w; x++) {
			uint16_t v = s[x];
			unsigned r = (v >> 11) & 31, g = (v >> 5) & 63, bl = v & 31;
			*o++ = (unsigned char)((r << 3) | (r >> 2));
			*o++ = (unsigned char)((g << 2) | (g >> 4));
			*o++ = (unsigned char)((bl << 3) | (bl >> 2));
		}
	}
	size_t zn = 0;
	z[zn++] = 0x78;
	z[zn++] = 0x01;
	uint32_t a = 1, bsum = 0;
	for (size_t i = 0; i < raw; i++) {
		a = (a + rb[i]) % 65521;
		bsum = (bsum + a) % 65521;
	}
	for (size_t off = 0; off < raw;) {
		size_t len = raw - off > 65535 ? 65535 : raw - off;
		z[zn++] = off + len == raw;
		z[zn++] = len & 0xFF;
		z[zn++] = len >> 8;
		z[zn++] = ~len & 0xFF;
		z[zn++] = (~len >> 8) & 0xFF;
		memcpy(z + zn, rb + off, len);
		zn += len;
		off += len;
	}
	be32(z + zn, (bsum << 16) | a);
	zn += 4;
	free(rb);
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	luaL_addlstring(&b, "\x89PNG\r\n\x1a\n", 8);
	unsigned char ih[13];
	be32(ih, w);
	be32(ih + 4, h);
	ih[8] = 8; ih[9] = 2; ih[10] = 0; ih[11] = 0; ih[12] = 0;
	png_chunk(&b, "IHDR", ih, 13);
	png_chunk(&b, "IDAT", z, zn);
	png_chunk(&b, "IEND", NULL, 0);
	free(z);
	luaL_pushresult(&b);
	return 1;
}

static int l_base64(lua_State *L)
{
	static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t n;
	const unsigned char *s = (const unsigned char *)luaL_checklstring(L, 1, &n);
	luaL_Buffer b;
	char *o = luaL_buffinitsize(L, &b, (n + 2) / 3 * 4);
	size_t k = 0;
	for (size_t i = 0; i < n; i += 3) {
		unsigned v = s[i] << 16 | (i + 1 < n ? s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
		o[k++] = t[v >> 18];
		o[k++] = t[(v >> 12) & 63];
		o[k++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
		o[k++] = i + 2 < n ? t[v & 63] : '=';
	}
	luaL_pushresultsize(&b, k);
	return 1;
}

static const luaL_Reg bsys_fns[] = {
	{ "json_decode", l_json_decode }, { "json_encode", l_json_encode },
	{ "array", l_array }, { "is_array", l_is_array },
	{ "spawn", l_spawn }, { "read", l_read }, { "write", l_write }, { "close", l_close },
	{ "poll", l_poll }, { "wait", l_wait }, { "kill", l_kill },
	{ "now", l_now }, { "time", l_time }, { "sleep", l_sleep },
	{ "stat", l_stat }, { "lstat", l_lstat }, { "realpath", l_realpath }, { "listdir", l_listdir },
	{ "mkdirs", l_mkdirs }, { "chown", l_chown }, { "chmod", l_chmod }, { "rename", l_rename },
	{ "unlink", l_unlink }, { "writefile", l_writefile }, { "readfile", l_readfile },
	{ "access", l_access }, { "seteuid", l_seteuid }, { "statvfs", l_statvfs }, { "getuid", l_getuid },
	{ "isatty", l_isatty }, { "getpass", l_getpass }, { "readline", l_readline },
	{ "trap_sigint", l_trap_sigint }, { "sigint", l_sigint },
	{ "png565", l_png565 }, { "base64", l_base64 },
	{ NULL, NULL }
};

static int luaopen_bsys(lua_State *L)
{
	luaL_newlib(L, bsys_fns);
	lua_pushlightuserdata(L, NULL);
	lua_pushvalue(L, -1);
	s_null_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_setfield(L, -2, "null");
	lua_newtable(L);
	lua_pushstring(L, "array");
	lua_setfield(L, -2, "__name");
	lua_pushvalue(L, -1);
	s_array_ref = luaL_ref(L, LUA_REGISTRYINDEX);
	lua_setfield(L, -2, "array_mt");
	return 1;
}

static int traceback(lua_State *L)
{
	const char *m = lua_tostring(L, 1);
	luaL_traceback(L, L, m ? m : "(error)", 1);
	return 1;
}

int beats_main(int argc, char **argv)
{
	const char *lib = getenv("BEATS_LIB");
	char path[PATH_MAX];
	if (!lib || !*lib)
		lib = BEATS_LIB;
	signal(SIGPIPE, SIG_IGN);
	lua_State *L = luaL_newstate();
	if (!L)
		return 1;
	luaL_openlibs(L);
	luaL_requiref(L, "bsys", luaopen_bsys, 0);
	lua_pop(L, 1);
	lua_getglobal(L, "package");
	snprintf(path, sizeof(path), "%s/?.lua", lib);
	lua_pushstring(L, path);
	lua_setfield(L, -2, "path");
	lua_pushstring(L, "");
	lua_setfield(L, -2, "cpath");
	lua_pop(L, 1);
	lua_createtable(L, argc, 0);
	for (int i = 1; i < argc; i++) {
		lua_pushstring(L, argv[i]);
		lua_rawseti(L, -2, i);
	}
	lua_setglobal(L, "arg");
	lua_pushstring(L, lib);
	lua_setglobal(L, "BEATS_LIB");
	lua_pushcfunction(L, traceback);
	snprintf(path, sizeof(path), "%s/main.lua", lib);
	int r = luaL_loadfile(L, path);
	if (r == LUA_OK)
		r = lua_pcall(L, 0, 1, -2);
	int code = 0;
	if (r != LUA_OK) {
		fprintf(stderr, "beats: %s\n", lua_tostring(L, -1));
		code = 1;
	} else if (lua_isinteger(L, -1))
		code = (int)lua_tointeger(L, -1);
	lua_close(L);
	return code;
}
