/* The board as a USB keyboard (board_usbkbd.h). TinyUSB through esp_tinyusb, one HID interface, the boot keyboard
 * report (8 bytes, no report ID), so BIOS menus and every OS take it without a driver.
 *
 * Sending: taps go into a small ring as two reports each (press, release). One report is in flight at a time; when
 * the host has taken it, tud_hid_report_complete_cb (on TinyUSB's task) sends the next. No timers, no polling. */
#include "board_usbkbd.h"

#include <stdio.h>
#include <string.h>

#include "class/hid/hid_device.h"
#include "freertos/FreeRTOS.h"
#include "boarddrv.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"

static const uint8_t REPORT_DESC[] = {TUD_HID_REPORT_DESC_KEYBOARD()};

#define CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN)
/* bInterval: full speed counts in ms (1 = 1 ms); high speed is 2^(n-1) x 125 us (4 = 1 ms). The S31's port is
 * high-speed, but a full-speed hub or host gets the full-speed one. */
static const uint8_t CFG_FS[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, CFG_LEN, 0, 100),
    TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_KEYBOARD, sizeof(REPORT_DESC), 0x81, 8, 1),
};
static const uint8_t CFG_HS[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, CFG_LEN, 0, 100),
    TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_KEYBOARD, sizeof(REPORT_DESC), 0x81, 8, 4),
};

typedef struct {
    uint8_t mods, usage;
} rep_t;
#define RING 32 /* reports: 16 taps */
static rep_t s_ring[RING];
static int s_head, s_tail; /* s_head == s_tail: empty */
static bool s_inflight, s_on;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static boarddrv_t *s_drv;
static void (*s_changed)(void);

static void on_event(tinyusb_event_t *e, void *arg) {
    (void)e, (void)arg;
    if (s_changed) s_changed();
}

/* Send the next report if none is in flight. Any task; TinyUSB serialises the endpoint itself. */
static void pump(void) {
    rep_t r;
    if (!tud_hid_ready()) return; /* not configured, or busy: the complete callback pumps again */
    taskENTER_CRITICAL(&s_mux);
    bool go = !s_inflight && s_head != s_tail;
    if (go) {
        r = s_ring[s_tail];
        s_tail = (s_tail + 1) % RING;
        s_inflight = true;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (!go) return;
    uint8_t keys[6] = {r.usage};
    if (!tud_hid_keyboard_report(0, r.mods, r.usage ? keys : NULL)) {
        taskENTER_CRITICAL(&s_mux);
        s_inflight = false;
        taskEXIT_CRITICAL(&s_mux);
    }
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len) {
    (void)instance, (void)report, (void)len;
    taskENTER_CRITICAL(&s_mux);
    s_inflight = false;
    taskEXIT_CRITICAL(&s_mux);
    pump();
}

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance) {
    (void)instance;
    return REPORT_DESC;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, uint8_t *buf, uint16_t len) {
    (void)instance, (void)id, (void)type, (void)buf, (void)len;
    return 0;
}

/* the host's LED report (Caps Lock and friends): not shown */
void tud_hid_set_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, uint8_t const *buf, uint16_t len) {
    (void)instance, (void)id, (void)type, (void)buf, (void)len;
}

bool board_usbkbd_on(void (*changed)(void), char *err, int errn) {
    if (s_on) return true;
    if (!s_drv) s_drv = boarddrv_register("usb", BOARDDRV_NO_SLEEP, 0);
    s_changed = changed;
    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG(on_event);
    cfg.descriptor.full_speed_config = CFG_FS;
#if TUD_OPT_HIGH_SPEED
    cfg.descriptor.high_speed_config = CFG_HS;
#endif
    cfg.pm_lock_enable = false; /* sleep is BoardDrv's: busy below */
    s_head = s_tail = 0;
    s_inflight = false;
    boarddrv_busy(s_drv); /* USB stops answering the host in light sleep */
    esp_err_t e = tinyusb_driver_install(&cfg);
    if (e != ESP_OK) {
        boarddrv_idle(s_drv);
        snprintf(err, (size_t)errn, "USB didn't start (%s)", esp_err_to_name(e));
        boarddrv_set_ready(s_drv, false, err);
        return false;
    }
    s_on = true;
    boarddrv_set_ready(s_drv, true, NULL);
    return true;
}

void board_usbkbd_off(void) {
    if (!s_on) return;
    tinyusb_driver_uninstall();
    s_changed = NULL;
    s_on = false;
    boarddrv_set_ready(s_drv, false, NULL);
    boarddrv_idle(s_drv);
}

bool board_usbkbd_is_on(void) { return s_on; }

bool board_usbkbd_connected(void) { return s_on && tud_mounted() && !tud_suspended(); }

bool board_usbkbd_tap(uint8_t mods, uint8_t usage) {
    if (!board_usbkbd_connected()) return false;
    taskENTER_CRITICAL(&s_mux);
    int used = (s_head - s_tail + RING) % RING;
    bool room = used <= RING - 3;
    if (room) {
        s_ring[s_head] = (rep_t){mods, usage};
        s_head = (s_head + 1) % RING;
        s_ring[s_head] = (rep_t){0, 0}; /* release: nothing held */
        s_head = (s_head + 1) % RING;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (room) pump();
    return room;
}
