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

/* Keep LVGL interactive until muse_input owns panel sleep. Dimming is
 * temporary; only the user's brightness setting persists across wakes. */

#include "muse_display_fsm.h"

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

#include "muse_board.h"
#include "muse_link.h"
#include "muse_lang.h"
#include "muse_settings.h"
#include "muse_settings_product.h"
#include "muse_state.h"
#include "muse_avatar_motion.h"
#include "muse_ui.h"
#if CONFIG_MUSE_KEY_ROLES
#include "muse_key_roles.h"
#endif
#if CONFIG_MUSE_FEEDBACK
#include "muse_feedback.h"
#endif

static const char *TAG = "muse_disp";

#define FSM_TICK_MS          100   /* idle policy poll period */
#define FSM_BRIGHT_DEFAULT   70    /* factory default, SPEC §6.2 (216 AMOLED, user-decided) */
#define DIM_LEAD_S           10
#define ALWAYS_ON_DIM_S      20
#define DIM_FACTOR_PCT       50    /* idle dim to this fraction of the user level (待标定) */
#define STATIC_DIM_FACTOR_PCT 30   /* a still avatar (no clip playing) dims harder: pixel-shift
                                    * barely moves a large white area, so current reduction is
                                    * the real burn-in guard (待标定) */
#define SHIFT_PX             2     /* pixel-shift amplitude (SPEC proposal 1-2px, 待标定) */
#define SHIFT_PERIOD_S       180   /* pixel-shift period (SPEC proposal few min, 待标定) */

#define SHIFT_PERIOD_US ((int64_t)SHIFT_PERIOD_S * 1000000)

static TaskHandle_t s_task;
static atomic_int s_state = MUSE_DISPLAY_L2_RENDER;
static atomic_bool s_raise_req;        /* explicit upgrade requested (user action) */
static bool s_dimmed;                  /* L2 idle dim active (temporary preview) */
static bool s_flash_registered;
static int64_t s_last_shift_us;
static int s_shift_idx;
static int s_shift_dx, s_shift_dy;     /* pending shift, read on the LVGL task */
static int s_preview_pct;              /* pending dim level, read on the LVGL task */
static int s_presleep_ms;              /* wake-hint lifetime, read on the LVGL task */

/* ---- LVGL-task commands (queued via muse_ui_run_in_lvgl) ---- */

/* Whole-screen pixel shift: the static UI (status bar / avatar / clock) moves
 * with the picture; dynamic content already moves, so shifting it is harmless.
 * The 1-2px edge band left behind is the screen background (black on AMOLED =
 * pixels off), which is what burn-in protection wants. */
static void lvgl_cmd(const char *arg)
{
    if (strcmp(arg, "shift") == 0) {
        lv_obj_t *scr = lv_screen_active();
        if (scr) {
            lv_obj_set_style_translate_x(scr, s_shift_dx, 0);
            lv_obj_set_style_translate_y(scr, s_shift_dy, 0);
            lv_obj_invalidate(scr);
        }
    } else if (strcmp(arg, "dim") == 0) {
        muse_ui_preview_brightness(s_preview_pct);   /* temporary override, not persisted */
    } else if (strcmp(arg, "undim") == 0) {
        muse_ui_preview_brightness(-1);              /* back to the person's setting */
    } else if (strcmp(arg, "presleep") == 0) {
        /* Wake affordance: the caption says which key wakes, over the dim
         * lead (never an owned caption, never delaying sleep). */
        if (!muse_state_caption_is_owned()) {
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_216
            const char *text = muse_lang_is_zh() ? "按 KEY3 唤醒" : "KEY3 wakes";
#elif CONFIG_MUSE_BOARD_AIDOL_P4
            const char *text = muse_lang_is_zh() ? "按 BOOT 唤醒" : "BOOT wakes";
#else
            const char *text = muse_lang_is_zh() ? "按说话键唤醒" : "Talk key wakes";
#endif
            muse_state_set_hint_for(text, (uint32_t)s_presleep_ms);
        }
    }
}

static bool queue_lvgl(const char *cmd)
{
    return muse_ui_run_in_lvgl(lvgl_cmd, cmd);
}

static void advance_shift(void)
{
    static const int8_t ox[4] = { 0, 1, 1, 0 };
    static const int8_t oy[4] = { 0, 0, 1, 1 };
    s_shift_idx = (s_shift_idx + 1) & 3;
    s_shift_dx = ox[s_shift_idx] * SHIFT_PX;
    s_shift_dy = oy[s_shift_idx] * SHIFT_PX;
}

/* ---- flash-frame actuator (the feedback engine's seam, screen off only) ---- */

#if CONFIG_MUSE_FEEDBACK
/* A brief low-brightness frame on the dark panel: the AMOLED self-holds its
 * last frame across SLPIN, so SLPOUT at low brightness shows it without a
 * re-render, then back to sleep. Never a full light-up, never an FSM upgrade.
 * Capability-gated at registration; the engine raises the panel fault (FR-09)
 * when no actuator can serve a needed flash. */
static void fsm_flash(int ms, int pct)
{
    const muse_board_t *b = muse_board;
    if (!b || !b->set_brightness || !b->panel_sleep || !muse_state_asleep()) {
        return;
    }
    b->panel_sleep(false);
    b->set_brightness(pct);
    vTaskDelay(pdMS_TO_TICKS(ms));
    /* A user wake during the flash owns the panel now: don't put it back to
     * sleep or leave it at brightness 0 (narrows the flash/wake race; the
     * wake's own SLPOUT may still interleave, self-healing at the next cycle). */
    if (!muse_state_asleep()) {
        b->set_brightness(muse_settings_brightness());
        return;
    }
    b->set_brightness(0);
    b->panel_sleep(true);
}
#endif

