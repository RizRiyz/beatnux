/* beat-hart0 M3: the virtio-blk disks Linux sees.
 *
 * Linux drives standard virtio-mmio devices; OpenSBI keeps their registers in
 * the link (include/beat_link.h) and rings us on QueueNotify and Status
 * writes.  We are the device: read the split virtqueues in Linux's RAM, do the
 * I/O, post the used entries, interrupt Linux (to_linux bit 8 + n).
 *
 *   vda  the root: /sd/beat-linux/root.img if the card has one, otherwise the
 *        flash "rootfs" partition (squashfs, read-only); the flash also when
 *        root.img is the same build (much faster than the card)
 *   vdb  data: /sd/beat-linux/data.img, if present
 *   (device 7) a USB storage device on the USB host (usbh.c): always there,
 *        capacity 0 until one comes; its id is "usb" (/sys/block/vd?/serial)
 *
 * (The flash "data" partition is not a disk: Linux gets it raw, flash.c.)
 *
 * Linux can ask for the root to be installed on the card (beat-install sd):
 * the flash root is copied to root.img.new (put in place of root.img at the
 * next boot, so the running root is never written) and an empty data.img is
 * made if there is none.
 *
 * An image on the card is read and written by sector: its cluster runs are
 * looked up once (FatFs's fast-seek map), so a request near the end of a big
 * image does not walk the FAT from the start (that cost up to 80 ms per read).
 *
 * The flash root is read through one mapping made before hart 1 starts
 * (remapping would disturb the cache Linux runs behind).
 * Requests complete in order, so the used index is also our position in the
 * avail ring: no state of ours to lose when Linux resets a device. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "board.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "ff.h"
#include "diskio_impl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "link.h"
#include "bt.h"
#include "io.h"
#include "net.h"
#include "usbh.h"
#include "virtio.h"
#include "vring.h"

static const char *TAG = "virtio";

#ifndef BEAT_DEBUG_VIRTIO
#define BEAT_DEBUG_VIRTIO 0
#endif
#if BEAT_DEBUG_VIRTIO	/* hart 1 owns UART0: these lines mix with its console */
#include "esp_rom_sys.h"
#define VDBG(...) esp_rom_printf(__VA_ARGS__)
#else
#define VDBG(...) do { } while (0)
#endif
static struct beat_link *const L = (struct beat_link *)BEAT_SHARED_ADDR;

#define VIRTIO_ID_BLOCK		2
#define BLK_F_SEG_MAX		(1u << 2)
#define BLK_F_RO		(1u << 5)
#define BLK_F_FLUSH		(1u << 9)
#define BLK_F_TOPOLOGY		(1u << 10)
#define OPT_IO_SECTORS		128	/* 64 KiB: see blk_publish */
#define BLK_T_IN		0
#define BLK_T_OUT		1
#define BLK_T_FLUSH		4
#define BLK_T_GET_ID		8
#define BLK_S_OK		0
#define BLK_S_IOERR		1
#define BLK_S_UNSUPP		2
#define SEGS		(VQ_NUM)	/* most descriptors in one request */
#define BOUNCE		(32 * 1024)	/* SD transfers go through internal RAM in runs this long */

struct seg {			/* one descriptor of a request, in Linux's RAM */
	uint8_t *p;
	uint32_t len;
	bool w;
};

#define EXTENTS		32		/* cluster runs an SD image may have for sector I/O */

struct extent {
	uint32_t sectors;		/* 512-byte sectors in this run */
	LBA_t lba;			/* its first sector on the card */
};

struct disk {
	char id[20];			/* VIRTIO_BLK_T_GET_ID */
	const uint8_t *map;		/* flash, mapped read-only */
	int fd;				/* SD image through the file system (a fragmented one) */
	int next;			/* SD image by sector: extents in ext[] (0: not mapped) */
	char name[12];			/* SD image: its file in /beat-linux */
	BYTE pdrv;			/* ... on this FatFs drive */
	struct extent ext[EXTENTS];
	uint64_t sectors;
	bool ro;
	bool usb;			/* the USB host's storage device (usbh.c) */
};

