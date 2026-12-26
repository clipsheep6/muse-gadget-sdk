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

// Runs main/identity.c as a hosted build (CONFIG_ESP_HOSTED_ENABLED=1, the
// Wi-Fi MAC is the coprocessor's) against an in-memory config store and a fake
// radio: the cached STA MAC names the device with no coprocessor wait, the
// first boot caches what it read, and identity_refresh_mac() keeps the cache
// current without renaming a set-up device (tests/test_link_identity_mac.py).

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "identity.h"

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

#define MAX_ENTRIES 8

static struct {
    char key[32];
    char value[64];
} s_entries[MAX_ENTRIES];

static int find(const char *key) {
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (s_entries[i].key[0] && strcmp(s_entries[i].key, key) == 0) return i;
    }
    return -1;
}

bool config_get_str(const char *key, char *out, size_t buf_size) {
    int i = find(key);
    if (i < 0 || strlen(s_entries[i].value) >= buf_size) return false;
    strcpy(out, s_entries[i].value);
    return true;
}

bool config_set_str(const char *key, const char *value) {
    int i = find(key);
    for (int j = 0; i < 0 && j < MAX_ENTRIES; j++) {
        if (!s_entries[j].key[0]) i = j;
    }
    if (i < 0) return false;
    snprintf(s_entries[i].key, sizeof(s_entries[i].key), "%s", key);
    snprintf(s_entries[i].value, sizeof(s_entries[i].value), "%s", value);
    return true;
}

config_key_lookup_t config_read_node_id(char *out, size_t size) {
    out[0] = '\0';
    int i = find("node_id");
    if (i < 0) return CONFIG_KEY_NOT_FOUND;
    return config_get_str("node_id", out, size) && out[0] ? CONFIG_KEY_FOUND : CONFIG_KEY_LOOKUP_ERROR;
}

config_key_lookup_t config_key_lookup(const char *key) {
    return find(key) >= 0 ? CONFIG_KEY_FOUND : CONFIG_KEY_NOT_FOUND;
}

static void erase(const char *key) {
    int i = find(key);
    if (i >= 0) memset(&s_entries[i], 0, sizeof(s_entries[i]));
}

// The fake coprocessor radio: a MAC, calls counted, and failures injected for
// the first N calls (a large N: every call fails).
static uint8_t s_radio_mac[6] = {0, 0, 0, 0x11, 0x22, 0x33};
static int s_radio_calls;
static int s_radio_fail_first;

esp_err_t esp_wifi_get_mac(wifi_interface_t ifx, uint8_t mac[6]) {
    CHECK(ifx == WIFI_IF_STA, "asked for interface %d, not the STA", (int)ifx);
    s_radio_calls++;
    if (s_radio_calls <= s_radio_fail_first) return ESP_FAIL;
    memcpy(mac, s_radio_mac, 6);
    return ESP_OK;
}

// The Bluetooth address ends 44:55:66 (the Wi-Fi tail is the default name's).
esp_err_t esp_read_mac(uint8_t *mac, int type) {
    memset(mac, 0, 6);
    if (type == ESP_MAC_BT) {
        mac[3] = 0x44, mac[4] = 0x55, mac[5] = 0x66;
        return ESP_OK;
    }
    if (type == ESP_MAC_WIFI_STA) {
        memcpy(mac, s_radio_mac, 6);
        return ESP_OK;
    }
    return ESP_FAIL;
}

static void check_strings(const char *node, const char *name, const char *mac) {
    CHECK(strcmp(identity_setup_node_id(), node) == 0, "setup id was %s, not %s",
          identity_setup_node_id(), node);
    CHECK(strcmp(identity_ble_name(), name) == 0, "ble_name was %s, not %s",
          identity_ble_name(), name);
    CHECK(strcmp(identity_mac(), mac) == 0, "mac was %s, not %s", identity_mac(), mac);
    char device[64];
    snprintf(device, sizeof(device), "hatch-link:%s", mac);
    CHECK(strcmp(identity_device_id(), device) == 0, "device id was %s, not %s",
          identity_device_id(), device);
}

// First boot: no cache, the coprocessor's MAC read (with retries) and cached.
static void test_first_boot_caches(void) {
    CHECK(!identity_mac_cached(), "an empty store reported a cached MAC");
    s_radio_fail_first = 2;   // two failures, then the read succeeds
    identity_init();
    CHECK(s_radio_calls == 3, "the read took %d calls, not 3", s_radio_calls);
    check_strings("gadget-112233", "MuseGadget-112233", "00:00:00:11:22:33");
    CHECK(strcmp(identity_node_id(), "gadget-112233") == 0, "node_id was %s", identity_node_id());
    char cached[18] = "";
    CHECK(config_get_str("sta_mac", cached, sizeof(cached))
          && strcmp(cached, "00:00:00:11:22:33") == 0, "the MAC was not cached (%s)", cached);
    CHECK(identity_mac_cached(), "the cached MAC not seen");
}

