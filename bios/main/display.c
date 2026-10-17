#include "display.h"

#include <string.h>
#include <strings.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sd_card.h"
#include "assets.h"

static const char *TAG = "DISPLAY";

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;

// Statically allocated (not heap_caps_malloc'd): the framebuffer lives for the entire program
// lifetime anyway, so there's no cost to reserving it at link time, and the heap allocator on
// this chip's internal SRAM has a hard ~31.75KB ceiling on the largest contiguous block it can
// hand out regardless of total free heap -- 150KB was never going to reliably succeed as a
// heap_caps_malloc call anyway. Bounded exactly to the actual target panel (320x240);
// bios_display_init() checks the real configured size against this bound and fails loudly
// instead of silently overflowing if it's ever exceeded.
//
// The flush buffer is deliberately NOT static, unlike the framebuffer: it's the buffer every
// single SPI DMA transfer reads from, and heap_caps_malloc(..., MALLOC_CAP_DMA) draws from a pool
// the system specifically verified as DMA-safe, which a raw static DMA_ATTR array only
// approximates (DRAM placement + word alignment, not a verified-safe pool). A static flush buffer
// was tried and is suspected of causing a real regression (SPI transfer overhead roughly tripled,
// plus a shared-bus assert crash resurfaced) even though nothing else in the DMA path changed --
// keep it a small (~20KB), comfortably-under-the-ceiling dynamic allocation instead.
#define BIOS_DISPLAY_MAX_W 320
#define BIOS_DISPLAY_MAX_H 240
static uint16_t s_fb_storage[BIOS_DISPLAY_MAX_W * BIOS_DISPLAY_MAX_H];

static uint16_t *s_fb;         // CPU framebuffer (not necessarily DMA-capable)
static uint16_t *s_flush_buf;  // DMA-capable line buffer
// Now that the display shares one SPI host/bus with the SD card, each SPI transaction carries a
// large fixed overhead from the multi-device bus lock arbitration (measured ~9ms/transaction at a
// 16-line batch, and still ~9ms/transaction -- almost entirely in the color transfer itself, not
// CASET/RASET -- at the current 32-line batch, per per-transaction flush-stat breakdown). Since
// the per-transaction cost barely moved while the batch's byte count doubled, it looks dominated
// by a fixed cost rather than wire time, so batching more lines per transaction should amortize it
// over more data instead of paying it once per batch. Bumped 32 -> 96 to get a second precise data
// point (buffer stays modest: 240*96*2 =~ 45KB, well under the ~150KB a full single-shot flush
// buffer would need, which past attempts flagged as risky for this project's SRAM budget).
static int s_flush_lines = 96;

static int s_w;
static int s_h;
static int s_mem_w;
static int s_mem_h;
static int s_x_gap;
static int s_y_gap;
static bool s_cfg_swap_xy;
static bool s_cfg_mirror_x;
static bool s_cfg_mirror_y;

static uint32_t s_frame_period_us;
static uint64_t s_last_present_us;

static SemaphoreHandle_t s_color_done_sem;
static SemaphoreHandle_t s_present_done_sem;
static TaskHandle_t s_display_task;
// True from the moment bios_display_present() hands off a frame until display_task fully
// finishes processing it. s_present_done_sem only signals "one frame finished" -- it doesn't mean
// nothing else is queued behind it: ulTaskNotifyTake(pdTRUE, ...) coalesces multiple pending
// notifies (from multiple bios_display_present() calls the game made faster than display_task
// could keep up, which happens routinely at low fps) into a single wake-up, so display_task can
// pick up a fresh, newer frame again immediately after giving that semaphore once. A caller like
// bios_run_app() that waits for "one done" right as an app exits can then race a second,
// still-in-flight flush against its own next SPI use of the bus. This flag tracks true idleness
// instead: set once per hand-off, cleared only once display_task has nothing left to do.
static volatile bool s_display_busy;

static portMUX_TYPE s_list_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_ledc_ok;
static int s_led_pin = -1;

typedef enum {
    CMD_CLEAR = 1,
    CMD_FILL_RECT = 2,
    CMD_DRAW_TEXT = 3,
    CMD_DRAW_IMAGE = 4,
    CMD_FILL_CIRCLE = 5,
    CMD_DRAW_CIRCLE = 6,
} cmd_type_t;

typedef struct {
    cmd_type_t type;
    union {
        uint16_t clear_rgb565;
        struct {
            int16_t x, y, w, h;
            uint16_t rgb565;
        } rect;
        struct {
            int16_t x, y;
            uint16_t rgb565;
            uint16_t text_off;
            uint16_t text_len;
            uint8_t scale;
            uint8_t reserved0;
        } text;
        struct {
            int16_t x, y;
            int16_t asset_id;
            int16_t reserved0;
        } image;
        struct {
            int16_t cx, cy;
            int16_t radius;
            uint16_t rgb565;
        } circle;
    } u;
} draw_cmd_t;

typedef struct {
    draw_cmd_t cmds[256];
    uint16_t count;
    bool dirty;
    int x0, y0, x1, y1; // [x0,x1), [y0,y1)

    char text_pool[2048];
    uint16_t text_used;
} draw_list_t;

static draw_list_t s_list_a;
static draw_list_t s_list_b;
static draw_list_t s_proc_list; // owned by display task between swaps

static draw_list_t *s_front_list; // being consumed by display task
static draw_list_t *s_back_list;  // being recorded by the game

static void list_reset(draw_list_t *l)
{
    l->count = 0;
    l->dirty = false;
    l->x0 = l->y0 = 0;
    l->x1 = l->y1 = 0;
    l->text_used = 0;
}

static void list_add_dirty(draw_list_t *l, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x >= s_w || y >= s_h) return;
    if (x + w > s_w) w = s_w - x;
    if (y + h > s_h) h = s_h - y;
    if (w <= 0 || h <= 0) return;

    const int x0 = x;
    const int y0 = y;
    const int x1 = x + w;
    const int y1 = y + h;

    if (!l->dirty) {
        l->dirty = true;
        l->x0 = x0;
        l->y0 = y0;
        l->x1 = x1;
        l->y1 = y1;
        return;
    }

    if (x0 < l->x0) l->x0 = x0;
    if (y0 < l->y0) l->y0 = y0;
    if (x1 > l->x1) l->x1 = x1;
    if (y1 > l->y1) l->y1 = y1;
}

static void init_backlight_if_needed(int led_pin)
{
    s_led_pin = led_pin;
    s_ledc_ok = false;
    if (s_led_pin < 0) return;

    ledc_timer_config_t tcfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_13_BIT,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&tcfg) != ESP_OK) return;

    ledc_channel_config_t ccfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .intr_type = LEDC_INTR_DISABLE,
        .gpio_num = s_led_pin,
        .duty = 0,
        .hpoint = 0,
    };
    if (ledc_channel_config(&ccfg) != ESP_OK) return;

    s_ledc_ok = true;
}

