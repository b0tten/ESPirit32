#include "sd_card.h"

#include <stdlib.h>

#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "SD_CARD";

static SemaphoreHandle_t s_lock;
static int s_refcount;
static sdmmc_card_t *s_card;
static BYTE s_pdrv = FF_DRV_NOT_USED;
static FATFS *s_fs;
static int s_card_handle = -1;

// Explicit mutual exclusion between SD and display SPI activity on the shared bus.
//
// History: the display and SD card share one SPI host (SPI2_HOST). Multiple rounds of trying to
// synchronize the handoff between them by waiting on completion signals -- the display's own ISR
// callback semaphore, then a "is the display task genuinely idle" flag polled before any SD
// access, then increasingly large fixed delays at the handoff point -- all failed to eliminate a
// spi_ll_get_running_cmd(hw)==0 assert that fires on the SD's first SPI transaction after a
// display flush. Telling evidence that ruled out "just needs a bigger timing margin": a 400ms
// delay at the handoff made the crash *easier* to reproduce than a 100ms one did, which a pure
// hardware settling-time explanation can't produce -- more margin should never make a race worse.
// That means whatever ESP-IDF's own internal SPI bus lock is (or isn't) guaranteeing between two
// devices on a shared bus isn't reliable enough here, at least for this combination of an
// async/queued device (esp_lcd) and a polling device (sdspi) on one host.
//
// This mutex is a different kind of fix: instead of guessing how long to wait, it makes it
// structurally impossible for SD and display code to be mid-SPI-transaction at the same time,
// enforced by the OS scheduler rather than by timing. Both bios_display.c's flush path and every
// bios_sd_* function below acquire it for the full duration of their actual SPI activity.
static SemaphoreHandle_t s_spi_bus_mutex;

static SemaphoreHandle_t spi_bus_mutex(void)
{
    if (!s_spi_bus_mutex) {
        s_spi_bus_mutex = xSemaphoreCreateMutex();
    }
    return s_spi_bus_mutex;
}

void bios_spi_bus_lock(void)
{
    SemaphoreHandle_t m = spi_bus_mutex();
    if (m) xSemaphoreTake(m, portMAX_DELAY);
}

void bios_spi_bus_unlock(void)
{
    if (s_spi_bus_mutex) xSemaphoreGive(s_spi_bus_mutex);
}

static esp_err_t mount_sd_lowlevel(sdmmc_host_t host, const sdspi_device_config_t *dev_cfg);
static esp_err_t finish_mount_on_current_core(const esp_vfs_fat_mount_config_t *mount_cfg);

static bool path_to_fatfs(const char *path, char *out, size_t out_size)
{
    if (!path || !out || out_size < 4) return false;
    if (strncmp(path, "/sd", 3) != 0) return false;

    const char *tail = path + 3;
    if (*tail == 0) {
        return snprintf(out, out_size, "%u:/", (unsigned)s_pdrv) > 0;
    }
    if (*tail != '/') return false;
    return snprintf(out, out_size, "%u:%s", (unsigned)s_pdrv, tail) > 0;
}

static esp_err_t fr_to_err(FRESULT fr)
{
    switch (fr) {
        case FR_OK: return ESP_OK;
        case FR_NO_FILE:
        case FR_NO_PATH: return ESP_ERR_NOT_FOUND;
        case FR_INVALID_NAME: return ESP_ERR_INVALID_ARG;
        case FR_DENIED:
        case FR_EXIST: return ESP_ERR_INVALID_STATE;
        case FR_NOT_ENOUGH_CORE: return ESP_ERR_NO_MEM;
        default: return ESP_FAIL;
    }
}

#define SD_MOUNT_TIMEOUT_MS 1500u
#define SD_MOUNT_RETRIES    3u
#define SD_MOUNT_STACK      24576u

