/* Files: Mainframe's built-in file manager.  Browse, view text, copy, cut,
 * paste, rename, delete, new folder.  It runs as root like Terminal: changes
 * outside your own places (home, the SD card, /tmp, /media) ask twice. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <linux/input-event-codes.h>
#include "kit.h"
#include "ui.h"

#define VIEW_MAX	(512 * 1024)
#define VIEW_COLS	46
#define VIEW_LINE_H	15

static struct beat_app app;

struct entry {
	char *name;
	unsigned char dir, link;
	unsigned long long size;
	time_t mtime;
};

static const struct { const char *name, *path; } places[] = {
	{ "Home", "/root" },
	{ "SD card", "/data" },
	{ "Temporary", "/tmp" },
	{ "Everything (/)", "/" },
};
#define NPLACES (int)(sizeof(places) / sizeof(places[0]))

static char cwd[1024];			/* "": the places */
static struct entry *ents;
static int nents, show_hidden;
static char clip[1024];
static int clip_cut;

static lv_obj_t *pg_list, *pg_view, *path_lbl;
static struct kit_list *list;

/* ---- paths ---- */

static void join(char *out, size_t n, const char *dir, const char *name)
{
	snprintf(out, n, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", name);
}

static const char *base(const char *p)
{
	const char *s = strrchr(p, '/');

	return s && s[1] ? s + 1 : p;
}

/* your own places: everywhere else is the system */
static int is_mine(const char *p)
{
	static const char *const mine[] = { "/root/", "/data/", "/tmp/", "/media/" };

	for (unsigned i = 0; i < sizeof(mine) / sizeof(mine[0]); i++)
		if (!strncmp(p, mine[i], strlen(mine[i])))
			return 1;
	return 0;
}

/* ---- the listing ---- */

static int cmp(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	if (x->dir != y->dir)
		return y->dir - x->dir;		/* folders first */
	return strcasecmp(x->name, y->name);
}

static void free_ents(void)
{
	for (int i = 0; i < nents; i++)
		free(ents[i].name);
	free(ents);
	ents = NULL;
	nents = 0;
}

static void load(const char *select)
{
	DIR *d;
	struct dirent *e;
	int cap = 0, sel = 0;

	free_ents();
	if (cwd[0] && (d = opendir(cwd))) {
		while ((e = readdir(d))) {
			char p[1280];
			struct stat st, lst;
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
				continue;
			if (e->d_name[0] == '.' && !show_hidden)
				continue;
			if (nents == cap) {
				cap = cap ? cap * 2 : 64;
				ents = realloc(ents, cap * sizeof(*ents));
			}
			join(p, sizeof(p), cwd, e->d_name);
			memset(&st, 0, sizeof(st));
			lstat(p, &lst);
			if (stat(p, &st))
				st = lst;
			ents[nents].name = strdup(e->d_name);
			ents[nents].dir = S_ISDIR(st.st_mode);
			ents[nents].link = S_ISLNK(lst.st_mode);
			ents[nents].size = st.st_size;
			ents[nents].mtime = st.st_mtime;
			nents++;
		}
		closedir(d);
		qsort(ents, nents, sizeof(*ents), cmp);
	}
	for (int i = 0; select && i < nents; i++)
		if (!strcmp(ents[i].name, select))
			sel = i;
	lv_label_set_text(path_lbl, cwd[0] ? cwd : "Places");
	beat_app_title(&app, cwd[0] ? (strcmp(cwd, "/") ? base(cwd) : "/") : "Files");
	kit_list_set_empty(list, cwd[0] ? "Empty folder" : "");
	/* the count first: the list must never ask for a row of the old listing */
	kit_list_set_count(list, cwd[0] ? nents : NPLACES);
	kit_list_set_sel(list, sel);
}

static void row(void *ud, int i, const char **icon, char *t, size_t tn, char *d, size_t dn)
{
	(void)ud;
	if (!cwd[0]) {
		*icon = i == 1 ? LV_SYMBOL_SD_CARD : i == 0 ? LV_SYMBOL_HOME : LV_SYMBOL_DIRECTORY;
		snprintf(t, tn, "%s", places[i].name);
		snprintf(d, dn, "%s", places[i].path);
		return;
	}
	*icon = ents[i].dir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE;
	snprintf(t, tn, "%s%s", ents[i].name, ents[i].link ? "  ->" : "");
	if (!ents[i].dir)
		kit_size(d, dn, ents[i].size);
}

static void go(const char *dir, const char *select)
{
	snprintf(cwd, sizeof(cwd), "%s", dir);
	load(select);
}

static void up(void)
{
	char sel[256];

	if (!cwd[0])
		return;
	for (int i = 0; i < NPLACES; i++)
		if (!strcmp(cwd, places[i].path)) {	/* a place: back to the places */
			cwd[0] = 0;
			load(NULL);
			kit_list_set_sel(list, i);
			return;
		}
	snprintf(sel, sizeof(sel), "%s", base(cwd));
	char *s = strrchr(cwd, '/');
	if (s == cwd)
		cwd[1] = 0;
	else if (s)
		*s = 0;
	load(sel);
}

/* ---- file work ---- */

static int copy_file(const char *src, const char *dst, mode_t mode)
{
	char buf[16384];
	ssize_t n;
	int in = open(src, O_RDONLY | O_CLOEXEC), out, rc = 0;

	if (in < 0)
		return -1;
	out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 07777);
	if (out < 0) {
		close(in);
		return -1;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n) {
			rc = -1;
			break;
		}
	if (n < 0)
		rc = -1;
	close(in);
	if (close(out))
		rc = -1;
	return rc;
}