void bios_display_set_backlight_percent(int percent)
{
    if (s_led_pin < 0) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    if (!s_ledc_ok) {
        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << (uint32_t)s_led_pin,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        (void)gpio_config(&io_conf);
        gpio_set_level(s_led_pin, percent > 0);
        return;
    }

    const uint32_t max_duty = (1u << 13) - 1u;
    uint32_t duty = (uint32_t)((percent * (int)max_duty) / 100);
    (void)ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    (void)ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

// Diagnostic only: flush stats (record_flush_stats) time only flush_rect_from_fb()'s own internal
// work, starting its clock *after* this function already returned -- so any delay added here is
// invisible to that logging even if pacing is working correctly. Tracking the real call-to-call
// period here (independent of whether a delay fired) is the only way to tell whether this is
// actually capping the frame rate or not, instead of guessing from flush-only numbers that can't
// see it either way.
static uint32_t s_pace_calls;
static uint64_t s_pace_period_sum_us;
static uint32_t s_pace_delayed_count;
static uint64_t s_pace_last_mark_us;

static void wait_for_frame_pace(void)
{
    if (s_frame_period_us == 0) {
        ESP_LOGW(TAG, "wait_for_frame_pace: s_frame_period_us==0, pacing disabled");
        return;
    }

    const uint64_t now = esp_timer_get_time();

    if (s_pace_last_mark_us != 0) {
        s_pace_period_sum_us += now - s_pace_last_mark_us;
        s_pace_calls++;
    }
    s_pace_last_mark_us = now;

    if (s_last_present_us == 0) {
        s_last_present_us = now;
    } else {
        const uint64_t target = s_last_present_us + (uint64_t)s_frame_period_us;
        if (now >= target) {
            s_last_present_us = now;
        } else {
            s_pace_delayed_count++;

            uint64_t remaining_us = target - now;
            if (remaining_us >= 2000) {
                vTaskDelay(pdMS_TO_TICKS((uint32_t)(remaining_us / 1000)));
            }

            uint64_t now2 = esp_timer_get_time();
            if (now2 < target) {
                remaining_us = target - now2;
                if (remaining_us > 0 && remaining_us < 1000000) {
                    esp_rom_delay_us((uint32_t)remaining_us);
                }
            }

            s_last_present_us = esp_timer_get_time();
        }
    }

    //if (s_pace_calls >= 30) {
    //    ESP_LOGI(TAG, "pace stats (avg over %u): target_period_us=%u actual_period_us=%llu delayed=%u/%u",
    //             (unsigned)s_pace_calls, (unsigned)s_frame_period_us,
    //             (unsigned long long)(s_pace_period_sum_us / s_pace_calls),
    //             (unsigned)s_pace_delayed_count, (unsigned)s_pace_calls);
    //    s_pace_calls = 0;
    //    s_pace_period_sum_us = 0;
    //    s_pace_delayed_count = 0;
    //}
}

static bool on_color_trans_done(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;

    if (!s_color_done_sem) return false;
    BaseType_t hp_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(s_color_done_sem, &hp_task_woken);
    return hp_task_woken == pdTRUE;
}

static inline uint16_t rgb565_to_wire(uint16_t c)
{
    // SPI LCDs expect pixel bytes in big-endian order (high byte first).
    // Our framebuffer is a byte stream, so store pixels in swapped order so a raw memcpy+DMA transfer is correct.
    return (uint16_t)((uint16_t)(c << 8) | (uint16_t)(c >> 8));
}

// --- 5x7 monospace font (original, minimal) ---
#define FONT5X7_W 5
#define FONT5X7_H 7
#define FONT5X7_ADV_X 6
#define FONT5X7_ADV_Y 8
#define FONT5X7_MAX_TEXT_CHARS 512

static const uint8_t k_glyph_space[FONT5X7_H] = { 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t k_glyph_dot[FONT5X7_H] = {
    0b00000,
    0b00000,
    0b00000,
    0b00000,
    0b00000,
    0b01100,
    0b01100,
};
static const uint8_t k_glyph_colon[FONT5X7_H] = {
    0b00000,
    0b01100,
    0b01100,
    0b00000,
    0b01100,
    0b01100,
    0b00000,
};
static const uint8_t k_glyph_dash[FONT5X7_H] = {
    0b00000,
    0b00000,
    0b00000,
    0b11111,
    0b00000,
    0b00000,
    0b00000,
};
static const uint8_t k_glyph_underscore[FONT5X7_H] = {
    0b00000,
    0b00000,
    0b00000,
    0b00000,
    0b00000,
    0b00000,
    0b11111,
};
static const uint8_t k_glyph_slash[FONT5X7_H] = {
    0b00001,
    0b00010,
    0b00010,
    0b00100,
    0b01000,
    0b01000,
    0b10000,
};
static const uint8_t k_glyph_back_slash[FONT5X7_H] = {
    0b10000,
    0b01000,
    0b01000,
    0b00100,
    0b00010,
    0b00010,
    0b00001,
};
static const uint8_t k_glyph_qmark[FONT5X7_H] = {
    0b01110,
    0b10001,
    0b00001,
    0b00010,
    0b00100,
    0b00000,
    0b00100,
};

static const uint8_t k_font_digits[10][FONT5X7_H] = {
    { 0b01110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110 }, // 0
    { 0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 }, // 1
    { 0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111 }, // 2
    { 0b01110, 0b10001, 0b00001, 0b00110, 0b00001, 0b10001, 0b01110 }, // 3
    { 0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010 }, // 4
    { 0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110 }, // 5
    { 0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110 }, // 6
    { 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000 }, // 7
    { 0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110 }, // 8
    { 0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b01100 }, // 9
};

static const uint8_t k_font_upper[26][FONT5X7_H] = {
    { 0b01110, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001 }, // A
    { 0b11110, 0b10001, 0b10001, 0b11110, 0b10001, 0b10001, 0b11110 }, // B
    { 0b01110, 0b10001, 0b10000, 0b10000, 0b10000, 0b10001, 0b01110 }, // C
    { 0b11110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b11110 }, // D
    { 0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b11111 }, // E
    { 0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b10000 }, // F
    { 0b01110, 0b10001, 0b10000, 0b10111, 0b10001, 0b10001, 0b01110 }, // G
    { 0b10001, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001 }, // H
    { 0b01110, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 }, // I
    { 0b00001, 0b00001, 0b00001, 0b00001, 0b10001, 0b10001, 0b01110 }, // J
    { 0b10001, 0b10010, 0b10100, 0b11000, 0b10100, 0b10010, 0b10001 }, // K
    { 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b11111 }, // L
    { 0b10001, 0b11011, 0b10101, 0b10101, 0b10001, 0b10001, 0b10001 }, // M
    { 0b10001, 0b11001, 0b10101, 0b10011, 0b10001, 0b10001, 0b10001 }, // N
    { 0b01110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110 }, // O
    { 0b11110, 0b10001, 0b10001, 0b11110, 0b10000, 0b10000, 0b10000 }, // P
    { 0b01110, 0b10001, 0b10001, 0b10001, 0b10101, 0b10010, 0b01101 }, // Q
    { 0b11110, 0b10001, 0b10001, 0b11110, 0b10100, 0b10010, 0b10001 }, // R
    { 0b01110, 0b10001, 0b10000, 0b01110, 0b00001, 0b10001, 0b01110 }, // S
    { 0b11111, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100 }, // T
    { 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110 }, // U
    { 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01010, 0b00100 }, // V
    { 0b10001, 0b10001, 0b10001, 0b10101, 0b10101, 0b10101, 0b01010 }, // W
    { 0b10001, 0b10001, 0b01010, 0b00100, 0b01010, 0b10001, 0b10001 }, // X
    { 0b10001, 0b10001, 0b01010, 0b00100, 0b00100, 0b00100, 0b00100 }, // Y
    { 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b10000, 0b11111 }, // Z
};

static const uint8_t *font5x7_get(char c)
{
    if (c >= '0' && c <= '9') return k_font_digits[(int)(c - '0')];
    if (c >= 'A' && c <= 'Z') return k_font_upper[(int)(c - 'A')];
    if (c >= 'a' && c <= 'z') return k_font_upper[(int)(c - 'a')];

    switch (c) {
        case ' ': return k_glyph_space;
        case '.': return k_glyph_dot;
        case ':': return k_glyph_colon;
        case '-': return k_glyph_dash;
        case '_': return k_glyph_underscore;
        case '/': return k_glyph_slash;
        case '\\': return k_glyph_back_slash;
        default:  return k_glyph_qmark;
    }
}

static int font5x7_text_width_px(const char *text)
{
    if (!text) return 0;

    int max_w = 0;
    int cur_w = 0;
    size_t n = 0;
    for (const char *p = text; *p && n < FONT5X7_MAX_TEXT_CHARS; p++, n++) {
        const char ch = *p;
        if (ch == '\r') continue;
        if (ch == '\n') {
            if (cur_w > max_w) max_w = cur_w;
            cur_w = 0;
            continue;
        }
        if (ch == '\t') {
            cur_w += FONT5X7_ADV_X * 4;
            continue;
        }
        cur_w += FONT5X7_ADV_X;
    }
    if (cur_w > max_w) max_w = cur_w;
    return max_w;
}

static int font5x7_text_width_scaled_px(const char *text, int scale)
{
    if (scale < 1) scale = 1;
    if (scale > 5) scale = 5;
    return font5x7_text_width_px(text) * scale;
}

static int font5x7_text_height_px(const char *text)
{
    if (!text || !text[0]) return FONT5X7_ADV_Y;

    int lines = 1;
    size_t n = 0;
    for (const char *p = text; *p && n < FONT5X7_MAX_TEXT_CHARS; p++, n++) {
        if (*p == '\n') lines++;
    }
    return lines * FONT5X7_ADV_Y;
}

static int font5x7_text_height_scaled_px(const char *text, int scale)
{
    if (scale < 1) scale = 1;
    if (scale > 5) scale = 5;
    return font5x7_text_height_px(text) * scale;
}

static inline void mem_to_disp_xy(int mx, int my, int *out_x, int *out_y)
{
    int x = mx;
    int y = my;

    if (s_cfg_mirror_x) x = (s_mem_w - 1) - x;
    if (s_cfg_mirror_y) y = (s_mem_h - 1) - y;

    if (s_cfg_swap_xy) {
        const int t = x;
        x = y;
        y = t;
    }

    *out_x = x;
    *out_y = y;
}

static inline void disp_to_mem_xy(int x, int y, int *out_mx, int *out_my)
{
    int mx = x;
    int my = y;

    if (s_cfg_swap_xy) {
        const int t = mx;
        mx = my;
        my = t;
    }

    if (s_cfg_mirror_x) mx = (s_mem_w - 1) - mx;
    if (s_cfg_mirror_y) my = (s_mem_h - 1) - my;

    *out_mx = mx;
    *out_my = my;
}

// esp_lcd_panel_io_spi queues color transfers asynchronously (spi_device_queue_trans) and
// releases its bus lock immediately after queuing, without waiting for the DMA transfer to
// actually finish — the transaction only gets formally reaped (spi_device_get_trans_result,
// which finalizes the SPI hardware's internal "last command" state) lazily, at the start of the
// *next* call into the panel IO.
//
// A previous version of this function called esp_lcd_panel_io_tx_param(io, -1, NULL, 0), assuming
// that reap alone was enough. It wasn't -- even combined with bios_spi_bus_lock() providing real,
// scheduler-enforced mutual exclusion (proving this was never an application-level software race),
// the SD's first transaction after a flush still hit spi_ll_get_running_cmd(hw)==0. Root cause:
// with lcd_cmd=-1 and no param, panel_io_spi_tx_param()'s send_cmd and param branches are BOTH
// skipped -- it only calls spi_device_get_trans_result() (software bookkeeping), and never
// actually calls spi_new_trans() on our own device. The assert's check only ever runs inside
// spi_new_trans(), so a -1 call never exercised it at all -- it was a no-op with respect to
// verifying real hardware state, this whole time.
//
// Sending an actual command instead forces a genuine spi_device_polling_transmit() on the
// display's own device, which busy-waits for real hardware completion (the same mechanism SD's
// own polling transfers use, and polling-to-polling handoffs on this bus have never asserted).
// 0x00 is ST7789's documented NOP -- safe to send at any time, changes nothing about the panel.
#define ST7789_CMD_NOP 0x00
static void sync_spi_bus_after_flush(void)
{
    if (s_io) {
        (void)esp_lcd_panel_io_tx_param(s_io, ST7789_CMD_NOP, NULL, 0);
    }
}

// A full rewrite of this flush path once replaced esp_lcd_panel_draw_bitmap() (async, DMA-queued
// color transfer) with a manual CASET/RASET/RAMWR sequence sent entirely via
// esp_lcd_panel_io_tx_param() (spi_device_polling_transmit(): busy-waits for genuine hardware
// completion, the same mechanism SD's own transfers use). That was going after the async color
// path as the one thing every earlier mitigation for the shared-bus
// spi_ll_get_running_cmd(hw)==0 assert had in common. It did stop the assert -- but several of
// the "still crashes" reports leading up to it turned out to be on a stale, never-actually-
// reflashed binary, so it's unclear whether that drastic a change was ever really necessary. It
// also introduced a real regression: spi_device_polling_transmit()'s wait is a raw busy-loop (no
// yield), and with display_task pinned to the highest priority on the same core as app_task (the
// game's own logic), every ~3ms row-batch transfer fully monopolized that core -- rendering
// stayed around 19fps but input/game-logic responsiveness cratered, since app_task couldn't run
// until each transfer finished. Back to esp_lcd_panel_draw_bitmap() + waiting on the completion
// semaphore (which genuinely yields the CPU while waiting) below, keeping bios_spi_bus_lock()
// (the real, scheduler-enforced mutex) and sync_spi_bus_after_flush()'s NOP-forced hardware
// verification -- this combination was never clearly ruled out by an actual flashed test before.

// Temporary perf diagnostics: logs averaged per-flush timing every 30 calls so we can see
// whether frame time is dominated by CPU prep (memcpy/transform), the SPI transfer itself, or
// the post-flush bus sync/reap -- instead of guessing after the display/SD shared-bus change.
static uint32_t s_stat_frames;
static int64_t s_stat_prep_us;
static int64_t s_stat_spi_us;
static int64_t s_stat_sync_us;
static int64_t s_stat_total_us;
static int64_t s_stat_bytes;
static int64_t s_stat_batches;
static int64_t s_stat_caset_us;
static int64_t s_stat_raset_us;
static int64_t s_stat_color_us;

static void record_flush_stats(int64_t prep_us, int64_t spi_us, int64_t sync_us, int64_t total_us,
                                int64_t bytes, int64_t batches,
                                int64_t caset_us, int64_t raset_us, int64_t color_us)
{
    s_stat_prep_us += prep_us;
    s_stat_spi_us += spi_us;
    s_stat_sync_us += sync_us;
    s_stat_total_us += total_us;
    s_stat_bytes += bytes;
    s_stat_batches += batches;
    s_stat_caset_us += caset_us;
    s_stat_raset_us += raset_us;
    s_stat_color_us += color_us;
    s_stat_frames++;
    if (s_stat_frames >= 30) {
        // bytes/spi_us -> effective SPI throughput (bytes/us == MB/s), so it can be compared
        // directly against the ~5MB/s theoretical ceiling of a single-line SPI bus at 40MHz, and
        // spi_us/batches -> average cost per row-batch (CASET+RASET polling sends + async color
        // queue + completion wait), to see how much of that time is fixed per-batch overhead vs.
        // actual bit-banging time. caset/raset/color break spi_us down further: CASET and RASET
        // are 4-byte polling commands (bit-time should be negligible), so if they're each costing
        // real microseconds, the overhead is per-transaction, not per-byte.
        const double mbps = (s_stat_spi_us > 0) ? ((double)s_stat_bytes / (double)s_stat_spi_us) : 0.0;
        const double us_per_batch = (s_stat_batches > 0) ? ((double)s_stat_spi_us / (double)s_stat_batches) : 0.0;
        ESP_LOGI(TAG, "flush stats (avg over %u): prep=%lldus spi=%lldus sync=%lldus total=%lldus (~%.1ffps) "
                 "bytes=%lld batches=%lld spi_MBps=%.2f us_per_batch=%.0f caset=%lldus raset=%lldus color=%lldus",
                 (unsigned)s_stat_frames,
                 (long long)(s_stat_prep_us / s_stat_frames),
                 (long long)(s_stat_spi_us / s_stat_frames),
                 (long long)(s_stat_sync_us / s_stat_frames),
                 (long long)(s_stat_total_us / s_stat_frames),
                 (s_stat_total_us > 0) ? (1000000.0 * s_stat_frames / (double)s_stat_total_us) : 0.0,
                 (long long)(s_stat_bytes / s_stat_frames),
                 (long long)(s_stat_batches / s_stat_frames),
                 mbps, us_per_batch,
                 (long long)(s_stat_caset_us / s_stat_frames),
                 (long long)(s_stat_raset_us / s_stat_frames),
                 (long long)(s_stat_color_us / s_stat_frames));
        s_stat_frames = 0;
        s_stat_prep_us = 0;
        s_stat_spi_us = 0;
        s_stat_sync_us = 0;
        s_stat_total_us = 0;
        s_stat_bytes = 0;
        s_stat_batches = 0;
        s_stat_caset_us = 0;
        s_stat_raset_us = 0;
        s_stat_color_us = 0;
    }
}

// Diagnostic-only re-implementation of what esp_lcd_panel_draw_bitmap()/panel_st7789_draw_bitmap()
// do internally (CASET, RASET, then queue the color data and wait for the completion ISR) --
// broken into separately-timed steps so the ~9ms/batch cost seen in flush stats can be attributed
// to a specific transaction instead of guessed at. x_start/y_start/x_end/y_end are in the same
// (already gapped) space esp_lcd_panel_draw_bitmap() would receive; the x_gap/y_gap addition
// panel_st7789_draw_bitmap() normally does internally is replicated here via s_x_gap/s_y_gap.
static esp_err_t send_rect_diag(int x_start, int y_start, int x_end, int y_end,
                                 const uint16_t *color_data, size_t color_len,
                                 int64_t *caset_us, int64_t *raset_us, int64_t *color_us)
{
    x_start += s_x_gap;
    x_end += s_x_gap;
    y_start += s_y_gap;
    y_end += s_y_gap;

    int64_t t0 = esp_timer_get_time();
    esp_err_t ret = esp_lcd_panel_io_tx_param(s_io, LCD_CMD_CASET, (uint8_t[]) {
        (x_start >> 8) & 0xFF, x_start & 0xFF, ((x_end - 1) >> 8) & 0xFF, (x_end - 1) & 0xFF,
    }, 4);
    *caset_us += esp_timer_get_time() - t0;
    if (ret != ESP_OK) return ret;

    int64_t t1 = esp_timer_get_time();
    ret = esp_lcd_panel_io_tx_param(s_io, LCD_CMD_RASET, (uint8_t[]) {
        (y_start >> 8) & 0xFF, y_start & 0xFF, ((y_end - 1) >> 8) & 0xFF, (y_end - 1) & 0xFF,
    }, 4);
    *raset_us += esp_timer_get_time() - t1;
    if (ret != ESP_OK) return ret;

    int64_t t2 = esp_timer_get_time();
    ret = esp_lcd_panel_io_tx_color(s_io, LCD_CMD_RAMWR, color_data, color_len);
    if (ret == ESP_OK) {
        if (xSemaphoreTake(s_color_done_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
            ret = ESP_ERR_TIMEOUT;
        }
    }
    *color_us += esp_timer_get_time() - t2;
    return ret;
}

static esp_err_t flush_rect_from_fb(int x0, int y0, int x1, int y1)
{
    const int w = x1 - x0;
    const int h = y1 - y0;
    if (w <= 0 || h <= 0) return ESP_OK;

    const int64_t t_start = esp_timer_get_time();
    int64_t prep_us = 0, spi_us = 0;
    int64_t caset_us = 0, raset_us = 0, color_us = 0;

    if (!s_cfg_swap_xy && !s_cfg_mirror_x && !s_cfg_mirror_y) {
        // Held for the entire flush (all row batches + the final reap), not per-batch: see
        // bios_spi_bus_lock()'s comment in sd_card.c for why this exists. Must be released on
        // every exit path below, including the error returns mid-loop.
        bios_spi_bus_lock();
        for (int y = y0; y < y1; y += s_flush_lines) {
            const int lines = (y + s_flush_lines <= y1) ? s_flush_lines : (y1 - y);

            const int64_t t_prep0 = esp_timer_get_time();
            for (int ly = 0; ly < lines; ly++) {
                const uint16_t *src = s_fb + (size_t)(y + ly) * (size_t)s_w + (size_t)x0;
                uint16_t *dst = s_flush_buf + (size_t)ly * (size_t)w;
                memcpy(dst, src, (size_t)w * sizeof(uint16_t));
            }
            prep_us += esp_timer_get_time() - t_prep0;

            const int64_t t_spi0 = esp_timer_get_time();
            const esp_err_t ret = send_rect_diag(x0, y, x1, y + lines, s_flush_buf,
                                                  (size_t)w * (size_t)lines * sizeof(uint16_t),
                                                  &caset_us, &raset_us, &color_us);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "SPI flush failed/timed out: 0x%x", ret);
                bios_spi_bus_unlock();
                return ret;
            }
            spi_us += esp_timer_get_time() - t_spi0;
        }

        const int64_t t_sync0 = esp_timer_get_time();
        sync_spi_bus_after_flush();
        const int64_t sync_us = esp_timer_get_time() - t_sync0;
        bios_spi_bus_unlock();
        const int64_t batches = ((int64_t)h + s_flush_lines - 1) / s_flush_lines;
        //record_flush_stats(prep_us, spi_us, sync_us, esp_timer_get_time() - t_start,
        //                    (int64_t)w * h * sizeof(uint16_t), batches,
        //                    caset_us, raset_us, color_us);
        return ESP_OK;
    }

    //applying display transform in software, framebuffer in display-space, while the panel is addressed in memory-space (s_mem_w x s_mem_h)
    const int dx0 = x0;
    const int dy0 = y0;
    const int dx1 = x1 - 1;
    const int dy1 = y1 - 1;
    if (dx1 < dx0 || dy1 < dy0) return ESP_OK;

    int mx00, my00, mx10, my10, mx01, my01, mx11, my11;
    disp_to_mem_xy(dx0, dy0, &mx00, &my00);
    disp_to_mem_xy(dx1, dy0, &mx10, &my10);
    disp_to_mem_xy(dx0, dy1, &mx01, &my01);
    disp_to_mem_xy(dx1, dy1, &mx11, &my11);

    int mx0 = mx00;
    int mx1 = mx00;
    int my0 = my00;
    int my1 = my00;

    if (mx10 < mx0) mx0 = mx10;
    if (mx10 > mx1) mx1 = mx10;
    if (my10 < my0) my0 = my10;
    if (my10 > my1) my1 = my10;

    if (mx01 < mx0) mx0 = mx01;
    if (mx01 > mx1) mx1 = mx01;
    if (my01 < my0) my0 = my01;
    if (my01 > my1) my1 = my01;

    if (mx11 < mx0) mx0 = mx11;
    if (mx11 > mx1) mx1 = mx11;
    if (my11 < my0) my0 = my11;
    if (my11 > my1) my1 = my11;


    mx1++;
    my1++;


    if (mx0 < 0) mx0 = 0;
    if (my0 < 0) my0 = 0;
    if (mx1 > s_mem_w) mx1 = s_mem_w;
    if (my1 > s_mem_h) my1 = s_mem_h;
    if (mx1 <= mx0 || my1 <= my0) return ESP_OK;

    const int mw = mx1 - mx0;

    // Held for the entire flush (all row batches + the final reap), not per-batch: see
    // bios_spi_bus_lock()'s comment in sd_card.c for why this exists. Must be released on every
    // exit path below, including the error returns mid-loop.
    bios_spi_bus_lock();
    for (int my = my0; my < my1; my += s_flush_lines) {
        const int lines = (my + s_flush_lines <= my1) ? s_flush_lines : (my1 - my);

        const int64_t t_prep0 = esp_timer_get_time();
        for (int ly = 0; ly < lines; ly++) {
            const int row_my = my + ly;
            uint16_t *dst = s_flush_buf + (size_t)ly * (size_t)mw;

            // mem_to_disp_xy() is a fixed orthogonal transform (mirror/swap flags are set once at
            // init and never change at runtime), so within one row (row_my constant) it reduces to
            // an affine map: one output axis is constant for the whole row, the other walks mx with
            // a fixed +1/-1 stride. Calling the generic per-pixel function (3 branches + 2 writes)
            // for every pixel was the dominant cost in "prep" -- ~21ms/flush for a near-full-screen
            // dirty rect. Hoisting the branch evaluation to once per row and reducing the inner loop
            // to a single pointer walk keeps the exact same mapping while cutting that to a memcpy-
            // like cost.
            const int y_pre = s_cfg_mirror_y ? (s_mem_h - 1 - row_my) : row_my;
            const int x_pre0 = s_cfg_mirror_x ? (s_mem_w - 1 - mx0) : mx0;
            const int x_pre_step = s_cfg_mirror_x ? -1 : 1;

            int dx0, dy0, idx_step;
            if (s_cfg_swap_xy) {
                dx0 = y_pre;
                dy0 = x_pre0;
                idx_step = x_pre_step * s_w;
            } else {
                dx0 = x_pre0;
                dy0 = y_pre;
                idx_step = x_pre_step;
            }

            const uint16_t *src = s_fb + (size_t)dy0 * (size_t)s_w + (size_t)dx0;
            for (int mx = mx0; mx < mx1; mx++) {
                dst[mx - mx0] = *src;
                src += idx_step;
            }
        }
        prep_us += esp_timer_get_time() - t_prep0;

        const int64_t t_spi0 = esp_timer_get_time();
        const esp_err_t ret = send_rect_diag(mx0, my, mx1, my + lines, s_flush_buf,
                                              (size_t)mw * (size_t)lines * sizeof(uint16_t),
                                              &caset_us, &raset_us, &color_us);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SPI flush failed/timed out: 0x%x", ret);
            bios_spi_bus_unlock();
            return ret;
        }
        spi_us += esp_timer_get_time() - t_spi0;
    }

    const int64_t t_sync0 = esp_timer_get_time();
    sync_spi_bus_after_flush();
    const int64_t sync_us = esp_timer_get_time() - t_sync0;
    bios_spi_bus_unlock();
    {
        const int64_t batches = ((int64_t)(my1 - my0) + s_flush_lines - 1) / s_flush_lines;
        //record_flush_stats(prep_us, spi_us, sync_us, esp_timer_get_time() - t_start,
        //                    (int64_t)mw * (my1 - my0) * sizeof(uint16_t), batches,
        //                    caset_us, raset_us, color_us);
    }
    return ESP_OK;
}

