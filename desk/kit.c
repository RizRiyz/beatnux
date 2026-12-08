/* kit: lists, dialogs and background commands for Mainframe's built-in apps
 * (desk/kit.h). */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <linux/input-event-codes.h>
#include "kit.h"
#include "ui.h"

static struct beat_app *app;
static lv_obj_t *cur_page;

void kit_init(struct beat_app *a)
{
	app = a;
	ui_screen(lv_screen_active());
}

lv_obj_t *kit_page(void)
{
	lv_obj_t *p = lv_obj_create(lv_screen_active());

	lv_obj_remove_style_all(p);
	lv_obj_set_size(p, BEAT_W, BEAT_H);
	lv_obj_set_scrollable(p, false);
	lv_obj_set_style_text_color(p, UI_TEXT, 0);
	lv_obj_set_hidden(p, true);
	return p;
}

void kit_show(lv_obj_t *page)
{
	if (cur_page && cur_page != page)
		lv_obj_set_hidden(cur_page, true);
	lv_obj_set_hidden(page, false);
	cur_page = page;
}

lv_obj_t *kit_hint(lv_obj_t *page, const char *text)
{
	lv_obj_t *h = lv_label_create(page);

	lv_label_set_text(h, text);
	lv_obj_set_style_text_font(h, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(h, UI_DIM, 0);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -5);
	return h;
}

void kit_size(char *buf, size_t n, unsigned long long b)
{
	if (b < 1024)
		snprintf(buf, n, "%llu B", b);
	else if (b < 1024 * 1024)
		snprintf(buf, n, "%llu KB", (b + 512) / 1024);
	else if (b < 1024ULL * 1024 * 1024)
		snprintf(buf, n, "%.1f MB", b / 1048576.0);
	else
		snprintf(buf, n, "%.1f GB", b / 1073741824.0);
}

/* ---- the list: only the rows on screen exist ---- */

#define MAX_VIS 12

struct kit_list {
	lv_obj_t *box, *rows[MAX_VIS], *icon[MAX_VIS], *text[MAX_VIS], *detail[MAX_VIS];
	lv_obj_t *empty, *thumb;
	int vis, n, sel, top, h;
	kit_row_fn row;
	void *ud;
};

struct kit_list *kit_list_create(lv_obj_t *page, int y, int h, kit_row_fn row, void *ud)
{
	struct kit_list *l = calloc(1, sizeof(*l));