// A cached boot: the name comes from NVS, the radio never asked.
static void test_cached_boot_no_radio(void) {
    config_set_str("sta_mac", "00:00:00:aa:bb:cc");
    int calls = s_radio_calls;
    identity_init();
    CHECK(s_radio_calls == calls, "a cached boot asked the coprocessor (%d calls)",
          s_radio_calls - calls);
    check_strings("gadget-aabbcc", "MuseGadget-AABBCC", "00:00:00:aa:bb:cc");
    CHECK(identity_mac_cached(), "the cached MAC not seen");
}

// The coprocessor's MAC matches the cache: nothing rewritten.
static void test_refresh_same_mac(void) {
    const char *name = identity_ble_name();
    const uint8_t same[6] = {0, 0, 0, 0xaa, 0xbb, 0xcc};
    identity_refresh_mac(same);
    CHECK(identity_ble_name() == name, "a matching MAC rewrote the name");
    check_strings("gadget-aabbcc", "MuseGadget-AABBCC", "00:00:00:aa:bb:cc");
    const uint8_t zeros[6] = {0};
    identity_refresh_mac(zeros);   // no MAC to verify against
    check_strings("gadget-aabbcc", "MuseGadget-AABBCC", "00:00:00:aa:bb:cc");
}

// A different MAC (a coprocessor replaced): the cache and the strings follow;
// a set-up device keeps its stored node id, an unset one takes the new id.
static void test_refresh_changed_mac_keeps_pairing(void) {
    config_set_str("node_id", "homelink-aabbcc");
    config_set_str("access_token", "token");
    identity_init();   // the cached boot of a set-up device
    CHECK(strcmp(identity_node_id(), "homelink-aabbcc") == 0, "node_id was %s", identity_node_id());

    const uint8_t fresh[6] = {0, 0, 0, 0x11, 0x22, 0x33};
    identity_refresh_mac(fresh);
    check_strings("gadget-112233", "MuseGadget-112233", "00:00:00:11:22:33");
    CHECK(strcmp(identity_node_id(), "homelink-aabbcc") == 0,
          "a MAC change renamed the set-up device (%s)", identity_node_id());
    char cached[18] = "";
    CHECK(config_get_str("sta_mac", cached, sizeof(cached))
          && strcmp(cached, "00:00:00:11:22:33") == 0, "the cache was not updated (%s)", cached);

    erase("node_id");
    erase("access_token");
    CHECK(identity_refresh_node_id(), "the unpaired device kept the stored id");
    CHECK(strcmp(identity_node_id(), "gadget-112233") == 0, "node_id was %s", identity_node_id());
}

// A cache that isn't a MAC: the live read runs and writes a good cache.
static void test_corrupt_cache_falls_back(void) {
    const char *bad[] = {
        "zz:zz:zz:zz:zz:zz", "00:00:00:00:00:00", "00:00:00:11:22:33x",
        "00:00:00:11:22", "", "00-00-00-11-22-33",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        config_set_str("sta_mac", bad[i]);
        CHECK(!identity_mac_cached(), "a corrupt cache (%s) reported as a MAC", bad[i]);
        int calls = s_radio_calls;
        s_radio_fail_first = 0;
        identity_init();
        CHECK(s_radio_calls == calls + 1, "the fallback read took %d calls", s_radio_calls - calls);
        check_strings("gadget-112233", "MuseGadget-112233", "00:00:00:11:22:33");
        char cached[18] = "";
        CHECK(config_get_str("sta_mac", cached, sizeof(cached))
              && strcmp(cached, "00:00:00:11:22:33") == 0, "the cache was not repaired (%s)", cached);
    }
}

// First boot with the coprocessor unreadable: zeros, nothing cached; the MAC
// that arrives later (wifi_mgr_on_mac) derives the name and caches it.
static void test_failed_read_not_cached_then_refresh(void) {
    erase("sta_mac");
    s_radio_fail_first = 1000;   // every read fails
    int calls = s_radio_calls;
    identity_init();
    CHECK(s_radio_calls == calls + 5, "the retry path took %d calls, not 5", s_radio_calls - calls);
    check_strings("gadget-000000", "MuseGadget-000000", "00:00:00:00:00:00");
    CHECK(!identity_mac_cached(), "the zeros fallback was cached");

    const uint8_t late[6] = {0, 0, 0, 0x11, 0x22, 0x33};
    identity_refresh_mac(late);
    check_strings("gadget-112233", "MuseGadget-112233", "00:00:00:11:22:33");
    CHECK(identity_mac_cached(), "the late MAC not cached");
}

int main(void) {
    test_first_boot_caches();
    test_cached_boot_no_radio();
    test_refresh_same_mac();
    test_refresh_changed_mac_keeps_pairing();
    test_corrupt_cache_falls_back();
    test_failed_read_not_cached_then_refresh();
    puts("identity mac harness: PASS");
    return 0;
}