idf_component_register(
    SRCS
        "app_main.c"
        "assets.c"
        "bios.c"
        "display.c"
        "game_loader.c"
        "reboot_info.c"
        "reserved_memory.c"
        "sd_card.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES spi_flash
    REQUIRES sdmmc fatfs vfs driver esp_lcd esp_driver_sdspi esp_driver_spi esp_driver_ledc heap nvs_flash freertos esp_partition esp_system esp_mm esp_hw_support esp_timer esp_psram
)

#idf_component_link_component(esp_task_wdt)

# bios.h adds an app version record (bios_app_info) to everything that includes it; the BIOS
# itself must not get one.
target_compile_definitions(${COMPONENT_LIB} PRIVATE BIOS_FIRMWARE=1)

idf_component_get_property(fatfs_dir fatfs COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${fatfs_dir}/diskio"
)

# Capture ESP-IDF panic reason into RTC memory before the default panic handler runs.
idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=esp_panic_handler" APPEND)
