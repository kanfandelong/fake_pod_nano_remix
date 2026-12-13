/*
 * POD NANO 鈥?hardware bring-up + LVGL entry point.
 *
 * Stage 1: display/touch/LVGL sanity check. The full UI lives in
 * components/pod_ui and is attached once the panel is proven.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "esp_pm.h"

#include "driver/spi_master.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_cst820.h"

#include "lvgl.h"
#include "pod_display.h"
#include "cs43131.h"
#include "pod_debug.h"
#include "pod_storage.h"
#include "pod_font.h"
#include "pod_audio.h"
#include "pod_dac2.h"
#include "pod_ui.h"

#include "co5300_init_cmds.h"

static const char *TAG = "pod_nano";

/* -------------------------------------------------------------------------- */
/* Hardware pin map (from the project pinmap)                                  */
/* -------------------------------------------------------------------------- */

#define LCD_CS_GPIO GPIO_NUM_8
#define LCD_SCK_GPIO GPIO_NUM_9
#define LCD_D0_GPIO GPIO_NUM_10
#define LCD_D1_GPIO GPIO_NUM_11
#define LCD_D2_GPIO GPIO_NUM_12
#define LCD_D3_GPIO GPIO_NUM_13
#define LCD_RST_GPIO GPIO_NUM_7
#define LCD_TE_GPIO GPIO_NUM_6

#define TOUCH_I2C_PORT I2C_NUM_0
#define TOUCH_I2C_SCL GPIO_NUM_2
#define TOUCH_I2C_SDA GPIO_NUM_3
#define TOUCH_RST_GPIO GPIO_NUM_5
#define TOUCH_INT_GPIO GPIO_NUM_4
#define TOUCH_I2C_HZ (400 * 1000)

#define LCD_HOST SPI2_HOST
#define LCD_PIXEL_CLOCK_HZ_40M (40 * 1000 * 1000)
#define LCD_PIXEL_CLOCK_HZ_80M (80 * 1000 * 1000)
#define LCD_H_RES 460
#define LCD_V_RES 460
#define LCD_X_GAP 10
#define LCD_Y_GAP 0
/* 24-bit RGB888, 24 lines = 33,120 bytes. This must stay small enough for
 * the SPI driver's internal DMA private TX buffer; 80 lines needs 110 KB and
 * fails on this board once the UI heap is populated. */
#define LCD_DRAW_BUF_LINES 24

static i2c_master_bus_handle_t s_i2c_bus;

esp_err_t pod_i2c_bus_init(void)
{
    if (s_i2c_bus)
    {
        return ESP_OK;
    }

    const i2c_master_bus_config_t bus_cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = TOUCH_I2C_PORT,
        .scl_io_num = TOUCH_I2C_SCL,
        .sda_io_num = TOUCH_I2C_SDA,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
}

i2c_master_bus_handle_t pod_i2c_bus(void)
{
    return s_i2c_bus;
}

/* Experimental display clock.  The panel IO clock is fixed when the SPI
 * device is created, so this is read once before the panel comes up; the
 * Settings switch stores "disp80" and asks for a restart. */
static int display_spi_clock_hz(void)
{
    uint8_t fast = 0;
    nvs_handle_t h;
    if (nvs_open("podcfg", NVS_READONLY, &h) == ESP_OK)
    {
        (void)nvs_get_u8(h, "disp80", &fast);
        nvs_close(h);
    }
    return fast ? LCD_PIXEL_CLOCK_HZ_80M : LCD_PIXEL_CLOCK_HZ_40M;
}

