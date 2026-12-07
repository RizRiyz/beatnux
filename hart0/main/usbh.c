/* beat-hart0: the chip's own USB port as a host, for Linux (beat-usb).
 *
 * ESP-IDF's USB host library with two class drivers from the component
 * registry: HID (keyboards, mice, game pads) and mass storage (sticks, card
 * readers).  Off until Linux asks (include/beat_link.h, struct beat_usbh).
 *
 *   HID: Linux gets the report descriptor and the raw reports and runs its own
 *        HID parser, so any HID device works as it would on a USB port.
 *   storage: virtio-blk device BEAT_USBH_VDEV (virtio.c); its reads and
 *        writes come here (usbh_disk_rw) on the virtio task.
 *
 * Tasks: the library's (handles the port), the class drivers' own background
 * tasks, and ours, which does everything that may block: the drivers'
 * callbacks only queue events for it (a callback that waited on a device
 * would stall the task that finishes that device's transfers).
 *
 * The board can't put 5 V on the port: a powered hub, or a device with its
 * own power.  Hubs are on (sdkconfig.defaults). */
#include <string.h>
#include <wchar.h>
#include "board_usbkbd.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/msc_host.h"
#include "esp_blockdev.h"
#include "soc/usb_dwc_struct.h"
#include "beat_layout.h"
#include "beat_link.h"
#include "link.h"
#include "usbh.h"
#include "virtio.h"

#define TAG "usbh"

static struct beat_link *const L = (struct beat_link *)BEAT_SHARED_ADDR;

enum { EV_KICK, EV_HID_NEW, EV_HID_GONE, EV_MSC_NEW, EV_MSC_GONE, EV_LIB_DONE };
struct ev {
	int type;
	void *h;		/* hid_host_device_handle_t, msc_host_device_handle_t */
	uint8_t addr;		/* EV_MSC_NEW */
};

static QueueHandle_t s_q;
static volatile bool s_on;		/* the library and the drivers are installed */
static volatile bool s_stop;		/* the drivers are out: the library task frees and uninstalls */
static TaskHandle_t s_lib_task;
static hid_host_device_handle_t s_hid[BEAT_USBH_HID];

/* the storage device: s_disk_lock keeps it from going while a request uses it */
static SemaphoreHandle_t s_disk_lock;
static msc_host_device_handle_t s_msc;
static esp_blockdev_handle_t s_bdl;
static uint64_t s_disk_sectors;
#define DISK_CHUNK	(16 * 1024)	/* the driver's transfer buffer (internal RAM) grows to this */

static void post(int type, void *h, uint8_t addr)
{
	struct ev e = { .type = type, .h = h, .addr = addr };
	xQueueSend(s_q, &e, portMAX_DELAY);
}

static void ascii(char *dst, size_t n, const wchar_t *a, const wchar_t *b)
{
	size_t k = 0;
	for (int w = 0; w < 2; w++) {
		const wchar_t *s = w ? b : a;
		if (w && k && s[0] && k < n - 1)
			dst[k++] = ' ';
		for (int i = 0; s[i] && i < 32 && k < n - 1; i++)
			dst[k++] = s[i] >= 0x20 && s[i] < 0x7f ? (char)s[i] : '?';
	}
	dst[k] = 0;
}

/* ---- HID ---- */

static int hid_slot(hid_host_device_handle_t h)
{
	for (int i = 0; i < BEAT_USBH_HID; i++)
		if (s_hid[i] == h)
			return i;
	return -1;
}

