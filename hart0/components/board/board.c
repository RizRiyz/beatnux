/* hhv2 drivers: LCD, backlight, buzzer, RGB LED, battery, flash and SD storage. Pins: docs/HARDWARE.md. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


#include "board.h"
#include "boarddrv.h"
#include "driver/gpio.h"
#include "driver/i2s_pdm.h"
#include "driver/ledc.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_pm.h"
#include "soc/gpio_sig_map.h"
#include "soc/io_mux_reg.h"
#include "esp_rom_gpio.h"
#include "hal/gpio_ll.h"
#include "nvs.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "sdmmc_cmd.h"

static const char *TAG = "board";

#define PIN_SCK 14
#define PIN_MOSI 18
#define PIN_MISO 19
#define PIN_LCD_CS 15
#define PIN_LCD_DC 16
#define PIN_LCD_RST 17
#define PIN_LCD_BL 10
#define PIN_SD_CS 5
#define PIN_RGB 51
#define PIN_BUZZER 52
#define PIN_ADC_VSYS 42
#define PIN_MIC_CLK 38
#define PIN_MIC_DATA 39
#define PIN_MIC_SEL 40

#define LCD_SPI SPI2_HOST
/* PalanuOS ran the panel at 80 MHz; the ILI9341 is specified for ~10 MHz writes and 80 MHz left stale "ghost" blocks on
 * this board (a dropped or corrupted window command). 40 MHz is the common safe overclock. `lcd clock N` changes it live. */
#define LCD_CLK_DEFAULT_MHZ 40
#define LCD_MAX_TRANSFER (BOARD_LCD_W * 48 * 2) /* 30 KB: under the 32 KB SPI DMA limit */

#define FLASH_ROOT "/flash"
#define SD_ROOT "/sd"

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static int s_lcd_mhz = LCD_CLK_DEFAULT_MHZ;
static board_flush_done_cb s_flush_cb;
static void *s_flush_ctx;
static led_strip_handle_t s_led;
static esp_timer_handle_t s_tone_timer;
static adc_oneshot_unit_handle_t s_adc;
static sdmmc_card_t *s_card;
static char s_sd_err[40] = "not tried";
/* The card's SPI clock after it has started (start-up itself is always 400 kHz). The card shares the bus and its long
 * lines with the panel: at 20 MHz it mounted, then writes failed with timeouts and garbled responses (0x105, 0x108).
 * 0 = automatic: 20 MHz (PalanuOS's speed) for a card that passed its first-time test (see sd_speed_test), 8 MHz
 * (the S31 PocketOS's) for one that failed, then 4 and 1 MHz if the card starts but its file system can't be read. */
static int s_sd_khz = 0;
static int s_sd_khz_used;
/* Card commands run with the CPU at full speed and light sleep blocked, held from the first command until 50 ms after
 * the last (the "sd" driver's linger), so a transfer (hundreds of commands) sees one steady clock, as on PalanuOS,
 * which never scales the clock. Tested 2026-11-21: 20 MHz also worked without this hold, so power management was not
 * what broke cards before (docs/HARDWARE.md); the hold stays as a cheap safeguard, since clock switching did corrupt
 * PSRAM once. */
static boarddrv_t *s_sd_drv;
static DRAM_ATTR volatile uint8_t s_sd_writing; /* the write command in progress (24 or 25), 0 if none: for the panic */
static volatile bool s_sd_write_failed; /* a write failed at more than 8 MHz in automatic mode: see sd_learn_slow */
static esp_err_t sd_do_transaction(int slot, sdmmc_command_t *cmd) {
    boarddrv_busy(s_sd_drv);
    bool write = cmd->opcode == 24 || cmd->opcode == 25; /* WRITE_BLOCK, WRITE_MULTIPLE_BLOCK */
    if (write) s_sd_writing = (uint8_t)cmd->opcode;
    esp_err_t e = sdspi_host_do_transaction(slot, cmd);
    if (write) s_sd_writing = 0;
    if (write && e != ESP_OK && !s_sd_khz && s_sd_khz_used > 8000) s_sd_write_failed = true;
    boarddrv_idle(s_sd_drv);
    return e;
}

/* ------------------------------------------------------------------ the card when the board crashes */
/* The card keeps its power through a restart. Cut off in the middle of a write it waits for the rest of its data
 * forever and answers nothing else until it is taken out (docs/HARDWARE.md). So when the board panics, end the write
 * before the restart: take the bus pins from the SPI peripheral, clock out the rest of the block (0xFF: the card
 * rejects it on its CRC, so nothing half-written is kept), send the stop token, wait while the card is busy, and
 * deselect it. Plain GPIO from the panic handler: IRAM, no locks, no allocation, nothing from flash. */
static void IRAM_ATTR bb_byte(uint8_t out) {
    for (int b = 7; b >= 0; b--) {
        gpio_ll_set_level(&GPIO, PIN_MOSI, (out >> b) & 1);
        esp_rom_delay_us(1);
        gpio_ll_set_level(&GPIO, PIN_SCK, 1);
        esp_rom_delay_us(1);
        gpio_ll_set_level(&GPIO, PIN_SCK, 0);
    }
}

static void IRAM_ATTR bb_take_pins(void) {
    static const DRAM_ATTR uint8_t OUT[] = {PIN_SCK, PIN_MOSI, PIN_SD_CS, PIN_LCD_CS};
    for (int i = 0; i < 4; i++) {
        gpio_ll_func_sel(&GPIO, OUT[i], PIN_FUNC_GPIO);
        esp_rom_gpio_connect_out_signal(OUT[i], SIG_GPIO_OUT_IDX, false, false);
        gpio_ll_output_enable(&GPIO, OUT[i]);
    }
    gpio_ll_func_sel(&GPIO, PIN_MISO, PIN_FUNC_GPIO);
    gpio_ll_input_enable(&GPIO, PIN_MISO);
    gpio_ll_set_level(&GPIO, PIN_LCD_CS, 1); /* the panel off the bus */
    gpio_ll_set_level(&GPIO, PIN_SCK, 0);
}