static esp_err_t display_touch_init(esp_lcd_panel_handle_t *panel_out,
                                    esp_lcd_panel_io_handle_t *io_out,
                                    esp_lcd_touch_handle_t *touch_out)
{
    ESP_RETURN_ON_ERROR(pod_i2c_bus_init(), TAG, "i2c bus");

    const spi_bus_config_t bus_config = CO5300_PANEL_BUS_QSPI_CONFIG(
        LCD_SCK_GPIO, LCD_D0_GPIO, LCD_D1_GPIO, LCD_D2_GPIO, LCD_D3_GPIO,
        LCD_H_RES * LCD_DRAW_BUF_LINES * 3);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_config, SPI_DMA_CH_AUTO),
                        TAG, "spi bus");

    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_CS_GPIO,
        .dc_gpio_num = -1,
        .spi_mode = 0,
        .pclk_hz = display_spi_clock_hz(),
        .trans_queue_depth = 1,
        .lcd_cmd_bits = 32,
        .lcd_param_bits = 8,
        .flags.quad_mode = true,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST,
                                                 &io_config, io_out),
                        TAG, "panel io");
    ESP_LOGI(TAG, "CO5300 QSPI clock: %d MHz",
             (int)(io_config.pclk_hz / (1000 * 1000)));
    pod_display_note_spi_clock_mhz((int)(io_config.pclk_hz / (1000 * 1000)));

    const co5300_vendor_config_t vendor_config = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = lcd_init_cmds_size,
        .flags.use_qspi_interface = 1,
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        /* LVGL RGB888 is stored B,G,R; the CO5300 RGB888 path expects the
         * panel's BGR element order to compensate. */
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 24,
        .reset_gpio_num = LCD_RST_GPIO,
        .vendor_config = (void *)&vendor_config,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_co5300(*io_out, &panel_config, panel_out),
                        TAG, "co5300 panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(*panel_out), TAG, "panel reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(*panel_out), TAG, "panel init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(*panel_out, LCD_X_GAP, LCD_Y_GAP),
                        TAG, "panel gap");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(*panel_out, true), TAG, "panel on");
    /* Keep the backlight off until the first boot frame is fully rendered,
     * so boot.img (or the fallback splash) is the first visible screen. */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_co5300_set_brightness(*panel_out, 0),
                        TAG, "brightness");

    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_CST820_CONFIG();
    tp_io_config.scl_speed_hz = TOUCH_I2C_HZ;
    esp_lcd_panel_io_handle_t tp_io = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_i2c_bus, &tp_io_config, &tp_io),
                        TAG, "touch io");

    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = LCD_H_RES,
        .y_max = LCD_V_RES,
        .rst_gpio_num = TOUCH_RST_GPIO,
        .int_gpio_num = TOUCH_INT_GPIO,
        .levels = {.reset = 0, .interrupt = 0},
        .flags = {.swap_xy = 0, .mirror_x = 0, .mirror_y = 0},
    };
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_cst820(tp_io, &tp_cfg, touch_out),
                        TAG, "cst820");
    return ESP_OK;
}

static void touch_test_cb(lv_event_t *event)
{
    lv_obj_t *label = (lv_obj_t *)lv_event_get_user_data(event);
    static uint32_t taps;
    taps++;
    lv_label_set_text_fmt(label, "TOUCH OK  %u", (unsigned)taps);
    ESP_LOGI(TAG, "touch test tap #%u", (unsigned)taps);
}

static void build_bringup_screen(lv_display_t *disp)
{
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    lv_obj_clean(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x050506), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(scr, lv_color_hex(0x2A2A2E), 0);
    lv_obj_set_style_border_width(scr, 1, 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "POD NANO");
    lv_obj_set_style_text_color(title, lv_color_hex(0xF4F1EA), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 92);

    lv_obj_t *sub = lv_label_create(scr);
    lv_label_set_text(sub, "460 x 460  |  display + touch + LVGL");
    lv_obj_set_style_text_color(sub, lv_color_hex(0x8A8882), 0);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_14, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 132);

    /* Orientation / safe-area markers. */
    lv_obj_t *tl = lv_label_create(scr);
    lv_label_set_text(tl, "TL");
    lv_obj_set_style_text_color(tl, lv_color_hex(0x5E5E66), 0);
    lv_obj_set_style_text_font(tl, &lv_font_montserrat_14, 0);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 6, 4);

    lv_obj_t *br = lv_label_create(scr);
    lv_label_set_text(br, "BR");
    lv_obj_set_style_text_color(br, lv_color_hex(0x5E5E66), 0);
    lv_obj_set_style_text_font(br, &lv_font_montserrat_14, 0);
    lv_obj_align(br, LV_ALIGN_BOTTOM_RIGHT, -6, -4);

    lv_obj_t *dot = lv_obj_create(scr);
    lv_obj_set_size(dot, 54, 54);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0xFF7A67), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_align(dot, LV_ALIGN_CENTER, 0, 2);

    lv_obj_t *touch_label = lv_label_create(scr);
    lv_label_set_text(touch_label, "TOUCH TEST");
    lv_obj_set_style_text_color(touch_label, lv_color_hex(0x0B0B0C), 0);
    lv_obj_set_style_text_font(touch_label, &lv_font_montserrat_14, 0);
    lv_obj_center(touch_label);

    lv_obj_t *touch_btn = lv_button_create(scr);
    lv_obj_set_size(touch_btn, 220, 58);
    lv_obj_set_style_radius(touch_btn, 18, 0);
    lv_obj_set_style_bg_color(touch_btn, lv_color_hex(0xF4F1EA), 0);
    lv_obj_set_style_bg_opa(touch_btn, LV_OPA_COVER, 0);
    lv_obj_align(touch_btn, LV_ALIGN_CENTER, 0, 2);
    lv_obj_add_event_cb(touch_btn, touch_test_cb, LV_EVENT_CLICKED, touch_label);

    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, "Tap test: button must increment.");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x5E5E66), 0);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -94);
}