static struct disk s_disk[BEAT_VIRTIO_MAX];
static const uint8_t *s_flash_root;	/* the squashfs in the flash, mapped */
static uint32_t s_flash_root_len;	/* its length (squashfs bytes_used, 4 KiB rounded) */
static const char *s_sd;		/* the card's mount point, NULL without one */
static uint8_t *s_bounce;
static TaskHandle_t s_task;

static int disk_rw(struct disk *d, bool write, uint64_t sector, uint8_t *buf, uint32_t len)
{
	if (len % 512 || sector > d->sectors || len / 512 > d->sectors - sector)
		return BLK_S_IOERR;
	off_t off = (off_t)(sector * 512);
	if (d->usb)
		return usbh_disk_rw(write, sector, buf, len) ? BLK_S_OK : BLK_S_IOERR;
	if (d->map) {
		if (write)
			return BLK_S_IOERR;
		memcpy(buf, d->map + off, len);
		return BLK_S_OK;
	}
	if (write && d->ro)
		return BLK_S_IOERR;
	if (d->next) {
		uint32_t s = (uint32_t)sector;
		int e = 0;
		while (len) {
			while (e < d->next && s >= d->ext[e].sectors) {
				s -= d->ext[e].sectors;
				e++;
			}
			if (e == d->next)
				return BLK_S_IOERR;
			uint32_t n = len / 512;
			if (n > BOUNCE / 512)
				n = BOUNCE / 512;
			if (n > d->ext[e].sectors - s)
				n = d->ext[e].sectors - s;
			LBA_t lba = d->ext[e].lba + s;
			if (write) {
				memcpy(s_bounce, buf, n * 512);
				if (ff_disk_write(d->pdrv, s_bounce, lba, n) != RES_OK)
					return BLK_S_IOERR;
			} else {
				if (ff_disk_read(d->pdrv, s_bounce, lba, n) != RES_OK)
					return BLK_S_IOERR;
				memcpy(buf, s_bounce, n * 512);
			}
			buf += n * 512;
			len -= n * 512;
			s += n;
		}
		return BLK_S_OK;
	}
	while (len) {
		uint32_t n = len < BOUNCE ? len : BOUNCE;
		if (write) {
			memcpy(s_bounce, buf, n);
			if (pwrite(d->fd, s_bounce, n, off) != (ssize_t)n)
				return BLK_S_IOERR;
		} else {
			if (pread(d->fd, s_bounce, n, off) != (ssize_t)n)
				return BLK_S_IOERR;
			memcpy(buf, s_bounce, n);
		}
		buf += n;
		off += n;
		len -= n;
	}
	return BLK_S_OK;
}

/* One run of the card's sectors, by extent: false if outside the image */
static bool sd_run(struct disk *d, bool write, uint32_t s, uint8_t *buf, uint32_t n)
{
	if (d->usb)		/* the USB storage device: one long command, not one per page */
		return usbh_disk_rw(write, s, buf, n * 512);
	while (n) {
		int e = 0;
		uint32_t r = s;
		while (e < d->next && r >= d->ext[e].sectors) {
			r -= d->ext[e].sectors;
			e++;
		}
		if (e == d->next)
			return false;
		uint32_t k = n < d->ext[e].sectors - r ? n : d->ext[e].sectors - r;
		DRESULT res = write ? ff_disk_write(d->pdrv, buf, d->ext[e].lba + r, k)
				    : ff_disk_read(d->pdrv, buf, d->ext[e].lba + r, k);
		if (res != RES_OK)
			return false;
		buf += k * 512;
		s += k;
		n -= k;
	}
	return true;
}

/* A request's data, sectors sector.. in a row, gathered from (or scattered
 * to) its segments through the bounce buffer. */
