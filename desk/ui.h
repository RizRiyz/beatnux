/* Mainframe's look and its saved settings, shared by the shell and the apps.
 *
 * Colours come from the theme (dark or light, and an accent colour) the user
 * picks in Settings, kept in /etc/mainframe.conf with the other settings.
 * When it changes, the shell tells every app (BM_PREFS) and each one recolours
 * what it already made: ui_retheme() swaps each old theme colour on screen for
 * the new one (so the colours of one theme are all different). */
#ifndef BEAT_UI_H
#define BEAT_UI_H
#include <stddef.h>
#include "lvgl.h"

struct ui_theme {
	lv_color_t bg;		/* screens */
	lv_color_t bar;		/* the status bar */
	lv_color_t tile;	/* launcher tiles, dialogs */
	lv_color_t sel;		/* the chosen row or tile */
	lv_color_t line;	/* thin edges */
	lv_color_t accent;	/* the chosen one's outline, buttons, bars */
	lv_color_t text;
	lv_color_t dim;		/* second lines, hints */
};
extern struct ui_theme ui;

#define UI_BG		(ui.bg)
#define UI_BAR		(ui.bar)
#define UI_TILE		(ui.tile)
#define UI_SEL		(ui.sel)
#define UI_LINE		(ui.line)
#define UI_ACCENT	(ui.accent)
#define UI_TEXT		(ui.text)
#define UI_DIM		(ui.dim)

/* the accent colours Settings offers */
struct ui_accent {
	const char *name;
	uint32_t rgb;
};
extern const struct ui_accent ui_accents[];
extern const int ui_naccents;

/* read the theme from the settings (at start, and on BM_PREFS) */
void ui_load(void);
/* after ui_load(): recolour root and everything in it from the theme before */
void ui_retheme(lv_obj_t *root);

static inline void ui_screen(lv_obj_t *scr)
{
	lv_obj_set_style_bg_color(scr, UI_BG, 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(scr, UI_TEXT, 0);
	lv_obj_set_scrollable(scr, false);
}

/* an A8 picture (a logo) in the theme's text colour, its own size */
static inline lv_obj_t *ui_mask(lv_obj_t *parent, const lv_image_dsc_t *img)
{
	lv_obj_t *o = lv_obj_create(parent);
	lv_obj_remove_style_all(o);
	lv_obj_set_size(o, img->header.w, img->header.h);
	lv_obj_set_style_bg_image_src(o, img, 0);
	lv_obj_set_style_bg_image_recolor(o, UI_TEXT, 0);
	lv_obj_set_scrollable(o, false);
	return o;
}

/* the time as the user likes it: "14:05" or "2:05 PM" */
struct tm;
void ui_clock(char *buf, size_t n, const struct tm *tm, int h24);

/* ---- saved settings: /etc/mainframe.conf, "key=value" lines ---- */
#define PREFS_FILE	"/etc/mainframe.conf"

/* the value of key, or def (buf gets it either way) */
const char *pref_get(const char *key, const char *def, char *buf, size_t n);
int pref_int(const char *key, int def);
/* set key (value NULL: remove it); written whole and synced; 0 or -1 */
int pref_set(const char *key, const char *value);
int pref_set_int(const char *key, int value);
/* read the file again next time (another process wrote it) */
void pref_reload(void);

#endif
