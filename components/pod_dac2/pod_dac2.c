/*
 * SPDX-License-Identifier: MIT
 *
 * Second I2S DAC for a mono bass shaker.  The decoder's PCM tap is mixed to
 * mono and queued from the decode task; all filtering, gain and I2S writes
 * run on core 1.
 */

#include "pod_dac2.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#include "dsps_biquad.h"
#include "dsps_biquad_gen.h"
#include "dsps_mul.h"

#include "sla0815_waveforms.h"

static const char *TAG = "pod_dac2";

/* pinmap.txt: DAC2 DIN/BCK/LRCK, left channel only. */
#define DAC2_I2S_PORT       I2S_NUM_1
#define DAC2_BCLK_GPIO      44
#define DAC2_LRCK_GPIO      43
#define DAC2_DIN_GPIO       42

#define DAC2_BLOCK          256
#define DAC2_RING_BYTES     4096
#define DAC2_TASK_STACK     4096
#define DAC2_TASK_PRIORITY  4
#define DAC2_TASK_CORE      1
#define DAC2_CUTOFF_MIN_HZ  50
#define DAC2_CUTOFF_MAX_HZ  500
#define DAC2_CUTOFF_DEF_HZ  100
#define DAC2_Q              0.7071f

/* Factory realme RMX3301 SLA0815 waveforms (24 kHz, signed 8-bit).  The
 * CLICK is the full press click; TICK is the light, ultra-sharp effect used
 * by the stock UI for list/encoder steps.  They already contain the attack,
 * decay and braking, so they are played as-is (only resampled). */
typedef struct {
    const int8_t *data;
    size_t length;
    float gain;
    uint32_t gap_us;
} haptic_pcm_t;

static const haptic_pcm_t s_haptic_pcm[] = {
    [POD_DAC2_HAPTIC_PRESS] = {
        .data = pod_haptic_click_24k,
        .length = sizeof(pod_haptic_click_24k),
        .gain = 1.0f,
        .gap_us = 80000,
    },
    [POD_DAC2_HAPTIC_TICK] = {
        .data = pod_haptic_tick_24k,
        .length = sizeof(pod_haptic_tick_24k),
        .gain = 1.2f,
        .gap_us = 25000,
    },
};

#define DAC2_HAPTIC_COUNT (sizeof(s_haptic_pcm) / sizeof(s_haptic_pcm[0]))
#define DAC2_HAPTIC_SRC_RATE 24000

static i2s_chan_handle_t s_tx;
static RingbufHandle_t s_ring;
static TaskHandle_t s_task;

static volatile bool s_enabled;
static volatile pod_dac2_mode_t s_mode = POD_DAC2_MODE_BASS;
static volatile uint8_t s_haptic_req;
static int64_t s_haptic_last_us[DAC2_HAPTIC_COUNT];
static volatile bool s_filter = true;
static volatile bool s_reset;
static volatile uint16_t s_cutoff_hz = DAC2_CUTOFF_DEF_HZ;
static volatile uint32_t s_want_rate = 48000;
static volatile float s_gain_factor = 1.0f;
static uint16_t s_cutoff_applied = DAC2_CUTOFF_DEF_HZ;
static uint32_t s_rate = 48000;
static bool s_i2s_on;
static bool s_filter_applied = true;

static i2s_std_clk_config_t s_clk_cfg;
static float s_coef[5];
static float s_w[2];

static float *s_fin;
static float *s_fout;
static float *s_gain;
static int16_t *s_out;

static const int16_t s_silence[DAC2_BLOCK];

static void dac2_drain(void)
{
    if (!s_ring) return;
    for (;;) {
        size_t size = 0;
        void *item = xRingbufferReceive(s_ring, &size, 0);
        if (!item) break;
        vRingbufferReturnItem(s_ring, item);
    }
}

static esp_err_t dac2_update_filter(void)
{
    float f = (float)s_cutoff_hz / (float)s_rate;
    if (f < 0.0001f) f = 0.0001f;
    if (f > 0.49f) f = 0.49f;
    esp_err_t err = dsps_biquad_gen_lpf_f32(s_coef, f, DAC2_Q);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LPF coefficient generation failed: %d", (int)err);
    }
    memset(s_w, 0, sizeof(s_w));
    return err;
}