void IRAM_ATTR board_sd_panic_safe(void) {
    if (!s_card) return;
    bb_take_pins();
    if (s_sd_writing) {
        gpio_ll_set_level(&GPIO, PIN_SD_CS, 0);
        for (int i = 0; i < 520; i++) bb_byte(0xFF); /* the rest of a 512-byte block, CRC, data response */
        if (s_sd_writing == 25) bb_byte(0xFD);       /* stop a multi-block write */
        for (int i = 0; i < 25000; i++) {              /* busy: data line low while it programs (<= ~250 ms) */
            bb_byte(0xFF);
            if (gpio_ll_get_level(&GPIO, PIN_MISO)) break;
        }
        static DRAM_ATTR const char MSG[] = "sd: a write (CMD%d) was in progress; ended it before the restart\n";
        esp_rom_printf(MSG, s_sd_writing);
    }
    gpio_ll_set_level(&GPIO, PIN_SD_CS, 1);
    bb_byte(0xFF);
}
static void sd_steady_host(sdmmc_host_t *host) {
    if (!s_sd_drv) s_sd_drv = boarddrv_register("sd", BOARDDRV_CPU_MAX | BOARDDRV_NO_SLEEP, 50);
    host->do_transaction = sd_do_transaction;
}
void board_sd_set_khz(int khz) { s_sd_khz = khz <= 0 ? 0 : khz < 400 ? 400 : khz > 20000 ? 20000 : khz; }
int board_sd_khz(void) { return s_sd_khz_used; }

/* ------------------------------------------------------------------ display */
static bool IRAM_ATTR on_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx) {
    return s_flush_cb ? s_flush_cb(s_flush_ctx) : false;
}

void board_lcd_set_flush_cb(board_flush_done_cb cb, void *ctx) {
    s_flush_ctx = ctx;
    s_flush_cb = cb;
}

void board_lcd_draw(int x1, int y1, int x2, int y2, const void *px) {
    esp_lcd_panel_draw_bitmap(s_panel, x1, y1, x2 + 1, y2 + 1, px);
}

void board_backlight(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    /* perceptual curve: low settings stay usable in the dark */
    uint32_t duty = (uint32_t)(pct * pct * 1023 / 10000);
    if (pct > 0 && duty < 4) duty = 4;
    if (!duty) { /* hold the pin low: the PWM clock stops in light sleep */
        ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
        return;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* Light sleep (CONFIG_PM_SLP_DISABLE_GPIO, selected by tickless idle) disconnects every GPIO while the chip sleeps.
 * Pins that hold state for other chips must keep their working configuration: a floating TCA8418 RST resets the
 * keyboard controller (no more key events, and the board froze on a key press), the LCD RST/CS/DC, the SD CS (must
 * stay high), the I2C lines, the backlight (must stay low). Call after every driver is set up. */
void board_sleep_keep_pins(void) {
    static const int KEEP[] = {PIN_SCK, PIN_MOSI, PIN_MISO, PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST, PIN_LCD_BL, PIN_SD_CS,
                               PIN_RGB, PIN_BUZZER, PIN_MIC_SEL, PIN_MIC_CLK,
                               6 /* keyboard RST */, 7 /* keyboard INT */, 12 /* I2C SCL */, 13 /* I2C SDA */,
                               PIN_ADC_VSYS, 43 /* the battery measurement's reference */};
    for (size_t i = 0; i < sizeof(KEEP) / sizeof(KEEP[0]); i++) gpio_sleep_sel_dis((gpio_num_t)KEEP[i]);
}

/* The "lcd" driver's power hooks (BoardDrv use/release; screen.c uses it while lit): the panel's own sleep mode,
 * SLPIN/SLPOUT. Its frame memory is kept, so nothing needs redrawing. The controller wants 120 ms between a sleep in
 * and a sleep out (either way round) and 5 ms after a sleep out before the next command. The ILI9341 driver's
 * disp_sleep waits the full 120 ms every time, which was all of the 121 ms from key to lit screen; these wait only for
 * what the spacing still asks (nothing, unless the screen is woken within 120 ms of going dark). */
static int64_t s_lcd_switched_at = -120000;

static void lcd_wait_spacing(void) {
    int64_t left = s_lcd_switched_at + 120000 - esp_timer_get_time();
    if (left > 0) vTaskDelay(pdMS_TO_TICKS((left + 999) / 1000));
}

static bool lcd_resume(void *ctx) {
    lcd_wait_spacing();
    if (esp_lcd_panel_io_tx_param(s_io, 0x11, NULL, 0) != ESP_OK) return false; /* sleep out */
    s_lcd_switched_at = esp_timer_get_time();
    esp_rom_delay_us(5000);
    return true;
}

static void lcd_suspend(void *ctx) {
    lcd_wait_spacing();
    esp_lcd_panel_io_tx_param(s_io, 0x10, NULL, 0); /* sleep in */
    s_lcd_switched_at = esp_timer_get_time();
}

void board_lcd_sleep(bool on) {
    static bool s_asleep;
    if (on == s_asleep) return;
    if (on)
        lcd_suspend(NULL);
    else if (!lcd_resume(NULL))
        return;
    s_asleep = on;
}

/* ILI9341 "read display power mode" (0Ah): bit 4 sleep out, bit 2 display on; 0x9C when running normally (measured),
 * 0x08 after the controller reset itself. Returns -1 if it can't be read. */
/* Reading from the panel uses MISO, the line the microSD answers on. The S31 PocketOS, whose card works, never reads
 * the panel, so this layer doesn't either (`lcd read on` for diagnostics). board_lcd_refresh() keeps the panel set up
 * without reading it. */
static bool s_lcd_reads;
void board_lcd_allow_reads(bool on) { s_lcd_reads = on; }

int board_lcd_power_mode(void) {
    uint8_t v[2] = {0};
    if (!s_lcd_reads) return -1;
    if (!s_io || esp_lcd_panel_io_rx_param(s_io, 0x0A, v, 2) != ESP_OK) return -1;
    return v[0]; /* measured: 0x9C when running (the second byte is noise) */
}

static void panel_setup(void) {
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    /* verified on the board by PalanuOS: landscape needs swap + mirror, and the panel wants inversion */
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, true, true));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
}

/* Write-only upkeep, instead of reading the controller's state: re-send the settings that matter. Each has no effect on
 * a panel that has them already (SLPOUT is ignored when awake), and puts a panel that reset itself after a supply dip
 * back to work. The caller should redraw now and then (the picture memory of a reset panel is garbage). */
void board_lcd_refresh(void) {
    if (!s_panel) return;
    esp_lcd_panel_io_tx_param(s_io, 0x11, NULL, 0);                    /* sleep out */
    esp_lcd_panel_io_tx_param(s_io, 0x3A, (uint8_t[]){0x55}, 1);       /* 16-bit pixels */
    esp_lcd_panel_swap_xy(s_panel, true);                              /* orientation (MADCTL) */
    esp_lcd_panel_mirror(s_panel, true, true);
    esp_lcd_panel_invert_color(s_panel, true);
    esp_lcd_panel_disp_on_off(s_panel, true);
}

/* The controller lost its setup (a supply dip resets it while the chip runs on): set it up again. The caller must
 * redraw everything. */
