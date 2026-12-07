/* xipbench: the kernel-from-flash trial (2026-12-07; not in the normal build:
 * it needs the trial's hart 0, which mapped the kernel partition and opened it
 * to hart 1, and its /dev/beat-xip).  Times, from that flash window and from
 * PSRAM.  Result: code that misses the instruction cache runs 4x slower from
 * the flash, so the kernel stays in PSRAM.  Tests:
 *   seq   reading 2 MiB word by word (MB/s)
 *   rand  reading one word from 32768 random 64-byte lines in 2 MiB (ns each)
 *   code  running a chain of N functions (chain.bin at BLOB_OFF), for chains
 *         of ~8 KB, ~60 KB and the whole blob (ns per function)
 *   xipbench stress SECONDS: the code test from the flash over and over, the
 *         slowest pass, and a checksum of the blob each pass (run it while
 *         hart 0 writes the flash). */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PART_LEN 0x480000
#define BLOB_OFF 0x440000
#define BLOB_LEN 0x40000
#define SPAN (2u << 20)

typedef unsigned (*fn)(unsigned, unsigned);

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static unsigned seq(const unsigned *p, double *mbs)
{
	unsigned s = 0;
	double t = now();
	for (unsigned i = 0; i < SPAN / 4; i++)
		s += p[i];
	*mbs = SPAN / (now() - t) / 1e6;
	return s;
}

static unsigned rnd(const unsigned char *p, double *ns)
{
	unsigned s = 0, x = 12345;
	double t = now();
	for (int i = 0; i < 32768; i++) {
		x = x * 1103515245u + 12345u;
		s += *(const volatile unsigned *)(p + ((x >> 8) % (SPAN / 64)) * 64);
	}
	*ns = (now() - t) / 32768 * 1e9;
	return s;
}

static double code(fn f, unsigned n, int passes)
{
	unsigned x = 1;
	f(x, n);	/* warm */
	double t = now();
	for (int i = 0; i < passes; i++)
		x = f(x, n);
	if (x == 0xdeadbeef)
		puts("");
	return (now() - t) / passes / n * 1e9;
}

static unsigned sum(const unsigned *p, unsigned len)
{
	unsigned s = 0;
	for (unsigned i = 0; i < len / 4; i++)
		s = s * 31 + p[i];
	return s;
}

int main(int argc, char **argv)
{
	int fd = open("/dev/beat-xip", O_RDONLY);
	if (fd < 0)
		return perror("/dev/beat-xip"), 1;
	unsigned char *fl = mmap(NULL, PART_LEN, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
	if (fl == MAP_FAILED)
		return perror("mmap"), 1;
	unsigned nfn = *(unsigned *)(fl + BLOB_OFF + BLOB_LEN - 8), blen = *(unsigned *)(fl + BLOB_OFF + BLOB_LEN - 4);
	if (nfn == 0 || nfn > 100000 || blen == 0 || blen > BLOB_LEN - 8)
		return fprintf(stderr, "no chain blob at 0x%x\n", BLOB_OFF), 1;
	fn ff = (fn)(fl + BLOB_OFF);

	if (argc > 2 && !strcmp(argv[1], "stress")) {
		unsigned want = sum((unsigned *)(fl + BLOB_OFF), blen), bad = 0, passes = 0;
		double end = now() + atof(argv[2]), worst = 0;
		while (now() < end) {
			double t = now();
			ff(1, nfn);
			t = now() - t;
			if (t > worst)
				worst = t;
			if (sum((unsigned *)(fl + BLOB_OFF), blen) != want)
				bad++;
			passes++;
		}
		printf("stress: %u passes of %u functions, slowest %.2f ms, checksum wrong %u times\n",
		       passes, nfn, worst * 1e3, bad);
		return bad != 0;
	}

	unsigned char *ram = malloc(SPAN);
	unsigned char *rc = mmap(NULL, BLOB_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (!ram || rc == MAP_FAILED)
		return perror("memory"), 1;
	memcpy(ram, fl, SPAN);	/* the same bytes: the kernel image */
	memcpy(rc, fl + BLOB_OFF, blen);
	if (mprotect(rc, BLOB_LEN, PROT_READ | PROT_EXEC))
		return perror("mprotect"), 1;
	__builtin___clear_cache((char *)rc, (char *)rc + blen);
	fn fr = (fn)rc;

	double a, b;
	unsigned s1 = seq((unsigned *)fl, &a), s2 = seq((unsigned *)ram, &b);
	printf("%-28s %10s %10s %7s\n", "", "flash", "PSRAM", "ratio");
	printf("%-28s %10.1f %10.1f %7.2f%s\n", "seq read 2 MiB (MB/s)", a, b, b / a, s1 == s2 ? "" : "  (data differ!)");
	rnd(fl, &a); rnd(ram, &b);
	printf("%-28s %10.0f %10.0f %7.2f\n", "random 64 B line (ns)", a, b, a / b);
	unsigned ns[3] = { 64, 512, nfn };
	for (int i = 0; i < 3; i++) {
		char name[48];
		snprintf(name, sizeof(name), "code %u fn ~%u KB (ns/fn)", ns[i], ns[i] * (blen / nfn) / 1024);
		a = code(ff, ns[i], 200);
		b = code(fr, ns[i], 200);
		printf("%-28s %10.1f %10.1f %7.2f\n", name, a, b, a / b);
	}
	return 0;
}
