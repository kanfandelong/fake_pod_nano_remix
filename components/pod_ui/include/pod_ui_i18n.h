/*
 * SPDX-License-Identifier: MIT
 *
 * Small runtime translation layer for the LVGL UI.  English strings are the
 * keys; adding a language only needs another lookup function + table.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef const char *(*pod_ui_lang_fn)(const char *key);

const char *pod_ui_tr_en(const char *key);
const char *pod_ui_tr_zh(const char *key);
void pod_ui_i18n_set(pod_ui_lang_fn fn);
const char *pod_ui_i18n(const char *key);

/* Wrap every user-visible string with T(); unknown keys fall through to the
 * original English text. */
#define T(key) pod_ui_i18n(key)

#ifdef __cplusplus
}
#endif
