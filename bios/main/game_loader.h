//game loader thing

#pragma once

#include <stddef.h>

#include "bios.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif


// Maps the game's fixed-address PSRAM data/bss/heap window (BIOS_GAME_DRAM_START, game_window.h)
// with real PSRAM via the MMU driver. Call once at BIOS init, before any game can load. Without
// this, a game whose .data/.bss isn't empty (i.e. actually uses static/global storage) faults
// with a "Cache error / MMU entry fault" the first time the loader zero-fills its bss -- that
// window was never backed by anything until this call exists.
void bios_game_window_init_mmu(void);

esp_err_t bios_game_autoload_from_sd(const bios_api_t *api);


esp_err_t bios_game_load_elf_from_sd_path(const char *elf_path, const bios_api_t *api);


esp_err_t bios_menu_autoload_from_sd(const bios_api_t *api);


esp_err_t bios_game_install_elf_to_ota1_from_sd(const char *elf_path);


esp_err_t bios_game_load_installed_elf_from_ota1(const bios_api_t *api);

#ifdef __cplusplus
}
#endif
