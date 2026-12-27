/* SPDX-License-Identifier: MIT OR GPL-2.0 */
/*
 * Beatnux: the link between hart 0 (ESP-IDF, owns the devices) and Linux
 * on hart 1.  It lives at the start of the shared PSRAM pool (beat_layout.h,
 * the DTB's beat-link node).  Both harts share one L1 data cache, so plain
 * loads and stores are coherent; flags change with atomic OR / swap.
 *
 * Doorbells: Linux -> hart 0 writes 1 to HP_SYSTEM_CPU_INT_FROM_CPU_2 (source
 * 67); hart 0 -> Linux writes 1 to HP_SYSTEM_CPU_INT_FROM_CPU_3 (source 68),
 * which OpenSBI turns into a supervisor external interrupt.  Each side clears
 * its own doorbell, then swaps its pending word to zero and serves the bits.
 */
#ifndef BEAT_LINK_H
#define BEAT_LINK_H

#define BEAT_LINK_MAGIC		0x4b4e4c42u	/* "BLNK" */
#define BEAT_LINK_VERSION	15u

#define BEAT_DOORBELL_TO_HART0	0x20586018u	/* HP_SYSTEM_CPU_INT_FROM_CPU_2 */
#define BEAT_DOORBELL_TO_HART1	0x2058601cu	/* HP_SYSTEM_CPU_INT_FROM_CPU_3 */

/* to_linux bits (hart 0 sets) */
#define BEAT_EV_KEYS		(1u << 0)	/* new entries in keys[] */
#define BEAT_EV_FB_DONE		(1u << 1)	/* the rows asked for are on the panel */
#define BEAT_EV_FLASH_DONE	(1u << 2)	/* flash.cmd is done: flash.result holds the outcome */
#define BEAT_EV_USBH_NEWS	(1u << 3)	/* usbh: a device came or went, or new input reports */
#define BEAT_EV_BATTERY		(1u << 4)	/* battery: what it shows changed (USB, level, ~50 mV) */

/* to_hart0 bits (Linux sets) */
#define BEAT_EV_FB_DIRTY	(1u << 0)	/* rows marked in fb_rows[] changed */
#define BEAT_EV_BACKLIGHT	(1u << 1)	/* backlight changed */
#define BEAT_EV_VIRTIO		(1u << 2)	/* a virtio device was notified or changed status */
#define BEAT_EV_INSTALL		(1u << 3)	/* install[] holds a request */
#define BEAT_EV_WIFI		(1u << 4)	/* wifi.cmd holds a request */
#define BEAT_EV_FLASH		(1u << 5)	/* flash.cmd holds a request */
#define BEAT_EV_USBKBD		(1u << 6)	/* usbkbd.cmd holds a request, or new taps */
#define BEAT_EV_POWER		(1u << 7)	/* power holds a request (OpenSBI sets it) */
#define BEAT_EV_WDT		(1u << 8)	/* the watchdog: armed, pinged or stopped (wdt) */
#define BEAT_EV_USBH		(1u << 9)	/* usbh.cmd holds a request, or new output reports */
#define BEAT_EV_CLOCK		(1u << 10)	/* clock_set holds the time to keep */

/* The watchdog (Linux's /dev/watchdog): Linux writes wdt.timeout (seconds; 0:
 * stopped) and rings BEAT_EV_WDT to arm it, and rings it again to ping.  If
 * no ping comes within the timeout, Linux has hung: hart 0 writes the data
 * cache back (the crash log in PSRAM) and resets the chip. */
struct beat_wdt {
	unsigned int timeout;		/* Linux: seconds, 0: stopped */
	unsigned int pings;		/* Linux: counts them (for a look) */
	unsigned int panic;		/* Linux: it panicked (the reset that follows is one) */
};

/* last_reset: why the last boot ended (hart 0 keeps a note in RTC memory) */
enum { BEAT_RESET_POWERON, BEAT_RESET_REBOOT, BEAT_RESET_PANIC, BEAT_RESET_WATCHDOG,
       BEAT_RESET_HART0, BEAT_RESET_BROWNOUT, BEAT_RESET_OTHER };
#define BEAT_RESET_NAMES	{ "power-on", "reboot", "panic", "watchdog", "hart0-crash", "brown-out", "other" }