static esp_err_t dac2_apply_rate(uint32_t rate)
{
    if (rate == 0) rate = 48000;
    if (rate == s_rate && s_i2s_on) return ESP_OK;

    dac2_drain();
    if (s_i2s_on) {
        (void)i2s_channel_disable(s_tx);
        s_i2s_on = false;
    }

    s_clk_cfg.sample_rate_hz = rate;
    esp_err_t err = i2s_channel_reconfig_std_clock(s_tx, &s_clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rate %" PRIu32 " reconfig failed: %s", rate,
                 esp_err_to_name(err));
        return err;
    }
    s_rate = rate;
    (void)dac2_update_filter();

    if (s_enabled) {
        err = i2s_channel_enable(s_tx);
        if (err == ESP_OK) {
            s_i2s_on = true;
        } else {
            ESP_LOGE(TAG, "DAC2 enable failed: %s", esp_err_to_name(err));
        }
    }
    return err;
}

static void dac2_write_silence(void)
{
    if (!s_i2s_on) return;
    size_t written = 0;
    (void)i2s_channel_write(s_tx, s_silence, sizeof(s_silence), &written,
                            pdMS_TO_TICKS(20));
}

static void dac2_process(const int16_t *mono, size_t frames)
{
    if (frames > DAC2_BLOCK) frames = DAC2_BLOCK;

    for (size_t i = 0; i < frames; i++) {
        s_fin[i] = (float)mono[i] * (1.0f / 32768.0f);
    }

    const float *filtered = s_fin;
    if (s_filter) {
        if (s_filter != s_filter_applied) {
            s_filter_applied = s_filter;
            memset(s_w, 0, sizeof(s_w));
        }
        (void)dsps_biquad_f32(s_fin, s_fout, (int)frames, s_coef, s_w);
        filtered = s_fout;
    } else {
        s_filter_applied = false;
        memcpy(s_fout, s_fin, frames * sizeof(float));
        filtered = s_fout;
    }

    float gain = s_gain_factor;
    if (gain < 0.0f) gain = 0.0f;
    for (size_t i = 0; i < frames; i++) s_gain[i] = gain;
    (void)dsps_mul_f32(filtered, s_gain, s_fin, (int)frames, 1, 1, 1);

    for (size_t i = 0; i < frames; i++) {
        float v = s_fin[i];
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        int32_t q = (int32_t)(v * 32767.0f);
        if (q > 32767) q = 32767;
        if (q < -32768) q = -32768;
        s_out[i] = (int16_t)q;
    }

    /* Mono/left slot: one 16-bit sample per frame, so the DMA buffer is
     * half the size of the old stereo [left, 0] stream. */
    size_t bytes = frames * sizeof(int16_t);
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_tx, s_out, bytes, &written,
                                      pdMS_TO_TICKS(30));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DAC2 write failed: %s", esp_err_to_name(err));
    }
}

static void dac2_play_haptic(pod_dac2_haptic_t effect)
{
    if ((unsigned)effect >= DAC2_HAPTIC_COUNT) return;
    const haptic_pcm_t *wave = &s_haptic_pcm[effect];

    uint32_t rate = s_rate ? s_rate : 48000;
    size_t total = (size_t)(((uint64_t)wave->length * rate +
                             DAC2_HAPTIC_SRC_RATE - 1) /
                            DAC2_HAPTIC_SRC_RATE);
    const float step = (float)DAC2_HAPTIC_SRC_RATE / (float)rate;

    for (size_t pos = 0; pos < total;) {
        size_t n = total - pos;
        if (n > DAC2_BLOCK) n = DAC2_BLOCK;

        for (size_t i = 0; i < n; i++) {
            float src = (float)(pos + i) * step;
            size_t idx = (size_t)src;
            float frac = src - (float)idx;

            float v = 0.0f;
            if (idx < wave->length) {
                float a = (float)wave->data[idx];
                float b = (idx + 1 < wave->length)
                              ? (float)wave->data[idx + 1]
                              : 0.0f;
                v = (a + (b - a) * frac) * (wave->gain / 127.0f);
            }
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            int32_t q = (int32_t)(v * 32767.0f);
            if (q > 32767) q = 32767;
            if (q < -32768) q = -32768;
            s_out[i] = (int16_t)q;
        }

        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, s_out, n * sizeof(int16_t),
                                          &written, pdMS_TO_TICKS(30));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "DAC2 haptic write failed: %s", esp_err_to_name(err));
            break;
        }
        pos += n;
    }
}