typedef struct {
    sdmmc_host_t host;
    sdspi_device_config_t dev_cfg;
    esp_vfs_fat_mount_config_t mount_cfg;
    TaskHandle_t waiter;
    esp_err_t ret;
    sdmmc_card_t *card;
} sd_mount_job_t;

static void sd_mount_worker(void *arg)
{
    sd_mount_job_t *job = (sd_mount_job_t *)arg;
    if (!job) {
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "SD mount worker started: stack_hwm=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    job->card = NULL;
    job->ret = mount_sd_lowlevel(job->host, &job->dev_cfg);
    job->card = s_card;
    xTaskNotifyGive(job->waiter);
    vTaskDelete(NULL);
}

static BaseType_t mount_worker_core(void)
{
#if CONFIG_FREERTOS_UNICORE
    return 0;
#else
    const BaseType_t bios_core = xPortGetCoreID();
    return (bios_core == 0) ? 1 : 0;
#endif
}

static void reset_sd_state(void)
{
    if (s_fs && s_pdrv != FF_DRV_NOT_USED) {
        char drv[3] = { (char)('0' + s_pdrv), ':', 0 };
        (void)f_mount(NULL, drv, 0);
        ff_diskio_unregister(s_pdrv);
        s_fs = NULL;
        s_pdrv = FF_DRV_NOT_USED;
    }
    if (s_card_handle >= 0) {
        (void)sdspi_host_remove_device(s_card_handle);
        s_card_handle = -1;
    }
    if (s_card) {
        free(s_card);
        s_card = NULL;
    }
    // Deliberately NOT spi_bus_free(host) here: the SPI bus is shared with the display, which
    // registers its own device on it at boot and is never touched by this SD-only cleanup path.
    // This function runs after any failed mount attempt (mount_sd_locked() retries as long as
    // s_card is still NULL, on every bios_sdcard_acquire() call, not just at boot), so by the
    // time a retry happens the display may already be registered on this same host. Freeing the
    // whole bus here tore it down out from under the display's device -- no code afterward ever
    // re-initialized it for the display, leaving it in a degraded state (SPI transfer overhead
    // roughly tripled, and a shared-bus assert crash became reachable) for the rest of the boot.
    // sdspi_host_remove_device() above already cleanly detaches the SD side; that's sufficient
    // for mount_sd_locked() to retry -- spi_bus_initialize() on the next attempt just no-ops
    // (ESP_ERR_INVALID_STATE, already handled as OK) since the bus itself was left alone.
    (void)sdspi_host_deinit();
}

static esp_err_t mount_sd_lowlevel(sdmmc_host_t host, const sdspi_device_config_t *dev_cfg)
{
    s_card = (sdmmc_card_t *)calloc(1, sizeof(sdmmc_card_t));
    if (!s_card) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "SD mount step: host init");
    esp_err_t err = host.init();
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "SD mount step: attach SPI device");
    err = sdspi_host_init_device(dev_cfg, &s_card_handle);
    if (err != ESP_OK) return err;

    sdmmc_host_t cfg = host;
    if (s_card_handle != host.slot) {
        cfg.slot = s_card_handle;
    }

    ESP_LOGI(TAG, "SD mount step: sdmmc_card_init");
    err = sdmmc_card_init(&cfg, s_card);
    if (err != ESP_OK) return err;

    return ESP_OK;
}

