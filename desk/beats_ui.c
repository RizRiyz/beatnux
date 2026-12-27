/* Beats: the AI agent's app in Mainframe (beat-beats).  The agent is the
 * engine "beats serve" (beats/, Lua), a child of this app, speaking lines on
 * a pipe (beats/serve.lua has the protocol); this is only the screen: the
 * transcript, the line being typed, the status, the questions it asks, and
 * its settings (service, address, key, model, thinking, a test), which go
 * through the beats command like any other program.
 *
 * Questions (run as root, change a file, ...) take a real key press: keys
 * the tests inject (beat_app.synth) never answer one. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <linux/input-event-codes.h>
#include "app.h"
#include "beats_logo.h"
#include "kit.h"
#include "ui.h"

#define MAX_ENTRIES	80
#define INPUT_MAX	2000
#define INPUT_H		38
#define HINT_H		18

static struct beat_app app;
static lv_obj_t *pg_chat, *pg_set;
static lv_obj_t *log_box, *input_lbl, *hint_lbl, *input_box;
static lv_obj_t *entries[MAX_ENTRIES];
static int nentries;
static lv_obj_t *last_entry;
static char last_kind[8];

static char input[INPUT_MAX + 1];
static int input_n;

static pid_t eng_pid;
static int eng_in = -1, eng_out = -1;
static char *rbuf;
static size_t rlen, rcap;

static int busy, follow = 1;
static char status_txt[96];
static int asking, ask_always;	/* a question is waiting */
static char title_txt[80];
static int on_settings;

/* ---- text: what the font has ---- */

/* the model's punctuation in ASCII, no markdown bold; other non-ASCII as '?'
 * (the font is ASCII and LVGL's symbols) */
static char *plain(const char *s)
{
	static const struct { const char *u, *a; } map[] = {
		{ "‘", "'" }, { "’", "'" }, { "“", "\"" }, { "”", "\"" },
		{ "–", "-" }, { "—", " - " }, { "…", "..." }, { "•", "-" },
		{ " ", " " }, { "→", "->" }, { "←", "<-" }, { "×", "x" },
		{ "≥", ">=" }, { "≤", "<=" }, { "≠", "!=" }, { "°", " deg" },
		{ "✓", "v" }, { "✔", "v" }, { "✕", "x" }, { "✗", "x" },
	};
	size_t n = strlen(s);
	char *o = malloc(n * 3 + 1), *p = o;
	if (!o)
		return NULL;
	while (*s) {
		unsigned char c = (unsigned char)*s;
		if (c == '*' && s[1] == '*') {
			s += 2;
			continue;
		}
		if (c == '\t') {
			*p++ = ' ';
			*p++ = ' ';
			s++;
			continue;
		}
		if (c < 0x80) {
			if (c >= 0x20 || c == '\n')
				*p++ = (char)c;
			s++;
			continue;
		}
		int done = 0;
		for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]) && !done; i++) {
			size_t l = strlen(map[i].u);
			if (!strncmp(s, map[i].u, l)) {
				strcpy(p, map[i].a);
				p += strlen(map[i].a);
				s += l;
				done = 1;
			}
		}
		if (done)
			continue;
		/* LVGL's symbols (U+F000..) stay; anything else is one '?' */
		int len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
		int k;
		for (k = 1; k < len && s[k]; k++) { }
		if (len == 3 && c == 0xEF && (unsigned char)s[1] >= 0x80 && (unsigned char)s[1] <= 0xA3) {
			memcpy(p, s, 3);
			p += 3;
		} else
			*p++ = '?';
		s += k;
	}
	*p = 0;
	return o;
}

/* ---- the transcript ---- */

static void scroll_end(void)
{
	if (follow)
		lv_obj_scroll_to_y(log_box, LV_COORD_MAX, LV_ANIM_OFF);
}

static lv_color_t kind_color(const char *k)
{
	if (!strcmp(k, "user"))
		return UI_ACCENT;
	if (!strcmp(k, "ai"))
		return UI_TEXT;
	if (!strcmp(k, "err"))
		return lv_color_hex(0xE5534B);
	if (!strcmp(k, "ask"))
		return lv_color_hex(0xE0A030);
	return UI_DIM;
}

