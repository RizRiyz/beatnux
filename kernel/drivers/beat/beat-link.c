// SPDX-License-Identifier: GPL-2.0
/*
 * Beatnux: the link to hart 0 on the ESP32-S31 board (ESP32-S31).
 *
 * Hart 0 runs ESP-IDF and owns the screen (ILI9341) and the keyboard
 * (TCA8418).  We share a pool of PSRAM with it (include/beat_link.h): a frame
 * buffer whose changed rows we hand over, and a ring of key events.  Each side
 * rings the other's doorbell; hart 0's reaches us as the supervisor external
 * interrupt (OpenSBI's "beat" platform turns it into one).
 *
 * It is also the interrupt controller of the virtio-mmio devices hart 0
 * serves (disks, the network): bit 8 + n of the pending word is device n's
 * interrupt, hwirq n in our domain.
 *
 * And it gives the flash's "data" partition to MTD as a NOR flash ("data",
 * mtd0): hart 0 reads, programs and erases it for us, one request at a time
 * through a buffer in the pool.  UBI and UBIFS run on top.
 *
 * The keyboard has layers: Fn gives the
 * symbol printed on a key (Fn+Shift the extra one), Fn tapped twice locks it,
 * Shift tapped twice is Caps Lock, modifiers tapped once apply to the next key,
 * and the loop key held is navigation (W A S D arrows, Q/E Home/End,
 * R/F PgUp/PgDn, Backspace Delete).
 */
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/hid.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/timekeeping.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/rtc.h>
#include <linux/watchdog.h>
#include <linux/workqueue.h>

#include "beat_link.h"
#include "beat.h"

/* ---- the key table: TCA8418 matrix, columns right to left ---- */

enum { KM_NONE, KM_SHIFT, KM_CTRL, KM_ALT, KM_NAV, KM_SYM, KM_COUNT };

struct beat_kdef {
	u16 base;	/* ASCII, or a KEY_* code above 0x100 */
	u8 sym, symshift;	/* Fn, Fn+Shift: ASCII */
	u16 nav;	/* KEY_* with the loop key held */
	u8 mod;
};

#define K(code)		(0x100 | (code))
#define C(b, s, ss, n)	{ b, s, ss, n, KM_NONE }
#define M(m)		{ 0, 0, 0, 0, m }

static const struct beat_kdef beat_keys[4][10] = {
	{ C('p', '@', '~', 0), C('o', '+', '\\', 0), C('i', '-', '|', 0), C('u', '_', '=', 0),
	  C('y', ')', '>', 0), C('t', '(', '<', 0), C('r', '3', '}', KEY_PAGEUP),
	  C('e', '2', '{', KEY_END), C('w', '1', ']', KEY_UP), C('q', '#', '[', KEY_HOME) },
	{ C(K(KEY_BACKSPACE), 0, 0, KEY_DELETE), C('l', '"', 0, 0), C('k', '\'', 0, 0),
	  C('j', ';', 0, 0), C('h', ':', 0, 0), C('g', '/', 0, 0), C('f', '6', 0, KEY_PAGEDOWN),
	  C('d', '5', '`', KEY_RIGHT), C('s', '4', '^', KEY_DOWN), C('a', '*', '&', KEY_LEFT) },
	{ C(K(KEY_ENTER), 0, 0, 0), C(',', '$', 0, 0), C('m', '.', 0, 0), C('n', '!', 0, 0),
	  C('b', '?', 0, 0), C('v', '%', 0, 0), C('c', '9', 0, 0), C('x', '8', 0, 0),
	  C('z', '7', 0, 0), M(KM_SHIFT) },
	/* alt shift ctrl tab space (none) loop Nm Fn esc; Nm alone does nothing */
	{ M(KM_ALT), M(KM_SHIFT), M(KM_CTRL), C(K(KEY_TAB), 0, 0, 0), C(' ', ' ', 0, 0),
	  C(0, 0, 0, 0), M(KM_NAV), C(0, '0', 0, 0), M(KM_SYM), C(K(KEY_ESC), 0, 0, 0) },
};

/* ASCII -> key code on a US layout, and whether it needs Shift */
static const char beat_us_plain[] = "1234567890-=[]\\;',./` ";
static const char beat_us_shift[] = "!@#$%^&*()_+{}|:\"<>?~";
static const u16 beat_us_codes[] = {
	KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0, KEY_MINUS,
	KEY_EQUAL, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_SEMICOLON,
	KEY_APOSTROPHE, KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_GRAVE, KEY_SPACE,
};
static const u16 beat_us_shift_codes[] = {
	KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0, KEY_MINUS,
	KEY_EQUAL, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_SEMICOLON,
	KEY_APOSTROPHE, KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_GRAVE,
};
static const u16 beat_letter_codes[26] = {
	KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
	KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
};

static bool beat_ascii_key(char c, u16 *code, bool *shift)
{
	const char *p;

	if (c >= 'a' && c <= 'z') {
		*code = beat_letter_codes[c - 'a'];
		*shift = false;
		return true;
	}
	p = strchr(beat_us_plain, c);
	if (c && p) {
		*code = beat_us_codes[p - beat_us_plain];
		*shift = false;
		return true;
	}
	p = strchr(beat_us_shift, c);
	if (c && p) {
		*code = beat_us_shift_codes[p - beat_us_shift];
		*shift = true;
		return true;
	}
	return false;
}

#define BEAT_DOUBLE_TAP	msecs_to_jiffies(350)

struct beat {
	struct device *dev;
	struct beat_link *link;		/* the shared pool */
	void __iomem *doorbell;		/* to hart 0 */
	int irq;

	/* keyboard */
	struct input_dev *input;
	u8 held, oneshot;		/* BIT(KM_*) */
	bool used[KM_COUNT];		/* another key went down while it was held */
	unsigned long last_tap[KM_COUNT];
	u8 tapped;			/* BIT(KM_*): tapped once, nothing since (a second tap locks) */
	bool caps, symlock;
	u16 down_code[4][10];		/* what each key sent, for its release */
	u8 down_mods[4][10];		/* BIT(KM_SHIFT/CTRL/ALT) sent with it */

	/* virtio devices' interrupts */
	struct irq_domain *domain;

	/* screen */
	struct fb_info *fb;
	u32 pseudo_palette[16];
	struct delayed_work fb_kick;

	/* raw flash */
	struct mtd_info mtd;
	struct mutex flash_lock;	/* one request in the pool's buffer */
	struct completion flash_done;
	bool flash_dead;		/* hart 0 stopped answering */
	u64 flash_wait_ns;		/* time requests took, seen from here */

	/* watchdog: hart 0 keeps the time (beat_link.h, wdt) */
	struct watchdog_device wdd;
	struct notifier_block panic_nb;

	/* the wall clock */
	struct delayed_work clock_sync;
	struct notifier_block reboot_nb;

	/* USB host (hart 0): its HID interfaces as HID devices here */
	struct work_struct usbh_work;
	struct beat_usbh_dev *usbh[BEAT_USBH_HID];
	unsigned int usbh_gen[BEAT_USBH_HID];
	unsigned int usbh_disk_kb;
	spinlock_t usbh_out_lock;	/* output reports: one writer at a time */

	/* the battery and USB power, measured by hart 0 */
	struct power_supply *bat, *usb;
};

static struct beat *beat_dev;	/* the one link (percpu irq cookie below) */
static DEFINE_PER_CPU(struct beat *, beat_pcpu);

static void beat_ring_hart0(struct beat *b, u32 ev)
{
	atomic_or(ev, (atomic_t *)&b->link->to_hart0);
	writel(1, b->doorbell);
}

/* for beat-wlan (beat.h): the link, NULL until it is up; hart 0's doorbell */
struct beat_link *beat_link_get(void)
{
	struct beat *b = READ_ONCE(beat_dev);

	return b ? b->link : NULL;
}

void beat_link_ring(u32 ev)
{
	struct beat *b = READ_ONCE(beat_dev);

	if (b)
		beat_ring_hart0(b, ev);
}

/* ---- keyboard ---- */

static const u16 beat_mod_code[KM_COUNT] = {
	[KM_SHIFT] = KEY_LEFTSHIFT, [KM_CTRL] = KEY_LEFTCTRL, [KM_ALT] = KEY_LEFTALT,
};

static void beat_mods(struct beat *b, u8 mods, int down)
{
	int m;

	for (m = KM_SHIFT; m <= KM_ALT; m++)
		if (mods & BIT(m))
			input_report_key(b->input, beat_mod_code[m], down);
}