void board_lcd_reinit(void) {
    if (!s_panel) return;
    panel_setup();
    esp_lcd_panel_disp_on_off(s_panel, true);
}

static void lcd_attach(void) {
    esp_lcd_panel_io_spi_config_t ioc = {.cs_gpio_num = PIN_LCD_CS, .dc_gpio_num = PIN_LCD_DC, .spi_mode = 0,
                                         .pclk_hz = s_lcd_mhz * 1000 * 1000, .trans_queue_depth = 4,
                                         .lcd_cmd_bits = 8, .lcd_param_bits = 8, .on_color_trans_done = on_color_done};
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI, &ioc, &s_io));
    esp_lcd_panel_dev_config_t pc = {.reset_gpio_num = PIN_LCD_RST, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
                                     .bits_per_pixel = 16};
    ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(s_io, &pc, &s_panel));
    panel_setup();
    ESP_LOGI(TAG, "LCD SPI clock %d MHz", s_lcd_mhz);
}

int board_lcd_clock_mhz(void) { return s_lcd_mhz; }

/* Takes effect in board_init. Rebuilding the SPI device at run time is not safe here: re-added after the SD card's
 * device, it came up about 10x slower (measured), so the clock is a boot-time setting. */
void board_lcd_set_clock_mhz(int mhz) {
    if (mhz <= 0) return; /* not set (or unreadable): keep the default, not the slowest */
    s_lcd_mhz = mhz < 5 ? 5 : mhz > 80 ? 80 : mhz;
}

static void lcd_init(void) {
    spi_bus_config_t bus = {.sclk_io_num = PIN_SCK, .mosi_io_num = PIN_MOSI, .miso_io_num = PIN_MISO,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = LCD_MAX_TRANSFER};
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI, &bus, SPI_DMA_CH_AUTO));
    lcd_attach();

    /* clear to black before the backlight comes on, so no garbage flashes at boot */
    static uint16_t black[BOARD_LCD_W * 16];
    memset(black, 0, sizeof(black));
    for (int y = 0; y < BOARD_LCD_H; y += 16) esp_lcd_panel_draw_bitmap(s_panel, 0, y, BOARD_LCD_W, y + 16, black);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
}

/* ------------------------------------------------------------------ buzzer + LED */
static void tone_off(void *arg) { board_tone_raw(0); }

void board_tone_raw(int freq) {
    if (freq <= 0) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
        return;
    }
    if (freq < 40) freq = 40;
    if (freq > 16000) freq = 16000;
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_1, (uint32_t)freq);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 512);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
}

int board_tone_actual_hz(void) { return (int)ledc_get_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_1); }

void board_tone(int freq, int ms) {
    esp_timer_stop(s_tone_timer);
    if (freq <= 0 || ms <= 0) {
        board_tone_raw(0);
        return;
    }
    board_tone_raw(freq);
    esp_timer_start_once(s_tone_timer, (uint64_t)ms * 1000u);
}

void board_rgb(uint8_t r, uint8_t g, uint8_t b) {
    if (!s_led) return;
    led_strip_set_pixel(s_led, 0, r, g, b);
    led_strip_refresh(s_led);
}

static void pwm_init(void) {
    ledc_timer_config_t bl_t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                                .timer_num = LEDC_TIMER_0, .freq_hz = 20000, .clk_cfg = LEDC_USE_XTAL_CLK};
    ledc_timer_config(&bl_t);
    ledc_channel_config_t bl_c = {.gpio_num = PIN_LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
                                  .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    ledc_channel_config(&bl_c);
    ledc_timer_config_t bz_t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                                .timer_num = LEDC_TIMER_1, .freq_hz = 2700, .clk_cfg = LEDC_USE_XTAL_CLK}; /* crystal: AUTO picked the RC oscillator, 0.5% sharp */
    ledc_timer_config(&bz_t);
    ledc_channel_config_t bz_c = {.gpio_num = PIN_BUZZER, .speed_mode = LEDC_LOW_SPEED_MODE,
                                  .channel = LEDC_CHANNEL_1, .timer_sel = LEDC_TIMER_1, .duty = 0};
    ledc_channel_config(&bz_c);
    esp_timer_create_args_t ta = {.callback = tone_off, .name = "tone"};
    esp_timer_create(&ta, &s_tone_timer);

    led_strip_config_t sc = {.strip_gpio_num = PIN_RGB, .max_leds = 1, .led_model = LED_MODEL_WS2812,
                             .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB};
    led_strip_rmt_config_t rc = {.clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10 * 1000 * 1000};
    if (led_strip_new_rmt_device(&sc, &rc, &s_led) == ESP_OK) led_strip_clear(s_led);
}

/* ------------------------------------------------------------------ battery
 * GPIO42 = ADC1_CH0_N behind a 47k/47k divider. The S31 ADC spans about -2..+2 V (raw 0..4393, 0 V ~ 2196), and an
 * N-side pad reads inverted. Above ~2 V on the pin (VSYS > ~4 V, e.g. USB) it saturates. docs/HARDWARE.md. */
#define ADC_CODE_0V 2196
#define ADC_CODE_SPAN 2197
#define ADC_FS_MV 2000
#define ADC_SAT_MARGIN 8

static int s_bat_raw;

static SemaphoreHandle_t s_vsys_mx;

static void battery_init(void) {
    s_vsys_mx = xSemaphoreCreateMutex();
    adc_oneshot_unit_init_cfg_t u = {.unit_id = ADC_UNIT_1};
    if (adc_oneshot_new_unit(&u, &s_adc) != ESP_OK) {
        s_adc = NULL;
        return;
    }
    adc_oneshot_chan_cfg_t c = {.atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT};
    if (adc_oneshot_config_channel(s_adc, ADC_CHANNEL_0, &c) != ESP_OK) {
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
    }
}

int board_battery_raw(void) { return s_bat_raw; }


bool board_user_pin(int gpio) { return gpio >= BOARD_USER_PIN_FIRST && gpio <= BOARD_USER_PIN_LAST; }

/* GPIO 44..49 are ADC1 channels 2..7 (GPIO 50 is on ADC2, which Wi-Fi may hold). Same unit and settings as the
 * battery channel; the driver serializes the reads. */
int board_user_adc_raw(int gpio) {
    if (!s_adc || gpio < 44 || gpio > 49) return -1;
    adc_channel_t ch = (adc_channel_t)(ADC_CHANNEL_2 + (gpio - 44));
    static uint8_t configured;
    if (!(configured & (1 << (gpio - 44)))) {
        adc_oneshot_chan_cfg_t c = {.atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT};
        if (adc_oneshot_config_channel(s_adc, ch, &c) != ESP_OK) return -1;
        configured |= 1 << (gpio - 44);
    }
    int sum = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw;
        if (adc_oneshot_read(s_adc, ch, &raw) == ESP_OK) sum += raw, n++;
    }
    return n ? sum / n : -1;
}

