/* beat-hid: the board as a USB keyboard for a computer.  Hart 0 is the USB
 * keyboard (the chip's own USB port: slide switch S1 on "ED", and the USB-C
 * cable to the computer; the serial console is off the port then); this
 * tells it what to type, through the link (usb_kbd, usb_kbd_taps).
 *
 *   beat-hid on | off          the keyboard (on: the computer sees a keyboard
 *                              once S1 is on ED)
 *   beat-hid status            off, waiting (no computer yet), connected
 *   beat-hid type [TEXT...]    type TEXT (US layout; no TEXT: standard input)
 *   beat-hid live [cmd]        what is typed on the board goes to the computer,
 *                              as it is typed, until Ctrl+Alt+Esc (cmd: the
 *                              board's Alt is the Mac's Command key)
 *   beat-hid key KEY...        keys by name, with modifiers: enter, esc, tab,
 *                              backspace, delete, space, up, down, left, right,
 *                              home, end, pageup, pagedown, insert, capslock,
 *                              f1..f12, a letter or digit; ctrl+c, shift+tab,
 *                              alt+f4, gui+space (gui: the Command / Windows key)
 *
 * A Mac holds a new keyboard's keys until its Keyboard Setup Assistant knows it:
 * answer it from here (beat-hid key z, then beat-hid key /, then ANSI).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <linux/input.h>
#include <sys/ioctl.h>

#define LINK "/sys/bus/platform/devices/50e00000.beat-link/"
#define CTRL 0x01
#define SHIFT 0x02
#define ALT 0x04
#define GUI 0x08

static unsigned char s_buf[256];	/* taps waiting to be written: mods, usage */
static unsigned s_n;
static int s_fd = -1;
static unsigned long s_skipped;

static int fail(const char *what)
{
	if (errno == ENOTCONN)
		fprintf(stderr, "beat-hid: no computer has the keyboard (beat-hid on, S1 on ED, the cable in)\n");
	else
		fprintf(stderr, "beat-hid: %s: %s\n", what, strerror(errno));
	return 1;
}

static int flush_taps(void)
{
	unsigned off = 0;

	while (off < s_n) {
		ssize_t w = write(s_fd, s_buf + off, s_n - off);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return fail("type");
		}
		off += w;
	}
	s_n = 0;
	return 0;
}

static int tap(unsigned char mods, unsigned char usage)
{
	if (s_n == sizeof(s_buf) && flush_taps())
		return 1;
	s_buf[s_n++] = mods;
	s_buf[s_n++] = usage;
	return 0;
}

/* An ASCII character's key on a US keyboard: usage, *mods; 0 if none */
static unsigned char key_of(int c, unsigned char *mods)
{
	static const char sym[] = "-=[]\\;'`,./";	/* usages 0x2d.. (0x32 skipped: non-US #) */
	static const char sym_shift[] = "_+{}|:\"~<>?";
	static const unsigned char sym_usage[] = { 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38 };
	static const char num_shift[] = "!@#$%^&*()";	/* on 1..9, 0 */
	const char *p;

	*mods = 0;
	if (c >= 'a' && c <= 'z')
		return 0x04 + c - 'a';
	if (c >= 'A' && c <= 'Z') {
		*mods = SHIFT;
		return 0x04 + c - 'A';
	}
	if (c >= '1' && c <= '9')
		return 0x1e + c - '1';
	if (c == '0')
		return 0x27;
	if (c == '\n')
		return 0x28;
	if (c == '\t')
		return 0x2b;
	if (c == ' ')
		return 0x2c;
	if (c && (p = strchr(num_shift, c))) {
		*mods = SHIFT;
		return 0x1e + (p - num_shift);
	}
	if (c && (p = strchr(sym, c)))
		return sym_usage[p - sym];
	if (c && (p = strchr(sym_shift, c))) {
		*mods = SHIFT;
		return sym_usage[p - sym_shift];
	}
	return 0;
}

static int type_text(const char *s)
{
	for (; *s; s++) {
		unsigned char mods, u = key_of((unsigned char)*s, &mods);
		if (!u) {
			s_skipped++;	/* not on a US keyboard (or a UTF-8 byte) */
			continue;
		}
		if (tap(mods, u))
			return 1;
	}
	return 0;
}

static const struct {
	const char *name;
	unsigned char usage;
} s_keys[] = {
	{ "enter", 0x28 }, { "return", 0x28 }, { "esc", 0x29 }, { "escape", 0x29 }, { "backspace", 0x2a },
	{ "tab", 0x2b }, { "space", 0x2c }, { "capslock", 0x39 }, { "printscreen", 0x46 }, { "insert", 0x49 },
	{ "home", 0x4a }, { "pageup", 0x4b }, { "delete", 0x4c }, { "del", 0x4c }, { "end", 0x4d },
	{ "pagedown", 0x4e }, { "right", 0x4f }, { "left", 0x50 }, { "down", 0x51 }, { "up", 0x52 },
};

