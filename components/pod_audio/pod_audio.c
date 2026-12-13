/*
 * SPDX-License-Identifier: MIT
 */

#include "pod_audio.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "cs43131.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espaudiocore.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "pod_audio";

#define POD_I2S_PORT       I2S_NUM_0
#define POD_I2S_BCLK_GPIO  GPIO_NUM_40
#define POD_I2S_WS_GPIO    GPIO_NUM_38
#define POD_I2S_DOUT_GPIO  GPIO_NUM_39

static i2s_chan_handle_t s_tx;
static volatile pod_audio_state_t s_state;
static volatile bool s_eos_pending;
static pod_audio_pcm_cb_t s_pcm_cb;
static void *s_pcm_user;
static pod_audio_metadata_t s_probe_meta;
static pod_audio_metadata_t s_play_meta;
static volatile bool s_play_meta_ready;
static bool s_meta_capture = true;
static char s_path[512];
static char s_error[96];
static SemaphoreHandle_t s_lock;

/* Playback clock derived from real DMA completions, not from the configured
 * DMA size.  This keeps lyrics/position correct when the DMA buffer changes. */
static volatile uint32_t s_pos_sent_base;
static volatile uint32_t s_pos_rate;
static volatile uint32_t s_pos_frame_bytes;
static volatile int64_t s_pos_base_ms;
static volatile int64_t s_pos_pause_ms;
static volatile bool s_pos_armed;

/* I2S DMA diagnostics.  Counters are updated from the decoder task and from
 * the I2S DMA ISR; 32-bit wrapping arithmetic is fine for the queue depth. */
#define POD_I2S_DMA_DESC_NUM  10
#define POD_I2S_DMA_FRAME_NUM 256
static volatile uint32_t s_i2s_written_bytes;
static volatile uint32_t s_i2s_sent_bytes;
static volatile uint32_t s_i2s_sent_base;
static volatile uint32_t s_i2s_write_calls;
static volatile uint32_t s_i2s_write_timeouts;
static volatile uint32_t s_i2s_last_write_us;
static volatile uint32_t s_i2s_max_write_us;
static volatile uint32_t s_i2s_sent_events;
static volatile uint32_t s_i2s_queue_overflow;
static volatile uint32_t s_i2s_frame_bytes;
static volatile uint32_t s_frame_gap_count;
static volatile uint32_t s_frame_gap_last_us;
static volatile uint32_t s_frame_gap_max_us;
static volatile uint64_t s_frame_gap_sum_us;

static void i2s_stats_reset(void)
{
    s_i2s_written_bytes = 0;
    /* Do not zero the ISR counter: snapshot it so late completion events from
     * the previous stream cannot make sent exceed written. */
    s_i2s_sent_base = s_i2s_sent_bytes;
    s_i2s_write_calls = 0;
    s_i2s_write_timeouts = 0;
    s_i2s_last_write_us = 0;
    s_i2s_max_write_us = 0;
    s_i2s_sent_events = 0;
    s_i2s_queue_overflow = 0;
    s_i2s_frame_bytes = 0;
    s_frame_gap_count = 0;
    s_frame_gap_last_us = 0;
    s_frame_gap_max_us = 0;
    s_frame_gap_sum_us = 0;
#if defined(CONFIG_ESPAUDIOCORE_DEBUG_DIAGNOSTICS)
    espaudiocore_reset_io_stats();
#endif
}

void pod_audio_note_i2s_write(size_t bytes, int timeout, uint32_t elapsed_us)
{
    if (s_pos_armed && bytes > 0) {
        /* Start the playback clock on the first real PCM write, so data
         * queued before the decoder task started is not counted twice. */
        s_pos_sent_base = s_i2s_sent_bytes;
        s_pos_armed = false;
    }
    s_i2s_write_calls++;
    s_i2s_written_bytes += (uint32_t)bytes;
    s_i2s_last_write_us = elapsed_us;
    if (elapsed_us > s_i2s_max_write_us) s_i2s_max_write_us = elapsed_us;
    if (timeout) s_i2s_write_timeouts++;
}