static esp_err_t finish_mount_on_current_core(const esp_vfs_fat_mount_config_t *mount_cfg)
{
    esp_err_t err = ff_diskio_get_drive(&s_pdrv);
    if (err != ESP_OK || s_pdrv == FF_DRV_NOT_USED) {
        ESP_LOGE(TAG, "ff_diskio_get_drive failed: 0x%x", err);
        return (err == ESP_OK) ? ESP_ERR_NO_MEM : err;
    }

    ESP_LOGI(TAG, "SD mount step: register FatFS diskio");
    ff_diskio_register_sdmmc(s_pdrv, s_card);
    ff_sdmmc_set_disk_status_check(s_pdrv, mount_cfg->disk_status_check_enable);

    char drv[3] = { (char)('0' + s_pdrv), ':', 0 };
    ESP_LOGI(TAG, "SD mount step: f_mount (stack_hwm=%u)", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    static FATFS s_fs_storage;
    s_fs = &s_fs_storage;
    memset(s_fs, 0, sizeof(*s_fs));
    FRESULT fr = f_mount(s_fs, drv, 1);
    if (fr != FR_OK) {
        ESP_LOGE(TAG, "f_mount failed: %d", (int)fr);
        return ESP_FAIL;
    }

    return ESP_OK;
}

static esp_err_t mount_sd_locked(void)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();

    // IMPORTANT:
    // Our display driver may use SPI3_HOST when display pins differ from the SD defaults.
    // If SDSPI_HOST_DEFAULT() also picks SPI3_HOST on this target, SD mount will fight with the display
    // and can hang inside SPI transactions (leading to system WDT resets).
    // For beginner-friendly builds, keep SD on SPI2_HOST unconditionally.
    host.slot = SPI2_HOST;
    // Keep SD very conservative for beginner wiring.
    // The current failure mode is inconsistent hangs during FAT/ELF reads,
    // which strongly suggests signal-integrity trouble on the SPI bus.
    // 1 MHz is slow, but it is far more likely to complete reliably.
    host.max_freq_khz = 8000; //edit: 1mhz too slow, 8mhz still works for my setup so why not
    // Avoid indefinite waits inside SD/FAT operations. If the card/bus gets stuck,
    // fail fast and let BIOS show an error instead of hanging until watchdog reset.
    host.command_timeout_ms = 200;

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = BIOS_SD_SPI_MOSI,
        .miso_io_num = BIOS_SD_SPI_MISO,
        .sclk_io_num = BIOS_SD_SPI_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 16 * 1024,
    };

    ESP_LOGI(TAG, "Mount start: host=%d MOSI=%d MISO=%d SCLK=%d CS=%d freq=%d timeout=%d",
             (int)host.slot,
             BIOS_SD_SPI_MOSI, BIOS_SD_SPI_MISO, BIOS_SD_SPI_SCLK, BIOS_SD_SPI_CS,
             (int)host.max_freq_khz, host.command_timeout_ms);

    // NOT SDSPI_DEFAULT_DMA: that macro resolves to SDSPI_DEFAULT_HOST (SPI2_HOST, numeric 1),
    // a leftover of the original ESP32's 2-channel DMA controller where dma_chan accepted a
    // literal channel number. On ESP32-S3 (GDMA-based), SPI_DMA_CH1/CH2 don't even exist as
    // named values — only SPI_DMA_DISABLED (0) and SPI_DMA_CH_AUTO (3) are valid — so passing 1
    // here is an undefined value for this target's driver. Suspected cause of a hang where SD
    // driver reads into PSRAM stopped working specifically after the display's own SPI bus
    // (correctly requesting SPI_DMA_CH_AUTO) was initialized, consistent with a GDMA channel
    // bookkeeping conflict between the two buses.
    esp_err_t ret = spi_bus_initialize((spi_host_device_t)host.slot, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret == ESP_ERR_INVALID_STATE) {
        ret = ESP_OK;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: 0x%x", ret);
        return ret;
    }
    ESP_LOGI(TAG, "SPI bus ready for SD mount");

    sdspi_device_config_t dev_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev_cfg.host_id = (spi_host_device_t)host.slot;
    dev_cfg.gpio_cs = (gpio_num_t)BIOS_SD_SPI_CS;
    dev_cfg.gpio_cd = SDSPI_SLOT_NO_CD;
    dev_cfg.gpio_wp = SDSPI_SLOT_NO_WP;
    dev_cfg.gpio_int = SDSPI_SLOT_NO_INT;

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 0,
    };

    for (unsigned attempt = 1; attempt <= SD_MOUNT_RETRIES; attempt++) {
        vTaskDelay(1);
        ESP_LOGI(TAG, "Calling manual SD mount (attempt %u/%u)", attempt, (unsigned)SD_MOUNT_RETRIES);

        sd_mount_job_t job = {
            .host = host,
            .dev_cfg = dev_cfg,
            .mount_cfg = mount_cfg,
            .waiter = xTaskGetCurrentTaskHandle(),
            .ret = ESP_FAIL,
            .card = NULL,
        };

        TaskHandle_t worker = NULL;
        const BaseType_t worker_core = mount_worker_core();
        ESP_LOGI(TAG, "Starting SD mount worker on CPU%d", (int)worker_core);
        BaseType_t ok = xTaskCreatePinnedToCore(sd_mount_worker,
                                                "sd_mount",
                                                SD_MOUNT_STACK,
                                                &job,
                                                tskIDLE_PRIORITY + 2,
                                                &worker,
                                                worker_core);
        if (ok != pdPASS || !worker) {
            ESP_LOGE(TAG, "Failed to start SD mount worker");
            reset_sd_state();
            return ESP_ERR_NO_MEM;
        }

        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SD_MOUNT_TIMEOUT_MS)) != 0) {
            ret = job.ret;
            if (ret == ESP_OK) {
                s_card = job.card;
                ret = finish_mount_on_current_core(&mount_cfg);
                if (ret == ESP_OK) {
                    break;
                }
                ESP_LOGW(TAG, "SD mount finish failed on attempt %u: 0x%x", attempt, ret);
            }

            ESP_LOGW(TAG, "SD mount failed on attempt %u: 0x%x", attempt, ret);
        } else {
            ESP_LOGW(TAG, "SD mount timed out on attempt %u/%u", attempt, (unsigned)SD_MOUNT_RETRIES);
            vTaskDelete(worker);
            ret = ESP_ERR_TIMEOUT;
        }

        reset_sd_state();
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (!s_card) {
        ESP_LOGE(TAG, "SD mount failed: 0x%x", ret);
        return ret;
    }

    ESP_LOGI(TAG, "Mounted SD over SPI: host=%d MOSI=%d MISO=%d SCLK=%d CS=%d",
             (int)host.slot,
             BIOS_SD_SPI_MOSI, BIOS_SD_SPI_MISO, BIOS_SD_SPI_SCLK, BIOS_SD_SPI_CS);
    return ESP_OK;
}