/* "ctrl+shift+t", "f5", "enter", "a" */
static int key(const char *spec)
{
	char buf[64];
	unsigned char mods = 0, u = 0, m;
	char *tok, *save = NULL;

	snprintf(buf, sizeof(buf), "%s", spec);
	for (tok = strtok_r(buf, "+", &save); tok; tok = strtok_r(NULL, "+", &save)) {
		char *next = save && *save ? save : NULL;
		if (!strcasecmp(tok, "ctrl") || !strcasecmp(tok, "control"))
			m = CTRL;
		else if (!strcasecmp(tok, "shift"))
			m = SHIFT;
		else if (!strcasecmp(tok, "alt") || !strcasecmp(tok, "option"))
			m = ALT;
		else if (!strcasecmp(tok, "gui") || !strcasecmp(tok, "cmd") || !strcasecmp(tok, "win") ||
			 !strcasecmp(tok, "super"))
			m = GUI;
		else
			m = 0;
		if (m && next) {
			mods |= m;
			continue;
		}
		if (next) {
			fprintf(stderr, "beat-hid: %s: not a modifier in %s\n", tok, spec);
			return 2;
		}
		if ((tok[0] == 'f' || tok[0] == 'F') && tok[1] >= '1' && tok[1] <= '9') {
			int n = atoi(tok + 1);
			if (n >= 1 && n <= 12)
				u = 0x3a + n - 1;
		}
		for (unsigned i = 0; !u && i < sizeof(s_keys) / sizeof(s_keys[0]); i++)
			if (!strcasecmp(tok, s_keys[i].name))
				u = s_keys[i].usage;
		if (!u && !tok[1]) {
			unsigned char km;
			u = key_of((unsigned char)tok[0], &km);
			mods |= km;
		}
		if (!u && m) {		/* a modifier alone: the key itself */
			static const unsigned char alone[] = { [CTRL] = 0xe0, [SHIFT] = 0xe1, [ALT] = 0xe2, [GUI] = 0xe3 };
			u = alone[m];
		}
		if (!u) {
			fprintf(stderr, "beat-hid: %s: no such key\n", tok);
			return 2;
		}
	}
	if (!u) {
		fprintf(stderr, "beat-hid: %s: no key\n", spec);
		return 2;
	}
	return tap(mods, u);
}

static int put(const char *file, const char *s)
{
	int fd = open(file, O_WRONLY);

	if (fd < 0 || write(fd, s, strlen(s)) < 0) {
		int e = errno;
		if (fd >= 0)
			close(fd);
		errno = e;
		return fail(file);
	}
	close(fd);
	return 0;
}

static int status(int wait_s)
{
	char st[96];
	FILE *f;

	for (int i = 0;; i++) {
		if (!(f = fopen(LINK "usb_kbd", "r")) || !fgets(st, sizeof(st), f)) {
			if (f)
				fclose(f);
			return fail("usb_kbd");
		}
		fclose(f);
		if (strncmp(st, "waiting", 7) || i >= wait_s * 10)
			break;
		usleep(100000);
	}
	if (!strncmp(st, "waiting", 7))
		printf("%s  (S1 on ED and the cable in a computer: then connected)\n", strtok(st, "\n"));
	else
		fputs(st, stdout);
	return 0;
}

/* the board keyboard's key codes (beat-link) -> HID usages */
static const unsigned short s_live_map[][2] = {
	{ KEY_A, 0x04 }, { KEY_B, 0x05 }, { KEY_C, 0x06 }, { KEY_D, 0x07 }, { KEY_E, 0x08 }, { KEY_F, 0x09 },
	{ KEY_G, 0x0a }, { KEY_H, 0x0b }, { KEY_I, 0x0c }, { KEY_J, 0x0d }, { KEY_K, 0x0e }, { KEY_L, 0x0f },
	{ KEY_M, 0x10 }, { KEY_N, 0x11 }, { KEY_O, 0x12 }, { KEY_P, 0x13 }, { KEY_Q, 0x14 }, { KEY_R, 0x15 },
	{ KEY_S, 0x16 }, { KEY_T, 0x17 }, { KEY_U, 0x18 }, { KEY_V, 0x19 }, { KEY_W, 0x1a }, { KEY_X, 0x1b },
	{ KEY_Y, 0x1c }, { KEY_Z, 0x1d }, { KEY_1, 0x1e }, { KEY_2, 0x1f }, { KEY_3, 0x20 }, { KEY_4, 0x21 },
	{ KEY_5, 0x22 }, { KEY_6, 0x23 }, { KEY_7, 0x24 }, { KEY_8, 0x25 }, { KEY_9, 0x26 }, { KEY_0, 0x27 },
	{ KEY_ENTER, 0x28 }, { KEY_ESC, 0x29 }, { KEY_BACKSPACE, 0x2a }, { KEY_TAB, 0x2b }, { KEY_SPACE, 0x2c },
	{ KEY_MINUS, 0x2d }, { KEY_EQUAL, 0x2e }, { KEY_LEFTBRACE, 0x2f }, { KEY_RIGHTBRACE, 0x30 },
	{ KEY_BACKSLASH, 0x31 }, { KEY_SEMICOLON, 0x33 }, { KEY_APOSTROPHE, 0x34 }, { KEY_GRAVE, 0x35 },
	{ KEY_COMMA, 0x36 }, { KEY_DOT, 0x37 }, { KEY_SLASH, 0x38 }, { KEY_HOME, 0x4a }, { KEY_PAGEUP, 0x4b },
	{ KEY_DELETE, 0x4c }, { KEY_END, 0x4d }, { KEY_PAGEDOWN, 0x4e }, { KEY_RIGHT, 0x4f }, { KEY_LEFT, 0x50 },
	{ KEY_DOWN, 0x51 }, { KEY_UP, 0x52 },
};

