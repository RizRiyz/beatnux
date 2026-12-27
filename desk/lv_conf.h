/* LVGL v9.6.0 settings for Mainframe and its apps.  Only what differs from
 * LVGL's defaults (config/lv_conf_internal.h fills in the rest). */
#ifndef LV_CONF_H
#define LV_CONF_H

/* musl's malloc and string functions: no fixed LVGL pool per process */
#define LV_USE_STDLIB_MALLOC	LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING	LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF	LV_STDLIB_CLIB

/* the screen: 320x240 RGB565, little-endian (beat-fb) */
#define LV_COLOR_FORMAT_DEFAULT	LV_COLOR_FORMAT_RGB565
#define LV_USE_OS		LV_OS_NONE
#define LV_DEF_REFR_PERIOD	15

/* software drawing, RGB565 and what fonts/images need */
#define LV_DRAW_SW_SUPPORT_RGB565_SWAPPED	0
#define LV_DRAW_SW_SUPPORT_RGB565A8		0
#define LV_DRAW_SW_SUPPORT_RGB888		0
#define LV_DRAW_SW_SUPPORT_XRGB8888		0
#define LV_DRAW_SW_SUPPORT_ARGB8888_PREMULTIPLIED 0
#define LV_DRAW_SW_SUPPORT_L8			0
#define LV_DRAW_SW_SUPPORT_AL88			0
#define LV_DRAW_SW_SUPPORT_I1			0
#define LV_DRAW_LAYER_SIMPLE_BUF_SIZE		(8 * 1024)

/* picture decoders, for wallpapers (desk/wallpaper.c calls them directly) */
#define LV_USE_TJPGD		1
#define LV_USE_LODEPNG		1

/* fonts: Montserrat (LVGL's own, with its symbols) */
#define LV_FONT_MONTSERRAT_12	1
#define LV_FONT_MONTSERRAT_14	1
#define LV_FONT_MONTSERRAT_20	1
#define LV_FONT_DEFAULT		&lv_font_montserrat_14

/* no logging, asserts, examples, demos or extras we do not use */
#define LV_USE_LOG		0
#define LV_USE_ASSERT_NULL	0
#define LV_USE_ASSERT_MALLOC	0
#define LV_USE_OBSERVER		0
#define LV_USE_SYSMON		0
#define LV_USE_SNAPSHOT		0
#define LV_BUILD_EXAMPLES	0
#define LV_BUILD_DEMOS		0
#define LV_USE_THEME_DEFAULT	0
#define LV_USE_THEME_SIMPLE	0
#define LV_USE_THEME_MONO	0
#define LV_USE_GRID		0

/* widgets: the ones the shell and the first apps use */
#define LV_USE_ANIMIMG		0
#define LV_USE_ARC		0
#define LV_USE_ARCLABEL		0
#define LV_USE_BAR		1
#define LV_USE_BUTTON		0
#define LV_USE_BUTTONMATRIX	0
#define LV_USE_CALENDAR		0
#define LV_USE_CANVAS		0
#define LV_USE_CHART		0
#define LV_USE_CHECKBOX		0
#define LV_USE_DROPDOWN		0
#define LV_USE_IMAGE		0
#define LV_USE_IMAGEBUTTON	0
#define LV_USE_KEYBOARD		0
#define LV_USE_LABEL		1
#define LV_USE_LED		0
#define LV_USE_LINE		0
#define LV_USE_LIST		0
#define LV_USE_MENU		0
#define LV_USE_MSGBOX		0
#define LV_USE_ROLLER		0
#define LV_USE_SCALE		0
#define LV_USE_SLIDER		0
#define LV_USE_SPAN		0
#define LV_USE_SPINBOX		0
#define LV_USE_SPINNER		0
#define LV_USE_SWITCH		0
#define LV_USE_TEXTAREA		1
#define LV_USE_TABLE		0
#define LV_USE_TABVIEW		0
#define LV_USE_TILEVIEW		0
#define LV_USE_WIN		0

#endif
