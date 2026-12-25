/*
 * Copyright (c) 2026 butter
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
// SPDX-License-Identifier: Apache-2.0
// The portal's Wi-Fi power hold (muse_wifi_keep_awake) against a driver that
// comes back from stop/start at the build-default power save, as the upstream
// review found (#886): releasing the hold after the hotspot must restore the
// runtime policy, not leave the radio at the build default.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum { WIFI_PS_NONE, WIFI_PS_MIN_MODEM, WIFI_PS_MAX_MODEM } wifi_ps_type_t;
typedef enum { MUSE_WIFI_FULL, MUSE_WIFI_DOZE, MUSE_WIFI_REST } muse_wifi_power_t;
typedef int esp_err_t;
#define ESP_OK 0
#define TAG "power"
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "ok"; }
static void log_ignore(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGI log_ignore
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define portMUX_INITIALIZER_UNLOCKED 0
typedef int portMUX_TYPE;

// The driver's saved setting. wifi_mgr starts it at the build default
// (WIFI_PS_NONE without CONFIG_HOMEHUB_WIFI_MIN_MODEM); stop/start forgets
// whatever esp_wifi_set_ps last asked for.
static wifi_ps_type_t driver_ps = WIFI_PS_NONE;
static esp_err_t esp_wifi_get_ps(wifi_ps_type_t *ps) { *ps = driver_ps; return ESP_OK; }
static esp_err_t esp_wifi_set_ps(wifi_ps_type_t ps) { driver_ps = ps; return ESP_OK; }
typedef struct { void (*power_save)(bool on); } muse_link_ops_t;
static const muse_link_ops_t *s_ops;

#include "power_under_test.c"

// The portal's hotspot: stop, AP mode, serve, stop, STA start. The driver is
// back at the build default when the hold is released.
static void hotspot_cycle(void) { driver_ps = WIFI_PS_NONE; }

int main(void) {
    // Runtime policy at FULL: modem sleep for BLE coexistence.
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    muse_wifi_keep_awake(true);
    assert(driver_ps == WIFI_PS_NONE);        // held awake for the hotspot
    hotspot_cycle();
    muse_wifi_keep_awake(false);
    assert(driver_ps == WIFI_PS_MIN_MODEM);   // the runtime policy, not the build default

    // Nested holds (the video stream also holds): only the last release restores.
    muse_wifi_keep_awake(true);
    muse_wifi_keep_awake(true);
    muse_wifi_keep_awake(false);
    assert(driver_ps == WIFI_PS_NONE);
    hotspot_cycle();
    muse_wifi_keep_awake(false);
    assert(driver_ps == WIFI_PS_MIN_MODEM);

    // DOZE and REST restore their own modem sleep after the hold.
    muse_wifi_power(MUSE_WIFI_DOZE);
    assert(driver_ps == WIFI_PS_MIN_MODEM);
    muse_wifi_keep_awake(true);
    hotspot_cycle();
    muse_wifi_keep_awake(false);
    assert(driver_ps == WIFI_PS_MIN_MODEM);
    muse_wifi_power(MUSE_WIFI_REST);
    assert(driver_ps == WIFI_PS_MAX_MODEM);
    muse_wifi_keep_awake(true);
    hotspot_cycle();
    muse_wifi_keep_awake(false);
    assert(driver_ps == WIFI_PS_MAX_MODEM);
    return 0;
}