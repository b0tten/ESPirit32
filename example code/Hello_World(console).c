#include "bios.h"

void game_entry(const bios_api_t* api)
{
    api->print("Hello World!");
}

// Keep empty so the ELF is "just the game".
void app_main(void) {}