static int sd_request(struct disk *d, bool write, uint64_t sector, struct seg *sg, unsigned nseg)
{
	uint32_t total = 0;

	for (unsigned k = 0; k < nseg; k++)
		total += sg[k].len;
	if (sector > d->sectors || total / 512 > d->sectors - sector || (write && d->ro))
		return BLK_S_IOERR;
	unsigned k = 0;
	uint32_t koff = 0;
	uint32_t s = (uint32_t)sector;
	while (total) {
		uint32_t n = total < BOUNCE ? total : BOUNCE;
		if (!write && !sd_run(d, false, s, s_bounce, n / 512))
			return BLK_S_IOERR;
		for (uint32_t done = 0; done < n;) {	/* bounce <-> segments */
			uint32_t c = sg[k].len - koff < n - done ? sg[k].len - koff : n - done;
			if (write)
				memcpy(s_bounce + done, sg[k].p + koff, c);
			else
				memcpy(sg[k].p + koff, s_bounce + done, c);
			done += c;
			koff += c;
			if (koff == sg[k].len) {
				k++;
				koff = 0;
			}
		}
		if (write && !sd_run(d, true, s, s_bounce, n / 512))
			return BLK_S_IOERR;
		s += n / 512;
		total -= n;
	}
	return BLK_S_OK;
}

/* One request: header (device-readable), data, status byte (device-writable).
 * Returns the bytes written into Linux's buffers. */
static uint32_t blk_request(struct disk *d, const struct vdesc *desc, unsigned num, uint16_t head)
{
	struct seg seg[SEGS];
	unsigned ns = 0;

	bool bad = false;

	for (uint16_t i = head;; i = desc[i].next) {
		if (i >= num || ns == SEGS) {
			bad = true;
			break;
		}
		seg[ns].p = ram(desc[i].addr, desc[i].len);
		seg[ns].len = desc[i].len;
		seg[ns].w = desc[i].flags & DESC_F_WRITE;
		bad |= !seg[ns].p;
		ns++;
		if (!(desc[i].flags & DESC_F_NEXT))
			break;
	}
	/* a request we can't serve still gets its status, if it has one */
	if (ns < 2 || !seg[ns - 1].p || !seg[ns - 1].w || !seg[ns - 1].len)
		return 0;
	if (bad || !seg[0].p || seg[0].w || seg[0].len < 16) {
		seg[ns - 1].p[seg[ns - 1].len - 1] = BLK_S_IOERR;
		return 1;
	}

	uint32_t type, written = 0;
	uint64_t sector;
	memcpy(&type, seg[0].p, 4);
	memcpy(&sector, seg[0].p + 8, 8);
	uint8_t st = BLK_S_OK;
	unsigned last = ns - 1; /* data: seg[1 .. last - 1]; status: seg[last]'s final byte */
	uint8_t *status = seg[last].p + seg[last].len - 1;

	switch (type) {
	case BLK_T_IN:
	case BLK_T_OUT: {
		bool in = type == BLK_T_IN;
		for (unsigned k = 1; k < last; k++)
			if (seg[k].w != in || seg[k].len % 512)
				st = BLK_S_IOERR;
		if (st != BLK_S_OK)
			break;
		if (d->next || d->usb) {
			/* the sectors are consecutive: a few long card commands
			 * through the bounce buffer, not one per page */
			st = sd_request(d, !in, sector, &seg[1], last - 1);
		} else {
			for (unsigned k = 1; k < last && st == BLK_S_OK; k++) {
				st = disk_rw(d, !in, sector, seg[k].p, seg[k].len);
				sector += seg[k].len / 512;
			}
		}
		if (in && st == BLK_S_OK)
			for (unsigned k = 1; k < last; k++)
				written += seg[k].len;
		break;
	}
	case BLK_T_FLUSH:
		if (d->usb) {
			if (!usbh_disk_sync())
				st = BLK_S_IOERR;
		} else if (d->next && ff_disk_ioctl(d->pdrv, CTRL_SYNC, NULL) != RES_OK)
			st = BLK_S_IOERR;
		else if (d->fd >= 0 && fsync(d->fd))
			st = BLK_S_IOERR;
		break;
	case BLK_T_GET_ID:
		if (last > 1 && seg[1].w) {
			uint32_t n = seg[1].len < sizeof(d->id) ? seg[1].len : sizeof(d->id);
			memcpy(seg[1].p, d->id, n);
			written += n;
		}
		break;
	default:
		st = BLK_S_UNSUPP;
	}
	*status = st;
	return written + 1;
}