static bool i2s_sent_cb(i2s_chan_handle_t handle, i2s_event_data_t *event,
                        void *user_ctx)
{
    (void)handle;
    (void)user_ctx;
    if (event) {
        s_i2s_sent_bytes += (uint32_t)event->size;
        s_i2s_sent_events++;
    }
    return false;
}

static bool i2s_qovf_cb(i2s_chan_handle_t handle, i2s_event_data_t *event,
                        void *user_ctx)
{
    (void)handle;
    (void)event;
    (void)user_ctx;
    s_i2s_queue_overflow++;
    return false;
}

void pod_audio_note_frame_gap(uint32_t gap_us)
{
    s_frame_gap_count++;
    s_frame_gap_last_us = gap_us;
    s_frame_gap_sum_us += gap_us;
    if (gap_us > s_frame_gap_max_us) s_frame_gap_max_us = gap_us;
}

esp_err_t pod_audio_i2s_stats(pod_audio_i2s_stats_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!s_tx) return ESP_ERR_INVALID_STATE;

    i2s_chan_info_t info = {};
    if (i2s_channel_get_info(s_tx, &info) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    out->enabled = info.is_enabled;
    out->bclk_hz = info.bclk_hz;
    out->frame_bytes = s_i2s_frame_bytes;
    out->dma_buf_bytes = info.total_dma_buf_size;
    out->dma_desc_num = POD_I2S_DMA_DESC_NUM;
    out->dma_frame_num = POD_I2S_DMA_FRAME_NUM;
    if (info.mode_cfg) {
        const i2s_std_config_t *cfg = (const i2s_std_config_t *)info.mode_cfg;
        out->sample_rate = cfg->clk_cfg.sample_rate_hz;
    }

    out->written_bytes = s_i2s_written_bytes;
    uint32_t sent_since = s_i2s_sent_bytes - s_i2s_sent_base;
    out->sent_bytes = sent_since;

    uint32_t pending = 0;
    if (s_i2s_written_bytes > sent_since) {
        pending = s_i2s_written_bytes - sent_since;
    }
    if (pending > out->dma_buf_bytes) pending = out->dma_buf_bytes;
    out->pending_bytes = pending;
    out->underrun_bytes =
        (sent_since > s_i2s_written_bytes)
            ? (sent_since - s_i2s_written_bytes)
            : 0;
    out->write_calls = s_i2s_write_calls;
    out->write_timeouts = s_i2s_write_timeouts;
    out->last_write_us = s_i2s_last_write_us;
    out->max_write_us = s_i2s_max_write_us;
    out->sent_events = s_i2s_sent_events;
    out->queue_overflow = s_i2s_queue_overflow;
    out->frame_count = s_frame_gap_count;
    out->frame_gap_last_us = s_frame_gap_last_us;
    out->frame_gap_max_us = s_frame_gap_max_us;
    out->frame_gap_avg_us = s_frame_gap_count
                                ? (uint32_t)(s_frame_gap_sum_us /
                                             s_frame_gap_count)
                                : 0;
    out->frame_gap_sum_us = s_frame_gap_sum_us;
#if defined(CONFIG_ESPAUDIOCORE_DEBUG_DIAGNOSTICS)
    espaudiocore_get_io_stats(&out->io_read_us, &out->io_read_calls,
                              &out->io_read_max_us);
#else
    out->io_read_us = 0;
    out->io_read_calls = 0;
    out->io_read_max_us = 0;
#endif
    return ESP_OK;
}

