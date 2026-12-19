#include "game_loader.h"

#include <ctype.h>
#include <elf.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mmu_map.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "soc/soc.h"

#include "display.h"
#include "game_window.h"
#include "sd_card.h"

#if CONFIG_ESP_SYSTEM_MEMPROT_FEATURE
#include "esp_private/esp_memprot_internal.h"
#include "soc_memprot_types.h"
#endif

static const char *TAG = "GAME_LOADER";

#define BIOS_OTA_GAME_MAGIC 0x47454C46u /* GELF */

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t size;
    uint32_t reserved;
} bios_ota_game_header_t;

static bool has_ext_ci(const char *name, const char *ext)
{
    if (!name || !ext) return false;
    size_t name_len = strlen(name);
    size_t ext_len = strlen(ext);
    if (name_len < ext_len) return false;
    return strcasecmp(name + (name_len - ext_len), ext) == 0;
}

static bool range_ok(uintptr_t addr, size_t len, uintptr_t start, size_t size)
{
    if (len == 0) return false;
    uintptr_t end = addr + (uintptr_t)len;
    if (end < addr) return false;
    return addr >= start && end <= (start + (uintptr_t)size);
}

// Set by bios_game_window_init_mmu() once esp_mmu_map() has confirmed BIOS_GAME_DRAM_START is
// genuinely backed by PSRAM. Every game shipped so far happened to have an empty .data/.bss (all
// state lived on the stack), so nothing ever actually wrote into that window before -- if a game
// with real static/global storage loads on a boot where the mapping failed (or landed at a
// different address than every linker script assumes), rejecting the segment here gives a clean,
// diagnosable error instead of the "Cache error / MMU entry fault" hard panic that first surfaced
// this gap.
static bool s_game_dram_mapped;

static bool dst_in_game_windows(uintptr_t dst, size_t len, bool *out_is_iram)
{
    if (range_ok(dst, len, BIOS_GAME_IRAM_START, BIOS_GAME_IRAM_SIZE)) {
        if (out_is_iram) *out_is_iram = true;
        return true;
    }
    if (s_game_dram_mapped && range_ok(dst, len, BIOS_GAME_DRAM_START, BIOS_GAME_DRAM_SIZE)) {
        if (out_is_iram) *out_is_iram = false;
        return true;
    }
    return false;
}

// esp_mmu_map() cannot be asked for a specific virtual address -- it hands back whatever vaddr it
// allocates from its own pool, chosen at map time. BIOS_GAME_DRAM_START is a compile-time
// constant baked into every game's ram_game.ld, so this only actually unblocks anything if the
// driver deterministically returns that same address when called from this fixed point in boot.
// Logged loudly either way (mismatch included) so it's diagnosable from the boot log rather than
// showing up as another confusing runtime fault.
void bios_game_window_init_mmu(void)
{
    // paddr_start is a physical PSRAM offset, not "let the driver pick a free block" -- passing 0
    // here collided with bios_assets_init_mmu_pool()'s own esp_mmu_map(0, 2MB, ...) call, which
    // already claims physical PSRAM [0, 2MB) and runs immediately before this (see bios_init() in
    // bios.c). Starting this request right after that block avoids the overlap (esp_mmu_map()
    // returns ESP_ERR_INVALID_STATE, not a distinct "overlap" code, when a request is entirely
    // enclosed by an already-mapped block -- that's what "failed: 0x103" meant here).
    void *out_ptr = NULL;
    esp_err_t ret = esp_mmu_map(2u * 1024u * 1024u, BIOS_GAME_DRAM_SIZE, MMU_TARGET_PSRAM0, MMU_MEM_CAP_8BIT, 0, &out_ptr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Game DRAM window: esp_mmu_map failed: 0x%x (games needing real .data/.bss/heap will be rejected)", ret);
        return;
    }

    if ((uintptr_t)out_ptr != BIOS_GAME_DRAM_START) {
        ESP_LOGE(TAG, "Game DRAM window: mapped at %p, but every game's linker script assumes 0x%08" PRIxPTR
                 " -- update BIOS_GAME_DRAM_START (game_window.h) and every ram_game.ld to match",
                 out_ptr, BIOS_GAME_DRAM_START);
        return;
    }

    s_game_dram_mapped = true;
    ESP_LOGI(TAG, "Game DRAM window mapped: base=%p size=%u", out_ptr, (unsigned)BIOS_GAME_DRAM_SIZE);
}