static inline void fb_set_pixel_clipped(int x, int y, uint16_t col)
{
    if ((unsigned)x >= (unsigned)s_w || (unsigned)y >= (unsigned)s_h) return;
    s_fb[(size_t)y * (size_t)s_w + (size_t)x] = col;
}

static inline void fb_hline_clipped(int x0, int x1, int y, uint16_t col)
{
    if ((unsigned)y >= (unsigned)s_h) return;
    if (x0 > x1) { const int t = x0; x0 = x1; x1 = t; }
    if (x0 < 0) x0 = 0;
    if (x1 >= s_w) x1 = s_w - 1;
    if (x0 > x1) return;
    uint16_t *row = s_fb + (size_t)y * (size_t)s_w + (size_t)x0;
    for (int x = x0; x <= x1; x++) *row++ = col;
}

// Midpoint (Bresenham) circle: walks one octant (x from 0, y from radius, x<=y) and mirrors each
// step 8-way for the outline, or as 4 horizontal spans for the fill -- O(radius) steps instead of
// checking every pixel in the bounding box against x^2+y^2<=r^2.
static void raster_circle(int cx, int cy, int radius, uint16_t col, bool filled)
{
    if (radius < 0) return;
    if (radius == 0) {
        fb_set_pixel_clipped(cx, cy, col);
        return;
    }

    int x = 0;
    int y = radius;
    int d = 3 - 2 * radius;

    while (y >= x) {
        if (filled) {
            fb_hline_clipped(cx - x, cx + x, cy + y, col);
            fb_hline_clipped(cx - x, cx + x, cy - y, col);
            fb_hline_clipped(cx - y, cx + y, cy + x, col);
            fb_hline_clipped(cx - y, cx + y, cy - x, col);
        } else {
            fb_set_pixel_clipped(cx + x, cy + y, col);
            fb_set_pixel_clipped(cx - x, cy + y, col);
            fb_set_pixel_clipped(cx + x, cy - y, col);
            fb_set_pixel_clipped(cx - x, cy - y, col);
            fb_set_pixel_clipped(cx + y, cy + x, col);
            fb_set_pixel_clipped(cx - y, cy + x, col);
            fb_set_pixel_clipped(cx + y, cy - x, col);
            fb_set_pixel_clipped(cx - y, cy - x, col);
        }

        x++;
        if (d > 0) {
            y--;
            d += 4 * (x - y) + 10;
        } else {
            d += 4 * x + 6;
        }
    }
}

