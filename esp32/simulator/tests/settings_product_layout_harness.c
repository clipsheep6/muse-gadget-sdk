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

/* The product settings' redesigned LVGL layout (muse_settings_product.c):
 * the pure-black screen and graphite cards, finger-sized whole rows with the
 * compact Close/Back nav, the per-panel geometry (square list viewport, round
 * chord margins with text inside the circle), scroll reachability and memory,
 * the runtime English/Chinese Language row, and the armed-danger two-tap
 * confirms with their timeout.
 * argv: w h round corner_px [home.ppm [network.ppm [display.ppm [system.ppm
 * [scene_dir]]]]] — the optional paths screenshot those pages (system shows
 * the version row); scene_dir writes the full group/subpage/eye-care set. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep the private builders visible without adding firmware test APIs. */
#include "../../components/muse/muse_settings_product.c"

static muse_board_t test_board;
const muse_board_t *muse_board = &test_board;

/* The settings store: a small in-RAM key/value stand-in for NVS. */
static struct { char key[16]; uint8_t v; bool used; } s_prefs[16];
uint8_t muse_settings_product_u8(const char *key, uint8_t def)
{
    for (size_t i = 0; i < sizeof(s_prefs) / sizeof(s_prefs[0]); i++) {
        if (s_prefs[i].used && !strcmp(s_prefs[i].key, key)) {
            return s_prefs[i].v;
        }
    }
    return def;
}
void muse_settings_set_product_u8(const char *key, uint8_t v)
{
    for (size_t i = 0; i < sizeof(s_prefs) / sizeof(s_prefs[0]); i++) {
        if (!s_prefs[i].used || !strcmp(s_prefs[i].key, key)) {
            strlcpy(s_prefs[i].key, key, sizeof(s_prefs[i].key));
            s_prefs[i].v = v;
            s_prefs[i].used = true;
            return;
        }
    }
    abort();
}

/* The build string a real image carries (version.cmake: X.Y.Z+g<sha>.dirty);
 * mutable so the two-line clamp can be exercised at the field's 31-char max. */
static esp_app_desc_t s_desc = { .version = "1.0.0+g6dd35c3b.dirty", .idf_ver = "v6.0.3" };
const esp_app_desc_t *esp_app_get_description(void)
{
    return &s_desc;
}
void esp_log_write(esp_log_level_t level, const char *tag, const char *format, ...)
{
    (void)level;
    (void)tag;
    (void)format;
}
int64_t esp_timer_get_time(void) { static int64_t t; return t += 1000000; }

int muse_settings_volume(void) { return 70; }
void muse_settings_set_volume(int v) { (void)v; }
bool muse_settings_speaker_on(void) { return true; }
void muse_settings_set_speaker_on(bool v) { (void)v; }
int muse_settings_brightness(void) { return 70; }
int muse_settings_sleep_s(void) { return 60; }
void muse_settings_set_sleep_s(int v) { (void)v; }
bool muse_settings_haptics(void) { return true; }
void muse_settings_set_haptics(bool v) { (void)v; }
void muse_settings_wifi(char ssid[MUSE_SSID_MAX + 1], char pass[MUSE_PASS_MAX + 1])
{
    strlcpy(ssid, "A home network", MUSE_SSID_MAX + 1);
    pass[0] = '\0';
}
void muse_settings_set_wifi(const char *ssid, const char *pass) { (void)ssid; (void)pass; }
void muse_audio_set_volume(int v) { (void)v; }
void muse_ui_show_volume_hint(int v) { (void)v; }
void muse_ui_preview_brightness(int v) { (void)v; }
void muse_display_fsm_set_brightness(int v) { (void)v; }
void muse_wifi_status(muse_wifi_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = MUSE_WIFI_CONNECTED;
    strlcpy(out->ip, "192.168.1.42", sizeof(out->ip));
}
bool muse_wifi_connected(void) { return true; }
static int gotos;
void muse_ui_goto(const char *page) { (void)page; gotos++; }
bool muse_ui_dark(void) { return false; }
bool muse_ui_card_shown(void) { return false; }
bool muse_ui_run_in_lvgl(void (*fn)(const char *arg), const char *arg) { fn(arg); return true; }
void muse_ui_set_avatar_gate(bool (*enabled)(void)) { (void)enabled; }
/* Account avatar opt-in: record the source the setting row selects. */
static int s_avatar_selected = -1;
void muse_avatar_select(muse_avatar_source_t source) { s_avatar_selected = source; }
/* TTS policy stand-in: Auto with the account's realtime allowed, two
 * registered providers with different voice catalogs (d80), the first-use
 * notice pending until acknowledged. set_provider mirrors the real policy:
 * it re-arms the notice and resets a voice the new provider's catalog lacks
 * (the reset itself is tested against the real source in muse_tts_policy_harness). */
static muse_tts_mode_t s_tts_mode = MUSE_TTS_MODE_AUTO;
static muse_tts_cap_t s_tts_cap = MUSE_TTS_CAP_ALLOWED;
static bool s_tts_notice = true;
static char s_tts_voice[40];
static const muse_tts_voice_t s_edge_voices[] = {
    { "zh-CN-XiaoxiaoNeural",   "Xiaoxiao",   "zh-CN" },
    { "zh-CN-YunxiNeural",      "Yunxi",      "zh-CN" },
    { "zh-CN-YunjianNeural",    "Yunjian",    "zh-CN" },
    { "zh-CN-XiaoyiNeural",     "Xiaoyi",     "zh-CN" },
    { "zh-CN-XiaochenNeural",   "Xiaochen",   "zh-CN" },
    { "zh-CN-XiaohanNeural",    "Xiaohan",    "zh-CN" },
    { "zh-CN-XiaomoNeural",     "Xiaomo",     "zh-CN" },
    { "zh-CN-YunyangNeural",    "Yunyang",    "zh-CN" },
    { "zh-CN-YunyeNeural",      "Yunye",      "zh-CN" },
    { "zh-CN-XiaoshuangNeural", "Xiaoshuang", "zh-CN" },
    { "en-US-AriaNeural",       "Aria",       "en-US" },
    { "en-US-GuyNeural",        "Guy",        "en-US" },
    { "en-US-JennyNeural",      "Jenny",      "en-US" },
    { "en-US-MichelleNeural",   "Michelle",   "en-US" },
};
static const muse_tts_voice_t s_t2_voices[] = {
    { "t2-alpha", "Alpha", "en-US" },
    { "t2-beta",  "Beta",  "zh-CN" },
};
static const struct {
    const char *name, *label;
    const muse_tts_voice_t *voices;
    size_t n;
} s_tts_providers[] = {
    { "edge",  "Edge TTS",  s_edge_voices, sizeof(s_edge_voices) / sizeof(s_edge_voices[0]) },
    { "test2", "Test Two",  s_t2_voices,   sizeof(s_t2_voices) / sizeof(s_t2_voices[0]) },
};
static size_t s_tts_provider;
void muse_tts_policy_set_mode(muse_tts_mode_t mode) { s_tts_mode = mode; }
muse_tts_mode_t muse_tts_policy_mode(void) { return s_tts_mode; }
muse_tts_mode_t muse_tts_policy_effective_mode(void) { return MUSE_TTS_MODE_A; }
muse_tts_cap_t muse_tts_policy_cap_a(void) { return s_tts_cap; }
void muse_tts_policy_set_voice(const char *voice) { strlcpy(s_tts_voice, voice, sizeof s_tts_voice); }
const char *muse_tts_policy_voice(void) { return s_tts_voice; }
const char *muse_tts_policy_provider(void) { return s_tts_providers[s_tts_provider].name; }
void muse_tts_policy_set_provider(const char *name)
{
    for (size_t i = 0; i < sizeof(s_tts_providers) / sizeof(s_tts_providers[0]); i++) {
        if (!strcmp(s_tts_providers[i].name, name)) s_tts_provider = i;
    }
    s_tts_notice = true;
    if (s_tts_voice[0] && s_tts_providers[s_tts_provider].n) {
        bool found = false;
        for (size_t j = 0; j < s_tts_providers[s_tts_provider].n; j++) {
            if (!strcmp(s_tts_providers[s_tts_provider].voices[j].id, s_tts_voice)) found = true;
        }
        if (!found) s_tts_voice[0] = '\0';
    }
}
size_t muse_tts_policy_provider_count(void) { return sizeof(s_tts_providers) / sizeof(s_tts_providers[0]); }
const char *muse_tts_policy_provider_name(size_t i) { return s_tts_providers[i].name; }
const char *muse_tts_policy_provider_label(size_t i) { return s_tts_providers[i].label; }
size_t muse_tts_policy_provider_voice_count(size_t i)
{
    return i < muse_tts_policy_provider_count() ? s_tts_providers[i].n : 0;
}
const muse_tts_voice_t *muse_tts_policy_provider_voice(size_t i, size_t j)
{
    return j < muse_tts_policy_provider_voice_count(i) ? &s_tts_providers[i].voices[j] : NULL;
}
size_t muse_tts_policy_active_provider_index(void) { return s_tts_provider; }
bool muse_tts_policy_notice_pending(void) { return s_tts_notice; }
void muse_tts_policy_ack_notice(void) { s_tts_notice = false; }
/* d83: test2 stands in for a keyed provider; the key state is a test knob.
 * The fallback config mirrors the real policy's registered-name check. */