static void IRAM_ATTR iram_memset_u8(void *dst, uint8_t v, size_t len)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (size_t i = 0; i < len; i++) d[i] = v;
}

static void maybe_relax_memprot_for_iram(void)
{
#if CONFIG_ESP_SYSTEM_MEMPROT_FEATURE
    bool locked = false;
    if (esp_mprot_get_pms_lock(MEMPROT_TYPE_IRAM0_SRAM, &locked, -1) == ESP_OK && locked) {
        ESP_LOGW(TAG, "Memprot is locked; cannot relax IRAM0 permissions");
        return;
    }

    const uint32_t rwx = MEMPROT_OP_READ | MEMPROT_OP_WRITE | MEMPROT_OP_EXEC;
    esp_err_t err = ESP_OK;
    err |= esp_mprot_set_pms_area(MEMPROT_PMS_AREA_IRAM0_0, rwx, -1);
    err |= esp_mprot_set_pms_area(MEMPROT_PMS_AREA_IRAM0_1, rwx, -1);
    err |= esp_mprot_set_pms_area(MEMPROT_PMS_AREA_IRAM0_2, rwx, -1);
    err |= esp_mprot_set_pms_area(MEMPROT_PMS_AREA_IRAM0_3, rwx, -1);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Memprot relaxed: IRAM0 set to RWX");
    } else {
        ESP_LOGW(TAG, "Memprot relax failed: 0x%x", err);
    }
#endif
}

static bool game_psram_ready(void)
{
#if CONFIG_SPIRAM
    if (!esp_psram_is_initialized()) return false;
    
    return esp_psram_get_size() >= (8u * 1024u * 1024u);
#else
    return false;
#endif
}

typedef esp_err_t (*read_at_fn_t)(void *ctx, uint32_t offset, void *dst, size_t len);

typedef struct {
    void *ctx;
    read_at_fn_t read_at;
    uint32_t size;
} reader_t;

static esp_err_t file_read_at(void *ctx, uint32_t offset, void *dst, size_t len)
{
    bios_sd_file_t *f = (bios_sd_file_t *)ctx;
    esp_err_t ret = bios_sd_file_seek(f, (size_t)offset);
    if (ret != ESP_OK) return ret;
    size_t got = 0;
    ret = bios_sd_file_read(f, dst, len, &got);
    if (ret != ESP_OK) return ret;
    return (got == len) ? ESP_OK : ESP_FAIL;
}

typedef struct {
    const esp_partition_t *part;
    uint32_t base;
} part_reader_ctx_t;

static esp_err_t part_read_at_with_base(void *ctx, uint32_t offset, void *dst, size_t len)
{
    const part_reader_ctx_t *pc = (const part_reader_ctx_t *)ctx;
    return esp_partition_read(pc->part, (size_t)(pc->base + offset), dst, len);
}

static esp_err_t load_elf_segments(const reader_t *r, const Elf32_Ehdr *ehdr)
{
    if (ehdr->e_phentsize != sizeof(Elf32_Phdr)) {
        ESP_LOGE(TAG, "Unexpected phdr size: %u", (unsigned)ehdr->e_phentsize);
        return ESP_ERR_INVALID_SIZE;
    }

    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        Elf32_Phdr phdr;
        const uint32_t ph_off = (uint32_t)ehdr->e_phoff + (uint32_t)i * (uint32_t)ehdr->e_phentsize;
        esp_err_t ret = r->read_at(r->ctx, ph_off, &phdr, sizeof(phdr));
        if (ret != ESP_OK) return ret;

        if (phdr.p_type != PT_LOAD) continue;
        if (phdr.p_memsz == 0) continue;
        if (phdr.p_filesz > phdr.p_memsz) return ESP_ERR_INVALID_SIZE;

        uintptr_t dst = (phdr.p_paddr != 0) ? (uintptr_t)phdr.p_paddr : (uintptr_t)phdr.p_vaddr;

        bool is_iram = false;
        if (!dst_in_game_windows(dst, (size_t)phdr.p_memsz, &is_iram)) {
            ESP_LOGE(TAG, "Reject segment dst=0x%08" PRIxPTR " memsz=%" PRIu32, dst, (uint32_t)phdr.p_memsz);
            ESP_LOGE(TAG, "Re-link the game for BIOS windows (IRAM code + PSRAM data)");
            return ESP_ERR_INVALID_ARG;
        }

        uint8_t *dst_write = (uint8_t *)dst;
        if (is_iram) {
            
            dst_write = (uint8_t *)MAP_IRAM_TO_DRAM((uint32_t)dst);
        }

        
        uint32_t remaining = phdr.p_filesz;
        uint32_t off = phdr.p_offset;
        while (remaining > 0) {
            const uint32_t chunk = (remaining > 1024u) ? 1024u : remaining;
            ret = r->read_at(r->ctx, off, dst_write, (size_t)chunk);
            if (ret != ESP_OK) return ret;
            off += chunk;
            dst_write += chunk;
            remaining -= chunk;
        }

        
        if (phdr.p_memsz > phdr.p_filesz) {
            const uint32_t zero_len = phdr.p_memsz - phdr.p_filesz;
            iram_memset_u8(dst_write, 0, (size_t)zero_len);
        }
    }

    return ESP_OK;
}

