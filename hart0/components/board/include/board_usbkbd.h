/* The board as a USB keyboard, through the chip's own USB port (slide switch S1 on "ED": docs/HARDWARE.md).
 *
 * Off until something turns it on; while on, the USB peripheral runs and the board stays out of light sleep (the
 * BoardDrv "usb" is busy). Keys are taps: a press report and then a release, sent in order. Built only with
 * CONFIG_BEAT_USB_KEYBOARD. Call from tasks, not interrupts. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* HID modifier bits (the report's first byte) */
#define USBKBD_CTRL 0x01
#define USBKBD_SHIFT 0x02
#define USBKBD_ALT 0x04

/* Start the USB device. changed (optional) runs on the USB driver's task whenever a computer takes the keyboard,
 * lets it go or puts it to sleep: ask board_usbkbd_connected() then. false (and err filled) if the driver can't be
 * installed. On again while on: true. */
bool board_usbkbd_on(void (*changed)(void), char *err, int errn);
void board_usbkbd_off(void);
bool board_usbkbd_is_on(void);

/* A computer has configured the keyboard (and hasn't put it to sleep): keys can be sent. */
bool board_usbkbd_connected(void);

/* Queue one tap of a HID usage (0x04 'a' .. 0x52 Up) with HID modifier bits. false if not connected or the queue
 * is full (16 taps). */
bool board_usbkbd_tap(uint8_t mods, uint8_t usage);