/* power: Linux's reboot and poweroff reach OpenSBI (the SBI system reset
 * call); it writes power and rings BEAT_EV_POWER, then waits.  Hart 0 syncs
 * the card and resets the chip, or for off puts it in deep sleep (the reset
 * button, or the power switch, starts it again). */
enum { BEAT_POWER_NONE, BEAT_POWER_RESET, BEAT_POWER_OFF };

/* install requests (Linux writes install, hart 0 reports in install_state) */
#define BEAT_INSTALL_SD		1u	/* flash root -> /sd/beat-linux/root.img, plus data.img */
#define BEAT_INSTALL_IDLE	0
#define BEAT_INSTALL_RUNNING	1
#define BEAT_INSTALL_DONE	2		/* takes effect at the next boot */
						/* < 0: failed, -errno */
enum { BEAT_STEP_CARD = 1, BEAT_STEP_OPEN, BEAT_STEP_WRITE, BEAT_STEP_SYNC, BEAT_STEP_RENAME, BEAT_STEP_DATA };
#define BEAT_STEP_NAMES		{ "", "card", "open", "write", "sync", "rename", "data.img" }

/*
 * Wi-Fi: hart 0's radio is a station; Linux sees it as its own virtio device
 * (BEAT_VIRTIO_ID_WLAN, device 2: Ethernet frames in virtio-net's format),
 * which beat-wlan makes a standard wireless card, wlan0 (cfg80211; Linux runs
 * the IP stack and DHCP).  It can be an access point at the same time:
 * virtio-net device 4 (Linux's ap0, Linux serves DHCP on it).  Linux asks for
 * scans and connections here: it writes ssid/pass, then cmd, and rings
 * BEAT_EV_WIFI.  Hart 0 copies the password out and wipes it from the link;
 * it never stores it (no NVS).  Hart 0 tells the station's driver about each
 * change (state, a scan done) with a config-change interrupt on device 2.
 */
#define BEAT_VIRTIO_ID_WLAN	0xbea7u		/* not a standard virtio device: ours */
#define BEAT_WIFI_SCAN_MAX	16
/* cmd: the request in the low 8 bits; above them a number (0: none) that hart 0
 * copies to cmd_done once the request is done (the state is then the new one) */
enum { BEAT_WIFI_CMD_NONE, BEAT_WIFI_CMD_SCAN, BEAT_WIFI_CMD_CONNECT, BEAT_WIFI_CMD_OFF,
       BEAT_WIFI_CMD_CONNECT_EAP, BEAT_WIFI_CMD_AP_ON, BEAT_WIFI_CMD_AP_OFF,
       BEAT_WIFI_CMD_DISCONNECT };	/* (DISCONNECT: the radio stays on) */
#define BEAT_WIFI_CMD(op, seq)	(((seq) << 8) | (op))
/* enterprise (WPA2/WPA3-Enterprise, 802.1X): the outer method, and TTLS's inner one */
enum { BEAT_EAP_PEAP = 1, BEAT_EAP_TTLS };
enum { BEAT_EAP_P2_MSCHAPV2 = 1, BEAT_EAP_P2_PAP, BEAT_EAP_P2_CHAP, BEAT_EAP_P2_MSCHAP };
#define BEAT_WIFI_CA_MAX	4096
enum { BEAT_WIFI_OFF, BEAT_WIFI_IDLE, BEAT_WIFI_SCANNING, BEAT_WIFI_CONNECTING, BEAT_WIFI_CONNECTED,
       BEAT_WIFI_FAILED };
#define BEAT_WIFI_STATE_NAMES	{ "off", "idle", "scanning", "connecting", "connected", "failed" }
/* the access point: virtio-net device 4 (Linux's ap0) */
enum { BEAT_AP_OFF, BEAT_AP_STARTING, BEAT_AP_ON, BEAT_AP_FAILED };
#define BEAT_AP_STATE_NAMES	{ "off", "starting", "on", "failed" }
#define BEAT_AP_CLIENTS_MAX	4
#define BEAT_WIFI_AUTH_NAMES	{ "open", "wep", "wpa", "wpa2", "wpa/wpa2", "wpa2-ent", "wpa3", "wpa2/wpa3" }

