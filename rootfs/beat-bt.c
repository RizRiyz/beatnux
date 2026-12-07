/* beat-bt: the board's Bluetooth from the shell, through the kernel's
 * management interface (no bluetoothd needed).  Hart 0 runs the controller;
 * Linux is the host (hci0).
 *
 *   beat-bt status            address, version, settings, name
 *   beat-bt on | off          power hci0 on or off (on: with LE and Secure
 *                             Simple Pairing, and a name if it has none)
 *   beat-bt name NAME         the name others see
 *   beat-bt scan [S] [le|classic]  find devices for S seconds (default 10)
 *   beat-bt visible [S]       discoverable and connectable for S s (default 60)
 *
 * The protocol: BlueZ's doc/mgmt-protocol.rst.  Packets are a little-endian
 * header (code, controller index, parameter length) and the parameters, on a
 * raw Bluetooth socket bound to the control channel. */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define AF_BT		31
#define BTPROTO_HCI	1
#define CH_CONTROL	3		/* HCI_CHANNEL_CONTROL */
#define NO_INDEX	0xffff

enum {	/* commands */
	READ_INFO = 0x0004, SET_POWERED = 0x0005, SET_DISCOVERABLE = 0x0006,
	SET_CONNECTABLE = 0x0007, SET_SSP = 0x000b, SET_LE = 0x000d, SET_NAME = 0x000f,
	START_DISCOVERY = 0x0023, STOP_DISCOVERY = 0x0024,
};
enum { S_SSP = 1 << 6, S_LE = 1 << 9 };	/* settings bits */
enum {	/* events */
	EV_COMPLETE = 0x0001, EV_STATUS = 0x0002, EV_DEVICE_FOUND = 0x0012, EV_DISCOVERING = 0x0013,
};

struct sockaddr_bt_hci {
	unsigned short family, dev, channel;
};

static int s_fd;
static uint16_t s_index;		/* hci0 */
static uint8_t s_buf[1024];

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void send_cmd(uint16_t op, const void *param, uint16_t len)
{
	uint8_t pkt[6 + 260];

	pkt[0] = op, pkt[1] = op >> 8;
	pkt[2] = s_index, pkt[3] = s_index >> 8;
	pkt[4] = len, pkt[5] = len >> 8;
	memcpy(pkt + 6, param, len);
	if (write(s_fd, pkt, 6 + len) < 0) {
		perror("beat-bt: write");
		exit(1);
	}
}

/* The next event within ms (its code, params in s_buf + 6); 0: none in time */
static uint16_t next_event(int ms, uint16_t *len)
{
	struct pollfd p = { s_fd, POLLIN, 0 };

	if (poll(&p, 1, ms) <= 0)
		return 0;
	ssize_t n = read(s_fd, s_buf, sizeof(s_buf));
	if (n < 6)
		return 0;
	*len = le16(s_buf + 4);
	if (*len > n - 6)
		*len = n - 6;
	return le16(s_buf);
}

/* A command and its reply: the status (0 success), return params in s_buf + 9 */
static int cmd(uint16_t op, const void *param, uint16_t len)
{
	long end = now_ms() + 3000;

	send_cmd(op, param, len);
	while (now_ms() < end) {
		uint16_t n, ev = next_event(end - now_ms(), &n);
		if ((ev == EV_COMPLETE || ev == EV_STATUS) && n >= 3 && le16(s_buf + 6) == op)
			return s_buf[8];
	}
	fprintf(stderr, "beat-bt: no reply to command 0x%04x\n", op);
	exit(1);
}

static const char *const settings[] = {
	"powered", "connectable", "fast-connectable", "discoverable", "bondable",
	"link-security", "ssp", "classic", "hs", "le", "advertising", "secure-conn",
};

static int status(void)
{
	if (cmd(READ_INFO, NULL, 0)) {
		fprintf(stderr, "beat-bt: no controller\n");
		return 1;
	}
	const uint8_t *r = s_buf + 9;
	uint32_t cur = le32(r + 13);
	printf("hci0 %02X:%02X:%02X:%02X:%02X:%02X  Bluetooth version 0x%02x  manufacturer %u\n",
	       r[5], r[4], r[3], r[2], r[1], r[0], r[6], le16(r + 7));
	printf("name: %.249s\nsettings:", (const char *)r + 20);
	for (unsigned i = 0; i < sizeof(settings) / sizeof(settings[0]); i++)
		if (cur & 1u << i)
			printf(" %s", settings[i]);
	printf("\n");
	return 0;
}

static int set_name(const char *name)
{
	uint8_t p[260] = { 0 };

	strncpy((char *)p, name, 248);
	strncpy((char *)p + 249, name, 10);
	return cmd(SET_NAME, p, sizeof(p));
}

