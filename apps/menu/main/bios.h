// BIOS API header.


/*

** Logging / Timing:
|
\_ print(text) : prints out your text in a new line
\_ print_int(int) : prints out an integer in a new line
|
\_ sleep_ms(int) : waits for some time, allowing other tasks to run, not super precise
\_ ticks_ms() : returns the number of time passed since the BIOS started (don't make apps that may run for longer than 49 days)
\_ int_to_string(value, buffer, size) : writes a decimal string for an int into your buffer; returns written character count or a negative error
|
**


** Graphics:
|
* Graphics are drawn in memory; you first draw something, then you submit it with 'gfx_present()'
|
\_ bios_rgb565(r, g, b) : converts normal RGB values(0-255) to RGB565 format, which is the input type for the display; 
* example: "gfx_fill_rect(0, 0, 5, 5, bios_rgb565(255,255,255))" makes a white square
|
\_ gfx_size() : returns configured display size
\_ gfx_clear(rgb565) : fills / clears the display with a selected color
\_ gfx_fill_rect(x, y, w, h, rgb565) : draws a rextangle; X and Y are the starting coordinates(top left corner), W and H are the width and height
\_ gfx_fill_circle(cx, cy, radius, rgb565) : draws a filled circle; CX and CY are the center coordinates
\_ gfx_draw_circle(cx, cy, radius, rgb565) : draws a circle outline; CX and CY are the center coordinates
\_ gfx_pixel(x, y, rgb565) : draws a single pixel at X,Y (top-left origin)
\_ gfx_draw_image(x, y, asset_id) : draws a loaded image at X,Y (top-left origin)
\_ gfx_present() : presents your drawn things on the screen
\_ gfx_backlight(int) : sets the brightness of your screen to a specified percentage
|
\_ gfx_draw_text(x, y, text, rgb565) : draws a specified text; X and Y are the starting coordinates(top left corner)
\_ gfx_draw_text_scaled(x, y, text, rgb565, scale) : draws text scaled by an integer factor from 1 to 5
\_ gfx_text_width(text) : returns your text width size
\_ gfx_text_height(text) : returns your text height size
|
\_ gfx_draw_image(x, y, asset_id) : draws a previously loaded image (from asset_id) at X,Y (top-left origin)
|
**


** Game management:
|
\_ select_game(name) : starts a game from "/sd/GAMES/<name>/"; you can pass `MYGAME` or `MYGAME.ELF` (case-insensitive).
* Paths are NOT allowed (sandboxed): pass only a game name.
|
\_ button_pressed(name) : returns the last sampled state of a configured input/button name; `true` means pressed/active
* names come from `CONFIG.TXT`, example: `btn_a, 1` then `button_pressed("btn_a")`
|
**

** Filesystem:
|
\_ read_self(path, buffer, size) : reads from "SD:/GAMES/<this_app_name>/..."
\_ read_data(path, buffer, size) : reads from "SD:/ASSETS/<this_app_name>/..."
\_ list_self(dir, buffer, size) : lists files in "SD:/GAMES/<this_app_name>/<dir>" (newline-separated)
\_ list_data(dir, buffer, size) : lists files in "SD:/ASSETS/<this_app_name>/<dir>" (newline-separated)
|
**

** Assets (images):
|
\_ asset_load_self(path) : loads a .eimg image from "SD:/GAMES/<this_app_name>/<path>" into the BIOS asset pool; returns asset_id (>0), or a negative error code
\_ asset_load_data(path) : loads a .eimg image from "SD:/ASSETS/<this_app_name>/<path>" into the BIOS asset pool; returns asset_id (>0), or a negative error code
\_ asset_unload(asset_id) : unloads a previously loaded asset
\_ asset_defragment() : rebuilds currently loaded assets and repacks the asset pool while keeping the same asset IDs
\_ asset_pool_layout(buffer, size) : writes asset-pool layout entries; positive numbers are assets, negative numbers are free spaces, values are bytes
|
** 

** Inputs:
|
\_ button_pressed(name) : returns the last sampled state of a configured input/button name; `true` means pressed/active
* names come from `CONFIG.TXT`, example: `btn_a, 1` then `button_pressed("btn_a")`
* default navigation button names are: 'btn_up', 'btn_down', 'btn_left', 'btn_right', 'btn_select', 'btn_back'
|
**

** Random numbers:
|
\_ rng_random32() : returns a random value from 0 to 4294967295 (the full uint32 range)
\_ rng_range(min, max) : returns a random value from min to max, both inclusive
|
**

** Other:
|
* USE AT YOUR OWN RISK; BETA FEATURES
|
\_ install_game(name) : installs a game from sd to the internal storage; only one at a time can be installed
\_ start_installed_game() : starts a game installed in the internal storage
|
**

** Versioning:
|
* every app automatically records the BIOS_API_LEVEL of the bios.h it was built with; nothing to do in your code
* the BIOS refuses to load an app whose level is higher than its own ("App needs a newer BIOS")
* BIOS developers: bump BIOS_API_LEVEL by 1 every time functions are appended to bios_api_t
|
**

*/

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

typedef struct bios_api bios_api_t;

struct bios_api {
    //logging / timing
    void (*print)(const char *text); // prints out your text in a new line
    void (*print_int)(int value);   // prints out an integer in a new line
    void (*sleep_ms)(uint32_t ms);  //waits for some time, allowing other tasks to run, not super precise
    uint32_t (*ticks_ms)(void);  //returns the number of time passed since the BIOS started (don't make apps that may run for longer than 49 days)