static void beat_key(struct beat *b, int row, int col, bool down)
{
	const struct beat_kdef *k = &beat_keys[row][col];
	u16 code = 0;
	bool shift = false, sym;
	u8 mods, out;
	char c;

	if (k->mod) {
		if (down) {
			b->held |= BIT(k->mod);
			b->used[k->mod] = false;
			return;
		}
		b->held &= ~BIT(k->mod);
		if (b->used[k->mod])
			return;
		/* the loop key tapped alone: the Windows/Command key (Mainframe's home) */
		if (k->mod == KM_NAV) {
			input_report_key(b->input, KEY_LEFTMETA, 1);
			input_sync(b->input);
			input_report_key(b->input, KEY_LEFTMETA, 0);
			input_sync(b->input);
			return;
		}
		/* a tap: twice in a row is a lock (Shift: Caps Lock, Fn: symbols), once the
		 * next key.  "In a row": tapped, no other key since, and within 350 ms (a
		 * zeroed last_tap is no use as "never": jiffies start just below 0) */
		if ((b->tapped & BIT(k->mod)) &&
		    time_before(jiffies, b->last_tap[k->mod] + BEAT_DOUBLE_TAP)) {
			b->tapped &= ~BIT(k->mod);
			b->oneshot &= ~BIT(k->mod);
			if (k->mod == KM_SHIFT)
				b->caps = !b->caps;
			else if (k->mod == KM_SYM)
				b->symlock = !b->symlock;
			return;
		}
		b->last_tap[k->mod] = jiffies;
		b->tapped = BIT(k->mod);	/* (another modifier tapped in between: not "in a row") */
		b->oneshot ^= BIT(k->mod);
		return;
	}

	if (!down) {
		if (b->down_code[row][col]) {
			input_report_key(b->input, b->down_code[row][col], 0);
			beat_mods(b, b->down_mods[row][col], 0);
			input_sync(b->input);
			b->down_code[row][col] = 0;
		}
		return;
	}

	mods = b->held | b->oneshot;
	b->oneshot = 0;
	b->tapped = 0;		/* a key in between: the next tap is a first tap again */
	for (int m = 1; m < KM_COUNT; m++)
		if (b->held & BIT(m))
			b->used[m] = true;

	sym = (mods & BIT(KM_SYM)) || b->symlock;
	c = (mods & BIT(KM_SHIFT)) && k->symshift ? k->symshift : k->sym;
	if ((mods & BIT(KM_NAV)) && k->nav) {
		code = k->nav;
		shift = mods & BIT(KM_SHIFT);
	} else if (sym && c) {
		if (!beat_ascii_key(c, &code, &shift))
			return;
	} else if (sym && k->nav && k->base >= 0x100) {
		code = k->nav;		/* Fn+Backspace: Delete */
	} else if (k->base >= 0x100) {	/* Enter, Tab, Esc work in every layer */
		code = k->base & 0xff;
		shift = mods & BIT(KM_SHIFT);
	} else if (k->base) {
		if (!beat_ascii_key((char)k->base, &code, &shift))
			return;
		if (k->base >= 'a' && k->base <= 'z')
			shift = !!(mods & BIT(KM_SHIFT)) ^ b->caps;
		else
			shift = shift || (mods & BIT(KM_SHIFT));
	} else {
		return;		/* Nm alone */
	}

	out = (mods & (BIT(KM_CTRL) | BIT(KM_ALT))) | (shift ? BIT(KM_SHIFT) : 0);
	beat_mods(b, out, 1);
	input_report_key(b->input, code, 1);
	input_sync(b->input);
	b->down_code[row][col] = code;
	b->down_mods[row][col] = out;
}

static void beat_keys_drain(struct beat *b)
{
	struct beat_link *l = b->link;
	u32 tail = l->key_tail, head = smp_load_acquire(&l->key_head);

	while (tail != head) {
		u32 e = READ_ONCE(l->keys[tail % BEAT_KEYS]);
		int row = BEAT_KEY_ROW(e), col = BEAT_KEY_COL(e);

		if (row < 4 && col < 10)
			beat_key(b, row, col, BEAT_KEY_DOWN(e));
		tail++;
	}
	smp_store_release(&l->key_tail, tail);
}

static int beat_kbd_init(struct beat *b)
{
	struct input_dev *in;
	int r, c, i;

	in = devm_input_allocate_device(b->dev);
	if (!in)
		return -ENOMEM;
	in->name = "Beatnux keyboard";
	in->phys = "beat-link/keys";
	in->id.bustype = BUS_HOST;
	__set_bit(EV_KEY, in->evbit);
	__set_bit(EV_REP, in->evbit);	/* the input core repeats held keys */
	for (i = 0; i < ARRAY_SIZE(beat_letter_codes); i++)
		__set_bit(beat_letter_codes[i], in->keybit);
	for (i = 0; i < ARRAY_SIZE(beat_us_codes); i++)
		__set_bit(beat_us_codes[i], in->keybit);
	for (r = 0; r < 4; r++)
		for (c = 0; c < 10; c++) {
			if (beat_keys[r][c].base >= 0x100)
				__set_bit(beat_keys[r][c].base & 0xff, in->keybit);
			if (beat_keys[r][c].nav)
				__set_bit(beat_keys[r][c].nav, in->keybit);
		}
	__set_bit(KEY_LEFTSHIFT, in->keybit);
	__set_bit(KEY_LEFTCTRL, in->keybit);
	__set_bit(KEY_LEFTALT, in->keybit);
	__set_bit(KEY_LEFTMETA, in->keybit);
	b->input = in;
	return input_register_device(in);
}

/* ---- screen: rows changed -> hart 0 ---- */

static void beat_fb_mark(struct beat *b, unsigned int y0, unsigned int y1)
{
	unsigned int y;

	if (y1 >= BEAT_FB_HEIGHT)
		y1 = BEAT_FB_HEIGHT - 1;
	for (y = y0; y <= y1;) {
		unsigned int w = y / 32, lo = y % 32, hi = min(31u, lo + (y1 - y));
		u32 mask = GENMASK(hi, lo);

		atomic_or(mask, (atomic_t *)&b->link->fb_rows[w]);
		y += hi - lo + 1;
	}
}

static void beat_fb_kick(struct work_struct *work)
{
	struct beat *b = container_of(to_delayed_work(work), struct beat, fb_kick);

	beat_ring_hart0(b, BEAT_EV_FB_DIRTY);
}

/* console drawing: batch for one tick, then one doorbell */
static void beat_fb_damage_area(struct fb_info *info, u32 x, u32 y, u32 w, u32 h)
{
	struct beat *b = info->par;

	if (!h)
		return;
	beat_fb_mark(b, y, y + h - 1);
	schedule_delayed_work(&b->fb_kick, 1);
}

/* write() (Mainframe: one write per update): no batching, hart 0 at once */
static void beat_fb_damage_range(struct fb_info *info, off_t off, size_t len)
{
	struct beat *b = info->par;

	if (!len)
		return;
	beat_fb_mark(b, off / BEAT_FB_STRIDE, (off + len - 1) / BEAT_FB_STRIDE);
	mod_delayed_work(system_wq, &b->fb_kick, 0);
}

FB_GEN_DEFAULT_DEFERRED_SYSMEM_OPS(beat_fb, beat_fb_damage_range, beat_fb_damage_area)

/* pages written through mmap (deferred I/O already waited) */
static void beat_fb_deferred_io(struct fb_info *info, struct list_head *pagereflist)
{
	struct beat *b = info->par;
	struct fb_deferred_io_pageref *ref;

	list_for_each_entry(ref, pagereflist, list)
		beat_fb_mark(b, ref->offset / BEAT_FB_STRIDE,
			     (ref->offset + PAGE_SIZE - 1) / BEAT_FB_STRIDE);
	beat_ring_hart0(b, BEAT_EV_FB_DIRTY);
}

static int beat_fb_setcolreg(unsigned int regno, unsigned int red, unsigned int green,
			     unsigned int blue, unsigned int transp, struct fb_info *info)
{
	u32 *pal = info->pseudo_palette;

	if (regno >= 16)
		return -EINVAL;
	pal[regno] = ((red >> 11) << 11) | ((green >> 10) << 5) | (blue >> 11);
	return 0;
}

static const struct fb_ops beat_fb_ops = {
	.owner		= THIS_MODULE,
	FB_DEFAULT_DEFERRED_OPS(beat_fb),
	.fb_setcolreg	= beat_fb_setcolreg,
};

