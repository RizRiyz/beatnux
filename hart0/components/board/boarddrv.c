/* BoardDrv. See boarddrv.h. */
#include "boarddrv.h"

#include <stdio.h>
#include <string.h>

#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define MAX_DRIVERS 20

struct boarddrv {
    char name[16];
    unsigned needs;
    int linger_ms;
    bool ready;
    char err[40];
    int busy;           /* nested busy count */
    bool held;          /* the needs are taken (busy, or lingering after the last idle) */
    uint32_t holds;     /* times the needs were taken (a burst of jobs inside the linger counts once) */
    int64_t held_since; /* when the needs were taken */
    int64_t held_us;    /* total time the needs were held, earlier holds */
    esp_pm_lock_handle_t cpu, awake;
    esp_timer_handle_t linger;
    /* device power (boarddrv_set_power) */
    boarddrv_resume_fn resume;
    boarddrv_suspend_fn suspend;
    void *ctx;
    SemaphoreHandle_t power_mx; /* one use/release at a time, hooks included, without holding up other drivers */
    int uses;
    bool on;
    uint32_t suspends; /* times it was switched off */
};

static struct boarddrv s_drv[MAX_DRIVERS];
static int s_n;
static SemaphoreHandle_t s_mx;

static void lock(void) {
    if (!s_mx) s_mx = xSemaphoreCreateRecursiveMutex(); /* first use is at board init, before other tasks */
    xSemaphoreTakeRecursive(s_mx, portMAX_DELAY);
}
static void unlock(void) { xSemaphoreGiveRecursive(s_mx); }

static void take(boarddrv_t *d) {
    if (d->held) return;
    d->holds++;
    if (d->cpu) esp_pm_lock_acquire(d->cpu);
    if (d->awake) esp_pm_lock_acquire(d->awake);
    d->held = true;
    d->held_since = esp_timer_get_time();
}

static void give(boarddrv_t *d) {
    if (!d->held) return;
    if (d->awake) esp_pm_lock_release(d->awake);
    if (d->cpu) esp_pm_lock_release(d->cpu);
    d->held = false;
    d->held_us += esp_timer_get_time() - d->held_since;
}

static void linger_done(void *arg) {
    boarddrv_t *d = arg;
    lock();
    if (d->busy == 0) give(d); /* busy again meanwhile: keep holding */
    unlock();
}

boarddrv_t *boarddrv_register(const char *name, unsigned needs, int linger_ms) {
    lock();
    boarddrv_t *d = NULL;
    for (int i = 0; i < s_n; i++)
        if (!strcmp(s_drv[i].name, name)) d = &s_drv[i];
    if (!d && s_n < MAX_DRIVERS) {
        d = &s_drv[s_n++];
        memset(d, 0, sizeof(*d));
        snprintf(d->name, sizeof(d->name), "%s", name);
        d->needs = needs;
        d->linger_ms = linger_ms < 0 ? 0 : linger_ms;
        /* the locks carry the driver's name: esp_pm_dump_locks shows it too */
        if (needs & BOARDDRV_CPU_MAX) esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, d->name, &d->cpu);
        if (needs & BOARDDRV_NO_SLEEP) esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, d->name, &d->awake);
        if (d->linger_ms) {
            const esp_timer_create_args_t ta = {.callback = linger_done, .arg = d, .name = "boarddrv"};
            esp_timer_create(&ta, &d->linger);
        }
    }
    unlock();
    return d;
}

boarddrv_t *boarddrv_find(const char *name) {
    boarddrv_t *d = NULL;
    lock();
    for (int i = 0; name && i < s_n; i++)
        if (!strcmp(s_drv[i].name, name)) d = &s_drv[i];
    unlock();
    return d;
}

void boarddrv_set_ready(boarddrv_t *d, bool ready, const char *err) {
    if (!d) return;
    lock();
    d->ready = ready;
    snprintf(d->err, sizeof(d->err), "%s", ready || !err ? "" : err);
    unlock();
}

bool boarddrv_ready(const boarddrv_t *d) { return d && d->ready; }
bool boarddrv_ready_by_name(const char *name) { return boarddrv_ready(boarddrv_find(name)); }

void boarddrv_busy(boarddrv_t *d) {
    if (!d) return;
    lock();
    if (d->busy++ == 0) {
        if (d->linger) esp_timer_stop(d->linger); /* still lingering from the last job: keep the hold */
        take(d);
    }
    unlock();
}

void boarddrv_idle(boarddrv_t *d) {
    if (!d) return;
    lock();
    if (d->busy > 0 && --d->busy == 0) {
        if (d->linger) esp_timer_start_once(d->linger, (uint64_t)d->linger_ms * 1000);
        else give(d);
    }
    unlock();
}

void boarddrv_set_power(boarddrv_t *d, boarddrv_resume_fn resume, boarddrv_suspend_fn suspend, void *ctx, bool on) {
    if (!d) return;
    lock();
    if (!d->power_mx) d->power_mx = xSemaphoreCreateMutex();
    d->resume = resume;
    d->suspend = suspend;
    d->ctx = ctx;
    d->on = on;
    unlock();
}

bool boarddrv_use(boarddrv_t *d) {
    if (!d || !d->power_mx) return d != NULL; /* no hooks: nothing to switch */
    xSemaphoreTake(d->power_mx, portMAX_DELAY);
    bool ok = d->on || !d->resume || d->resume(d->ctx);
    if (ok) {
        d->on = true;
        d->uses++;
    }
    xSemaphoreGive(d->power_mx);
    return ok;
}

void boarddrv_release(boarddrv_t *d) {
    if (!d || !d->power_mx) return;
    xSemaphoreTake(d->power_mx, portMAX_DELAY);
    if (d->uses > 0 && --d->uses == 0 && d->on) {
        if (d->suspend) d->suspend(d->ctx);
        d->on = false;
        d->suspends++;
    }
    xSemaphoreGive(d->power_mx);
}

int boarddrv_uses(const boarddrv_t *d) { return d ? d->uses : 0; }

bool boarddrv_describe(int i, char *out, size_t n) {
    lock();
    bool ok = i >= 0 && i < s_n;
    if (ok) {
        boarddrv_t *d = &s_drv[i];
        int64_t total = d->held_us + (d->held ? esp_timer_get_time() - d->held_since : 0);
        char needs[24] = "-";
        if (d->needs) snprintf(needs, sizeof(needs), "%s%s%s", d->needs & BOARDDRV_CPU_MAX ? "cpu" : "",
                               d->needs == (BOARDDRV_CPU_MAX | BOARDDRV_NO_SLEEP) ? "+" : "",
                               d->needs & BOARDDRV_NO_SLEEP ? "awake" : "");
        char dev[32] = "";
        if (d->power_mx)
            snprintf(dev, sizeof(dev), "; %s, %d uses, off %lux", d->on ? "on" : "OFF", d->uses, (unsigned long)d->suspends);
        snprintf(out, n, "%-9s %-5s %-9s %-8s busy %d, %lu holds, held %lld s%s%s%s", d->name, d->ready ? "ready" : "-",
                 needs, d->held ? (d->busy ? "HOLDING" : "linger") : "", d->busy, (unsigned long)d->holds,
                 (long long)(total / 1000000), dev, d->err[0] ? "  " : "", d->err);
    }
    unlock();
    return ok;
}
