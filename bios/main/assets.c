#include "assets.h"

#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_mmu_map.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "sd_card.h"

static const char *TAG = "ASSETS";

typedef enum {
    ASSET_NONE = 0,
    ASSET_EIMG = 1,
} asset_type_t;

#define STAGE_CHUNK_BYTES 4096u

typedef struct {
    uint8_t **chunks;
    size_t chunk_count;
    size_t size;
} staged_buf_t;

typedef struct {
    bool used;
    asset_type_t type;
    uint32_t size;
    uint16_t w;
    uint16_t h;
    uint16_t min_x;
    uint16_t min_y;
    uint32_t cmd_count;
    uint8_t *data;
    bool heap_allocated;
    bool chunked;
} asset_snapshot_t;

typedef struct {
    bool used;
    asset_type_t type;
    void *ptr;          // for EIMG (non-chunked): raw, untransformed bios_eimg_cmd_t[cmd_count].
                         // Points into the configured pool, or into a heap allocation.
    bool heap_allocated;
    bool chunked;
    uint32_t size;      // bytes in pool
    uint16_t w;
    uint16_t h;
    uint16_t min_x;      // bbox origin, for the read-time coordinate transform (see below)
    uint16_t min_y;
    uint32_t cmd_count;
    int32_t refcnt;
    bool delete_pending;
    staged_buf_t staged;
} asset_slot_t;

typedef struct {
    bool chunked;
    bool heap_allocated;
    void *ptr;
    staged_buf_t staged;
} deferred_asset_free_t;

#define ASSET_MAX 64
static asset_slot_t s_assets[ASSET_MAX + 1]; // 1-based IDs

typedef struct {
    uint32_t off;
    uint32_t size;
} free_block_t;

#define FREE_MAX 128
static free_block_t s_free[FREE_MAX];
static size_t s_free_count;

typedef struct {
    uint32_t off;
    uint32_t size;
    int8_t sign;
} pool_layout_segment_t;

static uintptr_t s_pool_base;
static size_t s_pool_size;

static portMUX_TYPE s_assets_mux = portMUX_INITIALIZER_UNLOCKED;

static void staged_buf_free(staged_buf_t *sb);

static void deferred_asset_free(deferred_asset_free_t *item)
{
    if (!item) return;
    if (item->chunked) {
        staged_buf_free(&item->staged);
    } else if (item->heap_allocated) {
        free(item->ptr);
    }
    memset(item, 0, sizeof(*item));
}

static bool staged_buf_init(staged_buf_t *sb, size_t size)
{
    if (!sb) return false;
    memset(sb, 0, sizeof(*sb));
    if (size == 0) return true;

    const size_t chunk_count = (size + STAGE_CHUNK_BYTES - 1u) / STAGE_CHUNK_BYTES;
    sb->chunks = (uint8_t **)calloc(chunk_count, sizeof(uint8_t *));
    if (!sb->chunks) return false;

    sb->chunk_count = chunk_count;
    sb->size = size;
    for (size_t i = 0; i < chunk_count; i++) {
        const size_t off = i * STAGE_CHUNK_BYTES;
        const size_t n = ((size - off) > STAGE_CHUNK_BYTES) ? STAGE_CHUNK_BYTES : (size - off);
        sb->chunks[i] = (uint8_t *)malloc(n);
        if (!sb->chunks[i]) {
            for (size_t j = 0; j < i; j++) {
                free(sb->chunks[j]);
            }
            free(sb->chunks);
            memset(sb, 0, sizeof(*sb));
            return false;
        }
    }
    return true;
}

static void staged_buf_free(staged_buf_t *sb)
{
    if (!sb) return;
    for (size_t i = 0; i < sb->chunk_count; i++) {
        free(sb->chunks[i]);
    }
    free(sb->chunks);
    memset(sb, 0, sizeof(*sb));
}

static void staged_buf_write(staged_buf_t *sb, size_t off, const void *src, size_t len)
{
    if (!sb || !src || len == 0) return;
    const uint8_t *in = (const uint8_t *)src;
    while (len > 0) {
        const size_t idx = off / STAGE_CHUNK_BYTES;
        const size_t chunk_off = off % STAGE_CHUNK_BYTES;
        const size_t avail = STAGE_CHUNK_BYTES - chunk_off;
        const size_t n = (len < avail) ? len : avail;
        memcpy(sb->chunks[idx] + chunk_off, in, n);
        in += n;
        off += n;
        len -= n;
    }
}

static void staged_buf_read(const staged_buf_t *sb, size_t off, void *dst, size_t len)
{
    if (!sb || !dst || len == 0) return;
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        const size_t idx = off / STAGE_CHUNK_BYTES;
        const size_t chunk_off = off % STAGE_CHUNK_BYTES;
        const size_t avail = STAGE_CHUNK_BYTES - chunk_off;
        const size_t n = (len < avail) ? len : avail;
        memcpy(out, sb->chunks[idx] + chunk_off, n);
        out += n;
        off += n;
        len -= n;
    }
}