static int copy_tree(const char *src, const char *dst)
{
	struct stat st;

	if (lstat(src, &st))
		return -1;
	if (S_ISLNK(st.st_mode)) {
		char t[1024];
		ssize_t n = readlink(src, t, sizeof(t) - 1);
		if (n < 0)
			return -1;
		t[n] = 0;
		return symlink(t, dst);
	}
	if (!S_ISDIR(st.st_mode))
		return S_ISREG(st.st_mode) ? copy_file(src, dst, st.st_mode) : -1;
	if (mkdir(dst, st.st_mode & 07777))
		return -1;
	DIR *d = opendir(src);
	struct dirent *e;
	int rc = 0;
	while (d && (e = readdir(d))) {
		char s[1280], t[1280];
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		join(s, sizeof(s), src, e->d_name);
		join(t, sizeof(t), dst, e->d_name);
		if (copy_tree(s, t))
			rc = -1;
	}
	if (d)
		closedir(d);
	return d ? rc : -1;
}

static int delete_tree(const char *p)
{
	struct stat st;

	if (lstat(p, &st))
		return -1;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(p);
		struct dirent *e;
		while (d && (e = readdir(d))) {
			char s[1280];
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
				continue;
			join(s, sizeof(s), p, e->d_name);
			delete_tree(s);
		}
		if (d)
			closedir(d);
		return rmdir(p);
	}
	return unlink(p);
}

/* a name in dir that is not taken: "a.txt", "a (copy).txt", "a (copy 2).txt" */
static void free_name(char *out, size_t n, const char *dir, const char *name)
{
	struct stat st;
	const char *dot = strrchr(name, '.');
	int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name);

	join(out, n, dir, name);
	for (int k = 1; !lstat(out, &st) && k < 100; k++) {
		char nm[300];
		if (k == 1)
			snprintf(nm, sizeof(nm), "%.*s (copy)%s", stem, name, name + stem);
		else
			snprintf(nm, sizeof(nm), "%.*s (copy %d)%s", stem, name, k, name + stem);
		join(out, n, dir, nm);
	}
}

static void fail(const char *what)
{
	char m[160];

	snprintf(m, sizeof(m), "%s: %s", what, strerror(errno));
	kit_message(m);
}

