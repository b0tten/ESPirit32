#include "reboot_info.h"

#include "esp_attr.h"
#include "esp_private/panic_internal.h"

// RTC reboot-info record (persists across resets).
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved0;
    uint32_t exception_code; // panic_exception_t
    uint32_t core;
    uint32_t addr;
    uint32_t checksum;
} bios_reboot_info_rtc_t;

#define BIOS_REBOOT_INFO_MAGIC   0x52424946u // "RBIF"
#define BIOS_REBOOT_INFO_VERSION 1u

RTC_NOINIT_ATTR static volatile bios_reboot_info_rtc_t s_reboot_info_rtc;

static bool s_last_valid;
static bios_reboot_info_t s_last;

static inline uint32_t reboot_info_checksum(const bios_reboot_info_rtc_t *r)
{
    // Simple integrity check (not cryptographic). Keep it IRAM-safe.
    return (uint32_t)(r->magic ^ ((uint32_t)r->version << 16) ^ r->exception_code ^ r->core ^ r->addr);
}

const char *bios_reboot_info_reason_str(uint32_t exception_code)
{
    switch ((panic_exception_t)exception_code) {
        case PANIC_EXCEPTION_DEBUG: return "DEBUG";
        case PANIC_EXCEPTION_IWDT:  return "INT_WDT";
        case PANIC_EXCEPTION_TWDT:  return "TASK_WDT";
        case PANIC_EXCEPTION_ABORT: return "ABORT";
        case PANIC_EXCEPTION_FAULT: return "FAULT";
        default:                    return "UNKNOWN";
    }
}

void bios_reboot_info_boot_check(void)
{
    const bios_reboot_info_rtc_t snap = s_reboot_info_rtc;
    if (snap.magic != BIOS_REBOOT_INFO_MAGIC || snap.version != BIOS_REBOOT_INFO_VERSION) {
        return;
    }

    if (reboot_info_checksum(&snap) != snap.checksum) {
        // Corrupted/partial write; clear so it doesn't keep triggering.
        s_reboot_info_rtc.magic = 0;
        s_reboot_info_rtc.checksum = 0;
        return;
    }

    s_last_valid = true;
    s_last.exception_code = snap.exception_code;
    s_last.core = snap.core;
    s_last.addr = snap.addr;

    // Clear RTC record so it is only consumed once.
    s_reboot_info_rtc.magic = 0;
    s_reboot_info_rtc.checksum = 0;
}

bool bios_reboot_info_take(bios_reboot_info_t *out)
{
    if (!out || !s_last_valid) return false;
    *out = s_last;
    s_last_valid = false;
    return true;
}

// Linker wrapper: capture panic reason into RTC memory, then invoke the real handler.
void __real_esp_panic_handler(panic_info_t *info);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    // Avoid any non-IRAM calls here: panic handler may run with cache disabled.
    if (info) {
        bios_reboot_info_rtc_t rec = {0};
        rec.magic = BIOS_REBOOT_INFO_MAGIC;
        rec.version = BIOS_REBOOT_INFO_VERSION;
        rec.exception_code = (uint32_t)info->exception;
        rec.core = (uint32_t)info->core;
        rec.addr = (uint32_t)(uintptr_t)info->addr;
        rec.checksum = reboot_info_checksum(&rec);
        s_reboot_info_rtc = rec;
    } else {
        bios_reboot_info_rtc_t rec = {0};
        rec.magic = BIOS_REBOOT_INFO_MAGIC;
        rec.version = BIOS_REBOOT_INFO_VERSION;
        rec.exception_code = (uint32_t)PANIC_EXCEPTION_FAULT;
        rec.core = 0;
        rec.addr = 0;
        rec.checksum = reboot_info_checksum(&rec);
        s_reboot_info_rtc = rec;
    }

    __real_esp_panic_handler(info);
}