/* -------------------------------------------------------------------------- */
/* Early boot screen                                                           */
/* -------------------------------------------------------------------------- */

#define BOOT_W 460
#define BOOT_H 460
#define BOOT_BGR_BYTES ((size_t)BOOT_W * BOOT_H * 3)
#define BOOT_BGRA_BYTES ((size_t)BOOT_W * BOOT_H * 4)
#define BOOT_RGB565_BYTES ((size_t)BOOT_W * BOOT_H * 2)

extern const uint8_t _binary_enter_splash_day_bgr_bin_start[] asm("_binary_enter_splash_day_bgr_bin_start");
extern const uint8_t _binary_enter_splash_day_bgr_bin_end[] asm("_binary_enter_splash_day_bgr_bin_end");

typedef enum
{
    BOOT_STAGE_BOOT = 0,
    BOOT_STAGE_DISPLAY,
    BOOT_STAGE_STORAGE,
    BOOT_STAGE_SPLASH,
    BOOT_STAGE_FONTS,
    BOOT_STAGE_DAC,
    BOOT_STAGE_AUDIO,
    BOOT_STAGE_DAC2,
    BOOT_STAGE_UI,
    BOOT_STAGE_READY,
} boot_stage_t;

static const char *const s_boot_stage_names[] = {
    "BOOT",
    "DISPLAY",
    "STORAGE",
    "SPLASH",
    "FONTS",
    "DAC",
    "AUDIO",
    "DAC2",
    "UI",
    "READY",
};

static volatile boot_stage_t s_boot_stage;
static lv_obj_t *s_boot_status;
static lv_obj_t *s_boot_bar;
static lv_obj_t *s_boot_panel;
static lv_timer_t *s_boot_timer;
static lv_image_dsc_t s_boot_dsc;
static uint8_t *s_boot_owned_image;

static void boot_stage_set(boot_stage_t stage)
{
    s_boot_stage = stage;
}

static void boot_status_refresh(void)
{
    if (!s_boot_status)
        return;
    boot_stage_t stage = s_boot_stage;
    if ((int)stage < 0 || stage >= (int)(sizeof(s_boot_stage_names) /
                                         sizeof(s_boot_stage_names[0])))
    {
        stage = BOOT_STAGE_READY;
    }
    lv_label_set_text_fmt(s_boot_status, "> %s", s_boot_stage_names[stage]);
    if (s_boot_bar)
    {
        lv_bar_set_value(s_boot_bar, (int)stage * 100 / (int)(sizeof(s_boot_stage_names) / sizeof(s_boot_stage_names[0]) - 2u),
                         LV_ANIM_ON);
    }
}

static void boot_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    boot_status_refresh();
}

static uint8_t *boot_read_file(const char *path, size_t size)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    uint8_t *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!buf)
    {
        fclose(fp);
        return NULL;
    }
    bool ok = fread(buf, 1, size, fp) == size;
    fclose(fp);
    if (!ok)
    {
        heap_caps_free(buf);
        return NULL;
    }
    return buf;
}