/* Serve one queue until Linux's avail index; true if anything was used.  A
 * disk on the card (SPI, ~1.6 MB/s: a 128 KiB read takes 80 ms) gets one
 * request per round, *more set if it has others: the flash root, the
 * network and Bluetooth are served in between, not after all of them. */
static bool serve_queue(struct disk *d, struct beat_vq *q, bool *more)
{
	unsigned num = q->num;
	if (!q->ready || !num || num > VQ_NUM)
		return false;
	const struct vdesc *desc = ram(q->desc[0], num * sizeof(struct vdesc));
	volatile uint16_t *avail = ram(q->avail[0], 4 + 2 * num);
	volatile uint16_t *used = ram(q->used[0], 4 + sizeof(struct vused) * num);
	if (!desc || !avail || !used)
		return false;
	struct vused *ue = (struct vused *)(used + 2);
	bool any = false;

	for (;;) {
		uint16_t pos = used[1];
		if (avail[1] == pos)
			break;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t head = avail[2 + pos % num];
		ue[pos % num].id = head;
		ue[pos % num].len = blk_request(d, desc, num, head);
		VDBG("[h0 req %u head %u len %u]\n", pos, head, (unsigned)ue[pos % num].len);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		used[1] = pos + 1;
		any = true;
		if (!d->map && avail[1] != used[1]) {
			*more = true;
			break;
		}
	}
	return any;
}

#define DATA_IMG_MB	64

/* Write name as name.part, sync it, then make it name.new: a reset during the
 * copy leaves only a .part, which nothing uses.  promote() puts a .new in place. */
static int install_file(const char *dir, const char *name, const uint8_t *src, uint32_t len)
{
	char part[64], staged[64];

	snprintf(part, sizeof(part), "%s/%s.part", dir, name);
	snprintf(staged, sizeof(staged), "%s/%s.new", dir, name);
	L->install_step = BEAT_STEP_OPEN;
	int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -errno;
	L->install_step = BEAT_STEP_WRITE;
	for (uint32_t off = 0; off < len; off += BOUNCE) {
		uint32_t n = len - off < BOUNCE ? len - off : BOUNCE;
		memcpy(s_bounce, src + off, n);
		if (write(fd, s_bounce, n) != (ssize_t)n) {
			int e = -errno;
			close(fd);
			unlink(part);
			return e ? e : -EIO;
		}
		L->install_kb = (off + n) / 1024;
	}
	L->install_step = BEAT_STEP_SYNC;
	if (fsync(fd) || close(fd)) {
		unlink(part);
		return -EIO;
	}
	L->install_step = BEAT_STEP_RENAME;
	unlink(staged);
	return rename(part, staged) ? -errno : 0;
}

/* name.new (a finished install) replaces name; false if there was none */
static bool promote(const char *dir, const char *name)
{
	char staged[64], path[64];
	struct stat sb;

	snprintf(staged, sizeof(staged), "%s/%s.new", dir, name);
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (stat(staged, &sb))
		return false;
	unlink(path);
	return rename(staged, path) == 0;
}

/* an empty file of mb MiB (the clusters are allocated, not written) */
static int make_image(const char *dir, const char *name, unsigned mb)
{
	char path[64];
	struct stat sb;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	L->install_step = BEAT_STEP_DATA;
	if (!stat(path, &sb))
		return 0;			/* keep what is there */
	int fd = open(path, O_WRONLY | O_CREAT, 0644);
	if (fd < 0)
		return -errno;
	uint8_t z = 0;
	int r = lseek(fd, (off_t)mb * 1024 * 1024 - 1, SEEK_SET) < 0 || write(fd, &z, 1) != 1 ? -EIO : 0;
	if (close(fd))
		r = -EIO;
	if (r)
		unlink(path);
	return r;
}

