#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t exception_code;
    uint32_t core;
    uint32_t addr;
} bios_reboot_info_t;

// Reads & clears RTC reboot info, if present. Keeps a copy in RAM for later use.
void bios_reboot_info_boot_check(void);

// Returns the last reboot info captured (if any) and clears the RAM copy.
bool bios_reboot_info_take(bios_reboot_info_t *out);

// Maps the stored exception code to a readable string.
const char *bios_reboot_info_reason_str(uint32_t exception_code);