/* One averaged ADC code with GPIO42's internal pull-down on or off. The pull-down sits in parallel with the 47k bottom
 * resistor, so the pin sees about VSYS/3 instead of VSYS/2: inside the ADC's 2 V range even on USB (5 V). */
/* VSYS under a pulsed load (Wi-Fi transmit bursts, the backlight PWM) sags for a few ms at a time, and a weak cell sags
 * a lot. One quick burst of readings can land in a sag and read hundreds of mV low. So read 6 groups of 8, ~15 ms
 * apart, and keep the group with the highest voltage: the cell's level between the load pulses. (The pad is
 * inverted: higher voltage = lower raw.) */
/* One reading: the pull-down switched, 20 ms for the pin to settle (it takes ~10, measured), then 6 groups of 8 ADC
 * reads 15 ms apart, keeping the lowest group average. Each call does one step and says how long to wait before the
 * next: 0 when the reading is done. */
static int vsys_step_locked(board_vsys_reading_t *r) {
    if (r->group == 0) {
        r->best = -1;
        gpio_set_pull_mode(PIN_ADC_VSYS, r->pulldown ? GPIO_PULLDOWN_ONLY : GPIO_FLOATING);
        r->group = 1;
        return 20;
    }
    int sum = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw;
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_0, &raw) == ESP_OK) sum += raw, n++;
    }
    if (n && (r->best < 0 || sum / n < r->best)) r->best = sum / n;
    if (r->group++ < 6) return 15;
    gpio_set_pull_mode(PIN_ADC_VSYS, GPIO_FLOATING);
    return 0;
}

/* One measurement at a time: two of them switching the pull-down under each other read wrong. The step-wise one
 * holds the lock from its first step to its last, so all its steps must run on one task (one worker task). */
int board_vsys_step(board_vsys_reading_t *r) {
    if (!s_adc) return r->best = -1, 0;
    if (r->group == 0 && s_vsys_mx && xSemaphoreTake(s_vsys_mx, 0) != pdTRUE) return -1;
    int wait = vsys_step_locked(r);
    if (!wait && s_vsys_mx) xSemaphoreGive(s_vsys_mx);
    return wait;
}

int board_vsys_raw(bool pulldown) {
    if (!s_adc) return -1;
    if (s_vsys_mx) xSemaphoreTake(s_vsys_mx, portMAX_DELAY);
    board_vsys_reading_t r = {.pulldown = pulldown};
    for (int wait; (wait = vsys_step_locked(&r));) vTaskDelay(pdMS_TO_TICKS(wait)); /* sleep, don't spin */
    if (s_vsys_mx) xSemaphoreGive(s_vsys_mx);
    return r.best;
}

int board_adc_pin_mv(int raw) {
    if (raw < 0) return -1;
    int code = ADC_CODE_0V - raw;
    if (code < 0) code = 0;
    return code * ADC_FS_MV / ADC_CODE_SPAN;
}

bool board_adc_saturated(int raw) { return raw >= 0 && ADC_CODE_0V - raw >= ADC_CODE_SPAN - ADC_SAT_MARGIN; }

int board_battery_mv(void) {
    if (!s_adc) return BOARD_BAT_UNKNOWN;
    int sum = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw;
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_0, &raw) == ESP_OK) sum += raw, n++;
    }
    if (!n) return BOARD_BAT_UNKNOWN;
    s_bat_raw = sum / n;
    int code = ADC_CODE_0V - s_bat_raw;
    if (code < 0) code = 0;
    if (code >= ADC_CODE_SPAN - ADC_SAT_MARGIN) return BOARD_BAT_EXTERNAL;
    int mv = code * ADC_FS_MV / ADC_CODE_SPAN * 2;
    return mv < 2500 ? BOARD_BAT_UNKNOWN : mv;
}

int board_battery_pct(void) {
    static const struct { int mv, pct; } curve[] = {{3300, 0},  {3500, 5},  {3600, 15}, {3700, 35}, {3800, 55},
                                                    {3900, 70}, {4000, 82}, {4100, 92}, {4200, 100}};
    int mv = board_battery_mv();
    if (mv < 0) return mv;
    if (mv <= curve[0].mv) return 0;
    for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); i++)
        if (mv <= curve[i].mv)
            return curve[i - 1].pct +
                   (curve[i].pct - curve[i - 1].pct) * (mv - curve[i - 1].mv) / (curve[i].mv - curve[i - 1].mv);
    return 100;
}

/* ------------------------------------------------------------------ storage */
const char *board_flash_mount(void) {
    esp_vfs_littlefs_conf_t conf = {.base_path = FLASH_ROOT, .partition_label = "storage",
                                    .format_if_mount_failed = true};
    esp_err_t e = esp_vfs_littlefs_register(&conf);
    boarddrv_set_ready(boarddrv_find("flash"), e == ESP_OK, esp_err_to_name(e));
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "littlefs: %s", esp_err_to_name(e));
        return NULL;
    }
    return FLASH_ROOT;
}

static void sd_cs_idle(void) {
    gpio_set_direction(PIN_SD_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SD_CS, 1);
}

/* Card and panel share the wires, and the code below selects the card by hand (GPIO), which the SPI driver doesn't
 * know about: a panel transfer still in flight (LVGL leaves its last band going) would then be clocked into the card
 * with both selected. So every hand-driven exchange holds the bus (spi_device_acquire_bus): the panel waits until the
 * card is deselected, as in the S31 PocketOS, which never lets the two overlap. The card driver does the same itself. */

/* Talk to the card by hand at 400 kHz and report the raw bytes it sends back: CMD0 (reset), CMD8 (voltage check),
 * CMD58 (OCR). For debugging cards that won't start. The card must not be mounted; the caller keeps the display off
 * the bus (ui_lock). */
static void sd_xfer(spi_device_handle_t d, const uint8_t *tx, uint8_t *rx, int n) {
    spi_transaction_t t = {.length = (size_t)n * 8, .tx_buffer = tx, .rx_buffer = rx};
    spi_device_polling_transmit(d, &t);
}

static int sd_cmd(spi_device_handle_t d, const uint8_t cmd[6], uint8_t *resp, int nresp) {
    uint8_t ff[1] = {0xFF}, junk[1];
    gpio_set_level(PIN_SD_CS, 0);
    sd_xfer(d, ff, junk, 1);
    sd_xfer(d, cmd, resp, 6); /* what comes back while the command goes out */
    uint8_t txff[16];
    memset(txff, 0xFF, sizeof(txff));
    sd_xfer(d, txff, resp, nresp);
    gpio_set_level(PIN_SD_CS, 1);
    sd_xfer(d, ff, junk, 1);
    return nresp;
}

