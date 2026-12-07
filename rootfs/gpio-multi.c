/* gpio-multi: libgpiod's tools (gpiodetect, gpioinfo, gpioget, gpioset,
 * gpiomon, gpionotify) in one static binary; each is a link to it, and runs
 * by the name it was called by.  Their main()s are renamed when compiled
 * (-Dmain=<tool>_main). */
#include <stdio.h>
#include <string.h>

int gpiodetect_main(int, char **);
int gpioinfo_main(int, char **);
int gpioget_main(int, char **);
int gpioset_main(int, char **);
int gpiomon_main(int, char **);
int gpionotify_main(int, char **);

static const struct {
	const char *name;
	int (*main)(int, char **);
} tools[] = {
	{ "gpiodetect", gpiodetect_main }, { "gpioinfo", gpioinfo_main },
	{ "gpioget", gpioget_main },	   { "gpioset", gpioset_main },
	{ "gpiomon", gpiomon_main },	   { "gpionotify", gpionotify_main },
};

int main(int argc, char **argv)
{
	const char *n = strrchr(argv[0], '/');

	n = n ? n + 1 : argv[0];
	for (unsigned i = 0; i < sizeof(tools) / sizeof(tools[0]); i++)
		if (!strcmp(n, tools[i].name))
			return tools[i].main(argc, argv);
	fprintf(stderr, "gpio-multi: run as one of: gpiodetect gpioinfo gpioget gpioset gpiomon gpionotify\n");
	return 1;
}
