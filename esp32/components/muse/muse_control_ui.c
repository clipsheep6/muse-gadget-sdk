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
 * Product control UI (muse_control_ui.h): pull-down control bar, edge-swipe
 * reply volume during playback, boundary clamping and delayed NVS (SPEC
 * §5.4/§6.1/§6.2, FR-15/FR-16). All LVGL-task: an indev event observer feeds
 * the gesture recognizers, one lv_timer runs the NVS debounce and the
 * auto-close rules; no new task (§9.1).
 *
 * Gesture arbitration (SPEC §6.1, single-point panels): the touch's start
 * position and initial direction decide its owner — top edge band + downward
 * = the control bar; left/right edge band + vertical during playback = reply
 * volume (muse_volume_swipe.h rejects horizontal intent outright); edge band
 * + inward horizontal while the bar is open = back (close). A stationary
 * hold stays push-to-talk's (LONG_PRESSED drops an unclaimed drag).
 *
 * Persistence (SPEC §6.2): a slider tick or swipe sample applies through the
 * codec (muse_audio_set_volume) or the brightness preview only; the debounce
 * commits once, 2 s after the last adjustment (待标定), or earlier when the
 * bar closes or the display leaves L2 RENDER — the pre-sleep flush, while
 * the LVGL task still runs.
 */

#include "muse_control_ui.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_display_fsm.h"
#include "muse_menu.h"
#include "muse_settings.h"
#include "muse_settings_product.h"
#include "muse_state.h"
#include "muse_swipe.h"
#include "muse_ui.h"
#include "muse_ui_scale.h"
#include "muse_volume_swipe.h"
#if CONFIG_MUSE_FEEDBACK
#include "muse_feedback.h"
#endif
#if CONFIG_MUSE_KEY_ROLES
#include "muse_key_roles.h"
#endif
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif

static const char *TAG = "muse_ctl";

#define EDGE_BAND_PX     24    /* edge start band, SPEC §6.1 proposal (待标定) */
#define OPEN_TRAVEL_PX   40    /* pull-down travel that opens the bar (待标定) */
#define BACK_TRAVEL_PX   32    /* inward travel that closes the bar (待标定) */
#define VOL_STEP_PCT     6     /* ~6% steps / 17 levels, SPEC §6.2 (待标定) */
#define VOL_MIN_PCT      12    /* lowest audible non-zero level, C-07 (待标定) */
#define VOL_MAX_PCT      90    /* max non-distorting level, C-08 (待标定) */
#define NVS_IDLE_MS      2000  /* commit this long after the last adjustment, SPEC §6.2 (待标定) */
#define TICK_MS          200   /* debounce / auto-close poll (待标定) */

static atomic_bool s_attached;
static atomic_bool s_open;

static lv_obj_t *s_bar;
static lv_obj_t *s_vol_slider, *s_vol_label, *s_bright_slider, *s_bright_label;
static lv_obj_t *s_mute_sw;
#if CONFIG_MUSE_FEEDBACK
static lv_obj_t *s_dnd_sw;
#endif
static lv_obj_t *s_bright_title, *s_vol_title, *s_settings_title;
static int s_last_audible;
static bool s_silent;
static void refresh_titles(void);
static int s_w, s_h, s_bar_h;
static bool s_updating;             /* widget sync in progress: no event echo */

/* Pending values: applied already (codec / preview), NVS write deferred. */
static int s_pending_vol = -1, s_pending_bright = -1;
static int64_t s_adjust_us;
static int s_vol_now = -1;          /* last applied volume this session */
static int s_bound;                 /* boundary earcon fired: -1 bottom, 1 top, 0 none */

typedef enum { TRK_NONE, TRK_PULLDOWN, TRK_VOLUME, TRK_BACK } track_t;
static track_t s_track;
static int s_x0, s_y0;
static muse_volume_swipe_t s_vswipe;

/* ---- boundary clamping + feedback (FR-16) ---- */

static int vol_clamp(int raw)
{
    if (raw <= 0) {
        return 0;   /* 0 = mute, linked to speaker off (replies turn to text) */
    }
    int v = ((raw + VOL_STEP_PCT / 2) / VOL_STEP_PCT) * VOL_STEP_PCT;
    if (v < VOL_MIN_PCT) v = VOL_MIN_PCT;   /* min audible, C-07 (待标定) */
    if (v > VOL_MAX_PCT) v = VOL_MAX_PCT;   /* max clean, C-08 (待标定) */
    return v;
}