esp_err_t bios_sdcard_acquire(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    // Keep SD mounted once it's mounted successfully.
    // We still track `s_refcount` as a logical "in use" counter, but we don't
    // unmount on release because repeated mount/unmount is slow and can trip WDTs.
    if (!s_card) {
        esp_err_t ret = mount_sd_locked();
        if (ret != ESP_OK) {
            xSemaphoreGive(s_lock);
            return ret;
        }
    }
    s_refcount++;

    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void bios_sdcard_release(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_refcount > 0) {
        s_refcount--;
    }

    xSemaphoreGive(s_lock);
}

esp_err_t bios_sd_path_info(const char *path, bool *exists, bool *is_dir, size_t *size)
{
    if (!path || !path[0]) return ESP_ERR_INVALID_ARG;
    if (exists) *exists = false;
    if (is_dir) *is_dir = false;
    if (size) *size = 0;
    if (s_pdrv == FF_DRV_NOT_USED) return ESP_ERR_INVALID_STATE;

    char fat[280];
    if (!path_to_fatfs(path, fat, sizeof(fat))) return ESP_ERR_INVALID_ARG;

    bios_spi_bus_lock();
    FILINFO info = {0};
    FRESULT fr = f_stat(fat, &info);
    bios_spi_bus_unlock();
    if (fr == FR_OK) {
        if (exists) *exists = true;
        if (is_dir) *is_dir = ((info.fattrib & AM_DIR) != 0);
        if (size) *size = (size_t)info.fsize;
    }
    return fr_to_err(fr);
}

