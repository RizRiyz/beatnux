/* mainframe: the desktop and its apps in one program (like BusyBox), so
 * LVGL's code is in memory once however many apps run.  As "mainframe" it is
 * the desktop; as its links beat-term, beat-files, beat-settings and beat-lua,
 * those apps (or "mainframe beat-term ..."); as lua, Lua's own interpreter */
#include <stdio.h>
#include <string.h>
#include "luakit.h"

int shell_main(int argc, char **argv);
int term_main(int argc, char **argv);
int settings_main(int argc, char **argv);
int files_main(int argc, char **argv);
int lua_main(int argc, char **argv);	/* Lua's own lua.c */
int beats_main(int argc, char **argv);	/* the AI agent's engine (beats_sys.c) */
int beats_ui_main(int argc, char **argv);	/* its app (beats_ui.c) */

static const struct {
	const char *name;
	int (*main)(int, char **);
} progs[] = {
	{ "mainframe", shell_main },
	{ "beat-term", term_main },
	{ "beat-settings", settings_main },
	{ "beat-files", files_main },
	{ "beat-lua", lua_app_main },
	{ "lua", lua_main },
	{ "beats", beats_main },
	{ "beat-beats", beats_ui_main },
};

int main(int argc, char **argv)
{
	const char *n = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];

	if (!strcmp(n, "mainframe") && argc > 1 && strncmp(argv[1], "-", 1)) {
		argc--;
		argv++;
		n = argv[0];
	}
	for (unsigned i = 0; i < sizeof(progs) / sizeof(progs[0]); i++)
		if (!strcmp(n, progs[i].name))
			return progs[i].main(argc, argv);
	fprintf(stderr, "usage: mainframe [--reset] | beat-term | beat-files | beat-settings | beat-lua FOLDER | lua | beats | beat-beats\n");
	return 2;
}