static void apply_list_to_fb(const draw_list_t *l)
{
    for (uint16_t i = 0; i < l->count; i++) {
        const draw_cmd_t *c = &l->cmds[i];
        if (c->type == CMD_CLEAR) {
            const uint16_t col = rgb565_to_wire(c->u.clear_rgb565);
            const int count = s_w * s_h;
            for (int p = 0; p < count; p++) s_fb[p] = col;
        } else if (c->type == CMD_FILL_RECT) {
            int x = c->u.rect.x;
            int y = c->u.rect.y;
            int w = c->u.rect.w;
            int h = c->u.rect.h;
            const uint16_t col = rgb565_to_wire(c->u.rect.rgb565);

            if (w <= 0 || h <= 0) continue;
            if (x < 0) {
                w += x;
                x = 0;
            }
            if (y < 0) {
                h += y;
                y = 0;
            }
            if (x >= s_w || y >= s_h) continue;
            if (x + w > s_w) w = s_w - x;
            if (y + h > s_h) h = s_h - y;
            if (w <= 0 || h <= 0) continue;

            for (int yy = 0; yy < h; yy++) {
                uint16_t *row = s_fb + (size_t)(y + yy) * (size_t)s_w + (size_t)x;
                for (int xx = 0; xx < w; xx++) row[xx] = col;
            }
        } else if (c->type == CMD_DRAW_TEXT) {
            const int x0 = c->u.text.x;
            const int y0 = c->u.text.y;
            const uint16_t col = rgb565_to_wire(c->u.text.rgb565);
            const uint16_t off = c->u.text.text_off;
            const uint16_t len = c->u.text.text_len;
            int scale = (int)c->u.text.scale;
            if (scale < 1) scale = 1;
            if (scale > 5) scale = 5;
            if (off >= sizeof(l->text_pool)) continue;

            const char *text = &l->text_pool[off];

            int cx = x0;
            int cy = y0;
            for (uint16_t ti = 0; ti < len && text[ti]; ti++) {
                const char ch = text[ti];
                if (ch == '\r') continue;
                if (ch == '\n') {
                    cx = x0;
                    cy += FONT5X7_ADV_Y * scale;
                    continue;
                }
                if (ch == '\t') {
                    cx += FONT5X7_ADV_X * 4 * scale;
                    continue;
                }

                const uint8_t *g = font5x7_get(ch);
                for (int row_i = 0; row_i < FONT5X7_H; row_i++) {
                    const uint8_t bits = g[row_i];
                    if (bits == 0) continue;
                    const int py = cy + row_i * scale;
                    if ((unsigned)py >= (unsigned)s_h) continue;

                    for (int col_i = 0; col_i < FONT5X7_W; col_i++) {
                        if ((bits & (1u << (FONT5X7_W - 1 - col_i))) == 0) continue;
                        const int px = cx + col_i * scale;
                        for (int sy = 0; sy < scale; sy++) {
                            const int spy = py + sy;
                            if ((unsigned)spy >= (unsigned)s_h) continue;
                            for (int sx = 0; sx < scale; sx++) {
                                const int spx = px + sx;
                                if ((unsigned)spx >= (unsigned)s_w) continue;
                                s_fb[(size_t)spy * (size_t)s_w + (size_t)spx] = col;
                            }
                        }
                    }
                }

                cx += FONT5X7_ADV_X * scale;
            }
        } else if (c->type == CMD_DRAW_IMAGE) {
            const int dst_x0 = c->u.image.x;
            const int dst_y0 = c->u.image.y;
            const int asset_id = (int)c->u.image.asset_id;

            uint32_t n = 0;
            if (bios_assets_get_eimg_cmd_count(asset_id, &n) != ESP_OK) {
                bios_assets_ref_dec(asset_id);
                continue;
            }

            for (uint32_t ci = 0; ci < n; ci++) {
                bios_eimg_cmd_t cmd;
                if (bios_assets_read_eimg_cmd(asset_id, ci, &cmd) != ESP_OK) {
                    break;
                }
                if (cmd.type == 1) {
                    int x = dst_x0 + (int)cmd.x;
                    int y = dst_y0 + (int)cmd.y;
                    int w = (int)cmd.w;
                    int h = (int)cmd.h;
                    const uint16_t col = cmd.color;

                    if (w <= 0 || h <= 0) continue;
                    if (x < 0) {
                        w += x;
                        x = 0;
                    }
                    if (y < 0) {
                        h += y;
                        y = 0;
                    }
                    if (x >= s_w || y >= s_h) continue;
                    if (x + w > s_w) w = s_w - x;
                    if (y + h > s_h) h = s_h - y;
                    if (w <= 0 || h <= 0) continue;

                    for (int yy = 0; yy < h; yy++) {
                        uint16_t *row = s_fb + (size_t)(y + yy) * (size_t)s_w + (size_t)x;
                        for (int xx = 0; xx < w; xx++) row[xx] = col;
                    }
                } else if (cmd.type == 2) {
                    const int px = dst_x0 + (int)cmd.x;
                    const int py = dst_y0 + (int)cmd.y;
                    if ((unsigned)px >= (unsigned)s_w || (unsigned)py >= (unsigned)s_h) continue;
                    s_fb[(size_t)py * (size_t)s_w + (size_t)px] = cmd.color;
                }
            }

            bios_assets_ref_dec(asset_id);
        } else if (c->type == CMD_FILL_CIRCLE) {
            raster_circle(c->u.circle.cx, c->u.circle.cy, c->u.circle.radius,
                          rgb565_to_wire(c->u.circle.rgb565), true);
        } else if (c->type == CMD_DRAW_CIRCLE) {
            raster_circle(c->u.circle.cx, c->u.circle.cy, c->u.circle.radius,
                          rgb565_to_wire(c->u.circle.rgb565), false);
        }
    }
}