static bool s_tts_key_set;
static char s_tts_fb[16];
bool muse_tts_policy_provider_keyed(size_t i) { return i == 1; }
bool muse_tts_policy_provider_key_set(size_t i) { return i == 1 && s_tts_key_set; }
bool muse_tts_policy_set_fallback_provider(const char *name)
{
    if (name && name[0]) {
        bool known = false;
        for (size_t i = 0; i < sizeof(s_tts_providers) / sizeof(s_tts_providers[0]); i++) {
            if (!strcmp(s_tts_providers[i].name, name)) known = true;
        }
        if (!known) return false;
    }
    strlcpy(s_tts_fb, name ? name : "", sizeof s_tts_fb);
    return true;
}
const char *muse_tts_policy_fallback_provider(void) { return s_tts_fb; }
bool muse_tts_policy_fallback_engaged(void) { return false; }
void muse_voice_set_capture_gate(bool (*blocked)(void)) { (void)blocked; }
muse_mode_t muse_state_mode(float *secs) { if (secs) *secs = 0; return MUSE_MODE_IDLE; }
bool muse_state_asleep(void) { return false; }
void muse_control_ui_close(void) {}
/* The clock: a fresh device defaults to UTC+8, 24-hour, unsynced (muse_clock.c).
 * A prefs-only set (ms INT64_MIN) keeps the time unset and applies offset/flags. */
static struct { int64_t ms; int16_t off; uint8_t flags; } s_clk = { INT64_MIN, 480, 1 };
static int clock_sets;
void muse_clock_get(int64_t *ms, int16_t *off, uint8_t *flags)
{
    *ms = s_clk.ms;
    *off = s_clk.off;
    *flags = s_clk.flags;
}
void muse_clock_set(int64_t ms, bool has_off, int16_t off, bool has_flags, uint8_t flags, bool store)
{
    (void)store;
    clock_sets++;
    if (ms != INT64_MIN) s_clk.ms = ms;
    if (has_off) s_clk.off = off;
    if (has_flags) s_clk.flags = flags;
}
bool muse_clock_local(struct tm *out)
{
    memset(out, 0, sizeof(*out));
    out->tm_hour = 10;
    out->tm_min = 9;
    return true;
}
static int resets;
void muse_link_reset_setup(void) { resets++; }
void muse_account_forget(void) {}
void muse_chat_config_changed(void) {}
static int power_offs;
static esp_err_t fake_power_off(void) { power_offs++; return ESP_OK; }
/* The charge-limit seams (d77 T5): the settings page notifies the input
 * task on every write and reads the holding state for the subpage note. */
static int charge_notifies;
void muse_input_charge_settings_changed(void) { charge_notifies++; }
static bool s_charge_holding;
bool muse_input_charge_holding(void) { return s_charge_holding; }
static esp_err_t fake_charge_enable(bool on) { (void)on; return ESP_OK; }
size_t muse_sim_strlcpy(char *dst, const char *src, size_t cap)
{
    size_t len = strlen(src);
    if (cap) {
        size_t n = len < cap ? len : cap - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}

/* The panel's pixels (RGB565), for the screenshot. */
static uint16_t *s_frame;
static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    int w = area->x2 - area->x1 + 1;
    for (int y = area->y1; y <= area->y2; y++) {
        memcpy(s_frame + (size_t)y * test_board.width + area->x1,
               pixels + (size_t)(y - area->y1) * w * 2, (size_t)w * 2);
    }
    lv_display_flush_ready(display);
}
static void screenshot(const char *path)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    fprintf(f, "P6\n%d %d\n255\n", test_board.width, test_board.height);
    for (size_t i = 0; i < (size_t)test_board.width * test_board.height; i++) {
        uint16_t p = s_frame[i];
        uint8_t rgb[3] = { (uint8_t)((p >> 11) * 255 / 31), (uint8_t)(((p >> 5) & 63) * 255 / 63),
                           (uint8_t)((p & 31) * 255 / 31) };
        fwrite(rgb, 1, sizeof(rgb), f);
    }
    assert(fclose(f) == 0);
}

static lv_area_t area(lv_obj_t *obj)
{
    lv_area_t b;
    lv_obj_update_layout(s_root);
    lv_obj_get_coords(obj, &b);
    return b;
}

/* Every corner of the box inside the panel's circle. */
static bool in_circle(lv_area_t b)
{
    const int r = test_board.width / 2;
    const int xs[] = { b.x1, b.x2 + 1 }, ys[] = { b.y1, b.y2 + 1 };
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            int dx = xs[i] - r, dy = ys[j] - r;
            if (dx * dx + dy * dy > r * r) {
                return false;
            }
        }
    }
    return true;
}

static bool box_inside(lv_area_t b, lv_area_t in)
{
    return b.x1 >= in.x1 && b.y1 >= in.y1 && b.x2 <= in.x2 && b.y2 <= in.y2;
}

/* The label with this text under root, or NULL. */
static lv_obj_t *find_label(lv_obj_t *root, const char *text)
{
    if (lv_obj_check_type(root, &lv_label_class) && !strcmp(lv_label_get_text(root), text)) {
        return root;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *l = find_label(lv_obj_get_child(root, (int32_t)i), text);
        if (l) {
            return l;
        }
    }
    return NULL;
}

/* The label whose text starts with prefix, or NULL. A DOTS-ellipsized row
 * keeps only its head, so the gate rows are matched by their stable start. */
static lv_obj_t *find_label_prefix(lv_obj_t *root, const char *prefix)
{
    if (lv_obj_check_type(root, &lv_label_class) && !strncmp(lv_label_get_text(root), prefix, strlen(prefix))) {
        return root;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *l = find_label_prefix(lv_obj_get_child(root, (int32_t)i), prefix);
        if (l) {
            return l;
        }
    }
    return NULL;
}

/* A card row's checks: finger height and inside the list's window. On a
 * round panel the card's background corners may clip the circle, but its
 * text, value and chevron may not. Notes (plain labels) check their first
 * and last text line the same way. */