static void add_entry(const char *kind, const char *text)
{
	if (nentries == MAX_ENTRIES) {
		lv_obj_delete(entries[0]);
		memmove(entries, entries + 1, sizeof(entries[0]) * (MAX_ENTRIES - 1));
		nentries--;
	}
	lv_obj_t *l = lv_label_create(log_box);
	lv_obj_set_width(l, BEAT_W - 18);
	lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
	int small = strcmp(kind, "user") && strcmp(kind, "ai") && strcmp(kind, "ask");
	lv_obj_set_style_text_font(l, small ? &lv_font_montserrat_12 : &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(l, kind_color(kind), 0);
	char *t = plain(text);
	const char *pre = !strcmp(kind, "user") ? "> " : !strcmp(kind, "tool") ? "  " LV_SYMBOL_RIGHT " " :
			  !strcmp(kind, "err") ? "  " LV_SYMBOL_WARNING " " : !strcmp(kind, "ask") ? LV_SYMBOL_BELL " " : "";
	char *full = malloc(strlen(pre) + (t ? strlen(t) : 0) + 1);
	if (full) {
		strcpy(full, pre);
		strcat(full, t ? t : "");
		lv_label_set_text(l, full);
		free(full);
	}
	free(t);
	if (!strcmp(kind, "user")) {
		lv_obj_set_style_pad_top(l, 6, 0);
	}
	entries[nentries++] = l;
	last_entry = l;
	snprintf(last_kind, sizeof(last_kind), "%s", kind);
	scroll_end();
}

static void append_last(const char *text)
{
	if (!last_entry || strcmp(last_kind, "ai")) {
		add_entry("ai", text);
		return;
	}
	char *t = plain(text);
	if (t) {
		lv_label_ins_text(last_entry, LV_LABEL_POS_LAST, t);
		free(t);
	}
	scroll_end();
}

static void clear_log(void)
{
	for (int i = 0; i < nentries; i++)
		lv_obj_delete(entries[i]);
	nentries = 0;
	last_entry = NULL;
	follow = 1;
}

/* ---- the line typed, the bottom line ---- */

static void show_input(void)
{
	char buf[200];
	const char *s = input;
	if (input_n > 120)
		s = input + input_n - 120;
	snprintf(buf, sizeof(buf), "%s%s_", s != input ? "..." : "", s);
	char *t = plain(buf);
	lv_label_set_text(input_lbl, t ? t : buf);
	free(t);
}

static void show_hint(void)
{
	char buf[160];
	lv_color_t c = UI_DIM;
	if (asking) {
		snprintf(buf, sizeof(buf), ask_always ? "Enter  allow     A  always in this chat     Esc  no" :
			 "Enter  allow     Esc  no");
		c = lv_color_hex(0xE0A030);
	} else if (busy)
		snprintf(buf, sizeof(buf), "%s     Esc  stop", status_txt[0] ? status_txt : "working");
	else if (status_txt[0])
		snprintf(buf, sizeof(buf), "%s", status_txt);
	else
		snprintf(buf, sizeof(buf), "Enter  send   Tab  settings   ^N  new   ^M  model");
	lv_label_set_text(hint_lbl, buf);
	lv_obj_set_style_text_color(hint_lbl, c, 0);
}

/* ---- the engine ---- */

static void eng_send(const char *verb, const char *text)
{
	if (eng_in < 0)
		return;
	size_t n = strlen(verb) + (text ? strlen(text) * 2 : 0) + 3;
	char *b = malloc(n), *p = b;
	if (!b)
		return;
	p += sprintf(p, "%s", verb);
	if (text) {
		*p++ = ' ';
		for (const char *s = text; *s; s++) {
			if (*s == '\n') { *p++ = '\\'; *p++ = 'n'; }
			else if (*s == '\\') { *p++ = '\\'; *p++ = '\\'; }
			else *p++ = *s;
		}
	}
	*p++ = '\n';
	size_t len = p - b, done = 0;
	while (done < len) {
		ssize_t w = write(eng_in, b + done, len - done);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			break;
		done += w;
	}
	free(b);
}

static void unescape(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (*s == '\\' && s[1]) {
			s++;
			*o++ = *s == 'n' ? '\n' : *s;
		} else
			*o++ = *s;
	}
	*o = 0;
}