static uint8_t *boot_image_load(void)
{
    const char *path = "/sdcard/night7/boot.img";
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return NULL;
    size_t size = (size_t)st.st_size;

    if (size == BOOT_BGR_BYTES)
    {
        uint8_t *buf = boot_read_file(path, size);
        if (buf)
            ESP_LOGI(TAG, "boot.img: %u-byte BGR", (unsigned)size);
        return buf;
    }

    if (size == BOOT_BGRA_BYTES)
    {
        uint8_t *src = boot_read_file(path, size);
        if (!src)
            return NULL;
        uint8_t *dst = heap_caps_malloc(BOOT_BGR_BYTES, MALLOC_CAP_SPIRAM);
        if (dst)
        {
            for (size_t i = 0; i < (size_t)BOOT_W * BOOT_H; i++)
            {
                dst[i * 3 + 0] = src[i * 4 + 0];
                dst[i * 3 + 1] = src[i * 4 + 1];
                dst[i * 3 + 2] = src[i * 4 + 2];
            }
        }
        heap_caps_free(src);
        if (dst)
            ESP_LOGI(TAG, "boot.img: BGRA converted to BGR");
        return dst;
    }

    if (size == BOOT_RGB565_BYTES)
    {
        uint8_t *src = boot_read_file(path, size);
        if (!src)
            return NULL;
        uint8_t *dst = heap_caps_malloc(BOOT_BGR_BYTES, MALLOC_CAP_SPIRAM);
        if (dst)
        {
            const uint16_t *p = (const uint16_t *)src;
            for (size_t i = 0; i < (size_t)BOOT_W * BOOT_H; i++)
            {
                uint16_t v = p[i];
                dst[i * 3 + 0] = (uint8_t)((v & 0x1Fu) << 3);
                dst[i * 3 + 1] = (uint8_t)(((v >> 5) & 0x3Fu) << 2);
                dst[i * 3 + 2] = (uint8_t)(((v >> 11) & 0x1Fu) << 3);
            }
        }
        heap_caps_free(src);
        if (dst)
            ESP_LOGI(TAG, "boot.img: RGB565 converted to BGR");
        return dst;
    }

    ESP_LOGW(TAG, "boot.img ignored: %u bytes (expected %u BGR)",
             (unsigned)size, (unsigned)BOOT_BGR_BYTES);
    return NULL;
}

static void boot_screen_show(lv_display_t *disp, const uint8_t *image,
                             bool is_boot_image)
{
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    lv_obj_clean(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x050506), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    s_boot_status = NULL;
    s_boot_bar = NULL;
    s_boot_panel = NULL;
    s_boot_timer = NULL;

    if (image)
    {
        memset(&s_boot_dsc, 0, sizeof(s_boot_dsc));
        s_boot_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_boot_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
        s_boot_dsc.header.w = BOOT_W;
        s_boot_dsc.header.h = BOOT_H;
        s_boot_dsc.header.stride = BOOT_W * 3;
        s_boot_dsc.data_size = BOOT_BGR_BYTES;
        s_boot_dsc.data = image;
        lv_obj_t *img = lv_image_create(scr);
        lv_image_set_src(img, &s_boot_dsc);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    }

    if (is_boot_image)
        return;

    lv_obj_t *panel = lv_obj_create(scr);
    s_boot_panel = panel;
    lv_obj_set_size(panel, 428, 196);
    lv_obj_set_pos(panel, 16, 248);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x050506), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_80, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x5E5E66), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, 14, 0);
    lv_obj_set_style_pad_all(panel, 14, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    /* The first frames show the splash image alone; the status panel is
     * revealed after the boot animation pause. */
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "POD NANO  /  BOOT");
    lv_obj_set_style_text_color(title, lv_color_hex(0xF4F1EA), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);

    lv_obj_t *sub = lv_label_create(panel);
    lv_label_set_text(sub, "initializing...");
    lv_obj_set_style_text_color(sub, lv_color_hex(0x8A8882), 0);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_14, 0);
    lv_obj_set_pos(sub, 0, 30);

    s_boot_status = lv_label_create(panel);
    lv_obj_set_style_text_color(s_boot_status, lv_color_hex(0x9FD8A0), 0);
    lv_obj_set_style_text_font(s_boot_status, &lv_font_montserrat_16, 0);
    lv_obj_set_pos(s_boot_status, 0, 62);
    lv_label_set_text(s_boot_status, "> BOOT");

    lv_obj_t *hint = lv_label_create(panel);
    lv_label_set_text(hint, "boot.img: fallback splash");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x5E5E66), 0);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_pos(hint, 0, 96);

    s_boot_bar = lv_bar_create(panel);
    lv_obj_set_size(s_boot_bar, 388, 8);
    lv_obj_set_pos(s_boot_bar, 0, 142);
    lv_bar_set_range(s_boot_bar, 0, 100);
    lv_obj_set_style_anim_duration(s_boot_bar, 300, 0);
    lv_obj_set_style_bg_color(s_boot_bar, lv_color_hex(0x2A2A2E),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_boot_bar, lv_color_hex(0x9FD8A0),
                              LV_PART_INDICATOR);

    s_boot_timer = lv_timer_create(boot_timer_cb, 100, NULL);
    boot_status_refresh();
}

