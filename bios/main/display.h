//display helper thing

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    //string for panel type
    char type[16];

    // SPI pins
    int cs;
    int dc;
    int reset;
    int mosi;
    int miso;
    int sck;

    //backlight pin (NOT OPTIONAL)
    int led;

    //panel logical size
    int width;
    int height;

    //options
    int x_gap;
    int y_gap;
    bool invert;
    bool mirror_x;
    bool mirror_y;
    bool swap_xy;
    bool bgr;

    
    int fps; // <=0 disables pacing
    int pclk_hz;
} bios_display_pins_t;

esp_err_t bios_display_init(const bios_display_pins_t *pins);

esp_err_t bios_display_get_size(int *out_w, int *out_h);

esp_err_t bios_display_clear(uint16_t rgb565);
esp_err_t bios_display_fill_rect(int x, int y, int w, int h, uint16_t rgb565);
esp_err_t bios_display_fill_circle(int cx, int cy, int radius, uint16_t rgb565);
esp_err_t bios_display_draw_circle(int cx, int cy, int radius, uint16_t rgb565);
esp_err_t bios_display_draw_image(int x, int y, int asset_id);
esp_err_t bios_display_draw_text(int x, int y, const char *text, uint16_t rgb565);
esp_err_t bios_display_draw_text_scaled(int x, int y, const char *text, uint16_t rgb565, int scale);
int bios_display_text_width(const char *text);
int bios_display_text_height(void);


esp_err_t bios_display_present(void);
esp_err_t bios_display_wait_idle(uint32_t timeout_ms);
esp_err_t bios_display_reset_state(uint16_t rgb565);
esp_err_t bios_display_flush_blocking(void);

void bios_display_set_backlight_percent(int percent);

#ifdef __cplusplus
}
#endif