static struct fb_deferred_io beat_fb_defio = {
	.delay		= HZ / 50,
	.deferred_io	= beat_fb_deferred_io,
};

static int beat_fb_init(struct beat *b, phys_addr_t pool)
{
	struct fb_info *info;
	int ret;

	info = framebuffer_alloc(0, b->dev);
	if (!info)
		return -ENOMEM;
	info->par = b;
	info->fbops = &beat_fb_ops;
	info->screen_buffer = (char *)b->link + BEAT_FB_OFFSET;
	info->pseudo_palette = b->pseudo_palette;
	info->flags = FBINFO_VIRTFB;

	strscpy(info->fix.id, "beat-fb", sizeof(info->fix.id));
	info->fix.smem_start = pool + BEAT_FB_OFFSET;
	info->fix.smem_len = BEAT_FB_STRIDE * BEAT_FB_HEIGHT;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.line_length = BEAT_FB_STRIDE;

	info->var.xres = info->var.xres_virtual = BEAT_FB_WIDTH;
	info->var.yres = info->var.yres_virtual = BEAT_FB_HEIGHT;
	info->var.bits_per_pixel = 16;
	info->var.red = (struct fb_bitfield){ 11, 5, 0 };
	info->var.green = (struct fb_bitfield){ 5, 6, 0 };
	info->var.blue = (struct fb_bitfield){ 0, 5, 0 };
	info->var.activate = FB_ACTIVATE_NOW;
	info->var.width = 58;	/* mm, 2.8" panel */
	info->var.height = 43;

	info->fbdefio = &beat_fb_defio;
	ret = fb_deferred_io_init(info);
	if (ret)
		goto free;
	ret = register_framebuffer(info);
	if (ret)
		goto defio;
	b->fb = info;
	return 0;
defio:
	fb_deferred_io_cleanup(info);
free:
	framebuffer_release(info);
	return ret;
}

/* ---- raw flash: the data partition, for MTD ---- */

/* one request to hart 0; flash_lock held */
static int beat_flash_req(struct beat *b, u32 cmd, u32 addr, u32 len, unsigned int ms)
{
	struct beat_flash *f = &b->link->flash;
	unsigned long left;
	u64 t0;

	if (b->flash_dead)
		return -EIO;
	reinit_completion(&b->flash_done);
	WRITE_ONCE(f->addr, addr);
	WRITE_ONCE(f->len, len);
	smp_store_release(&f->cmd, cmd);	/* the buffer, addr and len first */
	beat_ring_hart0(b, BEAT_EV_FLASH);
	t0 = ktime_get_ns();
	left = wait_for_completion_timeout(&b->flash_done, msecs_to_jiffies(ms));

	b->flash_wait_ns += ktime_get_ns() - t0;
	if (!left) {
		/* it may still touch the buffer: no more requests */
		b->flash_dead = true;
		dev_err(b->dev, "flash: hart 0 did not answer (cmd %u at 0x%x)\n", cmd, addr);
		return -ETIMEDOUT;
	}
	return READ_ONCE(f->result);
}

static int beat_mtd_read(struct mtd_info *mtd, loff_t from, size_t len, size_t *retlen, u_char *buf)
{
	struct beat *b = mtd->priv;
	int ret = 0;

	mutex_lock(&b->flash_lock);
	while (len) {
		u32 n = min_t(size_t, len, BEAT_FLASH_BUF);

		ret = beat_flash_req(b, BEAT_FLASH_READ, from, n, 1000);
		if (ret)
			break;
		memcpy(buf, b->link->flash.buf, n);
		buf += n;
		from += n;
		len -= n;
		*retlen += n;
	}
	mutex_unlock(&b->flash_lock);
	return ret;
}

static int beat_mtd_write(struct mtd_info *mtd, loff_t to, size_t len, size_t *retlen, const u_char *buf)
{
	struct beat *b = mtd->priv;
	int ret = 0;

	mutex_lock(&b->flash_lock);
	while (len) {
		u32 n = min_t(size_t, len, BEAT_FLASH_BUF);

		memcpy(b->link->flash.buf, buf, n);
		/* 16 KiB is 64 pages: ~0.1 s at worst */
		ret = beat_flash_req(b, BEAT_FLASH_WRITE, to, n, 2000);
		if (ret)
			break;
		buf += n;
		to += n;
		len -= n;
		*retlen += n;
	}
	mutex_unlock(&b->flash_lock);
	return ret;
}

static int beat_mtd_erase(struct mtd_info *mtd, struct erase_info *instr)
{
	struct beat *b = mtd->priv;
	u64 addr = instr->addr, end = instr->addr + instr->len;
	int ret = 0;

	mutex_lock(&b->flash_lock);
	/* a block at a time: a 64 KiB erase takes up to ~2 s on these chips */
	for (; addr < end; addr += mtd->erasesize) {
		ret = beat_flash_req(b, BEAT_FLASH_ERASE, addr, mtd->erasesize, 5000);
		if (ret) {
			instr->fail_addr = addr;
			break;
		}
	}
	mutex_unlock(&b->flash_lock);
	return ret;
}

static int beat_mtd_init(struct beat *b)
{
	struct beat_flash *f = &b->link->flash;
	struct mtd_info *mtd = &b->mtd;

	mutex_init(&b->flash_lock);
	init_completion(&b->flash_done);
	if (!READ_ONCE(f->size))
		return 0;	/* hart 0 has no data partition for us */
	mtd->name = "data";
	mtd->type = MTD_NORFLASH;
	mtd->flags = MTD_CAP_NORFLASH;
	mtd->size = f->size;
	mtd->erasesize = f->erasesize;
	mtd->writesize = 1;
	mtd->writebufsize = 256;	/* a flash page: programs never cross one */
	mtd->owner = THIS_MODULE;
	mtd->dev.parent = b->dev;
	mtd->priv = b;
	mtd->_read = beat_mtd_read;
	mtd->_write = beat_mtd_write;
	mtd->_erase = beat_mtd_erase;
	return mtd_device_register(mtd, NULL, 0);
}

static ssize_t flash_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_flash *f = &b->link->flash;

	return sysfs_emit(buf, "size %u erasesize %u reads %u writes %u erases %u busy_ms %u wait_ms %llu%s\n",
			  f->size, f->erasesize, READ_ONCE(f->reads), READ_ONCE(f->writes), READ_ONCE(f->erases),
			  READ_ONCE(f->busy_us) / 1000, div_u64(b->flash_wait_ns, 1000000),
			  b->flash_dead ? " dead" : "");
}
static DEVICE_ATTR_RO(flash);

/* ---- sysfs: frames pushed, keys seen, backlight ---- */

static ssize_t frames_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(b->link->fb_frames));
}
static DEVICE_ATTR_RO(frames);

/* why the last boot ended (hart 0's note): power-on, reboot, panic, watchdog, ... */
static ssize_t last_reset_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char *const names[] = BEAT_RESET_NAMES;
	struct beat *b = dev_get_drvdata(dev);
	u32 r = READ_ONCE(b->link->last_reset);

	return sysfs_emit(buf, "%s\n", r < ARRAY_SIZE(names) ? names[r] : "other");
}
static DEVICE_ATTR_RO(last_reset);

static ssize_t keys_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(b->link->key_head));
}
static DEVICE_ATTR_RO(keys);

static ssize_t backlight_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(b->link->backlight));
}

static ssize_t backlight_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);
	unsigned int pct;
	int ret = kstrtouint(buf, 0, &pct);

	if (ret)
		return ret;
	WRITE_ONCE(b->link->backlight, min(pct, 100u));
	beat_ring_hart0(b, BEAT_EV_BACKLIGHT);
	return count;
}
static DEVICE_ATTR_RW(backlight);

/* install: "sd" asks hart 0 to put the root (and a data disk) on the card */
static ssize_t install_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	int st = READ_ONCE(b->link->install_state);

	static const char *const steps[] = BEAT_STEP_NAMES;
	unsigned int step = READ_ONCE(b->link->install_step);

	if (st < 0)
		return sysfs_emit(buf, "error %d at %s\n", st,
				  step < ARRAY_SIZE(steps) ? steps[step] : "?");
	return sysfs_emit(buf, "%s %u KB\n", st == BEAT_INSTALL_RUNNING ? "running" :
			  st == BEAT_INSTALL_DONE ? "done" : "idle", READ_ONCE(b->link->install_kb));
}

