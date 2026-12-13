/*
 * SPDX-License-Identifier: MIT
 */

#include "pod_display.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "pod_display";

#define DISP_W 460
#define DISP_H 460
/* The flush callback is synchronous, so a second full-screen PSRAM buffer
 * bought no overlap.  An 80-line partial buffer keeps the same DMA chunking
 * while freeing ~1 MB of PSRAM and improving cache locality. */
#define DRAW_BUF_LINES 460
/* 16 lines = 22 KB instead of 33 KB of internal DMA staging RAM.  The extra
 * SPI transactions are cheap compared with losing 11 KB of the LVGL heap. */
#define DMA_CHUNK_LINES 10

#define DRAW_BUF_BYTES (DISP_W * DRAW_BUF_LINES * 3)
#define DMA_BUF_BYTES  (DISP_W * DMA_CHUNK_LINES * 3)

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_panel_io;
static esp_lcd_touch_handle_t s_touch;

static lv_display_t *s_display;
static lv_indev_t *s_indev;
static SemaphoreHandle_t s_flush_done;
static uint8_t *s_draw_buf_a;
static uint8_t *s_draw_buf_b;
static uint8_t *s_dma_buf;
static bool s_refresh_paused;
static int s_spi_clock_mhz = 40;

#define TOUCH_CAL_NS "podtouch"
#define TOUCH_CAL_KEY "calibration"
#define TOUCH_CAL_MAGIC 0x5443414Cu /* TCAL */
#define TOUCH_CAL_VERSION 3u
#define TOUCH_CAL_CENTER 230.0f
#define TOUCH_CAL_SCALE  160.0f

typedef struct {
    uint32_t magic;
    uint32_t version;
    float coef[12]; /* x0..x5, y0..y5 */
} touch_cal_nvs_t;

/* Version 2 stored a 2x3 affine mapping. */
typedef struct {
    uint32_t magic;
    uint32_t version;
    float coef[6];
} touch_cal_v2_t;

/* Version 1 stored a pure scale/offset mapping. */
typedef struct {
    uint32_t magic;
    uint32_t version;
    float x_scale;
    float x_offset;
    float y_scale;
    float y_offset;
} touch_cal_v1_t;

static pod_touch_calibration_t s_touch_cal = {
    .valid = false,
    .x_coef = {TOUCH_CAL_CENTER, TOUCH_CAL_SCALE, 0, 0, 0, 0},
    .y_coef = {TOUCH_CAL_CENTER, 0, TOUCH_CAL_SCALE, 0, 0, 0},
};
static volatile uint16_t s_last_raw_x;
static volatile uint16_t s_last_raw_y;
static volatile bool s_last_raw_valid;

static bool touch_cal_valid(const pod_touch_calibration_t *cal)
{
    if (!cal) return false;
    for (int i = 0; i < 6; i++) {
        if (!isfinite(cal->x_coef[i]) || !isfinite(cal->y_coef[i]) ||
            fabsf(cal->x_coef[i]) > 4096.0f ||
            fabsf(cal->y_coef[i]) > 4096.0f) {
            return false;
        }
    }
    /* Jacobian at the center in normalized coordinates; a healthy panel has
     * roughly (160*scale)^2 here, so allow the full quadratic range. */
    const float det = cal->x_coef[1] * cal->y_coef[2] -
                      cal->x_coef[2] * cal->y_coef[1];
    return fabsf(det) > 1.0f && fabsf(det) < 1.0e6f;
}

/* Convert an old raw-space affine mapping into the normalized quadratic
 * representation used by version 3. */
static void affine_to_quad(float xa, float xb, float xc,
                           float ya, float yb, float yc, float *xo, float *yo)
{
    xo[0] = xa * TOUCH_CAL_CENTER + xb * TOUCH_CAL_CENTER + xc;
    xo[1] = xa * TOUCH_CAL_SCALE;
    xo[2] = xb * TOUCH_CAL_SCALE;
    xo[3] = 0.0f;
    xo[4] = 0.0f;
    xo[5] = 0.0f;
    yo[0] = ya * TOUCH_CAL_CENTER + yb * TOUCH_CAL_CENTER + yc;
    yo[1] = ya * TOUCH_CAL_SCALE;
    yo[2] = yb * TOUCH_CAL_SCALE;
    yo[3] = 0.0f;
    yo[4] = 0.0f;
    yo[5] = 0.0f;
}

