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

#include "identity.h"

#include <stdatomic.h>
#include <stdio.h>
#include <ctype.h>
#include <string.h>

#include "esp_mac.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_ESP_HOSTED_ENABLED
#include "esp_wifi.h"
#endif

#include "config_store.h"

static const char *TAG = "link.identity";

// Device identity. The device advertises over BLE as "MuseGadget-XXXXXX" and
// identifies itself to the remote service by its node id (device-token
// mint/refresh): a new setup offers "gadget-XXXXXX", and a set-up device
// keeps the id its setup stored (identity.h). XXXXXX = last 3 WiFi STA MAC
// octets in hex. Builds may change the visible BLE prefix
// (CONFIG_HOMEHUB_BLE_NAME_PREFIX) and bench boards add a suffix
// (CONFIG_HOMEHUB_BLE_NAME_SUFFIX). A product in the Muse Gadget catalog adds
// its model code (CONFIG_HOMEHUB_BLE_PRODUCT_CODE): MuseGadget-<PRODUCT>-XXXXXX,
// XXXXXX then from its Bluetooth address, or still from the Wi-Fi MAC on the
// ESP32 catalog boards (name_tail_is_bt_address()). None of them changes the
// node id.
#define BLE_NAME_PREFIX CONFIG_HOMEHUB_BLE_NAME_PREFIX CONFIG_HOMEHUB_BLE_NAME_SUFFIX
// Every build of this SDK offers gadget-XXXXXX. Firmware for a product whose
// devices hold Muse's Home Link device token defines MUSE_NODE_ID_PREFIX
// "homelink" (docs/product-integration.md).
#ifndef MUSE_NODE_ID_PREFIX
#define MUSE_NODE_ID_PREFIX "gadget"
#endif
_Static_assert(sizeof(MUSE_NODE_ID_PREFIX) > 1 && sizeof(MUSE_NODE_ID_PREFIX) - 1 <= 16,
               "MUSE_NODE_ID_PREFIX must be 1 to 16 characters");
// The id setups offered before setup stored it (identity_unstored_id_usable()).
#define UNSTORED_NODE_ID_PREFIX "homelink"
#define PRODUCT_CODE CONFIG_HOMEHUB_BLE_PRODUCT_CODE
// The name has to fit the scan response with the -XXXXXX tail.
_Static_assert(sizeof(BLE_NAME_PREFIX) - 1 + (sizeof(PRODUCT_CODE) > 1 ? sizeof(PRODUCT_CODE) : 0) <= 22,
               "BLE name prefix, suffix and product code together exceed 22 characters");

// The catalog names a product MuseGadget-<PRODUCT>-XXXXXX, XXXXXX the last
// three bytes of its Bluetooth address (what a BLE scan shows): a product
// code brings that tail with it, and CONFIG_HOMEHUB_BLE_NAME_BT_ADDRESS asks
// for it without one. Otherwise the tail is the Wi-Fi STA MAC's, as SDK
// boards have always advertised (MuseGadget-XXXXXX, the node_id's digits).
// ESP32 catalog boards may keep that tail with their code:
// CONFIG_HOMEHUB_BLE_NAME_TAIL_WIFI_MAC.
static bool name_tail_is_bt_address(void) {
#if CONFIG_HOMEHUB_BLE_NAME_BT_ADDRESS
    return true;
#elif CONFIG_HOMEHUB_BLE_NAME_TAIL_WIFI_MAC
    return false;
#else
    return PRODUCT_CODE[0] != '\0';
#endif
}