static void memcpy_yielding(void *dst, const void *src, size_t len)
{
    if (!dst || !src || len == 0) return;
    uint8_t *out = (uint8_t *)dst;
    const uint8_t *in = (const uint8_t *)src;
    while (len > 0) {
        const size_t n = (len > STAGE_CHUNK_BYTES) ? STAGE_CHUNK_BYTES : len;
        memcpy(out, in, n);
        out += n;
        in += n;
        len -= n;
        //no yield
        //vTaskDelay(1);
    }
}

static void staged_buf_read_yielding(const staged_buf_t *sb, size_t off, void *dst, size_t len)
{
    if (!sb || !dst || len == 0) return;
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        const size_t n = (len > STAGE_CHUNK_BYTES) ? STAGE_CHUNK_BYTES : len;
        staged_buf_read(sb, off, out, n);
        out += n;
        off += n;
        len -= n;
        //no yield
        //vTaskDelay(1);
    }
}

static void staged_buf_write_yielding(staged_buf_t *sb, size_t off, const void *src, size_t len)
{
    if (!sb || !src || len == 0) return;
    const uint8_t *in = (const uint8_t *)src;
    while (len > 0) {
        const size_t n = (len > STAGE_CHUNK_BYTES) ? STAGE_CHUNK_BYTES : len;
        staged_buf_write(sb, off, in, n);
        in += n;
        off += n;
        len -= n;
        //no yield
        //vTaskDelay(1);
    }
}

static void snapshot_free(asset_snapshot_t *snap)
{
    if (!snap) return;
    free(snap->data);
    memset(snap, 0, sizeof(*snap));
}

static inline uint16_t rgb565_to_wire(uint16_t c)
{
    return (uint16_t)((uint16_t)(c << 8) | (uint16_t)(c >> 8));
}

static void free_list_reset(void)
{
    s_free_count = 0;
    if (s_pool_base == 0 || s_pool_size == 0) return;
    s_free[0].off = 0;
    s_free[0].size = (uint32_t)((s_pool_size > UINT32_MAX) ? UINT32_MAX : s_pool_size);
    s_free_count = 1;
}

static void free_list_insert_and_merge(uint32_t off, uint32_t size)
{
    if (size == 0) return;
    if (s_free_count >= FREE_MAX) {
        // Fragmentation metadata overflow; drop the free block (worst case: leak until reset).
        return;
    }

    // Insert sorted by offset.
    size_t pos = 0;
    while (pos < s_free_count && s_free[pos].off < off) pos++;
    memmove(&s_free[pos + 1], &s_free[pos], (s_free_count - pos) * sizeof(s_free[0]));
    s_free[pos].off = off;
    s_free[pos].size = size;
    s_free_count++;

    // Merge adjacent blocks.
    for (size_t i = 0; i + 1 < s_free_count;) {
        const uint32_t a_off = s_free[i].off;
        const uint32_t a_end = a_off + s_free[i].size;
        const uint32_t b_off = s_free[i + 1].off;
        if (a_end == b_off) {
            s_free[i].size += s_free[i + 1].size;
            memmove(&s_free[i + 1], &s_free[i + 2], (s_free_count - (i + 2)) * sizeof(s_free[0]));
            s_free_count--;
            continue;
        }
        i++;
    }
}

static void *pool_alloc(size_t size, size_t align, uint32_t *out_off)
{
    if (out_off) *out_off = 0;
    if (s_pool_base == 0 || s_pool_size == 0) return NULL;
    if (size == 0) return NULL;
    if (align == 0) align = 1;
    if ((align & (align - 1)) != 0) return NULL; // power of two only

    if (size > UINT32_MAX) return NULL;
    const uint32_t need = (uint32_t)size;

    for (size_t i = 0; i < s_free_count; i++) {
        const uint32_t off = s_free[i].off;
        const uint32_t sz = s_free[i].size;

        const uintptr_t base = (uintptr_t)s_pool_base + (uintptr_t)off;
        const uintptr_t aligned = (base + (align - 1)) & ~(uintptr_t)(align - 1);
        const uint32_t pad = (uint32_t)(aligned - base);
        if (pad > sz) continue;
        if (need > (sz - pad)) continue;

        const uint32_t alloc_off = off + pad;
        const uint32_t alloc_end = alloc_off + need;
        const uint32_t block_end = off + sz;

        // Remove this free block.
        memmove(&s_free[i], &s_free[i + 1], (s_free_count - (i + 1)) * sizeof(s_free[0]));
        s_free_count--;

        // Prefix remains
        if (pad) {
            free_list_insert_and_merge(off, pad);
        }
        // Suffix remains
        if (alloc_end < block_end) {
            free_list_insert_and_merge(alloc_end, block_end - alloc_end);
        }

        if (out_off) *out_off = alloc_off;
        return (void *)aligned;
    }

    return NULL;
}

static void pool_free(uint32_t off, uint32_t size)
{
    free_list_insert_and_merge(off, size);
}

