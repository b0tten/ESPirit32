#include "bios.h"
#include "reserved_memory.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "BIOS";

// Run BIOS on its own task with a large stack.
// ESP-IDF's task stack argument is in bytes on this target/configuration.
// SD/FATFS/newlib paths are stack-heavy enough that 8 KB is not reliable here.
#define BIOS_MAIN_STACK_BYTES 32768u

static void bios_main_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "bios_main task started on CPU%d", (int)xPortGetCoreID());
    bios_init();
    bios_main_loop();
    vTaskDelete(NULL);
}

void app_main(void)
{
    bios_reserved_memory_link_anchor();

#if CONFIG_FREERTOS_UNICORE
    const BaseType_t target_core = 0;
#else
    // Keep BIOS orchestration / SD I/O off CPU0.
    // CPU0 already hosts the display task and later the game task; moving BIOS main to CPU1
    // avoids long SDSPI mount/read paths starving CPU0 and tripping WDT during boot/load.
    const BaseType_t target_core = 1;
#endif

    TaskHandle_t task = NULL;
    BaseType_t ok = xTaskCreatePinnedToCore(bios_main_task,
                                            "bios_main",
                                            (uint32_t)BIOS_MAIN_STACK_BYTES,
                                            NULL,
                                            tskIDLE_PRIORITY + 3,
                                            &task,
                                            target_core);
    if (ok != pdPASS || !task) {
        ESP_LOGE(TAG, "Failed to start bios_main task");
    }
}
