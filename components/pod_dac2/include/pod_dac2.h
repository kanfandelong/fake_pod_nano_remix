/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Secondary mono DAC on I2S1.  It can either reproduce the low-passed bass
 * of the music or act as a haptic driver for a linear motor. */
esp_err_t pod_dac2_init(void);

typedef enum {
    POD_DAC2_MODE_BASS = 0,
    POD_DAC2_MODE_TOUCH = 1,
} pod_dac2_mode_t;

typedef enum {
    POD_DAC2_HAPTIC_PRESS = 0, /* short click when a touch starts */
    POD_DAC2_HAPTIC_TICK = 1,  /* encoder-like detent while a list scrolls */
} pod_dac2_haptic_t;

void pod_dac2_set_enabled(bool enabled);
void pod_dac2_set_mode(pod_dac2_mode_t mode);
pod_dac2_mode_t pod_dac2_get_mode(void);

/* Queue one haptic effect.  No-op unless DAC2 is enabled and the mode is
 * POD_DAC2_MODE_TOUCH; each effect has its own rate limit. */
void pod_dac2_haptic_play(pod_dac2_haptic_t effect);
void pod_dac2_set_filter(bool enabled);
void pod_dac2_set_cutoff_hz(uint16_t hz);
void pod_dac2_set_gain_db(int db);
void pod_dac2_set_sample_rate(uint32_t rate);
void pod_dac2_reset(void);

/* Matches pod_audio_pcm_cb_t.  Called from the decoder task; it only mixes
 * and enqueues 16-bit mono samples, so it stays short. */
void pod_dac2_feed_pcm(void *user, const int32_t *samples, size_t frames,
                       uint8_t channels, uint8_t bits, uint32_t rate);

#ifdef __cplusplus
}
#endif