struct beat_wifi_ap {
	char ssid[33];
	unsigned char bssid[6];
	signed char rssi;		/* dBm */
	unsigned char channel;
	unsigned char auth;		/* index into BEAT_WIFI_AUTH_NAMES (larger: "other") */
};

struct beat_wifi {
	unsigned int cmd;		/* BEAT_WIFI_CMD(): Linux writes, hart 0 swaps */
	unsigned int cmd_done;		/* hart 0: the number of the last request done */
	char ssid[33];			/* Linux, for CONNECT */
	char pass[65];			/* Linux, for CONNECT; hart 0 wipes it */
	int state;			/* hart 0: BEAT_WIFI_* */
	int rssi;			/* hart 0: while connected */
	unsigned int reason;		/* hart 0: the last disconnect's 802.11 reason */
	unsigned int scans;		/* hart 0: scans done (scan[] is new when it moves) */
	unsigned int nscan;		/* hart 0: entries in scan[] */
	struct beat_wifi_ap scan[BEAT_WIFI_SCAN_MAX];
	struct beat_wifi_ap cur;	/* hart 0: the access point joined, while connected */
	/* hart 0: frames to Linux and from it, the ones dropped, internal RAM left */
	unsigned int rx, tx, rx_drop, tx_drop, heap_kb;

	/* CONNECT_EAP (with ssid): Linux writes, hart 0 copies; the password is wiped */
	unsigned int eap_method;	/* BEAT_EAP_* */
	unsigned int eap_phase2;	/* BEAT_EAP_P2_*, for TTLS */
	char eap_identity[128];		/* outer (anonymous) identity; empty: the user name */
	char eap_user[128];
	char eap_pass[128];
	char eap_domain[128];		/* the server certificate must name it (empty: any) */
	unsigned int ca_len;		/* bytes of PEM in ca[]: the server's CA; 0: not checked */
	char ca[BEAT_WIFI_CA_MAX];

	/* AP_ON: Linux writes, hart 0 copies; the password is wiped.  While the
	 * station is connected the access point uses the station's channel. */
	char ap_ssid[33];
	char ap_pass[65];		/* empty: open; else WPA2/WPA3, 8..63 characters */
	unsigned int ap_channel;	/* 1..13 */
	int ap_state;			/* hart 0: BEAT_AP_* */
	unsigned int ap_clients;	/* hart 0: stations joined */
	unsigned int ap_rx, ap_tx, ap_rx_drop, ap_tx_drop;	/* hart 0: frames, as above */
};

/*
 * USB keyboard: the board types into a computer over the chip's own USB port
 * (slide switch S1 on "ED"; then the USB-C port reaches the chip, not the
 * CH340C, so the serial console is off the port).  Hart 0 runs the board's
 * USB keyboard driver (board_usbkbd: a boot keyboard).  Linux writes cmd (on, off) or puts
 * taps in the ring (head), and rings BEAT_EV_USBKBD; hart 0 sends each tap as
 * a press and a release, advances tail and reports state.
 */
#define BEAT_USBKBD_TAPS	64		/* ring entries, power of two */
#define BEAT_USBKBD_TAP(mods, usage) (((mods) << 8) | (usage))	/* HID modifier bits, usage */
enum { BEAT_USBKBD_CMD_NONE, BEAT_USBKBD_CMD_ON, BEAT_USBKBD_CMD_OFF };
enum { BEAT_USBKBD_OFF, BEAT_USBKBD_WAITING, BEAT_USBKBD_CONNECTED, BEAT_USBKBD_FAILED };
#define BEAT_USBKBD_STATE_NAMES	{ "off", "waiting", "connected", "failed" }

struct beat_usbkbd {
	unsigned int cmd;		/* BEAT_USBKBD_CMD_*: Linux writes, hart 0 swaps */
	int state;			/* hart 0: waiting = on, no computer has taken it yet */
	unsigned int head;		/* Linux: taps written */
	unsigned int tail;		/* hart 0: taps taken (sent, or dropped when no computer) */
	unsigned int sent;		/* hart 0 */
	unsigned short taps[BEAT_USBKBD_TAPS];
	char err[48];			/* hart 0: why it failed */
};