/* the driver's task: an input report (straight into the ring), or the device went */
static void hid_iface_cb(hid_host_device_handle_t h, const hid_host_interface_event_t event, void *arg)
{
	int slot = (int)(intptr_t)arg;
	struct beat_usbh *u = &L->usbh;

	if (event == HID_HOST_INTERFACE_EVENT_INPUT_REPORT) {
		uint8_t buf[BEAT_USBH_REP + 64];
		size_t len = 0;
		if (hid_host_device_get_raw_input_report_data(h, buf, sizeof(buf), &len) != ESP_OK || !len)
			return;
		uint32_t head = u->rep_head;
		if (head - __atomic_load_n(&u->rep_tail, __ATOMIC_ACQUIRE) >= BEAT_USBH_REPS) {
			u->rep_dropped++;
		} else {
			struct beat_usbh_rep *r = &u->rep[head % BEAT_USBH_REPS];
			r->slot = slot;
			r->gen = (uint8_t)u->hid[slot].gen;
			r->len = len > BEAT_USBH_REP ? BEAT_USBH_REP : len;
			memcpy(r->data, buf, r->len);
			__atomic_store_n(&u->rep_head, head + 1, __ATOMIC_RELEASE);
		}
		link_ring_linux(BEAT_EV_USBH_NEWS);
	} else if (event == HID_HOST_INTERFACE_EVENT_DISCONNECTED) {
		post(EV_HID_GONE, h, 0);
	}
}

static void hid_driver_cb(hid_host_device_handle_t h, const hid_host_driver_event_t event, void *arg)
{
	if (event == HID_HOST_DRIVER_EVENT_CONNECTED)
		post(EV_HID_NEW, h, 0);
}

static void hid_gone(hid_host_device_handle_t h);

static void hid_new(hid_host_device_handle_t h)
{
	struct beat_usbh_hid *s;
	int slot = hid_slot(NULL);

	if (slot < 0) {
		ESP_LOGW(TAG, "HID: all %d slots taken", BEAT_USBH_HID);
		return;
	}
	s = &L->usbh.hid[slot];
	const hid_host_device_config_t cfg = { .callback = hid_iface_cb, .callback_arg = (void *)(intptr_t)slot };
	if (hid_host_device_open(h, &cfg) != ESP_OK)
		return;
	hid_host_dev_params_t p;
	hid_host_dev_info_t info;
	size_t dlen = 0;
	uint8_t *desc = hid_host_get_report_descriptor(h, &dlen);
	if (hid_host_device_get_params(h, &p) != ESP_OK || !desc || !dlen || dlen > BEAT_USBH_DESC) {
		ESP_LOGW(TAG, "HID: no usable report descriptor (%u bytes)", (unsigned)dlen);
		hid_host_device_close(h);
		return;
	}
	memset(&info, 0, sizeof(info));
	hid_host_get_device_info(h, &info);
	s->vid = info.VID;
	s->pid = info.PID;
	s->subclass = p.sub_class;
	s->proto = p.proto;
	s->iface = p.iface_num;
	s->addr = p.addr;
	ascii(s->name, sizeof(s->name), info.iManufacturer, info.iProduct);
	memcpy(s->desc, desc, dlen);
	s->desc_len = dlen;
	s_hid[slot] = h;
	/* announced first: its reports carry the new gen */
	__atomic_store_n(&s->present, 1, __ATOMIC_RELEASE);
	__atomic_fetch_add(&s->gen, 1, __ATOMIC_RELEASE);
	link_ring_linux(BEAT_EV_USBH_NEWS);
	/* the report protocol (the device's own descriptor), which a device starts in */
	if (hid_host_device_start(h) != ESP_OK) {
		hid_gone(h);
		return;
	}
	ESP_LOGI(TAG, "HID %d: %04x:%04x %s, interface %u", slot, s->vid, s->pid, s->name, s->iface);
}

static void hid_gone(hid_host_device_handle_t h)
{
	int slot = hid_slot(h);

	if (slot < 0)
		return;
	s_hid[slot] = NULL;
	__atomic_store_n(&L->usbh.hid[slot].present, 0, __ATOMIC_RELEASE);
	__atomic_fetch_add(&L->usbh.hid[slot].gen, 1, __ATOMIC_RELEASE);
	link_ring_linux(BEAT_EV_USBH_NEWS);
	hid_host_device_close(h);
	ESP_LOGI(TAG, "HID %d: gone", slot);
}

