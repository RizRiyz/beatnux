/* libbeatapp: what a Mainframe app needs (desk/proto.h underneath) */
#ifndef BEAT_APP_H
#define BEAT_APP_H
#include <stdint.h>
#include "proto.h"

struct beat_app {
	int fd;				/* the socket to the shell */
	uint16_t *px;			/* the surface: BEAT_W x BEAT_H RGB565 */
	int focused;
	int synth;			/* the key in on_key came from the tests, not the keyboard */
	void (*on_key)(struct beat_app *a, unsigned code, unsigned value, unsigned mods);
	void (*on_focus)(struct beat_app *a, int on);
	void (*on_close)(struct beat_app *a);	/* default: exit(0) */
	void (*on_theme)(struct beat_app *a);	/* LVGL apps: recolours (ui_retheme) */
	void *user;
};

/* connect (fd from MAINFRAME_FD), say HELLO, wait for the surface: 0 or -1 */
int beat_app_open(struct beat_app *a, const char *name);
void beat_app_damage(struct beat_app *a, int y0, int y1);
void beat_app_title(struct beat_app *a, const char *title);
/* read and handle what the shell sent; -1 when the shell is gone */
int beat_app_dispatch(struct beat_app *a);
void beat_app_bye(struct beat_app *a);
/* tell the shell the saved settings changed (what: PREF_*) */
void beat_app_prefs(struct beat_app *a, unsigned what);
/* the character a key types (US layout, as the board's keyboard sends it), or 0 */
int beat_key_char(unsigned code, unsigned mods);

/* LVGL apps: a display drawing straight into the surface and a keypad fed by
 * the shell's keys; then beat_app_lvgl_run() is the app's whole event loop */
struct _lv_display_t;
struct _lv_indev_t;
struct _lv_display_t *beat_app_lvgl(struct beat_app *a);
/* more fds for beat_app_lvgl_run()'s poll: cb runs when fd is readable or closed */
int beat_app_watch(int fd, void (*cb)(int fd, void *ud), void *ud);
void beat_app_unwatch(int fd);
extern struct _lv_indev_t *beat_app_keypad;
int beat_app_lvgl_run(struct beat_app *a);

#endif
