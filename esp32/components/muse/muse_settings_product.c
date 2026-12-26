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

/* Product settings, redesigned (docs/design/ui.md): pure-black screen, graphite cards, mint accent, one
 * 16/20/28 type scale (muse_ui_scale.h), a colored line icon per group,
 * whole-row targets with a trailing value and chevron, a compact Close/Back
 * nav, per-layer scroll memory and a scroll-position indicator (arc on a
 * round panel). English/Chinese at runtime through muse_lang (the Language
 * row in System). Hierarchy, armed-danger two-tap confirms, switches and
 * sliders keep their behavior. All LVGL-task (the show/close posts go
 * through muse_ui_run_in_lvgl); the two delete scopes and the getters are
 * any-task. */

#include "muse_settings_product.h"

#if CONFIG_MUSE_SETTINGS_PRODUCT

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "lvgl.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_clock.h"
#include "muse_control_ui.h"
#include "muse_display_fsm.h"
#include "muse_input.h"
#include "muse_lang.h"
#include "muse_link.h"
#include "muse_offline.h"
#include "muse_replay.h"
#include "muse_restart.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_ui_scale.h"
#include "muse_voice.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_FEEDBACK
#include "muse_feedback.h"
#endif
#if CONFIG_MUSE_KEY_ROLES
#include "muse_key_roles.h"
#endif
#if CONFIG_MUSE_TTS_POLICY
#include "muse_tts_policy.h"
#endif
#if CONFIG_MUSE_AVATAR_SYNC
#include "muse_avatar.h"   /* Account avatar opt-in: muse_avatar_select */
#endif

static const char *TAG = "muse_setp";

#define EDGE_BAND_PX    24     /* inward-back start band, SPEC §6.1 (待标定) */
#define BACK_TRAVEL_PX  32     /* inward travel that goes back (待标定) */
#define CONFIRM_MS      3000   /* second tap window for a destructive action (待标定) */
#define TICK_MS         200    /* auto-close poll (待标定) */

/* Every settings string goes through the runtime English/Chinese lookup. */
#define T(en) muse_lang_menu(en)

static atomic_bool s_open;
static bool s_built;
static lv_obj_t *s_root, *s_title, *s_list, *s_nav, *s_nav_lbl, *s_nav_icon, *s_clock;
static lv_obj_t *s_ind_track, *s_ind_thumb, *s_ind_arc;   /* scroll position */
static int s_w, s_h;
static bool s_round, s_big;         /* round panel; >=400 px short side */
static int s_home_h, s_row_h, s_gap, s_home_r;
static int s_list_x, s_list_y, s_list_w, s_list_h;
static int s_title_x, s_title_y, s_title_w;
static const lv_font_t *s_font_home;   /* group names: 28 square, 20 round */
static bool s_updating;             /* widget sync: no event echo */

/* RAM mirrors of the stored prefs the voice/UI hot paths read every chunk or
 * frame (the gates below): NVS is read once at init and on each toggle, never
 * per read. The settings rows still read NVS through the getters.
 * Single source of truth per concept: the NVS key ("mic_off") is the store,
 * s_mic_off its RAM mirror; only on_mic_off_sw and init write either, and the
 * desktop status row reads the mirror (muse_settings_product_mic_off_live).
 * Speaker mute lives in muse_settings (speaker_on + volume, muse_vol_muted). */
static atomic_bool s_mic_off;
static atomic_bool s_avatar_en;

/* The voice loop's capture gate (SPEC §6.3): mic off stops all capture. */
static bool mic_capture_blocked(void)
{
    return atomic_load(&s_mic_off);
}

/* The UI's avatar gate (FR-13 "Show avatar"): off hides the face's avatar. */
static bool avatar_gate_enabled(void)
{
    return atomic_load(&s_avatar_en);
}

typedef enum {
    /* Home groups (the 2026-12-22 IA review: 8 -> 5). Sound & voice merges
     * the old Voice + Sound groups; Time folds into System; Wake is hidden
     * unless the board has the hardware (capability-gated, code kept). */
    PG_HOME, PG_SOUNDVOICE, PG_DISPLAY, PG_NETWORK, PG_PRIVACY, PG_SYSTEM,
    PG_WAKE, PG_NOTIFY,   /* hidden from home: Wake gated, Notifications phase 2 */
} page_t;
typedef enum {
    CH_NONE, CH_MODE, CH_VOICE, CH_PROVIDER, CH_FALLBACK, CH_TZ, CH_DEPTH, CH_SLEEP,
    CH_RETENTION, CH_PENDING, CH_LANG, CH_ABOUT, CH_BATTERY,
} choice_t;
static page_t s_page;
static choice_t s_choice;
static int s_scroll[PG_NOTIFY + 1];   /* each layer's scroll, kept across nav */

/* ---- line icons (draw events, no canvas): one per group, plus nav ---- */

typedef enum {
    IC_VOICE, IC_SOUND, IC_DISPLAY, IC_WAKE, IC_NETWORK, IC_TIME,
    IC_SYSTEM, IC_PRIVACY, IC_CHEVRON, IC_CLOSE, IC_BACK,
} icon_t;

/* The spec's low-saturation group colors: line / the circle behind it. */
static const struct { uint32_t line, bg; } ICON_COL[] = {
    [IC_VOICE]   = { 0x78E8CE, 0x123F39 },
    [IC_SOUND]   = { 0xC1AEFF, 0x362E50 },
    [IC_DISPLAY] = { 0xFFCC72, 0x46371F },
    [IC_WAKE]    = { 0xFF998C, 0x492C31 },
    [IC_NETWORK] = { 0x78E8CE, 0x123F39 },
    [IC_TIME]    = { 0xFFCC72, 0x46371F },
    [IC_SYSTEM]  = { 0xC1AEFF, 0x362E50 },
    [IC_PRIVACY] = { 0x78E8CE, 0x123F39 },
};

/* A line in the icon's own design space (52 units for a group icon, 16 for
 * a nav glyph), mapped onto the object's box. */
static void icon_line(lv_layer_t *layer, const lv_area_t *c, int space,
                      int x1, int y1, int x2, int y2, uint32_t color, int width)
{
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    int w = lv_area_get_width(c), h = lv_area_get_height(c);
    dsc.p1.x = c->x1 + (x1 * w) / space;
    dsc.p1.y = c->y1 + (y1 * h) / space;
    dsc.p2.x = c->x1 + (x2 * w) / space;
    dsc.p2.y = c->y1 + (y2 * h) / space;
    dsc.color = lv_color_hex(color);
    dsc.width = width;
    dsc.opa = LV_OPA_COVER;
    dsc.round_start = 1;
    dsc.round_end = 1;
    lv_draw_line(layer, &dsc);
}

static void icon_arc(lv_layer_t *layer, const lv_area_t *c, int space,
                     int cx, int cy, int r, int a1, int a2, uint32_t color, int width)
{
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    int w = lv_area_get_width(c), h = lv_area_get_height(c);
    dsc.center.x = c->x1 + (cx * w) / space;
    dsc.center.y = c->y1 + (cy * h) / space;
    dsc.radius = (r * w) / space;
    dsc.start_angle = a1;
    dsc.end_angle = a2;
    dsc.color = lv_color_hex(color);
    dsc.width = width;
    dsc.opa = LV_OPA_COVER;
    dsc.rounded = 1;
    lv_draw_arc(layer, &dsc);
}

static void icon_dot(lv_layer_t *layer, const lv_area_t *c, int space,
                     int cx, int cy, int r, uint32_t color)
{
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    int w = lv_area_get_width(c), h = lv_area_get_height(c);
    int x = c->x1 + (cx * w) / space, y = c->y1 + (cy * h) / space;
    int rw = (r * w) / space, rh = (r * h) / space;
    lv_area_t a = { x - rw, y - rh, x + rw, y + rh };
    dsc.bg_color = lv_color_hex(color);
    dsc.bg_opa = LV_OPA_COVER;
    dsc.radius = LV_RADIUS_CIRCLE;
    lv_draw_rect(layer, &dsc, &a);
}

/* cos/sin * 1000 at 45° steps, for the sun's rays and the gear's teeth. */
static const int DIR8[8][2] = {
    { 1000, 0 }, { 707, 707 }, { 0, 1000 }, { -707, 707 },
    { -1000, 0 }, { -707, -707 }, { 0, -1000 }, { 707, -707 },
};

static void on_icon_draw(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    icon_t ic = (icon_t)(intptr_t)lv_obj_get_user_data(obj);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    int stroke = s_big ? 3 : 2;
    uint32_t col = ic < IC_CHEVRON ? ICON_COL[ic].line :
                   ic == IC_CHEVRON ? MUSE_UI_COL_DIM : MUSE_UI_COL_ACCENT;
    int sp = ic < IC_CHEVRON ? 52 : 16;
    switch (ic) {
    case IC_VOICE: {   /* five unequal waveform bars */
        static const int H[5] = { 10, 18, 26, 16, 8 };
        for (int i = 0; i < 5; i++) {
            int x = 14 + 6 * i;
            icon_line(layer, &c, sp, x, 26 - H[i] / 2, x, 26 + H[i] / 2, col, stroke);
        }
        break;
    }
    case IC_SOUND:   /* speaker and two arcs */
        icon_dot(layer, &c, sp, 17, 26, 4, col);
        icon_line(layer, &c, sp, 17, 22, 26, 15, col, stroke);
        icon_line(layer, &c, sp, 26, 15, 26, 37, col, stroke);
        icon_line(layer, &c, sp, 26, 37, 17, 30, col, stroke);
        icon_line(layer, &c, sp, 17, 30, 17, 22, col, stroke);
        icon_arc(layer, &c, sp, 27, 26, 7, 315, 45, col, stroke);
        icon_arc(layer, &c, sp, 27, 26, 12, 315, 45, col, stroke);
        break;
    case IC_DISPLAY:   /* eight-ray sun */
        icon_arc(layer, &c, sp, 26, 26, 6, 0, 360, col, stroke);
        for (int i = 0; i < 8; i++) {
            icon_line(layer, &c, sp,
                      26 + DIR8[i][0] * 10 / 1000, 26 + DIR8[i][1] * 10 / 1000,
                      26 + DIR8[i][0] * 15 / 1000, 26 + DIR8[i][1] * 15 / 1000,
                      col, stroke);
        }
        break;
    case IC_WAKE:   /* bell */
        icon_arc(layer, &c, sp, 26, 25, 9, 180, 360, col, stroke);
        icon_line(layer, &c, sp, 17, 25, 17, 32, col, stroke);
        icon_line(layer, &c, sp, 35, 25, 35, 32, col, stroke);
        icon_line(layer, &c, sp, 14, 32, 38, 32, col, stroke);
        icon_line(layer, &c, sp, 23, 37, 29, 37, col, stroke);
        break;
    case IC_NETWORK:   /* Wi-Fi */
        icon_arc(layer, &c, sp, 26, 36, 7, 225, 315, col, stroke);
        icon_arc(layer, &c, sp, 26, 36, 12, 225, 315, col, stroke);
        icon_arc(layer, &c, sp, 26, 36, 17, 225, 315, col, stroke);
        icon_dot(layer, &c, sp, 26, 34, 2, col);
        break;
    case IC_TIME:   /* clock face */
        icon_arc(layer, &c, sp, 26, 26, 12, 0, 360, col, stroke);
        icon_line(layer, &c, sp, 26, 26, 26, 18, col, stroke);
        icon_line(layer, &c, sp, 26, 26, 32, 29, col, stroke);
        break;
    case IC_SYSTEM:   /* gear */
        icon_arc(layer, &c, sp, 26, 26, 7, 0, 360, col, stroke);
        for (int i = 0; i < 8; i++) {
            icon_line(layer, &c, sp,
                      26 + DIR8[i][0] * 10 / 1000, 26 + DIR8[i][1] * 10 / 1000,
                      26 + DIR8[i][0] * 14 / 1000, 26 + DIR8[i][1] * 14 / 1000,
                      col, stroke);
        }
        break;
    case IC_PRIVACY:   /* shield */
        icon_line(layer, &c, sp, 26, 13, 37, 17, col, stroke);
        icon_line(layer, &c, sp, 37, 17, 37, 27, col, stroke);
        icon_line(layer, &c, sp, 37, 27, 26, 39, col, stroke);
        icon_line(layer, &c, sp, 26, 39, 15, 27, col, stroke);
        icon_line(layer, &c, sp, 15, 27, 15, 17, col, stroke);
        icon_line(layer, &c, sp, 15, 17, 26, 13, col, stroke);
        break;
    case IC_CHEVRON:   /* a row's trailing > */
        icon_line(layer, &c, sp, 5, 2, 11, 8, col, stroke);
        icon_line(layer, &c, sp, 11, 8, 5, 14, col, stroke);
        break;
    case IC_CLOSE:   /* the home nav's x */
        icon_line(layer, &c, sp, 3, 3, 13, 13, col, stroke);
        icon_line(layer, &c, sp, 13, 3, 3, 13, col, stroke);
        break;
    case IC_BACK:   /* a subpage's < */
        icon_line(layer, &c, sp, 11, 2, 5, 8, col, stroke);
        icon_line(layer, &c, sp, 5, 8, 11, 14, col, stroke);
        break;
    }
}