static int power(uint8_t on)
{
	uint8_t one = 1;

	if (on && !cmd(READ_INFO, NULL, 0)) {
		const uint8_t *r = s_buf + 9;
		uint32_t sup = le32(r + 9), cur = le32(r + 13);
		char name[64];
		snprintf(name, sizeof(name), "%.63s", (const char *)r + 20);
		/* a dual-mode controller starts with LE off (bluetoothd would turn it on) */
		if ((sup & S_LE) && !(cur & S_LE))
			cmd(SET_LE, &one, 1);
		if ((sup & S_SSP) && !(cur & S_SSP))
			cmd(SET_SSP, &one, 1);
		if (!name[0] || !strcmp(name, "UNNAMED_BLUETOOTH_DEVICE")) {
			char host[64] = "beatnux";
			gethostname(host, sizeof(host) - 1);
			set_name(host);
		}
	}
	int st = cmd(SET_POWERED, &on, 1);

	if (st)
		fprintf(stderr, "beat-bt: power %s failed (status 0x%02x)\n", on ? "on" : "off", st);
	return st != 0;
}

/* The name in a device's EIR / advertising data, or "" */
static void eir_name(const uint8_t *p, unsigned n, char *out, unsigned size)
{
	out[0] = 0;
	for (unsigned i = 0; i + 1 < n && p[i];) {
		unsigned l = p[i];
		if (i + 1 + l > n)
			break;
		if (p[i + 1] == 0x09 || (p[i + 1] == 0x08 && !out[0])) {	/* complete / short name */
			unsigned k = l - 1 < size - 1 ? l - 1 : size - 1;
			memcpy(out, p + i + 2, k);
			out[k] = 0;
			for (unsigned j = 0; j < k; j++)
				if (out[j] < 0x20 || out[j] == 0x7f)
					out[j] = '.';
		}
		i += 1 + l;
	}
}

#define SEEN_MAX 128

static int scan(int seconds, uint8_t types)
{
	static uint8_t seen[SEEN_MAX][7];
	unsigned nseen = 0;
	long end = now_ms() + seconds * 1000L;
	static const char *const kind[] = { "classic", "le", "le-random" };

	if (power(1))
		return 1;
	int st = cmd(START_DISCOVERY, &types, 1);
	if (st) {
		fprintf(stderr, "beat-bt: scan failed (status 0x%02x)\n", st);
		return 1;
	}
	while (now_ms() < end) {
		uint16_t n, ev = next_event(end - now_ms(), &n);
		const uint8_t *e = s_buf + 6;
		if (ev == EV_DISCOVERING && n >= 2 && !e[1]) {
			cmd(START_DISCOVERY, &types, 1);	/* one round ended: start another */
			continue;
		}
		if (ev != EV_DEVICE_FOUND || n < 14)
			continue;
		unsigned i;
		for (i = 0; i < nseen && memcmp(seen[i], e, 7); i++)
			;
		if (i < nseen)
			continue;
		if (nseen < SEEN_MAX)
			memcpy(seen[nseen++], e, 7);
		char name[64];
		unsigned elen = le16(e + 12);
		eir_name(e + 14, elen < n - 14u ? elen : n - 14u, name, sizeof(name));
		printf("%-9s %4d dBm  %02X:%02X:%02X:%02X:%02X:%02X  %s\n", e[6] < 3 ? kind[e[6]] : "?",
		       (int8_t)e[7], e[5], e[4], e[3], e[2], e[1], e[0], name);
		fflush(stdout);
	}
	cmd(STOP_DISCOVERY, &types, 1);
	printf("%u device%s\n", nseen, nseen == 1 ? "" : "s");
	return 0;
}

static int visible(int seconds)
{
	uint8_t on = 1, disc[3] = { 1, (uint8_t)seconds, (uint8_t)(seconds >> 8) };
	int st;

	if (power(1))
		return 1;
	if ((st = cmd(SET_CONNECTABLE, &on, 1)) || (st = cmd(SET_DISCOVERABLE, disc, 3))) {
		fprintf(stderr, "beat-bt: visible failed (status 0x%02x)\n", st);
		return 1;
	}
	printf("visible for %d s\n", seconds);
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: beat-bt status | on | off | name NAME | scan [SECONDS] [le|classic] |"
		" visible [SECONDS]\n");
	return 2;
}

int beat_bt_main(int argc, char **argv)
{
	struct sockaddr_bt_hci a = { AF_BT, NO_INDEX, CH_CONTROL };

	if (argc < 2)
		return usage();
	s_fd = socket(AF_BT, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (s_fd < 0 || bind(s_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		fprintf(stderr, "beat-bt: no Bluetooth (%s)\n", strerror(errno));
		return 1;
	}
	s_index = 0;
	const char *c = argv[1];
	int secs = argc > 2 ? atoi(argv[2]) : 0;
	if (!strcmp(c, "status"))
		return status();
	if (!strcmp(c, "on") || !strcmp(c, "off"))
		return power(c[1] == 'n');
	if (!strcmp(c, "scan")) {
		const char *t = argc > 3 ? argv[3] : argc > 2 && secs <= 0 ? argv[2] : "";
		uint8_t types = !strcmp(t, "le") ? 0x06 : !strcmp(t, "classic") ? 0x01 : 0x07;
		return scan(secs > 0 ? secs : 10, types);
	}
	if (!strcmp(c, "name") && argc > 2) {
		int st = set_name(argv[2]);
		if (st)
			fprintf(stderr, "beat-bt: name failed (status 0x%02x)\n", st);
		return st != 0;
	}
	if (!strcmp(c, "visible"))
		return visible(secs > 0 ? secs : 60);
	return usage();
}
