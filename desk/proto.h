/* Mainframe <-> app protocol: one fixed-size message per SOCK_SEQPACKET
 * packet.  The shell starts each app with its end of a socket pair as fd 3
 * (MAINFRAME_FD) and sends the app's surface, a memfd, with SURFACE. */
#ifndef BEAT_PROTO_H
#define BEAT_PROTO_H
#include <stdint.h>

#define BEAT_PROTO	1
#define BEAT_SCREEN_W	320
#define BEAT_SCREEN_H	240
#define BEAT_BAR_H	16			/* the status bar, at the top */
#define BEAT_W		BEAT_SCREEN_W		/* an app's surface: the rest */
#define BEAT_H		(BEAT_SCREEN_H - BEAT_BAR_H)
#define BEAT_STRIDE	(BEAT_W * 2)		/* RGB565 */
#define BEAT_SURFACE_SIZE (BEAT_STRIDE * BEAT_H)

enum beat_msg_type {
	BM_HELLO = 1,	/* app:   a = BEAT_PROTO, text = its name */
	BM_SURFACE,	/* shell: a = width, b = height, c = stride; the memfd rides along */
	BM_DAMAGE,	/* app:   rows a..b (inclusive) of the surface changed */
	BM_TITLE,	/* app:   text = the title for the status bar and the switcher */
	BM_KEY,		/* shell: a = evdev code, b = 0 up / 1 down / 2 repeat, c = BMOD_* */
	BM_FOCUS,	/* shell: a = 1 on screen, 0 not */
	BM_CLOSE,	/* shell: please exit */
	BM_BYE,		/* app:   exiting */
	BM_PREFS,	/* app:   I changed /etc/mainframe.conf, a = PREF_* (the shell reloads it)
			 * shell: the theme changed: reload it (ui_load) and recolour */
};

enum { PREF_THEME = 1, PREF_SHELL = 2 };	/* BM_PREFS: what changed */

enum { BMOD_SHIFT = 1, BMOD_CTRL = 2, BMOD_ALT = 4 };
/* BM_KEY's c also: the key came from the tests' FIFO, not the keyboard (apps
 * that ask for approval ignore those; libbeatapp strips it: beat_app.synth) */
#define BMOD_SYNTH	0x100

struct beat_msg {
	uint16_t type, a;
	uint32_t b, c;
	char text[32];
};

#endif