static ssize_t install_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);

	if (!sysfs_streq(buf, "sd"))
		return -EINVAL;
	if (READ_ONCE(b->link->install_state) == BEAT_INSTALL_RUNNING)
		return -EBUSY;
	WRITE_ONCE(b->link->install_state, BEAT_INSTALL_RUNNING);
	WRITE_ONCE(b->link->install, BEAT_INSTALL_SD);
	beat_ring_hart0(b, BEAT_EV_INSTALL);
	return count;
}
static DEVICE_ATTR_RW(install);

/*
 * wifi: the station on hart 0.  Read: "<state> [<rssi> dBm] [<ssid>]" (or
 * "failed, reason N").  Write "scan", "off", "status" (refresh the rssi), or
 * "connect\n<ssid>\n<password>", or "connect-eap\n..." (beat_wifi_eap below)
 * (beat-wifi does this; the password goes to hart 0 through the link, which
 * hart 0 wipes, and is kept nowhere here).
 */
static ssize_t wifi_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_wifi *w = &b->link->wifi;
	static const char *const names[] = BEAT_WIFI_STATE_NAMES;
	unsigned int st = READ_ONCE(w->state);
	char ssid[sizeof(w->ssid)];

	if (st >= ARRAY_SIZE(names))
		return sysfs_emit(buf, "?\n");
	if (st == BEAT_WIFI_FAILED)
		return sysfs_emit(buf, "failed, reason %u\n", READ_ONCE(w->reason));
	if (st != BEAT_WIFI_CONNECTED && st != BEAT_WIFI_CONNECTING)
		return sysfs_emit(buf, "%s\n", names[st]);
	memcpy(ssid, w->ssid, sizeof(ssid));
	ssid[sizeof(ssid) - 1] = 0;
	if (st == BEAT_WIFI_CONNECTING)
		return sysfs_emit(buf, "connecting %s\n", ssid);
	return sysfs_emit(buf, "connected %d dBm %s\n", READ_ONCE(w->rssi), ssid);
}

/* the next line of a request: [*p, end) up to '\n'; copied, NUL-padded, into
 * dst; false if it is longer than dst can hold */
static bool beat_line(const char **p, const char *end, char *dst, size_t size)
{
	const char *nl = memchr(*p, '\n', end - *p);
	size_t n = (nl ? nl : end) - *p;

	if (n >= size)
		return false;
	memset(dst, 0, size);
	memcpy(dst, *p, n);
	*p = nl ? nl + 1 : end;
	return true;
}

/* "connect-eap\n<ssid>\n<method>\n<identity>\n<user>\n<password>\n<domain>",
 * method: peap, ttls (MSCHAPv2 inside), ttls-pap, ttls-chap, ttls-mschap */
static int beat_wifi_eap(struct beat_wifi *w, const char *p, const char *end)
{
	static const struct { const char *name; unsigned int method, phase2; } methods[] = {
		{ "peap", BEAT_EAP_PEAP, 0 },
		{ "ttls", BEAT_EAP_TTLS, BEAT_EAP_P2_MSCHAPV2 },
		{ "ttls-mschapv2", BEAT_EAP_TTLS, BEAT_EAP_P2_MSCHAPV2 },
		{ "ttls-pap", BEAT_EAP_TTLS, BEAT_EAP_P2_PAP },
		{ "ttls-chap", BEAT_EAP_TTLS, BEAT_EAP_P2_CHAP },
		{ "ttls-mschap", BEAT_EAP_TTLS, BEAT_EAP_P2_MSCHAP },
	};
	char method[16];
	unsigned int i;

	if (!beat_line(&p, end, w->ssid, sizeof(w->ssid)) || !w->ssid[0] ||
	    !beat_line(&p, end, method, sizeof(method)) ||
	    !beat_line(&p, end, w->eap_identity, sizeof(w->eap_identity)) ||
	    !beat_line(&p, end, w->eap_user, sizeof(w->eap_user)) || !w->eap_user[0] ||
	    !beat_line(&p, end, w->eap_pass, sizeof(w->eap_pass)) ||
	    !beat_line(&p, end, w->eap_domain, sizeof(w->eap_domain)))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(methods); i++)
		if (!strcmp(method, methods[i].name))
			break;
	if (i == ARRAY_SIZE(methods))
		return -EINVAL;
	w->eap_method = methods[i].method;
	w->eap_phase2 = methods[i].phase2;
	return 0;
}

static ssize_t wifi_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_wifi *w = &b->link->wifi;
	unsigned int cmd;

	if (sysfs_streq(buf, "status")) {	/* hart 0 refreshes rssi */
		beat_ring_hart0(b, BEAT_EV_WIFI);
		return count;
	}
	if (sysfs_streq(buf, "scan")) {
		cmd = BEAT_WIFI_CMD_SCAN;
	} else if (sysfs_streq(buf, "off")) {
		cmd = BEAT_WIFI_CMD_OFF;
	} else if (count > 12 && !strncmp(buf, "connect-eap\n", 12)) {
		int e = beat_wifi_eap(w, buf + 12, buf + count);

		if (e)
			return e;
		cmd = BEAT_WIFI_CMD_CONNECT_EAP;
	} else if (count > 8 && !strncmp(buf, "connect\n", 8)) {
		const char *ssid = buf + 8, *end = buf + count;
		const char *nl = memchr(ssid, '\n', end - ssid);
		const char *pass = nl ? nl + 1 : end;
		size_t sl = (nl ? nl : end) - ssid, pl;
		const char *pe = memchr(pass, '\n', end - pass);

		pl = (pe ? pe : end) - pass;
		if (!sl || sl >= sizeof(w->ssid) || pl >= sizeof(w->pass))
			return -EINVAL;
		memset(w->ssid, 0, sizeof(w->ssid));
		memset(w->pass, 0, sizeof(w->pass));
		memcpy(w->ssid, ssid, sl);
		memcpy(w->pass, pass, pl);
		cmd = BEAT_WIFI_CMD_CONNECT;
	} else {
		return -EINVAL;
	}
	smp_wmb();
	WRITE_ONCE(w->cmd, cmd);
	beat_ring_hart0(b, BEAT_EV_WIFI);
	return count;
}
static DEVICE_ATTR_RW(wifi);

/*
 * wifi_ap: the access point on hart 0 (Linux's eth1).  Read: "off",
 * "starting <ssid>", "on <ssid> <clients> clients <rx> <tx>" or "failed".
 * Write "on\n<ssid>\n<password>\n<channel>" (an empty password: open; else
 * 8..63 characters) or "off".  beat-wifi does this; the password goes to hart
 * 0 through the link, which hart 0 wipes, and is kept nowhere here.
 */
static ssize_t wifi_ap_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat_wifi *w = &((struct beat *)dev_get_drvdata(dev))->link->wifi;
	static const char *const names[] = BEAT_AP_STATE_NAMES;
	unsigned int st = READ_ONCE(w->ap_state);
	char ssid[sizeof(w->ap_ssid)];

	if (st >= ARRAY_SIZE(names))
		return sysfs_emit(buf, "?\n");
	if (st == BEAT_AP_OFF || st == BEAT_AP_FAILED)
		return sysfs_emit(buf, "%s\n", names[st]);
	memcpy(ssid, w->ap_ssid, sizeof(ssid));
	ssid[sizeof(ssid) - 1] = 0;
	if (st == BEAT_AP_STARTING)
		return sysfs_emit(buf, "starting %s\n", ssid);
	return sysfs_emit(buf, "on %s %u clients %u %u\n", ssid, READ_ONCE(w->ap_clients),
			  READ_ONCE(w->ap_rx), READ_ONCE(w->ap_tx));
}

static ssize_t wifi_ap_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_wifi *w = &b->link->wifi;
	unsigned int cmd;

	if (sysfs_streq(buf, "off")) {
		cmd = BEAT_WIFI_CMD_AP_OFF;
	} else if (count > 3 && !strncmp(buf, "on\n", 3)) {
		const char *p = buf + 3, *end = buf + count;
		char ch[4];
		unsigned int channel = 0;
		size_t pl;

		if (!beat_line(&p, end, w->ap_ssid, sizeof(w->ap_ssid)) || !w->ap_ssid[0] ||
		    !beat_line(&p, end, w->ap_pass, sizeof(w->ap_pass)) ||
		    !beat_line(&p, end, ch, sizeof(ch)) || (ch[0] && kstrtouint(ch, 10, &channel))) {
			memzero_explicit(w->ap_pass, sizeof(w->ap_pass));
			return -EINVAL;
		}
		pl = strlen(w->ap_pass);
		if ((pl && pl < 8) || channel > 13) {
			memzero_explicit(w->ap_pass, sizeof(w->ap_pass));
			return -EINVAL;
		}
		w->ap_channel = channel;
		cmd = BEAT_WIFI_CMD_AP_ON;
	} else {
		return -EINVAL;
	}
	smp_wmb();
	WRITE_ONCE(w->cmd, cmd);
	beat_ring_hart0(b, BEAT_EV_WIFI);
	return count;
}
static DEVICE_ATTR_RW(wifi_ap);