static void meta_collect(pod_audio_metadata_t *dst,
                         const espaudiocore_meta_t *meta)
{
    if (!dst || !meta || !meta->type || !meta->data) return;

    if (!meta->is_binary) {
        if (strcasecmp(meta->type, "title") == 0) {
            snprintf(dst->title, sizeof(dst->title), "%s", meta->data);
        } else if (strcasecmp(meta->type, "artist") == 0) {
            snprintf(dst->artist, sizeof(dst->artist), "%s", meta->data);
        } else if (strcasecmp(meta->type, "album") == 0) {
            snprintf(dst->album, sizeof(dst->album), "%s", meta->data);
        } else if ((strcasecmp(meta->type, "lyrics") == 0 ||
                    strcasecmp(meta->type, "unsyncedlyrics") == 0 ||
                    strcasecmp(meta->type, "unsynced lyrics") == 0 ||
                    strcasecmp(meta->type, "USLT") == 0 ||
                    strcasecmp(meta->type, "SYLT") == 0) &&
                   meta->len > 0 && !dst->lyrics) {
            char *lyrics = heap_caps_malloc(meta->len + 1, MALLOC_CAP_SPIRAM);
            if (lyrics) {
                memcpy(lyrics, meta->data, meta->len);
                lyrics[meta->len] = '\0';
                dst->lyrics = lyrics;
                dst->lyrics_len = meta->len;
            }
        }
        return;
    }

    bool is_cover = strcasecmp(meta->type, "APIC") == 0 ||
                    strcasecmp(meta->type, "PICTURE") == 0;
    if (!is_cover || meta->len < 3) return;

    /* Trust the image signature, not the tag's MIME string: some taggers
     * write "image/jpg", omit the MIME, or put a PNG in an APIC frame.  The
     * UI decoder handles JPEG (baseline/progressive) and PNG. */
    const uint8_t *raw = (const uint8_t *)meta->data;
    static const uint8_t png_sig[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    bool jpeg = raw[0] == 0xFF && raw[1] == 0xD8 && raw[2] == 0xFF;
    bool png = meta->len >= sizeof(png_sig) &&
               memcmp(raw, png_sig, sizeof(png_sig)) == 0;
    if (!jpeg && !png) {
        ESP_LOGW(TAG, "cover ignored: mime=%s first=%02x %02x %02x",
                 meta->mime ? meta->mime : "?", raw[0], raw[1], raw[2]);
        return;
    }

    uint8_t *buf = heap_caps_malloc(meta->len, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    memcpy(buf, meta->data, meta->len);
    if (dst->cover) heap_caps_free(dst->cover);
    dst->cover = buf;
    dst->cover_len = meta->len;
    snprintf(dst->mime, sizeof(dst->mime), "%s",
             jpeg ? "image/jpeg" : "image/png");
    dst->pic_type = meta->pic_type;
}

static void probe_meta_cb(void *user, const espaudiocore_meta_t *meta)
{
    (void)user;
    meta_collect(&s_probe_meta, meta);
}

static void play_meta_cb(void *user, const espaudiocore_meta_t *meta)
{
    (void)user;
    meta_collect(&s_play_meta, meta);
}

static void audio_meta_clear(pod_audio_metadata_t *m)
{
    if (!m) return;
    if (m->cover) heap_caps_free(m->cover);
    if (m->lyrics) heap_caps_free(m->lyrics);
    memset(m, 0, sizeof(*m));
}

static void probe_meta_clear_unlocked(void)
{
    audio_meta_clear(&s_probe_meta);
}

static void pcm_bridge(void *user, const espaudiocore_pcm_t *pcm)
{
    (void)user;
    if (!s_pcm_cb || !pcm || !pcm->samples || pcm->frames == 0) return;
    s_pcm_cb(s_pcm_user, pcm->samples, pcm->frames, pcm->channels,
             pcm->bits, pcm->rate);
}

void pod_audio_set_pcm_cb(pod_audio_pcm_cb_t cb, void *user)
{
    s_pcm_cb = cb;
    s_pcm_user = user;
}

void pod_audio_set_meta_capture(bool enabled)
{
    s_meta_capture = enabled;
}

static void audio_event_cb(void *user, espaudiocore_event_t ev, const char *msg)
{
    (void)user;
    switch (ev) {
    case ESPAUDIOCORE_EVT_STARTED:
        s_state = POD_AUDIO_PLAYING;
        break;
    case ESPAUDIOCORE_EVT_PAUSED:
        s_state = POD_AUDIO_PAUSED;
        break;
    case ESPAUDIOCORE_EVT_RESUMED:
        s_state = POD_AUDIO_PLAYING;
        break;
    case ESPAUDIOCORE_EVT_EOS:
        s_eos_pending = true;
        s_state = POD_AUDIO_IDLE;
        break;
    case ESPAUDIOCORE_EVT_STOPPED:
        s_state = POD_AUDIO_IDLE;
        break;
    case ESPAUDIOCORE_EVT_ERROR:
        s_state = POD_AUDIO_ERROR;
        snprintf(s_error, sizeof(s_error), "%s", msg ? msg : "decode error");
        ESP_LOGE(TAG, "decoder: %s", s_error);
        break;
    default:
        break;
    }
}

static esp_err_t create_i2s_tx(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(POD_I2S_PORT,
                                                            I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 10;
    chan_cfg.dma_frame_num = 256;
    chan_cfg.auto_clear = true;
    chan_cfg.auto_clear_after_cb = true;
    chan_cfg.auto_clear_before_cb = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL),
                        TAG, "i2s new channel");

    i2s_std_config_t std_cfg = {};
    std_cfg.clk_cfg.sample_rate_hz = 44100;
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_PLL_240M;
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.slot_cfg.ws_width = I2S_SLOT_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.ws_pol = false;
    std_cfg.slot_cfg.bit_shift = true;
    std_cfg.slot_cfg.left_align = false;
    std_cfg.slot_cfg.big_endian = false;
    std_cfg.slot_cfg.bit_order_lsb = false;
    std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = (gpio_num_t)POD_I2S_BCLK_GPIO;
    std_cfg.gpio_cfg.ws = (gpio_num_t)POD_I2S_WS_GPIO;
    std_cfg.gpio_cfg.dout = (gpio_num_t)POD_I2S_DOUT_GPIO;
    std_cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.invert_flags.mclk_inv = false;
    std_cfg.gpio_cfg.invert_flags.bclk_inv = false;
    std_cfg.gpio_cfg.invert_flags.ws_inv = false;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg),
                        TAG, "i2s std mode");
    const i2s_event_callbacks_t cbs = {
        .on_sent = i2s_sent_cb,
        .on_send_q_ovf = i2s_qovf_cb,
    };
    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(s_tx, &cbs, NULL),
                        TAG, "i2s callbacks");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "i2s enable");
    i2s_stats_reset();
    return ESP_OK;
}