static void display_task(void *arg)
{
    (void)arg;

    while (1) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (!s_panel || !s_fb || !s_flush_buf || !s_color_done_sem) {
            if (s_present_done_sem) xSemaphoreGive(s_present_done_sem);
            s_display_busy = false;
            continue;
        }

        portENTER_CRITICAL(&s_list_mux);
        
        draw_list_t *front = s_front_list;
        if (front && front->count > 0 && front->dirty) {
            s_proc_list = *front;
            list_reset(front);
        } else {
            s_proc_list.count = 0;
            s_proc_list.dirty = false;
            s_proc_list.text_used = 0;
        }
        portEXIT_CRITICAL(&s_list_mux);

        if (s_proc_list.count == 0 || !s_proc_list.dirty) {
            if (s_present_done_sem) xSemaphoreGive(s_present_done_sem);
            s_display_busy = false;
            continue;
        }

        apply_list_to_fb(&s_proc_list);

        wait_for_frame_pace();
        (void)flush_rect_from_fb(s_proc_list.x0, s_proc_list.y0, s_proc_list.x1, s_proc_list.y1);
        if (s_present_done_sem) xSemaphoreGive(s_present_done_sem);
        s_display_busy = false;
    }
}

esp_err_t bios_display_init(const bios_display_pins_t *pins)
{
    if (!pins) return ESP_ERR_INVALID_ARG;
    if (pins->cs < 0 || pins->dc < 0) {
        ESP_LOGW(TAG, "Display pins not configured (need disp_cs and disp_dc)");
        return ESP_ERR_INVALID_STATE;
    }

    s_w = (pins->width > 0) ? pins->width : 320;
    s_h = (pins->height > 0) ? pins->height : 240;

    // Keep the framebuffer in logical display-space (the coordinates games/BIOS use),
    // and map to the panel's memory-space in software during flush.
    //
    // For rotated displays the panel memory dimensions differ from the logical ones
    // (e.g. a 320x240 landscape framebuffer often maps to a 240x320 portrait GRAM).
    // Hardware swap/mirror here caused edge corruption because draw_bitmap() was still
    // fed logical 320x240 bounds against the rotated panel address space.
    s_cfg_swap_xy = pins->swap_xy;
    s_cfg_mirror_x = pins->mirror_x;
    s_cfg_mirror_y = pins->mirror_y;
    s_mem_w = pins->swap_xy ? s_h : s_w;
    s_mem_h = pins->swap_xy ? s_w : s_h;

    int mosi = (pins->mosi >= 0) ? pins->mosi : BIOS_SD_SPI_MOSI;
    int miso = (pins->miso >= 0) ? pins->miso : BIOS_SD_SPI_MISO;
    int sck = (pins->sck >= 0) ? pins->sck : BIOS_SD_SPI_SCLK;

    spi_host_device_t host = SPI2_HOST;
    if (mosi != BIOS_SD_SPI_MOSI || miso != BIOS_SD_SPI_MISO || sck != BIOS_SD_SPI_SCLK) {
        host = SPI3_HOST;
    }

    const size_t fb_bytes = (size_t)s_w * (size_t)s_h * sizeof(uint16_t);
    if ((size_t)s_w * (size_t)s_h > (size_t)(BIOS_DISPLAY_MAX_W * BIOS_DISPLAY_MAX_H)) {
        ESP_LOGE(TAG, "Display %dx%d exceeds the static framebuffer bound (%dx%d)", s_w, s_h,
                 BIOS_DISPLAY_MAX_W, BIOS_DISPLAY_MAX_H);
        return ESP_ERR_NO_MEM;
    }
    if (!s_fb) s_fb = s_fb_storage;

    if (!s_flush_buf) {
        const int flush_w = s_mem_w;
        const size_t flush_bytes = (size_t)s_mem_w * (size_t)s_flush_lines * sizeof(uint16_t);
        s_flush_buf = (uint16_t *)heap_caps_malloc(flush_bytes, MALLOC_CAP_DMA);
        if (!s_flush_buf) {
            ESP_LOGE(TAG, "No DMA memory for flush buffer (%u bytes)", (unsigned)flush_bytes);
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "Flush buffer: %p (%dx%d lines=%d)", (void *)s_flush_buf, flush_w, s_flush_lines, s_flush_lines);
    }

    const int max_xfer_w = s_mem_w;
    spi_bus_config_t buscfg = {
        .mosi_io_num = mosi,
        .miso_io_num = miso,
        .sclk_io_num = sck,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = max_xfer_w * s_flush_lines * 2 + 8,
    };

    esp_err_t ret = spi_bus_initialize(host, &buscfg, SPI_DMA_CH_AUTO);
    if (ret == ESP_ERR_INVALID_STATE) ret = ESP_OK;
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: 0x%x", ret);
        return ret;
    }

    const int pclk_hz = (pins->pclk_hz > 0) ? pins->pclk_hz : (20 * 1000 * 1000);

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = pins->cs,
        .dc_gpio_num = pins->dc,
        .spi_mode = 0,
        .pclk_hz = pclk_hz,
        .trans_queue_depth = 1,
        .on_color_trans_done = on_color_trans_done,
        .user_ctx = NULL,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        // Hardware-timed CS hold after each transaction (SPI bit-cycles, implemented directly in
        // the SPI peripheral's own timing state machine -- not a software delay, and not the same
        // kind of margin already ruled out by testing at 10MHz). Maxed out as one more attempt at
        // the shared-bus spi_ll_get_running_cmd(hw)==0 assert that survives every other fix tried
        // so far (real mutex, hardware-verified polling completion, eliminating the async DMA
        // path entirely, 4x slower clock).
        .cs_ena_posttrans = 16,
    };

    ret = esp_lcd_new_panel_io_spi(host, &io_cfg, &s_io);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Panel IO (SPI) create failed: 0x%x", ret);
        return ret;
    }

    // Diagnostic only: esp_lcd_new_panel_io_spi() doesn't expose the spi_device_handle_t it
    // creates internally, so the only way to see what clock the driver actually programmed for
    // our requested pclk_hz (vs. what it silently rounds down to) is to add a throwaway device
    // with the same clock_speed_hz and ask it. spics_io_num=-1 means it drives no CS pin, so this
    // can't interfere with the real display or SD devices already on the bus -- added and removed
    // once here, nothing kept around at runtime.
    {
        spi_device_interface_config_t probe_cfg = {
            .clock_speed_hz = pclk_hz,
            .mode = 0,
            .spics_io_num = -1,
            .queue_size = 1,
        };
        spi_device_handle_t probe_dev = NULL;
        if (spi_bus_add_device(host, &probe_cfg, &probe_dev) == ESP_OK) {
            int actual_khz = 0;
            if (spi_device_get_actual_freq(probe_dev, &actual_khz) == ESP_OK) {
                ESP_LOGI(TAG, "Display SPI: requested pclk_hz=%d actual=%dkHz", pclk_hz, actual_khz);
            }
            spi_bus_remove_device(probe_dev);
        }
    }

    const char *type = (pins->type[0] != 0) ? pins->type : "ST7789";
    if (strcasecmp(type, "ST7789V") == 0) type = "ST7789";

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = pins->reset,
        .rgb_ele_order = pins->bgr ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };

    if (strcasecmp(type, "ST7789") == 0) {
        ret = esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel);
    } else {
        ESP_LOGE(TAG, "Unsupported display type: %s (supported: ST7789, ST7789V)", pins->type);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Panel create failed: 0x%x", ret);
        return ret;
    }

    (void)esp_lcd_panel_reset(s_panel);
    (void)esp_lcd_panel_init(s_panel);
    (void)esp_lcd_panel_disp_on_off(s_panel, true);

    (void)esp_lcd_panel_set_gap(s_panel, pins->x_gap, pins->y_gap);
    s_x_gap = pins->x_gap;
    s_y_gap = pins->y_gap;
    (void)esp_lcd_panel_invert_color(s_panel, pins->invert);
    (void)esp_lcd_panel_mirror(s_panel, false, false);
    (void)esp_lcd_panel_swap_xy(s_panel, false);

    init_backlight_if_needed(pins->led);
    bios_display_set_backlight_percent(0);

    s_frame_period_us = (pins->fps > 0) ? (1000000u / (uint32_t)pins->fps) : 0;
    s_last_present_us = 0;

    if (!s_color_done_sem) {
        s_color_done_sem = xSemaphoreCreateCounting(8, 0);
        if (!s_color_done_sem) {
            ESP_LOGE(TAG, "No memory for display semaphore");
            return ESP_ERR_NO_MEM;
        }
    }

    if (!s_present_done_sem) {
        s_present_done_sem = xSemaphoreCreateBinary();
        if (!s_present_done_sem) {
            ESP_LOGE(TAG, "No memory for present semaphore");
            return ESP_ERR_NO_MEM;
        }
    }

    list_reset(&s_list_a);
    list_reset(&s_list_b);
    list_reset(&s_proc_list);
    s_front_list = &s_list_a;
    s_back_list = &s_list_b;

    if (!s_display_task) {
        BaseType_t ok = pdFAIL;
#if CONFIG_FREERTOS_UNICORE
        ok = xTaskCreate(display_task, "bios_display", 4096, NULL, tskIDLE_PRIORITY + 4, &s_display_task);
#else
        ok = xTaskCreatePinnedToCore(display_task, "bios_display", 4096, NULL, tskIDLE_PRIORITY + 4, &s_display_task, 0);
#endif
        if (ok != pdPASS) return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Framebuffer: fb=%p bytes=%u", (void *)s_fb, (unsigned)fb_bytes);
    ESP_LOGI(TAG,
             "SPI display ready: host=%d type=%s MOSI=%d MISO=%d SCK=%d CS=%d DC=%d RST=%d LED=%d pclk_hz=%d",
             (int)host, type, mosi, miso, sck, pins->cs, pins->dc, pins->reset, pins->led, pclk_hz);
    ESP_LOGI(TAG,
             "Display config: %dx%d gap=%d,%d invert=%d mirror=%d,%d swap_xy=%d order=%s",
             s_w, s_h, pins->x_gap, pins->y_gap, (int)pins->invert,
             (int)pins->mirror_x, (int)pins->mirror_y, (int)pins->swap_xy,
             pins->bgr ? "BGR" : "RGB");


    for (int i = 0; i < s_w * s_h; i++) s_fb[i] = 0;
    portENTER_CRITICAL(&s_list_mux);
    if (s_back_list) {
        s_back_list->cmds[0].type = CMD_CLEAR;
        s_back_list->cmds[0].u.clear_rgb565 = 0x0000;
        s_back_list->count = 1;
        s_back_list->dirty = true;
        s_back_list->x0 = 0;
        s_back_list->y0 = 0;
        s_back_list->x1 = s_w;
        s_back_list->y1 = s_h;
    }
    portEXIT_CRITICAL(&s_list_mux);
    (void)bios_display_present();

    return ESP_OK;
}