static esp_err_t elf_find_symbol_addr(const reader_t *r, const Elf32_Ehdr *ehdr, const char *sym_name, uintptr_t *out_addr)
{
    if (!r || !ehdr || !sym_name || !out_addr) return ESP_ERR_INVALID_ARG;
    *out_addr = 0;

    if (ehdr->e_shoff == 0 || ehdr->e_shnum == 0) return ESP_ERR_NOT_FOUND;
    if (ehdr->e_shentsize != sizeof(Elf32_Shdr)) return ESP_ERR_INVALID_SIZE;

    for (uint16_t i = 0; i < ehdr->e_shnum; i++) {
        Elf32_Shdr shdr;
        const uint32_t sh_off = (uint32_t)ehdr->e_shoff + (uint32_t)i * (uint32_t)ehdr->e_shentsize;
        esp_err_t ret = r->read_at(r->ctx, sh_off, &shdr, sizeof(shdr));
        if (ret != ESP_OK) return ret;

        if (shdr.sh_type != SHT_SYMTAB && shdr.sh_type != SHT_DYNSYM) continue;
        if (shdr.sh_entsize != sizeof(Elf32_Sym) || shdr.sh_size == 0) continue;
        if (shdr.sh_link >= ehdr->e_shnum) continue;

        
        Elf32_Shdr str_shdr;
        const uint32_t str_sh_off = (uint32_t)ehdr->e_shoff + (uint32_t)shdr.sh_link * (uint32_t)ehdr->e_shentsize;
        ret = r->read_at(r->ctx, str_sh_off, &str_shdr, sizeof(str_shdr));
        if (ret != ESP_OK) return ret;
        if (str_shdr.sh_size == 0) return ESP_ERR_NOT_FOUND;

        char *strtab = (char *)malloc(str_shdr.sh_size);
        if (!strtab) return ESP_ERR_NO_MEM;
        ret = r->read_at(r->ctx, (uint32_t)str_shdr.sh_offset, strtab, str_shdr.sh_size);
        if (ret != ESP_OK) {
            free(strtab);
            return ret;
        }

        const uint32_t sym_count = shdr.sh_size / shdr.sh_entsize;
        for (uint32_t si = 0; si < sym_count; si++) {
            Elf32_Sym sym;
            const uint32_t sym_off = (uint32_t)shdr.sh_offset + si * (uint32_t)shdr.sh_entsize;
            ret = r->read_at(r->ctx, sym_off, &sym, sizeof(sym));
            if (ret != ESP_OK) break;

            if (sym.st_name == 0 || sym.st_name >= str_shdr.sh_size) continue;
            const char *name = strtab + sym.st_name;
            if (strcmp(name, sym_name) != 0) continue;
            if (sym.st_value == 0) continue;

            *out_addr = (uintptr_t)sym.st_value;
            free(strtab);
            return ESP_OK;
        }

        free(strtab);
    }

    return ESP_ERR_NOT_FOUND;
}

