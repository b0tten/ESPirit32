//Template.

#include "bios.h"


void game_entry(const bios_api_t *api)
{
 int w = 0, h = 0;  //display sizes
    if (api->gfx_size(&w, &h) != 0 || w <= 0 || h <= 0) {
        api->print("gfx_size failed (display not ready?)");
        return;
    }

}

// Keep empty so the ELF is "just the game".
void app_main(void) {}
