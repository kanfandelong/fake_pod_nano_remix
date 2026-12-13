/*
 * SPDX-License-Identifier: MIT
 *
 * Thin application layer over espaudiocore. The audio core remains the
 * source of truth for decoding; this component only tracks UI-facing state.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    POD_AUDIO_IDLE = 0,
    POD_AUDIO_PLAYING,
    POD_AUDIO_PAUSED,
    POD_AUDIO_ERROR,
} pod_audio_state_t;

esp_err_t pod_audio_init(void);

/* Optional PCM tap.  Runs in the decoder task; the callback must only copy
 * data and return quickly.  samples are int32 left-aligned (same format as
 * espaudiocore_pcm_t). */
typedef void (*pod_audio_pcm_cb_t)(void *user, const int32_t *samples,
                                   size_t frames, uint8_t channels,
                                   uint8_t bits, uint32_t rate);
void pod_audio_set_pcm_cb(pod_audio_pcm_cb_t cb, void *user);
/* Disable the decoder metadata tap for same-track replay, where the UI
 * already owns the cover/lyrics and must not copy them again. */
void pod_audio_set_meta_capture(bool enabled);

esp_err_t pod_audio_play(const char *path);
esp_err_t pod_audio_pause(void);
esp_err_t pod_audio_resume(void);
esp_err_t pod_audio_stop(void);
esp_err_t pod_audio_seek_ms(int64_t ms);
esp_err_t pod_audio_set_volume_db(float db);

pod_audio_state_t pod_audio_state(void);
bool pod_audio_is_running(void);
int64_t pod_audio_position_ms(void);
int64_t pod_audio_duration_ms(void);
esp_err_t pod_audio_get_format(uint32_t *rate, uint8_t *channels, uint8_t *bits);
const char *pod_audio_current_path(void);
const char *pod_audio_last_error(void);

/* I2S DMA health snapshot for the diagnostics console.  written/sent are
 * 32-bit wrapping counters; pending is their difference clamped to the DMA
 * buffer size.  timeout counts i2s_channel_write() calls that found no free
 * DMA descriptor, i.e. the decoder was ahead of the DAC. */
typedef struct {
    bool enabled;
    uint32_t sample_rate;
    uint32_t frame_bytes;
    uint32_t bclk_hz;
    uint32_t dma_desc_num;
    uint32_t dma_frame_num;
    uint32_t dma_buf_bytes;
    uint32_t written_bytes;
    uint32_t sent_bytes;
    uint32_t pending_bytes;
    uint32_t underrun_bytes;
    uint32_t write_calls;
    uint32_t write_timeouts;
    uint32_t last_write_us;
    uint32_t max_write_us;
    uint32_t sent_events;
    uint32_t queue_overflow;
    uint32_t frame_count;
    uint32_t frame_gap_last_us;
    uint32_t frame_gap_max_us;
    uint32_t frame_gap_avg_us;
    uint64_t frame_gap_sum_us;
    uint64_t io_read_us;
    uint32_t io_read_calls;
    uint32_t io_read_max_us;
} pod_audio_i2s_stats_t;

esp_err_t pod_audio_i2s_stats(pod_audio_i2s_stats_t *out);

/* One-shot natural end-of-stream notification (manual stop does not set it). */
bool pod_audio_take_eos(void);
void pod_audio_clear_eos(void);

typedef struct {
    bool valid;
    char title[128];
    char artist[128];
    char album[128];
    char *lyrics;
    size_t lyrics_len;
    uint8_t *cover;
    size_t cover_len;
    char mime[32];
    int pic_type;
} pod_audio_metadata_t;

/* The decoder reports metadata synchronously while begin() opens the file.
 * Take it after pod_audio_play() returns; ownership (cover/lyrics) moves to
 * the caller.  Release it with pod_audio_play_meta_clear(). */
bool pod_audio_take_play_meta(pod_audio_metadata_t *out);
void pod_audio_play_meta_clear(pod_audio_metadata_t *meta);

/* Parse metadata with the decoder's own on_meta interface, without playback.
 * Cover bytes are copied to PSRAM and stay valid until probe_clear()/next probe.
 * Kept for diagnostics/future use; the UI path now uses playback metadata. */
esp_err_t pod_audio_probe(const char *path);
const pod_audio_metadata_t *pod_audio_probe_meta(void);
void pod_audio_probe_clear(void);

#ifdef __cplusplus
}
#endif