static bool detach_slot_locked(int id, deferred_asset_free_t *deferred)
{
    if (deferred) memset(deferred, 0, sizeof(*deferred));
    if (id <= 0 || id > ASSET_MAX) return false;

    asset_slot_t *s = &s_assets[id];
    if (!s->used || !s->delete_pending || s->refcnt > 0) return false;

    const uintptr_t p = (uintptr_t)s->ptr;
    if (s->chunked) {
        if (deferred) {
            deferred->chunked = true;
            deferred->staged = s->staged;
        }
        memset(&s->staged, 0, sizeof(s->staged));
    } else if (s->heap_allocated) {
        if (deferred) {
            deferred->heap_allocated = true;
            deferred->ptr = s->ptr;
        }
    } else if (p >= s_pool_base && p < (s_pool_base + s_pool_size)) {
        const uint32_t off = (uint32_t)(p - s_pool_base);
        pool_free(off, s->size);
    }

    memset(s, 0, sizeof(*s));
    return true;
}

static void pool_layout_insert(pool_layout_segment_t *segments, size_t *count, size_t cap,
                               uint32_t off, uint32_t size, int8_t sign)
{
    if (!segments || !count || *count >= cap || size == 0) return;

    size_t pos = 0;
    while (pos < *count && segments[pos].off <= off) pos++;
    memmove(&segments[pos + 1], &segments[pos], (*count - pos) * sizeof(segments[0]));
    segments[pos].off = off;
    segments[pos].size = size;
    segments[pos].sign = sign;
    (*count)++;
}

static asset_slot_t *slot_get(int id)
{
    if (id <= 0 || id > ASSET_MAX) return NULL;
    asset_slot_t *s = &s_assets[id];
    if (!s->used) return NULL;
    return s;
}

esp_err_t bios_assets_reset(void)
{
    deferred_asset_free_t deferred[ASSET_MAX + 1];
    memset(deferred, 0, sizeof(deferred));

    portENTER_CRITICAL(&s_assets_mux);

    bool busy = false;
    for (int i = 1; i <= ASSET_MAX; i++) {
        if (!s_assets[i].used) continue;
        s_assets[i].delete_pending = true;
        if (s_assets[i].refcnt > 0) busy = true;
    }

    if (busy) {
        portEXIT_CRITICAL(&s_assets_mux);
        return ESP_ERR_INVALID_STATE;
    }

    for (int i = 1; i <= ASSET_MAX; i++) {
        if (!s_assets[i].used) continue;
        detach_slot_locked(i, &deferred[i]);
    }

    free_list_reset();
    portEXIT_CRITICAL(&s_assets_mux);

    for (int i = 1; i <= ASSET_MAX; i++) {
        deferred_asset_free(&deferred[i]);
    }

    return ESP_OK;
}

void bios_assets_configure_pool(uintptr_t base, size_t size)
{
    portENTER_CRITICAL(&s_assets_mux);
    s_pool_base = base;
    s_pool_size = size;
    free_list_reset();
    portEXIT_CRITICAL(&s_assets_mux);
}

#define ASSET_POOL_MIN_BYTES (64u * 1024u)

// Maps a fresh block of PSRAM via esp_mmu_map() for the asset pool.
//
// History: on this hardware (ESP32-S3, octal PSRAM, 40MHz), any access into PSRAM outside the
// game's own fixed window used to hang deterministically once the display's SPI bus had been
// initialized — root-caused (via bisection with a temporary SD->PSRAM read test at several
// points through display init) to initializing a *second* SPI+DMA host at all, even if
// immediately freed again: a one-time, non-reversible side effect (almost certainly GDMA
// channel/controller state) of the second spi_bus_initialize() call, not a timing/pacing issue
// and not really a "CPU write vs. SD driver write" distinction (every earlier test that looked
// like "CPU writes hang, driver reads don't" was actually just "before vs. after the second
// host got initialized"). The real fix was hardware: rewiring the display's MOSI/MISO/SCLK onto
// the SD card's pins so both share one SPI host (see game_window.h/game_loader.c history and
// display.c's pin-matching logic) instead of using two separate hosts.
//
// The asset pool is still populated exclusively via a direct SD driver read
// (bios_assets_load_eimg_from_path() -> bios_sd_file_read() targeting a pool pointer), with the
// per-command transform deferred to draw time (bios_assets_read_eimg_cmd()) rather than baked
// in via a CPU write at load time. That design predates the real root cause being found, but
// there's no need to revert it: it works, and reading straight from SD into the pool is
// strictly less work than staging through RAM and copying.
bool bios_assets_init_mmu_pool(size_t max_bytes)
{
    size_t free_len = 0;
    esp_err_t q = esp_mmu_map_get_max_consecutive_free_block_size(MMU_MEM_CAP_8BIT, MMU_TARGET_PSRAM0, &free_len);
    ESP_LOGI(TAG, "MMU PSRAM free block query: ret=0x%x free_len=%u", q, (unsigned)free_len);

    // No CPU write here to "verify" the mapping (there used to be a one-byte write/read-back
    // self-test) — a CPU write to a cache line that the SD driver later also targets appears to
    // cause exactly the same kind of hang this whole design is built to avoid. Trust
    // esp_mmu_map()'s own success return instead; the pool must stay CPU-write-free from the
    // moment it's mapped through everything that ever touches it.
    size_t want = max_bytes;
    while (want >= ASSET_POOL_MIN_BYTES) {
        void *out_ptr = NULL;
        esp_err_t ret = esp_mmu_map(0, want, MMU_TARGET_PSRAM0, MMU_MEM_CAP_8BIT, 0, &out_ptr);
        if (ret == ESP_OK && out_ptr) {
            bios_assets_configure_pool((uintptr_t)out_ptr, want);
            ESP_LOGI(TAG, "Asset pool mapped: base=%p size=%u", out_ptr, (unsigned)want);
            return true;
        }
        ESP_LOGW(TAG, "esp_mmu_map failed for size=%u: 0x%x", (unsigned)want, ret);
        want /= 2;
    }

    ESP_LOGW(TAG, "Could not map any PSRAM for the asset pool; assets will use the heap directly");
    return false;
}