static void paste(void)
{
	char dst[1280];
	size_t cl = strlen(clip);

	if (!clip[0] || !cwd[0])
		return;
	if (!strncmp(cwd, clip, cl) && (cwd[cl] == '/' || !cwd[cl])) {
		kit_message("A folder cannot go inside itself.");
		return;
	}
	free_name(dst, sizeof(dst), cwd, base(clip));
	kit_busy(clip_cut ? "Moving..." : "Copying...");
	int rc;
	if (clip_cut) {
		rc = rename(clip, dst);
		if (rc && errno == EXDEV) {	/* another disk: copy, then delete */
			rc = copy_tree(clip, dst);
			if (!rc)
				rc = delete_tree(clip);
		}
	} else
		rc = copy_tree(clip, dst);
	kit_busy_end();
	if (rc)
		fail(clip_cut ? "Could not move it" : "Could not copy all of it");
	if (clip_cut && !rc)
		clip[0] = 0;
	load(base(dst));
}

static void delete_go(int yes, void *ud)
{
	char p[1280];
	int i = (int)(intptr_t)ud;

	if (yes != 1)
		return;
	join(p, sizeof(p), cwd, ents[i].name);
	kit_busy("Deleting...");
	int rc = delete_tree(p);
	kit_busy_end();
	if (rc)
		fail("Could not delete all of it");
	load(i + 1 < nents ? ents[i + 1].name : i > 0 ? ents[i - 1].name : NULL);
}

static int name_ok(const char *t)
{
	return t && t[0] && !strchr(t, '/') && strcmp(t, ".") && strcmp(t, "..");
}

static void rename_go(const char *text, void *ud)
{
	char from[1280], to[1280];
	int i = (int)(intptr_t)ud;

	if (!text)
		return;
	if (!name_ok(text)) {
		kit_message("A name cannot be empty or have a / in it.");
		return;
	}
	join(from, sizeof(from), cwd, ents[i].name);
	join(to, sizeof(to), cwd, text);
	if (!access(to, F_OK)) {
		kit_message("Something with that name is already here.");
		return;
	}
	if (rename(from, to))
		fail("Could not rename it");
	load(text);
}

static void mkdir_go(const char *text, void *ud)
{
	char p[1280];

	(void)ud;
	if (!text)
		return;
	if (!name_ok(text)) {
		kit_message("A name cannot be empty or have a / in it.");
		return;
	}
	join(p, sizeof(p), cwd, text);
	if (mkdir(p, 0755))
		fail("Could not make the folder");
	load(text);
}

/* ---- the text viewer ---- */

static lv_obj_t *view_lines[16];
static int view_rows;
static char *view_buf;
static char **view_line;	/* display lines (long ones wrapped) */
static int view_n, view_top;

static void view_paint(void)
{
	for (int r = 0; r < view_rows; r++) {
		int i = view_top + r;
		if (i < view_n) {
			char *s = view_line[i], *e = i + 1 < view_n ? view_line[i + 1] : NULL;
			int len = e ? (int)(e - s) : (int)strlen(s);
			char tmp[VIEW_COLS + 1];
			int k = 0;
			for (int c = 0; c < len && k < VIEW_COLS; c++)
				if (s[c] != '\n' && s[c] != '\r')
					tmp[k++] = s[c] == '\t' ? ' ' : s[c];
			tmp[k] = 0;
			lv_label_set_text(view_lines[r], tmp);
		} else
			lv_label_set_text(view_lines[r], "");
	}
}

static void view_close(void)
{
	free(view_buf);
	free(view_line);
	view_buf = NULL;
	view_line = NULL;
	kit_show(pg_list);
	load(NULL);
}