// Finds where [vaddr, vaddr+len) lives in the file, via the PT_LOAD program headers.
static esp_err_t elf_vaddr_to_file_offset(const reader_t *r, const Elf32_Ehdr *ehdr, uintptr_t vaddr, size_t len, uint32_t *out_off)
{
    if (ehdr->e_phentsize != sizeof(Elf32_Phdr)) return ESP_ERR_INVALID_SIZE;

    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        Elf32_Phdr phdr;
        const uint32_t ph_off = (uint32_t)ehdr->e_phoff + (uint32_t)i * (uint32_t)ehdr->e_phentsize;
        esp_err_t ret = r->read_at(r->ctx, ph_off, &phdr, sizeof(phdr));
        if (ret != ESP_OK) return ret;

        if (phdr.p_type != PT_LOAD || phdr.p_filesz == 0) continue;
        if (!range_ok(vaddr, len, (uintptr_t)phdr.p_vaddr, (size_t)phdr.p_filesz)) continue;

        *out_off = (uint32_t)phdr.p_offset + (uint32_t)(vaddr - (uintptr_t)phdr.p_vaddr);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

// Refuses apps built against a newer bios.h than this BIOS (see BIOS_API_LEVEL in bios.h).
// Runs before anything is written into the game windows. Apps without a record predate
// versioning and count as level 1.
static esp_err_t check_app_api_level(const reader_t *r, const Elf32_Ehdr *ehdr)
{
    uint32_t app_level = 1;

    uintptr_t addr = 0;
    uint32_t off = 0;
    bios_app_info_t info;
    if (elf_find_symbol_addr(r, ehdr, "bios_app_info", &addr) == ESP_OK &&
        elf_vaddr_to_file_offset(r, ehdr, addr, sizeof(info), &off) == ESP_OK &&
        r->read_at(r->ctx, off, &info, sizeof(info)) == ESP_OK &&
        info.magic == BIOS_APP_INFO_MAGIC) {
        app_level = info.api_level;
    } else {
        ESP_LOGI(TAG, "No app version record; assuming API level 1");
    }

    if (app_level > BIOS_API_LEVEL) {
        ESP_LOGE(TAG, "App needs API level %" PRIu32 ", this BIOS has %u", app_level, (unsigned)BIOS_API_LEVEL);
        return ESP_ERR_INVALID_VERSION;
    }
    return ESP_OK;
}

static esp_err_t load_elf_prepare(const reader_t *r, const char *elf_path, uintptr_t *out_entry)
{
    if (!out_entry) return ESP_ERR_INVALID_ARG;
    *out_entry = 0;

    Elf32_Ehdr ehdr;
    esp_err_t ret = r->read_at(r->ctx, 0, &ehdr, sizeof(ehdr));
    if (ret != ESP_OK) return ret;

    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0) return ESP_ERR_INVALID_RESPONSE;
    if (ehdr.e_ident[EI_CLASS] != ELFCLASS32) return ESP_ERR_NOT_SUPPORTED;
    if (ehdr.e_ident[EI_DATA] != ELFDATA2LSB) return ESP_ERR_NOT_SUPPORTED;
    if (ehdr.e_machine != EM_XTENSA) return ESP_ERR_NOT_SUPPORTED;
    if (ehdr.e_phoff == 0 || ehdr.e_phnum == 0) return ESP_ERR_INVALID_SIZE;

    ret = check_app_api_level(r, &ehdr);
    if (ret != ESP_OK) return ret;

    if (!game_psram_ready()) {
        ESP_LOGE(TAG, "This board is not supported :(");
        ESP_LOGE(TAG, "PSRAM unavailable. This build requires ESP32-S3 N8R8 baseline (8MB PSRAM or more).");
        ESP_LOGE(TAG, "Enable SPIRAM in sdkconfig and use an S3 board with more than 8MB PSRAM.");

        return ESP_ERR_INVALID_STATE;
    }

    
    (void)bios_display_set_backlight_percent(0);
    (void)bios_display_clear(0x0000);
    (void)bios_display_present();
    // bios_display_present() only hands the frame to the async display task; it returns before
    // the SPI flush (and its bus reap) actually runs. load_elf_segments() below reads from SD
    // over the same shared SPI bus, so without waiting here, the SD read can start while the
    // display task's transaction is still in flight, tripping the
    // spi_ll_get_running_cmd(hw)==0 assert in spi_hal_setup_trans.
    (void)bios_display_wait_idle(2000);

    // Task WDT calls are avoided here: esp_task_wdt_delete() fails to link when
    // CONFIG_ESP_TASK_WDT_EN is off (the esp_task_wdt component isn't compiled in), and
    // this board's sdkconfig has it off. Revisit only if TWDT panics during long loads show up.

    maybe_relax_memprot_for_iram();

    ret = load_elf_segments(r, &ehdr);
    if (ret != ESP_OK) return ret;

    //something very important, but not that important to write here. just don't touch this
    __asm__ volatile("isync");

    uintptr_t entry = 0;
    if (elf_find_symbol_addr(r, &ehdr, "game_entry", &entry) == ESP_OK) {
        ESP_LOGI(TAG, "Found symbol game_entry=0x%08" PRIxPTR, entry);
    } else {
        entry = (uintptr_t)ehdr.e_entry;
        ESP_LOGW(TAG, "Using ELF e_entry=0x%08" PRIxPTR, entry);
    }

    if (!dst_in_game_windows(entry, 4, NULL)) {
        ESP_LOGE(TAG, "Reject entry=0x%08" PRIxPTR " (outside game window)", entry);
        return ESP_ERR_INVALID_ARG;
    }

    (void)elf_path;
    *out_entry = entry;
    return ESP_OK;
}