static void bound_hit(int which)
{
    if (s_bound == which) {
        return;   /* one earcon per crossing, not per sample */
    }
    s_bound = which;
#if CONFIG_MUSE_FEEDBACK
    muse_feedback_emit(which > 0 ? MUSE_FB_BOUND_TOP : MUSE_FB_BOUND_BOTTOM);
#endif
}

/* ---- immediate apply (RAM only; the debounce owns the NVS write) ---- */

static void sync_widgets(void)
{
    if (!s_bar) {
        return;
    }
    s_updating = true;
    int vol = s_pending_vol >= 0 ? s_pending_vol : muse_settings_volume();
    lv_slider_set_value(s_vol_slider, vol, LV_ANIM_OFF);
    lv_label_set_text_fmt(s_vol_label, "%d%%", vol);
    int bright = s_pending_bright >= 0 ? s_pending_bright : muse_settings_brightness();
    lv_slider_set_value(s_bright_slider, bright, LV_ANIM_OFF);
    lv_label_set_text_fmt(s_bright_label, "%d%%", bright);
    if (vol > 0) s_last_audible = vol;
    if (vol && muse_settings_speaker_on()) {
        lv_obj_remove_state(s_mute_sw, LV_STATE_CHECKED);
    } else {
        lv_obj_add_state(s_mute_sw, LV_STATE_CHECKED);
    }
#if CONFIG_MUSE_FEEDBACK
    if (s_dnd_sw) {
        if (muse_feedback_dnd()) {
            lv_obj_add_state(s_dnd_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_dnd_sw, LV_STATE_CHECKED);
        }
    }
#endif
    refresh_titles();
    s_updating = false;
}

static void vol_apply(int v)
{
    s_vol_now = v;
    muse_audio_set_volume(v);            /* codec now; NVS only at the commit */
    muse_ui_show_volume_hint(v);
    bool on = muse_settings_speaker_on();
    if (v == 0 && on) {
        muse_settings_set_speaker_on(false);   /* 0 mutes: replies shown, not played */
    } else if (v > 0 && !on) {
        muse_settings_set_speaker_on(true);
    }
    s_pending_vol = v;
    s_adjust_us = esp_timer_get_time();
    sync_widgets();
}

static void bright_apply(int v)
{
    int floor = muse_settings_brightness_min();   /* readable floor, C-09 (待标定) */
    if (v < floor) v = floor;
    if (v > 100) v = 100;
    muse_ui_preview_brightness(v);       /* panel now; NVS only at the commit */
    s_pending_bright = v;
    s_adjust_us = esp_timer_get_time();
    sync_widgets();
}

static void commit_pending(const char *why)
{
    if (s_pending_vol >= 0) {
        if (muse_settings_volume() != s_pending_vol) {
            muse_settings_set_volume(s_pending_vol);   /* existing save_u8("volume") path */
        }
        ESP_LOGI(TAG, "volume %d%% saved (%s)", s_pending_vol, why);
        s_pending_vol = -1;
    }
    if (s_pending_bright >= 0) {
        muse_display_fsm_set_brightness(s_pending_bright);   /* T8 seam: clamp + save_u8("bright") */
        muse_ui_preview_brightness(-1);                      /* the saved level is the panel's own now */
        ESP_LOGI(TAG, "brightness %d%% saved (%s)", s_pending_bright, why);
        s_pending_bright = -1;
    }
}

/* ---- bar show / hide (LVGL task) ---- */

static void bar_show(void)
{
    if (!s_bar || atomic_load(&s_open)) {
        return;
    }
    s_silent = muse_settings_product_u8("silent", 0);
    sync_widgets();
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    atomic_store(&s_open, true);
}

static void bar_hide(const char *why)
{
    if (!s_bar || !atomic_load(&s_open)) {
        return;
    }
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    atomic_store(&s_open, false);
    s_track = TRK_NONE;
    commit_pending(why);   /* the adjustment session ended: flush now */
}

bool muse_control_ui_shown(void)
{
    return atomic_load(&s_open);
}

static void lvgl_cmd(const char *arg)
{
    if (!strcmp(arg, "close")) {
        bar_hide("key exit");
    }
}

void muse_control_ui_close(void)
{
    muse_ui_run_in_lvgl(lvgl_cmd, "close");
}

bool muse_control_ui_owns_volume(void)
{
    return atomic_load(&s_attached);
}

/* ---- widget events ---- */

