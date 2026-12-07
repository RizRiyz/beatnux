/* beat-usb: the chip's own USB port as a USB host (hart 0 runs it, through
 * the link: usb_host, usb_devices).  Slide switch S1 on "ED" (the serial
 * console is off the port then).  The board can't power the port: plug in a
 * powered hub, or a device with its own power.
 *
 *   beat-usb on        the host, and a watcher that mounts a USB stick at
 *                      /media/usb when one comes (FAT, exFAT or ext4; the
 *                      first partition, or the whole disk)
 *   beat-usb on fs     the same, the port at full/low speed only
 *   beat-usb off       unmount the stick, stop the watcher and the host
 *   beat-usb status    off / on (devices on the port), and what is plugged in
 *
 * Keyboards and mice need nothing more: a keyboard types on the screen's
 * console, a mouse is a /dev/input event device.  The USB port is a keyboard
 * for a computer (beat-hid) or a host, not both. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>

#define LINK "/sys/bus/platform/devices/50e00000.beat-link/"
#define PIDFILE "/tmp/beat-usb.pid"
#define MNT "/media/usb"

static int put(const char *file, const char *s)
{
	int fd = open(file, O_WRONLY);
	int ok = fd >= 0 && write(fd, s, strlen(s)) == (ssize_t)strlen(s);

	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

static int get(const char *file, char *buf, size_t n)
{
	int fd = open(file, O_RDONLY);
	ssize_t r = fd >= 0 ? read(fd, buf, n - 1) : -1;

	if (fd >= 0)
		close(fd);
	buf[r > 0 ? r : 0] = 0;
	return r < 0 ? -1 : 0;
}

/* the virtio disk hart 0 calls "usb" (/sys/block/vd?/serial): its name */
static int find_disk(char *name, size_t n)
{
	DIR *d = opendir("/sys/block");
	struct dirent *e;
	int found = -1;

	while (d && (e = readdir(d))) {
		char path[300], serial[32];
		if (strncmp(e->d_name, "vd", 2))
			continue;
		snprintf(path, sizeof(path), "/sys/block/%s/serial", e->d_name);
		if (!get(path, serial, sizeof(serial)) && !strncmp(serial, "usb", 3) &&
		    (serial[3] == 0 || serial[3] == '\n')) {
			snprintf(name, n, "%s", e->d_name);
			found = 0;
			break;
		}
	}
	if (d)
		closedir(d);
	return found;
}

static long long disk_size(const char *disk)
{
	char path[64], v[32];

	snprintf(path, sizeof(path), "/sys/block/%s/size", disk);
	return get(path, v, sizeof(v)) ? -1 : atoll(v);
}

static void reread(const char *disk)
{
	char dev[32];
	snprintf(dev, sizeof(dev), "/dev/%s", disk);
	int fd = open(dev, O_RDONLY);
	if (fd >= 0) {
		ioctl(fd, BLKRRPART);
		close(fd);
	}
}

static int mounted(void)
{
	char line[512];
	FILE *f = fopen("/proc/mounts", "r");
	int m = 0;

	while (f && fgets(line, sizeof(line), f))
		if (strstr(line, " " MNT " "))
			m = 1;
	if (f)
		fclose(f);
	return m;
}

static void mount_disk(const char *disk)
{
	static const char *const fs[] = { "vfat", "exfat", "ext4" };
	char dev[48], part[64];
	struct stat sb;

	/* virtio_blk learns the new size on its own work item: give it a moment */
	for (int i = 0; i < 40 && disk_size(disk) <= 0; i++)
		usleep(50000);
	if (disk_size(disk) <= 0)
		return;
	reread(disk);
	snprintf(part, sizeof(part), "/sys/block/%s/%s1", disk, disk);
	for (int i = 0; i < 20 && stat(part, &sb); i++)
		usleep(50000);
	snprintf(dev, sizeof(dev), stat(part, &sb) ? "/dev/%s" : "/dev/%s1", disk);
	for (int i = 0; i < 20 && stat(dev, &sb); i++)	/* devtmpfs makes the node */
		usleep(50000);
	mkdir("/media", 0755);
	mkdir(MNT, 0755);
	for (unsigned i = 0; i < sizeof(fs) / sizeof(fs[0]); i++)
		if (!mount(dev, MNT, fs[i], MS_NOATIME, NULL)) {
			printf("beat-usb: %s (%s) on " MNT "\n", dev, fs[i]);
			return;
		}
	printf("beat-usb: %s: no FAT, exFAT or ext4 file system\n", dev);
}