static void install_sd(void)
{
	char dir[48];
	int r;

	L->install_step = BEAT_STEP_CARD;
	if (!s_sd)
		r = -ENODEV;
	else if (!s_flash_root)
		r = -ENOENT;
	else {
		snprintf(dir, sizeof(dir), "%s/beat-linux", s_sd);
		mkdir(dir, 0755);
		L->install_kb = 0;
		/* root.img.new: in place at the next boot (the running root may be root.img) */
		r = install_file(dir, "root.img", s_flash_root, s_flash_root_len);
		if (!r)
			r = make_image(dir, "data.img", DATA_IMG_MB);
	}
	__atomic_store_n(&L->install_state, r ? r : BEAT_INSTALL_DONE, __ATOMIC_RELEASE);
}

static void go_by_sector(struct disk *d);

static void virtio_task(void *arg)
{
	for (int n = 0; n < BEAT_VIRTIO_MAX; n++)
		go_by_sector(&s_disk[n]);
	for (;;) {
#if BEAT_DEBUG_VIRTIO
		if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000))) {
			struct beat_vq *q = &L->vdev[0].vq[0];
			volatile uint16_t *av = ram(q->avail[0], 4), *us = ram(q->used[0], 4);
			VDBG("[h0 %u idle: avail %u used %u isr %x to_linux %x to_hart0 %x db1 %x]\n",
			     (unsigned)esp_log_timestamp(), av ? av[1] : 0xffff, us ? us[1] : 0xffff,
			     (unsigned)L->vdev[0].isr, (unsigned)L->to_linux, (unsigned)L->to_hart0,
			     (unsigned)*(volatile uint32_t *)BEAT_DOORBELL_TO_HART1);
			volatile uint32_t *dbg = (volatile uint32_t *)(BEAT_SHARED_ADDR + 0xf000);
			VDBG("[h0 sbi: db %u ok %u noctx %u prevM %u sie0 %u redirfail %u retry %u tirq %u mepc %x mstatus %x alarms %u a7 %x a6 %x ra %x a0 %x]\n",
			     (unsigned)dbg[0], (unsigned)dbg[1], (unsigned)dbg[2], (unsigned)dbg[3], (unsigned)dbg[4],
			     (unsigned)dbg[5], (unsigned)dbg[6], (unsigned)dbg[7], (unsigned)dbg[8], (unsigned)dbg[9], (unsigned)dbg[10],
			     (unsigned)dbg[11], (unsigned)dbg[12], (unsigned)dbg[13], (unsigned)dbg[14]);
			VDBG("[h0 sbi: ok-ext %u smode-raise %u]\n", (unsigned)dbg[15], (unsigned)dbg[16]);
			volatile uint32_t *st = (volatile uint32_t *)0x20399000;	/* systimer */
			VDBG("[h0 syst conf %x t1 %x:%x t1conf %x ena %x raw %x]\n", (unsigned)st[0],
			     (unsigned)st[0x24 / 4], (unsigned)st[0x28 / 4], (unsigned)st[0x38 / 4],
			     (unsigned)st[0x64 / 4], (unsigned)st[0x68 / 4]);
			continue;
		}
#else
		ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