static void row_ok(lv_obj_t *c, lv_area_t win)
{
    lv_area_t b = area(c);
    assert(box_inside(b, win));
    if (lv_obj_check_type(c, &lv_label_class)) {
        if (test_board.round) {
            int lh = lv_font_get_line_height(lv_obj_get_style_text_font(c, 0));
            lv_area_t first = { b.x1, b.y1, b.x2, b.y1 + lh };
            lv_area_t last = { b.x1, b.y2 - lh, b.x2, b.y2 };
            assert(in_circle(first) && in_circle(last));
        }
        return;
    }
    if (!test_board.round && test_board.width == 480) {
        assert(lv_obj_get_height(c) >= 88);
        for (uint32_t i = 0; i < lv_obj_get_child_count(c); i++) {
            lv_obj_t *child = lv_obj_get_child(c, (int32_t)i);
            assert(box_inside(area(child), b));
            if (lv_obj_get_style_flex_flow(c, 0) == LV_FLEX_FLOW_ROW) {
                lv_area_t r = area(child);
                assert(abs(r.y1 + r.y2 - b.y1 - b.y2) <= 2);
            }
            if (lv_obj_check_type(child, &lv_label_class)) {
                const lv_font_t *cf = lv_obj_get_style_text_font(child, 0);
                /* The version value stays auxiliary-size (two-line cap);
                 * every other label keeps the big-square title lift. */
                if (cf == muse_ui_font(MUSE_UI_FONT_AUX)) {
                    assert(lv_obj_get_style_flex_grow(child, 0) == 0);
                } else {
                    assert(lv_font_get_line_height(cf) >= 28);
                }
            }
        }
    }
    assert(lv_obj_get_height(c) >= 48);
    if (test_board.height >= 400) {
        assert(lv_obj_get_height(c) >= 56);
    }
    assert(lv_obj_get_style_pad_left(c, 0) >= 12);
    for (uint32_t i = 0; i < lv_obj_get_child_count(c); i++) {
        lv_obj_t *ch = lv_obj_get_child(c, (int32_t)i);
        if (lv_obj_check_type(ch, &lv_label_class)) {
            const lv_font_t *f = lv_obj_get_style_text_font(ch, 0);
            assert(lv_font_get_line_height(f) >= 16);
            if (test_board.round) {
                assert(in_circle(area(ch)));
                /* A detail row's name (the flex-grow label) fits one line on
                 * the narrow round chord — no awkward two-line wrap. The home
                 * group names ellipsize (DOTS) and are not detail rows. */
                if (lv_obj_get_style_flex_grow(ch, 0) >= 1 && s_page != PG_HOME) {
                    assert(lv_obj_get_height(ch) <= lv_font_get_line_height(f) + 2);
                }
            }
        } else if (test_board.round && !lv_obj_check_type(ch, &lv_switch_class) &&
                   !lv_obj_check_type(ch, &lv_slider_class)) {
            assert(in_circle(area(ch)));   /* icons and chevrons */
        }
    }
}

/* Every visible child of the list, scrolled to the top and to the bottom. */
static void page_ok(void)
{
    lv_area_t win = area(s_list);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_list); i++) {
        lv_obj_t *c = lv_obj_get_child(s_list, (int32_t)i);
        lv_area_t b = area(c);
        if (b.y2 < win.y1 || b.y1 > win.y2) {
            continue;   /* scrolled out of the window */
        }
        if (b.y1 >= win.y1 && b.y2 <= win.y2) {
            row_ok(c, win);
        }
    }
    lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_list); i++) {
        lv_obj_t *c = lv_obj_get_child(s_list, (int32_t)i);
        lv_area_t b = area(c);
        if (b.y1 >= win.y1 && b.y2 <= win.y2) {
            row_ok(c, win);
        }
    }
    if (!test_board.round) {
        lv_area_t title = area(s_title);
        assert(abs(title.x1 + title.x2 + 1 - test_board.width) <= 1);
    }
    /* The last row is fully reachable: the long System/Privacy pages scroll. */
    lv_obj_t *last = lv_obj_get_child(s_list, -1);
    assert(box_inside(area(last), win));
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
}

/* A scripted pointer so the indev gestures (right-swipe back, slider drag)
 * run headless. Each play() step is one read plus a timer run. */
static lv_indev_t *s_indev;
static struct touch_pt { int x, y; bool down; } s_touch[16];
static size_t s_touch_n, s_touch_i;
static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (s_touch_i < s_touch_n) {
        data->point.x = s_touch[s_touch_i].x;
        data->point.y = s_touch[s_touch_i].y;
        data->state = s_touch[s_touch_i].down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        s_touch_i++;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
    data->continue_reading = false;
}
static void touch_play(void)
{
    s_touch_i = 0;
    for (size_t i = 0; i < s_touch_n; i++) {
        lv_indev_read(s_indev);
        /* Run the settings' gesture timer (a sample per LVGL read period). */
        lv_tick_inc(LV_DEF_REFR_PERIOD);
        lv_timer_handler();
    }
}
/* A press at (x,y), a drag by (dx,dy) in four steps, then a release. */
static void swipe(int x, int y, int dx, int dy)
{
    s_touch_n = 0;
    s_touch[s_touch_n++] = (struct touch_pt){ x, y, true };
    int steps = 4;
    for (int i = 1; i <= steps; i++) {
        s_touch[s_touch_n++] = (struct touch_pt){ x + dx * i / steps, y + dy * i / steps, true };
    }
    s_touch[s_touch_n++] = (struct touch_pt){ x + dx, y + dy, false };
    touch_play();
}
/* Show and settle the slide-in so hit-testing sees the final coordinates.
 * A full refresh lays out the display's top layer (where the settings root
 * lives), without which the indev hit-test finds no object. */
static void open_settled(void)
{
    muse_settings_product_show();
    lv_tick_inc(90);
    lv_anim_refr_now();
    lv_tick_inc(160);
    lv_anim_refr_now();
    lv_refr_now(lv_display_get_default());
    assert(lv_obj_get_x(s_root) == 0 && atomic_load(&s_open));
}

/* The first object of a class under root (the slider on a detail page). */
static lv_obj_t *find_class(lv_obj_t *root, const lv_obj_class_t *cls)
{
    if (lv_obj_check_type(root, cls)) return root;
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *o = find_class(lv_obj_get_child(root, (int32_t)i), cls);
        if (o) return o;
    }
    return NULL;
}

/* The Firmware row's value: auxiliary size on every panel, at most two
 * wrapped lines, and ".." when the build string had to be cut. */
static void version_row_ok(void)
{
    nav(PG_SYSTEM, CH_ABOUT);
    lv_obj_update_layout(s_root);
    lv_obj_t *name = find_label(s_list, "Firmware");
    assert(name);
    lv_obj_t *v = lv_obj_get_child(lv_obj_get_parent(name), 1);
    assert(lv_obj_check_type(v, &lv_label_class));
    const lv_font_t *f = lv_obj_get_style_text_font(v, 0);
    assert(f == muse_ui_font(MUSE_UI_FONT_AUX));
    int lh = lv_font_get_line_height(f);
    int ls = lv_obj_get_style_text_line_space(v, 0);
    assert(lv_obj_get_height(v) <= 2 * lh + ls + 2);
    const char *txt = lv_label_get_text(v);
    if (strcmp(txt, s_desc.version)) {   /* cut: marked with ".." */
        size_t n = strlen(txt);
        assert(n >= 2 && !strcmp(txt + n - 2, ".."));
    }
    page_ok();
    on_back(NULL);
}

/* d79a: the home Network row's group name and connection value each fit one
 * line — no mid-word "Netw ork" / "Connect ed" break on the 360 round chord
 * or the 480 square. */
static void home_network_ok(void)
{
    lv_obj_t *name = find_label(s_list, "Network");
    assert(name);
    lv_obj_t *val = lv_obj_get_child(lv_obj_get_parent(name), 2);   /* icon, name, value, chevron */
    assert(lv_obj_check_type(val, &lv_label_class));
    const lv_font_t *nf = lv_obj_get_style_text_font(name, 0);
    const lv_font_t *vf = lv_obj_get_style_text_font(val, 0);
    assert(lv_obj_get_height(name) <= lv_font_get_line_height(nf) + 2);
    assert(lv_obj_get_height(val) <= lv_font_get_line_height(vf) + 2);
    /* The value is whole or cleanly ellipsized, never broken mid-word. */
    const char *vt = lv_label_get_text(val);
    assert(!strcmp(vt, "Connected") || strstr(vt, "…") || strstr(vt, "..."));
}

