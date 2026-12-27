/* TCA8418 keyboard controller on I2C (SDA 13, SCL 12, addr 0x34), RST GPIO 6, INT GPIO 7.
 * Interrupt driven: the INT line wakes the scan task, so idle costs nothing and a key reaches the UI in ~1 ms. INT
 * stays low until the events are read.
 *
 * Lit: a falling-edge interrupt, and the task also looks at the line every 50 ms (a safety net).
 * Dark (board_keyboard_set_dark): the chip light-sleeps, and an edge can be lost then. So INT becomes a low-level
 * interrupt and a light-sleep wake source: a key press wakes the chip at once. A level interrupt fires again and again
 * for as long as the line is low, so the handler switches it off and the task switches it back on after reading the
 * keys (an earlier try without that froze the board on a real key press: the handler never stopped). The safety poll
 * is then 2 s. A line stuck low would keep the chip from sleeping at all: then the wake source is dropped and the line
 * polled every 200 ms until it is high again (after_read_dark). */
#include <string.h>

#include "board.h"
#include "boarddrv.h"
#include "boardwatch.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PIN_SCL 12
#define PIN_SDA 13
#define PIN_KRST 6
#define PIN_KINT 7

#define TCA_ADDR 0x34
#define REG_CFG 0x01
#define REG_INT_STAT 0x02
#define REG_KEY_LCK_EC 0x03
#define REG_KEY_EVENT 0x04
#define REG_KP_GPIO1 0x1D
#define REG_KP_GPIO2 0x1E
#define REG_KP_GPIO3 0x1F

static i2c_master_dev_handle_t s_tca;
static i2c_master_bus_handle_t s_bus;
static board_key_cb s_cb;
static TaskHandle_t s_task;

static esp_err_t tca_write(uint8_t reg, uint8_t val) {
    uint8_t b[2] = {reg, val};
    return i2c_master_transmit(s_tca, b, 2, 50);
}
static esp_err_t tca_read(uint8_t reg, uint8_t *val) { return i2c_master_transmit_receive(s_tca, &reg, 1, val, 1, 50); }

#define POLL_LIT_MS 50
#define POLL_DARK_MS 2000  /* the safety net while dark; well inside the 10 s watchdog */
#define POLL_STUCK_MS 200  /* dark with INT stuck low: polled, as before the wake source */
#define STUCK_POLLS 3      /* INT still low after reading, this many polls in a row: stuck */

/* The dark/lit setup of INT is changed only by the keys task (board_keyboard_set_dark asks for it), so it never races
 * with the task's own changes below. */
static volatile bool s_want_dark;
static volatile bool s_level; /* INT is a level interrupt (dark): the handler switches it off */
static bool s_wake_src;       /* INT is a light-sleep wake source */
static int s_stuck;           /* polls in a row with INT still low after reading */
static int s_poll_ms = POLL_LIT_MS;
static bool s_test_stuck;     /* board_keyboard_test_stuck: the ESP holds INT low itself */

void board_keyboard_set_dark(bool dark) {
    s_want_dark = dark;
    if (s_task) xTaskNotifyGive(s_task);
}

static void IRAM_ATTR on_int(void *arg) {
    if (s_level) gpio_intr_disable(PIN_KINT); /* the task switches it on again once INT is high */
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    if (woken) portYIELD_FROM_ISR();
}

static void set_wake_src(bool on) {
    if (on == s_wake_src) return;
    s_wake_src = on;
    if (on) {
        gpio_wakeup_enable(PIN_KINT, GPIO_INTR_LOW_LEVEL); /* also makes the interrupt low-level */
        esp_sleep_enable_gpio_wakeup();
    } else {
        gpio_wakeup_disable(PIN_KINT);
    }
}

static void apply_dark(bool dark) {
    s_stuck = 0;
    if (dark) {
        s_level = true;
        set_wake_src(true);
        s_poll_ms = POLL_DARK_MS;
    } else {
        set_wake_src(false);
        gpio_set_intr_type(PIN_KINT, GPIO_INTR_NEGEDGE);
        s_level = false;
        gpio_intr_enable(PIN_KINT); /* in case the handler had switched it off */
        s_poll_ms = POLL_LIT_MS;
    }
}

static void drain(void) {
    uint8_t ec = 0;
    if (tca_read(REG_KEY_LCK_EC, &ec) != ESP_OK) return;
    for (int n = ec & 0x0F; n > 0; n--) {
        uint8_t ev;
        if (tca_read(REG_KEY_EVENT, &ev) != ESP_OK || ev == 0) break;
        int code = ev & 0x7F;
        if (code >= 1 && code <= 40 && s_cb) s_cb((code - 1) / 10, (code - 1) % 10, (ev & 0x80) != 0);
    }
    tca_write(REG_INT_STAT, 0x01);
}

/* Dark, after reading: the interrupt back on once INT is high. A line that stays low (the controller stuck, reads
 * failing, a pin fault) would wake the chip the moment it tried to sleep, and the battery would drain without a
 * sign: after STUCK_POLLS polls the wake source goes and the line is polled instead, until it is high again. */