/* Linux's output reports: a keyboard's LEDs (a control transfer each) */
static void hid_outputs(void)
{
	struct beat_usbh *u = &L->usbh;
	uint32_t head = __atomic_load_n(&u->out_head, __ATOMIC_ACQUIRE), tail = u->out_tail;

	for (; tail != head; tail++) {
		struct beat_usbh_out *o = &u->out[tail % BEAT_USBH_OUTS];
		if (o->slot >= BEAT_USBH_HID || !s_hid[o->slot] || o->gen != (uint8_t)u->hid[o->slot].gen)
			continue;
		uint8_t buf[BEAT_USBH_OUT + 1];
		size_t n = 0;
		if (o->id)
			buf[n++] = o->id;
		memcpy(buf + n, o->data, o->len > BEAT_USBH_OUT ? BEAT_USBH_OUT : o->len);
		n += o->len > BEAT_USBH_OUT ? BEAT_USBH_OUT : o->len;
		hid_class_request_set_report(s_hid[o->slot], o->type, o->id, buf, n);
	}
	__atomic_store_n(&u->out_tail, tail, __ATOMIC_RELEASE);
}

/* ---- storage ---- */

static void msc_cb(const msc_host_event_t *e, void *arg)
{
	if (e->event == MSC_DEVICE_CONNECTED)
		post(EV_MSC_NEW, NULL, e->device.address);
	else if (e->event == MSC_DEVICE_DISCONNECTED)
		post(EV_MSC_GONE, e->device.handle, 0);
}

static void msc_new(uint8_t addr)
{
	struct beat_usbh *u = &L->usbh;
	msc_host_device_handle_t dev = NULL;
	msc_host_device_info_t info;
	esp_blockdev_handle_t bdl = NULL;
	esp_err_t e;

	if (s_msc) {
		ESP_LOGW(TAG, "storage: one at a time (address %u ignored)", addr);
		return;
	}
	e = msc_host_install_device(addr, &dev);
	if (e == ESP_OK)
		e = msc_host_get_device_info(dev, &info);
	if (e == ESP_OK && info.sector_size != 512)
		e = ESP_ERR_NOT_SUPPORTED;	/* virtio-blk: 512-byte sectors */
	if (e == ESP_OK)
		e = msc_host_get_blockdev(dev, &bdl);
	if (e != ESP_OK) {
		ESP_LOGW(TAG, "storage at %u: %s", addr, esp_err_to_name(e));
		u->disk_err = e;
		if (dev)
			msc_host_uninstall_device(dev);
		return;
	}
	xSemaphoreTake(s_disk_lock, portMAX_DELAY);
	s_msc = dev;
	s_bdl = bdl;
	s_disk_sectors = info.sector_count;
	xSemaphoreGive(s_disk_lock);
	ascii(u->disk_name, sizeof(u->disk_name), info.iManufacturer, info.iProduct);
	u->disk_err = 0;
	__atomic_store_n(&u->disk_kb, info.sector_count / 2, __ATOMIC_RELEASE);
	virtio_usb_disk(info.sector_count);
	link_ring_linux(BEAT_EV_USBH_NEWS);
	ESP_LOGI(TAG, "storage: %s, %u MiB", u->disk_name, (unsigned)(info.sector_count / 2048));
}

static void msc_gone(msc_host_device_handle_t dev)
{
	if (!dev || dev != s_msc)
		return;
	virtio_usb_disk(0);
	xSemaphoreTake(s_disk_lock, portMAX_DELAY);	/* the request in flight fails and lets go */
	s_msc = NULL;
	s_disk_sectors = 0;
	esp_blockdev_handle_t bdl = s_bdl;
	s_bdl = NULL;
	xSemaphoreGive(s_disk_lock);
	if (bdl)
		msc_host_release_blockdev(bdl);
	msc_host_uninstall_device(dev);
	__atomic_store_n(&L->usbh.disk_kb, 0, __ATOMIC_RELEASE);
	L->usbh.disk_name[0] = 0;
	link_ring_linux(BEAT_EV_USBH_NEWS);
	ESP_LOGI(TAG, "storage: gone");
}

