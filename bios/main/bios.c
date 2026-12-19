#include "bios.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "soc/soc.h"
#include "driver/gpio.h"
#include <setjmp.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "dirent.h"

#include "game_loader.h"
#include "display.h"
#include "sd_card.h"
#include "reboot_info.h"
#include "assets.h"




static const char* TAG = "BIOS";

typedef enum {
    LAUNCH_REQ_NONE = 0,
    LAUNCH_REQ_AUTO_GAMES,
    LAUNCH_REQ_PATH,
} launch_req_t;

static jmp_buf s_launch_jmp;
static volatile bool s_launch_jmp_ready;
static volatile launch_req_t s_launch_req;
static char s_launch_path[256];
static char s_current_app_name[64];
static TaskHandle_t s_bios_task;
static TaskHandle_t s_app_task;
static TaskHandle_t s_app_waiter_task;

// The largest contiguous free block the heap allocator can hand out on this chip's internal
// SRAM tops out at ~31.75KB, confirmed constant regardless of total free heap or how much static
// (.bss) data exists elsewhere -- it's a boundary between separate DRAM regions, not something
// fixable by reducing fragmentation or moving other allocations to .bss. (Making this stack
// static instead was tried and rejected: combined with the also-static framebuffer/flush buffer,
// growing .bss that much pushed its end address into the fixed, hardcoded game IRAM/DRAM window
// reserved in reserved_memory.c -- SOC_RESERVE_MEMORY_REGION overlap, hard abort at boot.) Sized
// just under the confirmed ceiling instead.
#define BIOS_APP_STACK_BYTES 30720u
static volatile uint32_t s_app_last_touch_ms;
static volatile uint32_t s_app_last_yield_ms;

//guardian: runs on CPU1 and can kill a stuck app on CPU0.
#define BIOS_GUARD_POLL_MS        100u
#define BIOS_GUARD_TIMEOUT_MS     2000u
#define BIOS_GUARD_STACK_WORDS    4096u
// 4KB is well under the confirmed ~31.75KB dynamic allocation ceiling (see BIOS_APP_STACK_BYTES's
// comment), so this stays a normal dynamic allocation -- no need to grow .bss for it.
static TaskHandle_t s_guardian_task;
static TaskHandle_t s_input_task;
static volatile uint32_t s_button_state_bits;

#define BIOS_INPUT_POLL_MS        10u
#define BIOS_INPUT_STACK_WORDS    3072u

static int bios_find_button_index(const char *name);
static bool bios_button_sample_pressed(int idx);
static void bios_buttons_configure(void);
static void input_task(void *arg);

static inline uint32_t bios_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static inline void bios_app_touch(void)
{
    TaskHandle_t app = s_app_task;
    if (app && xTaskGetCurrentTaskHandle() == app) {
        const uint32_t now = bios_now_ms();
        s_app_last_touch_ms = now;

        // Cooperative yield: games can run tight loops (especially with fast `gfx_present()`),
        // which can starve the IDLE task and trip the task watchdog. Force an occasional 1-tick
        // delay from within BIOS API calls so the system stays responsive.
        const uint32_t last_yield = s_app_last_yield_ms;
        if ((uint32_t)(now - last_yield) >= 25u) {
            s_app_last_yield_ms = now;
            vTaskDelay(1);
        }
    }
}

static void bios_task_wdt_relax_idle(bool relax)
{
    // Task WDT calls are avoided here: esp_task_wdt_* fails to link when
    // CONFIG_ESP_TASK_WDT_EN is off (the esp_task_wdt component isn't compiled in), and
    // this board's sdkconfig has it off. Revisit only if TWDT panics show up in practice.
    (void)relax;
}

void bios_set_current_app_path(const char *elf_path)
{
    s_current_app_name[0] = 0;
    if (!elf_path || !elf_path[0]) return;

    // Prefer the folder name for games stored as:
    //   /sd/GAMES/<GameName>/<anything>.elf
    // so scoped FS APIs (read_self/read_data/list_*) use <GameName>.
    {
        static const char *const markers[] = {
            "/GAMES/",
            "/Games/",
            "/games/",
        };

        for (size_t i = 0; i < (sizeof(markers) / sizeof(markers[0])); i++) {
            const char *m = markers[i];
            const char *p = strstr(elf_path, m);
            if (!p) continue;

            const char *name = p + strlen(m);
            if (!name[0]) break;

            const char *end = strchr(name, '/');
            size_t n = end ? (size_t)(end - name) : strlen(name);
            if (n > 0) {
                if (n >= sizeof(s_current_app_name)) n = sizeof(s_current_app_name) - 1;
                memcpy(s_current_app_name, name, n);
                s_current_app_name[n] = 0;
                return;
            }
            break;
        }
    }

    const char *base = strrchr(elf_path, '/');
    base = base ? (base + 1) : elf_path;

    // Strip extension (last ".xxx").
    const char *dot = strrchr(base, '.');
    size_t n = dot ? (size_t)(dot - base) : strlen(base);
    if (n >= sizeof(s_current_app_name)) n = sizeof(s_current_app_name) - 1;
    memcpy(s_current_app_name, base, n);
    s_current_app_name[n] = 0;
}

typedef void (*app_entry_fn_t)(const bios_api_t *api);

typedef struct {
    app_entry_fn_t fn;
    const bios_api_t *api;
} app_task_ctx_t;

static void show_bios_error_impl(bool fatal, const char *reason, const char *text)
{
    // Multiline separator for `text`.
    // Use '\n' so beginners can write a single C string like: "Line1\nLine2\nLine3".
    const char sep = '\n';

    const bios_api_t *api = bios_get_api();
    if (!api) return;

    const uint16_t bg = fatal ? bios_rgb565(255, 0, 0) : bios_rgb565(255, 255, 0);
    const uint16_t fg = fatal ? bios_rgb565(255, 255, 255) : bios_rgb565(0, 0, 0);

    (void)bios_display_reset_state(bg);
    (void)api->gfx_clear(bg);
    (void)api->gfx_draw_text(10, 10, fatal ? "Fatal BIOS error" : "BIOS error", fg);
    (void)api->gfx_draw_text(10, 30, reason ? reason : "(no reason)", fg);

    int y = 70; // reason (Y=30) + 40px offset => first text line at Y=70

    if (text && text[0]) {
        char line[96];
        size_t n = 0;

        for (const char *p = text;; ++p) {
            const char c = *p;
            const bool is_end = (c == 0);
            const bool is_sep = (c == sep);

            if (!is_end && !is_sep && c != '\r') {
                if (n + 1 < sizeof(line)) {
                    line[n++] = c;
                }
                continue;
            }

            line[n] = 0;
            if (line[0]) {
                (void)api->gfx_draw_text(10, y, line, fg);
                y += 20;
            }
            n = 0;

            if (is_end) break;
        }
    }

    (void)api->gfx_present();
    (void)bios_display_wait_idle(2000);
}

static void show_error(const char *reason, const char *text)
{
    show_bios_error_impl(false, reason, text);
}

static void show_fatal(const char *reason, const char *text)
{
    show_bios_error_impl(true, reason, text);
}