static int alloc_slot(void)
{
    for (int i = 1; i <= ASSET_MAX; i++) {
        if (!s_assets[i].used) return i;
    }
    return -1;
}

// `force_heap`: skip the pool entirely and always use heap_caps_malloc. Needed by callers whose
// source data isn't coming from a fresh SD driver read (e.g. an in-memory buffer already in
// RAM) — populating pool memory safely on this hardware requires the SD/SPI driver's own write
// path (see bios_assets_init_mmu_pool()'s comment); a CPU memcpy from an arbitrary buffer into
// pool memory would hit the same hang a bake-time transform did.
static int alloc_eimg_slot(size_t bytes, uint16_t w, uint16_t h, bool force_heap, void **out_ptr, int *out_id)
{
    if (!out_ptr || !out_id) return -(int)ESP_ERR_INVALID_ARG;
    *out_ptr = NULL;
    *out_id = -1;

    int id = -1;
    void *mem = NULL;
    bool heap_allocated = false;

    portENTER_CRITICAL(&s_assets_mux);
    id = alloc_slot();
    if (id >= 0 && !force_heap) {
        mem = pool_alloc(bytes, 16, NULL);
    }
    portEXIT_CRITICAL(&s_assets_mux);

    if (id >= 0 && mem) {
        // Nothing to do here: `mem` is pool memory from esp_mmu_map() and must stay untouched
        // by the CPU. The caller populates it via a direct SD driver read, never a CPU write.
    } else if (id >= 0) {
        mem = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
        if (!mem) {
            return -(int)ESP_ERR_NO_MEM;
        }
        heap_allocated = true;
    }

    if (id >= 0 && mem) {
        portENTER_CRITICAL(&s_assets_mux);
        asset_slot_t *s = &s_assets[id];
        if (!s->used) {
            s->used = true;
            s->type = ASSET_NONE;
            s->ptr = mem;
            s->heap_allocated = heap_allocated;
            s->chunked = false;
            s->size = (uint32_t)bytes;
            s->w = w;
            s->h = h;
            s->min_x = 0;
            s->min_y = 0;
            s->cmd_count = 0;
            s->refcnt = 0;
            s->delete_pending = false;
            memset(&s->staged, 0, sizeof(s->staged));
        }
        portEXIT_CRITICAL(&s_assets_mux);
    }

    if (id < 0 || !mem) {
        return -(int)ESP_ERR_NO_MEM;
    }

    *out_ptr = mem;
    *out_id = id;
    ESP_LOGI(TAG, "load_eimg: alloc ok id=%d mem=%p heap=%d", id, mem, heap_allocated ? 1 : 0);
    return id;
}

int bios_assets_load_eimg_from_mem(const void *data, size_t size)
{
    if (!data || size == 0) return -(int)ESP_ERR_INVALID_ARG;
    if (size < sizeof(bios_eimg_cmd_t)) return -(int)ESP_ERR_INVALID_SIZE;
    if ((size % sizeof(bios_eimg_cmd_t)) != 0) return -(int)ESP_ERR_INVALID_SIZE;

    const uint8_t *p = (const uint8_t *)data;
    const size_t cmd_count = size / sizeof(bios_eimg_cmd_t);
    bios_eimg_cmd_t cmd;

    uint32_t min_x = UINT32_MAX, min_y = UINT32_MAX;
    uint32_t max_x = 0, max_y = 0;

    for (size_t i = 0; i < cmd_count; i++) {
        if ((i & 0x7FFu) == 0) {
            vTaskDelay(1);
        }
        memcpy(&cmd, p + i * sizeof(bios_eimg_cmd_t), sizeof(cmd));
        const uint8_t t = cmd.type;
        if (t != 1 && t != 2) return -(int)ESP_ERR_NOT_SUPPORTED;

        const uint32_t x = cmd.x;
        const uint32_t y = cmd.y;
        uint32_t w = cmd.w;
        uint32_t h = cmd.h;
        if (t == 2) { w = 1; h = 1; }
        if (w == 0 || h == 0) continue;

        const uint32_t x1 = x + w;
        const uint32_t y1 = y + h;

        if (x < min_x) min_x = x;
        if (y < min_y) min_y = y;
        if (x1 > max_x) max_x = x1;
        if (y1 > max_y) max_y = y1;
    }

    if (min_x == UINT32_MAX || min_y == UINT32_MAX) return -(int)ESP_ERR_INVALID_SIZE;
    if (max_x <= min_x || max_y <= min_y) return -(int)ESP_ERR_INVALID_SIZE;

    const uint32_t w = max_x - min_x;
    const uint32_t h = max_y - min_y;
    if (w > UINT16_MAX || h > UINT16_MAX) return -(int)ESP_ERR_INVALID_SIZE;

    // `data` is an arbitrary in-memory buffer, not a fresh SD driver read — always heap-backed
    // (see alloc_eimg_slot()'s force_heap comment). The transform (bbox offset + color swap) is
    // applied at draw time from min_x/min_y stored in the slot, not baked in here.
    const size_t bytes = cmd_count * sizeof(bios_eimg_cmd_t);
    void *raw = NULL;
    int id = -1;
    int alloc_res = alloc_eimg_slot(bytes, (uint16_t)w, (uint16_t)h, true, &raw, &id);
    if (alloc_res < 0) return alloc_res;

    memcpy(raw, p, bytes);

    deferred_asset_free_t deferred = {0};
    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(id);
    if (s && s->used && s->ptr == raw) {
        if (s->delete_pending && s->refcnt == 0) {
            detach_slot_locked(id, &deferred);
        } else {
            s->min_x = (uint16_t)min_x;
            s->min_y = (uint16_t)min_y;
            s->cmd_count = (uint32_t)cmd_count;
            s->type = ASSET_EIMG;
        }
    }
    portEXIT_CRITICAL(&s_assets_mux);
    deferred_asset_free(&deferred);

    ESP_LOGI(TAG, "Loaded EIMG id=%d cmds=%u size=%u bbox=%ux%u", id, (unsigned)cmd_count, (unsigned)bytes, (unsigned)w, (unsigned)h);
    return id;
}