esp_err_t bios_display_get_size(int *out_w, int *out_h)
{
    if (!out_w || !out_h) return ESP_ERR_INVALID_ARG;
    if (s_w <= 0 || s_h <= 0) return ESP_ERR_INVALID_STATE;
    *out_w = s_w;
    *out_h = s_h;
    return ESP_OK;
}

esp_err_t bios_display_clear(uint16_t rgb565)
{
    portENTER_CRITICAL(&s_list_mux);
    if (s_back_list && s_back_list->count < (sizeof(s_back_list->cmds) / sizeof(s_back_list->cmds[0]))) {
        draw_cmd_t *c = &s_back_list->cmds[s_back_list->count++];
        c->type = CMD_CLEAR;
        c->u.clear_rgb565 = rgb565;
        s_back_list->dirty = true;
        s_back_list->x0 = 0;
        s_back_list->y0 = 0;
        s_back_list->x1 = s_w;
        s_back_list->y1 = s_h;
    }
    portEXIT_CRITICAL(&s_list_mux);
    return ESP_OK;
}

esp_err_t bios_display_fill_rect(int x, int y, int w, int h, uint16_t rgb565)
{
    if (w <= 0 || h <= 0) return ESP_OK;
    if (x < 0 || y < 0 || x >= s_w || y >= s_h) return ESP_OK;

    portENTER_CRITICAL(&s_list_mux);
    if (s_back_list && s_back_list->count < (sizeof(s_back_list->cmds) / sizeof(s_back_list->cmds[0]))) {
        draw_cmd_t *c = &s_back_list->cmds[s_back_list->count++];
        c->type = CMD_FILL_RECT;
        c->u.rect.x = (int16_t)x;
        c->u.rect.y = (int16_t)y;
        c->u.rect.w = (int16_t)w;
        c->u.rect.h = (int16_t)h;
        c->u.rect.rgb565 = rgb565;
        list_add_dirty(s_back_list, x, y, w, h);
    }
    portEXIT_CRITICAL(&s_list_mux);
    return ESP_OK;
}