static void guardian_task(void *arg)
{
    (void)arg;

    while (1) {
        TaskHandle_t app = s_app_task;
        if (app) {
            const uint32_t now = bios_now_ms();
            const uint32_t last = s_app_last_touch_ms;
            if ((uint32_t)(now - last) > BIOS_GUARD_TIMEOUT_MS) {
                ESP_LOGE(TAG, "Guardian: app unresponsive for %u ms; killing app task", BIOS_GUARD_TIMEOUT_MS);

                // Reset launch request so BIOS goes back to the menu by default.
                s_launch_req = LAUNCH_REQ_NONE;
                s_launch_path[0] = 0;

                // Kill the app and wake the BIOS waiter (if any).
                s_app_task = NULL;
                vTaskDelete(app);

                TaskHandle_t waiter = s_app_waiter_task;
                if (waiter) {
                    xTaskNotifyGive(waiter);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(BIOS_GUARD_POLL_MS));
    }
}

static void ensure_guardian_started(void)
{
#if CONFIG_FREERTOS_UNICORE
    (void)s_guardian_task;
#else
    if (s_guardian_task) return;

    BaseType_t ok = xTaskCreatePinnedToCore(guardian_task,
                                           "bios_guard",
                                           (uint32_t)BIOS_GUARD_STACK_WORDS,
                                           NULL,
                                           tskIDLE_PRIORITY + 2,
                                           &s_guardian_task,
                                           1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start guardian task");
        s_guardian_task = NULL;
    }
#endif
}

static void app_task(void *arg)
{
    s_app_task = xTaskGetCurrentTaskHandle();

    app_task_ctx_t *ctx = (app_task_ctx_t *)arg;
    app_entry_fn_t fn = NULL;
    const bios_api_t *api = NULL;
    if (ctx) {
        fn = ctx->fn;
        api = ctx->api;
    }
    free(ctx);

    if (fn && api) {
        s_app_last_touch_ms = bios_now_ms();
        s_app_last_yield_ms = s_app_last_touch_ms;
        fn(api);
    }

    TaskHandle_t waiter = s_app_waiter_task;
    if (waiter) {
        xTaskNotifyGive(waiter);
    }

    s_app_task = NULL;
    vTaskDelete(NULL);
}

void bios_run_app(uintptr_t entry, const char *elf_path, const bios_api_t *api)
{
    if (!api || entry == 0) return;

    // Games can run tight loops without calling delays. With Task WDT idle checks enabled,
    // that can reset the chip (TG1WDT_SYS_RST). Relax idle checks while an app is running;
    // the guardian task provides recovery back to the menu.
    bios_task_wdt_relax_idle(true);

    // The caller runs in the BIOS task; apps run in a separate task to avoid stack overflows.
    s_app_waiter_task = xTaskGetCurrentTaskHandle();
    ensure_guardian_started();

    app_task_ctx_t *ctx = (app_task_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx) {
        ESP_LOGE(TAG, "No memory to start app task");
        s_app_waiter_task = NULL;
        return;
    }
    ctx->fn = (app_entry_fn_t)entry;
    ctx->api = api;

    // Give apps a larger stack than the default main task.
    // FATFS/newlib/SPI SD paths are fairly stack-hungry on ESP-IDF.
    // Give apps more headroom so the first file access doesn't corrupt the task stack.
    TaskHandle_t th = NULL;
#if CONFIG_FREERTOS_UNICORE
    BaseType_t ok = xTaskCreate(app_task, "bios_app", BIOS_APP_STACK_BYTES, ctx, tskIDLE_PRIORITY + 3, &th);
#else
    // Single-core behavior even on multicore chips: keep BIOS + apps on CPU0.
    BaseType_t ok = xTaskCreatePinnedToCore(app_task, "bios_app", BIOS_APP_STACK_BYTES, ctx, tskIDLE_PRIORITY + 3, &th, 0);
#endif
    if (ok != pdPASS || !th) {
        ESP_LOGE(TAG, "Failed to start app task (wanted %u byte stack): free_internal=%u largest_free_block=%u",
                 (unsigned)BIOS_APP_STACK_BYTES,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        free(ctx);
        s_app_waiter_task = NULL;
        return;
    }

    (void)elf_path;
    s_app_task = th;
    s_app_last_touch_ms = bios_now_ms();

    // Wait until the app returns, or requests a relaunch via `select_game()`.
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    s_app_task = NULL;
    s_app_waiter_task = NULL;

    // The app's last gfx_present() (e.g. a "GAME OVER" frame) is async: it only hands the frame
    // to the display task and returns immediately, so the app can exit before that frame has
    // actually been flushed over SPI. The caller (bios_main_loop -> bios_prepare_for_app) issues
    // its own SPI transaction right after this returns (clearing the screen for the next app);
    // without waiting here, that can race the display task's still-in-flight transaction on the
    // same shared SPI device and trip the spi_ll_get_running_cmd(hw)==0 assert.
    esp_err_t wait_ret = bios_display_wait_idle(2000);
    if (wait_ret != ESP_OK) {
        ESP_LOGW(TAG, "bios_display_wait_idle timed out after app exit (0x%x) -- display task may still be mid-flush", wait_ret);
    }

    bios_task_wdt_relax_idle(false);
}


static void bios_prepare_for_app(void)
{
    // Ensure any assets from the previous app are gone before we reuse the PSRAM window.
    // If the display task is still consuming the last frame, assets can be temporarily "busy".
    const uint32_t start_ms = bios_now_ms();
    while (1) {
        esp_err_t r = bios_assets_reset();
        if (r == ESP_OK) break;
        if (bios_now_ms() - start_ms > 250) break;
        vTaskDelay(1);
    }

    (void)bios_display_reset_state(0x0000);
    (void)bios_display_flush_blocking();
    // No settling delay here anymore: timing-based mitigations at this handoff (5ms, 100ms,
    // 400ms) were tried and abandoned -- a bigger delay made the shared-bus assert crash *easier*
    // to reproduce on rapid app launch/exit cycling, not harder, which rules out a pure timing
    // margin explanation. The real fix is bios_spi_bus_lock() (see its comment in sd_card.c):
    // structural mutual exclusion between display and SD SPI activity, enforced by the scheduler.
}

static bool bios_button_pressed_now(const char *name)
{
    const int idx = bios_find_button_index(name);
    if (idx < 0) return false;
    if (!s_input_task) return bios_button_sample_pressed(idx);
    return (s_button_state_bits & (1u << idx)) != 0;
}

static bool bios_find_logo_path(char *out_path, size_t out_path_size)
{
    if (!out_path || out_path_size == 0) return false;

    static const char *const candidates[] = {
        "/sd/LOGO.EIMG",
        "/sd/LOGO.eimg",
        "/sd/logo.eimg",
        "/sd/BOOTLOGO.EIMG",
        "/sd/bootlogo.eimg",
    };

    for (size_t i = 0; i < (sizeof(candidates) / sizeof(candidates[0])); i++) {
        bool exists = false;
        bool is_dir = false;
        if (bios_sd_path_info(candidates[i], &exists, &is_dir, NULL) == ESP_OK && exists && !is_dir) {
            int n = snprintf(out_path, out_path_size, "%s", candidates[i]);
            if (n > 0 && n < (int)out_path_size) return true;
        }
    }

    return false;
}

static void bios_run_logo_intro(const bios_api_t *api)
{
    if (!api) return;

    char logo_path[64];
    if (bios_sdcard_acquire() != ESP_OK) {
        (void)api->gfx_backlight(100);
        return;
    }

    const bool have_logo = bios_find_logo_path(logo_path, sizeof(logo_path));
    bios_sdcard_release();
    if (!have_logo) {
        (void)api->gfx_backlight(100);
        return;
    }

    const int logo_id = bios_assets_load_eimg_from_path(logo_path);
    if (logo_id <= 0) {
        (void)api->gfx_backlight(100);
        return;
    }

    int screen_w = 0, screen_h = 0;
    int logo_w = 0, logo_h = 0;
    if (api->gfx_size(&screen_w, &screen_h) != 0 ||
        bios_assets_get_eimg_size(logo_id, &logo_w, &logo_h) != ESP_OK ||
        screen_w <= 0 || screen_h <= 0 || logo_w <= 0 || logo_h <= 0) {
        (void)bios_assets_unload(logo_id);
        (void)api->gfx_backlight(100);
        return;
    }

    

    (void)api->gfx_backlight(0);
    (void)api->gfx_clear(0x0000);
    (void)api->gfx_draw_image(0,0, logo_id);
    (void)api->gfx_present();
    (void)bios_display_wait_idle(2000);

    bool skipped = false;
    for (int percent = 0; percent <= 100; percent += 2) {
        if (bios_button_pressed_now("btn_back")) {
            skipped = true;
            break;
        }
        (void)api->gfx_backlight(percent);
        (void)api->sleep_ms(10);
    }

    if (!skipped) {
        (void)api->sleep_ms(150);
    }

    (void)api->gfx_backlight(100);
    (void)api->gfx_clear(0x0000);
    (void)api->gfx_present();
    (void)bios_display_wait_idle(2000);
    (void)bios_assets_unload(logo_id);
    (void)bios_assets_reset();
}

/* API */

static int api_read_scoped_variants(const char *rel_path, uint8_t **out_data, size_t *out_size, const char *const *bases, size_t base_count);
static int api_resolve_scoped_path(const char *rel_path, char *out_path, size_t out_path_size, const char *const *bases, size_t base_count);

static const char *api_maybe_map_game_iram_str(const char *s)
{
    uintptr_t addr = (uintptr_t)s;
    if (addr >= 0x40370000u && addr < 0x40400000u) {
        return (const char *)MAP_IRAM_TO_DRAM(addr);
    }
    return s;
}

static void api_print(const char* text)
{
    bios_app_touch();
    text = api_maybe_map_game_iram_str(text);
    ESP_LOGI("GAME", "%s", text);
}

static void api_print_int(int value)
{
    bios_app_touch();
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", value);
    ESP_LOGI("GAME", "%s", buf);
}

static int api_int_to_string(int value, char *buffer, size_t buffer_size)
{
    bios_app_touch();
    if (!buffer || buffer_size == 0) return (int)ESP_ERR_INVALID_ARG;

    char tmp[12];
    size_t len = 0;
    const bool negative = value < 0;
    uint32_t n = negative ? (uint32_t)(-(int64_t)value) : (uint32_t)value;

    do {
        tmp[len++] = (char)('0' + (n % 10u));
        n /= 10u;
    } while (n != 0 && len < sizeof(tmp));

    const size_t total = len + (negative ? 1u : 0u);
    if (total + 1u > buffer_size) {
        buffer[0] = 0;
        return (int)ESP_ERR_INVALID_SIZE;
    }

    size_t out = 0;
    if (negative) buffer[out++] = '-';
    while (len > 0) {
        buffer[out++] = tmp[--len];
    }
    buffer[out] = 0;
    return (int)out;
}

static uint32_t api_rng_random32(void)
{
    bios_app_touch();
    // esp_random() reads the hardware RNG directly -- no Wi-Fi/BT needed. It self-paces with a
    // short busy-wait (bounded to roughly 15-75kHz depending on chip) so entropy has refilled
    // between reads; worst case that's tens of microseconds, negligible next to a frame budget.
    // Without Wi-Fi/BT enabled the entropy source falls back to internal analog noise, which
    // isn't cryptographic-grade but is fine for game RNG.
    return esp_random();
}

static int api_rng_range(int min_inclusive, int max_inclusive)
{
    bios_app_touch();
    if (max_inclusive < min_inclusive) {
        const int t = min_inclusive;
        min_inclusive = max_inclusive;
        max_inclusive = t;
    }
    const uint32_t span = (uint32_t)max_inclusive - (uint32_t)min_inclusive + 1u;
    if (span == 0u) return min_inclusive; // full uint32_t range requested; esp_random() already covers it
    return min_inclusive + (int)(esp_random() % span);
}

static void api_sleep_ms(uint32_t ms)
{
    bios_app_touch();

    // Keep the app watchdog alive even for long sleeps.
    const uint32_t chunk_ms = 250;
    while (ms > 0) {
        uint32_t d = (ms > chunk_ms) ? chunk_ms : ms;
        vTaskDelay(pdMS_TO_TICKS(d));
        bios_app_touch();
        ms -= d;
    }
}

static uint32_t api_ticks_ms(void)
{
    bios_app_touch();
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool api_button_pressed(const char *name)
{
    bios_app_touch();
    name = api_maybe_map_game_iram_str(name);
    const int idx = bios_find_button_index(name);
    if (idx < 0) return false;
    if (!s_input_task) return bios_button_sample_pressed(idx);
    return (s_button_state_bits & (1u << idx)) != 0;
}

static int api_gfx_size(int *out_w, int *out_h)
{
    bios_app_touch();
    esp_err_t ret = bios_display_get_size(out_w, out_h);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_clear(uint16_t rgb565)
{
    bios_app_touch();
    esp_err_t ret = bios_display_clear(rgb565);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_fill_rect(int x, int y, int w, int h, uint16_t rgb565)
{
    bios_app_touch();
    esp_err_t ret = bios_display_fill_rect(x, y, w, h, rgb565);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_fill_circle(int cx, int cy, int radius, uint16_t rgb565)
{
    bios_app_touch();
    esp_err_t ret = bios_display_fill_circle(cx, cy, radius, rgb565);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_draw_circle(int cx, int cy, int radius, uint16_t rgb565)
{
    bios_app_touch();
    esp_err_t ret = bios_display_draw_circle(cx, cy, radius, rgb565);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_pixel(int x, int y, uint16_t rgb565)
{
    bios_app_touch();
    esp_err_t ret = bios_display_fill_rect(x, y, 1, 1, rgb565);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_draw_image(int x, int y, int asset_id)
{
    bios_app_touch();
    esp_err_t ret = bios_display_draw_image(x, y, asset_id);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_present(void)
{
    bios_app_touch();
    esp_err_t ret = bios_display_present();
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_backlight(int percent)
{
    bios_app_touch();
    bios_display_set_backlight_percent(percent);
    return 0;
}

static int api_gfx_draw_text(int x, int y, const char *text, uint16_t color)
{
    bios_app_touch();
    text = api_maybe_map_game_iram_str(text);
    esp_err_t ret = bios_display_draw_text(x, y, text, color);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_draw_text_scaled(int x, int y, const char *text, uint16_t color, int scale)
{
    bios_app_touch();
    text = api_maybe_map_game_iram_str(text);
    esp_err_t ret = bios_display_draw_text_scaled(x, y, text, color, scale);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_gfx_text_width(const char *text)
{
    bios_app_touch();
    text = api_maybe_map_game_iram_str(text);
    return bios_display_text_width(text);
}

static int api_gfx_text_height(void)
{
    bios_app_touch();
    return bios_display_text_height();
}

static int api_asset_load_self(const char *rel_path)
{
    bios_app_touch();

    static const char *const bases[] = {
        "/sd/games",
        "/sd/GAMES",
        "/sd/Games",
    };

    ESP_LOGI(TAG, "asset_load_self: app=%s rel=%s", s_current_app_name[0] ? s_current_app_name : "?", rel_path ? api_maybe_map_game_iram_str(rel_path) : "(null)");
    char path[256];
    int r = api_resolve_scoped_path(rel_path, path, sizeof(path), bases, sizeof(bases) / sizeof(bases[0]));
    if (r != 0) {
        ESP_LOGE(TAG, "asset_load_self: resolve failed err=%d", r);
        return r;
    }
    const int id = bios_assets_load_eimg_from_path(path);
    ESP_LOGI(TAG, "asset_load_self: bake result=%d", id);
    return id;
}

static int api_asset_load_data(const char *rel_path)
{
    bios_app_touch();

    static const char *const bases[] = {
        "/sd/assets",
        "/sd/ASSETS",
        "/sd/Assets",
    };

    ESP_LOGI(TAG, "asset_load_data: app=%s rel=%s", s_current_app_name[0] ? s_current_app_name : "?", rel_path ? api_maybe_map_game_iram_str(rel_path) : "(null)");
    char path[256];
    int r = api_resolve_scoped_path(rel_path, path, sizeof(path), bases, sizeof(bases) / sizeof(bases[0]));
    if (r != 0) {
        ESP_LOGE(TAG, "asset_load_data: resolve failed err=%d", r);
        return r;
    }
    const int id = bios_assets_load_eimg_from_path(path);
    ESP_LOGI(TAG, "asset_load_data: bake result=%d", id);
    return id;
}

static int api_asset_unload(int asset_id)
{
    bios_app_touch();
    esp_err_t ret = bios_assets_unload(asset_id);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_asset_defragment(void)
{
    bios_app_touch();
    esp_err_t ret = bios_assets_defragment();
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_asset_pool_layout(int32_t *buffer, size_t buffer_size)
{
    bios_app_touch();
    return bios_assets_get_pool_layout(buffer, buffer_size);
}

static bool normalize_rel_path(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = 0;
    if (!in) return false;

    // Copy while converting '\' -> '/'.
    size_t n = 0;
    for (size_t i = 0; in[i] != 0; i++) {
        if (n + 1 >= out_sz) return false;
        char c = in[i];
        if (c == '\\') c = '/';
        out[n++] = c;
    }
    out[n] = 0;

    // Trim leading slashes.
    while (out[0] == '/') memmove(out, out + 1, strlen(out));

    // Trim leading "./" (can be repeated).
    while (out[0] == '.' && out[1] == '/') memmove(out, out + 2, strlen(out + 2) + 1);

    if (out[0] == 0) return false;
    if (strchr(out, ':') != NULL) return false;

    // Reject ".." path segments (basic safety).
    const char *p = out;
    while (*p) {
        // start of segment
        const char *seg = p;
        const char *slash = strchr(seg, '/');
        size_t seg_len = slash ? (size_t)(slash - seg) : strlen(seg);
        if (seg_len == 2 && seg[0] == '.' && seg[1] == '.') return false;
        if (!slash) break;
        p = slash + 1;
    }

    return true;
}

static int api_resolve_scoped_path(const char *rel_path, char *out_path, size_t out_path_size, const char *const *bases, size_t base_count)
{
    if (!out_path || out_path_size == 0) return (int)ESP_ERR_INVALID_ARG;
    out_path[0] = 0;

    rel_path = api_maybe_map_game_iram_str(rel_path);

    char norm_rel[192];
    if (!normalize_rel_path(rel_path, norm_rel, sizeof(norm_rel))) return (int)ESP_ERR_INVALID_ARG;

    if (s_current_app_name[0] == 0) {
        ESP_LOGE(TAG, "resolve_*: unknown app name (not launched from SD?)");
        return (int)ESP_ERR_INVALID_STATE;
    }

    size_t name_len = strlen(s_current_app_name);
    if (name_len > 0) {
        if (strncasecmp(norm_rel, s_current_app_name, name_len) == 0 && norm_rel[name_len] == '/') {
            memmove(norm_rel, norm_rel + name_len + 1, strlen(norm_rel + name_len + 1) + 1);
        }
    }

    for (size_t i = 0; i < base_count; i++) {
        const char *base = bases[i];
        if (!base || !base[0]) continue;
        int n = snprintf(out_path, out_path_size, "%s/%s/%s", base, s_current_app_name, norm_rel);
        if (n <= 0 || n >= (int)out_path_size) continue;
        ESP_LOGI(TAG, "resolve_*: trying %s", out_path);
        bool exists = false;
        bool is_dir = false;
        if (bios_sd_path_info(out_path, &exists, &is_dir, NULL) == ESP_OK && exists && !is_dir) return 0;
    }

    out_path[0] = 0;
    return -(int)ESP_ERR_NOT_FOUND;
}

static esp_err_t read_file_into_path(const char *path, void *buffer, size_t buffer_size, size_t *inout_size)
{
    if (!path || !path[0] || !buffer || buffer_size == 0) return ESP_ERR_INVALID_ARG;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    bios_sd_file_t f;
    if (bios_sd_open_readonly(path, &f) != ESP_OK) {
        bios_sdcard_release();
        return ESP_ERR_NOT_FOUND;
    }

    size_t sz = 0;
    if (bios_sd_file_size(&f, &sz) != ESP_OK) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_FAIL;
    }

    if (inout_size) *inout_size = sz;

    if (sz > buffer_size) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_ERR_INVALID_SIZE;
    }

    if (bios_sd_file_seek(&f, 0) != ESP_OK) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_FAIL;
    }

    size_t n = 0;
    while (n < sz) {
        size_t chunk = sz - n;
        if (chunk > 4096) chunk = 4096;
        size_t got = 0;
        if (bios_sd_file_read(&f, (uint8_t *)buffer + n, chunk, &got) != ESP_OK || got == 0) break;
        n += got;
        bios_app_touch();
    }
    bios_sd_file_close(&f);
    bios_sdcard_release();

    if (n != sz) return ESP_FAIL;

    // Convenience: null-terminate if there is room (useful for text files).
    if (sz < buffer_size) {
        ((uint8_t *)buffer)[sz] = 0;
    }

    if (inout_size) *inout_size = sz;
    return ESP_OK;
}

static int api_read_scoped_variants(const char *rel_path, uint8_t **out_data, size_t *out_size, const char *const *bases, size_t base_count)
{
    if (!out_data) return (int)ESP_ERR_INVALID_ARG;
    *out_data = NULL;
    if (out_size) *out_size = 0;

    rel_path = api_maybe_map_game_iram_str(rel_path);

    char norm_rel[192];
    if (!normalize_rel_path(rel_path, norm_rel, sizeof(norm_rel))) return (int)ESP_ERR_INVALID_ARG;

    if (s_current_app_name[0] == 0) {
        ESP_LOGE(TAG, "read_*: unknown app name (not launched from SD?)");
        return (int)ESP_ERR_INVALID_STATE;
    }

    
    size_t name_len = strlen(s_current_app_name);
    if (name_len > 0) {
        if (strncasecmp(norm_rel, s_current_app_name, name_len) == 0 && norm_rel[name_len] == '/') {
            memmove(norm_rel, norm_rel + name_len + 1, strlen(norm_rel + name_len + 1) + 1);
        }
    }

    char path[256];
    for (size_t i = 0; i < base_count; i++) {
        const char *base = bases[i];
        if (!base || !base[0]) continue;
        int n = snprintf(path, sizeof(path), "%s/%s/%s", base, s_current_app_name, norm_rel);
        if (n <= 0 || n >= (int)sizeof(path)) continue;

        char *data = NULL;
        size_t sz = 0;
        ESP_LOGI(TAG, "read_*: trying %s", path);
        esp_err_t ret = bios_sd_read(path, 0, &data, &sz);
        if (ret == ESP_OK) {
            *out_data = (uint8_t *)data;
            if (out_size) *out_size = sz;
            return 0;
        }
        if (ret != ESP_ERR_NOT_FOUND) {
            return (int)ret;
        }
    }

    return (int)ESP_ERR_NOT_FOUND;
}

static int api_read_scoped_variants_into(const char *rel_path, void *buffer, size_t buffer_size, const char *const *bases, size_t base_count)
{
    if (!buffer || buffer_size == 0) return (int)ESP_ERR_INVALID_ARG;

    rel_path = api_maybe_map_game_iram_str(rel_path);

    char norm_rel[192];
    if (!normalize_rel_path(rel_path, norm_rel, sizeof(norm_rel))) return (int)ESP_ERR_INVALID_ARG;

    if (s_current_app_name[0] == 0) {
        ESP_LOGE(TAG, "read_*: unknown app name (not launched from SD?)");
        return (int)ESP_ERR_INVALID_STATE;
    }

    // Allow beginners to pass "<APPNAME>/file.bin" by stripping the redundant prefix.
    size_t name_len = strlen(s_current_app_name);
    if (name_len > 0) {
        if (strncasecmp(norm_rel, s_current_app_name, name_len) == 0 && norm_rel[name_len] == '/') {
            memmove(norm_rel, norm_rel + name_len + 1, strlen(norm_rel + name_len + 1) + 1);
        }
    }

    char path[256];
    for (size_t i = 0; i < base_count; i++) {
        const char *base = bases[i];
        if (!base || !base[0]) continue;
        int n = snprintf(path, sizeof(path), "%s/%s/%s", base, s_current_app_name, norm_rel);
        if (n <= 0 || n >= (int)sizeof(path)) continue;

        size_t sz = 0;
        esp_err_t ret = read_file_into_path(path, buffer, buffer_size, &sz);
        if (ret == ESP_OK) return 0;
        if (ret != ESP_ERR_NOT_FOUND) return (int)ret;
    }

    return (int)ESP_ERR_NOT_FOUND;
}

static int api_read_self(const char *rel_path, void *buffer, size_t buffer_size)
{
    bios_app_touch();
    static const char *const bases[] = {
        "/sd/games",
        "/sd/GAMES",
        "/sd/Games",
    };

    // Backward compatible mode:
    // older games call: read_self(path, &ptr, &size)
    if (((uintptr_t)buffer_size) >= 0x10000000u) {
        uint8_t **out_data = (uint8_t **)buffer;
        size_t *out_size = (size_t *)(uintptr_t)buffer_size;
        return api_read_scoped_variants(rel_path, out_data, out_size, bases, sizeof(bases) / sizeof(bases[0]));
    }

    return api_read_scoped_variants_into(rel_path, buffer, buffer_size, bases, sizeof(bases) / sizeof(bases[0]));
}

static int api_read_data(const char *rel_path, void *buffer, size_t buffer_size)
{
    bios_app_touch();
    static const char *const bases[] = {
        "/sd/assets",
        "/sd/ASSETS",
        "/sd/Assets",
    };

    // Backward compatible mode:
    // older games call: read_data(path, &ptr, &size)
    if (((uintptr_t)buffer_size) >= 0x10000000u) {
        uint8_t **out_data = (uint8_t **)buffer;
        size_t *out_size = (size_t *)(uintptr_t)buffer_size;
        return api_read_scoped_variants(rel_path, out_data, out_size, bases, sizeof(bases) / sizeof(bases[0]));
    }

    return api_read_scoped_variants_into(rel_path, buffer, buffer_size, bases, sizeof(bases) / sizeof(bases[0]));
}

static bool normalize_rel_dir(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = 0;
    if (!in || !in[0]) return true; // empty => root

    if (!normalize_rel_path(in, out, out_sz)) return false;
    // After trimming, allow empty => root
    return true;
}

static esp_err_t list_dir_text(const char *dir_path, char **out_text, size_t *out_size)
{
    if (!dir_path || !dir_path[0] || !out_text) return ESP_ERR_INVALID_ARG;
    *out_text = NULL;
    if (out_size) *out_size = 0;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    bios_sd_dir_t dir;
    if (bios_sd_dir_open(dir_path, &dir) != ESP_OK) {
        bios_sdcard_release();
        return ESP_ERR_NOT_FOUND;
    }

    size_t cap = 256;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        bios_sd_dir_close(&dir);
        bios_sdcard_release();
        return ESP_ERR_NO_MEM;
    }
    buf[0] = 0;

    bios_sd_dirent_t entry;
    bool end = false;
    while (bios_sd_dir_read(&dir, &entry, &end) == ESP_OK && !end) {
        if (!entry.fname[0] || entry.fname[0] == '.') continue;

        const size_t name_len = strlen(entry.fname);
        const size_t need = name_len + 1; // + '\n'

        if (len + need + 1 > cap) {
            size_t new_cap = cap * 2;
            while (len + need + 1 > new_cap) new_cap *= 2;
            char *nb = (char *)malloc(new_cap);
            if (!nb) {
                free(buf);
                bios_sd_dir_close(&dir);
                bios_sdcard_release();
                return ESP_ERR_NO_MEM;
            }
            memcpy(nb, buf, len);
            nb[len] = 0;
            free(buf);
            buf = nb;
            cap = new_cap;
        }

        memcpy(buf + len, entry.fname, name_len);
        len += name_len;
        buf[len++] = '\n';
        buf[len] = 0;
    }

    bios_sd_dir_close(&dir);
    bios_sdcard_release();

    *out_text = buf;
    if (out_size) *out_size = len;
    return ESP_OK;
}

static esp_err_t list_dir_into(const char *dir_path, char *buffer, size_t buffer_size)
{
    if (!dir_path || !dir_path[0] || !buffer || buffer_size == 0) return ESP_ERR_INVALID_ARG;
    buffer[0] = 0;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;

    bios_sd_dir_t dir;
    if (bios_sd_dir_open(dir_path, &dir) != ESP_OK) {
        bios_sdcard_release();
        return ESP_ERR_NOT_FOUND;
    }

    size_t len = 0;
    bios_sd_dirent_t entry;
    bool end = false;
    while (bios_sd_dir_read(&dir, &entry, &end) == ESP_OK && !end) {
        if (!entry.fname[0] || entry.fname[0] == '.') continue;
        bios_app_touch();

        const size_t name_len = strlen(entry.fname);
        const size_t need = name_len + 1; // + '\n'
        if (len + need + 1 > buffer_size) {
            // keep partial list, but signal buffer too small
            buffer[(buffer_size > 0) ? (buffer_size - 1) : 0] = 0;
            bios_sd_dir_close(&dir);
            bios_sdcard_release();
            return ESP_ERR_INVALID_SIZE;
        }

        memcpy(buffer + len, entry.fname, name_len);
        len += name_len;
        buffer[len++] = '\n';
        buffer[len] = 0;
    }

    bios_sd_dir_close(&dir);
    bios_sdcard_release();
    return ESP_OK;
}

static int api_list_scoped_variants(const char *rel_dir, char **out_text, size_t *out_size, const char *const *bases, size_t base_count)
{
    if (!out_text) return (int)ESP_ERR_INVALID_ARG;
    *out_text = NULL;
    if (out_size) *out_size = 0;

    rel_dir = api_maybe_map_game_iram_str(rel_dir);

    char norm_dir[192];
    if (!normalize_rel_dir(rel_dir, norm_dir, sizeof(norm_dir))) return (int)ESP_ERR_INVALID_ARG;

    if (s_current_app_name[0] == 0) {
        ESP_LOGE(TAG, "list_*: unknown app name (not launched from SD?)");
        return (int)ESP_ERR_INVALID_STATE;
    }

    // Allow "<APPNAME>/..." prefix.
    size_t name_len = strlen(s_current_app_name);
    if (name_len > 0 && norm_dir[0] != 0) {
        if (strncasecmp(norm_dir, s_current_app_name, name_len) == 0 && norm_dir[name_len] == '/') {
            memmove(norm_dir, norm_dir + name_len + 1, strlen(norm_dir + name_len + 1) + 1);
        }
    }

    char dir_path[256];
    for (size_t i = 0; i < base_count; i++) {
        const char *base = bases[i];
        if (!base || !base[0]) continue;

        int n = 0;
        if (norm_dir[0] == 0) {
            n = snprintf(dir_path, sizeof(dir_path), "%s/%s", base, s_current_app_name);
        } else {
            n = snprintf(dir_path, sizeof(dir_path), "%s/%s/%s", base, s_current_app_name, norm_dir);
        }
        if (n <= 0 || n >= (int)sizeof(dir_path)) continue;

        char *text = NULL;
        size_t sz = 0;
        esp_err_t ret = list_dir_text(dir_path, &text, &sz);
        if (ret == ESP_OK) {
            *out_text = text;
            if (out_size) *out_size = sz;
            return 0;
        }
        if (ret != ESP_ERR_NOT_FOUND) {
            return (int)ret;
        }
    }

    return (int)ESP_ERR_NOT_FOUND;
}

static int api_list_scoped_variants_into(const char *rel_dir, char *buffer, size_t buffer_size, const char *const *bases, size_t base_count)
{
    if (!buffer || buffer_size == 0) return (int)ESP_ERR_INVALID_ARG;
    buffer[0] = 0;

    rel_dir = api_maybe_map_game_iram_str(rel_dir);

    char norm_dir[192];
    if (!normalize_rel_dir(rel_dir, norm_dir, sizeof(norm_dir))) return (int)ESP_ERR_INVALID_ARG;

    if (s_current_app_name[0] == 0) {
        ESP_LOGE(TAG, "list_*: unknown app name (not launched from SD?)");
        return (int)ESP_ERR_INVALID_STATE;
    }

    // Allow "<APPNAME>/..." prefix.
    size_t name_len = strlen(s_current_app_name);
    if (name_len > 0 && norm_dir[0] != 0) {
        if (strncasecmp(norm_dir, s_current_app_name, name_len) == 0 && norm_dir[name_len] == '/') {
            memmove(norm_dir, norm_dir + name_len + 1, strlen(norm_dir + name_len + 1) + 1);
        }
    }

    char dir_path[256];
    for (size_t i = 0; i < base_count; i++) {
        const char *base = bases[i];
        if (!base || !base[0]) continue;

        int n = 0;
        if (norm_dir[0] == 0) {
            n = snprintf(dir_path, sizeof(dir_path), "%s/%s", base, s_current_app_name);
        } else {
            n = snprintf(dir_path, sizeof(dir_path), "%s/%s/%s", base, s_current_app_name, norm_dir);
        }
        if (n <= 0 || n >= (int)sizeof(dir_path)) continue;

        esp_err_t ret = list_dir_into(dir_path, buffer, buffer_size);
        if (ret == ESP_OK) return 0;
        if (ret != ESP_ERR_NOT_FOUND) return (int)ret;
    }

    return (int)ESP_ERR_NOT_FOUND;
}

static int api_list_self(const char *rel_dir, char *buffer, size_t buffer_size)
{
    bios_app_touch();
    static const char *const bases[] = {
        "/sd/games",
        "/sd/GAMES",
        "/sd/Games",
    };

    // Backward compatible mode:
    // older games call: list_self(dir, &ptr, &size)
    if (((uintptr_t)buffer_size) >= 0x10000000u) {
        char **out_text = (char **)buffer;
        size_t *out_size = (size_t *)(uintptr_t)buffer_size;
        return api_list_scoped_variants(rel_dir, out_text, out_size, bases, sizeof(bases) / sizeof(bases[0]));
    }

    return api_list_scoped_variants_into(rel_dir, buffer, buffer_size, bases, sizeof(bases) / sizeof(bases[0]));
}

static int api_list_data(const char *rel_dir, char *buffer, size_t buffer_size)
{
    bios_app_touch();
    static const char *const bases[] = {
        "/sd/assets",
        "/sd/ASSETS",
        "/sd/Assets",
    };

    // Backward compatible mode:
    // older games call: list_data(dir, &ptr, &size)
    if (((uintptr_t)buffer_size) >= 0x10000000u) {
        char **out_text = (char **)buffer;
        size_t *out_size = (size_t *)(uintptr_t)buffer_size;
        return api_list_scoped_variants(rel_dir, out_text, out_size, bases, sizeof(bases) / sizeof(bases[0]));
    }

    return api_list_scoped_variants_into(rel_dir, buffer, buffer_size, bases, sizeof(bases) / sizeof(bases[0]));
}

static int api_list_games(char *buffer, size_t buffer_size)
{
    bios_app_touch();
    if (!buffer || buffer_size == 0) return (int)ESP_ERR_INVALID_ARG;
    buffer[0] = 0;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return (int)ret;

    static const char *const roots[] = {
        "/sd/GAMES",
        "/sd/Games",
        "/sd/games",
    };

    const char *root = NULL;
    bios_sd_dir_t dir;
    bool dir_ok = false;
    for (size_t i = 0; i < (sizeof(roots) / sizeof(roots[0])); i++) {
        if (bios_sd_dir_open(roots[i], &dir) == ESP_OK) {
            dir_ok = true;
            root = roots[i];
            break;
        }
    }

    if (!dir_ok) {
        bios_sdcard_release();
        return (int)ESP_ERR_NOT_FOUND;
    }

    size_t len = 0;
    bios_sd_dirent_t entry;
    bool end = false;
    while (bios_sd_dir_read(&dir, &entry, &end) == ESP_OK && !end) {
        if (!entry.fname[0] || entry.fname[0] == '.') continue;

        char full[256];
        int n = snprintf(full, sizeof(full), "%s/%s", root, entry.fname);
        if (n <= 0 || n >= (int)sizeof(full)) continue;

        bool exists = false;
        bool is_dir = false;
        if (bios_sd_path_info(full, &exists, &is_dir, NULL) != ESP_OK || !exists || !is_dir) continue;

        const size_t name_len = strlen(entry.fname);
        const size_t need = name_len + 1; // + '\n'
        if (len + need + 1 > buffer_size) {
            buffer[(buffer_size > 0) ? (buffer_size - 1) : 0] = 0;
            bios_sd_dir_close(&dir);
            bios_sdcard_release();
            return (int)ESP_ERR_INVALID_SIZE;
        }

        memcpy(buffer + len, entry.fname, name_len);
        len += name_len;
        buffer[len++] = '\n';
        buffer[len] = 0;
    }

    bios_sd_dir_close(&dir);
    bios_sdcard_release();
    return 0;
}

static bool has_ext_ci(const char* name, const char* ext)
{
    if (!name || !ext) return false;
    size_t name_len = strlen(name);
    size_t ext_len = strlen(ext);
    if (name_len < ext_len) return false;
    return strcasecmp(name + (name_len - ext_len), ext) == 0;
}

static bool resolve_game_elf_in_sd_folder(const char *game_name, char *out_path, size_t out_path_size)
{
    if (!game_name || !game_name[0] || !out_path || out_path_size == 0) return false;
    out_path[0] = 0;

    // Reject path-like inputs.
    if (strchr(game_name, '/') || strchr(game_name, '\\')) return false;

    char name[128];
    int nn = snprintf(name, sizeof(name), "%s", game_name);
    if (nn <= 0 || nn >= (int)sizeof(name)) return false;
    if (has_ext_ci(name, ".elf")) {
        name[strlen(name) - 4] = 0;
        if (!name[0]) return false;
    }

    char dir_path[256];
    int nd = snprintf(dir_path, sizeof(dir_path), "/sd/GAMES/%s", name);
    if (nd <= 0 || nd >= (int)sizeof(dir_path)) return false;

    // Preferred: /sd/GAMES/<name>/<name>.ELF
    int n1 = snprintf(out_path, out_path_size, "%s/%s.ELF", dir_path, name);
    if (n1 > 0 && n1 < (int)out_path_size) {
        bool exists = false, is_dir = false;
        if (bios_sd_path_info(out_path, &exists, &is_dir, NULL) == ESP_OK && exists && !is_dir) return true;
    }
    // Fallback: /sd/GAMES/<name>/<name>.elf
    int n2 = snprintf(out_path, out_path_size, "%s/%s.elf", dir_path, name);
    if (n2 > 0 && n2 < (int)out_path_size) {
        bool exists = false, is_dir = false;
        if (bios_sd_path_info(out_path, &exists, &is_dir, NULL) == ESP_OK && exists && !is_dir) return true;
    }

    // Final fallback: first .elf in the folder.
    bios_sd_dir_t dir;
    if (bios_sd_dir_open(dir_path, &dir) != ESP_OK) return false;

    bool ok = false;
    bios_sd_dirent_t entry;
    bool end = false;
    while (bios_sd_dir_read(&dir, &entry, &end) == ESP_OK && !end) {
        if (!entry.fname[0] || entry.fname[0] == '.') continue;
        if (!has_ext_ci(entry.fname, ".elf")) continue;

        int n = snprintf(out_path, out_path_size, "%s/%s", dir_path, entry.fname);
        if (n <= 0 || n >= (int)out_path_size) continue;

        bool exists = false, is_dir = false;
        if (bios_sd_path_info(out_path, &exists, &is_dir, NULL) == ESP_OK && exists && !is_dir) {
            ok = true;
            break;
        }
    }

    bios_sd_dir_close(&dir);
    return ok;
}

static int api_install_game(const char* elf_path)
{
    bios_app_touch();
    elf_path = api_maybe_map_game_iram_str(elf_path);

    if (!elf_path || !elf_path[0]) {
        ESP_LOGE(TAG, "install_game: empty path");
        return -1;
    }

    // Sandbox: only accept game names, not absolute paths.
    if (elf_path[0] == '/' || strchr(elf_path, '/') || strchr(elf_path, '\\')) {
        ESP_LOGE(TAG, "install_game: expected a game name, not a path");
        return -1;
    }

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return (int)ret;

    char elf_full[256];
    if (!resolve_game_elf_in_sd_folder(elf_path, elf_full, sizeof(elf_full))) {
        bios_sdcard_release();
        ESP_LOGE(TAG, "install_game: game not found");
        return (int)ESP_ERR_NOT_FOUND;
    }

    ret = bios_game_install_elf_to_ota1_from_sd(elf_full);
    bios_sdcard_release();
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_start_installed_game(void)
{
    bios_app_touch();
    const bios_api_t* api = bios_get_api();
    esp_err_t ret = bios_game_load_installed_elf_from_ota1(api);
    return (ret == ESP_OK) ? 0 : (int)ret;
}

static int api_select_game(const char *game_path)
{
    bios_app_touch();
    game_path = api_maybe_map_game_iram_str(game_path);

    if (!game_path || !game_path[0]) {
        s_launch_req = LAUNCH_REQ_AUTO_GAMES;
        s_launch_path[0] = 0;
    } else {
        // Sandbox: only accept game names (no absolute paths).
        if (game_path[0] == '/' || strchr(game_path, '/') || strchr(game_path, '\\')) {
            ESP_LOGE(TAG, "select_game: expected a game name, not a path");
            return -1;
        }

        // Beginner-friendly mode: `select_game("MyGame")` loads `/sd/GAMES/MyGame/<MyGame>.elf`
        // (or the first `.elf` inside the folder).
        char name[128];
        int n0 = snprintf(name, sizeof(name), "%s", game_path);
        if (n0 <= 0 || n0 >= (int)sizeof(name)) {
            ESP_LOGE(TAG, "select_game: name too long");
            return -1;
        }
        if (has_ext_ci(name, ".elf")) {
            name[strlen(name) - 4] = 0; // strip ".elf"
        }
        if (!name[0]) {
            ESP_LOGE(TAG, "select_game: empty name");
            return -1;
        }

        esp_err_t sd_ret = bios_sdcard_acquire();
        if (sd_ret != ESP_OK) {
            ESP_LOGE(TAG, "select_game: SD unavailable (err=0x%x)", sd_ret);
            return (int)sd_ret;
        }
        const bool resolved = resolve_game_elf_in_sd_folder(name, s_launch_path, sizeof(s_launch_path));
        bios_sdcard_release();
        if (!resolved) {
            ESP_LOGE(TAG, "select_game: game not found: %s", name);
            s_launch_path[0] = 0;
            return (int)ESP_ERR_NOT_FOUND;
        }
        s_launch_req = LAUNCH_REQ_PATH;
    }


    // If called from the BIOS launcher task, we can short-circuit the loop.
    if (s_launch_jmp_ready && xTaskGetCurrentTaskHandle() == s_bios_task) {
        longjmp(s_launch_jmp, 1);
    }

    // If called from an app task, notify the BIOS task and terminate this task for an immediate switch.
    if (s_app_waiter_task && xTaskGetCurrentTaskHandle() == s_app_task) {
        xTaskNotifyGive(s_app_waiter_task);
        s_app_task = NULL;
        vTaskDelete(NULL);
        while (1) { }
    }

    ESP_LOGE(TAG, "select_game called from unexpected context; restarting");
    esp_restart();
    while (1) { }
}

static const bios_api_t bios_api = {
    .print = api_print,
    .print_int = api_print_int,
    .sleep_ms = api_sleep_ms,
    .install_game = api_install_game,
    .start_installed_game = api_start_installed_game,
    .gfx_size = api_gfx_size,
    .gfx_clear = api_gfx_clear,
    .gfx_fill_rect = api_gfx_fill_rect,
    .gfx_fill_circle = api_gfx_fill_circle,
    .gfx_draw_circle = api_gfx_draw_circle,
    .gfx_pixel = api_gfx_pixel,
    .gfx_draw_image = api_gfx_draw_image,
    .gfx_present = api_gfx_present,
    .gfx_backlight = api_gfx_backlight,
    .ticks_ms = api_ticks_ms,
    .select_game = api_select_game,
    .gfx_draw_text = api_gfx_draw_text,
    .gfx_text_width = api_gfx_text_width,
    .gfx_text_height = api_gfx_text_height,
    .read_self = api_read_self,
    .read_data = api_read_data,
    .list_self = api_list_self,
    .list_data = api_list_data,
    .asset_load_self = api_asset_load_self,
    .asset_load_data = api_asset_load_data,
    .asset_unload = api_asset_unload,
    .list_games = api_list_games,
    .button_pressed = api_button_pressed,
    .gfx_draw_text_scaled = api_gfx_draw_text_scaled,
    .asset_defragment = api_asset_defragment,
    .asset_pool_layout = api_asset_pool_layout,
    .int_to_string = api_int_to_string,
    .rng_random32 = api_rng_random32,
    .rng_range = api_rng_range,
};

/* SD read functions
 - use: bios_sd_read(<path>, <mode>, <output data>, <output(file) size>)
 - modes: 
    0 - read file contents
    1 - read file name
*/


esp_err_t bios_sd_read(
    const char* path,
    int mode,
    char** out_data,
    size_t* out_size
){
    path = api_maybe_map_game_iram_str(path);
    if(!path || !out_data) return ESP_ERR_INVALID_ARG;

    *out_data = NULL;
    if(out_size) *out_size = 0;

    esp_err_t ret = bios_sdcard_acquire();
    if (ret != ESP_OK) return ret;
    ESP_LOGI(TAG, "bios_sd_read: mode=%d path=%s", mode, path);

    // ---- MODE 1: file name ----
    if(mode == 1){
        const char* name = strrchr(path, '/');
        name = name ? name + 1 : path;

        *out_data = strdup(name);
        if(!*out_data){
            bios_sdcard_release();
            return ESP_ERR_NO_MEM;
        }

        bios_sdcard_release();
        return ESP_OK;
    }

    // ---- MODE 0: file contents ----
    bios_sd_file_t f;
    if (bios_sd_open_readonly(path, &f) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open file: %s", path);
        bios_sdcard_release();
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "bios_sd_read: opened %s", path);

    size_t size = 0;
    if (bios_sd_file_size(&f, &size) != ESP_OK) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "bios_sd_read: size=%u", (unsigned)size);

    if(size == 0){
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_ERR_INVALID_SIZE;
    }

    char* buffer = (char *)malloc(size + 1);
    if(!buffer) {
        bios_sd_file_close(&f);
        bios_sdcard_release();
        return ESP_ERR_NO_MEM;
    }

    if (bios_sd_file_seek(&f, 0) != ESP_OK) {
        bios_sd_file_close(&f);
        free(buffer);
        bios_sdcard_release();
        return ESP_FAIL;
    }

    size_t n = 0;
    while (n < size) {
        size_t chunk = size - n;
        if (chunk > 4096) chunk = 4096;

        size_t got = 0;
        if (bios_sd_file_read(&f, buffer + n, chunk, &got) != ESP_OK || got == 0) break;
        n += got;

        // Keep BIOS guardian + watchdogs happy during long reads.
        bios_app_touch();
        if ((n & 0x0FFFu) == 0) {
            vTaskDelay(1);
        }
    }
    bios_sd_file_close(&f);
    ESP_LOGI(TAG, "bios_sd_read: read=%u/%u", (unsigned)n, (unsigned)size);

    if (n != size) {
        free(buffer);
        bios_sdcard_release();
        return ESP_FAIL;
    }

    buffer[size] = 0;

    *out_data = buffer;
    if(out_size) *out_size = size;

    bios_sdcard_release();
    return ESP_OK;
}


//when your CPU is faster than corndog 747 NEO powerlifter Pro Max 5G™


typedef struct {
    char name[32];
    int32_t physical_pin;
} button_config_t;


typedef struct {
    button_config_t buttons[32];  // up to 32 buttons
    int32_t button_count;
    
    struct {
        // No mosi/miso/clk: the display always shares the SD card's SPI pins (BIOS_SD_SPI_*).
        int32_t cs;
        int32_t dc;
        int32_t rst;
        int32_t led;
        int32_t width;
        int32_t height;
        int32_t x_gap;
        int32_t y_gap;
        int32_t invert;
        int32_t mirror_x;
        int32_t mirror_y;
        int32_t swap_xy;
        int32_t bgr;
        int32_t fps;
        int32_t pclk_hz;
        char type[16]; //display type selection
    } display;
} bios_hw_config_t;


bios_hw_config_t g_hw;

static int bios_find_button_index(const char *name)
{
    if (!name || !name[0]) return -1;
    for (int i = 0; i < g_hw.button_count && i < 32; i++) {
        if (strcasecmp(g_hw.buttons[i].name, name) == 0) return i;
    }
    return -1;
}

static bool bios_button_sample_pressed(int idx)
{
    if (idx < 0 || idx >= g_hw.button_count || idx >= 32) return false;
    const int pin = g_hw.buttons[idx].physical_pin;
    if (pin < 0) return false;
    // Beginner-friendly default: buttons are wired to GND, so low = pressed.
    return gpio_get_level((gpio_num_t)pin) == 0;
}

static void bios_buttons_configure(void)
{
    s_button_state_bits = 0;

    for (int i = 0; i < g_hw.button_count && i < 32; i++) {
        const int pin = g_hw.buttons[i].physical_pin;
        if (pin < 0) continue;

        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << (uint32_t)pin,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&io_conf) != ESP_OK) {
            ESP_LOGW(TAG, "Button GPIO config failed: %s -> GPIO %d", g_hw.buttons[i].name, pin);
            continue;
        }

        if (bios_button_sample_pressed(i)) {
            s_button_state_bits |= (1u << i);
        }
    }
}

static void input_task(void *arg)
{
    (void)arg;
    while (1) {
        uint32_t bits = 0;
        for (int i = 0; i < g_hw.button_count && i < 32; i++) {
            if (bios_button_sample_pressed(i)) bits |= (1u << i);
        }
        s_button_state_bits = bits;
        vTaskDelay(pdMS_TO_TICKS(BIOS_INPUT_POLL_MS));
    }
}

static void bios_hw_config_set_defaults(bios_hw_config_t *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->display.cs   = -1;
    cfg->display.dc   = -1;
    cfg->display.rst  = -1;
    cfg->display.led  = -1;
    cfg->display.width = 320;
    cfg->display.height = 240;
    cfg->display.x_gap = 0;
    cfg->display.y_gap = 0;
    cfg->display.invert = 0;
    cfg->display.mirror_x = 0;
    cfg->display.mirror_y = 0;
    cfg->display.swap_xy = 0;
    
    cfg->display.bgr = 0;
    cfg->display.fps = 30;
    cfg->display.pclk_hz = 20000000;
    snprintf(cfg->display.type, sizeof(cfg->display.type), "%s", "ST7789");
}

//for saving to NVS
#include "nvs.h"
#include "nvs_flash.h"

// parsing buttons
static int parse_button_config(const char* text, size_t size, bios_hw_config_t* cfg)
{
    if (!text || !cfg) return 0;
    
    cfg->button_count = 0;
    int line_start = 0;
    
    for (size_t i = 0; i <= size && cfg->button_count < 32; i++) {
        
        if (i == size || text[i] == '\n' || text[i] == '\r') {
            if (i > line_start) {
                
                char line[64] = {0};
                int line_len = i - line_start;
                if (line_len >= sizeof(line)) line_len = sizeof(line) - 1;
                
                strncpy(line, &text[line_start], line_len);
                line[line_len] = 0;
                
                
                if (line[0] == 0 || line[0] == '#') {
                    line_start = i + 1;
                    continue;
                }
                
                
                char* comma = strchr(line, ',');
                if (comma) {
                    
                    int name_len = (int)(comma - line);
                    if (name_len > 0 && name_len < 32) {
                        char key[32] = {0};
                        strncpy(key, line, name_len);
                        key[name_len] = 0;

                        
                        while (key[0] == ' ') memmove(key, key + 1, strlen(key));
                        int j = (int)strlen(key) - 1;
                        while (j > 0 && key[j] == ' ') { key[j] = 0; j--; }

                        
                        char *val = comma + 1;
                        while (*val == ' ') val++;

                        
                        bool handled = false;
                        if (strcasecmp(key, "disp_type") == 0) {
                            strncpy(cfg->display.type, val, sizeof(cfg->display.type) - 1);
                            cfg->display.type[sizeof(cfg->display.type) - 1] = 0;
                            // trim trailing whitespace/newlines
                            int k = (int)strlen(cfg->display.type) - 1;
                            while (k > 0 && (cfg->display.type[k] == ' ' || cfg->display.type[k] == '\r' || cfg->display.type[k] == '\n')) {
                                cfg->display.type[k] = 0;
                                k--;
                            }
                            ESP_LOGI(TAG, "Display: type=%s", cfg->display.type);
                            handled = true;
                        }

                        int pin = atoi(val);
                        if (!handled && strcasecmp(key, "disp_cs") == 0) { cfg->display.cs = pin; ESP_LOGI(TAG, "Display: cs=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_dc") == 0) { cfg->display.dc = pin; ESP_LOGI(TAG, "Display: dc=%d", pin); handled = true; }
                        if (!handled && (strcasecmp(key, "disp_rst") == 0 || strcasecmp(key, "disp_reset") == 0)) { cfg->display.rst = pin; ESP_LOGI(TAG, "Display: rst=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_led") == 0) { cfg->display.led = pin; ESP_LOGI(TAG, "Display: led=%d", pin); handled = true; }
                        // The display must share the SD card's SPI pins: putting it on its own pins
                        // means a second SPI+DMA host, which hangs every PSRAM access on this
                        // hardware (see bios_assets_init_mmu_pool() in assets.c). These keys are
                        // still recognized so old CONFIG.TXT files don't log "unknown key", but the
                        // value is ignored.
                        if (!handled && (strcasecmp(key, "disp_mosi") == 0 || strcasecmp(key, "disp_sdi") == 0 ||
                                         strcasecmp(key, "disp_miso") == 0 || strcasecmp(key, "disp_sdo") == 0 ||
                                         strcasecmp(key, "disp_clk") == 0 || strcasecmp(key, "disp_sck") == 0)) {
                            ESP_LOGW(TAG, "Display: %s ignored (display always shares the SD card's SPI pins: MOSI=%d MISO=%d SCLK=%d)",
                                     key, BIOS_SD_SPI_MOSI, BIOS_SD_SPI_MISO, BIOS_SD_SPI_SCLK);
                            handled = true;
                        }
                        if (!handled && strcasecmp(key, "disp_width") == 0) { cfg->display.width = pin; ESP_LOGI(TAG, "Display: width=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_height") == 0) { cfg->display.height = pin; ESP_LOGI(TAG, "Display: height=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_x_gap") == 0) { cfg->display.x_gap = pin; ESP_LOGI(TAG, "Display: x_gap=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_y_gap") == 0) { cfg->display.y_gap = pin; ESP_LOGI(TAG, "Display: y_gap=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_invert") == 0) { cfg->display.invert = pin; ESP_LOGI(TAG, "Display: invert=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_mirror_x") == 0) { cfg->display.mirror_x = pin; ESP_LOGI(TAG, "Display: mirror_x=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_mirror_y") == 0) { cfg->display.mirror_y = pin; ESP_LOGI(TAG, "Display: mirror_y=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_swap_xy") == 0) { cfg->display.swap_xy = pin; ESP_LOGI(TAG, "Display: swap_xy=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_bgr") == 0) { cfg->display.bgr = pin; ESP_LOGI(TAG, "Display: bgr=%d", pin); handled = true; }
                        if (!handled && strcasecmp(key, "disp_fps") == 0) { cfg->display.fps = pin; ESP_LOGI(TAG, "Display: fps=%d", pin); handled = true; }
                        if (!handled && (strcasecmp(key, "disp_pclk") == 0 || strcasecmp(key, "disp_pclk_hz") == 0)) { cfg->display.pclk_hz = pin; ESP_LOGI(TAG, "Display: pclk_hz=%d", pin); handled = true; }

                        
                        if (!handled) {
                            strncpy(cfg->buttons[cfg->button_count].name, key, sizeof(cfg->buttons[cfg->button_count].name) - 1);
                            cfg->buttons[cfg->button_count].name[sizeof(cfg->buttons[cfg->button_count].name) - 1] = 0;
                            if (pin >= 0) {
                                cfg->buttons[cfg->button_count].physical_pin = pin;
                                cfg->button_count++;
                                ESP_LOGI(TAG, "Button: %s -> GPIO %d",
                                       cfg->buttons[cfg->button_count-1].name, pin);
                            }
                        }
                    }
                }
            }
            line_start = i + 1;
        }
    }
    
    return cfg->button_count;
}


static esp_err_t save_config_to_nvs(const bios_hw_config_t* cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("bios", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS open (RW) failed: 0x%x", err);
        return err;
    }

    
    err = nvs_set_u32(handle, "cfg_ver", 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS set cfg_ver failed: 0x%x", err);
        nvs_close(handle);
        return err;
    }

    
    err = nvs_set_i32(handle, "btn_count", cfg->button_count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS set btn_count failed: 0x%x", err);
        nvs_close(handle);
        return err;
    }
    
    // Save each button
    for (int i = 0; i < cfg->button_count && i < 32; i++) {
        char key_name[16], key_pin[16];
        snprintf(key_name, sizeof(key_name), "btn%d_name", i);
        snprintf(key_pin, sizeof(key_pin), "btn%d_pin", i);
        
        err = nvs_set_str(handle, key_name, cfg->buttons[i].name);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "NVS set %s failed: 0x%x", key_name, err);
            nvs_close(handle);
            return err;
        }
        err = nvs_set_i32(handle, key_pin, cfg->buttons[i].physical_pin);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "NVS set %s failed: 0x%x", key_pin, err);
            nvs_close(handle);
            return err;
        }
    }

    //display pins
    const struct { const char *k; int32_t v; } disp_i32[] = {
        { "disp_cs", cfg->display.cs },
        { "disp_dc", cfg->display.dc },
        { "disp_rst", cfg->display.rst },
        { "disp_led", cfg->display.led },
        { "disp_width", cfg->display.width },
        { "disp_height", cfg->display.height },
        { "disp_x_gap", cfg->display.x_gap },
        { "disp_y_gap", cfg->display.y_gap },
        { "disp_invert", cfg->display.invert },
        { "disp_mirror_x", cfg->display.mirror_x },
        { "disp_mirror_y", cfg->display.mirror_y },
        { "disp_swap_xy", cfg->display.swap_xy },
        { "disp_bgr", cfg->display.bgr },
        { "disp_fps", cfg->display.fps },
        { "disp_pclk_hz", cfg->display.pclk_hz },
    };
    for (size_t i = 0; i < (sizeof(disp_i32) / sizeof(disp_i32[0])); i++) {
        err = nvs_set_i32(handle, disp_i32[i].k, disp_i32[i].v);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "NVS set %s failed: 0x%x", disp_i32[i].k, err);
            nvs_close(handle);
            return err;
        }
    }
    err = nvs_set_str(handle, "disp_type", cfg->display.type);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS set disp_type failed: 0x%x", err);
        nvs_close(handle);
        return err;
    }

    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS commit failed: 0x%x", err);
    }
    nvs_close(handle);
    return err;
}


//reading config from NVS
static esp_err_t load_config_from_nvs(bios_hw_config_t* cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("bios", NVS_READONLY, &handle);
    if (err != ESP_OK) return err;

    uint32_t ver = 0;
    err = nvs_get_u32(handle, "cfg_ver", &ver);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(handle);
        return err;
    }
    //ver==0 means "older schema" (before cfg_ver existed), still loads whatever it can

    //detecting early to avoid silently using defaults.
    int32_t marker = 0;
    esp_err_t marker_err = nvs_get_i32(handle, "disp_width", &marker);
    if (marker_err != ESP_OK) {
        nvs_close(handle);
        return marker_err;
    }

    
    nvs_get_i32(handle, "btn_count", &cfg->button_count);
    
    
    for (int i = 0; i < cfg->button_count && i < 32; i++) {
        char key_name[16], key_pin[16];
        snprintf(key_name, sizeof(key_name), "btn%d_name", i);
        snprintf(key_pin, sizeof(key_pin), "btn%d_pin", i);
        
        size_t name_len = sizeof(cfg->buttons[i].name);
        nvs_get_str(handle, key_name, cfg->buttons[i].name, &name_len);
        nvs_get_i32(handle, key_pin, &cfg->buttons[i].physical_pin);
    }

    //display
    nvs_get_i32(handle, "disp_cs",   &cfg->display.cs);
    nvs_get_i32(handle, "disp_dc",   &cfg->display.dc);
    nvs_get_i32(handle, "disp_rst",  &cfg->display.rst);
    nvs_get_i32(handle, "disp_led",  &cfg->display.led);
    nvs_get_i32(handle, "disp_width", &cfg->display.width);
    nvs_get_i32(handle, "disp_height", &cfg->display.height);
    nvs_get_i32(handle, "disp_x_gap", &cfg->display.x_gap);
    nvs_get_i32(handle, "disp_y_gap", &cfg->display.y_gap);
    nvs_get_i32(handle, "disp_invert", &cfg->display.invert);
    nvs_get_i32(handle, "disp_mirror_x", &cfg->display.mirror_x);
    nvs_get_i32(handle, "disp_mirror_y", &cfg->display.mirror_y);
    nvs_get_i32(handle, "disp_swap_xy", &cfg->display.swap_xy);
    nvs_get_i32(handle, "disp_bgr", &cfg->display.bgr);
    nvs_get_i32(handle, "disp_fps", &cfg->display.fps);
    nvs_get_i32(handle, "disp_pclk_hz", &cfg->display.pclk_hz);

    size_t len = sizeof(cfg->display.type);
    nvs_get_str(handle, "disp_type", cfg->display.type, &len);

    nvs_close(handle);
    ESP_LOGI(TAG, "Loaded config from NVS (ver=%u)", (unsigned)ver);
    return ESP_OK;
}



const bios_api_t* bios_get_api(void)
{
    return &bios_api;
}

/* BIOS */

void bios_init(void)
{
    ESP_LOGI(TAG, "BIOS init");

    // SD stack emits some low-level INFO logs from contexts where newlib stdio locks are unsafe.
    // Keep those tags silent; BIOS prints the high-level mount/load progress we actually need.
    esp_log_level_set("sdspi_transaction", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_cmd", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_common", ESP_LOG_NONE);

    // Consume & clear any reboot info captured by the panic-handler wrapper.
    // (No UI/printing here yet; next phase will decide how to present it.)
    bios_reboot_info_boot_check();

    bios_hw_config_set_defaults(&g_hw);
    
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        (void)nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS init failed: 0x%x", err);
    } else {
        esp_err_t nvs_ret = load_config_from_nvs(&g_hw);
        if (nvs_ret != ESP_OK) {
            ESP_LOGI(TAG, "No config in NVS yet (err=0x%x)", nvs_ret);
        }
    }

    // Drive the display's CS pin high (deselected) as early as possible, well before the first
    // SD mount attempt in bios_main_loop(). Now that the display shares the SD card's SPI bus
    // (same MOSI/SCLK), the display's CS otherwise stays in its default floating-input boot
    // state until bios_display_init() configures it much later — if it floats low during SD's
    // early transactions on the shared lines, the display chip could be inadvertently selected
    // and interfere with SD's communication.
    if (g_hw.display.cs >= 0) {
        gpio_config_t cs_cfg = {
            .pin_bit_mask = 1ULL << g_hw.display.cs,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&cs_cfg) == ESP_OK) {
            gpio_set_level((gpio_num_t)g_hw.display.cs, 1);
            ESP_LOGI(TAG, "Display CS (GPIO %d) held high early, before SD mount", (int)g_hw.display.cs);
        }
    }

    // CPU writes into PSRAM pool memory hang deterministically on this hardware (see
    // bios_assets_init_mmu_pool()'s comment for the full history), but SD-driver-issued writes
    // don't — every ELF segment load has always written straight into the game's PSRAM window
    // via bios_sd_file_read() without ever hanging. The pool is safe to use as long as it's
    // only ever populated that way: bios_assets_load_eimg_from_path() now reads asset data
    // straight from SD into pool memory, with the per-command transform deferred to draw time
    // (bios_assets_read_eimg_cmd) instead of being baked in via a CPU write.
    (void)bios_assets_init_mmu_pool(2u * 1024u * 1024u);

    // Separate from the asset pool above: this backs the game's own fixed-address PSRAM
    // data/bss/heap window (BIOS_GAME_DRAM_START) with real PSRAM. See bios_game_window_init_mmu()
    // in game_loader.c -- every game shipped so far happened to have an empty .data/.bss (state
    // lived on the stack), so this window was never actually exercised until one didn't.
    bios_game_window_init_mmu();
}
    