int bios_assets_load_eimg_from_path(const char *path)
{
    if (!path || !path[0]) return -(int)ESP_ERR_INVALID_ARG;

    bios_sd_file_t f;
    if (bios_sd_open_readonly(path, &f) != ESP_OK) return -(int)ESP_ERR_NOT_FOUND;

    size_t size = 0;
    if (bios_sd_file_size(&f, &size) != ESP_OK || size == 0) {
        bios_sd_file_close(&f);
        return -(int)ESP_ERR_INVALID_SIZE;
    }
    if (bios_sd_file_seek(&f, 0) != ESP_OK) {
        bios_sd_file_close(&f);
        return -(int)ESP_FAIL;
    }

    if ((size % sizeof(bios_eimg_cmd_t)) != 0) {
        bios_sd_file_close(&f);
        return -(int)ESP_ERR_INVALID_SIZE;
    }

    const size_t cmd_size = sizeof(bios_eimg_cmd_t);
    const size_t cmd_count = size / cmd_size;
    const size_t chunk_cmds = 256;
    bios_eimg_cmd_t chunk[256];
    bios_eimg_cmd_t cmd;

    uint32_t min_x = UINT32_MAX, min_y = UINT32_MAX;
    uint32_t max_x = 0, max_y = 0;

    ESP_LOGI(TAG, "load_eimg_file: pass1 cmds=%u chunk=%u", (unsigned)cmd_count, (unsigned)chunk_cmds);
    for (size_t base = 0; base < cmd_count; base += chunk_cmds) {
        const size_t count = ((cmd_count - base) > chunk_cmds) ? chunk_cmds : (cmd_count - base);
        const size_t want = count * cmd_size;
        size_t got = 0;
        if (bios_sd_file_read(&f, chunk, want, &got) != ESP_OK || got != want) {
            bios_sd_file_close(&f);
            return -(int)ESP_FAIL;
        }

        for (size_t i = 0; i < count; i++) {
            cmd = chunk[i];
            const uint8_t t = cmd.type;
            if (t != 1 && t != 2) {
                bios_sd_file_close(&f);
                return -(int)ESP_ERR_NOT_SUPPORTED;
            }

            uint32_t w = cmd.w;
            uint32_t h = cmd.h;
            if (t == 2) { w = 1; h = 1; }
            if (w == 0 || h == 0) continue;

            const uint32_t x1 = (uint32_t)cmd.x + w;
            const uint32_t y1 = (uint32_t)cmd.y + h;
            if (cmd.x < min_x) min_x = cmd.x;
            if (cmd.y < min_y) min_y = cmd.y;
            if (x1 > max_x) max_x = x1;
            if (y1 > max_y) max_y = y1;
        }

        vTaskDelay(1);
    }

    if (min_x == UINT32_MAX || min_y == UINT32_MAX || max_x <= min_x || max_y <= min_y) {
        bios_sd_file_close(&f);
        return -(int)ESP_ERR_INVALID_SIZE;
    }

    const uint32_t w = max_x - min_x;
    const uint32_t h = max_y - min_y;
    if (w > UINT16_MAX || h > UINT16_MAX) {
        bios_sd_file_close(&f);
        return -(int)ESP_ERR_INVALID_SIZE;
    }

    // Store just the raw, untransformed commands — sized without the old bios_eimg_t header,
    // since the bbox offset/color-swap transform now happens at draw time (bios_assets_read_eimg_cmd),
    // not at load time. This lets the pool get populated by a single direct SD driver read
    // (bios_sd_file_read straight into the pool pointer) instead of a CPU memcpy/bake loop: on
    // this hardware, the SD/SPI driver's own write path into PSRAM works reliably across many
    // cache lines (proven by every successful ELF segment load), while a CPU-issued memcpy()
    // into pool memory hangs past the first cache line. So the pool must only ever be populated
    // by that driver path — see bios_assets_init_mmu_pool()'s comment for the full history.
    const size_t bytes = cmd_count * sizeof(bios_eimg_cmd_t);
    void *raw = NULL;
    deferred_asset_free_t deferred = {0};
    int id = -1;
    int alloc_res = alloc_eimg_slot(bytes, (uint16_t)w, (uint16_t)h, false, &raw, &id);
    if (alloc_res < 0) {
        bios_sd_file_close(&f);
        return alloc_res;
    }

    if (bios_sd_file_seek(&f, 0) != ESP_OK) {
        bios_sd_file_close(&f);
        bios_assets_unload(id);
        return -(int)ESP_FAIL;
    }

    size_t got = 0;
    esp_err_t read_ret = bios_sd_file_read(&f, raw, bytes, &got);
    bios_sd_file_close(&f);
    if (read_ret != ESP_OK || got != bytes) {
        bios_assets_unload(id);
        return -(int)ESP_FAIL;
    }

    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(id);
    if (s && s->used && s->ptr == raw) {
        if (s->delete_pending && s->refcnt == 0) {
            detach_slot_locked(id, &deferred);
        } else {
            s->min_x = (uint16_t)min_x;
            s->min_y = (uint16_t)min_y;
            s->cmd_count = (uint32_t)cmd_count;
            s->type = ASSET_EIMG;
        }
    }
    portEXIT_CRITICAL(&s_assets_mux);
    deferred_asset_free(&deferred);

    ESP_LOGI(TAG, "Loaded EIMG from file id=%d cmds=%u size=%u bbox=%ux%u", id, (unsigned)cmd_count, (unsigned)bytes, (unsigned)w, (unsigned)h);
    return id;
}

