/* Board layer: the ESP32-S31 handheld (ILI9341 320x240, TCA8418 4x10 keyboard, WS2812, piezo, microSD).
 * Pins and quirks: docs/HARDWARE.md. Nothing above this header knows a pin number. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define BOARD_LCD_W 320
#define BOARD_LCD_H 240
#define BOARD_NAME "hhv2"
#define BOARD_CHIP "ESP32-S31"

/* Brings up SPI, the LCD panel, backlight, buzzer, RGB LED and battery ADC. Call once, first. */
void board_init(void);

/* ---- display ----
 * Sends a rectangle of byte-swapped RGB565 pixels (x2/y2 inclusive) by DMA and returns at once.
 * `done` runs from an ISR when the transfer has finished; the buffer must stay valid until then. */
/* Runs in the SPI interrupt, also while flash is busy: it must be IRAM_ATTR and touch only internal RAM (no PSRAM, no
 * LVGL objects). Returns true if a higher-priority task was woken. */
typedef bool (*board_flush_done_cb)(void *ctx);
void board_lcd_set_flush_cb(board_flush_done_cb cb, void *ctx);
void board_lcd_draw(int x1, int y1, int x2, int y2, const void *px);
void board_backlight(int pct); /* 0..100 */
int board_lcd_power_mode(void); /* ILI9341 RDDPM: 0x9C running; bit 4 sleep out, bit 2 display on; -1 = unreadable or reads off */
void board_lcd_allow_reads(bool on); /* reading the panel's state (power mode, uses MISO); default off */
void board_lcd_refresh(void);       /* re-send the panel's settings without reading it; harmless when already set */
void board_lcd_reinit(void);    /* set the controller up again after it reset itself; redraw afterwards */
void board_sleep_keep_pins(void); /* keep the board's pins working through light sleep; after all drivers start */
int board_lcd_clock_mhz(void);
void board_lcd_set_clock_mhz(int mhz); /* call before board_init(); 5..80 */

/* ---- keyboard ----
 * Raw matrix events: row 0..3, col 0..9 (TCA8418 numbering: col 0 is the RIGHTMOST key). */
typedef void (*board_key_cb)(int row, int col, bool pressed);
void board_keyboard_start(board_key_cb cb);
int board_i2c_scan(uint8_t *found, int max); /* addresses answering on the I2C bus */
void board_keyboard_set_dark(bool dark); /* screen dark: a key press wakes the chip from light sleep (keyboard.c) */
bool board_keyboard_quiet(void);         /* before deep sleep: no events waiting (INT high); false if it stays low */
void board_keyboard_test_stuck(bool on); /* test: the ESP holds the keyboard's INT line low (a stuck controller) */
bool board_keyboard_configured(void);
void board_lcd_sleep(bool on);           /* the panel's own sleep (SLPIN): dark and drawing less; it keeps its picture */    /* the TCA8418 still holds its setup (false after an unexpected reset) */
typedef struct {
    bool present;          /* answers on I2C */
    uint8_t gpio1, gpio2, gpio3; /* KP_GPIO1..3: 0x0F 0xFF 0x03 when set up for the 4x10 matrix */
    uint8_t cfg, int_stat, events; /* CFG, INT_STAT, events waiting in its FIFO */
    int int_level;         /* the INT line: 1 idle, 0 = events pending */
} board_kbd_status_t;
bool board_keyboard_status(board_kbd_status_t *s);

/* ---- outputs ---- */
void board_tone(int freq_hz, int ms); /* non-blocking; freq 0 or ms 0 silences */
void board_tone_raw(int freq_hz);     /* start (freq>0) or stop (0) a tone with no timeout */
int board_tone_actual_hz(void);       /* what the PWM really runs at (rounding of its divider) */
void board_rgb(uint8_t r, uint8_t g, uint8_t b);

/* ---- the J7 expansion header: user hardware (Lua gpio/pwm/adc/i2c/uart/strip) ----
 * J7 pins 2..8 are GPIO 44..50. Pin 1 (GPIO 43) is kept for the battery measurement. Everything else on the chip
 * drives the screen, card, keyboard, flash or PSRAM and is off limits to apps. */