bool usbh_disk_rw(bool write, uint64_t sector, uint8_t *buf, uint32_t len)
{
	bool ok = true;

	xSemaphoreTake(s_disk_lock, portMAX_DELAY);
	if (!s_bdl || len % 512 || sector > s_disk_sectors || len / 512 > s_disk_sectors - sector)
		ok = false;
	/* the driver copies through its own buffer: Linux's RAM (PSRAM) is fine here */
	for (uint32_t done = 0; ok && done < len; done += DISK_CHUNK) {
		uint32_t n = len - done < DISK_CHUNK ? len - done : DISK_CHUNK;
		uint64_t at = (sector * 512) + done;
		ok = (write ? s_bdl->ops->write(s_bdl, buf + done, at, n)
			    : s_bdl->ops->read(s_bdl, buf + done, n, at, n)) == ESP_OK;
	}
	xSemaphoreGive(s_disk_lock);
	return ok;
}

bool usbh_disk_sync(void)
{
	bool ok;

	xSemaphoreTake(s_disk_lock, portMAX_DELAY);
	ok = s_bdl && (!s_bdl->ops->sync || s_bdl->ops->sync(s_bdl) == ESP_OK);
	xSemaphoreGive(s_disk_lock);
	return ok;
}

/* ---- the library ---- */

/* The root port as the controller sees it, logged when it changes (hart0_log):
 * whether a device pulls D+ or D- up (line), is connected, powered, enabled. */
static void port_watch(void)
{
	static uint32_t last = 0xffffffff;
	usb_dwc_hprt_reg_t p = { .val = USB_OTGHS.hprt_reg.val };
	usb_dwc_gotgctl_reg_t o = { .val = USB_OTGHS.gotgctl_reg.val };
	uint32_t now = p.prtconnsts | p.prtena << 1 | p.prtlnsts << 2 | p.prtpwr << 4 | p.prtspd << 5 |
		       o.conidsts << 7 | o.bsesvld << 8 | o.curmod << 9;

	if (now == last)
		return;
	last = now;
	ESP_LOGI(TAG, "port: connected %u enabled %u line D+%u D-%u power %u speed %u (0 HS 1 FS 2 LS) | id %u b-session %u host %u",
		 p.prtconnsts, p.prtena, p.prtlnsts & 1, p.prtlnsts >> 1, p.prtpwr, p.prtspd, o.conidsts, o.bsesvld,
		 o.curmod);
}

static void lib_task(void *arg)
{
	bool freeing = false;

	for (;;) {
		uint32_t flags = 0;
		usb_host_lib_handle_events(pdMS_TO_TICKS(100), &flags);
		if (!s_stop)
			port_watch();
		usb_host_lib_info_t info = { 0 };
		usb_host_lib_info(&info);
		L->usbh.devices = info.num_devices;
		/* stopping: only once turn_off has taken both drivers out (their
		 * clients' count can read 0 while one is still leaving) */
		if (s_stop) {
			if (!freeing) {
				freeing = true;
				if (usb_host_device_free_all() == ESP_OK)
					break;		/* nothing to free */
			}
			if ((flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) || !info.num_devices)
				break;
		}
	}
	usb_host_uninstall();
	L->usbh.devices = 0;
	s_lib_task = NULL;
	post(EV_LIB_DONE, NULL, 0);
	vTaskDelete(NULL);
}

static void fail(const char *what, esp_err_t e)
{
	snprintf(L->usbh.err, sizeof(L->usbh.err), "%s: %s", what, esp_err_to_name(e));
	ESP_LOGE(TAG, "%s", L->usbh.err);
	__atomic_store_n(&L->usbh.state, BEAT_USBH_FAILED, __ATOMIC_RELEASE);
}

static void turn_off(void);