static void eng_line(char *l)
{
	char what = l[0];
	char *text = l[1] == ' ' ? l + 2 : l + 1;
	unescape(text);
	switch (what) {
	case 'E': {
		char *sp = strchr(text, ' ');
		if (sp)
			*sp = 0;
		add_entry(text, sp ? sp + 1 : "");
		break;
	}
	case 'A':
		append_last(text);
		break;
	case 'S':
		snprintf(status_txt, sizeof(status_txt), "%s", text);
		show_hint();
		break;
	case 'Q':
		ask_always = text[0] == '1';
		add_entry("ask", text[0] && text[1] ? text + 2 : text);
		asking = 1;
		show_hint();
		break;
	case 'B':
		busy = text[0] == '1';
		if (!busy)
			asking = 0;
		show_hint();
		break;
	case 'M':
		/* "service / model": the model in the title */
		snprintf(title_txt, sizeof(title_txt), "Beats  %s", strstr(text, " / ") ? strstr(text, " / ") + 3 : text);
		if (!on_settings)
			beat_app_title(&app, title_txt);
		break;
	case 'C':
		clear_log();
		break;
	}
}

static void eng_stop(void);

static void on_engine(int fd, void *ud)
{
	(void)ud;
	if (rcap - rlen < 4096) {
		size_t cap = rcap ? rcap * 2 : 8192;
		char *n = realloc(rbuf, cap);
		if (!n)
			return;
		rbuf = n;
		rcap = cap;
	}
	ssize_t r = read(fd, rbuf + rlen, rcap - rlen - 1);
	if (r < 0 && (errno == EINTR || errno == EAGAIN))
		return;
	if (r <= 0) {
		eng_stop();
		add_entry("err", "Beats' engine stopped. Esc and open Beats again (or see /tmp/beats.log).");
		busy = asking = 0;
		show_hint();
		return;
	}
	rlen += r;
	rbuf[rlen] = 0;
	char *line = rbuf, *nl;
	while ((nl = memchr(line, '\n', rbuf + rlen - line))) {
		*nl = 0;
		if (*line)
			eng_line(line);
		line = nl + 1;
	}
	rlen -= line - rbuf;
	memmove(rbuf, line, rlen);
}

static void eng_stop(void)
{
	if (eng_out >= 0) {
		beat_app_unwatch(eng_out);
		close(eng_out);
		eng_out = -1;
	}
	if (eng_in >= 0) {
		close(eng_in);
		eng_in = -1;
	}
	if (eng_pid > 0) {
		kill(eng_pid, SIGTERM);
		waitpid(eng_pid, NULL, 0);
		eng_pid = 0;
	}
}

static int eng_start(void)
{
	int in[2], out[2];
	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC))
		return -1;
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int log = open("/tmp/beats.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		dup2(in[0], 0);
		dup2(out[1], 1);
		dup2(log >= 0 ? log : out[1], 2);
		signal(SIGPIPE, SIG_IGN);
		execl("/proc/self/exe", "beats", "serve", (char *)NULL);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	eng_pid = pid;
	eng_in = in[1];
	eng_out = out[0];
	beat_app_watch(eng_out, on_engine, NULL);
	return 0;
}

/* ---- settings: through the beats command ---- */

enum { S_SERVICE, S_URL, S_KEY, S_MODEL, S_THINK, S_TEST, S_N };
static struct kit_list *set_list;
static lv_obj_t *set_hint;
static char cf_service[48], cf_services[160], cf_url[200], cf_model[80], cf_models[400], cf_key[24], cf_think[8];
static int set_busy;

static void set_foot(const char *msg)
{
	lv_label_set_text(set_hint, msg ? msg : "A D  change     Enter  edit     Esc  back");
	lv_obj_set_style_text_color(set_hint, msg ? UI_TEXT : UI_DIM, 0);
}

