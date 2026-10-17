//this reserves memory

#include "game_window.h"

#include "heap_memory_layout.h"
#include "soc/soc.h"


SOC_RESERVE_MEMORY_REGION(
    (intptr_t)MAP_IRAM_TO_DRAM((uint32_t)BIOS_GAME_IRAM_START),
    (intptr_t)MAP_IRAM_TO_DRAM((uint32_t)(BIOS_GAME_IRAM_START + BIOS_GAME_IRAM_SIZE)),
    bios_game_iram_alias);

//something important, don't delete
void bios_reserved_memory_link_anchor(void) {}