/*
 * USB host: the chip's own USB port (S1 on "ED") as a host.  The board can't
 * power the port (no 5 V out): devices need a powered hub or their own power.
 * Hart 0 runs ESP-IDF's USB host library; it is off until Linux writes cmd
 * (on, off) and rings BEAT_EV_USBH.  Host and the USB keyboard (usbkbd) share
 * the port: one at a time.
 *
 * HID interfaces (keyboards, mice, game pads...): hart 0 fills a slot in hid[]
 * (its report descriptor, ids, name), bumps its gen and rings
 * BEAT_EV_USBH_NEWS; Linux makes a HID device of it and parses the descriptor
 * itself.  When it goes, present = 0 and gen moves again.  Input reports come
 * through rep[] (hart 0 head, Linux tail), tagged with the slot and its gen
 * (a report of a device that went is dropped).  Output reports (a keyboard's
 * LEDs) go the other way through out[] (Linux head, hart 0 tail).
 *
 * A storage device (a stick, a card reader: the first LUN of one at a time)
 * is virtio-blk device BEAT_USBH_VDEV: capacity 0 without one; hart 0 changes
 * the capacity and sends a configuration change when one comes or goes.
 */
#define BEAT_USBH_VDEV		7
#define BEAT_USBH_HID		6		/* HID interfaces at once */
#define BEAT_USBH_DESC		1024		/* bytes of report descriptor (longer: not offered) */
#define BEAT_USBH_REPS		32		/* input report ring, power of two */
#define BEAT_USBH_REP		64		/* bytes per report (longer: cut) */
#define BEAT_USBH_OUTS		8		/* output report ring, power of two */
#define BEAT_USBH_OUT		32
enum { BEAT_USBH_CMD_NONE, BEAT_USBH_CMD_ON, BEAT_USBH_CMD_OFF, BEAT_USBH_CMD_ON_FSLS };	/* FSLS: full/low speed only */
enum { BEAT_USBH_OFF, BEAT_USBH_ON, BEAT_USBH_FAILED };
#define BEAT_USBH_STATE_NAMES	{ "off", "on", "failed" }
enum { BEAT_USBH_OUT_OUTPUT = 2, BEAT_USBH_OUT_FEATURE = 3 };	/* HID report types */

struct beat_usbh_hid {
	unsigned int gen;		/* hart 0: moves when the slot fills or empties */
	unsigned int present;		/* hart 0 */
	unsigned short vid, pid;
	unsigned char subclass, proto;	/* 1, 1: boot keyboard; 1, 2: boot mouse */
	unsigned char iface, addr;	/* USB interface number, device address */
	unsigned int desc_len;
	char name[48];			/* manufacturer and product, ASCII */
	unsigned char desc[BEAT_USBH_DESC];
};

struct beat_usbh_rep {
	unsigned char slot, gen;	/* hid[slot], the low byte of its gen */
	unsigned char len, pad;
	unsigned char data[BEAT_USBH_REP];
};

struct beat_usbh_out {
	unsigned char slot, gen, type, id;	/* BEAT_USBH_OUT_*, report id (0: none) */
	unsigned char len, pad[3];
	unsigned char data[BEAT_USBH_OUT];	/* without the report id */
};

struct beat_usbh {
	unsigned int cmd;		/* BEAT_USBH_CMD_*: Linux writes, hart 0 swaps */
	int state;			/* hart 0 */
	char err[48];			/* hart 0: why it failed */
	unsigned int devices;		/* hart 0: USB devices on the port (hubs too) */
	unsigned int rep_head;		/* hart 0 */
	unsigned int rep_tail;		/* Linux */
	unsigned int rep_dropped;	/* hart 0: the ring was full */
	unsigned int out_head;		/* Linux */
	unsigned int out_tail;		/* hart 0 */
	unsigned int disk_kb;		/* hart 0: the storage device's size, 0: none */
	char disk_name[48];		/* hart 0 */
	unsigned int disk_err;		/* hart 0: why a storage device wasn't taken (esp_err_t) */
	struct beat_usbh_rep rep[BEAT_USBH_REPS];
	struct beat_usbh_out out[BEAT_USBH_OUTS];
	struct beat_usbh_hid hid[BEAT_USBH_HID];
};