static void touch_cal_load(void)
{
    nvs_handle_t h;
    if (nvs_open(TOUCH_CAL_NS, NVS_READONLY, &h) != ESP_OK) return;

    uint8_t raw[sizeof(touch_cal_nvs_t)] = {0};
    size_t len = sizeof(raw);
    esp_err_t err = nvs_get_blob(h, TOUCH_CAL_KEY, raw, &len);
    nvs_close(h);
    if (err != ESP_OK) return;

    uint32_t magic = 0, version = 0;
    memcpy(&magic, raw, sizeof(magic));
    memcpy(&version, raw + sizeof(magic), sizeof(version));
    if (magic != TOUCH_CAL_MAGIC) return;

    pod_touch_calibration_t cal = {.valid = true};
    if (version == 1u && len == sizeof(touch_cal_v1_t)) {
        touch_cal_v1_t old;
        memcpy(&old, raw, sizeof(old));
        affine_to_quad(old.x_scale, 0, old.x_offset,
                       0, old.y_scale, old.y_offset,
                       cal.x_coef, cal.y_coef);
        ESP_LOGI(TAG, "touch calibration v1 migrated to quadratic");
    } else if (version == 2u && len == sizeof(touch_cal_v2_t)) {
        touch_cal_v2_t old;
        memcpy(&old, raw, sizeof(old));
        affine_to_quad(old.coef[0], old.coef[1], old.coef[2],
                       old.coef[3], old.coef[4], old.coef[5],
                       cal.x_coef, cal.y_coef);
        ESP_LOGI(TAG, "touch calibration v2 migrated to quadratic");
    } else if (version == TOUCH_CAL_VERSION && len == sizeof(touch_cal_nvs_t)) {
        touch_cal_nvs_t b;
        memcpy(&b, raw, sizeof(b));
        memcpy(cal.x_coef, &b.coef[0], sizeof(cal.x_coef));
        memcpy(cal.y_coef, &b.coef[6], sizeof(cal.y_coef));
    } else {
        return;
    }

    if (touch_cal_valid(&cal)) {
        s_touch_cal = cal;
        ESP_LOGI(TAG, "touch calibration loaded (quadratic): "
                 "x0=%.2f x1=%.3f x2=%.3f y0=%.2f y1=%.3f y2=%.3f",
                 cal.x_coef[0], cal.x_coef[1], cal.x_coef[2],
                 cal.y_coef[0], cal.y_coef[1], cal.y_coef[2]);
    }
}

void pod_display_touch_calibration_get(pod_touch_calibration_t *out)
{
    if (out) *out = s_touch_cal;
}

esp_err_t pod_display_touch_calibration_set(const pod_touch_calibration_t *cal)
{
    if (!cal || !touch_cal_valid(cal)) return ESP_ERR_INVALID_ARG;

    s_touch_cal = *cal;
    s_touch_cal.valid = true;

    touch_cal_nvs_t b = {
        .magic = TOUCH_CAL_MAGIC,
        .version = TOUCH_CAL_VERSION,
    };
    memcpy(&b.coef[0], cal->x_coef, sizeof(cal->x_coef));
    memcpy(&b.coef[6], cal->y_coef, sizeof(cal->y_coef));
    nvs_handle_t h;
    esp_err_t err = nvs_open(TOUCH_CAL_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, TOUCH_CAL_KEY, &b, sizeof(b));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "touch calibration saved (quadratic): "
                 "x0=%.2f x1=%.3f x2=%.3f y0=%.2f y1=%.3f y2=%.3f",
                 cal->x_coef[0], cal->x_coef[1], cal->x_coef[2],
                 cal->y_coef[0], cal->y_coef[1], cal->y_coef[2]);
    }
    return err;
}

esp_err_t pod_display_touch_calibration_reset(void)
{
    s_touch_cal = (pod_touch_calibration_t){
        .valid = false,
        .x_coef = {TOUCH_CAL_CENTER, TOUCH_CAL_SCALE, 0, 0, 0, 0},
        .y_coef = {TOUCH_CAL_CENTER, 0, TOUCH_CAL_SCALE, 0, 0, 0},
    };

    nvs_handle_t h;
    esp_err_t err = nvs_open(TOUCH_CAL_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(h, TOUCH_CAL_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "touch calibration reset");
    return err;
}

bool pod_display_get_last_raw_touch(uint16_t *x, uint16_t *y)
{
    if (!s_last_raw_valid) return false;
    if (x) *x = s_last_raw_x;
    if (y) *y = s_last_raw_y;
    return true;
}

static uint32_t tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    BaseType_t hp_task_woken = pdFALSE;
    if (s_flush_done) {
        xSemaphoreGiveFromISR(s_flush_done, &hp_task_woken);
    }
    return hp_task_woken == pdTRUE;
}