static lv_obj_t *icon_new(lv_obj_t *parent, icon_t ic, int size, bool circle_bg)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, size, size);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(o, (void *)(intptr_t)ic);
    if (circle_bg) {
        lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(o, lv_color_hex(ICON_COL[ic].bg), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    }
    lv_obj_add_event_cb(o, on_icon_draw, LV_EVENT_DRAW_MAIN, NULL);
    return o;
}

/* ---- small widgets ---- */

/* LVGL pins a content-height flex row to the top. Resolve wrapped text
 * to an explicit row height so the track is centered even after relabeling. */
static void size_card(lv_event_t *e)
{
    lv_obj_t *card = lv_event_get_target(e);
    if (lv_obj_get_style_flex_flow(card, 0) != LV_FLEX_FLOW_ROW) return;
    int h = lv_obj_get_style_min_height(card, 0);
    for (uint32_t i = 0; i < lv_obj_get_child_count(card); i++) {
        int needed = lv_obj_get_height(lv_obj_get_child(card, i)) + 16;
        if (needed > h) h = needed;
    }
    if (h != lv_obj_get_height(card)) lv_obj_set_height(card, h);
}

/* A faint accent outline on press: one shared transition for every tappable
 * card. Outline (not border) keeps the row layout untouched and has no blur;
 * it fades in only while pressed, so nothing draws at rest. No scale transform:
 * a scaled card in the scrolling list needs its own render layer and stutters
 * the scroll. */
static void press_glow(lv_obj_t *o)
{
    static const lv_style_prop_t props[] = { LV_STYLE_OUTLINE_OPA, 0 };
    static lv_style_transition_dsc_t tr;
    static bool ready;
    if (!ready) {
        lv_style_transition_dsc_init(&tr, props, lv_anim_path_ease_out, 120, 0, NULL);
        ready = true;
    }
    lv_obj_set_style_transition(o, &tr, 0);
    lv_obj_set_style_outline_width(o, 1, 0);
    lv_obj_set_style_outline_pad(o, 0, 0);
    lv_obj_set_style_outline_color(o, lv_color_hex(MUSE_UI_COL_ACCENT), 0);
    lv_obj_set_style_outline_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_outline_opa(o, LV_OPA_40, LV_STATE_PRESSED);
}

