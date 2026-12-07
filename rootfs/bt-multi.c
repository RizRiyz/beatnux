/* Beatnux: the Bluetooth tools as one static binary (they share the C
 * library and BlueZ's lib): BlueZ's hciconfig, hcitool, l2ping and rfcomm, and
 * our beat-bt.  The name it is run as picks the tool.  Each BlueZ tool's
 * main() is compiled as <tool>_main (tools/build-m1.sh, bt). */
#include <stdio.h>
#include <string.h>

int hciconfig_main(int argc, char **argv);
int hcitool_main(int argc, char **argv);
int l2ping_main(int argc, char **argv);
int rfcomm_main(int argc, char **argv);
int beat_bt_main(int argc, char **argv);

static const struct {
	const char *name;
	int (*main)(int, char **);
} tools[] = {
	{ "hciconfig", hciconfig_main },
	{ "hcitool", hcitool_main },
	{ "l2ping", l2ping_main },
	{ "rfcomm", rfcomm_main },
	{ "beat-bt", beat_bt_main },
};

int main(int argc, char **argv)
{
	const char *name = strrchr(argv[0], '/');

	name = name ? name + 1 : argv[0];
	for (unsigned i = 0; i < sizeof(tools) / sizeof(tools[0]); i++)
		if (!strcmp(name, tools[i].name))
			return tools[i].main(argc, argv);
	fprintf(stderr, "bt-multi: run as beat-bt, hciconfig, hcitool, l2ping or rfcomm\n");
	return 1;
}