esp_err_t bios_display_fill_circle(int cx, int cy, int radius, uint16_t rgb565)
{
    if (radius < 0) return ESP_OK;

    portENTER_CRITICAL(&s_list_mux);
    if (s_back_list && s_back_list->count < (sizeof(s_back_list->cmds) / sizeof(s_back_list->cmds[0]))) {
        draw_cmd_t *c = &s_back_list->cmds[s_back_list->count++];
        c->type = CMD_FILL_CIRCLE;
        c->u.circle.cx = (int16_t)cx;
        c->u.circle.cy = (int16_t)cy;
        c->u.circle.radius = (int16_t)radius;
        c->u.circle.rgb565 = rgb565;
        list_add_dirty(s_back_list, cx - radius, cy - radius, 2 * radius + 1, 2 * radius + 1);
    }
    portEXIT_CRITICAL(&s_list_mux);
    return ESP_OK;
}

esp_err_t bios_display_draw_circle(int cx, int cy, int radius, uint16_t rgb565)
{
    if (radius < 0) return ESP_OK;

    portENTER_CRITICAL(&s_list_mux);
    if (s_back_list && s_back_list->count < (sizeof(s_back_list->cmds) / sizeof(s_back_list->cmds[0]))) {
        draw_cmd_t *c = &s_back_list->cmds[s_back_list->count++];
        c->type = CMD_DRAW_CIRCLE;
        c->u.circle.cx = (int16_t)cx;
        c->u.circle.cy = (int16_t)cy;
        c->u.circle.radius = (int16_t)radius;
        c->u.circle.rgb565 = rgb565;
        list_add_dirty(s_back_list, cx - radius, cy - radius, 2 * radius + 1, 2 * radius + 1);
    }
    portEXIT_CRITICAL(&s_list_mux);
    return ESP_OK;
}