static void unmount_disk(const char *disk, int lazy)
{
	if (mounted()) {
		if (umount2(MNT, lazy ? MNT_DETACH : 0))
			printf("beat-usb: " MNT ": %s\n", strerror(errno));
		else
			printf("beat-usb: " MNT " unmounted\n");
	}
	if (disk)
		reread(disk);	/* the old partitions go */
}

/* the watcher: usb_devices changes when devices come or go (poll's POLLPRI) */
static void watch(void)
{
	char buf[1024], disk[32];
	int had = 0;
	int fd = open(LINK "usb_devices", O_RDONLY);

	if (fd < 0 || find_disk(disk, sizeof(disk)))
		exit(1);
	for (;;) {
		ssize_t r = pread(fd, buf, sizeof(buf) - 1, 0);
		buf[r > 0 ? r : 0] = 0;
		int has = strstr(buf, "disk ") != NULL;
		if (has && !had)
			mount_disk(disk);
		else if (!has && had)
			unmount_disk(disk, 1);	/* pulled out: what was open is lost */
		had = has;
		struct pollfd p = { .fd = fd, .events = POLLPRI | POLLERR };
		if (poll(&p, 1, -1) < 0 && errno != EINTR)
			exit(1);
	}
}

static pid_t watcher(void)
{
	char v[16];
	pid_t pid;

	if (get(PIDFILE, v, sizeof(v)) || (pid = atoi(v)) <= 0 || kill(pid, 0))
		return 0;
	return pid;
}

static int status(void)
{
	char st[128], devs[1024];

	if (get(LINK "usb_host", st, sizeof(st)))
		return perror("beat-usb: " LINK "usb_host"), 1;
	get(LINK "usb_devices", devs, sizeof(devs));
	printf("%s%s%s", st, devs, mounted() ? "stick on " MNT "\n" : "");
	return 0;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "status";
	char disk[32];

	if (!strcmp(cmd, "on")) {
		int fs = argc > 2 && !strcmp(argv[2], "fs");
		if (put(LINK "usb_host", fs ? "on fs" : "on"))
			return perror("beat-usb: on"), 1;
		usleep(300000);
		if (!watcher()) {
			pid_t pid = fork();
			if (pid == 0) {
				setsid();
				watch();
			}
			if (pid > 0) {
				FILE *f = fopen(PIDFILE, "w");
				if (f) {
					fprintf(f, "%d\n", pid);
					fclose(f);
				}
			}
		}
		return status();
	}
	if (!strcmp(cmd, "off")) {
		pid_t pid = watcher();
		if (pid)
			kill(pid, SIGTERM);
		unlink(PIDFILE);
		sync();
		unmount_disk(find_disk(disk, sizeof(disk)) ? NULL : disk, 0);
		if (mounted()) {
			fprintf(stderr, "beat-usb: " MNT " is in use: the host stays on (close what uses it)\n");
			return 1;
		}
		if (put(LINK "usb_host", "off"))
			return perror("beat-usb: off"), 1;
		for (int i = 0; i < 50; i++) {	/* hart 0 takes the devices and drivers out */
			char st[128];
			usleep(100000);
			if (!get(LINK "usb_host", st, sizeof(st)) && !strncmp(st, "off", 3))
				break;
		}
		return status();
	}
	if (!strcmp(cmd, "status"))
		return status();
	if (!strcmp(cmd, "watch")) {
		watch();
		return 1;
	}
	fprintf(stderr, "usage: beat-usb on [fs] | off | status\n");
	return 2;
}
