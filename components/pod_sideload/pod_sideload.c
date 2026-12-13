/*
 * SPDX-License-Identifier: MIT
 */

#include "pod_sideload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "soc/soc.h"

static const char *TAG = "pod_sideload";

#define APP_DESC_OFFSET 0x20
#define SIDELOAD_CHUNK 4096
#define BOOTCTL_REG 0x60008050u
#define BOOTCTL_MAGIC 0x5A5A
#define BOOTCTL_TARGET_APP 0

typedef struct {
    int8_t partition;
    uint8_t flags;
    uint16_t magic;
} __attribute__((packed)) bootctl_fields_t;

typedef union {
    uint32_t reg;
    bootctl_fields_t fields;
} bootctl_t;

static const esp_partition_t *find_app_slot(void)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "app");
    if (!part) {
        part = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                        ESP_PARTITION_SUBTYPE_APP_OTA_0,
                                        NULL);
    }
    return part;
}

esp_err_t pod_sideload_info(pod_sideload_info_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    const esp_partition_t *part = find_app_slot();
    if (!part) return ESP_ERR_NOT_FOUND;
    out->slot_size = part->size;

    esp_app_desc_t desc;
    esp_err_t err = esp_ota_get_partition_description(part, &desc);
    if (err != ESP_OK) {
        return err;
    }

    out->valid = true;
    snprintf(out->project, sizeof(out->project), "%s", desc.project_name);
    snprintf(out->version, sizeof(out->version), "%s", desc.version);
    snprintf(out->date, sizeof(out->date), "%s", desc.date);
    snprintf(out->time, sizeof(out->time), "%s", desc.time);
    snprintf(out->idf_ver, sizeof(out->idf_ver), "%s", desc.idf_ver);
    return ESP_OK;
}

esp_err_t pod_sideload_install(const char *path,
                               pod_sideload_progress_t progress, void *ctx)
{
    if (!path || !path[0]) return ESP_ERR_INVALID_ARG;

    const esp_partition_t *part = find_app_slot();
    if (!part) {
        ESP_LOGE(TAG, "app slot not found");
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        ESP_LOGE(TAG, "cannot stat %s", path);
        return ESP_ERR_NOT_FOUND;
    }
    size_t size = (size_t)st.st_size;
    if (size < 0x100 || size > part->size) {
        ESP_LOGE(TAG, "image size %u does not fit slot %u", (unsigned)size,
                 (unsigned)part->size);
        return ESP_ERR_INVALID_SIZE;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "cannot open %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t head[0x100];
    size_t got = fread(head, 1, sizeof(head), fp);
    if (got != sizeof(head) || head[0] != 0xE9) {
        ESP_LOGE(TAG, "%s is not an ESP app image", path);
        fclose(fp);
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t desc_magic = 0;
    memcpy(&desc_magic, head + APP_DESC_OFFSET, sizeof(desc_magic));
    if (desc_magic != ESP_APP_DESC_MAGIC_WORD) {
        ESP_LOGE(TAG, "%s has no app descriptor", path);
        fclose(fp);
        return ESP_ERR_INVALID_ARG;
    }
    rewind(fp);

    esp_ota_handle_t ota = 0;
    esp_err_t err = esp_ota_begin(part, size, &ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        fclose(fp);
        return err;
    }

    uint8_t *buf = malloc(SIDELOAD_CHUNK);
    if (!buf) {
        esp_ota_abort(ota);
        fclose(fp);
        return ESP_ERR_NO_MEM;
    }

    size_t done = 0;
    while (done < size) {
        size_t want = size - done;
        if (want > SIDELOAD_CHUNK) want = SIDELOAD_CHUNK;
        size_t n = fread(buf, 1, want, fp);
        if (n == 0) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        err = esp_ota_write(ota, buf, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            break;
        }
        done += n;
        if (progress) {
            progress((int)((uint64_t)done * 100 / size), ctx);
        }
    }
    free(buf);
    fclose(fp);

    if (err == ESP_OK) {
        err = esp_ota_end(ota);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        }
    } else {
        esp_ota_abort(ota);
    }

    if (err != ESP_OK) {
        /* Do not leave half an app image that could look bootable. */
        (void)esp_partition_erase_range(part, 0, part->size);
    } else {
        ESP_LOGI(TAG, "sideload image installed: %u bytes", (unsigned)size);
    }
    return err;
}

void pod_sideload_reboot(bool persist)
{
    bootctl_t ctl;
    memset(&ctl, 0, sizeof(ctl));
    ctl.fields.partition = BOOTCTL_TARGET_APP;
    ctl.fields.flags = persist ? 1 : 0; /* bit0: persist until POR */
    ctl.fields.magic = BOOTCTL_MAGIC;
    REG_WRITE(BOOTCTL_REG, ctl.reg);
    ESP_LOGI(TAG, "rebooting to sideload app (ota_0), persist=%d rtc=0x%08x",
             persist, (unsigned)ctl.reg);
    esp_restart();
}
