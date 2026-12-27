/* Mainframe's wallpaper: behind the launcher and the switcher.
 *
 * A choice (the setting "wallpaper") is "none", one of the built-in pictures
 * (drawn here in the theme's colours, so they follow it), or "pic:NAME", a
 * JPEG or PNG in WALL_DIR.  A picture is scaled to fill the screen once, by
 * Settings when it is chosen, and kept in WALL_CACHE; the shell then only
 * reads that, darkened (or lightened) a little for the theme. */
#ifndef BEAT_WALLPAPER_H
#define BEAT_WALLPAPER_H
#include <stddef.h>
#include <stdint.h>
#include "proto.h"

#define WALL_W		BEAT_W
#define WALL_H		BEAT_H
#define WALL_DIR	"/data/wallpapers"
#define WALL_CACHE	"/etc/mainframe-wallpaper"
#define WALL_DEFAULT	"Dots"
#define WALL_MAX	48		/* choices listed */
#define WALL_NAME	72

/* the setting now (buf gets it) */
const char *wall_get(char *buf, size_t n);
/* every choice, in order: none, the built-ins, the pictures (sorted); count */
int wall_choices(char (*out)[WALL_NAME], int max);
/* what Settings shows for a choice */
const char *wall_label(const char *choice);
/* a picture: scale it into the cache (slow for big photos: Settings does it).
 * 0, or -1 and why */
int wall_prepare(const char *choice, char *why, size_t n);
/* the wallpaper for the theme loaded now, RGB565, WALL_W x WALL_H: 0, or -1
 * for none (or a picture that will not load) */
int wall_render(const char *choice, uint16_t *out);

#endif
