/* beat-lua (desk/lua.c): Lua apps and games; the launcher reads their manifests */
#ifndef BEAT_LUAKIT_H
#define BEAT_LUAKIT_H

#define LUAKIT_APPS	"/usr/share/mainframe/apps"	/* built in */
#define LUAKIT_CARD	"/data/apps"			/* people's, on the SD card */

struct luakit_manifest {
	char name[24];
	char icon[8];		/* an LV_SYMBOL_* */
	int game, fps, system;
};

/* dir/app.lua, read in a small Lua state with no libraries: 0, or -1 (not an app) */
int luakit_manifest(const char *dir, struct luakit_manifest *m);
int lua_app_main(int argc, char **argv);

#endif