static void set_row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	(void)ud;
	switch (i) {
	case S_SERVICE:
		*icon = LV_SYMBOL_HOME; snprintf(t, tn, "Service");
		snprintf(d, dn, LV_SYMBOL_LEFT "  %s  " LV_SYMBOL_RIGHT, cf_service); break;
	case S_URL:
		*icon = LV_SYMBOL_GPS; snprintf(t, tn, "Address");
		snprintf(d, dn, "%.30s%s", cf_url, strlen(cf_url) > 30 ? "..." : ""); break;
	case S_KEY:
		*icon = LV_SYMBOL_EYE_CLOSE; snprintf(t, tn, "API key"); snprintf(d, dn, "%s", cf_key); break;
	case S_MODEL:
		*icon = LV_SYMBOL_SHUFFLE; snprintf(t, tn, "Model");
		snprintf(d, dn, LV_SYMBOL_LEFT "  %.24s  " LV_SYMBOL_RIGHT, cf_model); break;
	case S_THINK:
		*icon = LV_SYMBOL_LOOP; snprintf(t, tn, "Think first");
		snprintf(d, dn, LV_SYMBOL_LEFT "  %s  " LV_SYMBOL_RIGHT, cf_think); break;
	case S_TEST:
		*icon = LV_SYMBOL_OK; snprintf(t, tn, "Test the settings"); snprintf(d, dn, "Enter"); break;
	}
}