/* wifi_scan: the last scan, "<rssi> <channel> <auth> <ssid>" per line */
static ssize_t wifi_scan_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_wifi *w = &b->link->wifi;
	static const char *const auths[] = BEAT_WIFI_AUTH_NAMES;
	unsigned int n = min_t(unsigned int, READ_ONCE(w->nscan), BEAT_WIFI_SCAN_MAX);
	int len = 0;

	for (unsigned int i = 0; i < n; i++) {
		struct beat_wifi_ap ap = w->scan[i];

		ap.ssid[sizeof(ap.ssid) - 1] = 0;
		len += sysfs_emit_at(buf, len, "%d %u %s %s\n", ap.rssi, ap.channel,
				     ap.auth < ARRAY_SIZE(auths) ? auths[ap.auth] : "other", ap.ssid);
	}
	return len;
}
static DEVICE_ATTR_RO(wifi_scan);

/* wifi_ca: the PEM of the CA that signed the enterprise network's server
 * certificate (one write, < 4 KiB); an empty write clears it (no check) */
static ssize_t wifi_ca_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct beat_wifi *w = &((struct beat *)dev_get_drvdata(dev))->link->wifi;
	size_t n = count;

	while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	if (n && (n >= BEAT_WIFI_CA_MAX || !strnstr(buf, "-----BEGIN CERTIFICATE-----", n)))
		return -EINVAL;
	memset(w->ca, 0, sizeof(w->ca));
	memcpy(w->ca, buf, n);
	WRITE_ONCE(w->ca_len, n);
	return count;
}

static ssize_t wifi_ca_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat_wifi *w = &((struct beat *)dev_get_drvdata(dev))->link->wifi;

	return sysfs_emit(buf, "%u bytes\n", READ_ONCE(w->ca_len));
}
static DEVICE_ATTR_RW(wifi_ca);

/* wifi_scans: scans done so far (beat-wifi waits for it to move) */
static ssize_t wifi_scans_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(b->link->wifi.scans));
}
static DEVICE_ATTR_RO(wifi_scans);

/* wifi_stats: "rx N tx N rx_drop N tx_drop N heap_kb N" (hart 0's counters) */
static ssize_t wifi_stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat_wifi *w = &((struct beat *)dev_get_drvdata(dev))->link->wifi;

	return sysfs_emit(buf, "rx %u tx %u rx_drop %u tx_drop %u heap_kb %u\n", READ_ONCE(w->rx),
			  READ_ONCE(w->tx), READ_ONCE(w->rx_drop), READ_ONCE(w->tx_drop),
			  READ_ONCE(w->heap_kb));
}
static DEVICE_ATTR_RO(wifi_stats);

/*
 * usb_kbd: the board as a USB keyboard (hart 0, the chip's own USB port, slide
 * switch S1 on "ED").  Reads "off", "waiting" (on, no computer has taken it),
 * "connected" or "failed: why", then the taps sent; write "on" or "off".
 */
static ssize_t usb_kbd_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_usbkbd *k = &b->link->usbkbd;
	static const char *const names[] = BEAT_USBKBD_STATE_NAMES;
	int st = READ_ONCE(k->state);

	if (st == BEAT_USBKBD_FAILED)
		return sysfs_emit(buf, "failed: %.*s\n", (int)sizeof(k->err), k->err);
	return sysfs_emit(buf, "%s %u\n", st >= 0 && st < ARRAY_SIZE(names) ? names[st] : "?",
			  READ_ONCE(k->sent));
}

static ssize_t usb_kbd_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);
	unsigned int cmd;

	if (sysfs_streq(buf, "on"))
		cmd = BEAT_USBKBD_CMD_ON;
	else if (sysfs_streq(buf, "off"))
		cmd = BEAT_USBKBD_CMD_OFF;
	else
		return -EINVAL;
	WRITE_ONCE(b->link->usbkbd.cmd, cmd);
	beat_ring_hart0(b, BEAT_EV_USBKBD);
	return count;
}
static DEVICE_ATTR_RW(usb_kbd);

/*
 * usb_kbd_taps (write only): taps to type, two bytes each: HID modifier bits,
 * then the key's HID usage.  Waits while the ring is full (hart 0 sends about
 * 500 taps a second); -ENOTCONN when no computer has the keyboard.  A write
 * that stalls for 3 s returns what went in so far.
 */
static DEFINE_MUTEX(beat_kbd_lock);

static ssize_t usb_kbd_taps_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_usbkbd *k = &b->link->usbkbd;
	unsigned long deadline = jiffies + 3 * HZ;
	unsigned int head;
	size_t i;

	if (count % 2)
		return -EINVAL;
	if (READ_ONCE(k->state) != BEAT_USBKBD_CONNECTED)
		return -ENOTCONN;
	mutex_lock(&beat_kbd_lock);
	head = READ_ONCE(k->head);
	for (i = 0; i < count; i += 2) {
		while (head - READ_ONCE(k->tail) >= BEAT_USBKBD_TAPS) {
			smp_wmb();
			WRITE_ONCE(k->head, head);
			beat_ring_hart0(b, BEAT_EV_USBKBD);
			if (READ_ONCE(k->state) != BEAT_USBKBD_CONNECTED || time_after(jiffies, deadline)) {
				mutex_unlock(&beat_kbd_lock);
				return i ? i : READ_ONCE(k->state) != BEAT_USBKBD_CONNECTED ? -ENOTCONN : -ETIMEDOUT;
			}
			msleep(5);
		}
		k->taps[head % BEAT_USBKBD_TAPS] = BEAT_USBKBD_TAP((u8)buf[i], (u8)buf[i + 1]);
		head++;
		deadline = jiffies + 3 * HZ;
	}
	smp_wmb();
	WRITE_ONCE(k->head, head);
	beat_ring_hart0(b, BEAT_EV_USBKBD);
	mutex_unlock(&beat_kbd_lock);
	return count;
}
static DEVICE_ATTR_WO(usb_kbd_taps);


/*
 * ---- USB host (hart 0 runs it; include/beat_link.h, struct beat_usbh) ----
 *
 * Each HID interface hart 0 finds becomes a HID device here, with the
 * device's own report descriptor: Linux's HID parser and drivers do the rest
 * (a keyboard types on the console, a mouse is an event device, hidraw).
 * Input reports come through the pool's ring; output reports (LEDs) go back.
 * Hot plug and the reports are handled in a work item (adding a HID device
 * sleeps).  usb_host: write "on" or "off"; usb_devices lists what is plugged
 * in and can be polled (it changes when devices come or go).
 *
 * Without CONFIG_HID (on hold until the board's port gives devices 5 V) the
 * HID part is left out: reports are dropped, sticks and the sysfs files stay.
 */
#if IS_ENABLED(CONFIG_HID)
struct beat_usbh_dev {
	struct beat *b;
	struct hid_device *hid;
	unsigned int slot;
	u8 gen;				/* the slot's gen, low byte (reports carry it) */
	unsigned int desc_len;
	u8 desc[BEAT_USBH_DESC];
};

static int beat_hid_start(struct hid_device *hid)
{
	return 0;
}

static void beat_hid_stop(struct hid_device *hid)
{
}

static int beat_hid_open(struct hid_device *hid)
{
	return 0;
}

static void beat_hid_close(struct hid_device *hid)
{
}

static int beat_hid_parse(struct hid_device *hid)
{
	struct beat_usbh_dev *d = hid->driver_data;

	return hid_parse_report(hid, d->desc, d->desc_len);
}

