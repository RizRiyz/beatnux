/* Named watchdogs. See boardwatch.h. */
#include "boardwatch.h"

#include <stdbool.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#define MAX_WATCHES 8

struct boardwatch {
    char name[12]; /* a copy in RAM: the interrupt may run while flash (where literals live) is busy */
    esp_task_wdt_user_handle_t user;
    volatile int64_t fed_us; /* read from the watchdog interrupt */
    volatile bool ready;     /* complete: the interrupt reads only ready slots */
};

static DRAM_ATTR struct boardwatch s_watch[MAX_WATCHES];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* "ui" and "keys" register at start-up from both cores, maybe at the same moment: each takes its own slot under the
 * lock (two in one slot would leave one watchdog user never fed: a restart 10 s after every boot). */
boardwatch_t *boardwatch_add(const char *name) {
    int i = -1;
    taskENTER_CRITICAL(&s_lock);
    for (int k = 0; k < MAX_WATCHES && i < 0; k++)
        if (!s_watch[k].name[0]) i = k; /* a free slot: no name */
    if (i >= 0) s_watch[i].name[0] = '-'; /* reserved */
    taskEXIT_CRITICAL(&s_lock);
    if (i < 0) return NULL;
    boardwatch_t *w = &s_watch[i];
    snprintf(w->name, sizeof(w->name), "%s", name[0] ? name : "?");
    w->fed_us = esp_timer_get_time();
    if (esp_task_wdt_add_user(w->name, &w->user) != ESP_OK) {
        w->name[0] = 0; /* give the slot back */
        return NULL;
    }
    w->ready = true;
    return w;
}

void boardwatch_feed(boardwatch_t *w) {
    if (!w) return;
    w->fed_us = esp_timer_get_time();
    esp_task_wdt_reset_user(w->user);
}

const char *IRAM_ATTR boardwatch_stalest(void) {
    const char *name = NULL;
    int64_t oldest = INT64_MAX;
    for (int i = 0; i < MAX_WATCHES; i++)
        if (s_watch[i].ready && s_watch[i].fed_us < oldest) oldest = s_watch[i].fed_us, name = s_watch[i].name;
    return name;
}