#endif
		bool more;
		do {
			more = false;
			if (__atomic_exchange_n(&L->install, 0, __ATOMIC_SEQ_CST) == BEAT_INSTALL_SD)
				install_sd();
			for (int n = 0; n < BEAT_VIRTIO_MAX; n++) {
				struct beat_vdev *v = &L->vdev[n];
				if (!v->device_id)
					continue;
				uint32_t bits = __atomic_exchange_n(&v->notify, 0, __ATOMIC_SEQ_CST);
				VDBG("[h0 %u vd%d notify %x status %x isr %x to_linux %x]\n", (unsigned)esp_log_timestamp(), n,
				     (unsigned)bits, (unsigned)v->status, (unsigned)v->isr, (unsigned)L->to_linux);
				bool any = false;
				if (v->device_id == VIRTIO_ID_NET || v->device_id == BEAT_VIRTIO_ID_WLAN)
					any = net_serve(v, bits);
				else if (v->device_id == VIRTIO_ID_BT)
					any = bt_serve(v, bits);
				else if (v->device_id == VIRTIO_ID_GPIO)
					any = gpio_serve(v);
				else if (v->device_id == VIRTIO_ID_I2C)
					any = i2c_serve(v);
				else
					for (int q = 0; q < BEAT_VQ_MAX; q++)
						any |= serve_queue(&s_disk[n], &v->vq[q], &more);
				if (any) {
					__atomic_fetch_or(&v->isr, 1u, __ATOMIC_SEQ_CST); /* used buffer */
					link_ring_linux(BEAT_EV_VDEV(n));
				}
			}
		} while (more);
	}
}

void virtio_kick(void)
{
	if (s_task)
		xTaskNotifyGive(s_task);
}

void IRAM_ATTR virtio_kick_from_isr(BaseType_t *woken)
{
	if (s_task)
		vTaskNotifyGiveFromISR(s_task, woken);
}

static void blk_publish(int n, struct disk *d)
{
	struct beat_vdev *v = &L->vdev[n];

	/* Topology: an optimal I/O size.  Without one Linux takes a virtio disk
	 * for a spinning one and reads ahead twice its largest request (8 MiB):
	 * the first read of the card's root then pulled in all of it (2 s).
	 * Read-ahead is now Linux's default, 128 KiB (twice this). */
	v->features[0] = BLK_F_SEG_MAX | BLK_F_TOPOLOGY | (d->ro ? BLK_F_RO : 0) |
			 ((d->fd >= 0 || d->usb) && !d->ro ? BLK_F_FLUSH : 0);
	v->features[1] = F_HI_VERSION_1;
	v->vq[0].num_max = VQ_NUM;
	uint32_t seg_max = SEGS - 2, opt_io = OPT_IO_SECTORS;
	uint16_t min_io = 1;
	memcpy(&v->config[0], &d->sectors, 8);	/* capacity, 512-byte sectors */
	memcpy(&v->config[12], &seg_max, 4);
	memcpy(&v->config[26], &min_io, 2);	/* topology: exp, offset 0; min, opt in sectors */
	memcpy(&v->config[28], &opt_io, 4);
	__atomic_store_n(&v->device_id, VIRTIO_ID_BLOCK, __ATOMIC_RELEASE);
	ESP_LOGI(TAG, "vd%c: %s, %u KiB%s", 'a' + n, d->id, (unsigned)(d->sectors / 2), d->ro ? ", read-only" : "");
}

/* Look up the cluster runs of /beat-linux/<name> (FatFs's fast-seek map);
 * false if the file has more than EXTENTS of them or the card's sectors are
 * not 512 bytes: it is then read through the file system. */
static bool map_extents(struct disk *d, const char *name)
{
	DWORD tbl[1 + 2 * EXTENTS + 1];
	/* zeroed: ESP-IDF's FatFs allocates the file's sector buffer only if f->buf is NULL */
	FIL *f = calloc(1, sizeof(*f));
	bool ok = false;

	for (int dr = 0; f && dr < FF_VOLUMES; dr++) {
		char path[48];

		snprintf(path, sizeof(path), "%d:/beat-linux/%s", dr, name);
		if (f_open(f, path, FA_READ) != FR_OK)
			continue;
		FATFS *fs = f->obj.fs;
		tbl[0] = sizeof(tbl) / sizeof(tbl[0]);
		f->cltbl = tbl;
		ok = f_lseek(f, CREATE_LINKMAP) == FR_OK;
#if FF_MAX_SS != FF_MIN_SS
		ok = ok && fs->ssize == 512;
#endif
		int n = 0;
		for (int i = 1; ok && tbl[i]; i += 2, n++) {
			d->ext[n].sectors = tbl[i] * fs->csize;
			d->ext[n].lba = fs->database + (LBA_t)(tbl[i + 1] - 2) * fs->csize;
		}
		d->pdrv = fs->pdrv;
		f_close(f);
		ok = ok && n;
		if (ok) {
			d->next = n;
			ESP_LOGI(TAG, "%s: %d cluster run%s, sector I/O", name, n, n == 1 ? "" : "s");
		}
		break;
	}
	free(f);
	return ok;
}