static void run_prepared_entry(uintptr_t entry, const char *elf_path, const bios_api_t *api)
{
    if (!api || entry == 0) return;

    ESP_LOGI(TAG, "Jumping to entry=0x%08" PRIxPTR " (%s)", entry, elf_path ? elf_path : "?");

    //restoring backlight after loading
    (void)bios_display_set_backlight_percent(100);

    // Let BIOS APIs know "who" is currently running (used for scoped file reads).
    extern void bios_set_current_app_path(const char *elf_path);
    bios_set_current_app_path(elf_path);

    // Run apps in a separate FreeRTOS task to avoid overflowing the BIOS main task stack.
    extern void bios_run_app(uintptr_t entry, const char *elf_path, const bios_api_t *api);
    bios_run_app(entry, elf_path, api);
}

static esp_err_t prepare_elf_from_sd_path_mounted(const char *elf_path, uintptr_t *out_entry)
{
    if (!elf_path || !elf_path[0] || !out_entry) return ESP_ERR_INVALID_ARG;

    bios_sd_file_t f;
    esp_err_t ret = bios_sd_open_readonly(elf_path, &f);
    if (ret != ESP_OK) return ret;

    reader_t r = {
        .ctx = &f,
        .read_at = file_read_at,
        .size = 0,
    };

    ret = load_elf_prepare(&r, elf_path, out_entry);
    bios_sd_file_close(&f);
    if (ret != ESP_OK) {
        //if loading fails, restore backlight to show errors
        (void)bios_display_set_backlight_percent(100);
    }
    return ret;
}

typedef struct {
    uintptr_t entry;
    char path[256];
} prepared_app_t;

// Loads the first `.elf` found directly inside `dir_path` (no recursion).
static esp_err_t prepare_first_elf_direct_in_dir(const char *dir_path, prepared_app_t *out_app)
{
    bios_sd_dir_t dir;
    if (bios_sd_dir_open(dir_path, &dir) != ESP_OK) return ESP_ERR_NOT_FOUND;

    esp_err_t last_err = ESP_ERR_NOT_FOUND;
    bios_sd_dirent_t entry;
    bool end = false;
    while (bios_sd_dir_read(&dir, &entry, &end) == ESP_OK && !end) {
        if (entry.fname[0] == 0 || entry.fname[0] == '.') continue;
        if (entry.fattrib & AM_DIR) continue;
        if (!has_ext_ci(entry.fname, ".elf")) continue;

        char path[256];
        int n = snprintf(path, sizeof(path), "%s/%s", dir_path, entry.fname);
        if (n <= 0 || n >= (int)sizeof(path)) {
            last_err = ESP_ERR_INVALID_SIZE;
            continue;
        }

        ESP_LOGI(TAG, "Loading ELF from %s", path);

        uintptr_t entry_addr = 0;
        esp_err_t ret = prepare_elf_from_sd_path_mounted(path, &entry_addr);
        if (ret == ESP_OK) {
            out_app->entry = entry_addr;
            snprintf(out_app->path, sizeof(out_app->path), "%s", path);
            last_err = ESP_OK;
            break;
        }

        ESP_LOGW(TAG, "Failed to load %s (err=0x%x)", path, ret);
        last_err = ret;
    }

    bios_sd_dir_close(&dir);
    return last_err;
}

