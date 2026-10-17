// Fixed memory windows where RAM-only game ELFs are allowed to load.
//
// Games must be linked to these addresses (see `ram_game.ld` in demo projects).
// The BIOS game loader rejects any ELF that tries to write outside these ranges.
//
// Layout policy:
// - Code (.text/.rodata) in a fixed 32KB IRAM window
// - Data (.data/.bss/heap) in a fixed 256KB PSRAM window (the game's own runtime memory)
// - The asset pool (images loaded via asset_load_self/asset_load_data) is a separate PSRAM
//   block mapped on demand at boot via esp_mmu_map() (see bios_assets_init_mmu_pool() in
//   assets.c). Games never see its address (only asset_id handles), so it doesn't need a fixed
//   location the way the game's own .data/.bss/heap does — and on this hardware, guessed fixed
//   addresses outside the game's own window faulted with cache access errors (nothing besides
//   the game window itself appears to be pre-mapped), so the pool has to be mapped for real via
//   the MMU driver rather than just picked.
//
// This project is locked to ESP32-S3 (N8R16 baseline).

#pragma once

#include <stdint.h>
#include "sdkconfig.h"

// IRAM: executable code
#if CONFIG_IDF_TARGET_ESP32S3
#define BIOS_GAME_IRAM_START ((uintptr_t)0x403C3000u)
#else
#error "This BIOS game loader supports only ESP32-S3 target"
#endif
#define BIOS_GAME_IRAM_SIZE  ((size_t)0x00008000u) // 32 KB

// Game RAM window in PSRAM: .data/.bss/heap for the game
// Fixed vaddr in the cache (DROM) window. The BIOS maps this region to PSRAM via MMU at runtime.
// (On ESP32-S3, the 0x3C000000-0x3E000000 window can map either FLASH or PSRAM depending on MMU entries.)
// Keep this inside the DROM MMU region. The actual usable range depends on the current MMU layout
// (logged at runtime by the game loader), but it is usually close to 16MB starting at 0x3C000000.
// We use a high region to avoid colliding with flash-mapped DROM used by the BIOS itself.
//
// Kept small (256KB) on purpose: this is a fixed/static address baked into every game's linker
// script.
// Empirically determined: this is what bios_game_window_init_mmu()'s esp_mmu_map() call actually
// returns on this hardware/boot sequence (esp_mmu_map() picks the vaddr itself -- there's no way
// to request a specific one -- so this constant has to track whatever it reports, not the other
// way around). If bios_assets_init_mmu_pool()'s asset-pool mapping ever changes size or moves
// earlier/later in boot, this can shift; check the "Game DRAM window mapped: base=..." boot log
// line against this value if game loading with real .data/.bss starts failing again.
#define BIOS_GAME_DRAM_START ((uintptr_t)0x3CA60000u)
#define BIOS_GAME_DRAM_SIZE  0x00040000u // 256 KB

// Keep the window aligned for sanity (and because some cache ops are MMU-page granular).
#if defined(__cplusplus)
static_assert((BIOS_GAME_DRAM_START % CONFIG_MMU_PAGE_SIZE) == 0, "BIOS_GAME_DRAM_START must be aligned to CONFIG_MMU_PAGE_SIZE");
static_assert((BIOS_GAME_DRAM_SIZE % CONFIG_MMU_PAGE_SIZE) == 0, "BIOS_GAME_DRAM_SIZE must be aligned to CONFIG_MMU_PAGE_SIZE");
#else
_Static_assert((BIOS_GAME_DRAM_START % CONFIG_MMU_PAGE_SIZE) == 0, "BIOS_GAME_DRAM_START must be aligned to CONFIG_MMU_PAGE_SIZE");
_Static_assert((BIOS_GAME_DRAM_SIZE % CONFIG_MMU_PAGE_SIZE) == 0, "BIOS_GAME_DRAM_SIZE must be aligned to CONFIG_MMU_PAGE_SIZE");
#endif