static int32_t s_pad_x1 = -1;
static int32_t s_pad_y1;
static int32_t s_pad_y2;

static void rounder_cb(lv_event_t *event)
{
    lv_area_t *area = lv_event_get_param(event);

    /* CO5300 requires an even start coordinate and even width/height. */
    s_pad_x1 = -1;
    if (area->x1 & 1) {
        area->x1--;
        s_pad_x1 = area->x1;
        s_pad_y1 = area->y1;
        s_pad_y2 = area->y2;
    }
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const int x1 = area->x1;
    const int y1 = area->y1;
    const int x2 = area->x2 + 1;
    const int y2 = area->y2 + 1;
    const int width = x2 - x1;
    const int height = y2 - y1;
    const int stride = width * 3;

    /* LVGL's flush pointer addresses the top-left of `area` inside the
     * full-width draw buffer.  Rows are separated by the buffer stride, which
     * is wider than the area for narrow invalidations.  Pack rows into the DMA
     * buffer instead of assuming area-width rows. */
    lv_draw_buf_t *draw_buf = lv_display_get_buf_active(disp);
    uint32_t buffer_stride = draw_buf ? draw_buf->header.stride : DISP_W * 3;
    if (buffer_stride < (uint32_t)stride) buffer_stride = (uint32_t)stride;

    bool fill_left = (s_pad_x1 == x1) &&
                     (y1 <= s_pad_y2) && ((y2 - 1) >= s_pad_y1) &&
                     (stride >= 6);

    for (int row = 0; row < height; row += DMA_CHUNK_LINES) {
        int lines = height - row;
        if (lines > DMA_CHUNK_LINES) {
            lines = DMA_CHUNK_LINES;
        }

        for (int line = 0; line < lines; line++) {
            memcpy(s_dma_buf + (size_t)line * stride,
                   px_map + (size_t)(row + line) * buffer_stride,
                   (size_t)stride);
        }
        if (fill_left) {
            /* The even-aligned window gained one column on the left.  Fill
             * that column from the first real column instead of leaving the
             * black/uninitialized pixel on the panel. */
            for (int line = 0; line < lines; line++) {
                memcpy(s_dma_buf + (size_t)line * stride,
                       s_dma_buf + (size_t)line * stride + 3, 3);
            }
        }

        esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, x1, y1 + row,
                                                  x2, y1 + row + lines,
                                                  s_dma_buf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "panel draw chunk failed: %s", esp_err_to_name(err));
            break;
        }

        if (xSemaphoreTake(s_flush_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGE(TAG, "flush chunk timeout");
            break;
        }
    }

    s_pad_x1 = -1;
    lv_display_flush_ready(disp);
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (!s_touch) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    esp_lcd_touch_read_data(s_touch);
    esp_lcd_touch_point_data_t point = {0};
    uint8_t point_num = 0;
    esp_err_t err = esp_lcd_touch_get_data(s_touch, &point, &point_num, 1);
    if (err == ESP_OK && point_num > 0) {
        s_last_raw_x = point.x;
        s_last_raw_y = point.y;
        s_last_raw_valid = true;

        int32_t x = point.x;
        int32_t y = point.y;
        if (s_touch_cal.valid) {
            const float u = ((float)x - TOUCH_CAL_CENTER) / TOUCH_CAL_SCALE;
            const float v = ((float)y - TOUCH_CAL_CENTER) / TOUCH_CAL_SCALE;
            const float *xc = s_touch_cal.x_coef;
            const float *yc = s_touch_cal.y_coef;
            const float sx = xc[0] + xc[1] * u + xc[2] * v +
                             xc[3] * u * u + xc[4] * u * v + xc[5] * v * v;
            const float sy = yc[0] + yc[1] * u + yc[2] * v +
                             yc[3] * u * u + yc[4] * u * v + yc[5] * v * v;
            x = (int32_t)lroundf(sx);
            y = (int32_t)lroundf(sy);
        }
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x >= DISP_W) x = DISP_W - 1;
        if (y >= DISP_H) y = DISP_H - 1;

        data->point.x = x;
        data->point.y = y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        s_last_raw_valid = false;
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void lvgl_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t delay_ms = lv_timer_handler();
        if (delay_ms < 5) delay_ms = 5;
        if (delay_ms > 20) delay_ms = 20;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