static void on_vol_slider(lv_event_t *e)
{
    (void)e;
    if (s_updating) {
        return;
    }
    int raw = lv_slider_get_value(s_vol_slider);
    int v = vol_clamp(raw);
    vol_apply(v);
    if (raw >= 100 || (v == VOL_MAX_PCT && raw > v)) {
        bound_hit(1);
    } else if (raw <= 0) {
        bound_hit(-1);
    } else {
        s_bound = 0;
    }
    s_updating = true;
    lv_slider_set_value(s_vol_slider, v, LV_ANIM_OFF);   /* the knob shows the applied step */
    s_updating = false;
}

static void on_bright_slider(lv_event_t *e)
{
    (void)e;
    if (s_updating) {
        return;
    }
    int v = lv_slider_get_value(s_bright_slider);
    bright_apply(v);
    if (v >= 100) {
        bound_hit(1);
    } else if (v <= muse_settings_brightness_min()) {
        bound_hit(-1);
    } else {
        s_bound = 0;
    }
}

static void on_mute_sw(lv_event_t *e)
{
    (void)e;
    if (s_updating) {
        return;
    }
    bool mute = lv_obj_has_state(s_mute_sw, LV_STATE_CHECKED);
    if (!mute && (s_pending_vol >= 0 ? s_pending_vol : muse_settings_volume()) == 0) {
        vol_apply(s_last_audible ? s_last_audible : VOL_MIN_PCT);
    } else {
        muse_settings_set_speaker_on(!mute);
    }
    sync_widgets();
}

#if CONFIG_MUSE_FEEDBACK
static void on_dnd_sw(lv_event_t *e)
{
    (void)e;
    if (s_updating) {
        return;
    }
    bool enabled = lv_obj_has_state(s_dnd_sw, LV_STATE_CHECKED);
    muse_feedback_set_dnd(enabled);
    muse_settings_set_product_u8("dnd", enabled);
    sync_widgets();
}
#endif

static void on_settings_btn(lv_event_t *e)
{
    (void)e;
    bar_hide("settings entry");
#if CONFIG_MUSE_SETTINGS_PRODUCT
    muse_settings_product_show();   /* the nine product groups (P1-T10) */
#else
    muse_ui_goto("settings");
#endif
}

/* ---- bar construction (LVGL task, at attach; hidden until pulled down) ---- */