/* the board keyboard's input device */
static int open_board_keys(void)
{
	for (int i = 0; i < 16; i++) {
		char path[32], name[64] = "";
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && !strcmp(name, "Beatnux keyboard"))
			return fd;
		close(fd);
	}
	return -1;
}

/* The board's keys, as they are pressed, to the computer.  The board's
 * console doesn't get them meanwhile (the device is grabbed).  A held key
 * repeats there as here (each repeat is one more tap). */
static int live(int alt_is_cmd)
{
	int in = open_board_keys(), mods = 0, warned = 0;
	struct input_event ev;

	if (in < 0) {
		fprintf(stderr, "beat-hid: the board keyboard's input device isn't there\n");
		return 1;
	}
	if (ioctl(in, EVIOCGRAB, 1) < 0) {
		fprintf(stderr, "beat-hid: the board keyboard is busy (%s)\n", strerror(errno));
		return 1;
	}
	printf("live: what you type here goes to the computer%s; Ctrl+Alt+Esc ends\n",
	       alt_is_cmd ? " (Alt is Command)" : "");
	fflush(stdout);
	while (read(in, &ev, sizeof(ev)) == sizeof(ev)) {
		int m = 0;
		if (ev.type != EV_KEY)
			continue;
		if (ev.code == KEY_LEFTSHIFT)
			m = SHIFT;
		else if (ev.code == KEY_LEFTCTRL)
			m = CTRL;
		else if (ev.code == KEY_LEFTALT)
			m = ALT;
		if (m) {
			mods = ev.value ? mods | m : mods & ~m;
			continue;
		}
		if (!ev.value)
			continue;	/* releases: each press is sent as a whole tap */
		if (ev.code == KEY_ESC && (mods & (CTRL | ALT)) == (CTRL | ALT))
			break;
		unsigned char u = 0;
		for (unsigned i = 0; i < sizeof(s_live_map) / sizeof(s_live_map[0]); i++)
			if (s_live_map[i][0] == ev.code)
				u = s_live_map[i][1];
		if (!u)
			continue;
		unsigned char t[2] = { (alt_is_cmd && (mods & ALT)) ? (mods & ~ALT) | GUI : mods, u };
		if (write(s_fd, t, 2) == 2) {
			warned = 0;
		} else if (!warned) {
			warned = 1;
			if (errno == ENOTCONN)
				printf("live: no computer has the keyboard: keys are left out (S1 on ED, the cable in)\n");
			else
				printf("live: %s\n", strerror(errno));
			fflush(stdout);
		}
	}
	ioctl(in, EVIOCGRAB, 0);
	close(in);
	printf("live: ended\n");
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: beat-hid on | off | status | live [cmd] | type [TEXT...] | key KEY...\n"
			"  KEY: enter esc tab backspace delete space up down left right home end pageup\n"
			"       pagedown insert capslock f1..f12 a-z 0-9, with ctrl+ shift+ alt+ gui+\n");
	return 2;
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return usage();
	const char *c = argv[1];
	if (!strcmp(c, "on")) {
		if (put(LINK "usb_kbd", "on"))
			return 1;
		return status(2);
	}
	if (!strcmp(c, "off"))
		return put(LINK "usb_kbd", "off") || status(0);
	if (!strcmp(c, "status"))
		return status(0);
	if (strcmp(c, "type") && strcmp(c, "key") && strcmp(c, "live"))
		return usage();
	if ((s_fd = open(LINK "usb_kbd_taps", O_WRONLY)) < 0)
		return fail("usb_kbd_taps");
	if (!strcmp(c, "live")) {
		if (argc > 3 || (argc == 3 && strcmp(argv[2], "cmd")))
			return usage();
		return live(argc == 3);
	}
	int r = 0;
	if (!strcmp(c, "key")) {
		if (argc < 3)
			return usage();
		for (int i = 2; i < argc && !r; i++)
			r = key(argv[i]);
	} else if (argc > 2) {
		for (int i = 2; i < argc && !r; i++)
			r = type_text(argv[i]) || (i + 1 < argc && type_text(" "));
	} else {
		char line[512];
		while (!r && fgets(line, sizeof(line), stdin))
			r = type_text(line);
	}
	if (!r)
		r = flush_taps();
	if (s_skipped)
		fprintf(stderr, "beat-hid: %lu character%s not on a US keyboard, left out\n", s_skipped,
			s_skipped == 1 ? "" : "s");
	return r;
}