#define BOARD_USER_PIN_FIRST 44
#define BOARD_USER_PIN_LAST 50
bool board_user_pin(int gpio);           /* one of the header's free pins */
int board_user_adc_raw(int gpio);        /* averaged ADC code on a header pin (44..49), -1 if it has no ADC */

/* ---- battery ----
 * Negative results: BOARD_BAT_EXTERNAL = VSYS above the ADC range (USB power), BOARD_BAT_UNKNOWN = no reading. */
#define BOARD_BAT_UNKNOWN (-1)
#define BOARD_BAT_EXTERNAL (-2)
int board_battery_mv(void);
int board_battery_pct(void);
int board_battery_raw(void); /* last averaged ADC code, for calibration */
int board_vsys_raw(bool pulldown); /* averaged ADC code on the VSYS pin, internal pull-down on/off; -1 on error */
/* The same reading in steps, for a caller that must not block (on a worker task). Start with group 0 and
 * pulldown set; each call returns the ms to wait before the next, 0 when done (best: the code, or -1), or -1 if
 * another measurement is running (try later). Every step on the same task. */
typedef struct {
    bool pulldown;
    int group, best;
} board_vsys_reading_t;
int board_vsys_step(board_vsys_reading_t *r);
int board_adc_pin_mv(int raw);     /* ADC code -> mV at the pin (0..2000) */
bool board_adc_saturated(int raw); /* the pin is at or above the ADC's 2 V limit */

/* ---- microphone (PDM, mono, 16-bit PCM) ---- */
bool board_mic_open(int rate);                      /* starts the clock; the mic wakes in ~10 ms */
int board_mic_read(int16_t *buf, int n, int timeout_ms); /* samples read, 0 on timeout, -1 if closed */
void board_mic_close(void);                         /* stops the clock: the mic sleeps */

/* ---- the buzzer as a speaker: 16-bit mono PCM through I2S0's PDM DAC mode. Not while the mic is on.
 * While open, the "speaker" driver is busy (no light sleep). */
bool board_pcm_open(int rate);                            /* takes the buzzer pin from tones */
int board_pcm_write(const int16_t *buf, int n, int timeout_ms); /* samples queued; blocks while the DMA is full */
void board_pcm_close(void);                               /* the pin back to tones */

/* ---- storage ---- */
const char *board_flash_mount(void); /* LittleFS on the "storage" partition at /flash; NULL on failure */
const char *board_sd_mount(void);    /* FAT on microSD at /sd; NULL when there is no card */
void board_sd_unmount(void);
bool board_sd_mounted(void);
int board_sd_present(void); /* unmounted: 1 a card answers, 0 empty slot, -1 a card that doesn't answer (stuck) */
bool board_sd_alive(void);  /* mounted: the card still answers (false once it's pulled out) */
void board_sd_panic_safe(void); /* from the panic handler: finish a write in progress and deselect the card */
bool board_fs_space(const char *root, uint64_t *total, uint64_t *used);
typedef struct {
    char name[8];      /* from the card's CID */
    uint64_t bytes;    /* capacity */
    int khz;           /* SPI clock in use */
    bool sdhc;         /* high capacity (block addressed) */
    uint32_t sector_size;
} board_sd_info_t;
bool board_sd_info(board_sd_info_t *i);  /* false when not mounted */
const char *board_sd_last_error(void);   /* why the last mount failed ("" if it worked) */
int board_sd_probe(char *out, size_t n); /* raw CMD0/CMD8/CMD58 exchange as text (card unmounted; hold ui_lock) */
void board_sd_set_khz(int khz); /* card clock for the next mount, 400..20000 kHz; 0 = automatic (see board.c) */
int board_sd_khz(void); /* the clock the card was mounted at */
/* Each card is tested once at 20 MHz the first time it's mounted, and the verdict kept (board.c, sd_speed_test).
 * These set it by hand for the mounted card: fast (20 MHz) / slow (8 MHz), or forget it (tested again next mount). */
void board_sd_remember_fast(bool fast);
void board_sd_forget_speed(void);
void board_sd_probe_wait(int ms); /* how long recovery waits for an interrupted write to finish (default 300 ms) */
bool board_sd_wait_ready(int ms); /* select the card and clock until it releases its data line (true) or ms pass */