/* A card keeps its power when the board restarts. Interrupted in the middle of a multi-block read (CMD18) it goes on
 * streaming data whenever it is selected, and ignores every command but STOP_TRANSMISSION, including the reset
 * (CMD0) that every driver starts with: it reads as all zeros and never mounts until it is taken out. Send CMD12, let
 * it finish (busy = DO held low), then give it the power-up clocks. Measured on a card stuck this way. */
/* Clock until the card lets go of its data line (0xFF), up to `ms`. CS must be low. */
static bool sd_wait_ready(spi_device_handle_t d, int ms) {
    uint8_t ff[16], rx[16];
    memset(ff, 0xFF, sizeof(ff));
    int64_t t0 = esp_timer_get_time();
    while (esp_timer_get_time() - t0 < ms * 1000LL) {
        sd_xfer(d, ff, rx, 16);
        if (rx[15] == 0xFF) return true;
    }
    return false;
}

static int s_unstick_ms = 300; /* how long to wait for the card to finish an interrupted write (sd probe long: 20 s) */
static bool sd_unstick(spi_device_handle_t d, char *out, size_t n, int *k) {
    uint8_t ff[16], rx[16];
    memset(ff, 0xFF, sizeof(ff));
    gpio_set_level(PIN_SD_CS, 0);
    /* 1. an interrupted multi-block write (CMD25): the card waits for the rest of its 512-byte block, then for the
     *    stop-transmission token 0xFD, and is busy (data line low) while it programs. Finish the block with 0xFF
     *    (a bad CRC is fine: the card rejects that block), send the token, wait. */
    for (int i = 0; i < 33; i++) sd_xfer(d, ff, rx, 16); /* 528 bytes: a block + CRC + response */
    static const uint8_t STOP_TRAN[2] = {0xFD, 0xFF};
    sd_xfer(d, STOP_TRAN, rx, 2);
    int64_t tw = esp_timer_get_time();
    bool ready_w = sd_wait_ready(d, s_unstick_ms);
    int waited = (int)((esp_timer_get_time() - tw) / 1000);
    /* 2. an interrupted multi-block read (CMD18): the card streams data and ignores everything but CMD12 */
    static const uint8_t CMD12[6] = {0x4C, 0, 0, 0, 0, 0x61};
    sd_xfer(d, ff, rx, 1);
    sd_xfer(d, CMD12, rx, 6);
    bool ready = sd_wait_ready(d, 500);
    gpio_set_level(PIN_SD_CS, 1);
    for (int i = 0; i < 10; i++) sd_xfer(d, ff, rx, 16); /* >= 74 clocks with CS high */
    if (out && k) {
        *k += snprintf(out + *k, n - *k, "end write 0xFD -> card %s after %d ms\n", ready_w ? "ready" : "still busy", waited);
        *k += snprintf(out + *k, n - *k, "CMD12 stop     -> card %s\n", ready ? "released the line" : "STILL BUSY after 500 ms");
    }
    return ready;
}

/* Run sd_unstick on its own temporary SPI device at 400 kHz (no CS: driven by hand). */
static void sd_recover(void) {
    spi_device_interface_config_t dc = {.clock_speed_hz = 400000, .mode = 0, .spics_io_num = -1, .queue_size = 1};
    spi_device_handle_t d;
    if (spi_bus_add_device(LCD_SPI, &dc, &d) != ESP_OK) return;
    spi_device_acquire_bus(d, portMAX_DELAY); /* the panel waits: never both selected (see sd_bus_take) */
    gpio_set_direction(PIN_SD_CS, GPIO_MODE_OUTPUT);
    sd_unstick(d, NULL, 0, NULL);
    spi_device_release_bus(d);
    spi_bus_remove_device(d);
    sd_cs_idle();
}

void board_sd_probe_wait(int ms) { s_unstick_ms = ms; }

bool board_sd_wait_ready(int ms) {
    if (s_card) return true;
    spi_device_interface_config_t dc = {.clock_speed_hz = 400000, .mode = 0, .spics_io_num = -1, .queue_size = 1};
    spi_device_handle_t d;
    if (spi_bus_add_device(LCD_SPI, &dc, &d) != ESP_OK) return false;
    spi_device_acquire_bus(d, portMAX_DELAY);
    gpio_set_direction(PIN_SD_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SD_CS, 0);
    bool ok = sd_wait_ready(d, ms);
    gpio_set_level(PIN_SD_CS, 1);
    spi_device_release_bus(d);
    spi_bus_remove_device(d);
    sd_cs_idle();
    return ok;
}

/* Is a card in the slot? (The board has no card-detect switch.) Only while unmounted: a reset (CMD0) at 400 kHz,
 * after the power-up clocks. 1: a card answered "idle", so it can be mounted. 0: nothing answers (the line stays
 * high: empty slot). -1: something holds the line but doesn't answer properly (a card stuck since an interrupted
 * write, which only taking it out fixes). A few milliseconds; the caller keeps the display off the bus (ui task). */
int board_sd_present(void) {
    if (s_card) return 1;
    spi_device_interface_config_t dc = {.clock_speed_hz = 400000, .mode = 0, .spics_io_num = -1, .queue_size = 1};
    spi_device_handle_t d;
    if (spi_bus_add_device(LCD_SPI, &dc, &d) != ESP_OK) return 0;
    spi_device_acquire_bus(d, portMAX_DELAY);
    gpio_set_direction(PIN_SD_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SD_CS, 1);
    uint8_t ff[10], rx[10];
    memset(ff, 0xFF, sizeof(ff));
    sd_xfer(d, ff, rx, 10); /* >= 74 clocks with CS high */
    static const uint8_t CMD0[6] = {0x40, 0, 0, 0, 0, 0x95};
    uint8_t resp[8];
    sd_cmd(d, CMD0, resp, 8);
    spi_device_release_bus(d);
    spi_bus_remove_device(d);
    sd_cs_idle();
    bool all_ff = true, zeros = true;
    for (int i = 0; i < 8; i++) {
        if (resp[i] == 0x01) return 1;
        all_ff &= resp[i] == 0xFF;
        zeros &= resp[i] == 0x00;
    }
    return all_ff ? 0 : zeros ? -1 : 0; /* other noise: treat as empty, look again next time */
}

/* The mounted card still answers (a status query); false once it has been pulled out. */
bool board_sd_alive(void) { return s_card && sdmmc_get_status(s_card) == ESP_OK; }