// Loads the first `.elf` found one level down inside `dir_path`'s subfolders
// (matches the `/sd/GAMES/<name>/<name>.ELF` convention used by select_game()).
static esp_err_t prepare_first_elf_in_subfolders(const char *dir_path, prepared_app_t *out_app)
{
    bios_sd_dir_t dir;
    if (bios_sd_dir_open(dir_path, &dir) != ESP_OK) return ESP_ERR_NOT_FOUND;

    esp_err_t last_err = ESP_ERR_NOT_FOUND;
    bios_sd_dirent_t entry;
    bool end = false;
    while (bios_sd_dir_read(&dir, &entry, &end) == ESP_OK && !end) {
        if (entry.fname[0] == 0 || entry.fname[0] == '.') continue;
        if (!(entry.fattrib & AM_DIR)) continue;

        char sub_path[256];
        int n = snprintf(sub_path, sizeof(sub_path), "%s/%s", dir_path, entry.fname);
        if (n <= 0 || n >= (int)sizeof(sub_path)) continue;

        esp_err_t ret = prepare_first_elf_direct_in_dir(sub_path, out_app);
        if (ret == ESP_OK) {
            last_err = ESP_OK;
            break;
        }
        if (ret != ESP_ERR_NOT_FOUND) last_err = ret;
    }

    bios_sd_dir_close(&dir);
    return last_err;
}

static esp_err_t prepare_first_elf_from_dir_mounted(const char *dir_path, const bios_api_t *api, prepared_app_t *out_app)
{
    (void)api;
    if (!dir_path || !api || !out_app) return ESP_ERR_INVALID_ARG;
    out_app->entry = 0;
    out_app->path[0] = 0;

    esp_err_t ret = prepare_first_elf_direct_in_dir(dir_path, out_app);
    if (ret == ESP_ERR_NOT_FOUND) {
        ret = prepare_first_elf_in_subfolders(dir_path, out_app);
    }
    return ret;
}

esp_err_t bios_game_autoload_from_sd(const bios_api_t *api)
{
    if (!api) return ESP_ERR_INVALID_ARG;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    prepared_app_t app = { 0 };

    ret = prepare_first_elf_from_dir_mounted("/sd/GAMES", api, &app);
    if (ret == ESP_ERR_NOT_FOUND) {
        ret = prepare_first_elf_from_dir_mounted("/sd/Games", api, &app);
    }
    if (ret == ESP_ERR_NOT_FOUND) {
        ret = prepare_first_elf_from_dir_mounted("/sd/games", api, &app);
    }
    if (ret == ESP_ERR_NOT_FOUND) {
        ret = prepare_first_elf_from_dir_mounted("/sd", api, &app);
    }

    bios_sdcard_release();

    if (ret == ESP_OK) {
        run_prepared_entry(app.entry, app.path, api);
    }
    return ret;
}

esp_err_t bios_game_load_elf_from_sd_path(const char *elf_path, const bios_api_t *api)
{
    if (!api) return ESP_ERR_INVALID_ARG;
    if (!elf_path || !elf_path[0]) return ESP_ERR_INVALID_ARG;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    uintptr_t entry = 0;
    ESP_LOGI(TAG, "Loading ELF from %s", elf_path);
    ret = prepare_elf_from_sd_path_mounted(elf_path, &entry);

    bios_sdcard_release();

    if (ret == ESP_OK) {
        run_prepared_entry(entry, elf_path, api);
    }
    return ret;
}

esp_err_t bios_menu_autoload_from_sd(const bios_api_t *api)
{
    if (!api) return ESP_ERR_INVALID_ARG;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    //makes menu.elf more findable
    static const char *k_menu_paths[] = {
        "/sd/Menu/MENU.ELF",
        "/sd/Menu/menu.elf",
        "/sd/MENU/MENU.ELF",
        "/sd/MENU/menu.elf",
    };

    prepared_app_t app = { 0 };

    ret = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < (sizeof(k_menu_paths) / sizeof(k_menu_paths[0])); i++) {
        uintptr_t entry = 0;
        ESP_LOGI(TAG, "Loading ELF from %s", k_menu_paths[i]);
        esp_err_t one = prepare_elf_from_sd_path_mounted(k_menu_paths[i], &entry);
        if (one == ESP_OK) {
            app.entry = entry;
            snprintf(app.path, sizeof(app.path), "%s", k_menu_paths[i]);
            ret = ESP_OK;
            break;
        }
        if (one != ESP_ERR_NOT_FOUND) {
            ret = one;
            break;
        }
    }

    if (ret == ESP_ERR_NOT_FOUND) {
        
        ret = prepare_first_elf_from_dir_mounted("/sd/Menu", api, &app);
        if (ret == ESP_ERR_NOT_FOUND) {
            ret = prepare_first_elf_from_dir_mounted("/sd/MENU", api, &app);
        }
    }

    bios_sdcard_release();
    if (ret == ESP_OK) {
        run_prepared_entry(app.entry, app.path[0] ? app.path : NULL, api);
    }
    return ret;
}