esp_err_t bios_assets_unload(int asset_id)
{
    deferred_asset_free_t deferred = {0};

    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(asset_id);
    if (!s) {
        portEXIT_CRITICAL(&s_assets_mux);
        return ESP_ERR_NOT_FOUND;
    }

    s->delete_pending = true;
    detach_slot_locked(asset_id, &deferred);
    portEXIT_CRITICAL(&s_assets_mux);

    deferred_asset_free(&deferred);
    return ESP_OK;
}

esp_err_t bios_assets_defragment(void)
{
    asset_snapshot_t snaps[ASSET_MAX + 1];
    memset(snaps, 0, sizeof(snaps));
    esp_err_t restore_err = ESP_OK;

    portENTER_CRITICAL(&s_assets_mux);
    for (int i = 1; i <= ASSET_MAX; i++) {
        if (!s_assets[i].used) continue;
        if (s_assets[i].refcnt > 0) {
            portEXIT_CRITICAL(&s_assets_mux);
            return ESP_ERR_INVALID_STATE;
        }
    }
    portEXIT_CRITICAL(&s_assets_mux);

    for (int i = 1; i <= ASSET_MAX; i++) {
        void *ptr = NULL;
        staged_buf_t staged = {0};
        bool chunked = false;

        portENTER_CRITICAL(&s_assets_mux);
        asset_slot_t *s = slot_get(i);
        if (!s) {
            portEXIT_CRITICAL(&s_assets_mux);
            continue;
        }

        snaps[i].used = true;
        snaps[i].type = s->type;
        snaps[i].size = s->size;
        snaps[i].w = s->w;
        snaps[i].h = s->h;
        snaps[i].min_x = s->min_x;
        snaps[i].min_y = s->min_y;
        snaps[i].cmd_count = s->cmd_count;
        snaps[i].heap_allocated = s->heap_allocated;
        snaps[i].chunked = s->chunked;
        ptr = s->ptr;
        staged = s->staged;
        chunked = s->chunked;

        const uint32_t bytes = s->size;
        portEXIT_CRITICAL(&s_assets_mux);

        if (bytes == 0) continue;
        snaps[i].data = (uint8_t *)malloc(bytes);
        if (!snaps[i].data) {
            for (int j = 1; j <= ASSET_MAX; j++) snapshot_free(&snaps[j]);
            return ESP_ERR_NO_MEM;
        }

        if (chunked) {
            staged_buf_read_yielding(&staged, 0, snaps[i].data, bytes);
        } else {
            memcpy_yielding(snaps[i].data, ptr, bytes);
        }
    }

    restore_err = bios_assets_reset();
    if (restore_err != ESP_OK) {
        for (int j = 1; j <= ASSET_MAX; j++) snapshot_free(&snaps[j]);
        return restore_err;
    }

    for (int i = 1; i <= ASSET_MAX; i++) {
        if (!snaps[i].used) continue;

        void *mem = NULL;
        bool heap_allocated = false;
        bool chunked = false;
        staged_buf_t staged = {0};

        if (snaps[i].size != 0) {
            if (snaps[i].chunked) {
                if (!staged_buf_init(&staged, snaps[i].size)) {
                    restore_err = ESP_ERR_NO_MEM;
                    goto restore_fail;
                }
                staged_buf_write_yielding(&staged, 0, snaps[i].data, snaps[i].size);
                chunked = true;
            } else if (snaps[i].heap_allocated) {
                mem = heap_caps_malloc(snaps[i].size, MALLOC_CAP_8BIT);
                if (!mem) {
                    restore_err = ESP_ERR_NO_MEM;
                    goto restore_fail;
                }
                heap_allocated = true;
                memcpy_yielding(mem, snaps[i].data, snaps[i].size);
            } else {
                // Was pool-backed. bios_assets_reset() above collapsed the free list back to one
                // block covering the whole pool, so allocating each surviving asset in order here
                // packs them contiguously from the start of the pool -- this is the actual
                // "defragment" step. The CPU write into pool memory below used to be assumed
                // unsafe on this hardware; that was actually a symptom of a since-fixed
                // two-SPI-host GDMA conflict (see bios_assets_init_mmu_pool()'s comment), not a
                // fundamental CPU-vs-PSRAM limitation. Now that the display and SD card share one
                // SPI host, this should be safe -- being retested here.
                portENTER_CRITICAL(&s_assets_mux);
                mem = pool_alloc(snaps[i].size, 16, NULL);
                portEXIT_CRITICAL(&s_assets_mux);
                if (!mem) {
                    // Shouldn't normally happen right after a full reset unless total live bytes
                    // exceed the pool size -- fall back to heap so defrag degrades gracefully
                    // instead of failing outright.
                    mem = heap_caps_malloc(snaps[i].size, MALLOC_CAP_8BIT);
                    if (!mem) {
                        restore_err = ESP_ERR_NO_MEM;
                        goto restore_fail;
                    }
                    heap_allocated = true;
                }
                memcpy_yielding(mem, snaps[i].data, snaps[i].size);
            }
        }

        portENTER_CRITICAL(&s_assets_mux);
        asset_slot_t *s = &s_assets[i];
        s->used = true;
        s->type = snaps[i].type;
        s->ptr = mem;
        s->heap_allocated = heap_allocated;
        s->chunked = chunked;
        s->size = snaps[i].size;
        s->w = snaps[i].w;
        s->h = snaps[i].h;
        s->min_x = snaps[i].min_x;
        s->min_y = snaps[i].min_y;
        s->cmd_count = snaps[i].cmd_count;
        s->refcnt = 0;
        s->delete_pending = false;
        if (chunked) {
            s->staged = staged;
        } else {
            memset(&s->staged, 0, sizeof(s->staged));
        }
        portEXIT_CRITICAL(&s_assets_mux);

        if (!chunked) {
            memset(&staged, 0, sizeof(staged));
        }

        ESP_LOGI(TAG, "asset_defrag: restored id=%d bytes=%u heap=%d chunked=%d",
                 i, (unsigned)snaps[i].size, heap_allocated ? 1 : 0, chunked ? 1 : 0);
    }

    for (int i = 1; i <= ASSET_MAX; i++) snapshot_free(&snaps[i]);
    return ESP_OK;

restore_fail:
    (void)bios_assets_reset();
    for (int j = 1; j <= ASSET_MAX; j++) snapshot_free(&snaps[j]);
    return restore_err;
}