/* an image file on the card; false if there is none */
static bool open_image(struct disk *d, const char *root, const char *name)
{
	char path[64];
	struct stat sb;

	snprintf(path, sizeof(path), "%s/beat-linux/%s", root, name);
	if (stat(path, &sb) || sb.st_size < 512)
		return false;
	d->fd = open(path, O_RDWR);
	d->ro = d->fd < 0;
	if (d->ro)
		d->fd = open(path, O_RDONLY);
	if (d->fd < 0)
		return false;
	d->sectors = (uint64_t)sb.st_size / 512;
	snprintf(d->id, sizeof(d->id), "sd:%s", name);
	snprintf(d->name, sizeof(d->name), "%s", name);
	return true;
}

/* by sector from now on (the file system stays out of the way); the map of a
 * big image takes a walk of its FAT chain, so this runs once hart 1 is going */
static void go_by_sector(struct disk *d)
{
	if (d->fd >= 0 && d->name[0] && map_extents(d, d->name)) {
		close(d->fd);
		d->fd = -1;
	}
}

/* The card's root must be a squashfs compressed like the flash root, which was
 * built with this kernel (its compressor is in the kernel; others may not be). */
static bool root_fits(struct disk *d)
{
	uint8_t sb[512];

	if (!s_flash_root || disk_rw(d, false, 0, sb, sizeof(sb)) != BLK_S_OK)
		return true;		/* nothing to compare with: let Linux decide */
	return !memcmp(sb, "hsqs", 4) && sb[20] == s_flash_root[20] && sb[21] == s_flash_root[21];
}

/* The card's root is the flash root's build (beat-install sd copies it): the
 * same squashfs superblock (its build time, size and table positions).  The
 * flash serves it then, mapped (the card, SPI at 20 MHz, reads ~1.6 MB/s). */
static bool same_as_flash_root(struct disk *d)
{
	uint8_t sb[512];

	return s_flash_root && disk_rw(d, false, 0, sb, sizeof(sb)) == BLK_S_OK && !memcmp(sb, s_flash_root, 96);
}

static void close_image(struct disk *d)
{
	if (d->fd >= 0)
		close(d->fd);
	memset(d, 0, sizeof(*d));
	d->fd = -1;
}

/* The USB storage device came (sectors) or went (0): a new capacity, and a
 * configuration change for Linux (virtio_blk reads the capacity again). */
void virtio_usb_disk(uint64_t sectors)
{
	struct beat_vdev *v = &L->vdev[BEAT_USBH_VDEV];

	s_disk[BEAT_USBH_VDEV].sectors = sectors;
	memcpy(&v->config[0], &sectors, 8);
	__atomic_fetch_add(&v->config_generation, 1, __ATOMIC_SEQ_CST);
	if (v->status & 4) {		/* DRIVER_OK: Linux is listening */
		__atomic_fetch_or(&v->isr, 2u, __ATOMIC_SEQ_CST);	/* configuration change */
		link_ring_linux(BEAT_EV_VDEV(BEAT_USBH_VDEV));
	}
}

void virtio_sync(void)
{
	for (int i = 0; i < BEAT_VIRTIO_MAX; i++) {
		struct disk *d = &s_disk[i];
		if (d->usb && d->sectors)
			usbh_disk_sync();
		else if (d->next)
			ff_disk_ioctl(d->pdrv, CTRL_SYNC, NULL);
		else if (d->fd >= 0)
			fsync(d->fd);
	}
}

