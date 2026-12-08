/* kit: Mainframe's building blocks for built-in LVGL apps (Settings, Files):
 * a list that only draws the rows on screen, modal dialogs (text input,
 * confirm, menu, message, busy) and commands run in the background.
 *
 * Keys: an app's key handler calls kit_key() first; while a dialog is open it
 * takes every key.  Lists move with W/S or the arrows (and PgUp/PgDn,
 * Home/End); Enter picks; Esc goes back. */
#ifndef BEAT_KIT_H
#define BEAT_KIT_H
#include <stddef.h>
#include "lvgl.h"
#include "app.h"

#define KIT_ROW_H	26

void kit_init(struct beat_app *a);

/* a hint line at the bottom of a page, e.g. "Enter  open     Esc  back" */
lv_obj_t *kit_hint(lv_obj_t *page, const char *text);
/* a page: a full-surface container; show one with kit_show() */
lv_obj_t *kit_page(void);
void kit_show(lv_obj_t *page);

/* ---- the list ---- */
struct kit_list;
/* fill row i: icon (an LV_SYMBOL_* or NULL), its text and a detail on the right */
typedef void (*kit_row_fn)(void *ud, int i, const char **icon, char *text, size_t tn,
			   char *detail, size_t dn);
struct kit_list *kit_list_create(lv_obj_t *page, int y, int h, kit_row_fn row, void *ud);
void kit_list_set_count(struct kit_list *l, int n);	/* and redraws */
void kit_list_set_empty(struct kit_list *l, const char *text);
void kit_list_refresh(struct kit_list *l);
int kit_list_sel(const struct kit_list *l);
void kit_list_set_sel(struct kit_list *l, int i);
int kit_list_key(struct kit_list *l, unsigned code);	/* 1: it moved the selection */

/* ---- dialogs (one at a time) ---- */
typedef void (*kit_text_fn)(const char *text, void *ud);	/* NULL: cancelled */
typedef void (*kit_index_fn)(int i, void *ud);		/* -1: cancelled */
void kit_input(const char *title, const char *initial, int password, kit_text_fn done, void *ud);
void kit_confirm(const char *text, const char *yes, kit_index_fn done, void *ud);	/* 1 yes, 0 no */
void kit_menu(const char *title, const char *const *items, int n, kit_index_fn done, void *ud);
void kit_menu_select(int i);		/* the open menu starts at item i */
void kit_message(const char *text);
void kit_busy(const char *text);	/* no keys until kit_busy_end() */
void kit_busy_end(void);
int kit_dialog_open(void);
int kit_key(unsigned code, unsigned value, unsigned mods);	/* 1: a dialog took it */

/* ---- commands ---- */
/* run argv (PATH searched) with input on its stdin; done gets the exit status
 * (-1: it could not start) and up to 8 KB of what it printed (stdout+stderr) */
typedef void (*kit_done_fn)(int status, char *out, void *ud);
int kit_run(const char *const argv[], const char *input, kit_done_fn done, void *ud);

/* sizes as people read them: "812 B", "14 KB", "3.4 MB" */
void kit_size(char *buf, size_t n, unsigned long long bytes);

#endif