static const esp_partition_t *find_ota1_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
}

esp_err_t bios_game_install_elf_to_ota1_from_sd(const char *elf_path)
{
    if (!elf_path || !elf_path[0]) return ESP_ERR_INVALID_ARG;

    const esp_partition_t *part = find_ota1_partition();
    if (!part) return ESP_ERR_NOT_FOUND;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    bios_sd_file_t f;
    if (bios_sd_open_readonly(elf_path, &f) != ESP_OK) {
        bios_sdcard_release();
        return ESP_ERR_NOT_FOUND;
    }

    size_t sz = 0;
    if (bios_sd_file_size(&f, &sz) != ESP_OK || sz == 0) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_ERR_INVALID_SIZE;
    }

    const uint32_t payload_size = (uint32_t)sz;
    const uint32_t total_size = (uint32_t)sizeof(bios_ota_game_header_t) + payload_size;
    if (total_size > part->size) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_ERR_NO_MEM;
    }

    const uint32_t erase_size = (total_size + 0xFFFu) & ~0xFFFu;
    ret = esp_partition_erase_range(part, 0, erase_size);
    if (ret != ESP_OK) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ret;
    }

    bios_ota_game_header_t hdr = {
        .magic = BIOS_OTA_GAME_MAGIC,
        .size = payload_size,
        .reserved = 0,
    };

    ret = esp_partition_write(part, 0, &hdr, sizeof(hdr));
    if (ret != ESP_OK) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ret;
    }

    uint8_t buf[1024];
    uint32_t off = (uint32_t)sizeof(hdr);
    uint32_t remaining = payload_size;
    while (remaining > 0) {
        const uint32_t chunk = (remaining > sizeof(buf)) ? (uint32_t)sizeof(buf) : remaining;
        size_t n = 0;
        if (bios_sd_file_read(&f, buf, chunk, &n) != ESP_OK || n != chunk) {
            bios_sd_file_close(&f);
            bios_sdcard_release();
            return ESP_FAIL;
        }
        ret = esp_partition_write(part, off, buf, chunk);
        if (ret != ESP_OK) {
            bios_sd_file_close(&f);
            bios_sdcard_release();
            return ret;
        }
        off += chunk;
        remaining -= chunk;
    }

    bios_sd_file_close(&f);
    bios_sdcard_release();

    ESP_LOGI(TAG, "Installed %s into OTA_1 (%" PRIu32 " bytes)", elf_path, payload_size);
    return ESP_OK;
}

esp_err_t bios_game_load_installed_elf_from_ota1(const bios_api_t *api)
{
    if (!api) return ESP_ERR_INVALID_ARG;

    const esp_partition_t *part = find_ota1_partition();
    if (!part) return ESP_ERR_NOT_FOUND;

    bios_ota_game_header_t hdr;
    esp_err_t ret = esp_partition_read(part, 0, &hdr, sizeof(hdr));
    if (ret != ESP_OK) return ret;
    if (hdr.magic != BIOS_OTA_GAME_MAGIC) return ESP_ERR_NOT_FOUND;
    if (hdr.size == 0 || hdr.size > (part->size - sizeof(hdr))) return ESP_ERR_INVALID_SIZE;

    part_reader_ctx_t ctx = {
        .part = part,
        .base = (uint32_t)sizeof(hdr),
    };

    reader_t r = {
        .ctx = &ctx,
        .read_at = part_read_at_with_base,
        .size = hdr.size,
    };

    uintptr_t entry = 0;
    ret = load_elf_prepare(&r, "OTA_1", &entry);
    if (ret == ESP_OK) {
        run_prepared_entry(entry, "OTA_1", api);
    }
    return ret;
}