/* an output or feature report to the device: hart 0 sends it (SET_REPORT) */
static int beat_hid_send(struct beat_usbh_dev *d, u8 type, u8 id, const u8 *data, size_t len)
{
	struct beat *b = d->b;
	struct beat_usbh *u = &b->link->usbh;
	struct beat_usbh_out *o;
	unsigned long flags;
	unsigned int head;

	if (len > BEAT_USBH_OUT)
		return -EMSGSIZE;
	spin_lock_irqsave(&b->usbh_out_lock, flags);
	head = u->out_head;
	if (head - READ_ONCE(u->out_tail) >= BEAT_USBH_OUTS) {
		spin_unlock_irqrestore(&b->usbh_out_lock, flags);
		return -EBUSY;
	}
	o = &u->out[head % BEAT_USBH_OUTS];
	o->slot = d->slot;
	o->gen = d->gen;
	o->type = type;
	o->id = id;
	o->len = len;
	memcpy(o->data, data, len);
	smp_wmb();
	WRITE_ONCE(u->out_head, head + 1);
	spin_unlock_irqrestore(&b->usbh_out_lock, flags);
	beat_ring_hart0(b, BEAT_EV_USBH);
	return len;
}

/* the kernel's own requests (hid-input's LEDs): the report as a struct */
static void beat_hid_request(struct hid_device *hid, struct hid_report *rep, int reqtype)
{
	u8 *buf;
	u32 len;

	if (reqtype != HID_REQ_SET_REPORT || rep->type == HID_INPUT_REPORT)
		return;
	buf = hid_alloc_report_buf(rep, GFP_ATOMIC);
	if (!buf)
		return;
	len = hid_report_len(rep);
	hid_output_report(rep, buf);	/* the id first, when it has one */
	beat_hid_send(hid->driver_data, rep->type == HID_OUTPUT_REPORT ? BEAT_USBH_OUT_OUTPUT : BEAT_USBH_OUT_FEATURE,
		      rep->id, rep->id ? buf + 1 : buf, rep->id ? len - 1 : len);
	kfree(buf);
}

/* hidraw and drivers: buf[0] is the report id (0: none), the data follows */
static int beat_hid_raw_request(struct hid_device *hid, unsigned char reportnum, u8 *buf, size_t len,
				unsigned char rtype, int reqtype)
{
	int r;

	if (reqtype != HID_REQ_SET_REPORT || (rtype != HID_OUTPUT_REPORT && rtype != HID_FEATURE_REPORT) || !len)
		return -EIO;
	r = beat_hid_send(hid->driver_data, rtype == HID_OUTPUT_REPORT ? BEAT_USBH_OUT_OUTPUT : BEAT_USBH_OUT_FEATURE,
			  buf[0], buf + 1, len - 1);
	return r < 0 ? r : len;
}

static int beat_hid_output_report(struct hid_device *hid, u8 *buf, size_t len)
{
	return beat_hid_raw_request(hid, len ? buf[0] : 0, buf, len, HID_OUTPUT_REPORT, HID_REQ_SET_REPORT);
}

static const struct hid_ll_driver beat_hid_ll = {
	.start = beat_hid_start,
	.stop = beat_hid_stop,
	.open = beat_hid_open,
	.close = beat_hid_close,
	.parse = beat_hid_parse,
	.request = beat_hid_request,
	.raw_request = beat_hid_raw_request,
	.output_report = beat_hid_output_report,
};

static void beat_usbh_add(struct beat *b, unsigned int i, unsigned int gen)
{
	struct beat_usbh_hid *s = &b->link->usbh.hid[i];
	struct beat_usbh_dev *d;
	struct hid_device *hid;
	int ret;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return;
	d->b = b;
	d->slot = i;
	d->gen = gen;
	d->desc_len = min_t(u32, READ_ONCE(s->desc_len), BEAT_USBH_DESC);
	memcpy(d->desc, s->desc, d->desc_len);
	hid = hid_allocate_device();
	if (IS_ERR(hid)) {
		kfree(d);
		return;
	}
	hid->ll_driver = &beat_hid_ll;
	hid->driver_data = d;
	hid->dev.parent = b->dev;
	hid->bus = BUS_USB;
	hid->vendor = s->vid;
	hid->product = s->pid;
	if (s->name[0])
		snprintf(hid->name, sizeof(hid->name), "%.*s", (int)sizeof(s->name), s->name);
	else
		snprintf(hid->name, sizeof(hid->name), "USB %04x:%04x", s->vid, s->pid);
	snprintf(hid->phys, sizeof(hid->phys), "beat-usb-%u/input%u", s->addr, s->iface);
	d->hid = hid;
	ret = hid_add_device(hid);
	if (ret) {
		dev_warn(b->dev, "USB HID %04x:%04x: %d\n", s->vid, s->pid, ret);
		hid_destroy_device(hid);
		kfree(d);
		return;
	}
	b->usbh[i] = d;
}
#endif

static void beat_usbh_work(struct work_struct *w)
{
	struct beat *b = container_of(w, struct beat, usbh_work);
	struct beat_usbh *u = &b->link->usbh;
	unsigned int i, head, tail, kb;
	bool news = false;
	u8 buf[BEAT_USBH_REP] __maybe_unused;

	for (i = 0; i < BEAT_USBH_HID; i++) {
		unsigned int gen = smp_load_acquire(&u->hid[i].gen);

		if (gen == b->usbh_gen[i])
			continue;
		b->usbh_gen[i] = gen;
		news = true;
#if IS_ENABLED(CONFIG_HID)
		if (b->usbh[i]) {
			hid_destroy_device(b->usbh[i]->hid);
			kfree(b->usbh[i]);
			b->usbh[i] = NULL;
		}
		if (READ_ONCE(u->hid[i].present))
			beat_usbh_add(b, i, gen);
#endif
	}
	head = smp_load_acquire(&u->rep_head);
#if IS_ENABLED(CONFIG_HID)
	for (tail = u->rep_tail; tail != head; tail++) {
		struct beat_usbh_rep *r = &u->rep[tail % BEAT_USBH_REPS];
		struct beat_usbh_dev *d = r->slot < BEAT_USBH_HID ? b->usbh[r->slot] : NULL;
		unsigned int len = min_t(unsigned int, r->len, BEAT_USBH_REP);

		if (!d || r->gen != d->gen)
			continue;	/* a device that went */
		memcpy(buf, r->data, len);
		hid_input_report(d->hid, HID_INPUT_REPORT, buf, len, 1);
	}
#else
	tail = head;	/* no HID here: the reports are dropped */
#endif
	smp_store_release(&u->rep_tail, tail);
	kb = READ_ONCE(u->disk_kb);
	if (kb != b->usbh_disk_kb) {
		b->usbh_disk_kb = kb;
		news = true;
	}
	if (news)
		sysfs_notify(&b->dev->kobj, NULL, "usb_devices");
}

static ssize_t usb_host_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_usbh *u = &b->link->usbh;
	static const char *const names[] = BEAT_USBH_STATE_NAMES;
	int st = READ_ONCE(u->state);

	if (st == BEAT_USBH_FAILED)
		return sysfs_emit(buf, "failed: %.*s\n", (int)sizeof(u->err), u->err);
	return sysfs_emit(buf, "%s devices %u dropped %u\n",
			  st >= 0 && st < ARRAY_SIZE(names) ? names[st] : "?",
			  READ_ONCE(u->devices), READ_ONCE(u->rep_dropped));
}

static ssize_t usb_host_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct beat *b = dev_get_drvdata(dev);
	unsigned int cmd;

	if (sysfs_streq(buf, "on"))
		cmd = BEAT_USBH_CMD_ON;
	else if (sysfs_streq(buf, "on fs"))
		cmd = BEAT_USBH_CMD_ON_FSLS;	/* full/low speed only */
	else if (sysfs_streq(buf, "off"))
		cmd = BEAT_USBH_CMD_OFF;
	else
		return -EINVAL;
	WRITE_ONCE(b->link->usbh.cmd, cmd);
	beat_ring_hart0(b, BEAT_EV_USBH);
	return count;
}
static DEVICE_ATTR_RW(usb_host);

/* one line each: "hid N vid:pid kind name" (kind: keyboard, mouse, hid) and "disk KiB name" */
static ssize_t usb_devices_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_usbh *u = &b->link->usbh;
	unsigned int i, kb = READ_ONCE(u->disk_kb);
	int n = 0;

	for (i = 0; i < BEAT_USBH_HID; i++) {
		struct beat_usbh_hid *s = &u->hid[i];
		const char *kind = s->subclass == 1 && s->proto == 1 ? "keyboard" :
				   s->subclass == 1 && s->proto == 2 ? "mouse" : "hid";

		if (READ_ONCE(s->present))
			n += sysfs_emit_at(buf, n, "hid %u %04x:%04x %s %.*s\n", i, s->vid, s->pid, kind,
					   (int)sizeof(s->name), s->name);
	}
	if (kb)
		n += sysfs_emit_at(buf, n, "disk %u %.*s\n", kb, (int)sizeof(u->disk_name), u->disk_name);
	return n;
}
static DEVICE_ATTR_RO(usb_devices);

