/*
 * SPDX-License-Identifier: MIT
 *
 * LVGL 9 display/touch port for the CO5300 QSPI panel.
 *
 * LVGL renders into an 80-line PSRAM partial buffer. The flush callback packs
 * each area into strips that fit a single persistent internal DMA buffer, so
 * the SPI driver never has to allocate a private bounce buffer per transfer.
 */

#pragma once

#include "esp_err.h"
#include "esp_lcd_types.h"
#include "esp_lcd_touch.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t pod_display_init(esp_lcd_panel_handle_t panel,
                           esp_lcd_panel_io_handle_t panel_io,
                           esp_lcd_touch_handle_t touch,
                           lv_display_t **display_out);

esp_err_t pod_display_start(void);

/* Pause/resume only LVGL's display refresh timer.  Application timers and
 * playback logic continue to run via lv_timer_handler(). */
void pod_display_set_refresh_paused(bool paused);

/* Panel SPI/QSPI clock selected when the panel IO was created.  The value is
 * reported by main after display_touch_init(); it cannot be changed at run
 * time because esp_lcd_panel_io_spi fixes the clock per SPI device. */
void pod_display_note_spi_clock_mhz(int mhz);
int pod_display_spi_clock_mhz(void);

/* Read raw RGB888 pixels from the CO5300 frame memory.  x/y are panel RAM
 * coordinates (not LVGL coordinates), row-major BGR bytes. */
esp_err_t pod_display_read_gram(int x, int y, int width, int height,
                                uint8_t *rgb, size_t rgb_size);

typedef struct {
    bool valid;
    /* 9-point quadratic fit in normalized raw coordinates:
     *   u = (raw_x - 230) / 160, v = (raw_y - 230) / 160
     *   screen_x = x_coef[0] + x_coef[1]*u + x_coef[2]*v
     *            + x_coef[3]*u*u + x_coef[4]*u*v + x_coef[5]*v*v
     *   screen_y uses y_coef[] analogously. */
    float x_coef[6];
    float y_coef[6];
} pod_touch_calibration_t;

/* Raw -> screen mapping: 9-point quadratic in normalized raw coordinates. */
void pod_display_touch_calibration_get(pod_touch_calibration_t *out);
esp_err_t pod_display_touch_calibration_set(const pod_touch_calibration_t *cal);
esp_err_t pod_display_touch_calibration_reset(void);

/* Last raw CST820 coordinate read by the LVGL input callback. */
bool pod_display_get_last_raw_touch(uint16_t *x, uint16_t *y);

#ifdef __cplusplus
}
#endif