// The MAC-derived strings, in two buffers so a reader of the one in use never
// sees it rewritten (they change only when the coprocessor's MAC differs from
// the cached one, identity_refresh_mac()). Every derivation is followed by
// identity_refresh_node_id(), so the setup id s_node_id may point at is never
// the buffer being written.
struct mac_strings {
    char setup_node_id[32];
    char ble_name[32];
    char mac[18];
    char device_id[48];
};
static struct mac_strings s_mac_strings[2];
static int s_mac_slot;
static _Atomic(const struct mac_strings *) s_strings = &s_mac_strings[0];
// The stored id, in two buffers so a reader of the one in use never sees it
// rewritten (it changes only when a setup commits).
static char s_stored_node_id[2][32];
static int s_stored_slot;
static _Atomic(const char *) s_node_id = "";
// Set over serial (sdk_token_console.h), which the web flasher does after
// installing a build that has no token of its own.
static char s_sdk_token[IDENTITY_SDK_TOKEN_LEN + 1];

#define SDK_TOKEN_KEY "sdk_token"
// Cleared with the pairing credentials (config_clear_pairing).
#define PAIRED_SDK_TOKEN_KEY "pair_sdk_hint"
#define NO_SDK_TOKEN_HINT "none"
// The coprocessor's STA MAC, cached so a boot names the device without waiting
// for the coprocessor to start (~1.5 s). Written once a live read succeeded;
// identity_refresh_mac() keeps it current. Not a pairing credential: it stays
// through an unpair (the MAC is the hardware's, not the owner's).
#define STA_MAC_KEY "sta_mac"

#if CONFIG_ESP_HOSTED_ENABLED
static bool cached_sta_mac(uint8_t mac[6]) {
    char cached[18];
    if (!config_get_str(STA_MAC_KEY, cached, sizeof(cached))) return false;
    unsigned v[6];
    char extra;
    // Exactly xx:xx:xx:xx:xx:xx (the %c takes any trailing byte).
    if (sscanf(cached, "%2x:%2x:%2x:%2x:%2x:%2x%c",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &extra) != 6) return false;
    bool any = false;
    for (int i = 0; i < 6; i++) {
        mac[i] = (uint8_t)v[i];
        any |= mac[i] != 0;
    }
    return any;   // the zeros fallback was never a MAC to keep
}
#endif

static void derive_mac_strings(const uint8_t mac[6]) {
    struct mac_strings *next = &s_mac_strings[s_mac_slot ^ 1];
    snprintf(next->setup_node_id, sizeof(next->setup_node_id), "%s-%02x%02x%02x",
             MUSE_NODE_ID_PREFIX, mac[3], mac[4], mac[5]);
    uint8_t tail[6];
    memcpy(tail, mac, sizeof(tail));
    if (name_tail_is_bt_address() && esp_read_mac(tail, ESP_MAC_BT) != ESP_OK) {
        ESP_LOGW(TAG, "no Bluetooth address; the name ends in the Wi-Fi MAC's bytes");
        memcpy(tail, mac, sizeof(tail));
    }
    snprintf(next->ble_name, sizeof(next->ble_name), BLE_NAME_PREFIX "%s%s-%02X%02X%02X",
             PRODUCT_CODE[0] ? "-" : "", PRODUCT_CODE, tail[3], tail[4], tail[5]);
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    memcpy(next->mac, mac_str, sizeof(mac_str));
    snprintf(next->device_id, sizeof(next->device_id), "hatch-link:%s", mac_str);
    s_mac_slot ^= 1;
    atomic_store(&s_strings, next);
}

void identity_init(void) {
    uint8_t mac[6] = {0};
#if CONFIG_ESP_HOSTED_ENABLED
    /* The STA MAC is the Wi-Fi coprocessor's. The cached one names the device
     * at once (no coprocessor wait); without a cache, app_run() brings Wi-Fi
     * up first and a failed read is retried before using zeros.
     * identity_refresh_mac() verifies the cache once the coprocessor is up. */
    bool cached = cached_sta_mac(mac);
    esp_err_t err = ESP_OK;
    if (!cached) {
        err = esp_wifi_get_mac(WIFI_IF_STA, mac);
        for (int i = 0; i < 4 && err != ESP_OK; i++) {
            vTaskDelay(pdMS_TO_TICKS(250));
            err = esp_wifi_get_mac(WIFI_IF_STA, mac);
        }
    }
#else
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
#endif
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "STA MAC unavailable (%s); using zeros", esp_err_to_name(err));
    }
    derive_mac_strings(mac);
    identity_refresh_node_id();
