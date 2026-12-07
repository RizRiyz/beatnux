/* SPDX-License-Identifier: MIT */
/*
 * beat-run: run a program at nice 0 with every signal at its default action
 * and none blocked.  init starts the shells in background jobs (so that it
 * can wait for reboot and poweroff itself), and ash makes background jobs
 * ignore SIGINT and SIGQUIT; a program keeps what it ignored, so without this
 * Ctrl-C would stop nothing in those shells.  init's background jobs run at
 * nice 10 while the board starts; what beat-run starts does not stay there.
 *   beat-run PROG [ARG]...
 */
#include <signal.h>
#include <sys/resource.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	sigset_t none;

	if (argc < 2) {
		write(2, "usage: beat-run PROG [ARG]...\n", 30);
		return 2;
	}
	for (int s = 1; s < _NSIG; s++)
		signal(s, SIG_DFL);
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, 0);
	setpriority(PRIO_PROCESS, 0, 0);
	execvp(argv[1], argv + 1);
	write(2, argv[1], strlen(argv[1]));
	write(2, ": not found\n", 12);
	return 127;
}
