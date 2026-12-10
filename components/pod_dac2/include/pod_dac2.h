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

/* Secondary mono bass-shaker DAC on I2S1.  The DSP path runs on core 1:
 * stereo PCM -> mono average -> 16-bit -> low-pass IIR -> gain -> DAC2. */
esp_err_t pod_dac2_init(void);

void pod_dac2_set_enabled(bool enabled);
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