#if CONFIG_ESP_HOSTED_ENABLED
    if (err == ESP_OK && !cached && !config_set_str(STA_MAC_KEY, identity_mac())) {
        ESP_LOGW(TAG, "couldn't cache the STA MAC; the next boot waits for the coprocessor");
    }
#endif
    ESP_LOGI(TAG, "node_id=%s ble_name=%s", identity_node_id(), identity_ble_name());

    char stored[sizeof(s_sdk_token) + 1];
    if (config_get_str(SDK_TOKEN_KEY, stored, sizeof(stored))) {
        if (identity_sdk_token_valid(stored)) {
            memcpy(s_sdk_token, stored, sizeof(s_sdk_token));
        } else {
            ESP_LOGW(TAG, "ignoring an invalid stored SDK token");
        }
    }
}

// identity_refresh_node_id() runs on more than one task (a setup's commit, a token refresh, a connect): one at a time.
static atomic_flag s_refreshing = ATOMIC_FLAG_INIT;
#define NODE_ID_READ_TRIES 3

bool identity_refresh_node_id(void) {
    while (atomic_flag_test_and_set(&s_refreshing)) vTaskDelay(1);
    const char *before = atomic_load(&s_node_id);
    const char *use;
    char stored[sizeof(s_stored_node_id[0])];
    config_key_lookup_t found = config_read_node_id(stored, sizeof(stored));
    for (int i = 1; found == CONFIG_KEY_LOOKUP_ERROR && i < NODE_ID_READ_TRIES; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
        found = config_read_node_id(stored, sizeof(stored));
    }
    if (found == CONFIG_KEY_FOUND) {
        // The id this device was set up with: never renamed.
        if (strcmp(stored, before) == 0) {
            atomic_flag_clear(&s_refreshing);
            return false;
        }
        s_stored_slot ^= 1;
        memcpy(s_stored_node_id[s_stored_slot], stored, sizeof(stored));
        use = s_stored_node_id[s_stored_slot];
    } else if (found == CONFIG_KEY_LOOKUP_ERROR) {
        // A stored id that can't be read is no proof there's none: no id until it reads (identity_paired_node_id()
        // reads it again), never the setup id in its place.
        ESP_LOGW(TAG, "the stored node id can't be read; none in use until it can");
        use = "";
    } else if ((config_key_lookup("access_token") != CONFIG_KEY_NOT_FOUND
                || config_key_lookup("auth_token") != CONFIG_KEY_NOT_FOUND)
               && !identity_unstored_id_usable()) {
        // Credentials stored with none (firmware before ids were stored: their tokens are homelink-XXXXXX's), or
        // ones that can't be read: the setup id only once both tokens read as absent. No id to use them under
        // (boot unpairs such a setup, app.c).
        use = "";
    } else {
        use = atomic_load(&s_strings)->setup_node_id;   // not set up
    }
    atomic_store(&s_node_id, use);
    atomic_flag_clear(&s_refreshing);
    return strcmp(before, use) != 0;
}

const char *identity_node_id(void) { return atomic_load(&s_node_id); }

const char *identity_paired_node_id(void) {
    const char *node = identity_node_id();
    if (!node[0]) {
        identity_refresh_node_id();   // read again: one that couldn't be read before may read now
        node = identity_node_id();
    }
    return node;
}
const char *identity_setup_node_id(void) { return atomic_load(&s_strings)->setup_node_id; }
bool identity_unstored_id_usable(void) { return strcmp(MUSE_NODE_ID_PREFIX, UNSTORED_NODE_ID_PREFIX) == 0; }
const char *identity_ble_name(void) { return atomic_load(&s_strings)->ble_name; }
const char *identity_mac(void) { return atomic_load(&s_strings)->mac; }
const char *identity_device_id(void) { return atomic_load(&s_strings)->device_id; }