static void dac2_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_enabled) {
            if (s_i2s_on) {
                (void)i2s_channel_disable(s_tx);
                s_i2s_on = false;
            }
            dac2_drain();
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (s_reset) {
            s_reset = false;
            memset(s_w, 0, sizeof(s_w));
        }
        uint16_t cutoff = s_cutoff_hz;
        if (cutoff != s_cutoff_applied) {
            s_cutoff_applied = cutoff;
            (void)dac2_update_filter();
        }
        if (s_want_rate != s_rate) {
            (void)dac2_apply_rate(s_want_rate);
        }
        if (!s_i2s_on) {
            esp_err_t err = i2s_channel_enable(s_tx);
            if (err == ESP_OK) {
                s_i2s_on = true;
            } else {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
        }

        if (s_mode == POD_DAC2_MODE_TOUCH) {
            uint8_t req = s_haptic_req;
            if (req) {
                s_haptic_req = 0;
                dac2_play_haptic((pod_dac2_haptic_t)(req - 1));
            } else {
                dac2_write_silence();
            }
            vTaskDelay(pdMS_TO_TICKS(4));
            continue;
        }

        size_t size = 0;
        void *item = xRingbufferReceiveUpTo(s_ring, &size, pdMS_TO_TICKS(10),
                                            DAC2_BLOCK * sizeof(int16_t));
        if (!item || size < sizeof(int16_t)) {
            if (item) vRingbufferReturnItem(s_ring, item);
            dac2_write_silence();
            continue;
        }

        size_t frames = size / sizeof(int16_t);
        dac2_process((const int16_t *)item, frames);
        vRingbufferReturnItem(s_ring, item);
    }
}