int bios_assets_get_pool_layout(int32_t *out_entries, size_t buffer_size)
{
    if (!out_entries || buffer_size < sizeof(int32_t)) return -(int)ESP_ERR_INVALID_ARG;
    if (s_pool_base == 0 || s_pool_size == 0) return 0;

    const size_t entry_count = buffer_size / sizeof(int32_t);
    pool_layout_segment_t segments[ASSET_MAX + FREE_MAX];
    size_t segment_count = 0;
    uint32_t last_asset_end = 0;

    portENTER_CRITICAL(&s_assets_mux);

    for (int i = 1; i <= ASSET_MAX; i++) {
        asset_slot_t *s = &s_assets[i];
        if (!s->used) continue;
        if (s->heap_allocated) continue;
        if (!s->ptr) continue;
        if (s->size == 0) continue;
        //if (!s->used || s->heap_allocated || s->chunked || !s->ptr || s->size == 0) continue;

        const uintptr_t p = (uintptr_t)s->ptr;
        if (p < s_pool_base || p >= (s_pool_base + s_pool_size)) continue;

        const uint32_t off = (uint32_t)(p - s_pool_base);
        const uint32_t size = s->size;
        const uint32_t end = off + size;
        if (end > last_asset_end) last_asset_end = end;
        pool_layout_insert(segments, &segment_count, ASSET_MAX + FREE_MAX, off, size, 1);
    }

    if (last_asset_end == 0) {
        portEXIT_CRITICAL(&s_assets_mux);
        return 0;
    }

    for (size_t i = 0; i < s_free_count; i++) {
        const uint32_t off = s_free[i].off;
        if (off >= last_asset_end) continue;

        uint32_t size = s_free[i].size;
        if (off + size > last_asset_end) {
            size = last_asset_end - off;
        }
        pool_layout_insert(segments, &segment_count, ASSET_MAX + FREE_MAX, off, size, -1);
    }

    if (segment_count > entry_count) {
        portEXIT_CRITICAL(&s_assets_mux);
        return -(int)ESP_ERR_INVALID_SIZE;
    }

    portEXIT_CRITICAL(&s_assets_mux);

    for (size_t i = 0; i < segment_count; i++) {
        const int32_t size = (int32_t)segments[i].size;
        out_entries[i] = (segments[i].sign > 0) ? size : -size;
    }

    return (int)segment_count;
}