esp_err_t bios_sd_remove_file(const char *path)
{
    if (!path || !path[0]) return ESP_ERR_INVALID_ARG;
    if (s_pdrv == FF_DRV_NOT_USED) return ESP_ERR_INVALID_STATE;

    char fat[280];
    if (!path_to_fatfs(path, fat, sizeof(fat))) return ESP_ERR_INVALID_ARG;
    bios_spi_bus_lock();
    FRESULT fr = f_unlink(fat);
    bios_spi_bus_unlock();
    return fr_to_err(fr);
}

esp_err_t bios_sd_open_readonly(const char *path, bios_sd_file_t *out_file)
{
    if (!path || !path[0] || !out_file) return ESP_ERR_INVALID_ARG;
    if (s_pdrv == FF_DRV_NOT_USED) return ESP_ERR_INVALID_STATE;

    memset(out_file, 0, sizeof(*out_file));
    char fat[280];
    if (!path_to_fatfs(path, fat, sizeof(fat))) return ESP_ERR_INVALID_ARG;
    bios_spi_bus_lock();
    FRESULT fr = f_open(out_file, fat, FA_READ);
    bios_spi_bus_unlock();
    return fr_to_err(fr);
}

esp_err_t bios_sd_file_seek(bios_sd_file_t *file, size_t offset)
{
    if (!file) return ESP_ERR_INVALID_ARG;
    bios_spi_bus_lock();
    FRESULT fr = f_lseek(file, (FSIZE_t)offset);
    bios_spi_bus_unlock();
    return fr_to_err(fr);
}

esp_err_t bios_sd_file_read(bios_sd_file_t *file, void *dst, size_t len, size_t *out_read)
{
    if (!file || (!dst && len != 0)) return ESP_ERR_INVALID_ARG;
    UINT got = 0;
    bios_spi_bus_lock();
    FRESULT fr = f_read(file, dst, (UINT)len, &got);
    bios_spi_bus_unlock();
    if (out_read) *out_read = (size_t)got;
    return fr_to_err(fr);
}

esp_err_t bios_sd_file_size(bios_sd_file_t *file, size_t *out_size)
{
    if (!file || !out_size) return ESP_ERR_INVALID_ARG;
    *out_size = (size_t)f_size(file);
    return ESP_OK;
}

void bios_sd_file_close(bios_sd_file_t *file)
{
    if (!file) return;
    bios_spi_bus_lock();
    (void)f_close(file);
    bios_spi_bus_unlock();
}

esp_err_t bios_sd_dir_open(const char *path, bios_sd_dir_t *out_dir)
{
    if (!path || !path[0] || !out_dir) return ESP_ERR_INVALID_ARG;
    if (s_pdrv == FF_DRV_NOT_USED) return ESP_ERR_INVALID_STATE;

    memset(out_dir, 0, sizeof(*out_dir));
    char fat[280];
    if (!path_to_fatfs(path, fat, sizeof(fat))) return ESP_ERR_INVALID_ARG;
    bios_spi_bus_lock();
    FRESULT fr = f_opendir(out_dir, fat);
    bios_spi_bus_unlock();
    return fr_to_err(fr);
}

esp_err_t bios_sd_dir_read(bios_sd_dir_t *dir, bios_sd_dirent_t *out_ent, bool *out_end)
{
    if (!dir || !out_ent || !out_end) return ESP_ERR_INVALID_ARG;
    memset(out_ent, 0, sizeof(*out_ent));
    *out_end = false;
    bios_spi_bus_lock();
    FRESULT fr = f_readdir(dir, out_ent);
    bios_spi_bus_unlock();
    if (fr != FR_OK) return fr_to_err(fr);
    if (out_ent->fname[0] == 0) *out_end = true;
    return ESP_OK;
}

void bios_sd_dir_close(bios_sd_dir_t *dir)
{
    if (!dir) return;
    bios_spi_bus_lock();
    (void)f_closedir(dir);
    bios_spi_bus_unlock();
}