/* hart 0's log since hart 1 took the serial line (the ring's last 4 KiB) */
static ssize_t hart0_log_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	unsigned int head = smp_load_acquire(&b->link->h0log_head);
	unsigned int n = min_t(unsigned int, head, BEAT_H0LOG), i;

	n = min_t(unsigned int, n, PAGE_SIZE - 1);
	for (i = 0; i < n; i++)
		buf[i] = b->link->h0log[(head - n + i) % BEAT_H0LOG];
	return n;
}
static DEVICE_ATTR_RO(hart0_log);

/* the battery's minute log (oldest first): "minute mV" and "usb" for minutes
 * on USB, for measuring how fast it runs down */
static ssize_t battery_log_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat *b = dev_get_drvdata(dev);
	struct beat_battery *bt = &b->link->battery;
	unsigned int head = smp_load_acquire(&bt->hist_head);
	unsigned int n = min_t(unsigned int, head, BEAT_BAT_HIST), i;
	int len = 0;

	for (i = head - n; i != head; i++) {
		u16 v = READ_ONCE(bt->hist[i % BEAT_BAT_HIST]);
		len += sysfs_emit_at(buf, len, "%u %u%s\n", i, v & ~BEAT_BAT_HIST_USB,
				     v & BEAT_BAT_HIST_USB ? " usb" : "");
	}
	return len;
}
static DEVICE_ATTR_RO(battery_log);

/* what the battery's numbers come from: the ADC codes and the pull-down factor */
static ssize_t battery_raw_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct beat_battery *bt = &((struct beat *)dev_get_drvdata(dev))->link->battery;

	return sysfs_emit(buf, "plain %u pulldown %u k %u.%03u%s samples %u flags %#x\n",
			  READ_ONCE(bt->raw_plain), READ_ONCE(bt->raw_pd), bt->k_milli / 1000,
			  bt->k_milli % 1000, bt->flags & BEAT_BAT_CALIBRATED ? " (learned)" : " (estimate)",
			  READ_ONCE(bt->samples), READ_ONCE(bt->flags));
}
static DEVICE_ATTR_RO(battery_raw);

static struct attribute *beat_attrs[] = {
	&dev_attr_frames.attr, &dev_attr_keys.attr, &dev_attr_backlight.attr,
	&dev_attr_install.attr, &dev_attr_wifi.attr, &dev_attr_wifi_scan.attr,
	&dev_attr_wifi_scans.attr, &dev_attr_wifi_stats.attr, &dev_attr_wifi_ca.attr,
	&dev_attr_wifi_ap.attr,
	&dev_attr_flash.attr, &dev_attr_usb_kbd.attr, &dev_attr_usb_kbd_taps.attr,
	&dev_attr_last_reset.attr, &dev_attr_usb_host.attr, &dev_attr_usb_devices.attr, &dev_attr_hart0_log.attr,
	&dev_attr_battery_log.attr, &dev_attr_battery_raw.attr, NULL
};
ATTRIBUTE_GROUPS(beat);

/* ---- virtio devices' interrupts: an edge per doorbell bit ---- */

static void beat_irq_noop(struct irq_data *d)
{
}

static struct irq_chip beat_irq_chip = {
	.name		= "beat-link",
	.irq_mask	= beat_irq_noop,
	.irq_unmask	= beat_irq_noop,
	.irq_ack	= beat_irq_noop,
};

static int beat_irq_map(struct irq_domain *d, unsigned int virq, irq_hw_number_t hw)
{
	irq_set_chip_and_handler(virq, &beat_irq_chip, handle_edge_irq);
	irq_set_chip_data(virq, d->host_data);
	return 0;
}

static const struct irq_domain_ops beat_irq_ops = {
	.map	= beat_irq_map,
	.xlate	= irq_domain_xlate_onecell,
};

/* ---- the doorbell from hart 0 ---- */

static irqreturn_t beat_link_irq(int irq, void *dev_id)
{
	struct beat *b = *(struct beat **)dev_id;
	u32 ev = atomic_xchg((atomic_t *)&b->link->to_linux, 0);
	unsigned long vdevs = (ev >> 8) & GENMASK(BEAT_VIRTIO_MAX - 1, 0);
	unsigned int n;

	if (ev & BEAT_EV_KEYS)
		beat_keys_drain(b);
	if (ev & BEAT_EV_FLASH_DONE)
		complete(&b->flash_done);
	if (ev & BEAT_EV_USBH_NEWS)
		queue_work(system_highpri_wq, &b->usbh_work);
	if ((ev & BEAT_EV_BATTERY) && b->bat) {
		power_supply_changed(b->bat);
		power_supply_changed(b->usb);
	}
	for_each_set_bit(n, &vdevs, BEAT_VIRTIO_MAX)
		generic_handle_domain_irq(b->domain, n);
	return IRQ_HANDLED;
}

/* ---- watchdog: /dev/watchdog, timed by hart 0 ---- */

static int beat_wdt_start(struct watchdog_device *wdd)
{
	struct beat *b = watchdog_get_drvdata(wdd);

	WRITE_ONCE(b->link->wdt.timeout, wdd->timeout);
	b->link->wdt.pings++;
	beat_ring_hart0(b, BEAT_EV_WDT);
	return 0;
}

static int beat_wdt_stop(struct watchdog_device *wdd)
{
	struct beat *b = watchdog_get_drvdata(wdd);

	WRITE_ONCE(b->link->wdt.timeout, 0);
	beat_ring_hart0(b, BEAT_EV_WDT);
	return 0;
}

static int beat_wdt_set_timeout(struct watchdog_device *wdd, unsigned int t)
{
	wdd->timeout = t;
	return watchdog_active(wdd) ? beat_wdt_start(wdd) : 0;
}

static const struct watchdog_info beat_wdt_info = {
	.options = WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE,
	.identity = "Beatnux hart 0",
};

static const struct watchdog_ops beat_wdt_ops = {
	.owner = THIS_MODULE,
	.start = beat_wdt_start,
	.stop = beat_wdt_stop,
	.ping = beat_wdt_start,		/* re-arms hart 0's timer */
	.set_timeout = beat_wdt_set_timeout,
};

/* A panic: the reset that follows (panic=, OpenSBI, hart 0) is noted as one */
static int beat_panic(struct notifier_block *nb, unsigned long ev, void *p)
{
	struct beat *b = container_of(nb, struct beat, panic_nb);

	WRITE_ONCE(b->link->wdt.panic, 1);
	return NOTIFY_DONE;
}

static int beat_wdt_init(struct beat *b)
{
	b->wdd.info = &beat_wdt_info;
	b->wdd.ops = &beat_wdt_ops;
	b->wdd.min_timeout = 2;
	b->wdd.max_timeout = 3600;
	b->wdd.timeout = 30;
	b->wdd.parent = b->dev;
	watchdog_set_drvdata(&b->wdd, b);
	b->panic_nb.notifier_call = beat_panic;
	atomic_notifier_chain_register(&panic_notifier_list, &b->panic_nb);
	return devm_watchdog_register_device(b->dev, &b->wdd);
}

/* ---- the wall clock (rtc0): hart 0's, which keeps counting over a reboot;
 * the kernel sets its time from it at boot (RTC_HCTOSYS).  Hart 0 follows
 * Linux's time however it was set (beat-clock, Settings, date): checked each
 * minute, and once more before a reboot ---- */

#define BEAT_CLOCK_SET_AFTER	1767225600	/* 2026-01-01: before, never set */

static void beat_clock_push(struct beat *b, bool always)
{
	time64_t now = ktime_get_real_seconds();
	s64 off = now - (s64)READ_ONCE(b->link->clock_s);

	if (now < BEAT_CLOCK_SET_AFTER || (!always && off >= -2 && off <= 2))
		return;
	WRITE_ONCE(b->link->clock_set, (u32)now);
	beat_ring_hart0(b, BEAT_EV_CLOCK);
}