esp_err_t pod_dac2_init(void)
{
    if (s_task) return ESP_OK;

    s_ring = xRingbufferCreate(DAC2_RING_BYTES, RINGBUF_TYPE_BYTEBUF);
    if (!s_ring) return ESP_ERR_NO_MEM;

    s_fin = heap_caps_malloc(DAC2_BLOCK * sizeof(float), MALLOC_CAP_SPIRAM);
    s_fout = heap_caps_malloc(DAC2_BLOCK * sizeof(float), MALLOC_CAP_SPIRAM);
    s_gain = heap_caps_malloc(DAC2_BLOCK * sizeof(float), MALLOC_CAP_SPIRAM);
    s_out = heap_caps_malloc(DAC2_BLOCK * sizeof(int16_t),
                             MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_fin || !s_fout || !s_gain || !s_out) {
        ESP_LOGE(TAG, "DAC2 buffer allocation failed");
        goto fail;
    }
    memset(s_w, 0, sizeof(s_w));

    i2s_chan_config_t chan_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(DAC2_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = DAC2_BLOCK;
    chan_cfg.auto_clear = true;
    chan_cfg.auto_clear_after_cb = true;
    chan_cfg.auto_clear_before_cb = true;
    if (i2s_new_channel(&chan_cfg, &s_tx, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "DAC2 i2s_new_channel failed");
        goto fail;
    }

    s_clk_cfg.sample_rate_hz = 48000;
    s_clk_cfg.clk_src = I2S_CLK_SRC_PLL_240M;
    s_clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    i2s_std_config_t std_cfg = {0};
    std_cfg.clk_cfg = s_clk_cfg;
    std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_16BIT;
    /* MONO keeps only the left slot on the bus; STEREO + slot_mask still
     * carries two slots and does not halve the DMA buffer. */
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_MONO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    std_cfg.slot_cfg.ws_width = I2S_SLOT_BIT_WIDTH_16BIT;
    std_cfg.slot_cfg.ws_pol = false;
    std_cfg.slot_cfg.bit_shift = true;
    std_cfg.slot_cfg.left_align = false;
    std_cfg.slot_cfg.big_endian = false;
    std_cfg.slot_cfg.bit_order_lsb = false;
    std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = (gpio_num_t)DAC2_BCLK_GPIO;
    std_cfg.gpio_cfg.ws = (gpio_num_t)DAC2_LRCK_GPIO;
    std_cfg.gpio_cfg.dout = (gpio_num_t)DAC2_DIN_GPIO;
    std_cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.invert_flags.mclk_inv = false;
    std_cfg.gpio_cfg.invert_flags.bclk_inv = false;
    std_cfg.gpio_cfg.invert_flags.ws_inv = false;
    if (i2s_channel_init_std_mode(s_tx, &std_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "DAC2 i2s init failed");
        goto fail;
    }
    (void)dac2_update_filter();

    if (xTaskCreatePinnedToCore(dac2_task, "dac2", DAC2_TASK_STACK, NULL,
                                DAC2_TASK_PRIORITY, &s_task,
                                DAC2_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "DAC2 task creation failed");
        s_task = NULL;
        goto fail;
    }

    ESP_LOGI(TAG, "DAC2 ready: I2S%d DIN=%d BCK=%d LRCK=%d, mono left, "
             "LPF %u Hz",
             DAC2_I2S_PORT, DAC2_DIN_GPIO, DAC2_BCLK_GPIO, DAC2_LRCK_GPIO,
             (unsigned)s_cutoff_hz);
    return ESP_OK;

fail:
    if (s_tx) {
        (void)i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_ring) {
        vRingbufferDelete(s_ring);
        s_ring = NULL;
    }
    if (s_fin) heap_caps_free(s_fin);
    if (s_fout) heap_caps_free(s_fout);
    if (s_gain) heap_caps_free(s_gain);
    if (s_out) heap_caps_free(s_out);
    s_fin = s_fout = s_gain = NULL;
    s_out = NULL;
    return ESP_ERR_NO_MEM;
}

void pod_dac2_set_enabled(bool enabled)
{
    s_enabled = enabled;
    if (!enabled) dac2_drain();
}

void pod_dac2_set_mode(pod_dac2_mode_t mode)
{
    if (mode != POD_DAC2_MODE_BASS && mode != POD_DAC2_MODE_TOUCH) return;
    if (mode == s_mode) return;
    s_mode = mode;
    s_haptic_req = 0;
    if (mode == POD_DAC2_MODE_TOUCH) {
        dac2_drain();
    }
    ESP_LOGI(TAG, "mode: %s", mode == POD_DAC2_MODE_TOUCH ? "touch" : "bass");
}

pod_dac2_mode_t pod_dac2_get_mode(void)
{
    return s_mode;
}

void pod_dac2_haptic_play(pod_dac2_haptic_t effect)
{
    if (!s_enabled || s_mode != POD_DAC2_MODE_TOUCH) return;
    if ((unsigned)effect >= DAC2_HAPTIC_COUNT) return;

    int64_t now = esp_timer_get_time();
    if (now - s_haptic_last_us[effect] <
        (int64_t)s_haptic_pcm[effect].gap_us) {
        return;
    }
    s_haptic_last_us[effect] = now;

    /* A press is more important than a tick that is still pending. */
    if (s_haptic_req == 0 || effect == POD_DAC2_HAPTIC_PRESS) {
        s_haptic_req = (uint8_t)effect + 1;
    }
}

void pod_dac2_set_filter(bool enabled)
{
    s_filter = enabled;
}

void pod_dac2_set_cutoff_hz(uint16_t hz)
{
    if (hz < DAC2_CUTOFF_MIN_HZ) hz = DAC2_CUTOFF_MIN_HZ;
    if (hz > DAC2_CUTOFF_MAX_HZ) hz = DAC2_CUTOFF_MAX_HZ;
    s_cutoff_hz = hz;
}

void pod_dac2_set_gain_db(int db)
{
    if (db < -24) db = -24;
    if (db > 24) db = 24;
    s_gain_factor = powf(10.0f, (float)db / 20.0f);
}

void pod_dac2_set_sample_rate(uint32_t rate)
{
    if (rate) s_want_rate = rate;
}

void pod_dac2_reset(void)
{
    dac2_drain();
    s_reset = true;
}

void pod_dac2_feed_pcm(void *user, const int32_t *samples, size_t frames,
                       uint8_t channels, uint8_t bits, uint32_t rate)
{
    (void)user;
    (void)bits;
    if (!s_enabled || s_mode != POD_DAC2_MODE_BASS || !s_ring || !samples ||
        frames == 0 || channels == 0) {
        return;
    }
    if (rate) s_want_rate = rate;

    int16_t mono[128];
    size_t pos = 0;
    while (pos < frames) {
        size_t n = frames - pos;
        if (n > sizeof(mono) / sizeof(mono[0])) {
            n = sizeof(mono) / sizeof(mono[0]);
        }
        for (size_t i = 0; i < n; i++) {
            size_t idx = (pos + i) * channels;
            int32_t l = samples[idx];
            int32_t r = channels > 1 ? samples[idx + 1] : l;
            int32_t avg = (int32_t)(((int64_t)l + (int64_t)r) >> 1);
            int32_t v = (avg + 0x8000) >> 16;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            mono[i] = (int16_t)v;
        }
        if (xRingbufferSend(s_ring, mono, n * sizeof(int16_t), 0) != pdTRUE) {
            break; /* drop this block rather than blocking the decoder */
        }
        pos += n;
    }
}