/* A choice card carries the check mark when selected. */
static bool choice_selected(lv_obj_t *card)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(card); i++) {
        lv_obj_t *ch = lv_obj_get_child(card, (int32_t)i);
        if (lv_obj_check_type(ch, &lv_label_class) && !strcmp(lv_label_get_text(ch), LV_SYMBOL_OK)) {
            return true;
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    assert(argc >= 5 && argc <= 11);
    test_board.width = atoi(argv[1]);
    test_board.height = atoi(argv[2]);
    test_board.round = atoi(argv[3]) != 0;
    test_board.corner_px = (uint16_t)atoi(argv[4]);
    test_board.touch = true;
    test_board.oled = true;
    test_board.name = "Layout test panel";
    test_board.power_off = fake_power_off;
    test_board.charge_enable = fake_charge_enable;   /* 216-like; NULL below = AIDOL */
    lv_init();
    lv_display_t *display = lv_display_create(test_board.width, test_board.height);
    assert(display);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    size_t bytes = (size_t)test_board.width * 40 * 2;
    void *buffer = malloc(bytes);
    assert(buffer);
    lv_display_set_buffers(display, buffer, NULL, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    s_frame = calloc((size_t)test_board.width * test_board.height, sizeof(*s_frame));
    assert(s_frame);

    /* The pointer the settings' indev gesture handler attaches to. */
    s_indev = lv_indev_create();
    assert(s_indev);
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, touch_read);

    muse_settings_product_init();
    muse_settings_product_show();
    assert(s_built && atomic_load(&s_open));
    lv_obj_update_layout(s_root);

    assert(lv_obj_get_x(s_root) == test_board.width);
    lv_tick_inc(90);
    lv_anim_refr_now();
    lv_obj_update_layout(s_root);
    assert(lv_obj_get_x(s_root) > 0 && lv_obj_get_x(s_root) < test_board.width);
    lv_tick_inc(160);
    lv_anim_refr_now();
    lv_obj_update_layout(s_root);
    assert(lv_obj_get_x(s_root) == 0);
    /* Pure black, no root padding: the list owns the safe-area geometry. */
    assert(lv_obj_get_style_bg_color(s_root, 0).red == 0 &&
           lv_obj_get_style_bg_color(s_root, 0).green == 0 &&
           lv_obj_get_style_bg_color(s_root, 0).blue == 0);
    assert(lv_obj_get_style_pad_left(s_root, 0) == 0);
    lv_area_t win = area(s_list);
    if (test_board.round) {
        int x = 48 * test_board.width / 360;
        assert(win.x1 == x && win.x2 + 1 == test_board.width - x);
        assert(win.y1 == 102 * test_board.width / 360);
    } else {
        int side = test_board.height >= 400 ? 20 : 16;
        assert(win.x1 == side && win.x2 + 1 == test_board.width - side);
        assert(win.y1 == (test_board.height >= 400 ? 108 : 76));
    }

    /* The compact nav (d75: smaller, body-size text on every panel): a
     * >=44x44 hot zone, inside the panel (and the circle on a round one). */
    lv_area_t nb = area(s_nav);
    assert(nb.x2 - nb.x1 + 1 >= 44 && nb.y2 - nb.y1 + 1 >= 44);
    assert(nb.y2 - nb.y1 + 1 <= 56);
    assert(lv_obj_get_style_text_font(s_nav_lbl, 0) == muse_ui_font(MUSE_UI_FONT_BODY));
    assert(lv_font_get_line_height(lv_obj_get_style_text_font(s_nav_lbl, 0)) >= 20);
    assert(lv_font_get_line_height(lv_obj_get_style_text_font(s_title, 0)) >= 20);
    assert(box_inside(nb, area(s_root)));
    if (test_board.round) {
        assert(in_circle(nb) && in_circle(area(s_title)));
    }
    assert(!strcmp(lv_label_get_text(s_nav_lbl), "Close"));   /* home: close */

    /* The first-use hint no longer lives in settings; pull_hint stays as it
     * was (the idle face owns the teaching now). */
    assert(muse_settings_product_u8("pull_hint", 0) == 0);
    assert(lv_obj_get_child_count(s_list) == 5);
    page_ok();
    if (argc >= 6) {
        lv_refr_now(display);
        if (argv[5][0]) screenshot(argv[5]);
    }
    /* Optional detail-group screenshots (Network, Display) for layout review. */
    if (argc >= 7) {
        nav(PG_NETWORK, CH_NONE);
        lv_obj_update_layout(s_root);
        lv_refr_now(display);
        if (argv[6][0]) screenshot(argv[6]);
        on_back(NULL);
    }
    if (argc >= 8) {
        nav(PG_DISPLAY, CH_NONE);
        lv_obj_update_layout(s_root);
        lv_refr_now(display);
        if (argv[7][0]) screenshot(argv[7]);
        on_back(NULL);
    }
    /* Optional System screenshot: the Firmware version row (auxiliary size,
     * two-line cap) for layout review. */
    if (argc >= 9) {
        nav(PG_SYSTEM, CH_NONE);
        lv_obj_update_layout(s_root);
        lv_refr_now(display);
        if (argv[8][0]) screenshot(argv[8]);
        on_back(NULL);
    }
    /* Optional full scene set for the IA / eye-care mockups (argv[9] = dir):
     * the five-group home, each group, the About subpage, the On wake choice,
     * and the warm-tint effect over home and Display. */
    if (argc >= 10) {
        const char *dir = argv[9];
        char p[256];
        const struct { page_t pg; choice_t ch; const char *name; } scenes[] = {
            { PG_HOME, CH_NONE, "home" },
            { PG_SOUNDVOICE, CH_NONE, "sound-voice" },
            { PG_SOUNDVOICE, CH_NONE, "edge-notice" },   /* scrolled to the TTS note */
            { PG_SOUNDVOICE, CH_MODE, "voice-mode" },
            { PG_SOUNDVOICE, CH_VOICE, "voice" },   /* d80: the provider's catalog */
            { PG_DISPLAY, CH_NONE, "display" },
            { PG_NETWORK, CH_NONE, "network" },
            { PG_PRIVACY, CH_NONE, "privacy" },
            { PG_SYSTEM, CH_NONE, "system" },
            { PG_SYSTEM, CH_BATTERY, "battery" },
            { PG_SYSTEM, CH_BATTERY, "battery-note" },   /* scrolled: 100 % + note */
            { PG_SYSTEM, CH_TZ, "timezone" },
            { PG_SYSTEM, CH_ABOUT, "about" },
            { PG_DISPLAY, CH_DEPTH, "on-wake" },
        };
        muse_tts_policy_set_voice("zh-CN-YunxiNeural");   /* the Voice row's friendly name */
        for (size_t i = 0; i < sizeof(scenes) / sizeof(scenes[0]); i++) {
            nav(scenes[i].pg, scenes[i].ch);
            lv_obj_update_layout(s_root);
            if (scenes[i].ch == CH_TZ) {   /* show the long selected UTC name */
                lv_obj_t *sel = find_label(s_list, T(TZS[6].name));
                if (sel) lv_obj_scroll_to_view_recursive(sel, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            if (!strcmp(scenes[i].name, "edge-notice") || !strcmp(scenes[i].name, "battery-note")) {
                lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            if (!strcmp(scenes[i].name, "system")) {   /* frame the charge row */
                lv_obj_t *bat = find_label(s_list, T("Battery & charging"));
                if (bat) lv_obj_scroll_to_view_recursive(bat, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            if (!strcmp(scenes[i].name, "sound-voice")) {   /* frame the Voice row */
                lv_obj_t *v = find_label(s_list, T("Voice"));
                if (v) lv_obj_scroll_to_view_recursive(v, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            lv_refr_now(display);
            snprintf(p, sizeof p, "%s/%s.ppm", dir, scenes[i].name);
            screenshot(p);
        }
        muse_settings_set_product_u8("eye_care", 70);
        eye_care_apply();
        nav(PG_HOME, CH_NONE);
        lv_obj_update_layout(s_root);
        lv_refr_now(display);
        snprintf(p, sizeof p, "%s/eyecare-home.ppm", dir);
        screenshot(p);
        nav(PG_DISPLAY, CH_NONE);
        lv_obj_update_layout(s_root);
        lv_refr_now(display);
        snprintf(p, sizeof p, "%s/eyecare-display.ppm", dir);
        screenshot(p);
        muse_settings_set_product_u8("eye_care", 0);
        eye_care_apply();
        muse_tts_policy_set_voice("");
        nav(PG_HOME, CH_NONE);
    }

    /* Home: the five visible groups (the IA review; Wake hidden — this test
     * board has no wake word and no buzz; Notifications hidden until phase 2),
     * finger-sized rows with an icon, a value and a chevron. */
    assert(lv_obj_get_child_count(s_list) == 5);
    assert(find_label(s_list, "Sound & voice") && find_label(s_list, "Display") &&
           find_label(s_list, "Network") && find_label(s_list, "Privacy") &&
           find_label(s_list, "System"));
    assert(!find_label(s_list, "Wake") && !find_label(s_list, "Time") &&
           !find_label(s_list, "Voice") && !find_label(s_list, "Sound"));
    assert(!find_label(s_list, "Notifications"));
    page_ok();
    home_network_ok();

    assert(!find_label(s_list, "Language / 语言") && !find_label(s_list, "Language"));
    /* Every group's detail rows, square and round alike: on round, page_ok
     * holds each name to one line inside the narrow chord (row_ok no-wrap). */
    for (size_t j = 0; j < sizeof(GROUPS) / sizeof(GROUPS[0]); j++) {
        nav(GROUPS[j].page, CH_NONE);
        page_ok();
        on_back(NULL);
    }
    /* Voice mode (d75): the top row shows only the short current value; the
     * account resolution lives in the subpage note. The notice card acks. */
    nav(PG_SOUNDVOICE, CH_NONE);
    assert(find_label(s_list, "Voice mode") && find_label(s_list, "Auto"));
    assert(!find_label(s_list, "Auto (now Realtime call, account enabled)"));
    /* d82: the first-use notice names the active provider, not a hardcoded
     * Edge — it still says reply text goes to a third party for synthesis. */
    char nbuf[160];
    snprintf(nbuf, sizeof nbuf,
             T("Voice replies send text to %s (third-party TTS). Allow it to enable voice."), "Edge TTS");
    assert(find_label(s_list, nbuf));
    lv_obj_t *allow = find_label(s_list, "Third-party TTS");
    assert(allow);
    lv_obj_send_event(lv_obj_get_parent(allow), LV_EVENT_CLICKED, NULL);
    assert(!muse_tts_policy_notice_pending());
    assert(find_label(s_list, "Third-party TTS: allowed."));
    nav(PG_SOUNDVOICE, CH_MODE);
    assert(find_label(s_list, "Auto (by account)"));
    assert(find_label(s_list, "Auto (now Realtime call, account enabled)"));   /* the note */
    page_ok();
    /* A selected Standard voice row stays one line too: the checkmark must
     * not push the name into a wrap on the round chord. */
    lv_obj_t *std = find_label(s_list, "Standard voice");
    assert(std);
    lv_obj_send_event(lv_obj_get_parent(std), LV_EVENT_CLICKED, NULL);
    assert(s_tts_mode == MUSE_TTS_MODE_B);
    nav(PG_SOUNDVOICE, CH_MODE);
    page_ok();
    lv_obj_t *aut = find_label(s_list, "Auto (by account)");
    assert(aut);
    lv_obj_send_event(lv_obj_get_parent(aut), LV_EVENT_CLICKED, NULL);
    assert(s_tts_mode == MUSE_TTS_MODE_AUTO);
    nav(PG_SOUNDVOICE, CH_MODE);
    page_ok();
    /* The disabled realtime gate rows ("Realtime call - account not enabled /
     * unchecked") are long: on the round chord they ellipsize to one line at
     * the auxiliary size, not a mid-word wrap (page_ok's row_ok no-wrap). */
    s_tts_cap = MUSE_TTS_CAP_REJECTED;
    nav(PG_SOUNDVOICE, CH_MODE);
    assert(find_label_prefix(s_list, "Realtime call - account"));
    page_ok();
    /* Even selected (a forced Mode A the account can't use), the checkmark
     * must not push the disabled name into a wrap. */
    muse_tts_policy_set_mode(MUSE_TTS_MODE_A);
    nav(PG_SOUNDVOICE, CH_MODE);
    page_ok();
    muse_tts_policy_set_mode(MUSE_TTS_MODE_AUTO);
    s_tts_cap = MUSE_TTS_CAP_UNKNOWN;
    nav(PG_SOUNDVOICE, CH_MODE);
    assert(find_label_prefix(s_list, "Realtime call - account"));
    page_ok();
    s_tts_cap = MUSE_TTS_CAP_ALLOWED;
    nav(PG_SOUNDVOICE, CH_MODE);
    page_ok();
    on_back(NULL);
    on_back(NULL);
    /* Voice catalog (d80): the subpage lists the active provider's voices
     * (Default first), the Voice row shows the friendly name — never the raw
     * id — and a provider switch resets a voice the new catalog lacks. */
    nav(PG_SOUNDVOICE, CH_NONE);
    assert(find_label(s_list, "TTS provider") && find_label(s_list, "edge"));
    lv_obj_t *voice_row = find_label(s_list, "Voice");
    assert(voice_row);
    lv_obj_t *voice_val = lv_obj_get_child(lv_obj_get_parent(voice_row), 1);
    assert(!strcmp(lv_label_get_text(voice_val), "Default"));
    nav(PG_SOUNDVOICE, CH_VOICE);
    assert(find_label(s_list, "Default") && find_label(s_list, "Yunxi (zh-CN)") &&
           find_label(s_list, "Xiaoshuang (zh-CN)") && find_label(s_list, "Michelle (en-US)"));
    assert(!find_label(s_list, "Alpha (en-US)"));   /* the other provider's voice */
    page_ok();   /* every catalog row fits one line on the round chord */
    lv_obj_t *yunxi = find_label(s_list, "Yunxi (zh-CN)");
    assert(yunxi);
    lv_obj_send_event(lv_obj_get_parent(yunxi), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(s_tts_voice, "zh-CN-YunxiNeural") && s_choice == CH_NONE);
    voice_row = find_label(s_list, "Voice");
    voice_val = lv_obj_get_child(lv_obj_get_parent(voice_row), 1);
    assert(!strcmp(lv_label_get_text(voice_val), "Yunxi"));   /* friendly, not the raw id */
    assert(!find_label(s_list, "zh-CN-YunxiNeural"));
    page_ok();
    /* The provider subpage lists both; switching to test2 resets the Edge
     * voice, re-arms the notice, and the catalog follows the provider. */
    nav(PG_SOUNDVOICE, CH_PROVIDER);
    assert(find_label(s_list, "Edge TTS") && find_label(s_list, "Test Two (no key)"));
    page_ok();
    lv_obj_t *t2 = find_label(s_list, "Test Two (no key)");
    lv_obj_send_event(lv_obj_get_parent(t2), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(muse_tts_policy_provider(), "test2") && !s_tts_voice[0]);
    assert(muse_tts_policy_notice_pending());
    /* The re-armed notice follows the new provider's label. */
    snprintf(nbuf, sizeof nbuf,
             T("Voice replies send text to %s (third-party TTS). Allow it to enable voice."), "Test Two");
    assert(find_label(s_list, nbuf));
    voice_row = find_label(s_list, "Voice");
    voice_val = lv_obj_get_child(lv_obj_get_parent(voice_row), 1);
    assert(!strcmp(lv_label_get_text(voice_val), "Default"));
    nav(PG_SOUNDVOICE, CH_VOICE);
    assert(find_label(s_list, "Alpha (en-US)") && find_label(s_list, "Beta (zh-CN)"));
    assert(!find_label(s_list, "Yunxi (zh-CN)"));
    page_ok();
    lv_obj_t *alpha = find_label(s_list, "Alpha (en-US)");
    lv_obj_send_event(lv_obj_get_parent(alpha), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(s_tts_voice, "t2-alpha"));
    voice_row = find_label(s_list, "Voice");
    voice_val = lv_obj_get_child(lv_obj_get_parent(voice_row), 1);
    assert(!strcmp(lv_label_get_text(voice_val), "Alpha"));
    /* Back to edge: the test2 voice resets; restore the acknowledged state. */
    nav(PG_SOUNDVOICE, CH_PROVIDER);
    lv_obj_t *edge_row = find_label(s_list, "Edge TTS");
    lv_obj_send_event(lv_obj_get_parent(edge_row), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(muse_tts_policy_provider(), "edge") && !s_tts_voice[0]);
    muse_tts_policy_ack_notice();
    nav(PG_SOUNDVOICE, CH_NONE);
    page_ok();
    /* d83: the keyed provider's key state shows on its row; the backup
     * provider subpage picks None or a registered provider. */
    s_tts_key_set = true;
    nav(PG_SOUNDVOICE, CH_PROVIDER);
    assert(find_label(s_list, "Test Two (key set)"));
    page_ok();
    s_tts_key_set = false;
    nav(PG_SOUNDVOICE, CH_NONE);
    assert(find_label(s_list, "Backup provider") && find_label(s_list, "None"));
    nav(PG_SOUNDVOICE, CH_FALLBACK);
    assert(find_label(s_list, "None") && find_label(s_list, "Edge TTS") && find_label(s_list, "Test Two"));
    page_ok();
    lv_obj_t *fb_t2 = find_label(s_list, "Test Two");
    lv_obj_send_event(lv_obj_get_parent(fb_t2), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(s_tts_fb, "test2") && s_choice == CH_NONE);
    lv_obj_t *fb_row = find_label(s_list, "Backup provider");
    lv_obj_t *fb_val = lv_obj_get_child(lv_obj_get_parent(fb_row), 1);
    assert(!strcmp(lv_label_get_text(fb_val), "test2"));
    nav(PG_SOUNDVOICE, CH_FALLBACK);
    lv_obj_t *fb_none = find_label(s_list, "None");
    lv_obj_send_event(lv_obj_get_parent(fb_none), LV_EVENT_CLICKED, NULL);
    assert(!s_tts_fb[0]);
    page_ok();
    on_back(NULL);
    muse_settings_set_product_u8("default_depth", 1);
    assert(muse_settings_product_default_depth() == 0);
    nav(PG_DISPLAY, CH_DEPTH);
    assert(find_label(s_list, "Full") && find_label(s_list, "Display off"));
    assert(!find_label(s_list, "Avatar"));
    /* Account avatar opt-in (Display): default off; a toggle selects the
     * source and persists. The Show avatar master gate stays separate. */
    nav(PG_DISPLAY, CH_NONE);
    lv_obj_t *show = find_label(s_list, "Show avatar");
    lv_obj_t *acct = find_label(s_list, "Account avatar");
    assert(show && acct);
    lv_obj_t *acct_card = lv_obj_get_parent(acct);
    lv_obj_t *acct_sw = lv_obj_get_child(acct_card, 1);
    assert(lv_obj_check_type(acct_sw, &lv_switch_class));
    assert(!lv_obj_has_state(acct_sw, LV_STATE_CHECKED));   /* default off */
    assert(muse_settings_product_u8("acct_avatar", 0) == 0);
    assert(!muse_settings_product_account_avatar());
    lv_obj_send_event(acct_card, LV_EVENT_CLICKED, NULL);
    assert(lv_obj_has_state(acct_sw, LV_STATE_CHECKED));
    assert(muse_settings_product_u8("acct_avatar", 0) == 1);
    assert(muse_settings_product_account_avatar());
    assert(s_avatar_selected == MUSE_AVATAR_PERSONAL);
    lv_obj_send_event(acct_card, LV_EVENT_CLICKED, NULL);
    assert(!lv_obj_has_state(acct_sw, LV_STATE_CHECKED));
    assert(muse_settings_product_u8("acct_avatar", 0) == 0);
    assert(s_avatar_selected == MUSE_AVATAR_BUILTIN);
    page_ok();
    /* Eye comfort (Display): a 0-100 warm-tint slider, default 0 (off). The
     * tint follows the drag live; NVS commits on release; 0 hides the layer. */
    nav(PG_DISPLAY, CH_NONE);
    lv_obj_t *ec_lbl = find_label(s_list, "Eye comfort");
    assert(ec_lbl);
    lv_obj_t *ec_card = lv_obj_get_parent(lv_obj_get_parent(ec_lbl));   /* label -> top row -> card */
    lv_obj_t *ec_sl = find_class(ec_card, &lv_slider_class);
    assert(ec_sl);
    assert(lv_slider_get_value(ec_sl) == 0 && muse_settings_product_eye_care() == 0);
    lv_slider_set_value(ec_sl, 60, LV_ANIM_OFF);
    lv_obj_send_event(ec_sl, LV_EVENT_VALUE_CHANGED, NULL);
    assert(s_eye_care && !lv_obj_has_flag(s_eye_care, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_style_bg_opa(s_eye_care, 0) == 60 * EYECARE_OPA_MAX / 100);
    assert(muse_settings_product_u8("eye_care", 0) == 0);   /* live, not persisted yet */
    lv_obj_send_event(ec_sl, LV_EVENT_RELEASED, NULL);
    assert(muse_settings_product_u8("eye_care", 0) == 60 && muse_settings_product_eye_care() == 60);
    lv_slider_set_value(ec_sl, 0, LV_ANIM_OFF);
    lv_obj_send_event(ec_sl, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_send_event(ec_sl, LV_EVENT_RELEASED, NULL);
    assert(lv_obj_has_flag(s_eye_care, LV_OBJ_FLAG_HIDDEN) && muse_settings_product_eye_care() == 0);
    page_ok();
    /* Time rows live in System now (the Time group folded in): a fresh
     * (unsynced) device shows 24-hour ON and UTC+8; both change before a sync. */
    nav(PG_SYSTEM, CH_NONE);
    lv_obj_t *h24 = find_label(s_list, "24-hour clock");
    assert(h24);
    lv_obj_t *h24_card = lv_obj_get_parent(h24);
    lv_obj_t *h24_sw = lv_obj_get_child(h24_card, 1);
    assert(lv_obj_check_type(h24_sw, &lv_switch_class));
    assert(lv_obj_has_state(h24_sw, LV_STATE_CHECKED));   /* 24h default ON */
    lv_obj_t *tzv = find_label(s_list, "UTC+8:00");
    assert(tzv);   /* default offset shown unsynced */
    /* The UTC value draws at auxiliary size (the version-row treatment). */
    assert(lv_obj_get_style_text_font(tzv, 0) == muse_ui_font(MUSE_UI_FONT_AUX));
    int sets_before = clock_sets;
    lv_obj_send_event(h24_card, LV_EVENT_CLICKED, NULL);
    assert(!lv_obj_has_state(h24_sw, LV_STATE_CHECKED));
    assert(clock_sets == sets_before + 1 && !(s_clk.flags & 1));
    assert(s_clk.ms == INT64_MIN);   /* prefs-only: the clock stays unsynced */
    lv_obj_send_event(h24_card, LV_EVENT_CLICKED, NULL);   /* back ON */
    assert(s_clk.flags & 1);
    nav(PG_SYSTEM, CH_TZ);
    lv_obj_t *tz8 = find_label(s_list, "UTC+8 (Beijing/HK)");
    assert(tz8);
    /* The UTC choice names draw at auxiliary size on every panel (d75). */
    assert(lv_obj_get_style_text_font(tz8, 0) == muse_ui_font(MUSE_UI_FONT_AUX));
    lv_obj_t *tz8_card = lv_obj_get_parent(tz8);
    bool tz8_sel = false;
    for (uint32_t i = 0; i < lv_obj_get_child_count(tz8_card); i++) {
        lv_obj_t *ch = lv_obj_get_child(tz8_card, (int32_t)i);
        if (lv_obj_check_type(ch, &lv_label_class) && !strcmp(lv_label_get_text(ch), LV_SYMBOL_OK)) tz8_sel = true;
    }
    assert(tz8_sel);   /* UTC+8 selected by default */
    lv_obj_t *tz9 = find_label(s_list, "UTC+9");
    assert(tz9);
    lv_obj_send_event(lv_obj_get_parent(tz9), LV_EVENT_CLICKED, NULL);
    assert(s_clk.off == 540 && s_clk.ms == INT64_MIN);
    assert(s_page == PG_SYSTEM && s_choice == CH_NONE);
    s_clk.off = 480; s_clk.flags = 1;   /* restore the defaults for the pages below */
    page_ok();
    /* About subpage (System > About): the read-only device info moved here. */
    nav(PG_SYSTEM, CH_ABOUT);
    assert(find_label(s_list, "Model") && find_label(s_list, "Firmware") &&
           find_label(s_list, "ESP-IDF"));
    assert(!strcmp(lv_label_get_text(s_title), "About"));
    page_ok();
    on_back(NULL);
    assert(s_page == PG_SYSTEM && s_choice == CH_NONE);
    /* Battery & charging (d77 T5): default ON / 90 %; the switch and the
     * limit radio persist through the product-u8 seam and notify the input
     * task on every write; off or 100 % both read as Off; a board without a
     * charger enable (AIDOL) hides the row whole. */
    lv_obj_t *bat = find_label(s_list, "Battery & charging");
    assert(bat && find_label(s_list, "90%"));   /* summary: the active limit */
    lv_obj_send_event(lv_obj_get_parent(bat), LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_SYSTEM && s_choice == CH_BATTERY);
    assert(!strcmp(lv_label_get_text(s_title), "Battery & charging"));
    lv_obj_t *prot = find_label(s_list, "Charge protection");
    assert(prot);
    lv_obj_t *prot_card = lv_obj_get_parent(prot);
    lv_obj_t *prot_sw = lv_obj_get_child(prot_card, 1);
    assert(lv_obj_check_type(prot_sw, &lv_switch_class));
    assert(lv_obj_has_state(prot_sw, LV_STATE_CHECKED));   /* default ON */
    assert(find_label(s_list, "80%") && find_label(s_list, "85%") &&
           find_label(s_list, "90%") && find_label(s_list, "100% (full)"));
    assert(choice_selected(lv_obj_get_parent(find_label(s_list, "90%"))));   /* default 90 */
    assert(!choice_selected(lv_obj_get_parent(find_label(s_list, "80%"))));
    assert(!find_label(s_list, "Charged to limit, paused"));   /* not holding */
    page_ok();
    int notifies = charge_notifies;
    lv_obj_send_event(prot_card, LV_EVENT_CLICKED, NULL);   /* protection off */
    assert(!lv_obj_has_state(prot_sw, LV_STATE_CHECKED));
    assert(muse_settings_product_u8("chg_prot", 1) == 0);
    assert(charge_notifies == notifies + 1);   /* immediate re-eval request */
    on_back(NULL);
    assert(find_label(s_list, "Off"));   /* the System summary reads Off */
    bat = find_label(s_list, "Battery & charging");
    lv_obj_send_event(lv_obj_get_parent(bat), LV_EVENT_CLICKED, NULL);
    prot_card = lv_obj_get_parent(find_label(s_list, "Charge protection"));
    lv_obj_send_event(prot_card, LV_EVENT_CLICKED, NULL);   /* back on */
    assert(muse_settings_product_u8("chg_prot", 1) == 1);
    notifies = charge_notifies;
    lv_obj_send_event(lv_obj_get_parent(find_label(s_list, "80%")), LV_EVENT_CLICKED, NULL);
    assert(muse_settings_product_u8("chg_limit", 90) == 80);
    assert(charge_notifies == notifies + 1);
    assert(s_page == PG_SYSTEM && s_choice == CH_BATTERY);   /* stays on the page */
    assert(choice_selected(lv_obj_get_parent(find_label(s_list, "80%"))));
    page_ok();
    /* 100 % = full charge: the summary reads Off even with the switch on. */
    lv_obj_send_event(lv_obj_get_parent(find_label(s_list, "100% (full)")), LV_EVENT_CLICKED, NULL);
    assert(muse_settings_product_u8("chg_limit", 90) == 100);
    on_back(NULL);
    assert(find_label(s_list, "Off"));
    /* Illegal stored values read as the defaults (on / 90). */
    muse_settings_set_product_u8("chg_limit", 77);
    muse_settings_set_product_u8("chg_prot", 5);
    nav(PG_SYSTEM, CH_NONE);
    assert(find_label(s_list, "90%"));   /* illegal values read as the defaults */
    /* The holding note appears only while the controller holds at the limit. */
    s_charge_holding = true;
    nav(PG_SYSTEM, CH_BATTERY);
    assert(find_label(s_list, "Charged to limit, paused"));
    page_ok();
    s_charge_holding = false;
    muse_settings_set_product_u8("chg_prot", 1);
    muse_settings_set_product_u8("chg_limit", 90);
    /* AIDOL (no charger enable): the row is not rendered at all. */
    test_board.charge_enable = NULL;
    nav(PG_SYSTEM, CH_NONE);
    assert(!find_label(s_list, "Battery & charging"));
    page_ok();
    test_board.charge_enable = fake_charge_enable;
    on_back(NULL);
    /* The reset dual entry is gone: Network no longer carries "Unpair and
     * reset"; the single full-wipe entry is System > Factory reset. */
    nav(PG_NETWORK, CH_NONE);
    assert(!find_label(s_list, "Unpair and reset"));
    assert(find_label(s_list, "Forget all networks"));
    page_ok();
    on_back(NULL);
    /* Home scroll is kept across a group visit. */
    lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
    int home_scroll = lv_obj_get_scroll_y(s_list);
    assert(home_scroll > 0);

    /* home -> group -> back, and the long System page reachable by scroll. */
    lv_obj_t *sys = find_label(s_list, "System");
    assert(sys);
    lv_obj_send_event(lv_obj_get_parent(sys), LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_SYSTEM);
    assert(!strcmp(lv_label_get_text(s_nav_lbl), "Back"));
    assert(find_label(s_list, "Factory reset"));
    page_ok();

    /* The armed danger row still takes two taps (Power off runs on the second). */
    lv_obj_t *po = find_label(s_list, "Power off");
    assert(po);
    lv_obj_send_event(lv_obj_get_parent(po), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(lv_label_get_text(po), "Tap again to power off") && !power_offs);
    lv_obj_send_event(lv_obj_get_parent(po), LV_EVENT_CLICKED, NULL);
    assert(power_offs == 1);

    /* An armed danger row disarms when its window expires (tick). */
    lv_obj_t *rs = find_label(s_list, "Restart");
    assert(rs);
    lv_obj_send_event(lv_obj_get_parent(rs), LV_EVENT_CLICKED, NULL);
    assert(!strcmp(lv_label_get_text(rs), "Tap again to restart"));
    for (int i = 0; i < 5; i++) {
        tick(NULL);
    }
    assert(!strcmp(lv_label_get_text(rs), "Restart"));

    /* The Language row: System -> Language -> 中文 retranslates the page and
     * persists; English switches back. */
    lv_obj_t *lang = find_label(s_list, "Language");
    assert(lang);
    lv_obj_send_event(lv_obj_get_parent(lang), LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_SYSTEM && s_choice == CH_LANG);
    assert(find_label(s_list, "Auto") && find_label(s_list, "English") && find_label(s_list, "中文"));
    lv_obj_t *zh = find_label(s_list, "中文");
    lv_obj_send_event(lv_obj_get_parent(zh), LV_EVENT_CLICKED, NULL);
    assert(muse_settings_product_u8("ui_lang", 0) == MUSE_LANG_ZH);
    assert(muse_lang_is_zh());
    assert(s_page == PG_SYSTEM && s_choice == CH_NONE);
    assert(find_label(s_list, "语言") && find_label(s_list, "恢复出厂设置") &&
           find_label(s_list, "电池与充电"));
    assert(!strcmp(lv_label_get_text(s_title), "系统"));
    assert(!strcmp(lv_label_get_text(s_nav_lbl), "返回"));
    page_ok();
    lv_obj_send_event(s_nav, LV_EVENT_CLICKED, NULL);   /* back to home, in Chinese */
    assert(s_page == PG_HOME);
    assert(find_label(s_list, "系统") && find_label(s_list, "隐私"));
    assert(!find_label(s_list, "语言") && !find_label(s_list, "Language / 语言"));
    if (!test_board.round) {
        for (size_t j = 0; j < sizeof(GROUPS) / sizeof(GROUPS[0]); j++) {
            nav(GROUPS[j].page, CH_NONE);
            page_ok();
            on_back(NULL);
        }
    }
    assert(!strcmp(lv_label_get_text(s_title), "设置"));
    page_ok();
    sys = find_label(s_list, "系统");
    lv_obj_send_event(lv_obj_get_parent(sys), LV_EVENT_CLICKED, NULL);
    lang = find_label(s_list, "语言");
    lv_obj_send_event(lv_obj_get_parent(lang), LV_EVENT_CLICKED, NULL);
    lv_obj_t *en = find_label(s_list, "English");
    lv_obj_send_event(lv_obj_get_parent(en), LV_EVENT_CLICKED, NULL);
    assert(muse_settings_product_u8("ui_lang", 0) == MUSE_LANG_EN);
    assert(!muse_lang_is_zh());
    assert(find_label(s_list, "Language"));

    /* A switch row: a tap on the card toggles the switch (whole-row target). */
    lv_obj_send_event(s_nav, LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_HOME);
    /* The home scroll survives a group visit (page_ok above left it at top,
     * so scroll down again first: nav keeps where the user actually was). */
    lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
    home_scroll = lv_obj_get_scroll_y(s_list);
    assert(home_scroll > 0);
    lv_obj_t *priv = find_label(s_list, "Privacy");
    lv_obj_send_event(lv_obj_get_parent(priv), LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_PRIVACY);
    assert(!find_label(s_list, "Keep local records"));
    page_ok();
    lv_obj_t *mic = find_label(s_list, "Microphone off");
    assert(mic);
    lv_obj_t *card = lv_obj_get_parent(mic);
    lv_obj_t *sw = lv_obj_get_child(card, 1);
    assert(lv_obj_check_type(sw, &lv_switch_class));
    assert(!lv_obj_has_state(sw, LV_STATE_CHECKED));
    lv_obj_send_event(card, LV_EVENT_CLICKED, NULL);
    assert(lv_obj_has_state(sw, LV_STATE_CHECKED));
    assert(muse_settings_product_u8("mic_off", 0) == 1);
    lv_obj_send_event(card, LV_EVENT_CLICKED, NULL);
    assert(!lv_obj_has_state(sw, LV_STATE_CHECKED));

    /* Back home: the scroll position the home was left at comes back. */
    lv_obj_send_event(s_nav, LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_HOME);
    lv_obj_update_layout(s_root);
    assert(lv_obj_get_scroll_y(s_list) == home_scroll);

    /* Back to home, then close (the home nav control is Close). */
    lv_obj_send_event(s_nav, LV_EVENT_CLICKED, NULL);
    assert(s_page == PG_HOME && !strcmp(lv_label_get_text(s_nav_lbl), "Close"));
    lv_obj_send_event(s_nav, LV_EVENT_CLICKED, NULL);
    assert(!atomic_load(&s_open));
    assert(!resets && !gotos);

    /* The build version's value: auxiliary size, two-line cap. The realistic
     * build string, then the 31-char field maximum of wide glyphs to force
     * the ".." cut on every panel. */
    version_row_ok();
    strlcpy(s_desc.version, "@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@", sizeof s_desc.version);
    version_row_ok();
    strlcpy(s_desc.version, "1.0.0+g6dd35c3b.dirty", sizeof s_desc.version);

    /* Right-swipe back: home closes to what opened it (the setup face during
     * provisioning); a subpage goes up one level; a choice page to its group.
     * A vertical stroke scrolls instead; a slider drag adjusts the value. */
    open_settled();
    assert(s_page == PG_HOME);
    swipe(test_board.width / 2, test_board.height / 2, 60, 0);
    assert(!atomic_load(&s_open));

    open_settled();
    nav(PG_SYSTEM, CH_NONE);
    swipe(test_board.width / 2, test_board.height / 2, 60, 0);
    assert(atomic_load(&s_open) && s_page == PG_HOME && s_choice == CH_NONE);

    nav(PG_SYSTEM, CH_LANG);
    swipe(test_board.width / 2, test_board.height / 2, 60, 0);
    assert(s_page == PG_SYSTEM && s_choice == CH_NONE);

    /* A vertical stroke on the home (at its top) scrolls, not dismisses. */
    nav(PG_HOME, CH_NONE);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
    swipe(test_board.width / 2, test_board.height / 2, 0, -60);
    assert(atomic_load(&s_open) && s_page == PG_HOME);

    /* Swipe-up is gone (d75): even at the list's bottom a fast upward
     * stroke scrolls, never dismisses. */
    lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(s_root);
    swipe(test_board.width / 2, test_board.height / 2, 0, -60);
    assert(atomic_load(&s_open) && s_page == PG_HOME);

    /* A horizontal drag on a slider adjusts it; it is not a back gesture. */
    nav(PG_DISPLAY, CH_NONE);
    lv_obj_t *sl = find_class(s_list, &lv_slider_class);
    assert(sl);
    lv_area_t sb = area(sl);
    swipe((sb.x1 + sb.x2) / 2, (sb.y1 + sb.y2) / 2, 60, 0);
    assert(atomic_load(&s_open) && s_page == PG_DISPLAY);

    /* The Close button still works after the gesture path. */
    nav(PG_HOME, CH_NONE);
    lv_obj_send_event(s_nav, LV_EVENT_CLICKED, NULL);
    assert(!atomic_load(&s_open));

    /* Optional Chinese scene set (argv[10] = dir): verifies the new zh glyphs
     * (声音与语音 / 护眼色温 / 关于 / 熄屏 / 同步账号头像) draw, not boxes. */
    if (argc >= 11) {
        const char *dir = argv[10];
        char p[256];
        open_settled();
        muse_lang_set(MUSE_LANG_ZH);
        muse_tts_policy_set_provider("edge");   /* re-arm: the zh notice card renders pending */
        s_scroll[PG_HOME] = 0;   /* home top: the five groups */
        const struct { page_t pg; choice_t ch; const char *name; } zh[] = {
            { PG_HOME, CH_NONE, "home-zh" },
            { PG_SOUNDVOICE, CH_NONE, "sound-voice-zh" },
            { PG_SOUNDVOICE, CH_NONE, "edge-notice-zh" },   /* scrolled to the TTS note */
            { PG_SOUNDVOICE, CH_MODE, "voice-mode-zh" },
            { PG_SOUNDVOICE, CH_VOICE, "voice-zh" },   /* d80: catalog names in zh */
            { PG_DISPLAY, CH_NONE, "display-zh" },
            { PG_DISPLAY, CH_DEPTH, "on-wake-zh" },
            { PG_SYSTEM, CH_NONE, "system-zh" },
            { PG_SYSTEM, CH_BATTERY, "battery-zh" },
            { PG_SYSTEM, CH_BATTERY, "battery-note-zh" },   /* scrolled: 100 % + note */
            { PG_SYSTEM, CH_TZ, "timezone-zh" },
            { PG_SYSTEM, CH_ABOUT, "about-zh" },
        };
        muse_tts_policy_set_voice("zh-CN-YunxiNeural");   /* 云希 on the Voice row */
        for (size_t i = 0; i < sizeof(zh) / sizeof(zh[0]); i++) {
            nav(zh[i].pg, zh[i].ch);
            lv_obj_update_layout(s_root);
            if (zh[i].ch == CH_TZ) {   /* show the long selected UTC name */
                lv_obj_t *sel = find_label(s_list, T(TZS[6].name));
                if (sel) lv_obj_scroll_to_view_recursive(sel, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            if (!strcmp(zh[i].name, "edge-notice-zh") || !strcmp(zh[i].name, "battery-note-zh")) {
                lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            if (!strcmp(zh[i].name, "system-zh")) {   /* frame the charge row */
                lv_obj_t *bat = find_label(s_list, T("Battery & charging"));
                if (bat) lv_obj_scroll_to_view_recursive(bat, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            if (!strcmp(zh[i].name, "sound-voice-zh")) {   /* frame the Voice row */
                lv_obj_t *v = find_label(s_list, T("Voice"));
                if (v) lv_obj_scroll_to_view_recursive(v, LV_ANIM_OFF);
                lv_obj_update_layout(s_root);
            }
            lv_refr_now(display);
            snprintf(p, sizeof p, "%s/%s.ppm", dir, zh[i].name);
            screenshot(p);
        }
        /* The zh Voice row reads the translated friendly name on one line. */
        nav(PG_SOUNDVOICE, CH_NONE);
        /* The zh notice keeps the provider's label inside the translated text. */
        snprintf(nbuf, sizeof nbuf,
                 T("Voice replies send text to %s (third-party TTS). Allow it to enable voice."), "Edge TTS");
        assert(find_label(s_list, nbuf));
        lv_obj_t *vr = find_label(s_list, T("Voice"));
        assert(vr);
        lv_obj_t *vv = lv_obj_get_child(lv_obj_get_parent(vr), 1);
        assert(!strcmp(lv_label_get_text(vv), "云希"));
        const lv_font_t *vf = lv_obj_get_style_text_font(vv, 0);
        assert(lv_obj_get_height(vv) <= lv_font_get_line_height(vf) + 2);
        muse_tts_policy_set_voice("");
        muse_lang_set(MUSE_LANG_EN);
        nav(PG_HOME, CH_NONE);
    }

    printf("%dx%d round=%d corner=%u: product settings layout ok\n",
           test_board.width, test_board.height, test_board.round, (unsigned)test_board.corner_px);
    return 0;
}