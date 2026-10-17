#include "bios.h"

void game_entry(const bios_api_t *api)
{
 int w = 0, h = 0;  //display sizes
    if (api->gfx_size(&w, &h) != 0 || w <= 0 || h <= 0) {
        api->print("gfx_size failed (display not ready?)");
        return;
    }

    int textwidth = api->gfx_text_width("Hello world"); // measuring the text
    int textheight = api->gfx_text_height();

    int centerx, centery;
    centerx = (w - textwidth) / 2; // getting center cords
    centery = (h - textheight) / 2;

    api->gfx_draw_text(centerx, centery, "Hello world", bios_rgb565(255,255,255)); //draw the text
    api->gfx_present(); //present it on the screen
    api->sleep_ms(2000); //wait a bit before closing
}

// Keep empty so the ELF is "just the game".
void app_main(void) {}