esp_err_t pod_audio_init(void)
{
    s_state = POD_AUDIO_IDLE;
    s_path[0] = '\0';
    s_error[0] = '\0';
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_tx) {
        esp_err_t err = create_i2s_tx();
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static void audio_lock(void)
{
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void audio_unlock(void)
{
    if (s_lock) xSemaphoreGive(s_lock);
}

esp_err_t pod_audio_play(const char *path)
{
    if (!path || path[0] != '/') {
        return ESP_ERR_INVALID_ARG;
    }

    audio_lock();
    esp_err_t ret = ESP_OK;
    s_eos_pending = false;

    if (espaudiocore_is_running()) {
        (void)espaudiocore_stop();
    }

    i2s_stats_reset();
    snprintf(s_path, sizeof(s_path), "%s", path);
    s_error[0] = '\0';
    audio_meta_clear(&s_play_meta);
    s_play_meta_ready = false;

    i2s_chan_handle_t tx = s_tx;
    if (!tx) {
        snprintf(s_error, sizeof(s_error), "I2S not initialized");
        s_state = POD_AUDIO_ERROR;
        ret = ESP_ERR_INVALID_STATE;
        goto done;
    }

    const espaudiocore_cfg_t cfg = {
        .task_stack = 0,
        .task_priority = 12,
        .task_core = 0,
        .io_timeout_ms = 0,
        .output_bits = 32,
        .volume_db = 0.0f,
        .on_event = audio_event_cb,
        .on_meta = s_meta_capture ? play_meta_cb : NULL,
        .on_pcm = s_pcm_cb ? pcm_bridge : NULL,
        .user = NULL,
    };

    int dec_err = 0;
    esp_err_t err = espaudiocore_begin(path, tx, &cfg, &dec_err);
    if (err != ESP_OK) {
        snprintf(s_error, sizeof(s_error), "begin: %s (dec=%d)",
                 esp_err_to_name(err), dec_err);
        s_state = POD_AUDIO_ERROR;
        ESP_LOGE(TAG, "begin %s failed: %s dec=%d", path, esp_err_to_name(err), dec_err);
        s_play_meta_ready = false;
        audio_meta_clear(&s_play_meta);
        ret = err;
        goto done;
    }
    s_play_meta.valid = s_meta_capture;
    s_play_meta_ready = s_meta_capture;

    /* The decoder applies the stream rate to I2S internally. Tell the DAC
     * which rate family it is receiving as soon as the format is known. */
    vTaskDelay(pdMS_TO_TICKS(30));
    uint32_t rate = 0;
    uint8_t channels = 0, bits = 0;
    if (espaudiocore_get_format(&rate, &channels, &bits) == ESP_OK && rate) {
        if (cs43131_is_ready()) {
            esp_err_t dac_err = cs43131_set_sample_rate(rate);
            if (dac_err != ESP_OK) {
                ESP_LOGW(TAG, "DAC rate %" PRIu32 " update failed: %s",
                         rate, esp_err_to_name(dac_err));
            }
        }
        ESP_LOGI(TAG, "playing %s (%" PRIu32 " Hz, %u ch, %u bit)",
                 path, rate, channels, bits);
    } else {
        ESP_LOGW(TAG, "format unknown for %s", path);
    }

    s_state = POD_AUDIO_PLAYING;
    s_i2s_frame_bytes = (uint32_t)((channels ? channels : 2) * 4);
    s_pos_rate = rate ? rate : 48000;
    s_pos_frame_bytes = s_i2s_frame_bytes;
    s_pos_base_ms = 0;
    s_pos_pause_ms = 0;
    s_pos_sent_base = s_i2s_sent_bytes;
    s_pos_armed = true;

done:
    audio_unlock();
    return ret;
}

esp_err_t pod_audio_pause(void)
{
    audio_lock();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_state == POD_AUDIO_PLAYING) {
        int64_t pos = pod_audio_position_ms();
        err = espaudiocore_pause();
        if (err == ESP_OK) s_pos_pause_ms = pos;
    }
    audio_unlock();
    return err;
}

esp_err_t pod_audio_resume(void)
{
    audio_lock();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_state == POD_AUDIO_PAUSED) {
        err = espaudiocore_resume();
        if (err == ESP_OK) {
            s_pos_base_ms = s_pos_pause_ms;
            s_pos_sent_base = s_i2s_sent_bytes;
        }
    }
    audio_unlock();
    return err;
}

