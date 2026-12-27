/* Mainframe's theme and saved settings (desk/ui.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ui.h"

struct ui_theme ui;
static struct ui_theme before;	/* the theme on screen until ui_retheme() */
static int loaded;

const struct ui_accent ui_accents[] = {
	{ "Blue", 0x3d8bfd }, { "Teal", 0x1fb5b0 }, { "Green", 0x2fb36b }, { "Yellow", 0xe0b000 },
	{ "Orange", 0xf08a24 }, { "Red", 0xe5484d }, { "Pink", 0xe8508f }, { "Purple", 0x9b6bf2 },
};
const int ui_naccents = sizeof(ui_accents) / sizeof(ui_accents[0]);

void ui_load(void)
{
	char mode[16], acc[16];
	uint32_t a = ui_accents[0].rgb;

	if (loaded)
		before = ui;
	loaded = 1;
	pref_reload();		/* (BM_PREFS: another process wrote it) */
	pref_get("theme", "dark", mode, sizeof(mode));
	pref_get("accent", "Blue", acc, sizeof(acc));
	for (int i = 0; i < ui_naccents; i++)
		if (!strcmp(acc, ui_accents[i].name))
			a = ui_accents[i].rgb;
	if (!strcmp(mode, "light")) {
		ui.bg = lv_color_hex(0xeef1f5);
		ui.bar = lv_color_hex(0xd9dfe7);
		ui.tile = lv_color_hex(0xfdfdfe);
		ui.sel = lv_color_hex(0xd6e2f2);
		ui.line = lv_color_hex(0xbcc5d0);
		ui.text = lv_color_hex(0x1a1f26);
		ui.dim = lv_color_hex(0x5d6878);
	} else {
		ui.bg = lv_color_hex(0x0e1116);
		ui.bar = lv_color_hex(0x030405);	/* (not black: dialogs dim the screen with black) */
		ui.tile = lv_color_hex(0x1b2129);
		ui.sel = lv_color_hex(0x26303b);
		ui.line = lv_color_hex(0x323c48);
		ui.text = lv_color_hex(0xe8ecf1);
		ui.dim = lv_color_hex(0x8b96a5);
	}
	ui.accent = lv_color_hex(a);
}

/* the props our code sets, and the parts it sets them on */
static const lv_style_prop_t props[] = {
	LV_STYLE_BG_COLOR, LV_STYLE_TEXT_COLOR, LV_STYLE_BORDER_COLOR, LV_STYLE_OUTLINE_COLOR,
	LV_STYLE_BG_IMAGE_RECOLOR,
};
static const lv_style_selector_t parts[] = {
	LV_PART_MAIN, LV_PART_INDICATOR, LV_PART_CURSOR, LV_PART_SCROLLBAR, LV_PART_KNOB,
};

static void recolour(lv_obj_t *o)
{
	const lv_color_t *from = &before.bg, *to = &ui.bg;
	int nroles = sizeof(struct ui_theme) / sizeof(lv_color_t);

	for (size_t p = 0; p < sizeof(parts) / sizeof(parts[0]); p++)
		for (size_t k = 0; k < sizeof(props) / sizeof(props[0]); k++) {
			lv_style_value_t v;
			if (lv_obj_get_local_style_prop(o, props[k], &v, parts[p]) != LV_STYLE_RES_FOUND)
				continue;
			for (int r = 0; r < nroles; r++)
				if (lv_color_eq(v.color, from[r])) {
					if (!lv_color_eq(from[r], to[r])) {
						v.color = to[r];
						lv_obj_set_local_style_prop(o, props[k], v, parts[p]);
					}
					break;
				}
		}
	for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
		recolour(lv_obj_get_child(o, i));
}

void ui_retheme(lv_obj_t *root)
{
	if (root)
		recolour(root);
}

void ui_clock(char *buf, size_t n, const struct tm *tm, int h24)
{
	if (h24)
		strftime(buf, n, "%H:%M", tm);
	else	/* (%I and no leading zero: the C library has no %l) */
		snprintf(buf, n, "%d:%02d %s", (tm->tm_hour + 11) % 12 + 1, tm->tm_min,
			 tm->tm_hour < 12 ? "AM" : "PM");
}

/* ---- saved settings ---- */

/* the file, read once (a row asks for a setting each time it is drawn) */
static char cache[2048];
static int cached;

void pref_reload(void)
{
	cached = 0;
}

static const char *prefs_text(void)
{
	FILE *f;
	size_t n = 0;

	if (cached)
		return cache;
	if ((f = fopen(PREFS_FILE, "r"))) {
		n = fread(cache, 1, sizeof(cache) - 1, f);
		fclose(f);
	}
	cache[n] = 0;
	cached = 1;
	return cache;
}

const char *pref_get(const char *key, const char *def, char *buf, size_t n)
{
	size_t kl = strlen(key);
	const char *p = prefs_text();

	snprintf(buf, n, "%s", def ? def : "");
	for (; *p; p += strcspn(p, "\n"), p += *p == '\n')
		if (!strncmp(p, key, kl) && p[kl] == '=') {
			snprintf(buf, n, "%.*s", (int)strcspn(p + kl + 1, "\n"), p + kl + 1);
			break;
		}
	return buf;
}

int pref_int(const char *key, int def)
{
	char v[24];

	pref_get(key, NULL, v, sizeof(v));
	return v[0] ? atoi(v) : def;
}

int pref_set(const char *key, const char *value)
{
	char line[160], all[2048] = "";
	size_t kl = strlen(key), len = 0;
	FILE *f = fopen(PREFS_FILE, "r");

	while (f && fgets(line, sizeof(line), f))
		if (!(strncmp(line, key, kl) == 0 && line[kl] == '=') && len + strlen(line) < sizeof(all) - 1) {
			strcpy(all + len, line);
			len += strlen(line);
		}
	if (f)
		fclose(f);
	if (value)
		snprintf(all + len, sizeof(all) - len, "%s=%s\n", key, value);
	f = fopen(PREFS_FILE ".new", "w");
	if (!f)
		return -1;
	fputs(all, f);
	if (fflush(f) || fsync(fileno(f))) {
		fclose(f);
		return -1;
	}
	fclose(f);
	/* (rename: a reset never leaves half a file; the flash's UBIFS keeps it once synced) */
	cached = 0;
	if (rename(PREFS_FILE ".new", PREFS_FILE))
		return -1;
	sync();
	return 0;
}

int pref_set_int(const char *key, int value)
{
	char v[24];

	snprintf(v, sizeof(v), "%d", value);
	return pref_set(key, v);
}
