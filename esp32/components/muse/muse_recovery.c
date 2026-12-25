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

/*
 * Error recovery prompts (P1-T12). See muse_recovery.h. Prompts are
 * ambient outcomes: muse_feedback's error channels plus an owned caption
 * (the muse_voice.c precedent), never a mode change of the active turn.
 * The internet probe runs on the voice task (service()), which may block
 * on HTTP; setup's own task only queues it.
 */

#include "muse_recovery.h"

#if CONFIG_MUSE_RECOVERY

#include <stdio.h>
#include <string.h>

#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"

#include "muse_battery.h"
#include "muse_feedback.h"
#include "muse_state.h"
#include "muse_wifi.h"

static const char *TAG = "muse_recovery";

/* Captive-portal probe (SPEC §8.8 D2). URL/timeout 提议, 待标定. */
#define PROBE_URL "http://connectivitycheck.gstatic.com/generate_204"
#define PROBE_TIMEOUT_MS 3000
/* Panel-fault retry cadence and attempts before the restart/service prompt
 * (FR-09). 提议, 待标定. */
#define PANEL_RETRY_US (30LL * 1000000)
#define PANEL_RETRY_MAX 3

static bool s_probe_pending;
static bool s_panel_prompted;
static int s_panel_tries;
static int64_t s_panel_next_us;

void muse_recovery_init(void)
{
    s_probe_pending = false;
    s_panel_prompted = false;
    s_panel_tries = 0;
    s_panel_next_us = 0;
}

/* FR-09: the panel could not show a needed flash-frame. Prompt, retry a
 * few times (clearing the fault lets the next needed flash try again),
 * then point at restart/service. Clears its episode when the panel is back. */