static lv_obj_t *card(int x, int y, int w, int h, lv_event_cb_t cb)
{
    lv_obj_t *o = lv_obj_create(s_bar);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y - (s_h - s_bar_h));
    lv_obj_set_style_radius(o, LV_MIN(24, h / 2), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(MUSE_UI_COL_CARD), 0);
    if (cb) {
        lv_obj_set_style_bg_color(o, lv_color_hex(MUSE_UI_COL_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(o, lv_color_hex(MUSE_UI_COL_SELECTED), LV_STATE_CHECKED);
        if (cb != on_settings_btn) lv_obj_add_flag(o, LV_OBJ_FLAG_CHECKABLE);
        lv_obj_add_event_cb(o, cb, cb == on_settings_btn ? LV_EVENT_SHORT_CLICKED : LV_EVENT_VALUE_CHANGED, NULL);
    } else {
        lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    }
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, lv_align_t align, int x, int y, uint32_t color)
{
    lv_obj_t *o = lv_label_create(parent);
    lv_obj_set_style_text_font(o, muse_ui_font(MUSE_UI_FONT_BODY), 0);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_label_set_text(o, "");
    lv_obj_align(o, align, x, y);
    return o;
}

static lv_obj_t *slider_new(bool bright, lv_obj_t **title, lv_obj_t **value, lv_event_cb_t cb)
{
    bool r = muse_board->round;
    int margin = r ? 46 : 20, inset = r ? 26 : 32;
    int y = bright ? (r ? 49 : 48) : (r ? 123 : 160);
    lv_obj_t *row = card(margin, y, s_w - margin * 2, r ? 68 : 100, NULL);
    int ty = r ? -13 : -18;
    lv_obj_t *icon = label(row, LV_ALIGN_LEFT_MID, r ? 26 : 28, ty, bright ? 0xFFCC72 : 0xC1AEFF);
    lv_label_set_text(icon, bright ? LV_SYMBOL_EYE_OPEN : LV_SYMBOL_VOLUME_MAX);
    *title = label(row, LV_ALIGN_LEFT_MID, 56, ty, MUSE_UI_COL_TEXT);
    *value = label(row, LV_ALIGN_RIGHT_MID, r ? -28 : -30, ty, MUSE_UI_COL_DIM);
    lv_obj_t *sl = lv_slider_create(row);
    lv_slider_set_range(sl, bright ? muse_settings_brightness_min() : 0, 100);
    lv_obj_set_size(sl, s_w - 2 * (margin + inset), 10);
    lv_obj_set_ext_click_area(sl, 19);
    lv_obj_align(sl, LV_ALIGN_CENTER, 0, r ? 12 : 20);
    lv_obj_set_style_bg_color(sl, lv_color_hex(MUSE_UI_COL_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(MUSE_UI_COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 7, LV_PART_KNOB);
    lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sl;
}

static void refresh_titles(void)
{
    lv_label_set_text(s_bright_title, muse_lang_menu("Brightness"));
    lv_label_set_text(s_vol_title, muse_lang_menu(muse_board->round ? "Volume" : "Reply volume"));
    lv_label_set_text_fmt(s_settings_title, LV_SYMBOL_SETTINGS "  %s  " LV_SYMBOL_RIGHT, muse_lang_menu("Settings"));
    bool mute = lv_obj_has_state(s_mute_sw, LV_STATE_CHECKED);
    /* This switch mutes the speaker (speaker_on); the settings Silent row is
     * a different state (mute all). Name them apart so the two "静音" controls
     * don't read as one (the IA review). Labels only — the state logic stays. */
    const char *text = muse_lang_is_zh() ? "扬声器静音" : "Speaker mute";
#if CONFIG_MUSE_FEEDBACK
    if (s_silent) text = muse_lang_menu("Silent");
    lv_label_set_text_fmt(lv_obj_get_child(s_dnd_sw, 0), "%s%s",
                          muse_feedback_dnd() ? LV_SYMBOL_OK "  " : "", muse_lang_is_zh() ? "勿扰" : "DND");
#endif
    lv_label_set_text_fmt(lv_obj_get_child(s_mute_sw, 0), "%s%s", mute ? LV_SYMBOL_OK "  " : "", text);
}

static void bar_build(void)
{
    bool r = muse_board->round;
    s_bar = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_bar);
    lv_obj_set_size(s_bar, s_w, s_bar_h);
    lv_obj_align(s_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    s_bright_slider = slider_new(true, &s_bright_title, &s_bright_label, on_bright_slider);
    s_vol_slider = slider_new(false, &s_vol_title, &s_vol_label, on_vol_slider);
    int w = r ? 126 : (s_w - 52) / 2, y = r ? 197 : 274, h = r ? 56 : 88;
    int left = (s_w - w) / 2;
#if CONFIG_MUSE_FEEDBACK
    left = r ? 51 : 20;
    s_dnd_sw = card(s_w - left - w, y, w, h, on_dnd_sw);
    label(s_dnd_sw, LV_ALIGN_CENTER, 0, 0, MUSE_UI_COL_TEXT);
#endif
    s_mute_sw = card(left, y, w, h, on_mute_sw);
    label(s_mute_sw, LV_ALIGN_CENTER, 0, 0, MUSE_UI_COL_TEXT);
    int x = r ? 82 : 20;
    lv_obj_t *btn = card(x, r ? 259 : 373, s_w - 2 * x, r ? 52 : 76, on_settings_btn);
    s_settings_title = label(btn, LV_ALIGN_CENTER, 0, 0, MUSE_UI_COL_ACCENT);
}

/* ---- gesture observation (LVGL task, indev events; passive: widgets keep
 * their own presses, the recognizers only classify the drag) ---- */

static bool gesture_ok(void)
{
    if (!muse_board || !muse_board->touch || muse_state_asleep() || muse_ui_dark() ||
        !muse_ui_face_active() || muse_ui_card_shown() || muse_menu_is_open() ||
        muse_settings_product_shown()) {   /* settings owns the screen (P1-T10) */
        return false;
    }
#if CONFIG_MUSE_VIDEO
    if (muse_video_is_open()) {
        return false;
    }
#endif
    return true;
}

static bool in_edge_band(int x)
{
    return x < EDGE_BAND_PX || x >= s_w - EDGE_BAND_PX;
}

static void on_indev(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t p;
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
        code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST &&
        code != LV_EVENT_LONG_PRESSED) {
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_track = TRK_NONE;   /* pending values stay on the debounce */
        s_bound = 0;
        return;
    }
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        s_track = TRK_NONE;
        s_x0 = p.x;
        s_y0 = p.y;
        if (!gesture_ok()) {
            return;
        }
        if (atomic_load(&s_open)) {
            if (lv_indev_get_active_obj() == s_bar) s_track = TRK_BACK;
            return;
        }
        if (p.y < EDGE_BAND_PX) {
            s_track = TRK_PULLDOWN;
        } else if (muse_state_mode(NULL) == MUSE_MODE_SPEAKING && in_edge_band(p.x)) {
            int origin = s_pending_vol >= 0 ? s_pending_vol : muse_settings_volume();
            muse_volume_swipe_begin(&s_vswipe, p.x, p.y, s_h, origin);
            s_track = TRK_VOLUME;
        }
        return;
    }

    if (code == LV_EVENT_LONG_PRESSED) {
        /* A stationary hold belongs to push-to-talk, not to a drag. */
        if (s_track == TRK_VOLUME && !s_vswipe.claimed) {
            s_track = TRK_NONE;
        } else if (s_track == TRK_PULLDOWN || s_track == TRK_BACK) {
            s_track = TRK_NONE;
        }
        return;
    }

    /* PRESSING */
    int dx = p.x - s_x0, dy = p.y - s_y0;
    switch (s_track) {
    case TRK_PULLDOWN:
        if (dy > OPEN_TRAVEL_PX && dy > (dx < 0 ? -dx : dx)) {
            bar_show();
            s_track = TRK_NONE;   /* the rest of this touch is the bar's */
        }
        break;
    case TRK_VOLUME:
        if (muse_state_mode(NULL) != MUSE_MODE_SPEAKING) {
            s_track = TRK_NONE;   /* playback ended mid-drag: keep what was applied */
            break;
        }
        if (muse_volume_swipe_move(&s_vswipe, p.x, p.y)) {
            int raw = s_vswipe.value;
            int v = vol_clamp(raw);
            if (v != s_vol_now) {
                vol_apply(v);
            }
            if (raw >= 100 || (v == VOL_MAX_PCT && raw > v)) {
                bound_hit(1);
            } else if (raw <= 0) {
                bound_hit(-1);
            } else {
                s_bound = 0;
            }
        } else if (!s_vswipe.tracking) {
            s_track = TRK_NONE;   /* horizontal intent: the whole touch is not a volume drag */
        }
        break;
    case TRK_BACK: {
        int inward = s_x0 < s_w / 2 ? dx : -dx;
        if (-dy > BACK_TRAVEL_PX && -dy > LV_ABS(dx)) {
            bar_hide("swipe up");
        } else if (in_edge_band(s_x0) && inward > BACK_TRAVEL_PX && inward > LV_ABS(dy)) {
            bar_hide("inward swipe");
        }
        break;
    }
    default:
        break;
    }
}

/* ---- debounce + auto-close (LVGL task timer; no new task, §9.1) ---- */

static void tick(lv_timer_t *t)
{
    (void)t;
    bool dark = muse_state_asleep() || muse_ui_dark();
    if (atomic_load(&s_open)) {
        muse_mode_t mode = muse_state_mode(NULL);
        if (dark || !muse_ui_face_active() || muse_ui_card_shown() ||
            mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_THINKING) {
            bar_hide("auto");   /* talk started / a card took the screen / sleep */
        }
    }
    if (s_pending_vol >= 0 || s_pending_bright >= 0) {
        /* Pre-sleep flush: leaving L2 (HOLD/OFF) commits while timers still
         * run; the idle debounce covers the awake case. */
        bool leaving = dark || muse_display_fsm_state() != MUSE_DISPLAY_L2_RENDER;
        if (leaving || esp_timer_get_time() - s_adjust_us >= (int64_t)NVS_IDLE_MS * 1000) {
            commit_pending(leaving ? "pre-sleep flush" : "idle");
        }
    }
}

/* ---- attach (the muse_ui_start registration seam) ---- */

void muse_control_ui_attach(lv_indev_t *indev)
{
    if (!muse_board || !muse_board->touch || !indev) {
        ESP_LOGI(TAG, "no touch panel: control bar off (baseline drag keeps charge)");
        return;
    }
    s_w = muse_board->width;
    s_h = muse_board->height;
    s_bar_h = s_h - (muse_board->round ? 44 : 38);
    bar_build();
    lv_indev_add_event_cb(indev, on_indev, LV_EVENT_ALL, NULL);
    lv_timer_create(tick, TICK_MS, NULL);
#if CONFIG_MUSE_KEY_ROLES
    /* SPEC §5.4 "settings/control bar" row: a short press with the bar open
     * closes it and goes home (the input task calls close, LVGL runs it). */
    muse_key_roles_set_control_overlay(muse_control_ui_shown, muse_control_ui_close);
#endif
    atomic_store(&s_attached, true);
    ESP_LOGI(TAG, "control bar on: edge %dpx, vol %d..%d%% step %d, NVS idle %dms (待标定)",
             EDGE_BAND_PX, VOL_MIN_PCT, VOL_MAX_PCT, VOL_STEP_PCT, NVS_IDLE_MS);
}