	l->row = row;
	l->ud = ud;
	l->h = h;
	l->vis = h / KIT_ROW_H;
	if (l->vis > MAX_VIS)
		l->vis = MAX_VIS;
	l->box = lv_obj_create(page);
	lv_obj_remove_style_all(l->box);
	lv_obj_set_pos(l->box, 0, y);
	lv_obj_set_size(l->box, BEAT_W, h);
	lv_obj_set_scrollable(l->box, false);
	for (int i = 0; i < l->vis; i++) {
		lv_obj_t *r = lv_obj_create(l->box);
		lv_obj_remove_style_all(r);
		lv_obj_set_pos(r, 6, i * KIT_ROW_H + 1);
		lv_obj_set_size(r, BEAT_W - 16, KIT_ROW_H - 2);
		lv_obj_set_style_radius(r, 6, 0);
		lv_obj_set_style_bg_color(r, UI_SEL, 0);
		lv_obj_set_scrollable(r, false);
		l->icon[i] = lv_label_create(r);
		lv_obj_set_style_text_color(l->icon[i], UI_DIM, 0);
		lv_obj_align(l->icon[i], LV_ALIGN_LEFT_MID, 8, 0);
		l->text[i] = lv_label_create(r);
		lv_obj_set_width(l->text[i], 190);
		lv_label_set_long_mode(l->text[i], LV_LABEL_LONG_MODE_DOTS);
		lv_obj_align(l->text[i], LV_ALIGN_LEFT_MID, 32, 0);
		l->detail[i] = lv_label_create(r);
		lv_obj_set_style_text_font(l->detail[i], &lv_font_montserrat_12, 0);
		lv_obj_set_style_text_color(l->detail[i], UI_DIM, 0);
		lv_obj_align(l->detail[i], LV_ALIGN_RIGHT_MID, -8, 0);
		l->rows[i] = r;
	}
	l->thumb = lv_obj_create(l->box);	/* where we are in a long list */
	lv_obj_remove_style_all(l->thumb);
	lv_obj_set_style_bg_color(l->thumb, UI_DIM, 0);
	lv_obj_set_style_bg_opa(l->thumb, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(l->thumb, 2, 0);
	l->empty = lv_label_create(l->box);
	lv_obj_set_style_text_color(l->empty, UI_DIM, 0);
	lv_obj_align(l->empty, LV_ALIGN_TOP_MID, 0, 30);
	lv_label_set_text(l->empty, "");
	kit_list_refresh(l);
	return l;
}

static void hide(lv_obj_t *o, bool h)
{
	if (lv_obj_is_hidden(o) != h)
		lv_obj_set_hidden(o, h);
}

static void set_text(lv_obj_t *label, const char *text)
{
	if (strcmp(lv_label_get_text(label), text))
		lv_label_set_text(label, text);
}

void kit_list_refresh(struct kit_list *l)
{
	if (l->sel >= l->n)
		l->sel = l->n - 1;
	if (l->sel < 0)
		l->sel = 0;
	if (l->sel < l->top)
		l->top = l->sel;
	if (l->sel >= l->top + l->vis)
		l->top = l->sel - l->vis + 1;
	if (l->top > l->n - l->vis)
		l->top = l->n - l->vis;
	if (l->top < 0)
		l->top = 0;
	for (int v = 0; v < l->vis; v++) {
		int i = l->top + v;
		if (i >= l->n) {
			hide(l->rows[v], true);
			continue;
		}
		const char *icon = NULL;
		char text[128] = "", detail[48] = "";
		l->row(l->ud, i, &icon, text, sizeof(text), detail, sizeof(detail));
		/* (only what changed: a list refreshed every second redraws nothing when nothing did) */
		set_text(l->icon[v], icon ? icon : "");
		set_text(l->text[v], text);
		set_text(l->detail[v], detail);
		lv_opa_t opa = i == l->sel ? LV_OPA_COVER : LV_OPA_TRANSP;
		if (lv_obj_get_style_bg_opa(l->rows[v], 0) != opa)
			lv_obj_set_style_bg_opa(l->rows[v], opa, 0);
		hide(l->rows[v], false);
	}
	hide(l->empty, l->n != 0);
	if (l->n > l->vis) {
		int th = l->h * l->vis / l->n;
		if (th < 12)
			th = 12;
		lv_obj_set_size(l->thumb, 3, th);
		lv_obj_set_pos(l->thumb, BEAT_W - 6, (l->h - th) * l->top / (l->n - l->vis));
		hide(l->thumb, false);
	} else
		hide(l->thumb, true);
}

void kit_list_set_count(struct kit_list *l, int n)
{
	l->n = n;
	kit_list_refresh(l);
}

void kit_list_set_empty(struct kit_list *l, const char *text)
{
	lv_label_set_text(l->empty, text);
}

int kit_list_sel(const struct kit_list *l)
{
	return l->n ? l->sel : -1;
}

void kit_list_set_sel(struct kit_list *l, int i)
{
	l->sel = i;
	kit_list_refresh(l);
}

int kit_list_key(struct kit_list *l, unsigned code)
{
	int s = l->sel;

	switch (code) {
	case KEY_W: case KEY_UP:	s--; break;
	case KEY_S: case KEY_DOWN:	s++; break;
	case KEY_PAGEUP: case KEY_R:	s -= l->vis - 1; break;
	case KEY_PAGEDOWN: case KEY_F:	s += l->vis - 1; break;
	case KEY_HOME:			s = 0; break;
	case KEY_END:			s = l->n - 1; break;
	default:			return 0;
	}
	if (s >= l->n)
		s = l->n - 1;
	if (s < 0)
		s = 0;
	if (s == l->sel)
		return 1;
	if (s >= l->top && s < l->top + l->vis) {
		/* still on screen: only the two rows' backgrounds change (no rows asked for again) */
		lv_obj_set_style_bg_opa(l->rows[l->sel - l->top], LV_OPA_TRANSP, 0);
		lv_obj_set_style_bg_opa(l->rows[s - l->top], LV_OPA_COVER, 0);
		l->sel = s;
	} else {
		l->sel = s;
		kit_list_refresh(l);
	}
	return 1;
}

/* ---- dialogs ---- */

enum { D_NONE, D_INPUT, D_CONFIRM, D_MENU, D_MESSAGE, D_BUSY };
static struct {
	int kind;
	lv_obj_t *dim, *box, *ta;
	struct kit_list *list;
	const char *const *items;
	int yes;		/* confirm: the button chosen */
	lv_obj_t *btn[2];
	kit_text_fn text_done;
	kit_index_fn index_done;
	void *ud;
} dlg;

static int dlg_w;	/* (the box's width: LVGL has not laid it out yet when we fill it) */

static lv_obj_t *dialog_box(int w, int h)
{
	dlg_w = w;
	dlg.dim = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(dlg.dim);
	lv_obj_set_size(dlg.dim, BEAT_W, BEAT_H);
	lv_obj_set_style_bg_color(dlg.dim, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(dlg.dim, LV_OPA_50, 0);
	lv_obj_set_scrollable(dlg.dim, false);
	dlg.box = lv_obj_create(dlg.dim);
	lv_obj_remove_style_all(dlg.box);
	lv_obj_set_size(dlg.box, w, h);
	lv_obj_center(dlg.box);
	lv_obj_set_style_bg_color(dlg.box, UI_TILE, 0);
	lv_obj_set_style_bg_opa(dlg.box, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(dlg.box, 10, 0);
	lv_obj_set_style_outline_color(dlg.box, UI_LINE, 0);
	lv_obj_set_style_outline_width(dlg.box, 1, 0);
	lv_obj_set_style_text_color(dlg.box, UI_TEXT, 0);
	lv_obj_set_scrollable(dlg.box, false);
	return dlg.box;
}

static void dialog_close(void)
{
	if (dlg.dim)
		lv_obj_delete(dlg.dim);
	if (dlg.list)
		free(dlg.list);
	memset(&dlg, 0, sizeof(dlg));
}

static lv_obj_t *dialog_text(lv_obj_t *box, const char *text, int y)
{
	lv_obj_t *t = lv_label_create(box);

	lv_label_set_text(t, text);
	(void)box;
	lv_obj_set_width(t, dlg_w - 24);
	lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_set_pos(t, 12, y);
	return t;
}

int kit_dialog_open(void)
{
	return dlg.kind != D_NONE;
}

void kit_input(const char *title, const char *initial, int password, kit_text_fn done, void *ud)
{
	dialog_close();
	lv_obj_t *box = dialog_box(280, 112);
	dialog_text(box, title, 10);
	dlg.ta = lv_textarea_create(box);
	lv_textarea_set_one_line(dlg.ta, true);
	lv_textarea_set_password_mode(dlg.ta, password);
	lv_textarea_set_max_length(dlg.ta, 63);
	lv_textarea_set_password_show_time(dlg.ta, 0);	/* (not even the last character) */
	lv_textarea_set_text(dlg.ta, initial ? initial : "");
	lv_obj_set_size(dlg.ta, 256, 32);
	lv_obj_set_pos(dlg.ta, 12, 36);
	lv_obj_set_style_bg_color(dlg.ta, UI_BG, 0);
	lv_obj_set_style_bg_opa(dlg.ta, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(dlg.ta, UI_TEXT, 0);
	lv_obj_set_style_border_color(dlg.ta, UI_ACCENT, 0);
	lv_obj_set_style_border_width(dlg.ta, 1, 0);
	lv_obj_set_style_radius(dlg.ta, 6, 0);
	lv_obj_set_style_pad_all(dlg.ta, 6, 0);
	/* a steady cursor: no blinking timer waking the app */
	lv_obj_set_style_anim_duration(dlg.ta, 0, LV_PART_CURSOR);
	lv_obj_set_style_border_color(dlg.ta, UI_TEXT, LV_PART_CURSOR);
	lv_obj_set_style_border_width(dlg.ta, 1, LV_PART_CURSOR);
	lv_obj_set_style_border_side(dlg.ta, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
	lv_obj_add_state(dlg.ta, LV_STATE_FOCUSED);
	lv_obj_t *h = lv_label_create(box);
	lv_label_set_text(h, "Enter  OK     Esc  cancel");
	lv_obj_set_style_text_font(h, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(h, UI_DIM, 0);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -8);
	dlg.kind = D_INPUT;
	dlg.text_done = done;
	dlg.ud = ud;
}

static void confirm_paint(void)
{
	for (int i = 0; i < 2; i++) {
		lv_obj_set_style_bg_color(dlg.btn[i], i == dlg.yes ? UI_ACCENT : UI_BG, 0);
	}
}

void kit_confirm(const char *text, const char *yes, kit_index_fn done, void *ud)
{
	dialog_close();
	lv_obj_t *box = dialog_box(280, 120);
	dialog_text(box, text, 12);
	const char *labels[2] = { "Cancel", yes };
	for (int i = 0; i < 2; i++) {
		lv_obj_t *b = lv_obj_create(box);
		lv_obj_remove_style_all(b);
		lv_obj_set_size(b, 116, 30);
		lv_obj_set_pos(b, 16 + i * 132, 78);
		lv_obj_set_style_radius(b, 6, 0);
		lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
		lv_obj_t *t = lv_label_create(b);
		lv_label_set_text(t, labels[i]);
		lv_obj_center(t);
		dlg.btn[i] = b;
	}
	dlg.kind = D_CONFIRM;
	dlg.yes = 0;		/* Cancel first: Enter by accident does nothing */
	dlg.index_done = done;
	dlg.ud = ud;
	confirm_paint();
}

static void menu_row(void *ud, int i, const char **icon, char *text, size_t tn, char *d, size_t dn)
{
	(void)ud;
	(void)icon;
	(void)d;
	(void)dn;
	snprintf(text, tn, "%s", dlg.items[i]);
}

void kit_menu(const char *title, const char *const *items, int n, kit_index_fn done, void *ud)
{
	int vis = n < 6 ? n : 6;

	dialog_close();
	lv_obj_t *box = dialog_box(280, 40 + vis * KIT_ROW_H + 8);
	dialog_text(box, title, 10);
	dlg.items = items;
	dlg.list = kit_list_create(box, 36, vis * KIT_ROW_H, menu_row, NULL);
	for (int i = 0; i < vis; i++) {	/* narrower rows inside the box */
		lv_obj_set_width(dlg.list->rows[i], 280 - 12);
		lv_obj_set_x(dlg.list->rows[i], 2);
		lv_obj_set_x(dlg.list->text[i], 8);
		lv_obj_set_width(dlg.list->text[i], 250);
	}
	kit_list_set_count(dlg.list, n);
	dlg.kind = D_MENU;
	dlg.index_done = done;
	dlg.ud = ud;
}

void kit_menu_select(int i)
{
	if (dlg.kind == D_MENU)
		kit_list_set_sel(dlg.list, i);
}

void kit_message(const char *text)
{
	dialog_close();
	lv_obj_t *box = dialog_box(280, 110);
	lv_obj_t *t = dialog_text(box, text, 14);
	(void)t;
	lv_obj_t *h = lv_label_create(box);
	lv_label_set_text(h, "Enter  OK");
	lv_obj_set_style_text_font(h, &lv_font_montserrat_12, 0);
	lv_obj_set_style_text_color(h, UI_DIM, 0);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -8);
	dlg.kind = D_MESSAGE;
}

void kit_busy(const char *text)
{
	dialog_close();
	lv_obj_t *box = dialog_box(240, 64);
	lv_obj_t *t = lv_label_create(box);
	lv_label_set_text(t, text);
	lv_obj_center(t);
	dlg.kind = D_BUSY;
	lv_refr_now(NULL);	/* on screen before the work starts */
}

void kit_busy_end(void)
{
	if (dlg.kind == D_BUSY)
		dialog_close();
}

int kit_key(unsigned code, unsigned value, unsigned mods)
{
	if (dlg.kind == D_NONE)
		return 0;
	if (!value)
		return 1;
	switch (dlg.kind) {
	case D_INPUT:
		if (code == KEY_ENTER || code == KEY_ESC) {
			kit_text_fn done = dlg.text_done;
			void *ud = dlg.ud;
			char *text = code == KEY_ENTER ? strdup(lv_textarea_get_text(dlg.ta)) : NULL;
			lv_textarea_set_text(dlg.ta, "");	/* (a password: not left in LVGL) */
			dialog_close();
			done(text, ud);
			if (text) {
				memset(text, 0, strlen(text));
				free(text);
			}
		} else if (code == KEY_BACKSPACE)
			lv_textarea_delete_char(dlg.ta);
		else if (code == KEY_DELETE)
			lv_textarea_delete_char_forward(dlg.ta);
		else if (code == KEY_LEFT)
			lv_textarea_cursor_left(dlg.ta);
		else if (code == KEY_RIGHT)
			lv_textarea_cursor_right(dlg.ta);
		else if (code == KEY_HOME)
			lv_textarea_set_cursor_pos(dlg.ta, 0);
		else if (code == KEY_END)
			lv_textarea_set_cursor_pos(dlg.ta, LV_TEXTAREA_CURSOR_LAST);
		else {
			int c = beat_key_char(code, mods);
			if (c && !(mods & (BMOD_CTRL | BMOD_ALT)))
				lv_textarea_add_char(dlg.ta, c);
		}
		break;
	case D_CONFIRM:
		if (code == KEY_A || code == KEY_D || code == KEY_LEFT || code == KEY_RIGHT ||
		    code == KEY_TAB) {
			dlg.yes = !dlg.yes;
			confirm_paint();
		} else if (code == KEY_ENTER || code == KEY_ESC || code == KEY_Y || code == KEY_N) {
			int yes = code == KEY_Y || (code == KEY_ENTER && dlg.yes);
			kit_index_fn done = dlg.index_done;
			void *ud = dlg.ud;
			dialog_close();
			done(yes, ud);
		}
		break;
	case D_MENU:
		if (kit_list_key(dlg.list, code))
			break;
		if (code == KEY_ENTER || code == KEY_ESC) {
			int i = code == KEY_ENTER ? kit_list_sel(dlg.list) : -1;
			kit_index_fn done = dlg.index_done;
			void *ud = dlg.ud;
			dialog_close();
			done(i, ud);
		}
		break;
	case D_MESSAGE:
		if (code == KEY_ENTER || code == KEY_ESC)
			dialog_close();
		break;
	}
	return 1;
}

/* ---- commands in the background ---- */

struct job {
	pid_t pid;
	int fd;
	char out[8192];
	size_t n;
	kit_done_fn done;
	void *ud;
};

static void job_read(int fd, void *ud)
{
	struct job *j = ud;
	ssize_t r = read(fd, j->out + j->n, sizeof(j->out) - 1 - j->n);
	int st = -1;

	if (r > 0) {
		j->n += r;
		if (j->n < sizeof(j->out) - 1)
			return;
		char sink[512];		/* full: keep reading, drop the rest */
		while (read(fd, sink, sizeof(sink)) > 0)
			;
	} else if (r < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	beat_app_unwatch(fd);
	close(fd);
	j->out[j->n] = 0;
	/* it closed its output: it exits now (up to 3 s, then we stop waiting) */
	for (int i = 0; i < 300; i++) {
		pid_t w = waitpid(j->pid, &st, WNOHANG);
		if (w == j->pid)
			break;
		if (w < 0) {
			st = -1;
			break;
		}
		usleep(10000);
	}
	j->done(WIFEXITED(st) ? WEXITSTATUS(st) : -1, j->out, j->ud);
	free(j);
}

int kit_run(const char *const argv[], const char *input, kit_done_fn done, void *ud)
{
	int in[2], out[2];
	struct job *j = calloc(1, sizeof(*j));
	pid_t pid;

	if (!j || pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) {
		free(j);
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		close(in[0]);
		close(in[1]);
		close(out[0]);
		close(out[1]);
		free(j);
		return -1;
	}
	if (pid == 0) {
		dup2(in[0], 0);
		dup2(out[1], 1);
		dup2(out[1], 2);
		signal(SIGPIPE, SIG_DFL);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	if (input) {		/* small (a password, a yes): fits the pipe */
		ssize_t w = write(in[1], input, strlen(input));
		(void)w;
	}
	close(in[1]);
	fcntl(out[0], F_SETFL, O_NONBLOCK);
	j->pid = pid;
	j->fd = out[0];
	j->done = done;
	j->ud = ud;
	beat_app_watch(out[0], job_read, j);
	return 0;
}