esp_err_t bios_display_draw_image(int x, int y, int asset_id)
{
    if (!s_display_task) return ESP_ERR_INVALID_STATE;

    int iw = 0, ih = 0;
    esp_err_t a = bios_assets_get_eimg_size(asset_id, &iw, &ih);
    if (a != ESP_OK) return a;

    // Hold a reference until the display task consumes the command.
    if (!bios_assets_ref_inc(asset_id)) return ESP_ERR_NOT_FOUND;

    portENTER_CRITICAL(&s_list_mux);

    if (!s_back_list) {
        portEXIT_CRITICAL(&s_list_mux);
        bios_assets_ref_dec(asset_id);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_back_list->count >= (sizeof(s_back_list->cmds) / sizeof(s_back_list->cmds[0]))) {
        portEXIT_CRITICAL(&s_list_mux);
        bios_assets_ref_dec(asset_id);
        return ESP_ERR_INVALID_SIZE;
    }

    draw_cmd_t *c = &s_back_list->cmds[s_back_list->count++];
    c->type = CMD_DRAW_IMAGE;
    c->u.image.x = (int16_t)x;
    c->u.image.y = (int16_t)y;
    c->u.image.asset_id = (int16_t)asset_id;
    c->u.image.reserved0 = 0;

    list_add_dirty(s_back_list, x, y, iw, ih);

    portEXIT_CRITICAL(&s_list_mux);
    return ESP_OK;
}

esp_err_t bios_display_draw_text(int x, int y, const char *text, uint16_t rgb565)
{
    return bios_display_draw_text_scaled(x, y, text, rgb565, 1);
}

esp_err_t bios_display_draw_text_scaled(int x, int y, const char *text, uint16_t rgb565, int scale)
{
    if (!text || !text[0]) return ESP_OK;
    if (x < 0 || y < 0 || x >= s_w || y >= s_h) return ESP_OK;
    if (text == NULL) return ESP_ERR_INVALID_ARG;
    if (scale < 1) scale = 1;
    if (scale > 5) scale = 5;

    portENTER_CRITICAL(&s_list_mux);

    if (!s_back_list) {
        portEXIT_CRITICAL(&s_list_mux);
        return ESP_ERR_INVALID_STATE;
    }

    if (s_back_list->count >= (sizeof(s_back_list->cmds) / sizeof(s_back_list->cmds[0]))) {
        portEXIT_CRITICAL(&s_list_mux);
        return ESP_ERR_NO_MEM;
    }

    const size_t pool_cap = sizeof(s_back_list->text_pool);
    const size_t pool_left = (s_back_list->text_used < pool_cap) ? (pool_cap - s_back_list->text_used) : 0;
    if (pool_left < 2) {
        portEXIT_CRITICAL(&s_list_mux);
        return ESP_ERR_NO_MEM;
    }

    //copying only what fits. this keeps the API safe, even if the caller passes a long string
    const size_t max_len = pool_left - 1;
    size_t len = 0;
    while (len < max_len && len < FONT5X7_MAX_TEXT_CHARS && text[len] != 0) len++;

    const uint16_t off = s_back_list->text_used;
    memcpy(&s_back_list->text_pool[off], text, len);
    s_back_list->text_pool[off + len] = 0;
    s_back_list->text_used = (uint16_t)(s_back_list->text_used + (uint16_t)(len + 1));

    draw_cmd_t *c = &s_back_list->cmds[s_back_list->count++];
    c->type = CMD_DRAW_TEXT;
    c->u.text.x = (int16_t)x;
    c->u.text.y = (int16_t)y;
    c->u.text.rgb565 = rgb565;
    c->u.text.text_off = off;
    c->u.text.text_len = (uint16_t)len;
    c->u.text.scale = (uint8_t)scale;
    c->u.text.reserved0 = 0;

    const char *stored = &s_back_list->text_pool[off];
    const int tw = font5x7_text_width_scaled_px(stored, scale);
    const int th = font5x7_text_height_scaled_px(stored, scale);
    list_add_dirty(s_back_list, x, y, tw, th);

    portEXIT_CRITICAL(&s_list_mux);
    return ESP_OK;
}

int bios_display_text_width(const char *text)
{
    return font5x7_text_width_px(text);
}

int bios_display_text_height(void)
{
    return FONT5X7_ADV_Y;
}

esp_err_t bios_display_present(void)
{
    if (!s_display_task) return ESP_ERR_INVALID_STATE;

    if (s_present_done_sem) {
        while (xSemaphoreTake(s_present_done_sem, 0) == pdTRUE) {
        }
    }

    portENTER_CRITICAL(&s_list_mux);
    //instantly swapping pointers
    draw_list_t *tmp = s_front_list;
    s_front_list = s_back_list;
    s_back_list = tmp;
    if (s_back_list) list_reset(s_back_list);
    s_display_busy = true;
    portEXIT_CRITICAL(&s_list_mux);

    xTaskNotifyGive(s_display_task);
    taskYIELD();
    return ESP_OK;
}

esp_err_t bios_display_wait_idle(uint32_t timeout_ms)
{
    if (!s_display_task) return ESP_ERR_INVALID_STATE;

    // Poll s_display_busy rather than taking s_present_done_sem once: that semaphore only ever
    // tells us "one frame finished," not "nothing else is queued behind it" -- see s_display_busy's
    // comment for why that distinction matters (it's the actual cause of a shared-SPI-bus race at
    // low fps). A 1-tick poll interval is cheap and keeps this responsive; the flag is only ever
    // read here, so there's no risk of missing a transition.
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        if (!s_display_busy) return ESP_OK;
        if (xTaskGetTickCount() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
}

esp_err_t bios_display_reset_state(uint16_t rgb565)
{
    if (!s_display_task || !s_fb) return ESP_ERR_INVALID_STATE;

    const uint16_t wire = rgb565_to_wire(rgb565);

    portENTER_CRITICAL(&s_list_mux);
    list_reset(&s_list_a);
    list_reset(&s_list_b);
    list_reset(&s_proc_list);
    s_front_list = &s_list_a;
    s_back_list = &s_list_b;
    portEXIT_CRITICAL(&s_list_mux);

    const int count = s_w * s_h;
    for (int i = 0; i < count; i++) s_fb[i] = wire;

    return ESP_OK;
}

esp_err_t bios_display_flush_blocking(void)
{
    if (!s_panel || !s_fb || !s_flush_buf || !s_color_done_sem) return ESP_ERR_INVALID_STATE;
    return flush_rect_from_fb(0, 0, s_w, s_h);
}