static void view_open(const char *path, const char *name)
{
	struct stat st;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || fstat(fd, &st)) {
		if (fd >= 0)
			close(fd);
		fail("Could not open it");
		return;
	}
	if (st.st_size > VIEW_MAX) {
		close(fd);
		kit_message("Too big to show here: open it with less or vi in Terminal.");
		return;
	}
	view_buf = malloc(st.st_size + 1);
	ssize_t n = view_buf ? read(fd, view_buf, st.st_size) : -1;
	close(fd);
	if (n < 0) {
		free(view_buf);
		view_buf = NULL;
		fail("Could not read it");
		return;
	}
	view_buf[n] = 0;
	if (memchr(view_buf, 0, n < 4096 ? n : 4096)) {
		free(view_buf);
		view_buf = NULL;
		kit_message("Not a text file.");
		return;
	}
	/* display lines: each line, cut every VIEW_COLS characters */
	int cap = 256;
	view_line = malloc(cap * sizeof(char *));
	view_n = 0;
	char *p = view_buf;
	while (*p || view_n == 0) {
		if (view_n == cap)
			view_line = realloc(view_line, (cap *= 2) * sizeof(char *));
		view_line[view_n++] = p;
		int c = 0;
		while (*p && *p != '\n' && c < VIEW_COLS)
			p++, c++;
		if (*p == '\n')
			p++;
		if (!*p)
			break;
	}
	view_top = 0;
	beat_app_title(&app, name);
	kit_show(pg_view);
	view_paint();
}

static void view_key(unsigned code)
{
	int t = view_top, max = view_n > view_rows ? view_n - view_rows : 0;

	switch (code) {
	case KEY_W: case KEY_UP:	t--; break;
	case KEY_S: case KEY_DOWN:	t++; break;
	case KEY_R: case KEY_PAGEUP:	t -= view_rows - 1; break;
	case KEY_F: case KEY_PAGEDOWN: case KEY_SPACE: t += view_rows - 1; break;
	case KEY_HOME:			t = 0; break;
	case KEY_END:			t = max; break;
	case KEY_ESC: case KEY_Q: case KEY_BACKSPACE:
		view_close();
		return;
	}
	if (t > max)
		t = max;
	if (t < 0)
		t = 0;
	if (t != view_top) {
		view_top = t;
		view_paint();
	}
}

/* ---- the actions menu (Tab) ---- */

enum { A_OPEN, A_COPY, A_CUT, A_PASTE, A_RENAME, A_DELETE, A_MKDIR, A_HIDDEN, A_INFO };
static int act_ids[12], nact;
static const char *act_names[12];

static void open_sel(void);

static void act_chosen(int k, void *ud)
{
	int i = kit_list_sel(list);
	char p[1280], m[400];

	(void)ud;
	if (k < 0)
		return;
	if (i >= 0)
		join(p, sizeof(p), cwd, ents[i].name);
	switch (act_ids[k]) {
	case A_OPEN: open_sel(); break;
	case A_COPY: case A_CUT:
		snprintf(clip, sizeof(clip), "%s", p);
		clip_cut = act_ids[k] == A_CUT;
		break;
	case A_PASTE: paste(); break;
	case A_RENAME:
		kit_input("New name", ents[i].name, 0, rename_go, (void *)(intptr_t)i);
		break;
	case A_DELETE:
		snprintf(m, sizeof(m), "%s %s%s?%s", ents[i].dir ? "Delete the folder" : "Delete",
			 ents[i].name, ents[i].dir ? " and everything in it" : "",
			 is_mine(p) ? "" : " It is a system file: Beatnux may stop working.");
		kit_confirm(m, "Delete", delete_go, (void *)(intptr_t)i);
		break;
	case A_MKDIR: kit_input("Folder name", "", 0, mkdir_go, NULL); break;
	case A_HIDDEN:
		show_hidden = !show_hidden;
		load(i >= 0 ? ents[i].name : NULL);
		break;
	case A_INFO: {
		struct stat st;
		char sz[16], when[32] = "-";
		if (lstat(p, &st)) {
			fail("Could not read it");
			break;
		}
		kit_size(sz, sizeof(sz), st.st_size);
		if (st.st_mtime > 1767225600)	/* 2026: the clock was set when it changed */
			strftime(when, sizeof(when), "%e %b %Y %H:%M", localtime(&st.st_mtime));
		snprintf(m, sizeof(m), "%s\n%s, %s, mode %o\nchanged %s", ents[i].name,
			 S_ISDIR(st.st_mode) ? "folder" : S_ISLNK(st.st_mode) ? "link" : "file", sz,
			 (unsigned)(st.st_mode & 07777), when);
		kit_message(m);
		break;
	}
	}
}

