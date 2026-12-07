/* BoardDrv: every driver's identity, readiness and power needs in one place. docs/ARCHITECTURE_PLAN.md, step 2.
 *
 * A driver keeps its own typed functions (board_lcd_draw, board_sd_mount, ...). BoardDrv only adds:
 * - a name and a ready flag with the last error, so the shell and apps can ask "is there an SD card?";
 * - power: while a driver is busy it can need the CPU at full speed and/or no light sleep. boarddrv_busy() and
 *   boarddrv_idle() count; the first busy takes the needs, and the last idle gives them back after linger_ms (so a
 *   burst of short jobs, like the SD card's commands, sees one steady clock instead of switching around every job).
 *   No driver creates power-management locks itself: grep esp_pm_lock_create finds only boarddrv.c.
 *
 * - device power (step 13): use/release mean "I need this device on". A driver that has power hooks is resumed by
 *   the first use, before boarddrv_use returns, and suspended by the last release. busy/idle is about the chip
 *   (clock, sleep) while one job runs; use/release is about the device itself, for as long as someone needs it.
 *
 * Call busy/idle and use/release from tasks, not from interrupts. `boarddrv` in the shell lists who keeps the board
 * awake and which devices are on. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BOARDDRV_CPU_MAX 1  /* CPU at its highest clock while busy */
#define BOARDDRV_NO_SLEEP 2 /* no automatic light sleep while busy */

typedef struct boarddrv boarddrv_t;

/* Register once (at init). The same name again returns the same driver. NULL only if the table is full. */
boarddrv_t *boarddrv_register(const char *name, unsigned needs, int linger_ms);
boarddrv_t *boarddrv_find(const char *name);

void boarddrv_set_ready(boarddrv_t *d, bool ready, const char *err); /* err: why not ready (NULL = none) */
bool boarddrv_ready(const boarddrv_t *d);
bool boarddrv_ready_by_name(const char *name); /* false for an unknown name */

void boarddrv_busy(boarddrv_t *d); /* nests: every busy needs its idle */
void boarddrv_idle(boarddrv_t *d);

/* Power hooks. resume: switch the device on, true if it worked; suspend: switch it off. Both run on the task that
 * calls use/release, one at a time for each driver, and may block briefly. on: the device is on now. */
typedef bool (*boarddrv_resume_fn)(void *ctx);
typedef void (*boarddrv_suspend_fn)(void *ctx);
void boarddrv_set_power(boarddrv_t *d, boarddrv_resume_fn resume, boarddrv_suspend_fn suspend, void *ctx, bool on);

bool boarddrv_use(boarddrv_t *d);     /* nests; false if the device could not be resumed (nothing counted) */
void boarddrv_release(boarddrv_t *d); /* every use needs its release */
int boarddrv_uses(const boarddrv_t *d);

/* the shell's list: one line per driver, i = 0.. until it returns false */
bool boarddrv_describe(int i, char *out, size_t n);
