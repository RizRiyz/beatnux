/* Named watchdogs for the loops that must keep turning (ui, keys). A loop registers once and feeds every pass; if it
 * stops for longer than the task watchdog's timeout (10 s), the board restarts and the crash trail says which one was
 * stuck ("watchdog: ui stuck"), instead of only "watchdog". Built on ESP-IDF's task-watchdog users. */
#pragma once
#include <stddef.h>

typedef struct boardwatch boardwatch_t;

boardwatch_t *boardwatch_add(const char *name); /* up to 11 characters; NULL if full */
void boardwatch_feed(boardwatch_t *w);

/* From the watchdog interrupt: the watched loop fed longest ago, or NULL. IRAM, no locks, no allocation. */
const char *boardwatch_stalest(void);