    //optional installer calls
    //installs `/sd/GAMES/<name>.ELF` into internal storage (OTA_1).
    //you can pass `MYGAME` or `MYGAME.ELF` (case-insensitive). paths are not allowed.
    int (*install_game)(const char *elf_path);
    int (*start_installed_game)(void);

    //graphics: draw in memory, then submit with "gfx_present()"
    int (*gfx_size)(int *out_w, int *out_h);
    int (*gfx_clear)(uint16_t rgb565);
    int (*gfx_fill_rect)(int x, int y, int w, int h, uint16_t rgb565);
    int (*gfx_fill_circle)(int cx, int cy, int radius, uint16_t rgb565);
    int (*gfx_draw_circle)(int cx, int cy, int radius, uint16_t rgb565);
    int (*gfx_pixel)(int x, int y, uint16_t rgb565);
    int (*gfx_draw_image)(int x, int y, int asset_id);
    int (*gfx_present)(void);
    int (*gfx_backlight)(int percent);

    
    
    //start a game from SD. if `game_path` is NULL/empty, starts the first game folder in `/sd/GAMES`.
    //preferred: pass a game name: "MYGAME" or "MYGAME.ELF" (case-insensitive). BIOS will look for:
    //  `/sd/GAMES/MYGAME/MYGAME.ELF` (or the first `.elf` in that folder).
    //if no errors, your app closes and the selected one is started
    //if errors occur, this return the error and your app does not close
    int (*select_game)(const char *game_path);

    // Text rendering
    int (*gfx_draw_text)(int x, int y, const char *text, uint16_t color);
    int (*gfx_text_width)(const char *text);
    int (*gfx_text_height)(void);

    // Scoped reads from SD card (sandboxed to your app's folder in GAMES and ASSETS).
    // `rel_path` is relative to your app folder.
    // Reads into your buffer; no allocations; no `mem_free()` needed.
    // Beginner-friendly: leading '/' is ignored, and '\' is accepted (auto-converted to '/').
    // Example SD layout for game `MYGAME`:
    // - `/sd/GAMES/MYGAME/MYGAME.ELF` (the game itself)
    // - `/sd/GAMES/MYGAME/config.txt` (read_self("config.txt"))
    // - `/sd/ASSETS/MYGAME/sprites.bin` (read_data("sprites.bin"))
    int (*read_self)(const char *rel_path, void *buffer, size_t buffer_size);
    int (*read_data)(const char *rel_path, void *buffer, size_t buffer_size);   

    // Scoped directory listing (newline-separated names).
    // Writes into your buffer; no allocations; no `mem_free()` needed.
    // Pass "" (empty string) to list the root of your scoped folder.
    int (*list_self)(const char *rel_dir, char *buffer, size_t buffer_size);
    int (*list_data)(const char *rel_dir, char *buffer, size_t buffer_size);

    // Assets (images)
    // Returns asset_id (>0) on success, or a negative esp_err_t on failure.
    int (*asset_load_self)(const char *rel_path);
    int (*asset_load_data)(const char *rel_path);
    int (*asset_unload)(int asset_id);

    // Global games listing (newline-separated folder names under `/sd/GAMES`)
    int (*list_games)(char *buffer, size_t buffer_size);

    bool (*button_pressed)(const char *name);
    int (*gfx_draw_text_scaled)(int x, int y, const char *text, uint16_t color, int scale);
    int (*asset_defragment)(void);
    int (*asset_pool_layout)(int32_t *buffer, size_t buffer_size);
    int (*int_to_string)(int value, char *buffer, size_t buffer_size);

    // Random numbers, from the hardware RNG (no Wi-Fi/BT needed).
    uint32_t (*rng_random32)(void);        // 0 to UINT32_MAX
    int (*rng_range)(int min, int max);    // min to max, inclusive (order doesn't matter)
};

// API level of this header. Bump by 1 every time functions are appended to bios_api_t.
#define BIOS_API_LEVEL 1
#define BIOS_APP_INFO_MAGIC 0x41505345u /* "ESPA" */

typedef struct {
    uint32_t magic;     // BIOS_APP_INFO_MAGIC
    uint32_t api_level; // BIOS_API_LEVEL of the header the app was built with
} bios_app_info_t;

#ifndef BIOS_FIRMWARE
// Automatically added to every app that includes this header; the BIOS reads it before loading
// and refuses apps built against a newer header than its own. Kept by KEEP() in ram_game.ld.
// weak: several .c files of one app may include this header without a duplicate-symbol error.
__attribute__((weak, used, section(".bios_app_info")))
const bios_app_info_t bios_app_info = { BIOS_APP_INFO_MAGIC, BIOS_API_LEVEL };
#endif

static inline uint16_t bios_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    //this is rgb565 - its the input type for the display
    //if you need to draw an element, use this function. example: "gfx_fill_rect(0, 0, 5, 5, bios_rgb565(255,255,255))" makes a white square
    //while using this function, type in normal rgb numbers(from 0 to 255)
    return (uint16_t)(((uint16_t)(r & 0xF8u) << 8) |
                      ((uint16_t)(g & 0xFCu) << 3) |
                      ((uint16_t)(b) >> 3));
}


#ifdef __cplusplus
}
#endif
