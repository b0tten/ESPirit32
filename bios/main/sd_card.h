//sd card over SPI thing

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "ff.h"

#ifdef __cplusplus
extern "C" {
#endif

//don't change this, should be
//MOSI=11, MISO=13, SCLK=12, CS=10
#ifndef BIOS_SD_SPI_MOSI
#define BIOS_SD_SPI_MOSI 11
#endif
#ifndef BIOS_SD_SPI_MISO
#define BIOS_SD_SPI_MISO 13
#endif
#ifndef BIOS_SD_SPI_SCLK
#define BIOS_SD_SPI_SCLK 12
#endif
#ifndef BIOS_SD_SPI_CS
#define BIOS_SD_SPI_CS 10
#endif


esp_err_t bios_sdcard_acquire(void);
void bios_sdcard_release(void);

// Explicit mutual exclusion between SD and display SPI activity on the shared bus. See this
// pair's definition in sd_card.c for why this exists (a shared-bus assert that survived multiple
// rounds of trying to synchronize via completion signals and timing delays instead). Every
// bios_sd_* function that touches the bus already holds this internally; display.c's flush path
// takes it directly around its own SPI activity. Not reentrant -- do not call bios_sd_* functions
// while already holding this from other code.
void bios_spi_bus_lock(void);
void bios_spi_bus_unlock(void);

typedef FIL bios_sd_file_t;
typedef FF_DIR bios_sd_dir_t;
typedef FILINFO bios_sd_dirent_t;

esp_err_t bios_sd_path_info(const char *path, bool *exists, bool *is_dir, size_t *size);
esp_err_t bios_sd_remove_file(const char *path);

esp_err_t bios_sd_open_readonly(const char *path, bios_sd_file_t *out_file);
esp_err_t bios_sd_file_seek(bios_sd_file_t *file, size_t offset);
esp_err_t bios_sd_file_read(bios_sd_file_t *file, void *dst, size_t len, size_t *out_read);
esp_err_t bios_sd_file_size(bios_sd_file_t *file, size_t *out_size);
void bios_sd_file_close(bios_sd_file_t *file);

esp_err_t bios_sd_dir_open(const char *path, bios_sd_dir_t *out_dir);
esp_err_t bios_sd_dir_read(bios_sd_dir_t *dir, bios_sd_dirent_t *out_ent, bool *out_end);
void bios_sd_dir_close(bios_sd_dir_t *dir);

#ifdef __cplusplus
}
#endif