static void boot_status_panel_show(void)
{
    if (!s_boot_panel)
        return;
    lv_obj_remove_flag(s_boot_panel, LV_OBJ_FLAG_HIDDEN);
    boot_status_refresh();
}

static void boot_screen_stop(void)
{
    if (s_boot_timer)
    {
        lv_timer_delete(s_boot_timer);
        s_boot_timer = NULL;
    }
    s_boot_status = NULL;
    s_boot_bar = NULL;
    s_boot_panel = NULL;
}

/* -------------------------------------------------------------------------- */
/* SD-card retry screen                                                        */
/* -------------------------------------------------------------------------- */

static volatile bool s_sd_retry_requested;
static volatile bool s_sd_retry_success;
static lv_obj_t *s_sd_retry_status;
static lv_obj_t *s_sd_retry_btn;

static void sd_retry_click_cb(lv_event_t *event)
{
    (void)event;
    if (s_sd_retry_requested)
        return;
    s_sd_retry_requested = true;
    if (s_sd_retry_btn)
    {
        lv_obj_add_state(s_sd_retry_btn, LV_STATE_DISABLED);
    }
}

static void sd_retry_screen_show(lv_display_t *disp, const uint8_t *image,
                                 esp_err_t err)
{
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    lv_obj_clean(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x050506), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    if (image)
    {
        memset(&s_boot_dsc, 0, sizeof(s_boot_dsc));
        s_boot_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_boot_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
        s_boot_dsc.header.w = BOOT_W;
        s_boot_dsc.header.h = BOOT_H;
        s_boot_dsc.header.stride = BOOT_W * 3;
        s_boot_dsc.data_size = BOOT_BGR_BYTES;
        s_boot_dsc.data = image;
        lv_obj_t *img = lv_image_create(scr);
        lv_image_set_src(img, &s_boot_dsc);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    }

    lv_obj_t *panel = lv_obj_create(scr);
    lv_obj_set_size(panel, 428, 126);
    lv_obj_set_pos(panel, 16, 220);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x050506), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_90, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0xFF7A67), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, 14, 0);
    lv_obj_set_style_pad_all(panel, 14, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "TF CARD MOUNT FAILED");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFF7A67), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);

    lv_obj_t *hint = lv_label_create(panel);
    lv_label_set_text(hint, "Insert the card, then tap the arrow to retry.");
    lv_obj_set_style_text_color(hint, lv_color_hex(0xC8C6C0), 0);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_pos(hint, 0, 34);

    s_sd_retry_status = lv_label_create(panel);
    lv_label_set_text_fmt(s_sd_retry_status, "%s", esp_err_to_name(err));
    lv_obj_set_style_text_color(s_sd_retry_status, lv_color_hex(0x8A8882), 0);
    lv_obj_set_style_text_font(s_sd_retry_status, &lv_font_montserrat_12, 0);
    lv_obj_set_pos(s_sd_retry_status, 0, 64);

    /* Circular retry button in the bottom-right corner. */
    s_sd_retry_btn = lv_button_create(scr);
    lv_obj_set_size(s_sd_retry_btn, 68, 68);
    lv_obj_set_style_radius(s_sd_retry_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_sd_retry_btn, lv_color_hex(0xFF7A67), 0);
    lv_obj_set_style_bg_opa(s_sd_retry_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(s_sd_retry_btn, 0, 0);
    lv_obj_align(s_sd_retry_btn, LV_ALIGN_BOTTOM_RIGHT, -18, -18);
    lv_obj_add_event_cb(s_sd_retry_btn, sd_retry_click_cb, LV_EVENT_CLICKED,
                        NULL);

    lv_obj_t *arrow = lv_label_create(s_sd_retry_btn);
    lv_label_set_text(arrow, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(arrow, lv_color_hex(0x1A120F), 0);
    lv_obj_set_style_text_font(arrow, &lv_font_montserrat_28, 0);
    lv_obj_center(arrow);

    s_sd_retry_requested = false;
    s_sd_retry_success = false;
}

void app_main(void)
{
    ESP_LOGI(TAG, "POD NANO starting on ESP-IDF %s", esp_get_idf_version());

    /* NVS is needed before the panel IO is created to read the experimental
     * QSPI clock.  pod_storage_init() calls nvs_flash_init() again later and
     * handles partition erasure, so a failure here just falls back to 40 MHz. */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK)
    {
        ESP_LOGW(TAG, "early nvs init: %s", esp_err_to_name(nvs_err));
    }

    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t panel_io = NULL;
    esp_lcd_touch_handle_t touch = NULL;
    lv_display_t *disp = NULL;
    bool display_ready = false;
    bool lvgl_started = false;
    boot_stage_set(BOOT_STAGE_DISPLAY);
    ESP_ERROR_CHECK(display_touch_init(&panel, &panel_io, &touch));

    size_t fallback_len = (size_t)(_binary_enter_splash_day_bgr_bin_end -
                                   _binary_enter_splash_day_bgr_bin_start);
    const uint8_t *fallback_frame =
        fallback_len >= BOOT_BGR_BYTES ? _binary_enter_splash_day_bgr_bin_start
                                       : NULL;

    /* SD must be mounted before we can decide between boot.img and the
     * built-in day splash.  The panel stays dark during this short window.
     * If the card is missing, boot stops here and the retry screen takes
     * over instead of continuing into a UI with no library. */
    boot_stage_set(BOOT_STAGE_STORAGE);
    esp_err_t storage_err = pod_storage_init();
    if (storage_err != ESP_OK)
    {
        ESP_LOGW(TAG, "storage init paused: %s; waiting for card retry",
                 esp_err_to_name(storage_err));

        ESP_ERROR_CHECK(pod_display_init(panel, panel_io, touch, &disp));
        display_ready = true;
        sd_retry_screen_show(disp, fallback_frame, storage_err);
        lv_refr_now(disp);
            (void)esp_lcd_panel_co5300_set_brightness(panel, 80);
        ESP_ERROR_CHECK(pod_display_start());
        lvgl_started = true;

        while (!s_sd_retry_success)
        {
            if (!s_sd_retry_requested)
            {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            s_sd_retry_requested = false;

            lv_lock();
            if (s_sd_retry_status)
            {
                lv_label_set_text(s_sd_retry_status, "Retrying microSD...");
            }
            lv_unlock();

            esp_err_t retry_err = pod_storage_init();
            if (retry_err == ESP_OK)
            {
                s_sd_retry_success = true;
                lv_lock();
                if (s_sd_retry_status)
                {
                    lv_label_set_text(s_sd_retry_status,
                                      "microSD mounted. Continuing boot...");
                    lv_obj_set_style_text_color(s_sd_retry_status,
                                                lv_color_hex(0x9FD8A0), 0);
                }
                lv_unlock();
                ESP_LOGI(TAG, "microSD mounted after retry");
                break;
            }

            ESP_LOGW(TAG, "microSD retry failed: %s",
                     esp_err_to_name(retry_err));
            lv_lock();
            if (s_sd_retry_status)
            {
                lv_label_set_text_fmt(s_sd_retry_status,
                                      "Still failing (%s). Check the card.",
                                      esp_err_to_name(retry_err));
                lv_obj_set_style_text_color(s_sd_retry_status,
                                            lv_color_hex(0xFF7A67), 0);
            }
            if (s_sd_retry_btn)
            {
                lv_obj_remove_state(s_sd_retry_btn, LV_STATE_DISABLED);
            }
            lv_unlock();
        }
    }

    boot_stage_set(BOOT_STAGE_SPLASH);
    s_boot_owned_image = boot_image_load();
    const uint8_t *boot_frame = s_boot_owned_image;
    bool is_boot_image = boot_frame != NULL;
    if (!boot_frame)
    {
        boot_frame = fallback_frame;
    }

    if (!display_ready)
    {
        ESP_ERROR_CHECK(pod_display_init(panel, panel_io, touch, &disp));
        display_ready = true;
    }

    lv_lock();
    boot_screen_show(disp, boot_frame, is_boot_image);
    lv_refr_now(disp);
    lv_unlock();
    (void)esp_lcd_panel_co5300_set_brightness(panel, 80);

    /* First show the splash image alone for a few hundred milliseconds,
     * then reveal the boot status panel and continue initialization. */
    vTaskDelay(pdMS_TO_TICKS(2000));

    lv_lock();
    boot_status_panel_show();
    lv_unlock();

    if (!lvgl_started)
    {
        ESP_ERROR_CHECK(pod_display_start());
    }
    vTaskDelay(250);
    boot_stage_set(BOOT_STAGE_FONTS);
    esp_err_t font_err = pod_font_init();
    if (font_err != ESP_OK)
    {
        ESP_LOGW(TAG, "font partition unavailable: %s", esp_err_to_name(font_err));
    }

    cs43131_config_t dac_cfg = {
        .i2c_bus = s_i2c_bus,
        .i2c_addr = 0, /* auto-detect 0x30/0x31 after reset */
        .reset_gpio = GPIO_NUM_41,
        .sample_rate = 48000,
        .asp_master = false,
        .volume_db = 0.0f,
    };
    vTaskDelay(250);
    boot_stage_set(BOOT_STAGE_DAC);
    esp_err_t dac_err = cs43131_init(&dac_cfg);
    if (dac_err != ESP_OK)
    {
        ESP_LOGW(TAG, "CS43131 init failed (%s); continuing without DAC",
                 esp_err_to_name(dac_err));
    }

    vTaskDelay(250);
    boot_stage_set(BOOT_STAGE_AUDIO);
    esp_err_t audio_err = pod_audio_init();
    if (audio_err != ESP_OK)
    {
        ESP_LOGW(TAG, "audio init failed: %s", esp_err_to_name(audio_err));
    }

    vTaskDelay(250);
    boot_stage_set(BOOT_STAGE_DAC2);
    esp_err_t dac2_err = pod_dac2_init();
    if (dac2_err != ESP_OK)
    {
        ESP_LOGW(TAG, "DAC2 init failed: %s", esp_err_to_name(dac2_err));
    }
    else
    {
        pod_audio_set_pcm_cb(pod_dac2_feed_pcm, NULL);
    }

    vTaskDelay(250);
    boot_stage_set(BOOT_STAGE_UI);
    vTaskDelay(250);

    /* pod_ui_start() now builds the UI on a hidden screen.  Keep the boot
     * screen active so the progress bar can reach 100% before the swap. */
    lv_lock();
    esp_err_t ui_err = pod_ui_start(disp, panel);
    lv_unlock();

    if (ui_err != ESP_OK)
    {
        ESP_LOGW(TAG, "pod_ui_start failed (%s); using bring-up screen",
                 esp_err_to_name(ui_err));
        lv_lock();
        boot_screen_stop();
        build_bringup_screen(disp);
        lv_unlock();
    }
    else
    {
        boot_stage_set(BOOT_STAGE_READY);
        vTaskDelay(pdMS_TO_TICKS(400));
        lv_lock();
        lv_obj_t *boot_scr = lv_display_get_screen_active(disp);
        boot_screen_stop();
        pod_ui_activate();
        if (boot_scr)
        {
            lv_obj_delete(boot_scr);
        }
        lv_unlock();
    }

    if (s_boot_owned_image)
    {
        heap_caps_free(s_boot_owned_image);
        s_boot_owned_image = NULL;
    }
    ESP_LOGI(TAG, "UI ready");

    esp_err_t dbg_err = pod_debug_start(s_i2c_bus);
    if (dbg_err != ESP_OK)
    {
        ESP_LOGW(TAG, "debug console unavailable: %s", esp_err_to_name(dbg_err));
    }

    esp_pm_config_t pm_config = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 80,
        .light_sleep_enable = true};
    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
}