/* ---- explicit upgrade ---- */

static void idle_single_raise(void)
{
    muse_display_fsm_raise();
}

void muse_display_fsm_raise(void)
{
    muse_state_poke();   /* a user action: reset the idle timer */
    atomic_store(&s_raise_req, true);
}

muse_display_state_t muse_display_fsm_state(void)
{
    return (muse_display_state_t)atomic_load(&s_state);
}

void muse_display_fsm_set_brightness(int pct)
{
    muse_settings_set_brightness(pct);   /* applies now (UI next frame) + persists NVS */
}

int muse_display_fsm_brightness(void)
{
    return muse_settings_brightness();
}

/* ---- the ladder ---- */

static int dim_pct(void)
{
    int user = muse_settings_brightness();
    /* A still avatar (no clip worker running: a static account avatar, motion
     * off, or shed) holds the same pixels, so dim it harder than an animated
     * one. Pixel-shift only rotates a 2px edge band, not a large white field. */
    int factor = muse_avatar_motion_playing() ? DIM_FACTOR_PCT : STATIC_DIM_FACTOR_PCT;
    int dim = user * factor / 100;
    int floor = muse_settings_brightness_min();
    return dim < floor ? floor : dim;
}

static void fsm_tick(int64_t now)
{
    const muse_board_t *b = muse_board;
    if (!b || muse_state_mode(NULL) == MUSE_MODE_BOOT) {
        return;   /* board/UI not up yet */
    }

#if CONFIG_MUSE_FEEDBACK
    if (!s_flash_registered && b->set_brightness && b->panel_sleep) {
        muse_feedback_set_flash(fsm_flash);   /* answers for itself only when capable */
        s_flash_registered = true;
    }
#endif

    bool oled = b->oled;
    muse_mode_t mode = muse_state_mode(NULL);
    bool own_turn = muse_state_own_turn();
    bool face = muse_ui_face_active();
    bool card = muse_ui_card_shown();
    float idle = muse_state_idle_secs();
    int sleep_s = muse_settings_sleep_s();
    bool raise = atomic_exchange(&s_raise_req, false);

    bool asleep = muse_state_asleep();
    bool woke = atomic_load(&s_state) == MUSE_DISPLAY_L0_OFF && !asleep;
    muse_link_state_t link = muse_link_state();
    bool setup = link == MUSE_LINK_UNPAIRED || link == MUSE_LINK_PAIRING || link == MUSE_LINK_CONFIRM;
    if (woke && !setup && !raise && muse_settings_product_default_depth() == 2) {
        muse_state_set_asleep(true);
        return;
    }
    atomic_store(&s_state, asleep ? MUSE_DISPLAY_L0_OFF : MUSE_DISPLAY_L2_RENDER);

    /* Short timeouts still get at least half their interval at full brightness. */
    int lead = sleep_s / 2 < DIM_LEAD_S ? sleep_s / 2 : DIM_LEAD_S;
    int dim_after = sleep_s ? sleep_s - lead : ALWAYS_ON_DIM_S;
    bool idle_ok = !asleep && !setup && !own_turn && !raise && !woke &&
                   mode == MUSE_MODE_IDLE && face && !card;
    bool idle_face = oled && idle_ok;
    bool dim = idle_face && idle >= dim_after;
    if (dim != s_dimmed) {
        if (dim) s_preview_pct = dim_pct();
        if (queue_lvgl(dim ? "dim" : "undim")) s_dimmed = dim;
    }
    if (idle_face && now - s_last_shift_us >= SHIFT_PERIOD_US) {
        advance_shift();
        if (queue_lvgl("shift")) s_last_shift_us = now;
    }
    /* Wake affordance on both panel kinds: OLED shows it over the dim, LCD
     * (no dim phase) over the same lead window before sleep. Once a stretch. */
    static bool s_hint_shown;
    bool hint_due = idle_ok && sleep_s > 0 && idle >= dim_after;
    if (!hint_due) {
        s_hint_shown = false;
    } else if (!s_hint_shown) {
        s_presleep_ms = lead * 1000;
        if (queue_lvgl("presleep")) s_hint_shown = true;
    }
}

static void fsm_task(void *arg)
{
    (void)arg;
    s_last_shift_us = esp_timer_get_time();
    for (;;) {
        fsm_tick(esp_timer_get_time());
        vTaskDelay(pdMS_TO_TICKS(FSM_TICK_MS));
    }
}

void muse_display_fsm_init(void)
{
    /* Factory brightness default before muse_settings_init (inside
     * muse_app_run): a unit that never chose one starts at 70 (SPEC §6.2);
     * NVS "bright" overrides once the person adjusts. The 216 overlay enables
     * this module; an LCD board's overlay presets its own. */
    muse_settings_set_brightness_default(FSM_BRIGHT_DEFAULT);

#if CONFIG_MUSE_KEY_ROLES
    muse_key_roles_set_idle_single(idle_single_raise);   /* idle single -> L2 */
#endif

    /* Internal stack: the task reaches the NVS write path (set_brightness) and
     * the board's panel hooks; never PSRAM (flash-write path stays internal). */
    BaseType_t ok = xTaskCreate(fsm_task, "muse_disp", 5120, NULL, 2, &s_task);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "FSM task unavailable: display auto-management off");
        return;
    }
    ESP_LOGI(TAG, "display FSM: dim lead %ds, shift %dpx/%ds, default %d%%",
             DIM_LEAD_S, SHIFT_PX, SHIFT_PERIOD_S, FSM_BRIGHT_DEFAULT);
}