extern void game_entry(const bios_api_t* api);

void bios_main_loop(void)
{
    ESP_LOGI(TAG, "BIOS main loop");

    s_bios_task = xTaskGetCurrentTaskHandle();

    const bios_api_t* api = bios_get_api();

    char* config_text;
    size_t config_size;

    //factory reset trigger: if "/sd/RESET_NVS" file exists, erases NVS and reboots
    //this is useful if a bad saved config (e.g. RGB/BGR order) prevents a usable display
    if (bios_sdcard_acquire() == ESP_OK) {
        bool exists = false;
        if (bios_sd_path_info("/sd/RESET_NVS", &exists, NULL, NULL) == ESP_OK && exists) {
            ESP_LOGW(TAG, "RESET_NVS found on SD; erasing NVS and rebooting");
            (void)bios_sd_remove_file("/sd/RESET_NVS");
            bios_sdcard_release();
            (void)nvs_flash_erase();
            esp_restart();
        }
        bios_sdcard_release();
    }

    
    bios_hw_config_set_defaults(&g_hw);

    //trying to read CONFIG.TXT
    esp_err_t sd_cfg_ret = bios_sd_read("/sd/CONFIG.TXT", 0, &config_text, &config_size);
    if (sd_cfg_ret == ESP_OK) {
        ESP_LOGI(TAG, "Config loaded (%zu bytes), parsing...", config_size);
        
        //parsing buttons
        int btn_count = parse_button_config(config_text, config_size, &g_hw);
        ESP_LOGI(TAG, "Parsed %d buttons", btn_count);

        (void)save_config_to_nvs(&g_hw);
        
        free(config_text);
    } else {
        ESP_LOGI(TAG, "No CONFIG.TXT found (err=0x%x); falling back to NVS", sd_cfg_ret);

        esp_err_t nvs_ret = load_config_from_nvs(&g_hw);
        if (nvs_ret != ESP_OK) {
            ESP_LOGI(TAG, "No config in NVS yet (err=0x%x)", nvs_ret);
        }
    }

    bios_buttons_configure();
    if (!s_input_task) {
        BaseType_t ok = pdFAIL;
#if CONFIG_FREERTOS_UNICORE
        ok = xTaskCreate(input_task, "bios_input", BIOS_INPUT_STACK_WORDS, NULL, tskIDLE_PRIORITY + 3, &s_input_task);
#else
        ok = xTaskCreatePinnedToCore(input_task, "bios_input", BIOS_INPUT_STACK_WORDS, NULL, tskIDLE_PRIORITY + 3, &s_input_task, 1);
#endif
        if (ok != pdPASS) {
            ESP_LOGW(TAG, "Input task start failed; button state will be sampled on demand only");
            s_input_task = NULL;
        } else {
            ESP_LOGI(TAG, "Input polling started (%u Hz)", (unsigned)(1000u / BIOS_INPUT_POLL_MS));
        }
    }

    ESP_LOGI(TAG, "Display cfg (final): type=%s bgr=%d", g_hw.display.type, (int)g_hw.display.bgr);

    if (g_hw.display.cs >= 0 && g_hw.display.dc >= 0 &&
        g_hw.display.width == 320 && g_hw.display.height == 240) {
        ESP_LOGW(TAG, "Display resolution is 320x240 (default). If you have a 240x240 panel, add `disp_width, 240` and `disp_height, 240` to /sd/CONFIG.TXT");
    }

    
    bios_display_pins_t disp = {
        .cs = g_hw.display.cs,
        .reset = g_hw.display.rst,
        .dc = g_hw.display.dc,
        .mosi = BIOS_SD_SPI_MOSI,
        .sck = BIOS_SD_SPI_SCLK,
        .miso = BIOS_SD_SPI_MISO,
        .led = g_hw.display.led,
        .width = g_hw.display.width,
        .height = g_hw.display.height,
        .x_gap = g_hw.display.x_gap,
        .y_gap = g_hw.display.y_gap,
        .invert = g_hw.display.invert != 0,
        .mirror_x = g_hw.display.mirror_x != 0,
        .mirror_y = g_hw.display.mirror_y != 0,
        .swap_xy = g_hw.display.swap_xy != 0,
        .bgr = g_hw.display.bgr != 0,
        .fps = g_hw.display.fps,
        .pclk_hz = g_hw.display.pclk_hz,
    };
    snprintf(disp.type, sizeof(disp.type), "%s", g_hw.display.type);
    if (bios_display_init(&disp) == ESP_OK) {
        ESP_LOGI(TAG, "Display init complete; clearing boot frame");
        (void)bios_display_reset_state(0xF800);
        (void)bios_display_flush_blocking();
        (void)api->gfx_backlight(0);
        ESP_LOGI(TAG, "Display boot frame queued");
        ESP_LOGI(TAG, "Post-display-init heap: free_internal=%u largest_free_block=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }

    // If a panic was recorded on the previous boot, show a fatal screen once
    // before we attempt to load/run the menu.
    bool had_previous_crash = false;
    {
        bios_reboot_info_t ri;
        if (bios_reboot_info_take(&ri)) {
            had_previous_crash = true;
            (void)api->gfx_backlight(100);
            char msg[192];
            ESP_LOGW(TAG, "Previous crash detected: reason=%s core=%u addr=0x%08x",
                     bios_reboot_info_reason_str(ri.exception_code),
                     (unsigned)ri.core,
                     (unsigned)ri.addr);
            snprintf(msg, sizeof(msg),
                     "Reason: %s\nCore: %u\nAddr: 0x%08x",
                     bios_reboot_info_reason_str(ri.exception_code),
                     (unsigned)ri.core,
                     (unsigned)ri.addr);
            show_fatal("Previous crash detected", msg);
            (void)api->sleep_ms(3000);
        }
    }

    if (!had_previous_crash) {
        bios_run_logo_intro(api);
    }

    s_launch_req = LAUNCH_REQ_NONE;
    s_launch_path[0] = 0;
    s_launch_jmp_ready = true;

    while (1) {
        
        (void)setjmp(s_launch_jmp);

        const launch_req_t req = s_launch_req;
        char req_path[sizeof(s_launch_path)];
        snprintf(req_path, sizeof(req_path), "%s", s_launch_path);
        s_launch_req = LAUNCH_REQ_NONE;
        s_launch_path[0] = 0;

        
        bios_prepare_for_app();

        if (req == LAUNCH_REQ_PATH) {
            esp_err_t ret = bios_game_load_elf_from_sd_path(req_path, api);
            if (ret == ESP_OK) {
                ESP_LOGI(TAG, "App returned to BIOS: %s", req_path);
            } else {
                ESP_LOGW(TAG, "Failed to load app (err=0x%x): %s", ret, req_path);
                show_error((ret == ESP_ERR_INVALID_VERSION) ? "App needs a newer BIOS:" : "Failed to load app:", req_path);
                (void)api->sleep_ms(3000);
            }
        } else if (req == LAUNCH_REQ_AUTO_GAMES) {
            esp_err_t game_ret = bios_game_autoload_from_sd(api);
            if (game_ret == ESP_OK) {
                ESP_LOGI(TAG, "Game returned to BIOS");
            } else {
                ESP_LOGI(TAG, "No loadable games found on SD (err=0x%x)", game_ret);
                show_error("No loadable games found", "Check sd\\games folder");
                (void)api->sleep_ms(3000);
            }
        } else {
            //Menu goes first
            esp_err_t menu_ret = bios_menu_autoload_from_sd(api);
            if (menu_ret == ESP_OK) {
                ESP_LOGI(TAG, "Menu returned to BIOS");
            } else if (menu_ret != ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "Menu load failed (err=0x%x)", menu_ret);
                if (menu_ret == ESP_ERR_INVALID_VERSION) {
                    show_fatal("Menu needs a newer BIOS", "Update the BIOS\nOR\nUse an older menu");
                } else {
                    show_fatal("Failed to load menu", "Check SD card\nOR\nCheck sd\\Menu");
                }
                (void)api->sleep_ms(600);
            } else {
                ESP_LOGI(TAG, "No menu found on SD; autoloading first game");

                esp_err_t game_ret = bios_game_autoload_from_sd(api);
                if (game_ret == ESP_OK) {
                    ESP_LOGI(TAG, "Game returned to BIOS");
                } else {
                    ESP_LOGI(TAG, "No loadable games found on SD (err=0x%x)", game_ret);
                }
            }
        }

        //after any app returns, loop restarts
        vTaskDelay(pdMS_TO_TICKS(50));
        
    }
}