esp_err_t pod_audio_stop(void)
{
    audio_lock();
    esp_err_t err = ESP_OK;
    if (espaudiocore_is_running()) {
        err = espaudiocore_stop();
    }
    s_play_meta_ready = false;
    audio_meta_clear(&s_play_meta);
    s_state = POD_AUDIO_IDLE;
    audio_unlock();
    return err;
}

esp_err_t pod_audio_seek_ms(int64_t ms)
{
    audio_lock();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_state == POD_AUDIO_PLAYING || s_state == POD_AUDIO_PAUSED) {
        err = espaudiocore_seek_ms(ms);
        if (err == ESP_OK) {
            if (ms < 0) ms = 0;
            s_pos_base_ms = ms;
            s_pos_pause_ms = ms;
            s_pos_sent_base = s_i2s_sent_bytes;
            s_pos_armed = true;
        }
    }
    audio_unlock();
    return err;
}

esp_err_t pod_audio_set_volume_db(float db)
{
    /* The product volume is the CS43131's PCM volume (0.5 dB steps).
     * Keep the decoder at unity so software and hardware attenuation are not
     * applied twice. */
    audio_lock();
    esp_err_t ret = ESP_OK;
    if (cs43131_is_ready()) {
        esp_err_t err = cs43131_set_volume_db(db);
        if (err == ESP_OK) {
            (void)espaudiocore_set_volume_db(0.0f);
            goto done;
        }
        ESP_LOGW(TAG, "hardware volume failed: %s; using software volume",
                 esp_err_to_name(err));
    }
    ret = espaudiocore_set_volume_db(db);

done:
    audio_unlock();
    return ret;
}