/* the flash root (squashfs), mapped once for good: it is never remapped while Linux runs */
static void map_flash_root(void)
{
	const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "rootfs");
	esp_partition_mmap_handle_t h;
	const void *m;

	if (!p || esp_partition_mmap(p, 0, p->size, ESP_PARTITION_MMAP_DATA, &m, &h) != ESP_OK)
		return;
	if (memcmp(m, "hsqs", 4)) {
		ESP_LOGW(TAG, "flash rootfs: no squashfs");
		esp_partition_munmap(h);
		return;
	}
	uint64_t used;
	memcpy(&used, (const uint8_t *)m + 40, 8);	/* bytes_used */
	if (used > p->size)
		used = p->size;
	s_flash_root = m;
	s_flash_root_len = ((uint32_t)used + 4095) & ~4095u;
	if (s_flash_root_len > p->size)
		s_flash_root_len = p->size;
}

static bool use_flash_root(struct disk *d)
{
	if (!s_flash_root)
		return false;
	d->map = s_flash_root;
	d->fd = -1;
	d->ro = true;
	d->sectors = s_flash_root_len / 512;
	snprintf(d->id, sizeof(d->id), "flash:rootfs");
	return true;
}

void virtio_init(void)
{
	for (int n = 0; n < BEAT_VIRTIO_MAX; n++)
		s_disk[n].fd = -1;
#if BEAT_DEBUG_VIRTIO
	memset((void *)(BEAT_SHARED_ADDR + 0xf000), 0, 128);	/* OpenSBI's (BEAT_SBI_DEBUG) counters */
#endif
	s_bounce = heap_caps_malloc(BOUNCE, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);

	/* Mount now, while the flash may still be touched: no first-time speed
	 * test (it would remember its verdict in NVS, a flash write). */
	const char *sd = NULL;
	if (board_sd_present() == 1) {
		board_sd_set_khz(20000);
		sd = board_sd_mount();
		if (!sd) {
			board_sd_set_khz(8000);
			sd = board_sd_mount();
		}
	}
	ESP_LOGI(TAG, "SD card: %s", sd ? "mounted" : board_sd_present() == 0 ? "none" : board_sd_last_error());
	s_sd = sd;
	map_flash_root();

	if (sd) {
		char dir[48];
		snprintf(dir, sizeof(dir), "%s/beat-linux", sd);
		if (promote(dir, "root.img"))
			ESP_LOGI(TAG, "root.img: the new install is in place");
	}
	if (sd && open_image(&s_disk[0], sd, "root.img") && !root_fits(&s_disk[0])) {
		ESP_LOGW(TAG, "root.img: not a squashfs this kernel reads (another build?): the flash root boots");
		close_image(&s_disk[0]);
	} else if (s_disk[0].sectors && same_as_flash_root(&s_disk[0])) {
		ESP_LOGI(TAG, "root.img: the flash root's build: served from the flash");
		close_image(&s_disk[0]);
	}
	if (s_disk[0].sectors || use_flash_root(&s_disk[0]))
		blk_publish(0, &s_disk[0]);
	else
		ESP_LOGW(TAG, "no root disk");
	if (sd && open_image(&s_disk[1], sd, "data.img"))
		blk_publish(1, &s_disk[1]);

	struct disk *u = &s_disk[BEAT_USBH_VDEV];
	u->usb = true;
	snprintf(u->id, sizeof(u->id), "usb");
	blk_publish(BEAT_USBH_VDEV, u);

	net_publish(&L->vdev[NET_VDEV], &L->vdev[AP_VDEV]);
	bt_publish(&L->vdev[BT_VDEV]);
	io_publish(&L->vdev[GPIO_VDEV], &L->vdev[I2C_VDEV]);

	xTaskCreate(virtio_task, "virtio", 6144, NULL, 11, &s_task); /* FAT + VFS calls need the room */
}