bool identity_mac_cached(void) {
#if CONFIG_ESP_HOSTED_ENABLED
    uint8_t mac[6];
    return cached_sta_mac(mac);
#else
    return true;   // the MAC is the chip's own efuse: nothing to wait for
#endif
}

// One at a time (wifi_mgr_init() runs on app_main or, lazily, a join's task).
static atomic_flag s_mac_refreshing = ATOMIC_FLAG_INIT;

void identity_refresh_mac(const uint8_t mac[6]) {
#if CONFIG_ESP_HOSTED_ENABLED
    bool any = false;
    for (int i = 0; i < 6; i++) any |= mac[i] != 0;
    if (!any) return;   // zeros are no MAC to verify against
    char fresh[18];
    snprintf(fresh, sizeof(fresh), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    while (atomic_flag_test_and_set(&s_mac_refreshing)) vTaskDelay(1);
    const char *current = atomic_load(&s_strings)->mac;
    if (strcmp(fresh, current) != 0) {
        // A coprocessor replaced (or a first read that failed): the name and
        // the setup id follow the real MAC; a set-up device keeps its stored
        // node id (identity_refresh_node_id()), so its pairing stays.
        ESP_LOGW(TAG, "STA MAC %s, not %s; renaming (the stored node id stays)", fresh, current);
        if (!config_set_str(STA_MAC_KEY, fresh)) {
            ESP_LOGW(TAG, "couldn't cache the STA MAC");
        }
        derive_mac_strings(mac);
        identity_refresh_node_id();
    }
    atomic_flag_clear(&s_mac_refreshing);
#else
    (void)mac;
#endif
}
const char *identity_sdk_token(void) {
    if (s_sdk_token[0]) return s_sdk_token;
    return CONFIG_GADGET_SDK_TOKEN[0] ? CONFIG_GADGET_SDK_TOKEN : NULL;
}

// The same check as cmake/validate_config.cmake: "mgst_", then base64url of
// 32 bytes, whose last character carries only four bits.
bool identity_sdk_token_valid(const char *token) {
    if (!token || strlen(token) != IDENTITY_SDK_TOKEN_LEN || strncmp(token, "mgst_", 5) != 0) {
        return false;
    }
    for (const char *c = token + 5; *c; c++) {
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-') return false;
    }
    return strchr("AEIMQUYcgkosw048", token[IDENTITY_SDK_TOKEN_LEN - 1]) != NULL;
}

// Pairing and the API client take the token at boot, so it stays the same
// until the next one.
bool identity_set_sdk_token(const char *token) {
    return identity_sdk_token_valid(token) && config_set_str(SDK_TOKEN_KEY, token);
}

static void sdk_token_hint(char out[IDENTITY_SDK_TOKEN_HINT_LEN + 1]) {
    const char *token = identity_sdk_token();
    snprintf(out, IDENTITY_SDK_TOKEN_HINT_LEN + 1, "%.*s", IDENTITY_SDK_TOKEN_HINT_LEN,
             token ? token : NO_SDK_TOKEN_HINT);
}

void identity_note_paired_sdk_token(void) {
    char hint[IDENTITY_SDK_TOKEN_HINT_LEN + 1];
    sdk_token_hint(hint);
    if (!config_set_str(PAIRED_SDK_TOKEN_KEY, hint)) {
        ESP_LOGW(TAG, "couldn't store which SDK token pairing used");
    }
}

bool identity_sdk_token_changed_since_pairing(char *paired_hint, size_t cap) {
    char paired[IDENTITY_SDK_TOKEN_HINT_LEN + 1];
    if (!config_get_str(PAIRED_SDK_TOKEN_KEY, paired, sizeof(paired))) return false;
    char current[IDENTITY_SDK_TOKEN_HINT_LEN + 1];
    sdk_token_hint(current);
    if (strcmp(paired, current) == 0) return false;
    if (paired_hint && cap) snprintf(paired_hint, cap, "%s", paired);
    return true;
}