esp_err_t bios_assets_get_eimg_size(int asset_id, int *out_w, int *out_h)
{
    if (!out_w || !out_h) return ESP_ERR_INVALID_ARG;
    *out_w = 0;
    *out_h = 0;

    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(asset_id);
    if (!s || s->type != ASSET_EIMG) {
        portEXIT_CRITICAL(&s_assets_mux);
        return ESP_ERR_NOT_FOUND;
    }
    *out_w = (int)s->w;
    *out_h = (int)s->h;
    portEXIT_CRITICAL(&s_assets_mux);
    return ESP_OK;
}

esp_err_t bios_assets_get_eimg_cmd_count(int asset_id, uint32_t *out_count)
{
    if (!out_count) return ESP_ERR_INVALID_ARG;
    *out_count = 0;
    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(asset_id);
    if (!s || s->type != ASSET_EIMG) {
        portEXIT_CRITICAL(&s_assets_mux);
        return ESP_ERR_NOT_FOUND;
    }
    if (s->chunked) {
        // Legacy format only: chunked assets (none are created anymore, but this path is kept
        // for compatibility with the defragment restore logic) store the old bios_eimg_t
        // header inline.
        bios_eimg_t hdr;
        staged_buf_read(&s->staged, 0, &hdr, sizeof(hdr));
        *out_count = hdr.cmd_count;
    } else {
        *out_count = s->cmd_count;
    }
    portEXIT_CRITICAL(&s_assets_mux);
    return ESP_OK;
}

esp_err_t bios_assets_read_eimg_cmd(int asset_id, uint32_t index, bios_eimg_cmd_t *out_cmd)
{
    if (!out_cmd) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(asset_id);
    if (!s || s->type != ASSET_EIMG) {
        portEXIT_CRITICAL(&s_assets_mux);
        return ESP_ERR_NOT_FOUND;
    }
    if (s->chunked) {
        // Legacy format only (see bios_assets_get_eimg_cmd_count): already fully baked/
        // transformed at load time, so no further transform needed here.
        bios_eimg_t hdr;
        staged_buf_read(&s->staged, 0, &hdr, sizeof(hdr));
        if (index >= hdr.cmd_count) {
            portEXIT_CRITICAL(&s_assets_mux);
            return ESP_ERR_INVALID_ARG;
        }
        const size_t off = sizeof(bios_eimg_t) + (size_t)index * sizeof(bios_eimg_cmd_t);
        staged_buf_read(&s->staged, off, out_cmd, sizeof(*out_cmd));
    } else {
        // Current format: s->ptr holds raw, untransformed commands (populated via a direct SD
        // driver read — see bios_assets_load_eimg_from_path()). Apply the bbox-offset + wire
        // color-swap transform here, at read time, instead of at load time: this is a CPU read
        // from pool/heap memory (safe) plus a write into the caller's own out_cmd buffer
        // (never pool memory), never a CPU write into the pool itself.
        const bios_eimg_cmd_t *raw_cmds = (const bios_eimg_cmd_t *)s->ptr;
        if (!raw_cmds || index >= s->cmd_count) {
            portEXIT_CRITICAL(&s_assets_mux);
            return ESP_ERR_INVALID_ARG;
        }
        bios_eimg_cmd_t raw;
        memcpy(&raw, &raw_cmds[index], sizeof(raw));
        out_cmd->type = raw.type;
        out_cmd->x = (uint16_t)((uint32_t)raw.x - s->min_x);
        out_cmd->y = (uint16_t)((uint32_t)raw.y - s->min_y);
        if (raw.type == 2) {
            out_cmd->w = 1;
            out_cmd->h = 1;
        } else {
            out_cmd->w = raw.w;
            out_cmd->h = raw.h;
        }
        out_cmd->color = rgb565_to_wire(raw.color);
    }
    portEXIT_CRITICAL(&s_assets_mux);
    return ESP_OK;
}

bool bios_assets_ref_inc(int asset_id)
{
    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(asset_id);
    if (!s) {
        portEXIT_CRITICAL(&s_assets_mux);
        return false;
    }
    s->refcnt++;
    portEXIT_CRITICAL(&s_assets_mux);
    return true;
}

void bios_assets_ref_dec(int asset_id)
{
    deferred_asset_free_t deferred = {0};

    portENTER_CRITICAL(&s_assets_mux);
    asset_slot_t *s = slot_get(asset_id);
    if (!s) {
        portEXIT_CRITICAL(&s_assets_mux);
        return;
    }
    if (s->refcnt > 0) s->refcnt--;
    detach_slot_locked(asset_id, &deferred);
    portEXIT_CRITICAL(&s_assets_mux);

    deferred_asset_free(&deferred);
}
