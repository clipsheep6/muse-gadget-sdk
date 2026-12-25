/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Keyed TTS providers' NVS credentials. See muse_tts_key.h. No log line here
 * ever carries a key value. */

#include "muse_tts_key.h"

#include <stdio.h>
#include <string.h>

#include "nvs.h"

#define NS "muse_tts_key"

static void slot_key(const char *prefix, const char *provider, char *out, size_t n)
{
    snprintf(out, n, "%s_%.12s", prefix, provider);   /* "k_azure"; NVS keys cap at 15 chars */
}

static bool store_set(const char *prefix, const char *provider, const char *v, size_t max)
{
    if (!provider || !provider[0]) return false;
    if (v && strlen(v) > max) return false;
    char key[16];
    slot_key(prefix, provider, key, sizeof key);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err;
    if (!v || !v[0]) {
        err = nvs_erase_key(h, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;   /* clearing an unset key is fine */
    } else {
        err = nvs_set_str(h, key, v);
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static bool store_get(const char *prefix, const char *provider, char *buf, size_t cap)
{
    if (!provider || !provider[0] || !buf || !cap) return false;
    char key[16];
    slot_key(prefix, provider, key, sizeof key);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return err == ESP_OK && buf[0];
}

static bool store_present(const char *prefix, const char *provider)
{
    if (!provider || !provider[0]) return false;
    char key[16];
    slot_key(prefix, provider, key, sizeof key);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, key, NULL, &len);   /* size query: no value copied */
    nvs_close(h);
    return err == ESP_OK && len > 1;
}

bool muse_tts_key_set(const char *provider, const char *key)
{
    return store_set("k", provider, key, MUSE_TTS_KEY_MAX);
}

bool muse_tts_key_get(const char *provider, char *buf, size_t cap)
{
    return store_get("k", provider, buf, cap);
}

bool muse_tts_key_present(const char *provider)
{
    return store_present("k", provider);
}

bool muse_tts_region_set(const char *provider, const char *region)
{
    return store_set("r", provider, region, MUSE_TTS_REGION_MAX);
}

bool muse_tts_region_get(const char *provider, char *buf, size_t cap)
{
    return store_get("r", provider, buf, cap);
}

bool muse_tts_region_present(const char *provider)
{
    return store_present("r", provider);
}