static void beat_clock_sync(struct work_struct *w)
{
	struct beat *b = container_of(to_delayed_work(w), struct beat, clock_sync);

	beat_clock_push(b, false);
	schedule_delayed_work(&b->clock_sync, 60 * HZ);
}

static int beat_clock_reboot(struct notifier_block *nb, unsigned long ev, void *p)
{
	beat_clock_push(container_of(nb, struct beat, reboot_nb), true);
	return NOTIFY_DONE;
}

static int beat_rtc_read(struct device *dev, struct rtc_time *tm)
{
	struct beat *b = dev_get_drvdata(dev);
	u32 s = READ_ONCE(b->link->clock_s);

	if (!s)
		return -EINVAL;		/* never set since the power came on */
	rtc_time64_to_tm(s, tm);
	return 0;
}

static int beat_rtc_set(struct device *dev, struct rtc_time *tm)
{
	struct beat *b = dev_get_drvdata(dev);

	WRITE_ONCE(b->link->clock_set, (u32)rtc_tm_to_time64(tm));
	beat_ring_hart0(b, BEAT_EV_CLOCK);
	return 0;
}

static const struct rtc_class_ops beat_rtc_ops = {
	.read_time = beat_rtc_read,
	.set_time = beat_rtc_set,
};

static int beat_rtc_init(struct beat *b)
{
	struct rtc_device *rtc = devm_rtc_allocate_device(b->dev);

	if (IS_ERR(rtc))
		return PTR_ERR(rtc);
	rtc->ops = &beat_rtc_ops;
	rtc->range_min = 0;
	rtc->range_max = U32_MAX;
	INIT_DELAYED_WORK(&b->clock_sync, beat_clock_sync);
	schedule_delayed_work(&b->clock_sync, 60 * HZ);
	b->reboot_nb.notifier_call = beat_clock_reboot;
	register_reboot_notifier(&b->reboot_nb);
	return devm_rtc_register_device(rtc);
}

/* ---- the battery and USB power: /sys/class/power_supply/{battery,usb} ----
 * Hart 0 measures VSYS (beat_link.h, battery).  There is no charger status: on
 * USB the battery shows as charging, and its level is not known until it is
 * unplugged (capacity then reads as ENODATA). */

static enum power_supply_property beat_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG, POWER_SUPPLY_PROP_SCOPE,
};

static int beat_bat_get(struct power_supply *psy, enum power_supply_property psp,
			union power_supply_propval *val)
{
	struct beat *b = power_supply_get_drvdata(psy);
	struct beat_battery *bt = &b->link->battery;
	unsigned int flags = READ_ONCE(bt->flags);
	int pct = READ_ONCE(bt->pct), min = READ_ONCE(bt->minutes_left);

	if (!(flags & BEAT_BAT_VALID) && psp != POWER_SUPPLY_PROP_TECHNOLOGY && psp != POWER_SUPPLY_PROP_SCOPE &&
	    psp != POWER_SUPPLY_PROP_PRESENT && psp != POWER_SUPPLY_PROP_STATUS)
		return -ENODATA;
	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = !(flags & BEAT_BAT_VALID) ? POWER_SUPPLY_STATUS_UNKNOWN :
			      flags & BEAT_BAT_USB ? POWER_SUPPLY_STATUS_CHARGING :
			      POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:	/* VSYS: on USB the charger's */
		val->intval = READ_ONCE(bt->mv) * 1000;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (pct < 0)
			return -ENODATA;
		val->intval = pct;
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		val->intval = pct < 0 ? POWER_SUPPLY_CAPACITY_LEVEL_UNKNOWN :
			      pct <= 5 ? POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL :
			      pct <= 15 ? POWER_SUPPLY_CAPACITY_LEVEL_LOW :
			      pct >= 98 ? POWER_SUPPLY_CAPACITY_LEVEL_FULL : POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG:
		if (min < 0)
			return -ENODATA;
		val->intval = min * 60;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_SYSTEM;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property beat_usb_props[] = { POWER_SUPPLY_PROP_ONLINE };

static int beat_usb_get(struct power_supply *psy, enum power_supply_property psp,
			union power_supply_propval *val)
{
	struct beat *b = power_supply_get_drvdata(psy);
	unsigned int flags = READ_ONCE(b->link->battery.flags);

	if (psp != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;
	val->intval = (flags & BEAT_BAT_VALID) && (flags & BEAT_BAT_USB);
	return 0;
}

static const struct power_supply_desc beat_bat_desc = {
	.name = "battery", .type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = beat_bat_props, .num_properties = ARRAY_SIZE(beat_bat_props),
	.get_property = beat_bat_get,
};

static char *beat_usb_supplies[] = { "battery" };

static const struct power_supply_desc beat_usb_desc = {
	.name = "usb", .type = POWER_SUPPLY_TYPE_USB,
	.properties = beat_usb_props, .num_properties = ARRAY_SIZE(beat_usb_props),
	.get_property = beat_usb_get,
};

static int beat_power_init(struct beat *b)
{
	struct power_supply_config cfg = { .drv_data = b };
	struct power_supply *bat, *usb;

	bat = devm_power_supply_register(b->dev, &beat_bat_desc, &cfg);
	if (IS_ERR(bat))
		return PTR_ERR(bat);
	cfg.supplied_to = beat_usb_supplies;
	cfg.num_supplicants = ARRAY_SIZE(beat_usb_supplies);
	usb = devm_power_supply_register(b->dev, &beat_usb_desc, &cfg);
	if (IS_ERR(usb))
		return PTR_ERR(usb);
	b->usb = usb;
	smp_store_release(&b->bat, bat);	/* (the doorbell may look at it now) */
	return 0;
}

static int beat_link_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *pool, *bell;
	struct beat *b;
	int ret;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->dev = dev;
	platform_set_drvdata(pdev, b);
	INIT_DELAYED_WORK(&b->fb_kick, beat_fb_kick);
	INIT_WORK(&b->usbh_work, beat_usbh_work);
	spin_lock_init(&b->usbh_out_lock);

	pool = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	bell = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!pool || !bell)
		return -EINVAL;
	/* the pool is reserved (no-map) RAM shared with hart 0: map it cached */
	b->link = devm_memremap(dev, pool->start, resource_size(pool), MEMREMAP_WB);
	if (IS_ERR(b->link))
		return PTR_ERR(b->link);
	b->doorbell = devm_ioremap(dev, bell->start, resource_size(bell));
	if (!b->doorbell)
		return -ENOMEM;
	if (READ_ONCE(b->link->magic) != BEAT_LINK_MAGIC ||
	    b->link->version != BEAT_LINK_VERSION) {
		dev_err(dev, "hart 0 did not set up the link (magic %08x)\n", b->link->magic);
		return -ENODEV;
	}

	ret = beat_kbd_init(b);
	if (ret)
		return ret;
	ret = beat_fb_init(b, pool->start);
	if (ret)
		return ret;

	b->domain = irq_domain_create_linear(dev_fwnode(dev), BEAT_VIRTIO_MAX, &beat_irq_ops, b);
	if (!b->domain)
		return -ENOMEM;

	b->irq = platform_get_irq(pdev, 0);
	if (b->irq < 0)
		return b->irq;
	beat_dev = b;
	*this_cpu_ptr(&beat_pcpu) = b;
	ret = request_percpu_irq(b->irq, beat_link_irq, "beat-link", &beat_pcpu);
	if (ret)
		return ret;
	enable_percpu_irq(b->irq, IRQ_TYPE_NONE);

	/* keys that came before us */
	beat_keys_drain(b);
	ret = beat_mtd_init(b);
	if (ret)
		dev_warn(dev, "raw flash: %d\n", ret);	/* the rest still works */
	ret = beat_wdt_init(b);
	if (ret)
		dev_warn(dev, "watchdog: %d\n", ret);
	ret = beat_rtc_init(b);
	if (ret)
		dev_warn(dev, "clock: %d\n", ret);
	ret = beat_power_init(b);
	if (ret)
		dev_warn(dev, "battery: %d\n", ret);
	dev_info(dev, "screen %ux%u, keyboard: linked to hart 0\n", BEAT_FB_WIDTH, BEAT_FB_HEIGHT);
	return 0;
}

static const struct of_device_id beat_link_of_match[] = {
	{ .compatible = "beatnux,beat-link" },
	{ }
};

static struct platform_driver beat_link_driver = {
	.probe = beat_link_probe,
	.driver = {
		.name = "beat-link",
		.of_match_table = beat_link_of_match,
		.dev_groups = beat_groups,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(beat_link_driver);