int board_sd_probe(char *out, size_t n) {
    if (s_card) return snprintf(out, n, "unmount first (sd eject)\n");
    spi_device_interface_config_t dc = {.clock_speed_hz = 400000, .mode = 0, .spics_io_num = -1, .queue_size = 1};
    spi_device_handle_t d;
    if (spi_bus_add_device(LCD_SPI, &dc, &d) != ESP_OK) return snprintf(out, n, "could not add a probe device\n");
    spi_device_acquire_bus(d, portMAX_DELAY);
    gpio_set_direction(PIN_SD_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SD_CS, 1);
    int k = 0;
    /* >= 74 clocks with CS high: the card's power-up / SPI-mode entry sequence */
    uint8_t ff[16], rx[16];
    memset(ff, 0xFF, sizeof(ff));
    for (int i = 0; i < 10; i++) sd_xfer(d, ff, rx, 16);
    k += snprintf(out + k, n - k, "idle (CS high), MISO reads: %02x %02x %02x %02x (ff = released)\n", rx[0], rx[1], rx[2], rx[3]);
    /* before: what the card does as it is */
    {
        uint8_t r[10];
        static const uint8_t C0[6] = {0x40, 0, 0, 0, 0, 0x95};
        sd_cmd(d, C0, r, 10);
        k += snprintf(out + k, n - k, "CMD0  as found ->");
        for (int i = 0; i < 10; i++) k += snprintf(out + k, n - k, " %02x", r[i]);
        k += snprintf(out + k, n - k, "\n");
    }
    sd_unstick(d, out, n, &k);
    static const struct { const char *name; uint8_t c[6]; } CMDS[] = {
        {"CMD0  reset  ", {0x40, 0, 0, 0, 0, 0x95}},
        {"CMD0  again  ", {0x40, 0, 0, 0, 0, 0x95}},
        {"CMD8  if-cond", {0x48, 0, 0, 0x01, 0xAA, 0x87}},
        {"CMD58 OCR    ", {0x7A, 0, 0, 0, 0, 0xFD}},
    };
    for (size_t c = 0; c < sizeof(CMDS) / sizeof(CMDS[0]); c++) {
        uint8_t r[10];
        sd_cmd(d, CMDS[c].c, r, 10);
        k += snprintf(out + k, n - k, "%s ->", CMDS[c].name);
        for (int i = 0; i < 10; i++) k += snprintf(out + k, n - k, " %02x", r[i]);
        k += snprintf(out + k, n - k, "\n");
    }
    k += snprintf(out + k, n - k, "expected: CMD0 -> 01; CMD8 -> 01 00 00 01 aa; CMD58 -> 01 + 4 OCR bytes\n");
    spi_device_release_bus(d);
    spi_bus_remove_device(d);
    sd_cs_idle();
    return k;
}

/* Before a software restart (update, `reboot`, a crash that restarts): leave the card idle and its files closed. The
 * card keeps its power across the restart; left in the middle of an operation it can stay stuck until reinserted. */
static void sd_learn_slow(void);
static void sd_on_shutdown(void) {
    sd_learn_slow();
    if (!s_card) return;
    esp_vfs_fat_sdcard_unmount(SD_ROOT, s_card);
    s_card = NULL;
    sd_cs_idle();
}

/* SD speed per card. Most cards run at 20 MHz (PalanuOS's speed). Some don't: two 128 MB SDSC cards look alike, and
 * "APPSD" (on one board) passed ~30 runs of 1 MB at 20 MHz, while another card (on a second board) read fine at 20 MHz but failed its first
 * write ("I/O error") and then stayed stuck until reseated. So a card is tested once, the first time it's seen: a
 * 1 MB file written at 20 MHz, read back, compared and deleted. The verdict is kept by card id in NVS ("sd": "fast"
 * and "slow" lists). A card that failed runs at 8 MHz; your own files are never written at 20 MHz to an untested
 * card. The cost of a bad card: the test may leave it stuck once, until it's reseated. */