static void turn_on(bool fsls)
{
	esp_err_t e;

	if (s_on || s_lib_task)
		return;
	if (board_usbkbd_is_on()) {
		snprintf(L->usbh.err, sizeof(L->usbh.err), "the port is a keyboard now (beat-hid off)");
		__atomic_store_n(&L->usbh.state, BEAT_USBH_FAILED, __ATOMIC_RELEASE);
		return;
	}
	const usb_host_config_t hc = { .intr_flags = ESP_INTR_FLAG_LEVEL1, .fsls_only = fsls };
	if ((e = usb_host_install(&hc)) != ESP_OK) {
		fail("host", e);
		return;
	}
	s_on = true;
	s_stop = false;
	xTaskCreate(lib_task, "usb-lib", 3072, NULL, 9, &s_lib_task);
	const hid_host_driver_config_t hd = {
		.create_background_task = true, .task_priority = 8, .stack_size = 4096,
		.core_id = tskNO_AFFINITY, .callback = hid_driver_cb,
	};
	const msc_host_driver_config_t md = {
		.create_backround_task = true, .task_priority = 8, .stack_size = 4096,
		.core_id = tskNO_AFFINITY, .callback = msc_cb,
	};
	if ((e = hid_host_install(&hd)) != ESP_OK) {
		turn_off();
		fail("HID driver", e);
		return;
	}
	if ((e = msc_host_install(&md)) != ESP_OK) {
		turn_off();
		fail("storage driver", e);
		return;
	}
	L->usbh.err[0] = 0;
	__atomic_store_n(&L->usbh.state, BEAT_USBH_ON, __ATOMIC_RELEASE);
	ESP_LOGI(TAG, "on%s", fsls ? " (full/low speed only)" : "");
}

/* Close every device, take the drivers out (their clients go), then the
 * library task frees the devices, uninstalls and says EV_LIB_DONE. */
static void turn_off(void)
{
	if (!s_on)
		return;
	for (int i = 0; i < BEAT_USBH_HID; i++)
		if (s_hid[i])
			hid_gone(s_hid[i]);
	if (s_msc)
		msc_gone(s_msc);
	s_on = false;
	hid_host_uninstall();
	msc_host_uninstall();
	s_stop = true;
	if (s_lib_task)
		usb_host_lib_unblock();
	/* wait for the library to finish (EV_LIB_DONE); other events are stale now */
	struct ev e;
	bool kicked = false;
	while (s_lib_task && xQueueReceive(s_q, &e, pdMS_TO_TICKS(3000)) == pdTRUE) {
		if (e.type == EV_LIB_DONE)
			break;
		kicked |= e.type == EV_KICK;
	}
	if (kicked)
		usbh_kick();
	__atomic_store_n(&L->usbh.state, BEAT_USBH_OFF, __ATOMIC_RELEASE);
	ESP_LOGI(TAG, "off");
}

static void usbh_task(void *arg)
{
	struct beat_usbh *u = &L->usbh;

	for (;;) {
		struct ev e;
		xQueueReceive(s_q, &e, portMAX_DELAY);
		switch (e.type) {
		case EV_KICK: {
			uint32_t cmd = __atomic_exchange_n(&u->cmd, BEAT_USBH_CMD_NONE, __ATOMIC_SEQ_CST);
			if (cmd == BEAT_USBH_CMD_ON || cmd == BEAT_USBH_CMD_ON_FSLS)
				turn_on(cmd == BEAT_USBH_CMD_ON_FSLS);
			else if (cmd == BEAT_USBH_CMD_OFF)
				turn_off();
			if (s_on)
				hid_outputs();
			else
				__atomic_store_n(&u->out_tail, __atomic_load_n(&u->out_head, __ATOMIC_ACQUIRE),
						 __ATOMIC_RELEASE);
			break;
		}
		case EV_HID_NEW:
			if (s_on)
				hid_new(e.h);
			break;
		case EV_HID_GONE:
			hid_gone(e.h);
			break;
		case EV_MSC_NEW:
			if (s_on)
				msc_new(e.addr);
			break;
		case EV_MSC_GONE:
			msc_gone(e.h);
			break;
		}
	}
}

bool usbh_is_on(void)
{
	return s_on || s_lib_task;
}

void usbh_init(void)
{
	memset(&L->usbh, 0, sizeof(L->usbh));
	s_q = xQueueCreate(16, sizeof(struct ev));
	s_disk_lock = xSemaphoreCreateMutex();
	xTaskCreate(usbh_task, "usbh", 4096, NULL, 7, NULL);
}

void usbh_kick(void)
{
	struct ev e = { .type = EV_KICK };
	if (s_q)
		xQueueSend(s_q, &e, 0);
}

void IRAM_ATTR usbh_kick_from_isr(BaseType_t *woken)
{
	struct ev e = { .type = EV_KICK };
	if (s_q)
		xQueueSendFromISR(s_q, &e, woken);
}