static void add_act(int id, const char *name)
{
	act_ids[nact] = id;
	act_names[nact++] = name;
}

static void actions(void)
{
	int i = kit_list_sel(list);

	if (!cwd[0])
		return;
	nact = 0;
	if (i >= 0) {
		add_act(A_OPEN, "Open");
		add_act(A_COPY, "Copy");
		add_act(A_CUT, "Cut");
	}
	if (clip[0])
		add_act(A_PASTE, clip_cut ? "Move here" : "Paste here");
	if (i >= 0) {
		add_act(A_RENAME, "Rename");
		add_act(A_DELETE, "Delete");
	}
	add_act(A_MKDIR, "New folder");
	add_act(A_HIDDEN, show_hidden ? "Hide hidden files" : "Show hidden files");
	if (i >= 0)
		add_act(A_INFO, "Info");
	kit_menu(i >= 0 ? ents[i].name : "This folder", act_names, nact, act_chosen, NULL);
}

static void open_sel(void)
{
	int i = kit_list_sel(list);
	char p[1280];

	if (i < 0)
		return;
	if (!cwd[0]) {
		go(places[i].path, NULL);
		return;
	}
	join(p, sizeof(p), cwd, ents[i].name);
	if (ents[i].dir)
		go(p, NULL);
	else
		view_open(p, ents[i].name);
}

static void on_key(struct beat_app *a, unsigned code, unsigned value, unsigned mods)
{
	(void)a;
	if (kit_key(code, value, mods) || !value)
		return;
	if (view_buf) {
		view_key(code);
		return;
	}
	if (kit_list_key(list, code))
		return;
	switch (code) {
	case KEY_ENTER: case KEY_D: case KEY_RIGHT:
		open_sel();
		break;
	case KEY_TAB:
		actions();
		break;
	case KEY_BACKSPACE: case KEY_A: case KEY_LEFT:
		up();
		break;
	case KEY_ESC:
		if (!cwd[0]) {
			beat_app_bye(&app);
			exit(0);
		}
		up();
		break;
	}
}

static void on_focus(struct beat_app *a, int on)
{
	(void)a;
	if (on && !view_buf && !kit_dialog_open()) {	/* something may have changed meanwhile */
		int i = kit_list_sel(list);
		char sel[256] = "";
		if (cwd[0] && i >= 0)
			snprintf(sel, sizeof(sel), "%s", ents[i].name);
		if (cwd[0])
			load(sel);
	}
}

int files_main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	if (beat_app_open(&app, "Files"))
		return 1;
	beat_app_lvgl(&app);
	app.on_key = on_key;
	app.on_focus = on_focus;
	kit_init(&app);

	pg_list = kit_page();
	path_lbl = lv_label_create(pg_list);
	lv_obj_set_style_text_font(path_lbl, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(path_lbl, UI_DIM, 0);
	lv_obj_set_width(path_lbl, BEAT_W - 20);
	lv_label_set_long_mode(path_lbl, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_set_pos(path_lbl, 10, 4);
	list = kit_list_create(pg_list, 22, BEAT_H - 22 - 24, row, NULL);
	kit_hint(pg_list, "Enter  open     A  back     Tab  actions     Esc  close");

	pg_view = kit_page();
	view_rows = (BEAT_H - 8) / VIEW_LINE_H;
	if (view_rows > 16)
		view_rows = 16;
	for (int r = 0; r < view_rows; r++) {
		view_lines[r] = lv_label_create(pg_view);
		lv_obj_set_style_text_font(view_lines[r], &lv_font_montserrat_12, 0);
		lv_obj_set_width(view_lines[r], BEAT_W - 12);
		lv_label_set_long_mode(view_lines[r], LV_LABEL_LONG_MODE_CLIP);
		lv_obj_set_pos(view_lines[r], 6, 4 + r * VIEW_LINE_H);
	}

	kit_show(pg_list);
	cwd[0] = 0;
	load(NULL);
	return beat_app_lvgl_run(&app);
}