#define SPEED_MAX 8
static uint32_t card_id(const sdmmc_card_t *c) {
    uint32_t h = 2166136261u ^ c->cid.serial;
    for (int i = 0; i < (int)sizeof(c->cid.name) && c->cid.name[i]; i++) h = (h ^ (uint8_t)c->cid.name[i]) * 16777619u;
    return h;
}
static int id_list(const char *key, uint32_t *ids) {
    nvs_handle_t h;
    size_t n = SPEED_MAX * sizeof(uint32_t);
    if (nvs_open("sd", NVS_READONLY, &h) != ESP_OK) return 0;
    if (nvs_get_blob(h, key, ids, &n) != ESP_OK) n = 0;
    nvs_close(h);
    return (int)(n / sizeof(uint32_t));
}
static bool in_list(const char *key, uint32_t id) {
    uint32_t ids[SPEED_MAX];
    int n = id_list(key, ids);
    for (int i = 0; i < n; i++)
        if (ids[i] == id) return true;
    return false;
}
static void set_in_list(const char *key, uint32_t id, bool in) {
    uint32_t ids[SPEED_MAX];
    int n = id_list(key, ids), k = 0;
    for (int i = 0; i < n; i++)
        if (ids[i] != id) ids[k++] = ids[i];
    if (in) {
        if (k == SPEED_MAX) memmove(ids, ids + 1, --k * sizeof(uint32_t)); /* forget the oldest */
        ids[k++] = id;
    }
    nvs_handle_t h;
    if (nvs_open("sd", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, key, ids, k * sizeof(uint32_t));
    nvs_commit(h);
    nvs_close(h);
}
static uint32_t s_card_id; /* the mounted card's (kept after it stops answering) */
static void remember_id(uint32_t id, int verdict) { /* 1 fast, 0 slow, -1 unknown (test again) */
    set_in_list("fast", id, verdict == 1);
    set_in_list("slow", id, verdict == 0);
}
static void remember(const sdmmc_card_t *c, int verdict) { remember_id(card_id(c), verdict); }
/* A card that passed its first-time test can still fail later at 20 MHz (the second board's passed 256 KB, then failed a 1 MB
 * write and stuck). The failing write only sets a flag (it runs inside the file system's lock, on any task); the card
 * is put on the slow list here, when it is unmounted (cartridge: it stopped answering), at the next mount, or before a
 * restart. From then on it runs at 8 MHz. */
static void sd_learn_slow(void) {
    if (!s_sd_write_failed) return;
    s_sd_write_failed = false;
    if (!s_card_id) return;
    remember_id(s_card_id, 0);
    ESP_LOGW(TAG, "SD card: a write failed at 20 MHz; this card runs at 8 MHz from now on (`sd fast` to undo)");
}
void board_sd_remember_fast(bool fast) {
    if (s_card) remember(s_card, fast ? 1 : 0);
}
void board_sd_forget_speed(void) {
    if (s_card) remember(s_card, -1);
}

/* The first-time test: 1 passed, 0 failed, -1 couldn't test (the card refuses writes on purpose: read-only/locked) */
static int sd_speed_test(void) {
    const char *p = SD_ROOT "/.sd_speedtest";
    const size_t CH = 16 * 1024, TOTAL = 1024 * 1024; /* 256 KB let a bad card through; 1 MB caught it */
    uint8_t *b = heap_caps_malloc(CH, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!b) return -1;
    int r = 1;
    FILE *f = fopen(p, "wb");
    if (!f) {
        r = (errno == EROFS || errno == EACCES) ? -1 : 0;
    } else {
        for (size_t off = 0; r == 1 && off < TOTAL; off += CH) {
            for (size_t i = 0; i < CH; i++) b[i] = (uint8_t)((off + i) * 7 + ((off + i) >> 8));
            if (fwrite(b, 1, CH, f) != CH) r = 0;
        }
        if (fclose(f) != 0) r = 0;
        f = r == 1 ? fopen(p, "rb") : NULL;
        if (r == 1 && !f) r = 0;
        for (size_t off = 0; f && r == 1 && off < TOTAL; off += CH) {
            if (fread(b, 1, CH, f) != CH) r = 0;
            for (size_t i = 0; r == 1 && i < CH; i++)
                if (b[i] != (uint8_t)((off + i) * 7 + ((off + i) >> 8))) r = 0;
        }
        if (f) fclose(f);
        unlink(p);
    }
    heap_caps_free(b);
    return r;
}

const char *board_sd_mount(void) {
    static bool hooked;
    if (!hooked) hooked = esp_register_shutdown_handler(sd_on_shutdown) == ESP_OK;
    if (s_card) return SD_ROOT;
    sd_learn_slow(); /* the last card's failure, before this one is looked up */
    /* SD cards expect pull-ups on their lines; the data-out line (MISO) is shared with the panel's read-back */
    gpio_set_pull_mode(PIN_MISO, GPIO_PULLUP_ONLY);
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.host_id = LCD_SPI;
    dev.gpio_cs = PIN_SD_CS;
    esp_vfs_fat_sdmmc_mount_config_t mc = {.format_if_mount_failed = false, .max_files = 6,
                                           .allocation_unit_size = 16 * 1024};
    static const int AUTO[] = {20000, 8000, 4000, 1000};
    int tries = s_sd_khz ? 1 : 4;
    esp_err_t e = ESP_FAIL;
    for (int i = 0; i < tries; i++) {
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = LCD_SPI;
        host.max_freq_khz = s_sd_khz ? s_sd_khz : AUTO[i];
        sd_steady_host(&host);
        sd_recover(); /* a card stuck in a read since the last restart answers nothing else */
        s_sd_khz_used = 0; /* the first-time test's failures are its own verdict, not sd_learn_slow's */
        e = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &dev, &mc, &s_card);
        if (e == ESP_OK) s_card_id = card_id(s_card);
        if (e == ESP_OK && !s_sd_khz && host.max_freq_khz > 8000) {
            uint32_t id = s_card_id;
            int verdict = in_list("fast", id) ? 1 : in_list("slow", id) ? 0 : -2;
            if (verdict == -2) { /* never seen: test it once */
                verdict = sd_speed_test();
                if (verdict >= 0) remember(s_card, verdict);
                ESP_LOGI(TAG, "SD card %s, first time: %s at %d kHz", s_card->cid.name,
                         verdict == 1 ? "passed" : verdict == 0 ? "FAILED a test write" : "can't be written, not tested",
                         host.max_freq_khz);
            }
            if (verdict == 0) { /* known slow, or just failed: 8 MHz */
                esp_vfs_fat_sdcard_unmount(SD_ROOT, s_card);
                e = ESP_ERR_INVALID_RESPONSE;
            } else {
                s_sd_khz_used = host.max_freq_khz;
                break;
            }
        } else if (e == ESP_OK) {
            s_sd_khz_used = host.max_freq_khz;
            break;
        }
        s_card = NULL;
        sd_cs_idle();
        ESP_LOGI(TAG, "SD at %d kHz: %s", host.max_freq_khz, esp_err_to_name(e));
        /* no answer at all happens during start-up, at 400 kHz whatever the clock: a slower clock won't help */
        if (e == ESP_ERR_TIMEOUT || e == ESP_ERR_NOT_FOUND || e == ESP_ERR_NOT_SUPPORTED) break;
    }
    snprintf(s_sd_err, sizeof(s_sd_err), "%s", e == ESP_OK ? "" : esp_err_to_name(e));
    boarddrv_set_ready(boarddrv_find("sd"), e == ESP_OK, e == ESP_ERR_TIMEOUT ? "no card" : esp_err_to_name(e));
    if (e != ESP_OK) {
        ESP_LOGI(TAG, "no SD card: %s", esp_err_to_name(e));
        return NULL;
    }
    ESP_LOGI(TAG, "SD card %s mounted at %s (%d kHz)", s_card->cid.name, SD_ROOT, s_sd_khz_used);
    return SD_ROOT;
}

void board_sd_unmount(void) {
    sd_learn_slow();
    if (!s_card) return;
    boarddrv_set_ready(boarddrv_find("sd"), false, "ejected");
    esp_vfs_fat_sdcard_unmount(SD_ROOT, s_card);
    s_card = NULL;
    sd_cs_idle();
}

bool board_sd_mounted(void) { return s_card != NULL; }
const char *board_sd_last_error(void) { return s_sd_err; }

bool board_sd_info(board_sd_info_t *i) {
    if (!s_card) return false;
    snprintf(i->name, sizeof(i->name), "%s", s_card->cid.name);
    i->sector_size = s_card->csd.sector_size;
    i->bytes = (uint64_t)s_card->csd.capacity * s_card->csd.sector_size;
    i->khz = s_card->max_freq_khz;
    i->sdhc = (s_card->ocr & (1 << 30)) != 0; /* CCS bit */
    return true;
}