/*
 * Raw flash: the "data" partition as a NOR flash (Linux's MTD; UBI and UBIFS
 * on top).  One request at a time: Linux fills addr/len (and buf for a
 * write), then cmd, and rings BEAT_EV_FLASH; hart 0 does it and rings
 * BEAT_EV_FLASH_DONE with result 0 or -errno.  Addresses are partition
 * offsets.  A write only clears bits (NOR); an erase takes whole blocks of
 * erasesize.  Hart 0 writes with flash auto-suspend, so hart 1 keeps running.
 */
#define BEAT_FLASH_BUF		16384u
enum { BEAT_FLASH_NONE, BEAT_FLASH_READ, BEAT_FLASH_WRITE, BEAT_FLASH_ERASE };

struct beat_flash {
	unsigned int size;		/* hart 0: bytes (0: no raw flash) */
	unsigned int erasesize;		/* hart 0: bytes per erase block */
	unsigned int cmd;		/* BEAT_FLASH_*: Linux writes, hart 0 swaps */
	unsigned int addr, len;		/* Linux: len <= BEAT_FLASH_BUF (READ, WRITE) */
	int result;			/* hart 0 */
	unsigned int reads, writes, erases;	/* hart 0: requests served */
	unsigned int busy_us;		/* hart 0: time spent on them */
	unsigned char buf[BEAT_FLASH_BUF];
};

/* to_linux bits 8 + n: virtio device n wants attention (its interrupt) */
#define BEAT_EV_VDEV(n)		(1u << (8 + (n)))

#define BEAT_KEYS		64		/* ring entries, power of two */
#define BEAT_KEY(row, col, down) (((down) ? 0x8000u : 0) | ((row) << 8) | (col))
#define BEAT_KEY_ROW(e)		(((e) >> 8) & 0x7f)
#define BEAT_KEY_COL(e)		((e) & 0xff)
#define BEAT_KEY_DOWN(e)	(((e) & 0x8000u) != 0)

#define BEAT_FB_OFFSET		0x10000u	/* from the start of the pool */
#define BEAT_FB_WIDTH		320u
#define BEAT_FB_HEIGHT		240u
#define BEAT_FB_STRIDE		(BEAT_FB_WIDTH * 2)	/* RGB565, little endian */

/*
 * virtio-mmio devices.  Linux sees standard virtio-mmio register windows at
 * BEAT_VIRTIO_BASE; S-mode may not touch them (PMP), so each access traps to
 * OpenSBI, which keeps the registers here and rings hart 0 on QueueNotify and
 * Status writes.  Hart 0 is the device: it reads the virtqueues in Linux's RAM.
 */
#define BEAT_VIRTIO_BASE	0x51000000u
#define BEAT_VIRTIO_STRIDE	0x200u
#define BEAT_VIRTIO_MAX		8		/* the trap window holds 8 */
#define BEAT_VQ_MAX		2
#define BEAT_VCONFIG		64		/* bytes of device config space */
#define BEAT_NOTIFY_STATUS	(1u << 31)	/* notify bit: Status was written */

struct beat_vq {
	unsigned int num_max;		/* hart 0 (0: no such queue) */
	unsigned int num;		/* Linux */
	unsigned int ready;		/* Linux */
	unsigned int desc[2], avail[2], used[2];	/* Linux: low, high */
};

struct beat_vdev {
	unsigned int device_id;		/* hart 0 (0: no device) */
	unsigned int features[2];	/* hart 0: device features, low and high word */
	unsigned int driver_features[2];	/* Linux */
	unsigned int status;		/* Linux; 0 = reset */
	unsigned int isr;		/* interrupt status: hart 0 ORs, Linux acks */
	unsigned int notify;		/* queues notified (bit n) + BEAT_NOTIFY_STATUS: OpenSBI ORs, hart 0 swaps */
	unsigned int config_generation;	/* hart 0 */
	unsigned int sel_features, sel_driver_features, sel_queue;	/* Linux's selectors */
	struct beat_vq vq[BEAT_VQ_MAX];
	unsigned char config[BEAT_VCONFIG];	/* hart 0 */
};

#define BEAT_H0LOG		4096		/* power of two */