pod_audio_state_t pod_audio_state(void)
{
    return s_state;
}

bool pod_audio_is_running(void)
{
    return s_state == POD_AUDIO_PLAYING || s_state == POD_AUDIO_PAUSED;
}

int64_t pod_audio_position_ms(void)
{
    if (s_state == POD_AUDIO_PAUSED) {
        return s_pos_pause_ms;
    }
    if (s_state != POD_AUDIO_PLAYING || s_pos_armed || !s_pos_rate ||
        !s_pos_frame_bytes) {
        return s_pos_base_ms;
    }

    uint32_t sent = s_i2s_sent_bytes - s_pos_sent_base;
    uint64_t frames = (uint64_t)sent / s_pos_frame_bytes;
    return s_pos_base_ms + (int64_t)((frames * 1000ULL) / s_pos_rate);
}

int64_t pod_audio_duration_ms(void)
{
    return espaudiocore_get_duration_ms();
}

esp_err_t pod_audio_get_format(uint32_t *rate, uint8_t *channels, uint8_t *bits)
{
    return espaudiocore_get_format(rate, channels, bits);
}

const char *pod_audio_current_path(void)
{
    return s_path;
}

const char *pod_audio_last_error(void)
{
    return s_error;
}

esp_err_t pod_audio_probe(const char *path)
{
    if (!path || path[0] != '/') return ESP_ERR_INVALID_ARG;

    audio_lock();
    probe_meta_clear_unlocked();

    i2s_chan_handle_t tx = s_tx;
    if (!tx) {
        audio_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    const espaudiocore_cfg_t cfg = {
        .output_bits = 32,
        .volume_db = 0.0f,
        .on_meta = probe_meta_cb,
        .user = NULL,
    };
    int dec_err = 0;
    esp_err_t err = espaudiocore_probe(path, tx, &cfg, &dec_err);
    s_probe_meta.valid = err == ESP_OK;
    audio_unlock();

    ESP_LOGI(TAG, "probe %s: %s title=\"%s\" cover=%u lyrics=%u",
             path, esp_err_to_name(err), s_probe_meta.title,
             (unsigned)s_probe_meta.cover_len,
             (unsigned)s_probe_meta.lyrics_len);
    return err;
}

const pod_audio_metadata_t *pod_audio_probe_meta(void)
{
    return &s_probe_meta;
}

void pod_audio_probe_clear(void)
{
    audio_lock();
    probe_meta_clear_unlocked();
    audio_unlock();
}

bool pod_audio_take_play_meta(pod_audio_metadata_t *out)
{
    if (!out) return false;
    audio_lock();
    if (!s_play_meta_ready) {
        audio_unlock();
        return false;
    }
    *out = s_play_meta;
    memset(&s_play_meta, 0, sizeof(s_play_meta));
    s_play_meta_ready = false;
    audio_unlock();
    return true;
}

void pod_audio_play_meta_clear(pod_audio_metadata_t *meta)
{
    audio_meta_clear(meta);
}

bool pod_audio_take_eos(void)
{
    bool pending = s_eos_pending;
    s_eos_pending = false;
    return pending;
}

void pod_audio_clear_eos(void)
{
    s_eos_pending = false;
}