bool board_fs_space(const char *root, uint64_t *total, uint64_t *used) {
    if (strcmp(root, FLASH_ROOT) == 0) {
        size_t t, u;
        if (esp_littlefs_info("storage", &t, &u) != ESP_OK) return false;
        *total = t, *used = u;
        return true;
    }
    if (strcmp(root, SD_ROOT) == 0 && s_card) {
        uint64_t t, f;
        if (esp_vfs_fat_info(SD_ROOT, &t, &f) != ESP_OK) return false;
        *total = t, *used = t - f;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ microphone
 * SPH0641LM4H-1 PDM mic. I2S0 turns PDM into 16-bit PCM in hardware, with its high-pass filter removing DC. SEL low
 * makes the mic drive the LEFT slot (measured by the breakpoint hw test). */
static i2s_chan_handle_t s_mic;
static i2s_chan_handle_t s_pcm; /* the buzzer as a speaker, below: I2S0 too */

bool board_mic_open(int rate) {
    if (s_mic) return true;
    if (s_pcm) return false; /* I2S0 is playing sound on the buzzer */
    gpio_set_direction(PIN_MIC_SEL, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_MIC_SEL, 0);
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = 6;
    cc.dma_frame_num = 256;
    if (i2s_new_channel(&cc, NULL, &s_mic) != ESP_OK) {
        s_mic = NULL;
        return false;
    }
    i2s_pdm_rx_config_t cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG((uint32_t)rate),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {.clk = PIN_MIC_CLK, .din = PIN_MIC_DATA},
    };
    cfg.slot_cfg.slot_mask = I2S_PDM_SLOT_LEFT;
#if SOC_I2S_SUPPORTS_PDM_RX_HP_FILTER
    cfg.slot_cfg.hp_en = true;
#endif
    if (i2s_channel_init_pdm_rx_mode(s_mic, &cfg) != ESP_OK || i2s_channel_enable(s_mic) != ESP_OK) {
        i2s_del_channel(s_mic);
        s_mic = NULL;
        ESP_LOGE(TAG, "mic: I2S PDM setup failed");
        boarddrv_set_ready(boarddrv_find("mic"), false, "I2S PDM setup failed");
        return false;
    }
    boarddrv_set_ready(boarddrv_find("mic"), true, NULL); /* ready = it opened (it's only on while used) */
    return true;
}

int board_mic_read(int16_t *buf, int n, int timeout_ms) {
    if (!s_mic) return -1;
    size_t got = 0;
    if (i2s_channel_read(s_mic, buf, (size_t)n * 2, &got, (uint32_t)timeout_ms) != ESP_OK && !got) return 0;
    return (int)(got / 2);
}

void board_mic_close(void) {
    if (!s_mic) return;
    i2s_channel_disable(s_mic);
    i2s_del_channel(s_mic);
    s_mic = NULL;
}

/* ------------------------------------------------------------------ buzzer as a speaker
 * The piezo can also play sampled sound: I2S0's PDM transmitter in DAC mode turns 16-bit PCM into a 1-bit stream
 * (128 x 48 kHz, no clock pin) on the buzzer pin, fed by DMA. While it's open the pin belongs to I2S, not LEDC; tones
 * (board_tone) do nothing then. I2S0 is the mic's too: one at a time. */

bool board_pcm_open(int rate) {
    if (s_pcm) return true;
    if (s_mic) return false;
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = 4;
    cc.dma_frame_num = 256;
    cc.auto_clear = true; /* silence, not the last buffer again, when the writer falls behind */
    if (i2s_new_channel(&cc, &s_pcm, NULL) != ESP_OK) return s_pcm = NULL, false;
    i2s_pdm_tx_config_t cfg = {
        .clk_cfg = I2S_PDM_TX_CLK_DAC_DEFAULT_CONFIG((uint32_t)rate),
        .slot_cfg = I2S_PDM_TX_SLOT_DAC_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {.clk = GPIO_NUM_NC, .dout = PIN_BUZZER},
    };
    cfg.clk_cfg.clk_src = I2S_CLK_SRC_APLL; /* the 6.1 MHz bit stream needs more than the 40 MHz crystal: */
    cfg.clk_cfg.bclk_div = 8;               /* MCLK 49 MHz, APLL 98 MHz (its maximum is 125) */
    board_tone_raw(0); /* (I2S then takes the pin from LEDC: the driver warns "GPIO 52 is not usable", harmlessly) */
    if (i2s_channel_init_pdm_tx_mode(s_pcm, &cfg) != ESP_OK || i2s_channel_enable(s_pcm) != ESP_OK) {
        ESP_LOGE(TAG, "pcm: I2S PDM TX setup failed");
        i2s_del_channel(s_pcm);
        s_pcm = NULL;
        return false;
    }
    boarddrv_busy(boarddrv_find("speaker"));
    return true;
}

int board_pcm_write(const int16_t *buf, int n, int timeout_ms) {
    if (!s_pcm) return -1;
    size_t done = 0;
    i2s_channel_write(s_pcm, buf, (size_t)n * 2, &done, (uint32_t)timeout_ms);
    return (int)(done / 2);
}

void board_pcm_close(void) {
    if (!s_pcm) return;
    i2s_channel_disable(s_pcm);
    i2s_del_channel(s_pcm);
    s_pcm = NULL;
    boarddrv_idle(boarddrv_find("speaker"));
    ledc_channel_config_t bz_c = {.gpio_num = PIN_BUZZER, .speed_mode = LEDC_LOW_SPEED_MODE, /* the pin back to tones */
                                  .channel = LEDC_CHANNEL_1, .timer_sel = LEDC_TIMER_1, .duty = 0};
    ledc_channel_config(&bz_c);
}

/* ------------------------------------------------------------------ init */
void board_init(void) {
    /* the SD card's CS must be high before the bus starts, or the card answers LCD traffic */
    sd_cs_idle();
    /* every device in the drivers list from the start (BoardDrv); each says when it's ready */
    boarddrv_register("lcd", BOARDDRV_NO_SLEEP, 0); /* busy while lit: screen.c */
    boarddrv_register("keyboard", 0, 0);
    boarddrv_register("flash", 0, 0);
    boarddrv_register("sd", BOARDDRV_CPU_MAX | BOARDDRV_NO_SLEEP, 50);
    boarddrv_register("mic", 0, 0);
    boarddrv_register("battery", BOARDDRV_NO_SLEEP, 0); /* busy while a measurement drives GPIO43 */
    boarddrv_register("j7", 0, 0);
    pwm_init();
    boarddrv_set_ready(boarddrv_register("buzzer", 0, 0), true, NULL);
    /* the buzzer playing sampled sound (board_pcm_*): DMA stops in light sleep */
    boarddrv_set_ready(boarddrv_register("speaker", BOARDDRV_NO_SLEEP, 0), true, NULL);
    boarddrv_set_ready(boarddrv_register("led", 0, 0), true, NULL);
    battery_init();
    boarddrv_set_ready(boarddrv_find("battery"), true, NULL);
    lcd_init();
    boarddrv_set_ready(boarddrv_find("lcd"), true, NULL);
    boarddrv_set_power(boarddrv_find("lcd"), lcd_resume, lcd_suspend, NULL, true);
    boarddrv_set_ready(boarddrv_find("j7"), true, NULL);
}