static lv_obj_t *card_new(bool clickable)
{
    lv_obj_t *c = lv_obj_create(s_list);
    lv_obj_remove_style_all(c);
    lv_obj_set_width(c, LV_PCT(100));
    lv_obj_set_height(c, s_row_h);
    lv_obj_add_event_cb(c, size_card, LV_EVENT_LAYOUT_CHANGED, NULL);
    lv_obj_set_style_min_height(c, s_row_h, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(MUSE_UI_COL_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 24, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_shadow_width(c, 0, 0);
    lv_obj_set_style_pad_hor(c, 20, 0);
    lv_obj_set_style_pad_ver(c, 8, 0);
    lv_obj_set_style_pad_column(c, 12, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    if (clickable) {
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(c, lv_color_hex(MUSE_UI_COL_PRESSED), LV_STATE_PRESSED);
        press_glow(c);
    }
    return c;
}

static lv_obj_t *label_new(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    if (s_big && !s_round) {
        font = font == MUSE_UI_FONT_AUX ? MUSE_UI_FONT_BODY : MUSE_UI_FONT_TITLE;
    }
    lv_obj_set_style_text_font(l, muse_ui_font(font), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_letter_space(l, 0, 0);
    lv_label_set_text(l, text);
    return l;
}

/* A wrapping note under the cards: user-facing only, no phase/calibration
 * jargon. */
static void note_new(const char *text)
{
    lv_obj_t *l = label_new(s_list, MUSE_UI_FONT_AUX, MUSE_UI_COL_DIM, T(text));
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_line_space(l, 4, 0);
    /* On a round panel the note's text stays inside the chord even at the
     * viewport's bottom edge (row backgrounds may clip, text may not). */
    lv_obj_set_style_pad_hor(l, s_round ? 24 : 4, 0);
}

/* Detail-row text: the 20 px body on a square panel, the 16 px auxiliary on a
 * round one, whose chord is narrow — long English names fit one line there.
 * label_new still lifts the square body to the title size on a big panel. */
static const lv_font_t *detail_font(void)
{
    return s_round ? MUSE_UI_FONT_AUX : MUSE_UI_FONT_BODY;
}

/* A detail row: name left, value right, whole card tappable when it acts.
 * A drill-down row carries a chevron; a read-only value wraps, no press. */
static lv_obj_t *row_new(const char *name, const char *value, lv_event_cb_t cb, void *user)
{
    lv_obj_t *c = card_new(cb != NULL);
    if (cb) {
        lv_obj_set_style_pad_right(c, 14, 0);
    }
    lv_obj_t *l = label_new(c, detail_font(), MUSE_UI_COL_TEXT, T(name));
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    if (value) {
        lv_obj_t *v = label_new(c, detail_font(),
                                cb ? MUSE_UI_COL_ACCENT : MUSE_UI_COL_DIM, value);
        lv_label_set_long_mode(v, cb ? LV_LABEL_LONG_MODE_DOTS : LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_max_width(v, s_list_w / 2, 0);
    }
    if (cb) {
        icon_new(c, IC_CHEVRON, 16, false);
        lv_obj_add_event_cb(c, cb, LV_EVENT_CLICKED, user);
    }
    return c;
}

/* A long value (build version, timezone): auxiliary size on every panel
 * (label_new's big-square title lift would wrap it) and at most two wrapped
 * lines, ".." marking a cut. The name stays normal. */
static void version_value_compact(lv_obj_t *v)
{
    const lv_font_t *f = muse_ui_font(MUSE_UI_FONT_AUX);
    lv_obj_set_style_text_font(v, f, 0);
    int max_w = s_list_w / 2;
    int ls = lv_obj_get_style_text_line_space(v, 0);
    int max_h = 2 * lv_font_get_line_height(f) + ls;
    char buf[40];   /* esp_app_desc version holds 31 chars + ".." + NUL */
    strlcpy(buf, lv_label_get_text(v), sizeof buf);
    size_t n = strlen(buf);
    if (n > sizeof(buf) - 3) {
        n = sizeof(buf) - 3;   /* the ".." and NUL the loop writes stay in bounds */
        buf[n] = '\0';
    }
    lv_point_t sz;
    lv_text_get_size(&sz, buf, f, 0, ls, max_w, LV_TEXT_FLAG_NONE);
    while (sz.y > max_h && n > 1) {
        buf[--n] = '.';
        buf[n + 1] = '.';
        buf[n + 2] = '\0';
        lv_text_get_size(&sz, buf, f, 0, ls, max_w, LV_TEXT_FLAG_NONE);
    }
    lv_label_set_text(v, buf);
}

/* A tap anywhere on the row toggles its switch (the switch's own taps stay
 * with the switch: LVGL clicks don't bubble to the card). */
static void on_switch_card(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_user_data(e);
    if (lv_obj_has_state(sw, LV_STATE_DISABLED)) {
        return;
    }
    if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
    } else {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, NULL);
}

static lv_obj_t *switch_row(const char *name, bool on, bool enabled, lv_event_cb_t cb)
{
    lv_obj_t *c = card_new(enabled && cb != NULL);
    lv_obj_t *l = label_new(c, detail_font(),
                            enabled ? MUSE_UI_COL_TEXT : MUSE_UI_COL_DISABLED, T(name));
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_t *sw = lv_switch_create(c);
    lv_obj_set_size(sw, s_big ? 72 : 58, s_big ? 42 : 34);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(MUSE_UI_COL_TRACK), 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(MUSE_UI_COL_TRACK), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sw, lv_color_hex(MUSE_UI_COL_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sw, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sw, 4, LV_PART_KNOB);
    s_updating = true;
    if (on) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    if (!enabled) {
        lv_obj_add_state(sw, LV_STATE_DISABLED);
    }
    s_updating = false;
    if (cb) {
        lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
        if (enabled) {
            lv_obj_add_event_cb(c, on_switch_card, LV_EVENT_CLICKED, sw);
        }
    }
    return sw;
}

/* A slider card: name + live value on top, the slider under it. Applies on
 * every tick (RAM / hardware), commits once on release (one NVS write). */
static lv_obj_t *slider_row(const char *name, int min, int max, int val,
                            lv_event_cb_t on_change, lv_event_cb_t on_release, lv_obj_t **val_out)
{
    lv_obj_t *c = card_new(false);
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(c, s_big ? 120 : 80, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(c, 10, 0);
    lv_obj_set_style_pad_hor(c, 28, 0);
    lv_obj_t *top = lv_obj_create(c);
    lv_obj_remove_style_all(top);
    lv_obj_set_size(top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(label_new(top, detail_font(), MUSE_UI_COL_TEXT, T(name)), 1);
    *val_out = label_new(top, detail_font(), MUSE_UI_COL_ACCENT, "");
    lv_label_set_text_fmt(*val_out, "%d%%", val);
    lv_obj_t *sl = lv_slider_create(c);
    lv_obj_set_width(sl, LV_PCT(100));
    lv_obj_set_height(sl, 10);
    lv_obj_set_style_radius(sl, 5, 0);
    lv_obj_set_style_bg_color(sl, lv_color_hex(MUSE_UI_COL_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(MUSE_UI_COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 5, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, -9, LV_PART_KNOB);   /* a 28 px knob on the 10 px track */
    lv_obj_set_ext_click_area(sl, 19);                /* >=48 px touch band */
    lv_slider_set_range(sl, min, max);
    lv_slider_set_value(sl, val, LV_ANIM_OFF);
    lv_obj_add_event_cb(sl, on_change, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, on_release, LV_EVENT_RELEASED, NULL);
    return sl;
}

/* A choice row: name + check when selected (deep-green card); disabled rows
 * name their gate. */
static void choice_row(const char *name, bool selected, bool enabled, lv_event_cb_t cb, void *user)
{
    lv_obj_t *c = card_new(enabled && cb);
    if (selected) {
        lv_obj_set_style_bg_color(c, lv_color_hex(MUSE_UI_COL_SELECTED), 0);
    }
    lv_obj_t *l = label_new(c, detail_font(),
                            enabled ? MUSE_UI_COL_TEXT : MUSE_UI_COL_DISABLED, name);
    lv_obj_set_flex_grow(l, 1);
    /* A disabled row names its gate ("Realtime call - account not enabled"):
     * too long for the narrow round chord, so it ellipsizes to one line at the
     * auxiliary size (detail_font) like the home rows, not a mid-word wrap.
     * DOTS ellipsizes within the label's area, so the height is held to one
     * line (a content-height label would keep the wrapped two lines). */
    lv_label_set_long_mode(l, enabled ? LV_LABEL_LONG_MODE_WRAP : LV_LABEL_LONG_MODE_DOTS);
    if (!enabled) {
        lv_obj_set_height(l, lv_font_get_line_height(detail_font()));
    }
    if (selected) {
        label_new(c, detail_font(), MUSE_UI_COL_ACCENT, LV_SYMBOL_OK);
    }
    if (enabled && cb) {
        lv_obj_add_event_cb(c, cb, LV_EVENT_CLICKED, user);
    }
}

/* A destructive action: first tap arms (the label says what goes), second
 * tap within the window runs it. Leaving the page or the window expiring
 * clears the arm (tick). */
typedef struct {
    const char *base;
    const char *armed;
    void (*action)(void);
    int64_t armed_us;
    lv_obj_t *lbl;
} danger_t;

static danger_t *s_dangers[6];
static size_t s_danger_n;

static void on_danger(lv_event_t *e)
{
    danger_t *d = lv_event_get_user_data(e);
    int64_t now = esp_timer_get_time();
    if (d->armed_us && now - d->armed_us < (int64_t)CONFIRM_MS * 1000) {
        d->armed_us = 0;
        lv_label_set_text(d->lbl, T(d->base));
        d->action();
        return;
    }
    d->armed_us = now;
    lv_label_set_text(d->lbl, T(d->armed));
}

static void danger_row(danger_t *d)
{
    lv_obj_t *c = card_new(true);
    lv_obj_set_style_bg_color(c, lv_color_hex(MUSE_UI_COL_DANGER_BG), 0);
    d->lbl = label_new(c, detail_font(), MUSE_UI_COL_DANGER, T(d->base));
    lv_obj_set_flex_grow(d->lbl, 1);
    lv_label_set_long_mode(d->lbl, LV_LABEL_LONG_MODE_WRAP);
    d->armed_us = 0;
    lv_obj_add_event_cb(c, on_danger, LV_EVENT_CLICKED, d);
    if (s_danger_n < sizeof(s_dangers) / sizeof(s_dangers[0])) {
        s_dangers[s_danger_n++] = d;
    }
}

/* ---- navigation ---- */

static void nav(page_t page, choice_t choice);

static void on_back(lv_event_t *e)
{
    (void)e;
    if (s_choice != CH_NONE) {
        nav(s_page, CH_NONE);
    } else if (s_page != PG_HOME) {
        nav(PG_HOME, CH_NONE);
    } else {
        muse_settings_product_close();
    }
}

static void on_group(lv_event_t *e)
{
    nav((page_t)(intptr_t)lv_event_get_user_data(e), CH_NONE);
}

static void on_open_choice(lv_event_t *e)
{
    nav(s_page, (choice_t)(intptr_t)lv_event_get_user_data(e));
}

/* ---- Voice group (FR-13; muse_tts_policy owns mode/provider/voice) ---- */

#if CONFIG_MUSE_TTS_POLICY
/* Plain-language mode names (the IA review): the internal "Mode A/B" labels
 * become Realtime call / Standard voice; the MUSE_TTS_MODE_* values stay.
 * The names stay short enough for one line beside the check on a round
 * chord; what each mode does reads in the notes below. */
static const char *const MODE_NAMES[] = { "Auto (by account)", "Standard voice", "Realtime call" };

/* Auto's row shows what it resolves to now and the account's state (FR-13).
 * LVGL-task only; the label copies the text, so one static buffer is enough. */
static const char *mode_label(muse_tts_mode_t mode)
{
    static char buf[96];
    if (mode != MUSE_TTS_MODE_AUTO) return T(MODE_NAMES[mode]);
    muse_tts_cap_t cap = muse_tts_policy_cap_a();
    snprintf(buf, sizeof buf, T("Auto (now %s, %s)"),
             T(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_A ? "Realtime call" : "Standard voice"),
             T(cap == MUSE_TTS_CAP_ALLOWED ? "account enabled" :
               cap == MUSE_TTS_CAP_REJECTED ? "account not enabled" : "account unchecked"));
    return buf;
}

/* The top-level row shows only the picked mode; Auto's resolution and the
 * account state stay in the subpage note (mode_label). */
static const char *mode_value(muse_tts_mode_t mode)
{
    static const char *const SHORT[] = { "Auto", "Standard voice", "Realtime call" };
    return T(SHORT[mode]);
}

/* The Voice row's value: the stored id's friendly name from the active
 * provider's catalog (the raw id is long and wraps the round chord); "" or
 * an id outside it reads Default. */
static const char *voice_value(void)
{
    const char *id = muse_tts_policy_voice();
    size_t p = muse_tts_policy_active_provider_index();
    if (id[0]) {
        for (size_t j = 0; j < muse_tts_policy_provider_voice_count(p); j++) {
            const muse_tts_voice_t *v = muse_tts_policy_provider_voice(p, j);
            if (!strcmp(id, v->id)) return T(v->name);
        }
    }
    return T("Default");
}

static void on_mode_choice(lv_event_t *e)
{
    muse_tts_policy_set_mode((muse_tts_mode_t)(intptr_t)lv_event_get_user_data(e));
    nav(PG_SOUNDVOICE, CH_NONE);
}

static void on_voice_choice(lv_event_t *e)
{
    /* Row 0 is Default (""); row j+1 is the active provider's catalog[j-1]. */
    intptr_t i = (intptr_t)lv_event_get_user_data(e);
    const muse_tts_voice_t *v = i > 0 ?
        muse_tts_policy_provider_voice(muse_tts_policy_active_provider_index(), (size_t)(i - 1)) : NULL;
    muse_tts_policy_set_voice(v ? v->id : "");
    nav(PG_SOUNDVOICE, CH_NONE);
}

static void on_provider_choice(lv_event_t *e)
{
    size_t i = (size_t)(intptr_t)lv_event_get_user_data(e);
    muse_tts_policy_set_provider(muse_tts_policy_provider_name(i));
    nav(PG_SOUNDVOICE, CH_NONE);
}

static void on_fallback_choice(lv_event_t *e)
{
    /* Row 0 is None (""); row i+1 is registered provider i-1. */
    intptr_t i = (intptr_t)lv_event_get_user_data(e);
    muse_tts_policy_set_fallback_provider(i > 0 ? muse_tts_policy_provider_name((size_t)(i - 1)) : "");
    nav(PG_SOUNDVOICE, CH_NONE);
}

static void on_autofb_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_tts_policy_set_autofb(on);   /* the policy persists it (NVS "autofb") */
}

static void on_ack_notice(lv_event_t *e)
{
    (void)e;
    muse_tts_policy_ack_notice();
    nav(PG_SOUNDVOICE, CH_NONE);
}

static void build_voice_choices(void)
{
    if (s_choice == CH_MODE) {
        muse_tts_mode_t cur = muse_tts_policy_mode();
        muse_tts_cap_t cap = muse_tts_policy_cap_a();
        /* Mode A opens only with the account's realtime capability (SPEC §6.3);
         * a forced A without it would fall back to B anyway. */
        bool a_ok = cap == MUSE_TTS_CAP_ALLOWED;
        choice_row(T(MODE_NAMES[0]), cur == MUSE_TTS_MODE_AUTO, true, on_mode_choice, (void *)(intptr_t)MUSE_TTS_MODE_AUTO);
        choice_row(T(MODE_NAMES[1]), cur == MUSE_TTS_MODE_B, true, on_mode_choice, (void *)(intptr_t)MUSE_TTS_MODE_B);
        choice_row(a_ok ? T(MODE_NAMES[2]) :
                   T(cap == MUSE_TTS_CAP_REJECTED ? "Realtime call - account not enabled" :
                     "Realtime call - account unchecked"),
                   cur == MUSE_TTS_MODE_A, a_ok, on_mode_choice, (void *)(intptr_t)MUSE_TTS_MODE_A);
        /* Auto's live resolution and account state read as a note: the choice
         * row itself stays one line on the narrow round chord. */
        note_new(mode_label(MUSE_TTS_MODE_AUTO));
        note_new("Auto follows the account: it tries a realtime call once and falls back to Standard voice when the account has no realtime. A manual choice overrides Auto. Standard voice: text to TTS.");
    } else if (s_choice == CH_VOICE) {
        /* The selected provider's catalog (FR-13), Default first; the policy
         * resets a stored voice the provider doesn't have, so "" always maps
         * to a real default. */
        size_t p = muse_tts_policy_active_provider_index();
        const char *cur = muse_tts_policy_voice();
        choice_row(T("Default"), !cur[0], true, on_voice_choice, (void *)(intptr_t)0);
        char buf[80];
        for (size_t j = 0; j < muse_tts_policy_provider_voice_count(p); j++) {
            const muse_tts_voice_t *v = muse_tts_policy_provider_voice(p, j);
            snprintf(buf, sizeof buf, "%s (%s)", T(v->name), v->locale);
            choice_row(buf, !strcmp(cur, v->id), true, on_voice_choice, (void *)(intptr_t)(j + 1));
        }
    } else if (s_choice == CH_PROVIDER) {   /* the registered providers (edge built in) */
        const char *cur = muse_tts_policy_provider();
        char buf[64];
        bool any_keyed = false;
        for (size_t i = 0; i < muse_tts_policy_provider_count(); i++) {
            const char *label = muse_tts_policy_provider_label(i);
            if (muse_tts_policy_provider_keyed(i)) {
                any_keyed = true;
                snprintf(buf, sizeof buf, "%s (%s)", label,
                         T(muse_tts_policy_provider_key_set(i) ? "key set" : "no key"));
                label = buf;
            }
            choice_row(label, !strcmp(cur, muse_tts_policy_provider_name(i)),
                       true, on_provider_choice, (void *)(intptr_t)i);
        }
        note_new("Switching provider re-asks the first-use notice.");
        if (any_keyed) note_new("API keys are set from Phone setup (Bluetooth), not on the device.");
    } else {   /* CH_FALLBACK: None first, then the registered providers */
        const char *cur = muse_tts_policy_fallback_provider();
        choice_row(T("None"), !cur[0], true, on_fallback_choice, (void *)(intptr_t)0);
        for (size_t i = 0; i < muse_tts_policy_provider_count(); i++) {
            choice_row(muse_tts_policy_provider_label(i), !strcmp(cur, muse_tts_policy_provider_name(i)),
                       true, on_fallback_choice, (void *)(intptr_t)(i + 1));
        }
        note_new("After 3 failed replies in a row, voice switches to the backup provider automatically.");
    }
}
#endif

/* ---- Sound & voice group (the old Sound + Voice groups, merged) ---- */

static lv_obj_t *s_vol_val;
static lv_obj_t *s_vol_sl;    /* the open page's slider, synced from the one store (tick) */
static lv_obj_t *s_mic_sw;    /* the open Privacy page's mic-off switch, ditto */
#if CONFIG_MUSE_FEEDBACK
static lv_obj_t *s_earcon_val;
#endif

static void on_vol_change(lv_event_t *e)
{
    if (s_updating) return;
    lv_obj_t *sl = lv_event_get_target(e);
    int v = muse_settings_volume_clamp(lv_slider_get_value(sl));   /* the bar's clamp, shared */
    muse_audio_set_volume(v);            /* codec now; NVS on release */
    muse_ui_show_volume_hint(v);
    lv_label_set_text_fmt(s_vol_val, "%d%%", v);
    s_updating = true;
    lv_slider_set_value(sl, v, LV_ANIM_OFF);   /* the knob shows the applied step, as the bar's */
    s_updating = false;
}

static void on_vol_release(lv_event_t *e)
{
    int v = muse_settings_volume_clamp(lv_slider_get_value(lv_event_get_target(e)));
    bool on = muse_settings_speaker_on();
    if (v == 0 && on) {
        muse_settings_set_speaker_on(false);   /* 0 = mute: replies turn to text (FR-16) */
    } else if (v > 0 && !on) {
        muse_settings_set_speaker_on(true);
    }
    muse_settings_set_volume(v);
}

#if CONFIG_MUSE_FEEDBACK
static void on_earcon_change(lv_event_t *e)
{
    if (s_updating) return;
    int v = lv_slider_get_value(lv_event_get_target(e));
    muse_feedback_set_earcon_volume(v);
    lv_label_set_text_fmt(s_earcon_val, "%d%%", v);
}

static void on_earcon_release(lv_event_t *e)
{
    muse_settings_set_product_u8("earcon_vol",
                                 (uint8_t)lv_slider_get_value(lv_event_get_target(e)));
}

static void on_silent_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_feedback_set_silent(on);
    muse_settings_set_product_u8("silent", on);
}

static void on_dnd_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_feedback_set_dnd(on);
    muse_settings_set_product_u8("dnd", on);
}
#endif

/* Sound & voice: reply volume, the voice reply mode / voice (and provider
 * only when more than one is registered), earcon volume, Silent and DND,
 * then the third-party TTS first-use card. The voice choice pages
 * (CH_MODE / CH_VOICE / CH_PROVIDER / CH_FALLBACK) drill from here and return
 * here. */
static void build_soundvoice(void)
{
#if CONFIG_MUSE_TTS_POLICY
    if (s_choice != CH_NONE) {
        build_voice_choices();   /* CH_MODE / CH_VOICE / CH_PROVIDER */
        return;
    }
#endif
    s_vol_sl = slider_row("Reply volume", 0, MUSE_VOL_MAX_PCT, muse_settings_volume(), on_vol_change, on_vol_release, &s_vol_val);
#if CONFIG_MUSE_TTS_POLICY
    muse_tts_mode_t mode = muse_tts_policy_mode();
    row_new("Voice mode", mode_value(mode), on_open_choice, (void *)(intptr_t)CH_MODE);
    /* A single registered provider (Edge today) is not worth a drill-down;
     * the row returns once the registry holds more than one. */
    if (muse_tts_policy_provider_count() > 1) {
        row_new("TTS provider", muse_tts_policy_provider(), on_open_choice, (void *)(intptr_t)CH_PROVIDER);
        const char *fb = muse_tts_policy_fallback_provider();
        row_new("Backup provider", fb[0] ? fb : T("None"), on_open_choice, (void *)(intptr_t)CH_FALLBACK);
        if (muse_tts_policy_fallback_engaged()) {
            note_new("Switched to the backup provider after repeated voice failures.");
        }
        switch_row(T("Auto backup"), muse_tts_policy_autofb_enabled(), true, on_autofb_sw);
    }
    /* A keyed provider without its key stays silent: say so here, the key
     * itself arrives from Phone setup (never typed on the device). */
    size_t ap = muse_tts_policy_active_provider_index();
    if (muse_tts_policy_provider_keyed(ap) && !muse_tts_policy_provider_key_set(ap)) {
        note_new("No API key set for this provider. Send it from Phone setup (Bluetooth).");
    }
    /* A provider without a voice catalog has nothing to pick (FR-13). */
    if (muse_tts_policy_provider_voice_count(muse_tts_policy_active_provider_index()) > 0) {
        row_new("Voice", voice_value(), on_open_choice, (void *)(intptr_t)CH_VOICE);
    }
#endif
#if CONFIG_MUSE_FEEDBACK
    slider_row("Earcon volume", 0, 100, muse_feedback_earcon_volume(),
               on_earcon_change, on_earcon_release, &s_earcon_val);
    switch_row("Silent", muse_feedback_silent_switch(), true, on_silent_sw);
    switch_row("Do not disturb", muse_feedback_dnd(), true, on_dnd_sw);
    note_new("Silent mutes tones and replies (replies become text); Do not disturb silences notifications only.");
    note_new("Earcon volume 0 silences only the short tones; replies stay audible.");
#else
    note_new("This build has no feedback tones.");
#endif
#if CONFIG_MUSE_TTS_POLICY
    if (muse_tts_policy_notice_pending()) {
        /* The notice names the active provider (any registered one, not just
         * Edge); the label copies the text, so a local buffer is enough. */
        char msg[160];
        snprintf(msg, sizeof msg, T("Voice replies send text to %s (third-party TTS). Allow it to enable voice."),
                 muse_tts_policy_provider_label(muse_tts_policy_active_provider_index()));
        note_new(msg);
        lv_obj_t *c = card_new(true);
        lv_obj_t *l = label_new(c, detail_font(), MUSE_UI_COL_ACCENT, T("Third-party TTS"));
        lv_obj_set_flex_grow(l, 1);
        lv_obj_add_event_cb(c, on_ack_notice, LV_EVENT_CLICKED, NULL);
    } else {
        note_new("Third-party TTS: allowed.");
    }
#else
    note_new("Voice replies are not in this build.");
#endif
}

/* ---- Display group ---- */

static lv_obj_t *s_bright_val;

static void on_bright_change(lv_event_t *e)
{
    if (s_updating) return;
    int v = lv_slider_get_value(lv_event_get_target(e));
    muse_ui_preview_brightness(v);       /* panel now; NVS on release */
    lv_label_set_text_fmt(s_bright_val, "%d%%", v);
}

static void on_bright_release(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    muse_display_fsm_set_brightness(v);  /* T8 seam: clamp + save */
    muse_ui_preview_brightness(-1);
}

static const int SLEEP_SECS[] = { 0, 10, 30, 60, 120, 300 };
static const char *const SLEEP_NAMES[] = { "Never", "10 seconds", "30 seconds", "1 minute", "2 minutes", "5 minutes" };

static void on_sleep_choice(lv_event_t *e)
{
    muse_settings_set_sleep_s(SLEEP_SECS[(intptr_t)lv_event_get_user_data(e)]);
    nav(PG_DISPLAY, CH_NONE);
}

static const char *const DEPTH_NAMES[] = { "Full", "Avatar", "Display off" };

static void on_depth_choice(lv_event_t *e)
{
    muse_settings_set_product_u8("default_depth", (uint8_t)(intptr_t)lv_event_get_user_data(e));
    nav(PG_DISPLAY, CH_NONE);
}

/* ---- Eye comfort (Display): a whole-screen warm tint, slider 0-100 ----
 * A continuous warm intensity persisted as the "eye_care" u8 (0 = off). The
 * tint is one amber fill on the LVGL system layer — the layer above the top
 * layer where the settings overlay and control bar live — so it warms the UI
 * and the avatar uniformly, settings included (the display-color report's
 * feasible path: the P4 PPA cannot do an arbitrary 3x3 matrix). One blend
 * layer, no per-pixel CPU. The slider scales its opacity from 0 to ~18% amber
 * at 100; 0 hides the layer. Applied live on every drag tick. LVGL-task. */
#define EYECARE_OPA_MAX 46   /* slider 100 -> ~18% of 255: subtle, calm */
static lv_obj_t *s_eye_care;
static lv_obj_t *s_eyecare_val;

static void eye_care_set(int level)
{
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    if (!s_eye_care) {
        s_eye_care = lv_obj_create(lv_layer_sys());
        lv_obj_remove_style_all(s_eye_care);
        lv_obj_set_pos(s_eye_care, 0, 0);
        lv_obj_set_size(s_eye_care, LV_PCT(100), LV_PCT(100));
        lv_obj_remove_flag(s_eye_care, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(s_eye_care, lv_color_hex(0xFFB46B), 0);
        lv_obj_set_style_radius(s_eye_care, 0, 0);
    }
    lv_obj_set_style_bg_opa(s_eye_care, (lv_opa_t)(level * EYECARE_OPA_MAX / 100), 0);
    lv_obj_set_flag(s_eye_care, LV_OBJ_FLAG_HIDDEN, level == 0);
    lv_obj_invalidate(s_eye_care);
}

static void eye_care_apply(void)
{
    eye_care_set(muse_settings_product_eye_care());
}

static void eye_care_apply_lvgl(const char *arg)
{
    (void)arg;
    eye_care_apply();
}

static void on_eyecare_change(lv_event_t *e)
{
    if (s_updating) return;
    int v = lv_slider_get_value(lv_event_get_target(e));
    eye_care_set(v);   /* live: the tint follows the drag, no NVS yet */
    lv_label_set_text_fmt(s_eyecare_val, "%d%%", v);
}

static void on_eyecare_release(lv_event_t *e)
{
    muse_settings_set_product_u8("eye_care",
                                 (uint8_t)lv_slider_get_value(lv_event_get_target(e)));
}

static void on_avatar_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_settings_set_product_u8("avatar_en", on);
    atomic_store(&s_avatar_en, on);   /* the UI avatar gate reads this each frame */
}

#if CONFIG_MUSE_AVATAR_SYNC
/* Account avatar opt-in: on triggers the account sync and replaces the
 * built-in potato; off selects the built-in and stops the download. The
 * Show avatar gate above stays independent. */
static void on_account_avatar_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_settings_set_product_u8("acct_avatar", on);
    muse_avatar_select(on ? MUSE_AVATAR_PERSONAL : MUSE_AVATAR_BUILTIN);
}
#endif

static void build_display(void)
{
    if (s_choice == CH_SLEEP) {
        int cur = muse_settings_sleep_s();
        for (size_t i = 0; i < sizeof(SLEEP_SECS) / sizeof(SLEEP_SECS[0]); i++) {
            choice_row(T(SLEEP_NAMES[i]), cur == SLEEP_SECS[i], true, on_sleep_choice, (void *)(intptr_t)i);
        }
        return;
    }
    if (s_choice == CH_DEPTH) {
        int cur = muse_settings_product_default_depth();
        for (int i = 0; i <= 2; i += 2) {
            choice_row(T(DEPTH_NAMES[i]), cur == i, true, on_depth_choice, (void *)(intptr_t)i);
        }
        return;
    }
    slider_row("Brightness", muse_settings_brightness_min(), 100, muse_settings_brightness(),
               on_bright_change, on_bright_release, &s_bright_val);
    slider_row("Eye comfort", 0, 100, muse_settings_product_eye_care(),
               on_eyecare_change, on_eyecare_release, &s_eyecare_val);
    int sleep = muse_settings_sleep_s();
    const char *sleep_name = T("Custom");
    for (size_t i = 0; i < sizeof(SLEEP_SECS) / sizeof(SLEEP_SECS[0]); i++) {
        if (sleep == SLEEP_SECS[i]) sleep_name = T(SLEEP_NAMES[i]);
    }
    row_new("Timeout", sleep_name, on_open_choice, (void *)(intptr_t)CH_SLEEP);
    switch_row("Show avatar", muse_settings_product_avatar_en(), true, on_avatar_sw);
#if CONFIG_MUSE_AVATAR_SYNC
    switch_row("Account avatar", muse_settings_product_account_avatar(), true, on_account_avatar_sw);
    note_new("On syncs your account avatar; off keeps the built-in one.");
#endif
    /* "On wake" depth choice hidden for Phase 1: only full-UI wake ships. The
     * eyes-free "Display off" option re-returns with the Phase-2 screen-off
     * journey (see muse_settings_product_default_depth). */
    note_new("The brightness floor keeps the screen readable. Show avatar off hides the face's avatar.");
}

/* ---- Wake group ---- */

#if CONFIG_MUSE_WAKEWORD_ENABLE
static void on_wake_sw(lv_event_t *e)
{
    if (s_updating) return;
    muse_settings_set_wakeword_on(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}
#endif

static void on_haptics_sw(lv_event_t *e)
{
    if (s_updating) return;
    muse_settings_set_haptics(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void build_wake(void)
{
#if CONFIG_MUSE_WAKEWORD_ENABLE
    switch_row("Wake word", muse_settings_wakeword_on(), true, on_wake_sw);
    note_new("Wake word is off by default.");
#endif
    /* No permanently-disabled "Wake word" switch when it is not compiled: it
     * names a gate the user cannot act on (UX review S7). Vibration still shows
     * on boards with a motor. */
    if (muse_board && muse_board->buzz) {
        switch_row("Vibration", muse_settings_haptics(), true, on_haptics_sw);
    }
}

/* The Wake group is a dead end on boards with no wake word compiled and no
 * vibration motor: hide it whole (the IA review) rather than show a grey
 * switch. The builder and its code stay for boards that have the hardware. */
static bool wake_group_visible(void)
{
#if CONFIG_MUSE_WAKEWORD_ENABLE
    return true;
#else
    return muse_board && muse_board->buzz;
#endif
}

/* ---- Network group ---- */

static void act_forget_wifi(void)
{
    muse_settings_set_wifi("", "");   /* empty ssid forgets every saved network */
    nav(PG_NETWORK, CH_NONE);
}

static danger_t s_forget_wifi = {
    .base = "Forget all networks",
    .armed = "Tap again to forget all networks",
    .action = act_forget_wifi,
};

static void on_wifi_manage(lv_event_t *e)
{
    (void)e;
    muse_settings_product_close();
    /* Product overlay + baseline delegation: the scan/join/forget page stays
     * the baseline's (muse_settings_ui.c), themed with the product palette
     * through muse_settings_ui_palette.h — no upstream blue-purple. */
    muse_ui_goto("settings/wifi");
}

/* ---- Network group: the offline pending-message list (P1-T12, SPEC §8.5) ---- */

#if CONFIG_MUSE_OFFLINE_QUEUE
/* The offline descriptor index ceiling: 2 * RESEND_NOTES_MAX (Kconfig range 1..8). */
enum { PENDING_CAP = 16 };

typedef struct {
    uint32_t id;
    int64_t armed_us;
    lv_obj_t *lbl;
} pending_row_t;
static pending_row_t s_pending[PENDING_CAP];

/* Two taps revoke a waiting note (the settings destructive-action precedent).
 * A SENDING note is in flight: muse_offline_revoke refuses it (SPEC §8.5). */
static void on_pending_revoke(lv_event_t *e)
{
    pending_row_t *p = lv_event_get_user_data(e);
    int64_t now = esp_timer_get_time();
    if (p->armed_us && now - p->armed_us < (int64_t)CONFIRM_MS * 1000) {
        p->armed_us = 0;
        if (muse_offline_revoke(p->id)) {
            nav(PG_NETWORK, CH_PENDING);   /* rebuild: the note is gone */
        } else {
            lv_label_set_text(p->lbl, T("In flight - cannot revoke"));
            p->armed_us = now;   /* the expiry tick restores the name; another tap retries */
        }
        return;
    }
    p->armed_us = now;
    lv_label_set_text(p->lbl, T("Tap again to revoke"));
}

static void build_pending_list(void)
{
    muse_offline_info_t notes[PENDING_CAP];
    int n = muse_offline_list(notes, PENDING_CAP);
    if (!n) {
        note_new("No waiting messages.");
        return;
    }
    for (int i = 0; i < n; i++) {
        muse_offline_info_t *nt = &notes[i];
        pending_row_t *p = &s_pending[i];
        p->id = nt->id;
        p->armed_us = 0;
        char name[48];
        snprintf(name, sizeof name, T("Note %u (%us)"), (unsigned)nt->id,
                 (unsigned)(nt->frames / MUSE_AUDIO_RATE));
        const char *st = T(nt->sending ? "sending" : nt->restored ? "restored" :
                           nt->ram_only ? "RAM only" : "waiting");
        lv_obj_t *c = row_new(name, st, on_pending_revoke, p);
        p->lbl = lv_obj_get_child(c, 0);   /* the name label carries the arm / revoke text */
    }
    note_new("Tap a note twice to revoke it for good. A note already sending cannot be revoked.");
}

#endif
static void build_network(void)
{
#if CONFIG_MUSE_OFFLINE_QUEUE
    if (s_choice == CH_PENDING) {
        build_pending_list();
        return;
    }
#endif
    muse_wifi_status_t st;
    muse_wifi_status(&st);
    row_new("Connection", muse_wifi_connected() ? T("Connected") : (st.detail[0] ? muse_lang_message(st.detail) : T("Not connected")), NULL, NULL);
    char ssid[MUSE_SSID_MAX + 1], pass[MUSE_PASS_MAX + 1];
    muse_settings_wifi(ssid, pass);
    row_new("Network", ssid[0] ? ssid : T("None saved"), NULL, NULL);
    if (muse_wifi_connected() && st.ip[0]) {
        row_new("IP address", st.ip, NULL, NULL);
    }
    row_new("Wi-Fi", T("Scan / join"), on_wifi_manage, NULL);
    danger_row(&s_forget_wifi);
#if CONFIG_MUSE_OFFLINE_QUEUE
    muse_offline_info_t notes[PENDING_CAP];
    int pending = muse_offline_list(notes, PENDING_CAP);
    char pval[32];
    if (pending) {
        snprintf(pval, sizeof pval, T("%d waiting"), pending);
    } else {
        strlcpy(pval, T("None"), sizeof pval);
    }
    row_new("Pending", pval, on_open_choice, (void *)(intptr_t)CH_PENDING);
#endif
}

/* ---- Time rows (folded into System; muse_clock owns the offset / 12-24) ---- */

static const struct { int16_t min; const char *name; } TZS[] = {
    { -480, "UTC-8" }, { -300, "UTC-5" }, { 0, "UTC+0" }, { 60, "UTC+1" },
    { 120, "UTC+2" }, { 330, "UTC+5:30" }, { 480, "UTC+8" }, { 540, "UTC+9" }, { 600, "UTC+10" },
};

static void on_tz_choice(lv_event_t *e)
{
    int64_t ms; int16_t off; uint8_t flags;
    muse_clock_get(&ms, &off, &flags);
    /* ms INT64_MIN before a sync: a preferences-only set (muse_clock.c). */
    muse_clock_set(ms, true, TZS[(intptr_t)lv_event_get_user_data(e)].min, false, 0, true);
    nav(PG_SYSTEM, CH_NONE);
}

static void on_hour24_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    int64_t ms; int16_t off; uint8_t flags;
    muse_clock_get(&ms, &off, &flags);
    muse_clock_set(ms, false, 0, true, on ? (uint8_t)(flags | 1) : (uint8_t)(flags & ~1), true);
}

/* ---- About subpage (System > About): read-only device info ----
 * The model / firmware / ESP-IDF / MAC rows are reference material, not
 * adjustable settings, so they live one level down (the IA review). The
 * update-channel and SAFE-recovery notes join them here. */
static void build_about(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    row_new("Model", muse_board ? muse_board->name : "?", NULL, NULL);
    lv_obj_t *fw = row_new("Firmware", app->version, NULL, NULL);
    version_value_compact(lv_obj_get_child(fw, 1));   /* child 0 is the name */
    row_new("ESP-IDF", app->idf_ver, NULL, NULL);
    uint8_t mac[6];
    char mac_s[18];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(mac_s, sizeof mac_s, "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        row_new("MAC", mac_s, NULL, NULL);
    }
    note_new("Updates arrive over the cloud or the web flasher.");
    note_new("If the screen stays dark, hold KEY3 right after power-on (10 s) for SAFE recovery, then pair again from the phone or the console.");
}

/* ---- System group ---- */

static void act_restart(void)
{
    muse_settings_product_close();   /* leave the overlay so the restart shows on the face, not the armed row */
    muse_restart_soon(MUSE_RESTART_OTHER);
}

static void act_power_off(void)
{
    /* Same graceful path as the console/PWR: end-call request, USB guard
     * ("Unplug first"), Goodbye caption, MUSE_MODE_OFF. A hard power_off()
     * here dropped an active call and looked like a crash (UX review S1).
     * Close the overlay first so the goodbye plays on the face, not behind
     * the reverted "Power off" row. */
    muse_settings_product_close();
    muse_input_request_power_off();
}

static danger_t s_restart = {
    .base = "Restart",
    .armed = "Tap again to restart",
    .action = act_restart,
};
static danger_t s_power_off = {
    .base = "Power off",
    .armed = "Tap again to power off",
    .action = act_power_off,
};
static danger_t s_factory = {
    .base = "Factory reset",
    .armed = "Tap again: erases account, Wi-Fi, all settings and all local records",
    .action = muse_settings_product_factory_reset,
};

/* The Language row (runtime CN/EN): Auto follows the account/phone locale
 * once the protocol provides one; an explicit pick persists and retranslates
 * the page at once. */
static const char *lang_value(void)
{
    switch (muse_lang_pref()) {
    case MUSE_LANG_EN: return "English";
    case MUSE_LANG_ZH: return "中文";
    default: return T("Auto");
    }
}

static void on_lang_choice(lv_event_t *e)
{
    muse_lang_t l = (muse_lang_t)(intptr_t)lv_event_get_user_data(e);
    muse_settings_set_product_u8("ui_lang", (uint8_t)l);
    muse_lang_set(l);
    nav(s_page, CH_NONE);   /* rebuild in the picked language */
}

/* ---- Battery & charging (System subpage, d77 T5; boards with a charger
 * enable only, muse_board_t.charge_enable) ----
 * The protection switch and the limit choice share one page (SPEC §6.3 max
 * depth 3: home > System > this page). chg_prot / chg_limit persist through
 * the product-u8 seam; every write notifies the input task, which re-reads
 * the power and re-evaluates the limit at once (muse_charge_limit.h). */
static bool charge_protect(void)
{
    /* An illegal stored value reads as the default (on), like the limit. */
    return muse_settings_product_u8("chg_prot", 1) != 0;
}

static int charge_limit_pct(void)
{
    int v = muse_settings_product_u8("chg_limit", 90);
    return v == 80 || v == 85 || v == 90 || v == 100 ? v : 90;
}

/* The System row's summary: the active limit, or Off. Off or 100 % both
 * mean the chip's own full charge, so both read as Off. The limit alone
 * (no "On" prefix) keeps the row name on one line on the narrow round
 * chord; the zh summary spells out 保护开. */
static const char *charge_summary(void)
{
    static char buf[32];
    if (!charge_protect() || charge_limit_pct() >= 100) return T("Off");
    snprintf(buf, sizeof buf, T("%u%%"), (unsigned)charge_limit_pct());
    return buf;
}

static void on_charge_protect_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_settings_set_product_u8("chg_prot", on);
    muse_input_charge_settings_changed();
}

static const int CHARGE_LIMITS[] = { 80, 85, 90, 100 };

static void on_charge_limit_choice(lv_event_t *e)
{
    muse_settings_set_product_u8("chg_limit", (uint8_t)(intptr_t)lv_event_get_user_data(e));
    muse_input_charge_settings_changed();
    nav(PG_SYSTEM, CH_BATTERY);   /* rebuild: the check follows the pick */
}

static void build_battery(void)
{
    switch_row("Charge protection", charge_protect(), true, on_charge_protect_sw);
    int cur = charge_limit_pct();
    for (size_t i = 0; i < sizeof(CHARGE_LIMITS) / sizeof(CHARGE_LIMITS[0]); i++) {
        char name[24];
        if (CHARGE_LIMITS[i] == 100) {
            strlcpy(name, T("100% (full)"), sizeof name);
        } else {
            snprintf(name, sizeof name, "%u%%", (unsigned)CHARGE_LIMITS[i]);
        }
        choice_row(name, cur == CHARGE_LIMITS[i], true, on_charge_limit_choice,
                   (void *)(intptr_t)CHARGE_LIMITS[i]);
    }
    note_new("Charging pauses at the limit and resumes 5% below it. Plugged in above the limit, the battery is not discharged.");
    if (muse_input_charge_holding()) {
        note_new("Charged to limit, paused");
    }
}

static void build_system(void)
{
    if (s_choice == CH_LANG) {
        muse_lang_t cur = muse_lang_pref();
        choice_row(T("Auto"), cur == MUSE_LANG_AUTO, true, on_lang_choice, (void *)(intptr_t)MUSE_LANG_AUTO);
        choice_row("English", cur == MUSE_LANG_EN, true, on_lang_choice, (void *)(intptr_t)MUSE_LANG_EN);
        choice_row("中文", cur == MUSE_LANG_ZH, true, on_lang_choice, (void *)(intptr_t)MUSE_LANG_ZH);
        return;
    }
    if (s_choice == CH_TZ) {
        int64_t ms; int16_t off; uint8_t flags;
        muse_clock_get(&ms, &off, &flags);
        /* The offset (default UTC+8) is selectable before a sync: it persists
         * and applies once the clock is set. */
        for (size_t i = 0; i < sizeof(TZS) / sizeof(TZS[0]); i++) {
            choice_row(T(TZS[i].name), off == TZS[i].min, true, on_tz_choice, (void *)(intptr_t)i);
            /* Short UTC offsets keep the choice's own font on every panel, so
             * they match the other rows instead of shrinking on the big square. */
        }
        return;
    }
    if (s_choice == CH_ABOUT) {
        build_about();
        return;
    }
    if (s_choice == CH_BATTERY) {
        build_battery();
        return;
    }
    row_new("Language", lang_value(), on_open_choice, (void *)(intptr_t)CH_LANG);
    int64_t ms; int16_t off; uint8_t flags;
    muse_clock_get(&ms, &off, &flags);
    char buf[24];
    snprintf(buf, sizeof buf, "UTC%+d:%02d", off / 60, abs(off % 60));
    lv_obj_t *tz = row_new("Timezone", buf, on_open_choice, (void *)(intptr_t)CH_TZ);
    (void)tz;   /* the short "UTC+8:00" value keeps the row's own font on every panel */
    switch_row("24-hour clock", (flags & 1), true, on_hour24_sw);
    /* No software charge control (AIDOL's TP4057): no row, like Power off. */
    if (muse_board && muse_board->charge_enable) {
        row_new("Battery & charging", charge_summary(), on_open_choice, (void *)(intptr_t)CH_BATTERY);
    }
    row_new("About", NULL, on_open_choice, (void *)(intptr_t)CH_ABOUT);
    note_new(ms != INT64_MIN ? "The phone sets the time."
                             : "Time not synced. Connect to the network or set it from the phone.");
    danger_row(&s_restart);
    if (muse_board && muse_board->power_off) {
        danger_row(&s_power_off);
        note_new("Power off works on battery; USB power holds the board on.");
    }
    danger_row(&s_factory);
}

/* ---- Privacy group ---- */

static void on_mic_off_sw(lv_event_t *e)
{
    if (s_updating) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    muse_settings_set_product_u8("mic_off", on);
    atomic_store(&s_mic_off, on);   /* the one store + mirror: capture gate and desktop row see it at once */
}

#if CONFIG_MUSE_OFFLINE_QUEUE
static const int RETENTION_DAYS[] = { 1, 3, 7, 30 };
static const char *const RETENTION_NAMES[] = { "1 day", "3 days", "7 days", "30 days" };

static void on_retention_choice(lv_event_t *e)
{
    muse_settings_set_product_u8("retention_days",
                                 (uint8_t)RETENTION_DAYS[(intptr_t)lv_event_get_user_data(e)]);
    nav(PG_PRIVACY, CH_NONE);
}

#endif
static void act_clear_local(void)
{
    muse_settings_product_clear_local_data();
    nav(PG_PRIVACY, CH_NONE);   /* the armed label goes with the rebuilt page */
}

static danger_t s_clear = {
    .base = "Clear local data",
    .armed = "Tap again: deletes conversations, captions and pending messages (keeps account, Wi-Fi, settings)",
    .action = act_clear_local,
};

static void build_privacy(void)
{
#if CONFIG_MUSE_OFFLINE_QUEUE
    if (s_choice == CH_RETENTION) {
        int cur = muse_settings_product_retention_days();
        for (size_t i = 0; i < sizeof(RETENTION_DAYS) / sizeof(RETENTION_DAYS[0]); i++) {
            choice_row(T(RETENTION_NAMES[i]), cur == RETENTION_DAYS[i], true,
                       on_retention_choice, (void *)(intptr_t)i);
        }
        note_new("Waiting offline notes expire after this limit.");
        return;
    }
#endif
    s_mic_sw = switch_row("Microphone off", muse_settings_product_mic_off(), true, on_mic_off_sw);
#if CONFIG_MUSE_OFFLINE_QUEUE
    char buf[24];
    snprintf(buf, sizeof buf, T("%d days"), muse_settings_product_retention_days());
    row_new("Local records", buf, on_open_choice, (void *)(intptr_t)CH_RETENTION);
#endif
    danger_row(&s_clear);
    note_new("Microphone off stops all capture: talk, wake word and calls. Clear local data keeps your account, networks and settings.");
}

/* ---- home: five groups (the IA review; Notifications hidden until phase 2,
 * Wake appended only when the board has the hardware) ---- */

static const struct { page_t page; const char *name; icon_t icon; } GROUPS[] = {
    { PG_SOUNDVOICE, "Sound & voice", IC_SOUND },
    { PG_DISPLAY,    "Display",       IC_DISPLAY },
    { PG_NETWORK,    "Network",       IC_NETWORK },
    { PG_PRIVACY,    "Privacy",       IC_PRIVACY },
    { PG_SYSTEM,     "System",        IC_SYSTEM },
};

/* One home group row: colored icon, name, summary value, chevron. The System
 * value (the build string) draws at auxiliary size so more of it fits. The
 * column gap is tighter than a detail card's: on the 360 round chord the
 * Network name and its value must each fit one line (d79a — a flex squeeze
 * broke them mid-word: "Netw ork" / "Connect ed"). */
static void home_row(page_t page, const char *name, icon_t icon, const char *val, bool aux_value)
{
    lv_obj_t *c = card_new(true);
    lv_obj_set_height(c, s_home_h);
    lv_obj_set_style_min_height(c, s_home_h, 0);
    lv_obj_set_style_radius(c, s_home_r, 0);
    lv_obj_set_style_pad_left(c, s_big ? 16 : 12, 0);
    lv_obj_set_style_pad_right(c, 14, 0);
    lv_obj_set_style_pad_column(c, 8, 0);
    icon_new(c, icon, s_big ? 52 : 40, true);
    lv_obj_t *l = label_new(c, s_font_home, MUSE_UI_COL_TEXT, T(name));
    lv_obj_set_flex_grow(l, 1);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t *v = label_new(c, MUSE_UI_FONT_BODY, MUSE_UI_COL_DIM, val);
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(v, s_list_w / 3, 0);
    if (aux_value) {
        lv_obj_set_style_text_font(v, muse_ui_font(MUSE_UI_FONT_AUX), 0);
    }
    if (page == PG_NETWORK && s_round) {
        /* The narrow chord cannot hold the name and the value side by side
         * at full width: the name keeps its whole one line, the value gets
         * a fixed one-line height so DOTS ellipsizes cleanly instead of
         * breaking mid-word ("Netw ork" / "Connect ed", d79a). */
        lv_point_t ts;
        lv_text_get_size(&ts, lv_label_get_text(l), lv_obj_get_style_text_font(l, 0),
                         0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        lv_obj_set_style_min_width(l, ts.x, 0);
        lv_obj_set_height(v, lv_font_get_line_height(lv_obj_get_style_text_font(v, 0)));
    }
    icon_new(c, IC_CHEVRON, 16, false);
    lv_obj_add_event_cb(c, on_group, LV_EVENT_CLICKED, (void *)(intptr_t)page);
}

static void build_home(void)
{
    char vol[16], bright[16];
    snprintf(vol, sizeof vol, "%d%%", muse_settings_volume());
    snprintf(bright, sizeof bright, "%d%%", muse_settings_brightness());
    for (size_t i = 0; i < sizeof(GROUPS) / sizeof(GROUPS[0]); i++) {
        const char *val;
        switch (GROUPS[i].page) {
        case PG_SOUNDVOICE: val = vol; break;
        case PG_DISPLAY: val = bright; break;
        case PG_NETWORK: val = T(muse_wifi_connected() ? "Connected" : "Offline"); break;
        case PG_SYSTEM: val = esp_app_get_description()->version; break;
        default: val = T(muse_settings_product_mic_off() ? "Mic off" : "Mic on"); break;
        }
        home_row(GROUPS[i].page, GROUPS[i].name, GROUPS[i].icon, val,
                 GROUPS[i].page == PG_SYSTEM);   /* only the long version string needs the compact aux value; Network's "Offline"/"Connected" is short and keeps the name's size on every panel */
    }
    if (wake_group_visible()) {
        home_row(PG_WAKE, "Wake", IC_WAKE,
#if CONFIG_MUSE_WAKEWORD_ENABLE
                 T(muse_settings_wakeword_on() ? "On" : "Off"),
#else
                 /* No wake word compiled: the group controls Vibration, so the
                  * summary mirrors that switch, not a hardcoded "Off". */
                 T(muse_settings_haptics() ? "On" : "Off"),
#endif
                 false);
    }
}

/* ---- page assembly ---- */

static const char *page_title(void)
{
    if (s_choice != CH_NONE) {
        switch (s_choice) {
        case CH_MODE: return T("Voice mode");
        case CH_VOICE: return T("Voice");
        case CH_PROVIDER: return T("TTS provider");
        case CH_TZ: return T("Timezone");
        case CH_DEPTH: return T("On wake");
        case CH_SLEEP: return T("Timeout");
        case CH_RETENTION: return T("Keep local records");
        case CH_PENDING: return T("Pending messages");
        case CH_LANG: return T("Language");
        case CH_ABOUT: return T("About");
        case CH_BATTERY: return T("Battery & charging");
        default: break;
        }
    }
    if (s_page == PG_HOME) {
        return T("Settings");
    }
    if (s_page == PG_WAKE) {
        return T("Wake");   /* capability-gated, not in GROUPS[] */
    }
    for (size_t i = 0; i < sizeof(GROUPS) / sizeof(GROUPS[0]); i++) {
        if (GROUPS[i].page == s_page) {
            return T(GROUPS[i].name);
        }
    }
    return T("Settings");
}

/* The scroll-position indicator: an arc beside a round panel's rim, a short
 * straight bar on a square one. Hidden while the page fits. */
static void indicator_update(void)
{
    if (!s_built) {
        return;
    }
    int view = lv_obj_get_height(s_list);
    int over_h = lv_obj_get_scroll_top(s_list) + lv_obj_get_scroll_bottom(s_list);
    if (over_h < 0) over_h = 0;   /* elastic overscroll */
    int content = view + over_h;
    bool over = over_h > 0;
    if (s_ind_arc) {
        lv_obj_set_flag(s_ind_arc, LV_OBJ_FLAG_HIDDEN, !over);
        if (over) {
            int len = (int)((int64_t)view * 1000 / content);
            int max_scroll = content - view;
            int pos = lv_obj_get_scroll_y(s_list);
            int start = max_scroll > 0 ? (int)((int64_t)pos * (1000 - len) / max_scroll) : 0;
            /* The indicator segment within the -22°..+22° background arc. */
            lv_arc_set_start_angle(s_ind_arc, 338 + start * 44 / 1000);
            lv_arc_set_end_angle(s_ind_arc, 338 + (start + len) * 44 / 1000);
        }
    }
    if (s_ind_track) {
        lv_obj_set_flag(s_ind_track, LV_OBJ_FLAG_HIDDEN, !over);
        lv_obj_set_flag(s_ind_thumb, LV_OBJ_FLAG_HIDDEN, !over);
        if (over) {
            int track_h = lv_obj_get_height(s_ind_track);
            int len = (int)((int64_t)view * track_h / content);
            if (len < 16) len = 16;
            int max_scroll = content - view;
            int pos = lv_obj_get_scroll_y(s_list);
            int y = max_scroll > 0 ? (int)((int64_t)pos * (track_h - len) / max_scroll) : 0;
            lv_obj_set_height(s_ind_thumb, len);
            lv_obj_set_y(s_ind_thumb, lv_obj_get_y(s_ind_track) + y);
        }
    }
}

static void on_list_scroll(lv_event_t *e)
{
    (void)e;
    indicator_update();
}

/* The page title in the header: 28 px, dropping to 20 on a round panel when
 * the text would run past the chord; the box hugs the text so nothing empty
 * hangs over the rim. */
static void title_apply(const char *text)
{
    const lv_font_t *tf = muse_ui_font(MUSE_UI_FONT_TITLE);
    lv_point_t ts;
    lv_text_get_size(&ts, text, tf, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (ts.x > s_title_w) {
        tf = muse_ui_font(MUSE_UI_FONT_BODY);
        lv_text_get_size(&ts, text, tf, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    }
    lv_obj_set_style_text_font(s_title, muse_ui_font(tf), 0);
    int w = ts.x + 2;
    if (w > s_title_w) w = s_title_w;
    lv_obj_set_width(s_title, w);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_title, s_round ? s_title_x : (s_w - w) / 2, s_title_y - lv_font_get_line_height(tf) / 2);
    lv_label_set_text(s_title, text);
}

static void nav(page_t page, choice_t choice)
{
    /* Keep the layer's scroll; a choice page starts at its top. */
    if (s_built && s_choice == CH_NONE) {
        s_scroll[s_page] = lv_obj_get_scroll_y(s_list);
    }
    for (size_t i = 0; i < s_danger_n; i++) {
        s_dangers[i]->armed_us = 0;
        s_dangers[i]->lbl = NULL;
    }
    s_danger_n = 0;   /* the rebuilt page registers its own danger rows */
    s_mic_sw = NULL;   /* the list is cleaned below: the old page's widgets go */
    s_vol_sl = NULL;
#if CONFIG_MUSE_OFFLINE_QUEUE
    for (size_t i = 0; i < PENDING_CAP; i++) {
        s_pending[i].armed_us = 0;
        s_pending[i].lbl = NULL;
    }
#endif
    s_page = page;
    s_choice = choice;
    lv_obj_clean(s_list);
    title_apply(page_title());
    bool home = s_page == PG_HOME && s_choice == CH_NONE;
    lv_label_set_text(s_nav_lbl, T(home ? "Close" : "Back"));
    lv_obj_set_user_data(s_nav_icon, (void *)(intptr_t)(home ? IC_CLOSE : IC_BACK));
    lv_obj_invalidate(s_nav_icon);
    switch (page) {
    case PG_HOME: build_home(); break;
    case PG_SOUNDVOICE: build_soundvoice(); break;
    case PG_DISPLAY: build_display(); break;
    case PG_WAKE: build_wake(); break;
    case PG_NOTIFY: break;   /* hidden from home until phase 2 */
    case PG_NETWORK: build_network(); break;
    case PG_SYSTEM: build_system(); break;
    case PG_PRIVACY: build_privacy(); break;
    }
    lv_obj_update_layout(s_list);
    int target = choice == CH_NONE ? s_scroll[page] : 0;
    int max = lv_obj_get_scroll_bottom(s_list);
    if (target > max) target = max;
    if (target < 0) target = 0;
    lv_obj_scroll_to_y(s_list, target, LV_ANIM_OFF);
    indicator_update();
}

/* ---- auto-close + inward edge back + right-swipe back (LVGL task) ---- */

static void clock_update(void)
{
    struct tm tm;
    char buf[12];
    if (muse_clock_local(&tm)) {
        int64_t ms; int16_t off; uint8_t flags;
        muse_clock_get(&ms, &off, &flags);
        if (flags & 1) {
            snprintf(buf, sizeof buf, "%02d:%02d", tm.tm_hour, tm.tm_min);
        } else {
            int h = tm.tm_hour % 12;
            if (h == 0) h = 12;
            snprintf(buf, sizeof buf, "%d:%02d %s", h, tm.tm_min, tm.tm_hour < 12 ? "AM" : "PM");
        }
    } else {
        strlcpy(buf, "--:--", sizeof buf);
    }
    if (strcmp(lv_label_get_text(s_clock), buf)) {
        lv_label_set_text(s_clock, buf);
    }
}

static void tick(lv_timer_t *t)
{
    (void)t;
    if (!atomic_load(&s_open)) {
        return;
    }
    muse_mode_t mode = muse_state_mode(NULL);
    if (muse_state_asleep() || muse_ui_dark() || muse_ui_card_shown() ||
        mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_THINKING) {
        muse_settings_product_close();   /* talk started / a card took the screen / sleep */
        return;
    }
    clock_update();
    /* Widget sync from the one store, both directions: the desktop row, the
     * phone and the console write it too, so an open page follows them (no
     * event echo under s_updating). A finger on the slider owns it meanwhile. */
    if (s_page == PG_PRIVACY && s_choice == CH_NONE && s_mic_sw) {
        bool off = muse_settings_product_mic_off_live();
        if (off != lv_obj_has_state(s_mic_sw, LV_STATE_CHECKED)) {
            s_updating = true;
            lv_obj_set_state(s_mic_sw, LV_STATE_CHECKED, off);
            s_updating = false;
        }
    }
    if (s_page == PG_SOUNDVOICE && s_choice == CH_NONE && s_vol_sl && s_vol_val &&
        !lv_obj_has_state(s_vol_sl, LV_STATE_PRESSED) &&
        lv_slider_get_value(s_vol_sl) != muse_settings_volume()) {
        s_updating = true;
        lv_slider_set_value(s_vol_sl, muse_settings_volume(), LV_ANIM_OFF);
        lv_label_set_text_fmt(s_vol_val, "%d%%", muse_settings_volume());
        s_updating = false;
    }
    int64_t now = esp_timer_get_time();
    for (size_t i = 0; i < s_danger_n; i++) {
        danger_t *d = s_dangers[i];
        if (d->armed_us && d->lbl && now - d->armed_us >= (int64_t)CONFIRM_MS * 1000) {
            d->armed_us = 0;
            lv_label_set_text(d->lbl, T(d->base));
        }
    }
#if CONFIG_MUSE_OFFLINE_QUEUE
    for (size_t i = 0; i < PENDING_CAP; i++) {
        pending_row_t *p = &s_pending[i];
        if (p->armed_us && p->lbl && now - p->armed_us >= (int64_t)CONFIRM_MS * 1000) {
            p->armed_us = 0;
            nav(s_page, s_choice);   /* the note's own name comes back */
            break;
        }
    }
#endif
}

static int s_x0, s_y0;
static bool s_edge_track, s_right_track;
static lv_indev_t *s_gesture_indev;

/* The drag sampled now. LVGL delivers no LV_EVENT_PRESSING to an indev
 * callback (send_event notifies the pressed object only), so the stroke is
 * read on a timer at the LVGL read period while the finger is down, the way
 * muse_ui's swipe tracker does. PRESSED arms the tracks; RELEASED clears. */
static void gesture_sample(void)
{
    if (!atomic_load(&s_open) || !s_gesture_indev ||
        lv_indev_get_state(s_gesture_indev) != LV_INDEV_STATE_PRESSED) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(s_gesture_indev, &p);
    int dx = p.x - s_x0, dy = p.y - s_y0;
    if (s_edge_track) {
        int inward = s_x0 < s_w / 2 ? dx : -dx;
        if (inward > BACK_TRAVEL_PX && inward > (dy < 0 ? -dy : dy)) {
            s_edge_track = s_right_track = false;
            on_back(NULL);
            return;
        }
    }
    /* Right-swipe goes back from anywhere on the page: the provisioning
     * entry swipes in from mid-screen, where the edge band never sees the
     * return stroke. A stroke the list is scrolling with is not a back
     * gesture; the list scrolls vertically only, so a horizontal swipe
     * never is. Slider/switch drags are excluded when PRESSED arms this. */
    if (s_right_track && dx > BACK_TRAVEL_PX && dx > (dy < 0 ? -dy : dy) &&
        !lv_indev_get_scroll_obj(s_gesture_indev)) {
        s_edge_track = s_right_track = false;
        lv_indev_wait_release(s_gesture_indev);   /* no residual tap on the row */
        on_back(NULL);
        return;
    }
}

static void gesture_tick(lv_timer_t *t)
{
    (void)t;
    gesture_sample();
}

static void on_indev(lv_event_t *e)
{
    if (!atomic_load(&s_open)) {
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_edge_track = false;
        s_right_track = false;
        return;
    }
    if (code == LV_EVENT_PRESSED) {
        lv_indev_t *indev = lv_indev_active();
        s_gesture_indev = indev;
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        s_x0 = p.x;
        s_y0 = p.y;
        lv_obj_t *act = lv_indev_get_active_obj();
        bool widget = act && (lv_obj_check_type(act, &lv_slider_class) ||
                              lv_obj_check_type(act, &lv_switch_class));
        s_edge_track = !widget && (p.x < EDGE_BAND_PX || p.x >= s_w - EDGE_BAND_PX);
        /* No swipe-up exit: a fast vertical scroll to the list's bottom
         * mis-triggered it. Right-swipe and the Close button remain. */
        s_right_track = !widget;
    }
}

/* ---- build / show / hide ---- */

/* The round panel's geometric margin at a height y: the circle's chord
 * leaves r - sqrt(r^2 - (y-r)^2) on each side. */
static int chord_margin(int y)
{
    int r = s_w / 2;
    int d = y - r;
    if (d < 0) d = -d;
    if (d >= r) return r;
    int64_t sq = (int64_t)r * r - (int64_t)d * d;
    int root = 0;
    while ((int64_t)(root + 1) * (root + 1) <= sq) {
        root++;
    }
    return r - root;
}

static void build(void)
{
    s_w = muse_board->width;
    s_h = muse_board->height;
    s_round = muse_board->round;
    s_big = (s_w < s_h ? s_w : s_h) >= 400;
    s_home_h = s_big ? 96 : 60;
    s_row_h = s_big ? 88 : 56;
    s_gap = s_big ? 12 : 8;
    s_home_r = s_big ? 26 : 30;
    s_font_home = muse_ui_font(s_big ? MUSE_UI_FONT_TITLE : MUSE_UI_FONT_BODY);

    int nav_x, nav_y, nav_w, nav_h;
    if (s_round) {
        /* The 360 px design scaled to the panel: nav left of the centered
         * title, the list inside the chord with room for the rim arc. */
        nav_h = 44 * s_w / 360;
        nav_w = 92 * s_w / 360;
        nav_y = 43 * s_w / 360;
        nav_x = chord_margin(nav_y) + 14 * s_w / 360;
        s_list_x = 48 * s_w / 360;
        s_list_y = 102 * s_w / 360;
        s_list_w = s_w - 2 * s_list_x;
        s_list_h = 208 * s_w / 360;
    } else {
        int side = s_big ? 20 : 16;
        nav_h = s_big ? 56 : 44;
        nav_w = s_big ? 112 : 92;
        nav_y = s_big ? 24 : 18;
        nav_x = s_big ? 12 : side;
        s_list_x = side;
        s_list_y = s_big ? 108 : 76;
        s_list_w = s_w - 2 * side;
        s_list_h = s_h - s_list_y - 12;
    }

    s_root = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, s_w, s_h);   /* full screen: the edge-back band spans it */
    lv_obj_set_style_bg_color(s_root, lv_color_hex(MUSE_UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    /* The wall clock, centered up top; "--:--" until the clock is set. */
    s_clock = label_new(s_root, MUSE_UI_FONT_AUX, MUSE_UI_COL_DIM, "--:--");
    lv_obj_align(s_clock, LV_ALIGN_TOP_MID, 0,
                 (s_round ? 27 * s_w / 360 : 18) - lv_font_get_line_height(MUSE_UI_FONT_AUX) / 2);

    /* Navigation owns the full button, including the glyph. */
    s_nav = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_nav);
    lv_obj_set_pos(s_nav, nav_x, nav_y);
    lv_obj_set_size(s_nav, nav_w, nav_h);
    lv_obj_add_flag(s_nav, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_nav, 6);
    lv_obj_set_style_radius(s_nav, 22, 0);
    lv_obj_set_style_bg_color(s_nav, lv_color_hex(MUSE_UI_COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_nav, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_nav, lv_color_hex(MUSE_UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(s_nav, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_flex_flow(s_nav, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_nav, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_nav, 8, 0);
    lv_obj_remove_flag(s_nav, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_nav, on_back, LV_EVENT_CLICKED, NULL);
    s_nav_icon = icon_new(s_nav, IC_CLOSE, 21, false);
    s_nav_lbl = label_new(s_nav, MUSE_UI_FONT_BODY, MUSE_UI_COL_ACCENT, T("Close"));
    /* The nav stays body-size even on a big square (no title lift): it is a
     * secondary exit next to the right-swipe back, not a headline. */
    lv_obj_set_style_text_font(s_nav_lbl, muse_ui_font(MUSE_UI_FONT_BODY), 0);

    s_title = label_new(s_root, MUSE_UI_FONT_TITLE, MUSE_UI_COL_TEXT, T("Settings"));
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);
    if (s_round) {
        /* The title starts at the panel's center line, right of the nav. */
        s_title_y = 70 * s_w / 360;
        s_title_x = s_w / 2;
        s_title_w = s_w - s_title_x - (chord_margin(s_title_y) + 8);
    } else {
        s_title_x = nav_x + nav_w + 18;
        s_title_y = nav_y + nav_h / 2;
        s_title_w = s_w - 2 * (nav_x + nav_w + 4);
    }
    title_apply(T("Settings"));

    s_list = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, s_list_x, s_list_y);
    lv_obj_set_size(s_list, s_list_w, s_list_h);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, s_gap, 0);
    lv_obj_set_style_pad_bottom(s_list, s_round ? 20 : 12, 0);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);
    /* Vertical only (the design's LV_DIR_VER): a horizontal swipe must not
     * start an elastic list scroll, which would mask the right-swipe back. */
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_list, on_list_scroll, LV_EVENT_SCROLL, NULL);

    /* The position indicator on the root, never clickable. */
    if (s_round) {
        int r = s_w / 2 - 11;
        s_ind_arc = lv_arc_create(s_root);
        lv_obj_remove_style(s_ind_arc, NULL, LV_PART_KNOB);
        lv_obj_remove_flag(s_ind_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(s_ind_arc, 2 * r + 4, 2 * r + 4);
        lv_obj_center(s_ind_arc);
        lv_obj_set_style_pad_all(s_ind_arc, 0, 0);
        lv_obj_set_style_arc_width(s_ind_arc, 4, LV_PART_MAIN);
        lv_obj_set_style_arc_width(s_ind_arc, 4, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(s_ind_arc, lv_color_hex(MUSE_UI_COL_TRACK_BG), LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_ind_arc, lv_color_hex(MUSE_UI_COL_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(s_ind_arc, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(s_ind_arc, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_arc_set_rotation(s_ind_arc, 0);
        lv_arc_set_bg_angles(s_ind_arc, 338, 22);   /* -22°..+22° about 3 o'clock */
        lv_arc_set_range(s_ind_arc, 0, 1000);
        lv_arc_set_value(s_ind_arc, 0);
        lv_obj_add_flag(s_ind_arc, LV_OBJ_FLAG_HIDDEN);
    } else {
        int track_h = s_list_h - 24;
        s_ind_track = lv_obj_create(s_root);
        lv_obj_remove_style_all(s_ind_track);
        lv_obj_set_size(s_ind_track, 4, track_h);
        lv_obj_set_pos(s_ind_track, s_w - 12, s_list_y + 12);
        lv_obj_set_style_bg_color(s_ind_track, lv_color_hex(MUSE_UI_COL_TRACK_BG), 0);
        lv_obj_set_style_bg_opa(s_ind_track, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_ind_track, 2, 0);
        lv_obj_remove_flag(s_ind_track, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_ind_track, LV_OBJ_FLAG_HIDDEN);
        s_ind_thumb = lv_obj_create(s_root);
        lv_obj_remove_style_all(s_ind_thumb);
        lv_obj_set_width(s_ind_thumb, 4);
        lv_obj_set_x(s_ind_thumb, s_w - 12);
        lv_obj_set_style_bg_color(s_ind_thumb, lv_color_hex(MUSE_UI_COL_ACCENT), 0);
        lv_obj_set_style_bg_opa(s_ind_thumb, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_ind_thumb, 2, 0);
        lv_obj_remove_flag(s_ind_thumb, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_ind_thumb, LV_OBJ_FLAG_HIDDEN);
    }

    lv_indev_t *indev = lv_indev_get_next(NULL);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_add_event_cb(indev, on_indev, LV_EVENT_ALL, NULL);
            break;
        }
        indev = lv_indev_get_next(indev);
    }
    lv_timer_create(tick, TICK_MS, NULL);
    /* A drag sample per LVGL read while down (PRESSING never reaches an
     * indev callback); idle-cheap, it returns at once unless a finger is down. */
    lv_timer_create(gesture_tick, LV_DEF_REFR_PERIOD, NULL);
    s_built = true;
}

static void slide_x(void *obj, int32_t x)
{
    lv_obj_set_x(obj, x);
}

static void lvgl_show(const char *arg)
{
    (void)arg;
    if (!muse_board) {
        return;
    }
    if (!s_built) {
        build();
    }
    muse_control_ui_close();   /* the bar stands down while settings is up */
    nav(PG_HOME, CH_NONE);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);
    if (!atomic_load(&s_open)) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_root);
        lv_anim_set_exec_cb(&a, slide_x);
        lv_anim_set_values(&a, s_w, 0);
        lv_anim_set_duration(&a, 220);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
    }
    atomic_store(&s_open, true);
    ESP_LOGI(TAG, "settings open (%s)", muse_lang_is_zh() ? "zh" : "en");
}

static void lvgl_hide(const char *arg)
{
    (void)arg;
    if (s_built) {
        lv_anim_delete(s_root, slide_x);
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    }
    atomic_store(&s_open, false);
}

void muse_settings_product_show(void)
{
    muse_ui_run_in_lvgl(lvgl_show, "");
}

void muse_settings_product_close(void)
{
    muse_ui_run_in_lvgl(lvgl_hide, "");
}

bool muse_settings_product_shown(void)
{
    return atomic_load(&s_open);
}

/* ---- the two delete scopes (SPEC §6.3/§8.6; ranges never mix) ---- */

void muse_settings_product_clear_local_data(void)
{
    /* Records only: account binding, network config and settings stay. */
    muse_account_forget();      /* pending voice notes (RAM queue) + the latest reply */
    muse_chat_config_changed(); /* the chat's last result/transcript; reconnects next turn */
    muse_replay_clear();        /* replay PCM ring + the persisted subtitle */
    ESP_LOGI(TAG, "local data cleared: records gone, account/network/settings kept");
}

void muse_settings_product_factory_reset(void)
{
    /* Reset = unbind: the existing reset path wipes account, networks, all
     * settings and all local records (owner_data), then reboots into setup. */
    ESP_LOGW(TAG, "factory reset: full wipe + unbind via the reset path");
    muse_link_reset_setup();
}

/* ---- stored preferences for consumers ---- */

bool muse_settings_product_mic_off(void)
{
    return muse_settings_product_u8("mic_off", 0) != 0;
}

bool muse_settings_product_mic_off_live(void)
{
    return atomic_load(&s_mic_off);   /* the mirror: any task, no NVS read */
}

int muse_settings_product_retention_days(void)
{
    int d = muse_settings_product_u8("retention_days", 7);   /* design target (待标定) */
    return d >= 1 && d <= 30 ? d : 7;
}

int muse_settings_product_default_depth(void)
{
    /* Phase 1 ships full-UI wake only. The eyes-free (L0) "Display off" depth is
     * hidden until the Phase-2 screen-off journey (dim-ring anchor + per-state
     * feedback + a reliable raise gesture) is designed and built; any stored
     * value opens the full UI so a past selection cannot strand the user. */
    return 0;
}

bool muse_settings_product_avatar_en(void)
{
    return muse_settings_product_u8("avatar_en", 1) != 0;
}

bool muse_settings_product_account_avatar(void)
{
    return muse_settings_product_u8("acct_avatar", 0) != 0;
}

int muse_settings_product_eye_care(void)
{
    int e = muse_settings_product_u8("eye_care", 0);
    return e <= 100 ? e : 0;   /* warm intensity 0..100; 0 = no tint */
}

/* ---- init (glue, after muse_app_run: settings NVS + control attach are up) ---- */

#if CONFIG_MUSE_KEY_ROLES
static bool overlay_shown(void)
{
    return muse_control_ui_shown() || atomic_load(&s_open);
}

/* One post from the input task (muse_ui_run_in_lvgl is single-slot): hide
 * settings here on the LVGL task, then ask the bar to close (its own post
 * runs next frame). In practice only one of the two is ever up. */
static void overlay_close_lvgl(const char *arg)
{
    lvgl_hide(arg);
    muse_control_ui_close();
}

static void overlay_close(void)
{
    muse_ui_run_in_lvgl(overlay_close_lvgl, "");
}
#endif

void muse_settings_product_init(void)
{
    /* Mic-off capture gate (SPEC §6.3): mirror the stored state and register the
     * voice loop's veto. After muse_app_run, so the voice task is up; the gate
     * pointer is read on the voice task only (the press-gate precedent). */
    atomic_store(&s_mic_off, muse_settings_product_mic_off());
    muse_voice_set_capture_gate(mic_capture_blocked);
    /* Avatar gate (FR-13 "Show avatar"): mirror the stored state and register
     * the UI's gate, read on the LVGL task each frame. */
    atomic_store(&s_avatar_en, muse_settings_product_avatar_en());
    muse_ui_set_avatar_gate(avatar_gate_enabled);
    /* The stored UI language (Auto / English / 中文) before any page draws. */
    muse_lang_set((muse_lang_t)muse_settings_product_u8("ui_lang", MUSE_LANG_AUTO));
    /* Eye comfort (Display): restore the stored warm tint on the LVGL task,
     * above the UI and avatar, before the first frame the person sees. */
    muse_ui_run_in_lvgl(eye_care_apply_lvgl, "");
#if CONFIG_MUSE_FEEDBACK
    /* Restore the persisted feedback state (the engine's flags are RAM-only;
     * persistence is this task, SPEC §6.3). The engine default serves when
     * nothing is stored. */
    muse_feedback_set_silent(muse_settings_product_u8("silent", 0) != 0);
    muse_feedback_set_dnd(muse_settings_product_u8("dnd", 0) != 0);
    muse_feedback_set_earcon_volume(muse_settings_product_u8("earcon_vol",
                                    (uint8_t)muse_feedback_earcon_volume()));
#endif
#if CONFIG_MUSE_KEY_ROLES
    /* Compose the control-overlay seam: the bar (P1-T9) or settings reads as
     * ST_SETTINGS; a short press closes whichever is up (SPEC §5.4). */
    muse_key_roles_set_control_overlay(overlay_shown, overlay_close);
#endif
    ESP_LOGI(TAG, "product settings ready");
}

#endif /* CONFIG_MUSE_SETTINGS_PRODUCT */