/* The battery.  The board's only power signal is VSYS on GPIO 42 (a 47k/47k
 * divider): no charger status, no fuel gauge.  Hart 0 measures it every 5 s
 * (20 s with the screen dark) and works out the rest; on USB VSYS is the
 * charger's, so the cell's level is not known until it is unplugged
 * (last_pct has the last one).  hist[] keeps VSYS once a minute, for
 * measuring how fast the battery runs down (Linux: sysfs battery_log) */
#define BEAT_BAT_VALID		(1u << 0)	/* there is a reading */
#define BEAT_BAT_USB		(1u << 1)	/* external power (VSYS above a cell's ~4.2 V) */
#define BEAT_BAT_CALIBRATED	(1u << 2)	/* the pull-down factor was learned on this board */
#define BEAT_BAT_HIST		128		/* minutes, power of two */
#define BEAT_BAT_HIST_USB	0x8000u		/* in hist[]: that minute was on USB */

struct beat_battery {
	unsigned int flags;		/* BEAT_BAT_* */
	unsigned int mv;		/* VSYS (smoothed on battery) */
	int pct;			/* 0..100; -1: not known (on USB, or no reading yet) */
	int last_pct;			/* the last level on battery (kept over restarts); -1 none */
	int minutes_left;		/* from the last 10-30 minutes on battery; -1 not known */
	unsigned int raw_plain, raw_pd;	/* the last ADC codes, pull-down off / on */
	unsigned int k_milli;		/* VSYS / pin with the pull-down on, x 1000 */
	unsigned int samples;		/* readings since hart 0 started */
	unsigned int hist_head;		/* minutes written to hist[] */
	unsigned short hist[BEAT_BAT_HIST];	/* mV | BEAT_BAT_HIST_USB */
};

struct beat_link {
	unsigned int magic;		/* hart 0 writes it before starting hart 1 */
	unsigned int version;
	unsigned int to_linux;		/* BEAT_EV_*: hart 0 ORs, Linux swaps */
	unsigned int to_hart0;		/* BEAT_EV_*: Linux ORs, hart 0 swaps */

	/* keys: hart 0 produces, Linux consumes */
	unsigned int key_head;		/* written by hart 0 */
	unsigned int key_tail;		/* written by Linux */
	unsigned int keys[BEAT_KEYS];	/* BEAT_KEY() */

	/* screen: the frame buffer is at BEAT_FB_OFFSET */
	unsigned int fb_rows[(BEAT_FB_HEIGHT + 31) / 32];	/* dirty rows: Linux ORs, hart 0 swaps */
	unsigned int backlight;		/* 0..100, written by Linux */
	unsigned int fb_frames;		/* frames pushed, written by hart 0 */

	struct beat_vdev vdev[BEAT_VIRTIO_MAX];

	unsigned int install;		/* BEAT_INSTALL_*: Linux writes, hart 0 swaps */
	int install_state;		/* hart 0 */
	unsigned int install_kb;	/* hart 0: progress */
	unsigned int install_step;	/* hart 0: BEAT_STEP_*, where it failed */

	struct beat_wifi wifi;
	struct beat_flash flash;
	struct beat_usbkbd usbkbd;
	unsigned int power;		/* BEAT_POWER_*: OpenSBI writes, hart 0 acts */
	struct beat_wdt wdt;
	unsigned int last_reset;	/* hart 0: BEAT_RESET_* */
	struct beat_usbh usbh;

	/* the wall clock: hart 0's keeps running over a reboot (not over a
	 * shutdown: the reset button that starts the board again clears it, as a
	 * power cut does).  Hart 0 writes clock_s each second,
	 * seconds since 1970 (0: it does not know the time); Linux sets it
	 * (clock_set, then BEAT_EV_CLOCK) and reads it at boot: Linux's rtc0 */
	unsigned int clock_s;		/* hart 0 */
	unsigned int clock_set;		/* Linux */

	/* hart 0's log once hart 1 owns the serial line: warnings and errors (and
	 * the USB host's lines), a ring; Linux reads it (sysfs hart0_log) */
	unsigned int h0log_head;	/* hart 0: bytes written so far */
	char h0log[BEAT_H0LOG];

	struct beat_battery battery;	/* hart 0 */
};

#endif