static void cf_get(const char *out, const char *key, char *dst, size_t n)
{
	size_t kl = strlen(key);
	for (const char *l = out; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
		if (!strncmp(l, key, kl) && l[kl] == '=') {
			const char *v = l + kl + 1, *e = strchr(v, '\n');
			size_t len = e ? (size_t)(e - v) : strlen(v);
			if (len >= n)
				len = n - 1;
			memcpy(dst, v, len);
			dst[len] = 0;
			return;
		}
}

static void cf_done(int st, char *out, void *ud)
{
	(void)ud;
	if (st == 0 && out) {
		cf_get(out, "service", cf_service, sizeof(cf_service));
		cf_get(out, "services", cf_services, sizeof(cf_services));
		cf_get(out, "url", cf_url, sizeof(cf_url));
		cf_get(out, "model", cf_model, sizeof(cf_model));
		cf_get(out, "models", cf_models, sizeof(cf_models));
		cf_get(out, "key", cf_key, sizeof(cf_key));
		cf_get(out, "think", cf_think, sizeof(cf_think));
	}
	kit_list_refresh(set_list);
	eng_send("reload", NULL);
}

static void cf_load(void)
{
	static const char *const argv[] = { "beats", "config", "--lines", NULL };
	kit_run(argv, NULL, cf_done, NULL);
}

/* a change through the command: then the settings again, and its error (if
 * any) on the bottom line */
static void changed(int st, char *out, void *ud)
{
	(void)ud;
	set_busy = 0;
	if (st != 0 && out && *out) {
		char *nl = strchr(out, '\n');
		if (nl)
			*nl = 0;
		set_foot(strncmp(out, "beats: ", 7) ? out : out + 7);
	} else
		set_foot(NULL);
	cf_load();
}

static void run_beats(const char *a1, const char *a2, const char *input)
{
	const char *argv[] = { "beats", a1, a2, NULL };
	set_busy = 1;
	if (kit_run(argv, input, changed, NULL))
		set_busy = 0;
}

static void got_url(const char *t, void *ud)
{
	(void)ud;
	if (t && *t)
		run_beats("url", t, NULL);
}

static void got_key(const char *t, void *ud)
{
	(void)ud;
	if (!t)
		return;
	char *line = malloc(strlen(t) + 2);
	if (!line)
		return;
	sprintf(line, "%s\n", t);
	run_beats("key", NULL, line);
	memset(line, 0, strlen(line));
	free(line);
}

static void got_model(const char *t, void *ud)
{
	(void)ud;
	if (t && *t)
		run_beats("model", t, NULL);
}

static void tested(int st, char *out, void *ud)
{
	(void)ud;
	set_busy = 0;
	char *nl = out ? strchr(out, '\n') : NULL;
	if (nl)
		*nl = 0;
	char buf[200];
	snprintf(buf, sizeof(buf), "%s", out && *out ? out : st ? "failed" : "ok");
	char *t = plain(buf);
	set_foot(t ? t : buf);
	free(t);
}

/* the next service in the list (A/D), by name */
static void step_service(int dir)
{
	char names[8][48];
	int n = 0, cur = -1;
	char tmp[sizeof(cf_services)];
	snprintf(tmp, sizeof(tmp), "%s", cf_services);
	for (char *s = strtok(tmp, ","); s && n < 8; s = strtok(NULL, ",")) {
		snprintf(names[n], sizeof(names[n]), "%s", s);
		if (!strcmp(names[n], cf_service))
			cur = n;
		n++;
	}
	if (!n)
		return;
	if (cur < 0) {		/* an address of its own: A/D go to a preset */
		cur = dir > 0 ? -1 : n;
	}
	int next = cur + dir;
	if (next < 0 || next >= n) {
		set_foot("Another service: Enter on Address (any .../v1/messages or .../chat/completions)");
		return;
	}
	run_beats("service", names[next], NULL);
}

static void set_adjust(int dir)
{
	switch (kit_list_sel(set_list)) {
	case S_SERVICE: step_service(dir); break;
	case S_MODEL: run_beats("models", dir > 0 ? "next" : "prev", NULL); break;
	case S_THINK: run_beats("think", strcmp(cf_think, "on") ? "on" : "off", NULL); break;
	}
}

static void set_enter(void)
{
	static const char *const check[] = { "beats", "check", NULL };
	switch (kit_list_sel(set_list)) {
	case S_URL: kit_input("Address (https://...)", cf_url, 0, got_url, NULL); break;
	case S_KEY: kit_input("API key (for this service only)", "", 1, got_key, NULL); break;
	case S_MODEL: kit_input("Model name", "", 0, got_model, NULL); break;
	case S_SERVICE: case S_THINK: set_adjust(1); break;
	case S_TEST:
		set_busy = 1;
		set_foot("Testing: one tiny request...");
		if (kit_run(check, NULL, tested, NULL))
			set_busy = 0;
		break;
	}
}

static void show_settings(int on)
{
	on_settings = on;
	if (on) {
		set_foot(NULL);
		cf_load();
		kit_show(pg_set);
		beat_app_title(&app, "Beats settings");
	} else {
		kit_show(pg_chat);
		beat_app_title(&app, title_txt[0] ? title_txt : "Beats");
	}
}

/* ---- keys ---- */

static void send_input(void)
{
	if (busy)
		return;
	input[input_n] = 0;
	eng_send("ask", input);
	input_n = 0;
	input[0] = 0;
	show_input();
	follow = 1;
	status_txt[0] = 0;
}

static void scroll_by(int dy)
{
	lv_obj_scroll_by_bounded(log_box, 0, dy, LV_ANIM_OFF);
	follow = lv_obj_get_scroll_bottom(log_box) <= 2;
}

static void answer(int d)
{
	char b[4] = { 'D', ' ', (char)('0' + d), 0 };
	eng_send(b, NULL);
	asking = 0;
	add_entry("info", d == 0 ? "refused" : d == 2 ? "allowed for this chat" : "allowed once");
	show_hint();
}

static void on_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	if (kit_key(code, value, mods) || !value)
		return;
	if (on_settings) {
		if (set_busy)
			return;
		if (kit_list_key(set_list, code))
			return;
		if (code == KEY_A || code == KEY_D || code == KEY_LEFT || code == KEY_RIGHT)
			set_adjust(code == KEY_A || code == KEY_LEFT ? -1 : 1);
		else if (code == KEY_ENTER || code == KEY_SPACE)
			set_enter();
		else if (code == KEY_ESC || code == KEY_TAB || code == KEY_BACKSPACE)
			show_settings(0);
		return;
	}
	if (asking) {
		if (a->synth)		/* only a real key answers */
			return;
		if (code == KEY_ENTER)
			answer(1);
		else if (code == KEY_A && ask_always)
			answer(2);
		else if (code == KEY_ESC || code == KEY_N)
			answer(0);
		return;
	}
	int ctrl = mods & BMOD_CTRL;
	if (code == KEY_PAGEUP || code == KEY_UP || (ctrl && code == KEY_W)) {
		scroll_by(code == KEY_UP ? 40 : 150);
		return;
	}
	if (code == KEY_PAGEDOWN || code == KEY_DOWN || (ctrl && code == KEY_S)) {
		scroll_by(code == KEY_DOWN ? -40 : -150);
		return;
	}
	if (ctrl && code == KEY_C) {
		if (busy)
			eng_send("stop", NULL);
		return;
	}
	if (ctrl && code == KEY_N) {
		if (!busy)
			eng_send("new", NULL);
		return;
	}
	if (ctrl && code == KEY_M) {
		if (!busy) {
			static const char *const argv[] = { "beats", "models", "next", NULL };
			kit_run(argv, NULL, cf_done, NULL);
		}
		return;
	}
	if (code == KEY_TAB) {
		if (!busy)
			show_settings(1);
		return;
	}
	if (code == KEY_ESC) {
		if (busy) {
			eng_send("stop", NULL);
			return;
		}
		eng_stop();
		beat_app_bye(&app);
		exit(0);
	}
	if (code == KEY_ENTER) {
		send_input();
		return;
	}
	if (code == KEY_BACKSPACE) {
		if (input_n > 0) {
			input_n--;
			/* (a whole UTF-8 character) */
			while (input_n > 0 && ((unsigned char)input[input_n] & 0xC0) == 0x80)
				input_n--;
			input[input_n] = 0;
			show_input();
		}
		return;
	}
	if (ctrl)
		return;
	int ch = beat_key_char(code, mods);
	if (ch && input_n < INPUT_MAX) {
		input[input_n++] = (char)ch;
		input[input_n] = 0;
		show_input();
	}
}