esp_err_t pod_display_init(esp_lcd_panel_handle_t panel,
                           esp_lcd_panel_io_handle_t panel_io,
                           esp_lcd_touch_handle_t touch,
                           lv_display_t **display_out)
{
    if (!panel || !panel_io || !display_out) {
        return ESP_ERR_INVALID_ARG;
    }

    s_panel = panel;
    s_panel_io = panel_io;
    s_touch = touch;
    touch_cal_load();

    s_draw_buf_a = heap_caps_aligned_alloc(64, DRAW_BUF_BYTES,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_draw_buf_b = heap_caps_aligned_alloc(64, DRAW_BUF_BYTES,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_dma_buf = heap_caps_aligned_alloc(64, DMA_BUF_BYTES,
                                        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_flush_done = xSemaphoreCreateBinary();

    if (!s_draw_buf_a || !s_draw_buf_b || !s_dma_buf || !s_flush_done) {
        ESP_LOGE(TAG, "display buffer allocation failed");
        return ESP_ERR_NO_MEM;
    }

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = on_color_trans_done,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_register_event_callbacks(
                            s_panel_io, &cbs, NULL),
                        TAG, "panel io callbacks");

    lv_init();
    lv_tick_set_cb(tick_get_cb);

    s_display = lv_display_create(DISP_W, DISP_H);
    if (!s_display) {
        return ESP_ERR_NO_MEM;
    }
    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB888);
    lv_display_set_buffers(s_display, s_draw_buf_a, s_draw_buf_b,
                           DRAW_BUF_BYTES, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_display, flush_cb);
    lv_display_add_event_cb(s_display, rounder_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    lv_display_set_default(s_display);

    if (s_touch) {
        s_indev = lv_indev_create();
        if (!s_indev) {
            return ESP_ERR_NO_MEM;
        }
        lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(s_indev, touch_read_cb);
        lv_indev_set_display(s_indev, s_display);
    }

    *display_out = s_display;
    ESP_LOGI(TAG, "display ready: %dx%d RGB888, draw=%d lines, DMA=%d lines",
             DISP_W, DISP_H, DRAW_BUF_LINES, DMA_CHUNK_LINES);
    return ESP_OK;
}

void pod_display_note_spi_clock_mhz(int mhz)
{
    if (mhz > 0) s_spi_clock_mhz = mhz;
}

int pod_display_spi_clock_mhz(void)
{
    return s_spi_clock_mhz;
}

void pod_display_set_refresh_paused(bool paused)
{
    if (!s_display || s_refresh_paused == paused) return;
    lv_timer_t *refr = lv_display_get_refr_timer(s_display);
    if (!refr) return;

    if (paused) {
        lv_timer_pause(refr);
    } else {
        lv_timer_resume(refr);
        /* The panel missed every invalidation while paused. */
        lv_obj_invalidate(lv_display_get_screen_active(s_display));
    }
    s_refresh_paused = paused;
}

esp_err_t pod_display_read_gram(int x, int y, int width, int height,
                                uint8_t *rgb, size_t rgb_size)
{
    if (!s_panel_io || !rgb || width <= 0 || height <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (x < 0 || y < 0 || x + width > 1024 || y + height > 1024) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((size_t)width * (size_t)height * 3 > rgb_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t caset[4] = {
        (uint8_t)(x >> 8), (uint8_t)x,
        (uint8_t)((x + width - 1) >> 8), (uint8_t)(x + width - 1),
    };
    uint8_t raset[4] = {
        (uint8_t)(y >> 8), (uint8_t)y,
        (uint8_t)((y + height - 1) >> 8), (uint8_t)(y + height - 1),
    };
    const uint32_t op_write = 0x02u << 24;
    /* CO5300 QSPI read address is {0x00, CMD, 0x00}, not {0,0,CMD}. */
    const uint32_t op_read = (0x03u << 24) | (0x2Eu << 8);

    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_panel_io,
                                                 op_write | 0x2A,
                                                 caset, sizeof(caset)),
                        TAG, "gram CASET");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_panel_io,
                                                 op_write | 0x2B,
                                                 raset, sizeof(raset)),
                        TAG, "gram RASET");
    return esp_lcd_panel_io_rx_param(s_panel_io, op_read | 0x2E, rgb,
                                    (size_t)width * height * 3);
}

esp_err_t pod_display_start(void)
{
    if (!s_display) {
        return ESP_ERR_INVALID_STATE;
    }
    /* TJPGD needs a 4 KB work buffer and image decode runs in this task.
     * External fonts no longer load multi-megabyte tables here, so 14 KB is
     * enough headroom without spending another 4 KB of internal RAM. */
    BaseType_t ok = xTaskCreatePinnedToCore(lvgl_task, "lvgl", 14336, NULL,
                                            5, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