static void after_read_dark(void) {
    if (gpio_get_level(PIN_KINT)) {
        if (!s_wake_src) {
            ESP_LOGI("kbd", "keyboard INT high again: a key press wakes the chip");
            set_wake_src(true);
            s_poll_ms = POLL_DARK_MS;
        }
        s_stuck = 0;
        gpio_intr_enable(PIN_KINT);
    } else if (s_wake_src && ++s_stuck >= STUCK_POLLS) {
        ESP_LOGW("kbd", "keyboard INT stuck low: polling while dark");
        set_wake_src(false);
        s_poll_ms = POLL_STUCK_MS;
    }
}

static void key_task(void *arg) {
    boardwatch_t *watch = boardwatch_add("keys"); /* the loop wakes at least every poll (50 ms lit, 2 s dark) */
    for (;;) {
        boardwatch_feed(watch);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_poll_ms));
        if (s_want_dark != s_level) apply_dark(s_want_dark);
        for (int i = 0; i < 8 && gpio_get_level(PIN_KINT) == 0; i++) drain();
        if (s_level) after_read_dark();
    }
}

/* Test (`sleep stuckkey on|off`): hold INT low from the ESP side, as a stuck controller would. INT is open-drain with
 * a pull-up, so the ESP can pull it down too; the pin keeps its setup in light sleep. */
/* Before deep sleep: no events waiting, so INT is high and the next key press pulls it low (the wake-up). INT must
 * stay high for 300 ms (a key still held would wake the chip as it is let go); gives up after 3 s. */
bool board_keyboard_quiet(void) {
    int high_ms = 0;
    for (int t = 0; t < 3000 && high_ms < 300; t += 10) {
        if (gpio_get_level(PIN_KINT)) {
            high_ms += 10;
        } else {
            high_ms = 0;
            drain();
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return high_ms >= 300;
}

void board_keyboard_test_stuck(bool on) {
    if (on == s_test_stuck) return;
    s_test_stuck = on;
    gpio_set_direction(PIN_KINT, on ? GPIO_MODE_INPUT_OUTPUT_OD : GPIO_MODE_INPUT);
    gpio_set_level(PIN_KINT, on ? 0 : 1);
    if (s_task) xTaskNotifyGive(s_task);
}

/* The controller still has its matrix set up (it loses it if it is reset, e.g. by a floating RST pin). */
bool board_keyboard_configured(void) {
    uint8_t v = 0;
    return s_tca && tca_read(REG_KP_GPIO1, &v) == ESP_OK && v == 0x0F;
}

bool board_keyboard_status(board_kbd_status_t *s) {
    memset(s, 0, sizeof(*s));
    s->int_level = gpio_get_level(PIN_KINT);
    if (!s_tca) return false;
    uint8_t ec = 0;
    s->present = tca_read(REG_KP_GPIO1, &s->gpio1) == ESP_OK;
    if (!s->present) return false;
    tca_read(REG_KP_GPIO2, &s->gpio2);
    tca_read(REG_KP_GPIO3, &s->gpio3);
    tca_read(REG_CFG, &s->cfg);
    tca_read(REG_INT_STAT, &s->int_stat);
    tca_read(REG_KEY_LCK_EC, &ec);
    s->events = ec & 0x0F;
    return true;
}

/* Which 7-bit addresses answer on the keyboard's I2C bus (SCL 12, SDA 13). Returns how many were found. */
int board_i2c_scan(uint8_t *found, int max) {
    if (!s_bus) return 0;
    int n = 0;
    for (uint8_t a = 0x08; a < 0x78 && n < max; a++)
        if (i2c_master_probe(s_bus, a, 20) == ESP_OK) found[n++] = a;
    return n;
}

void board_keyboard_start(board_key_cb cb) {
    s_cb = cb;
    gpio_config_t out = {.pin_bit_mask = 1ULL << PIN_KRST, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&out);
    gpio_set_level(PIN_KRST, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(PIN_KRST, 1);
    vTaskDelay(pdMS_TO_TICKS(5));

    i2c_master_bus_config_t bc = {.i2c_port = -1, .sda_io_num = PIN_SDA, .scl_io_num = PIN_SCL,
                                  .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
                                  .flags.enable_internal_pullup = true};
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bc, &bus));
    s_bus = bus;
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = TCA_ADDR,
                              .scl_speed_hz = 400000};
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dc, &s_tca));
    if (tca_write(REG_KP_GPIO1, 0x0F) != ESP_OK) { /* rows R0-R3 */
        ESP_LOGE("kbd", "TCA8418 not responding");
        boarddrv_set_ready(boarddrv_find("keyboard"), false, "TCA8418 not responding");
        return;
    }
    tca_write(REG_KP_GPIO2, 0xFF); /* columns C0-C7 */
    tca_write(REG_KP_GPIO3, 0x03); /* columns C8-C9 */
    uint8_t ev;
    for (int i = 0; i < 16; i++) tca_read(REG_KEY_EVENT, &ev);
    tca_write(REG_INT_STAT, 0x1F);
    tca_write(REG_CFG, 0x01); /* KE_IEN */

    xTaskCreatePinnedToCore(key_task, "keys", 2048, NULL, 10, &s_task, 0);
    boarddrv_set_ready(boarddrv_find("keyboard"), true, NULL);
    gpio_config_t in = {.pin_bit_mask = 1ULL << PIN_KINT, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
                        .intr_type = GPIO_INTR_NEGEDGE};
    gpio_config(&in);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(PIN_KINT, on_int, NULL);
}
