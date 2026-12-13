/*
 * SPDX-License-Identifier: MIT
 *
 * Helpers for the second app slot ("app", ota_0): inspect its app image,
 * install a .bin selected from the SD card, and reboot into it through the
 * custom bootloader's RTC command register.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool valid;
    uint32_t slot_size;
    char project[33];
    char version[33];
    char date[17];
    char time[17];
    char idf_ver[33];
} pod_sideload_info_t;

/* Fills info from the app descriptor at the start of the app slot.  Returns
 * ESP_ERR_NOT_FOUND when the partition or a valid descriptor is missing. */
esp_err_t pod_sideload_info(pod_sideload_info_t *out);

/* Validates the file header/app descriptor, then writes it to the app slot.
 * The callback is called with 0..100 from the writing task. */
typedef void (*pod_sideload_progress_t)(int percent, void *ctx);
esp_err_t pod_sideload_install(const char *path,
                               pod_sideload_progress_t progress, void *ctx);

/* Write the bootloader RTC override (target = ota_0) and restart.
 * persist=false is one-shot; persist=true keeps the override across software
 * resets until the RTC domain loses power. */
void pod_sideload_reboot(bool persist);

#ifdef __cplusplus
}
#endif