static void panel_fault_service(void)
{
    if (!muse_feedback_panel_fault()) {
        s_panel_prompted = false;
        s_panel_tries = 0;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (!s_panel_prompted) {
        s_panel_prompted = true;
        s_panel_tries = 0;
        s_panel_next_us = now + PANEL_RETRY_US;
        muse_feedback_emit(MUSE_FB_ERROR);
        muse_state_set_caption_owned("DISPLAY FAULT - flash feedback unavailable; retrying. "
                                     "If it persists, restart in Settings");
        return;
    }
    if (now < s_panel_next_us) {
        return;
    }
    if (s_panel_tries < PANEL_RETRY_MAX) {
        s_panel_tries++;
        s_panel_next_us = now + PANEL_RETRY_US;
        muse_feedback_panel_fault_clear();   /* the next needed flash-frame retries the panel */
    } else {
        s_panel_next_us = INT64_MAX;   /* once per fault episode */
        muse_feedback_emit(MUSE_FB_ERROR);
        muse_state_set_caption_owned("DISPLAY FAULT - restart the device (Settings > System); "
                                     "if it persists, service is needed");
    }
}

static void mac_str(char out[18])
{
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        memcpy(out, "unknown", 8);
        return;
    }
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* SPEC §8.8 D2: joined Wi-Fi is not success. A 204 says the internet is
 * reachable (the failure was Muse's own); a 200 body or a redirect is a
 * captive portal's login page; anything else is no internet. */
static void portal_probe(void)
{
    const esp_http_client_config_t cfg = {
        .url = PROBE_URL,
        .timeout_ms = PROBE_TIMEOUT_MS,
        .method = HTTP_METHOD_GET,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        muse_state_set_caption_owned("NETWORK CHECK FAILED - retry setup in the Muse app");
        return;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err == ESP_OK && status == 204) {
        muse_state_set_caption_owned("Internet OK - Muse cloud was unreachable; retry in the app later");
        return;
    }
    muse_feedback_emit(MUSE_FB_ERROR);
    if (err == ESP_OK && (status == 200 || (status >= 300 && status < 400))) {
        char mac[18];
        mac_str(mac);
        ESP_LOGW(TAG, "captive portal detected (HTTP %d)", status);
        muse_state_set_caption_owned("PORTAL NETWORK - needs web login this device can't do. "
                                     "Use home Wi-Fi / a phone hotspot, or ask the admin to "
                                     "whitelist MAC %s", mac);
    } else {
        muse_state_set_caption_owned("NO INTERNET on this Wi-Fi - check the router, or try another network");
    }
}

void muse_recovery_service(void)
{
    panel_fault_service();
    if (s_probe_pending && muse_wifi_connected()) {
        s_probe_pending = false;
        portal_probe();
    }
}

void muse_recovery_provision_fail(const char *stage, const char *status, const char *reason)
{
    const char *cap;
    bool probe = false;
    stage = stage ? stage : "";
    reason = reason ? reason : "";
    if (strcmp(stage, "wifi") == 0) {
        if (strcmp(reason, "wrong_password") == 0) {
            cap = "WI-FI PASSWORD WRONG - check it and retry in the Muse app";
        } else if (strcmp(reason, "not_found") == 0) {
            cap = "NETWORK NOT FOUND - check the name, move closer, retry in the app";
        } else if (strcmp(reason, "timeout") == 0) {
            /* D3: one phone can't hold its hotspot and the setup link at
             * once — submit first, then turn the hotspot on. */
            cap = "WI-FI TIMED OUT - turn the phone hotspot ON after submitting; "
                  "the device keeps retrying. Retry in the app";
        } else if (strcmp(reason, "unsupported_security") == 0) {
            cap = "NETWORK TYPE NOT SUPPORTED - use WPA2/WPA3 home Wi-Fi or a phone hotspot";
        } else if (strcmp(reason, "no_ip") == 0) {
            cap = "JOINED BUT NO IP ADDRESS - check the router's DHCP; retry or try another network";
        } else if (strcmp(reason, "muse_unreachable") == 0) {
            cap = "JOINED, CHECKING INTERNET...";
            probe = true;   /* portal vs cloud outage: service() probes */
        } else {
            cap = "WI-FI FAILED - retry in the Muse app";
        }
    } else if (strcmp(stage, "pairing") == 0 || strcmp(stage, "vm") == 0) {
        cap = "PAIRING FAILED - codes didn't match or confirm timed out; retry setup in the Muse app";
    } else if (strcmp(stage, "storage") == 0) {
        cap = "STORAGE ERROR - restart the device and retry setup";
    } else {
        cap = "SETUP FAILED - retry in the Muse app";
    }
    ESP_LOGW(TAG, "setup failed: stage=%s status=%s reason=%s", stage,
             status ? status : "", reason);
    muse_feedback_emit(MUSE_FB_ERROR);
    muse_state_set_caption_owned("%s", cap);
    s_probe_pending = probe;
}

void muse_recovery_ota_result(int result, const char *detail)
{
    if (result == 2) {   /* OTA_RESULT_FAILED */
        muse_feedback_emit(MUSE_FB_ERROR);
        muse_state_set_caption_owned("UPDATE FAILED (%.120s) - the old firmware keeps running; "
                                     "retry from the Muse app", detail ? detail : "error");
    } else if (result == 0) {   /* OTA_RESULT_APPLIED */
        muse_state_set_caption_owned("Update installed - restarting to verify");
    } else if (result == 4) {   /* OTA_RESULT_REFUSED */
        muse_state_set_caption_owned("UPDATE REFUSED - not this board's image");
    }
}

bool muse_recovery_update_allowed(void)
{
    /* On USB/mains there is no battery to protect; on battery the 15 %
     * warning level defers (FR-10, 提议待标定). */
    if (muse_state_on_battery() && muse_battery_low_level() >= MUSE_BATTERY_LEVEL_WARN15) {
        muse_feedback_emit(MUSE_FB_ERROR);
        muse_state_set_caption_owned("LOW BATTERY - update deferred; charge above 15%% and retry");
        return false;
    }
    return true;
}

void muse_recovery_update_boot_check(bool rolled_back)
{
    if (rolled_back) {
        ESP_LOGW(TAG, "the last update did not run: reverted to the previous firmware");
        muse_feedback_emit(MUSE_FB_ERROR);
        muse_state_set_caption_owned("UPDATE DIDN'T START - reverted to the previous firmware; "
                                     "retry the update in the Muse app");
    }
}

#endif   /* CONFIG_MUSE_RECOVERY */