static void on_close(struct beat_app *a)
{
	(void)a;
	eng_stop();
	exit(0);
}

static void on_theme(struct beat_app *a)
{
	(void)a;
	ui_retheme(lv_screen_active());
}

int beats_ui_main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	signal(SIGPIPE, SIG_IGN);
	if (beat_app_open(&app, "Beats"))
		return 1;
	beat_app_lvgl(&app);
	app.on_key = on_key;
	app.on_close = on_close;
	app.on_theme = on_theme;
	kit_init(&app);

	pg_chat = kit_page();
	log_box = lv_obj_create(pg_chat);
	lv_obj_remove_style_all(log_box);
	lv_obj_set_size(log_box, BEAT_W, BEAT_H - INPUT_H - HINT_H);
	lv_obj_set_pos(log_box, 0, 0);
	lv_obj_set_style_pad_all(log_box, 6, 0);
	lv_obj_set_style_pad_row(log_box, 3, 0);
	lv_obj_set_flex_flow(log_box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scrollbar_mode(log_box, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_scroll_dir(log_box, LV_DIR_VER);
	/* the logo heads every chat (it is not an entry: it stays) */
	lv_obj_t *head = lv_obj_create(log_box);
	lv_obj_remove_style_all(head);
	lv_obj_set_size(head, LV_PCT(100), beats_logo_64.header.h + 8);
	lv_obj_set_scrollable(head, false);
	lv_obj_align(ui_mask(head, &beats_logo_64), LV_ALIGN_CENTER, 0, 0);

	input_box = lv_obj_create(pg_chat);
	lv_obj_remove_style_all(input_box);
	lv_obj_set_size(input_box, BEAT_W - 8, INPUT_H - 4);
	lv_obj_set_pos(input_box, 4, BEAT_H - INPUT_H - HINT_H + 2);
	lv_obj_set_style_bg_color(input_box, UI_TILE, 0);
	lv_obj_set_style_bg_opa(input_box, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(input_box, 6, 0);
	lv_obj_set_style_border_color(input_box, UI_LINE, 0);
	lv_obj_set_style_border_width(input_box, 1, 0);
	lv_obj_set_scrollable(input_box, false);
	input_lbl = lv_label_create(input_box);
	lv_obj_set_width(input_lbl, BEAT_W - 20);
	lv_label_set_long_mode(input_lbl, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_set_style_text_font(input_lbl, &lv_font_montserrat_12, 0);
	lv_obj_set_pos(input_lbl, 6, 3);

	hint_lbl = lv_label_create(pg_chat);
	lv_obj_set_width(hint_lbl, BEAT_W - 12);
	lv_label_set_long_mode(hint_lbl, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_set_style_text_font(hint_lbl, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_align(hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_pos(hint_lbl, 6, BEAT_H - HINT_H + 2);

	pg_set = kit_page();
	set_list = kit_list_create(pg_set, 6, BEAT_H - 6 - 24, set_row, NULL);
	kit_list_set_count(set_list, S_N);
	set_hint = kit_hint(pg_set, "");
	lv_obj_set_width(set_hint, BEAT_W - 12);
	lv_label_set_long_mode(set_hint, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_set_style_text_align(set_hint, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_align(set_hint, LV_ALIGN_BOTTOM_MID, 0, -5);

	snprintf(cf_service, sizeof(cf_service), "...");
	kit_show(pg_chat);
	show_input();
	show_hint();
	if (eng_start())
		add_entry("err", "Can't start Beats' engine.");
	return beat_app_lvgl_run(&app);
}
