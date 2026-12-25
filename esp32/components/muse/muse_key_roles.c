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

/*
 * Product key roles + semantic dispatch (SPEC §5.4, PRD §5.2/§5.4).
 *
 * Runs on the input task, every poll, before the built-in gestures
 * (muse_input_set_edge_filter). Edges it consumes never reach the built-in
 * aux/talk/power paths; edges it passes keep the upstream PTT contract
 * (muse_voice.c HOLD_MS: a press held 250 ms talks, a tap does not).
 *
 * Roles: MAIN = talk key (216 KEY3 / AIDOL mode key), AUX = 216 BOOT,
 * POWER = 216 PWR (exit talk only; hardware long-press off stays in the PMU).
 * A single-key board multiplexes MAIN by state: unprovisioned, a 1.5 s hold
 * enters provisioning instead of talking.
 *
 * Thresholds marked 待标定 are SPEC proposals, not measured numbers.
 */

#include "muse_key_roles.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "muse_board.h"
#include "muse_ble.h"
#include "muse_chat.h"
#include "muse_input.h"
#include "muse_link.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_settings_product.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_REALTIME_VOICE
#include "muse_voice_call.h"
#endif

static const char *TAG = "muse_keys";

#define HOLD_MS 250        /* muse_voice.c HOLD_MS: shorter is a tap, not speech */
#define DOUBLE_MS 300      /* double-click window, SPEC §5.4 proposal (待标定) */
#define AUX_LONG_MS 1500   /* 216 BOOT screen-on hold: settings (PRD §5.2) */
#define VOL_HOLD_MS 600    /* B1 screen-off BOOT hold: volume window (待标定) */
#define VOL_IDLE_MS 3000   /* volume window: no action this long exits (待标定) */
#define VOL_STEP_PCT 6     /* B1: KEY3 single +6%, double -6% */

/* The state a gesture dispatches against (SPEC §5.4 rows). */
typedef enum {
    ST_PROVISIONING,   /* link pairing/confirm: the built-in confirm path owns the keys */
    ST_ASLEEP,         /* screen off (light sleep); phase-2 journey, seam kept */
    ST_SETTINGS,       /* settings/control UI on screen */
    ST_IDLE,
    ST_LISTENING,
    ST_THINKING,
    ST_SPEAKING,
    ST_OTHER,          /* boot, error, off: pass through */
} role_state_t;

static bool s_single_key;
static muse_key_roles_hooks_t s_hooks_copy;   /* merged seams; s_hooks points here once set */
static const muse_key_roles_hooks_t *s_hooks;
static void (*s_idle_single)(void);   /* P1-T8 L2 seam, set on its own (no clobber of the replay hooks) */
static bool (*s_overlay_shown)(void); /* P1-T9 control bar: reads as ST_SETTINGS while up */
static void (*s_overlay_close)(void);

/* §4.1 G5 timepoints: written by the input task (press/confirm) and the
 * voice task (note_timepoint); a spinlock keeps the 64-bit fields whole. */
static portMUX_TYPE s_log_lock = portMUX_INITIALIZER_UNLOCKED;
static muse_key_press_log_t s_press_log;   /* the gesture on now */
static muse_key_press_log_t s_last_press;  /* the latest press, for readers */

static role_state_t state_now(void)
{
    muse_link_state_t link = muse_link_state();
    if (link == MUSE_LINK_PAIRING || link == MUSE_LINK_CONFIRM) {
        return ST_PROVISIONING;
    }
    if (muse_state_asleep()) {
        return ST_ASLEEP;
    }
    muse_mode_t mode = muse_state_mode(NULL);
    if (mode == MUSE_MODE_BOOT || mode == MUSE_MODE_ERROR || mode == MUSE_MODE_OFF) {
        return ST_OTHER;
    }
    /* One surface authority (muse_ui_surface): the overlays do not change the
     * active tile, so the face flag alone misread settings as idle. */
    switch (muse_ui_surface()) {
    case MUSE_UI_PASSCODE:
        return ST_OTHER;   /* the passcode owns the keys */
    case MUSE_UI_SETTINGS:
    case MUSE_UI_CONTROL:
    case MUSE_UI_STATUS:
    case MUSE_UI_MENU:
        return ST_SETTINGS;
    case MUSE_UI_PROVISIONING:
    case MUSE_UI_FACE:
    default:
        break;   /* the pairing overlay is the unprovisioned idle face: the mode contract below owns it */
    }
    switch (mode) {
    case MUSE_MODE_LISTENING: return ST_LISTENING;
    case MUSE_MODE_THINKING:  return ST_THINKING;
    case MUSE_MODE_SPEAKING:  return ST_SPEAKING;
    default:                  return ST_IDLE;
    }
}

static bool unprovisioned(void)
{
    char ssid[MUSE_SSID_MAX + 1], pass[MUSE_PASS_MAX + 1];
    muse_settings_wifi(ssid, pass);
    return !ssid[0];
}

/* A settings-class overlay that owns the key gesture: the control bar or the
 * product settings. The Status tile reads as ST_SETTINGS too but has no
 * overlay to close, so it keeps the built-in path. */
static void goto_page(const char *page);   /* defined below; the overlay close posts to it */
static bool settings_overlay_shown(void)
{
    return (s_overlay_shown && s_overlay_shown()) || muse_settings_product_shown();
}

/* Close whichever settings-class overlay is up and return to the face. Posts
 * to the LVGL task; safe from the input task. */
static void close_overlay_to_face(void)
{
    if (s_overlay_shown && s_overlay_shown() && s_overlay_close) {
        s_overlay_close();
    }
    if (muse_settings_product_shown()) {
        muse_settings_product_close();
    }
    goto_page("face");
}

/* ---- dispatch actions (public APIs only; LVGL work on the LVGL task) ---- */

static void goto_lvgl(const char *page)
{
    muse_ui_goto(page);
}

static void goto_page(const char *page)
{
    if (!muse_ui_run_in_lvgl(goto_lvgl, page)) {
        ESP_LOGW(TAG, "goto %s: LVGL busy, dropped", page);
    }
}

static void wake(const char *why)
{
    muse_input_wake(why);
    if (!muse_wifi_connected()) {
        muse_wifi_apply();   /* as the built-in wake: don't sit out the backoff */
    }
}

static void enter_provisioning(void)
{
    ESP_LOGI(TAG, "provisioning: phone setup on");
    muse_ble_phone_setup(true);
    /* On-screen confirmation, mirroring the built-in path: the user must see
     * that setup opened and the name to pair with (UX review P2). A plain
     * caption, not an owned one: the pairing overlay shows the name too, and
     * an owned caption claimed the standby line and suppressed that overlay,
     * leaking the unprovisioned main face (double name, avatar overlap). */
    muse_ble_status_t b;
    muse_ble_status(&b);
    if (b.name[0]) {
        muse_state_set_caption("Phone setup: %s", b.name);
    } else {
        muse_state_set_caption("Phone setup on");
    }
}

static void toggle_provisioning(void)
{
    bool on = !muse_settings_ble_on();
    ESP_LOGI(TAG, "provisioning: phone setup %s", on ? "on" : "off");
    muse_ble_phone_setup(on);
    muse_ble_status_t b;
    muse_ble_status(&b);
    if (on && b.name[0]) {
        muse_state_set_caption("Phone setup: %s", b.name);
    } else if (on) {
        muse_state_set_caption("Phone setup on");
    } else {
        muse_state_set_hint("Phone setup off");
    }
}

static void cancel_turn(const char *why)
{
    ESP_LOGI(TAG, "cancel turn (%s)", why);
    muse_chat_turn_cancel();
}

static void replay(const char *why)
{
    if (s_hooks && s_hooks->replay && s_hooks->replay()) {
        ESP_LOGI(TAG, "replay (%s)", why);
    } else {
        /* P1-T7 owns the cache; until it registers, replay is honestly absent. */
        ESP_LOGI(TAG, "replay (%s): no replay seam/cache yet", why);
    }
}

static void idle_single(void)
{
#if CONFIG_MUSE_REALTIME_VOICE
    /* Mode A: the idle tap belongs to the realtime call the voice loop starts
     * (the mode gate makes call_ready false in Mode B), not the L2 raise. */
    if (muse_voice_call_ready()) return;
#endif
    if (s_idle_single) {
        s_idle_single();   /* P1-T8 display FSM: raise L2 (dedicated seam) */
    } else if (s_hooks && s_hooks->idle_single) {
        s_hooks->idle_single();   /* P1-T8: raise L2 */
    } else {
        ESP_LOGI(TAG, "idle single: L2 seam not registered (P1-T8)");
    }
}

/* ---- MAIN key (talk) ---- */

static struct {
    bool down;             /* a press is on (consumed or passed) */
    int64_t press_us;
    bool consumed;         /* the press was withheld from the built-in path */
    bool hold_sent;        /* held HOLD_MS: the talk gesture is confirmed */
    bool double_second;    /* this press is a double's second click */
    role_state_t press_state;
    bool paused;           /* playback paused by the first click, window running */
    bool tap_pending;      /* a tap's double window is running */
    int64_t tap_release_us;
    role_state_t tap_state;
    bool prov_fired;       /* single-key: the hold entered provisioning */
} s_main;

static void main_log_press(int64_t now)
{
    portENTER_CRITICAL(&s_log_lock);
    memset(&s_press_log, 0, sizeof(s_press_log));
    s_press_log.press_us = now;
    s_last_press = s_press_log;
    portEXIT_CRITICAL(&s_log_lock);
}

static void main_log_confirm(int64_t now)
{
    portENTER_CRITICAL(&s_log_lock);
    s_press_log.confirm_us = now;
    s_last_press = s_press_log;
    portEXIT_CRITICAL(&s_log_lock);
    ESP_LOGI(TAG, "hold confirmed: %lld ms after press (ready feedback is not mic open)",
             (now - s_press_log.press_us) / 1000);
}

static void main_tap_start(int64_t now, role_state_t st)
{
    s_main.tap_pending = true;
    s_main.tap_release_us = now;
    s_main.tap_state = st;
}

/* A double's second click arrived within the window: dispatch by the state
 * the first click saw (SPEC §5.4). */
static void main_double(void)
{
    s_main.tap_pending = false;
    switch (s_main.tap_state) {
    case ST_IDLE:
        if (unprovisioned()) {
            enter_provisioning();   /* re-provision when unprovisioned */
        } else {
            replay("idle double");
        }
        break;
    case ST_ASLEEP:
        replay("wake double");   /* first click woke; second replays (2026-12-21) */
        break;
    case ST_SPEAKING:
        s_main.paused = false;
        replay("playback double");
        break;
    default:
        break;   /* thinking/settings: single == double, already dispatched */
    }
}

/* The double window ran out with no second click: the single semantics. */
static void main_single(void)
{
    s_main.tap_pending = false;
    switch (s_main.tap_state) {
    case ST_IDLE:
        idle_single();
        break;
    case ST_SPEAKING:
        if (s_main.paused) {
            s_main.paused = false;
            if (s_hooks && s_hooks->playback_stop) {
                s_hooks->playback_stop();   /* end the paused reply loop (P1-T7) */
            }
            cancel_turn("playback window expired");
        }
        break;
    default:
        break;   /* asleep: the first click already woke; others: immediate */
    }
}

/* Returns the MAIN edge bits to keep for the built-in path. */
static unsigned main_edges(unsigned ev, int64_t now)
{
    unsigned keep = ev;
    bool press = ev & MUSE_BTN_TALK_PRESS;
    bool release = ev & MUSE_BTN_TALK_RELEASE;

    if (s_main.tap_pending && now - s_main.tap_release_us >= DOUBLE_MS * 1000) {
        main_single();
    }

    if (press) {
        main_log_press(now);
        s_main.down = true;
        s_main.press_us = now;
        s_main.hold_sent = false;
        s_main.consumed = false;
        s_main.prov_fired = false;
        s_main.press_state = state_now();
        if (s_main.tap_pending) {
            /* Second click inside the window: a double, whatever follows. */
            s_main.double_second = true;
            main_double();
            if (s_main.tap_state == ST_SPEAKING || s_main.press_state == ST_SPEAKING) {
                keep &= ~MUSE_BTN_TALK_PRESS;   /* the replay click never reaches the voice loop */
                s_main.consumed = true;
            }
        } else {
            s_main.double_second = false;
            switch (s_main.press_state) {
            case ST_SPEAKING:
                /* First click pauses at once and keeps the cache (SPEC §5.4);
                 * the window then decides replay vs cancel. Without the pause
                 * seam (P1-T7) the press passes: L0 immediate cancel. */
                if (s_hooks && s_hooks->playback_pause && s_hooks->playback_pause()) {
                    keep &= ~MUSE_BTN_TALK_PRESS;
                    s_main.consumed = true;
                    s_main.paused = true;
                    ESP_LOGI(TAG, "playback paused, cache kept (window %d ms)", DOUBLE_MS);
                } else {
                    ESP_LOGI(TAG, "playback click: L0 cancel (no pause seam yet)");
                }
                break;
            case ST_IDLE:
            case ST_ASLEEP:
                if (unprovisioned()) {
                    /* No setup yet: a talk press never starts a turn on either
                     * board (it failed with "Set up Muse first" + mic-ring flash
                     * + buzz, UX review P1). The user stays on the setup face.
                     * Single key: the hold is provisioning, a tap only wakes.
                     * Multi-key (216): provisioning stays on the aux key. */
                    keep &= ~MUSE_BTN_TALK_PRESS;
                    s_main.consumed = true;
                    if (s_main.press_state == ST_ASLEEP) {
                        wake("key");   /* light sleep: wake now, don't wait for release */
                    }
                }
                break;
            case ST_SETTINGS:
                if (settings_overlay_shown()) {
                    keep &= ~MUSE_BTN_TALK_PRESS;   /* the overlay's press never reaches the voice loop */
                    s_main.consumed = true;
                }
                break;
            default:
                break;   /* hold-to-talk, wake, cancel, confirm: upstream owns it */
            }
        }
    }

    /* Still held at HOLD_MS: the talk gesture is confirmed (recorded even
     * when the built-in path owns the press). A consumed playback press held
     * this long is a barge-in hold: hand it to the voice loop now. */
    if (s_main.down && !s_main.hold_sent && now - s_main.press_us >= HOLD_MS * 1000) {
        s_main.hold_sent = true;
        main_log_confirm(now);
        if (s_main.consumed && s_main.press_state == ST_SPEAKING && !s_main.prov_fired) {
            keep |= MUSE_BTN_TALK_PRESS;   /* barge-in: cancel + new turn upstream */
            s_main.consumed = false;
            s_main.paused = false;
            s_main.tap_pending = false;
        }
        if (s_main.consumed && s_main.press_state == ST_SETTINGS) {
            /* Hold in a settings-class overlay: close it to the face, and talk
             * only when provisioned. An unprovisioned hold just returns to the
             * pairing overlay, with no refused-talk buzz/ring (SPEC §5.4). */
            close_overlay_to_face();
            if (!unprovisioned()) {
                keep |= MUSE_BTN_TALK_PRESS;
            }
            s_main.consumed = false;
        }
    }
    /* Single-key provisioning hold (AIDOL): 1.5 s while unprovisioned (awake or
     * just woken by this press). */
    if (s_main.down && s_main.consumed && s_single_key && !s_main.prov_fired &&
        (s_main.press_state == ST_IDLE || s_main.press_state == ST_ASLEEP) &&
        now - s_main.press_us >= AUX_LONG_MS * 1000) {
        s_main.prov_fired = true;
        enter_provisioning();
    }

    if (release) {
        if (s_main.consumed) {
            keep &= ~MUSE_BTN_TALK_RELEASE;
            if (!s_main.hold_sent && !s_main.prov_fired && !s_main.double_second) {
                if (s_main.press_state == ST_SPEAKING && s_main.paused) {
                    main_tap_start(now, ST_SPEAKING);   /* first click: window runs */
                } else if ((s_main.press_state == ST_IDLE || s_main.press_state == ST_ASLEEP) &&
                           s_single_key && unprovisioned()) {
                    wake("key");   /* a tap on the one key only wakes */
                } else if (s_main.press_state == ST_SETTINGS && settings_overlay_shown()) {
                    close_overlay_to_face();   /* short press: close the overlay, back to standby (SPEC §5.4) */
                }
            }
            s_main.consumed = false;
        } else if (!s_main.hold_sent && !s_main.double_second && s_main.down) {
            /* A tap the built-in path saw: classify it for the product table. */
            switch (s_main.press_state) {
            case ST_IDLE:
            case ST_ASLEEP:
                main_tap_start(now, s_main.press_state);
                break;
            case ST_SETTINGS:
                goto_page("face");   /* single == double: back to idle at once */
                break;
            default:
                break;   /* thinking: upstream cancelled on the press already */
            }
        }
        s_main.down = false;
    }
    return keep;
}

/* ---- AUX key (216 BOOT) ---- */

static struct {
    bool down;            /* a consumed press is on */
    int64_t press_us;
    bool fired;           /* the long action ran; the release is nothing */
    bool wake_on_release; /* screen-off short press: wake when let go */
    bool double_second;
    bool tap_pending;
    int64_t tap_release_us;
} s_aux;

/* ---- screen-off volume window (B1, phase-2 wiring: P2-T6 owns the journey) ---- */

static struct {
    bool active;
    int64_t last_action_us;
    bool key_down;
    int64_t key_press_us;
    bool tap_pending;
    int64_t tap_release_us;
} s_vol;

static void vol_window(bool on, int64_t now)
{
    s_vol.active = on;
    s_vol.last_action_us = now;
    s_vol.key_down = false;
    s_vol.tap_pending = false;
    if (on) {
        /* A MAIN gesture on before the window is the window's now, not a talk. */
        s_main.down = false;
        s_main.consumed = false;
        s_main.tap_pending = false;
    }
    ESP_LOGI(TAG, "screen-off volume window %s (phase-2 seam)", on ? "on" : "off");
    if (s_hooks && s_hooks->volume_window) {
        s_hooks->volume_window(on);   /* the short confirmation earcon (P1-T5) */
    }
}

static void vol_step(int delta, int64_t now)
{
    s_vol.last_action_us = now;
    ESP_LOGI(TAG, "volume %+d%% (screen-off window)", delta);
    muse_settings_set_volume_by(delta, MUSE_VOL_BY_DEVICE);
}

/* While the window is on, MAIN and AUX edges are the window's: no wake, no
 * talk. BOOT's release or VOL_IDLE_MS without an action closes it. */
static unsigned volume_window_edges(unsigned ev, int64_t now)
{
    if (s_vol.tap_pending && now - s_vol.tap_release_us >= DOUBLE_MS * 1000) {
        s_vol.tap_pending = false;
        vol_step(VOL_STEP_PCT, now);   /* KEY3 single: +6% */
    }
    if (ev & MUSE_BTN_TALK_PRESS) {
        s_vol.key_down = true;
        s_vol.key_press_us = now;
        s_vol.last_action_us = now;
    }
    if (ev & MUSE_BTN_TALK_RELEASE) {
        if (s_vol.key_down && now - s_vol.key_press_us < HOLD_MS * 1000) {
            if (s_vol.tap_pending) {
                s_vol.tap_pending = false;
                vol_step(-VOL_STEP_PCT, now);   /* KEY3 double: -6% */
            } else {
                s_vol.tap_pending = true;
                s_vol.tap_release_us = now;
            }
        }
        s_vol.key_down = false;
    }
    if ((ev & MUSE_BTN_AUX_RELEASE) || now - s_vol.last_action_us >= VOL_IDLE_MS * 1000) {
        vol_window(false, now);
    }
    return ev & ~(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE | MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE);
}

static unsigned aux_edges(unsigned ev, int64_t now)
{
    if (s_single_key) {
        return ev;   /* no aux key: nothing to classify */
    }
    unsigned keep = ev;
    role_state_t st = state_now();
    if (st == ST_PROVISIONING && !s_aux.down) {
        return ev;   /* the built-in confirm path takes the pairing press */
    }
    if (s_aux.tap_pending && now - s_aux.tap_release_us >= DOUBLE_MS * 1000) {
        s_aux.tap_pending = false;
        if (st != ST_PROVISIONING) {
            ESP_LOGI(TAG, "aux single: light sleep");
            muse_state_set_asleep(true);
        }
    }
    if (ev & MUSE_BTN_AUX_PRESS) {
        keep &= ~MUSE_BTN_AUX_PRESS;
        s_aux.down = true;
        s_aux.press_us = now;
        s_aux.fired = false;
        s_aux.wake_on_release = muse_state_asleep();
        if (s_aux.tap_pending && !s_aux.wake_on_release) {
            s_aux.double_second = true;
            s_aux.tap_pending = false;
            toggle_provisioning();   /* BOOT double: (re-)provision */
        } else {
            s_aux.double_second = false;
            s_aux.tap_pending = false;
        }
    }
    if (s_aux.down && !s_aux.fired) {
        int64_t held_ms = (now - s_aux.press_us) / 1000;
        if (s_aux.wake_on_release && held_ms >= VOL_HOLD_MS) {
            /* B1: screen stays off; KEY3 clicks step the volume. Phase-2
             * wiring — the screen-off journey (P2-T6) builds on this seam. */
            s_aux.fired = true;
            vol_window(true, now);
        } else if (!s_aux.wake_on_release && held_ms >= AUX_LONG_MS) {
            s_aux.fired = true;
            ESP_LOGI(TAG, "aux long: settings");
            goto_page("settings");
        }
    }
    if (ev & MUSE_BTN_AUX_RELEASE) {
        if (s_aux.down) {
            keep &= ~MUSE_BTN_AUX_RELEASE;   /* key roles owns this press: consume its release */
            if (s_aux.wake_on_release && !s_aux.fired) {
                wake("boot");   /* screen-off short press: wake (FR-06) */
            } else if (!s_aux.fired && !s_aux.double_second && !s_aux.wake_on_release) {
                s_aux.tap_pending = true;
                s_aux.tap_release_us = now;
            }
            s_aux.down = false;
        }
        /* else the press went to the built-in (a pairing confirm): let its release
         * through. Swallowing it after the state changed mid-press left the
         * built-in holding a phantom press into a 1.5 s power-off (UX review C1). */
    }
    return keep;
}

/* ---- POWER key (216 PWR): exit talk, never a talk key (PRD §5.2) ---- */

static unsigned power_edges(unsigned ev)
{
    if (ev & MUSE_BTN_POWER_PRESS) {
        muse_mode_t mode = muse_state_mode(NULL);
        if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING) {
            cancel_turn("PWR exit talk");
            muse_input_end_call();   /* a Mode A realtime call hangs up too (T1); no-op otherwise */
        }
    }
    /* Hardware long-press off is the PMU's own; software never powers off or
     * sleeps on PWR, and the press never talks. */
    return ev & ~(MUSE_BTN_POWER_PRESS | MUSE_BTN_POWER_RELEASE | MUSE_BTN_POWER_LONG);
}

/* ---- the filter ---- */

static unsigned key_roles_filter(unsigned ev)
{
    int64_t now = esp_timer_get_time();
    if (s_vol.active) {
        ev = volume_window_edges(ev, now);
        /* The window consumed MAIN/AUX; POWER still exits talk. */
        return power_edges(ev);
    }
    ev = aux_edges(ev, now);
    if (s_vol.active) {
        /* AUX's hold just opened the window: this poll's MAIN edges belong
         * to it too (a KEY3 already down does nothing until its next click). */
        ev = volume_window_edges(ev, now);
        return power_edges(ev);
    }
    ev = main_edges(ev, now);
    return power_edges(ev);
}

/* ---- public surface ---- */

void muse_key_roles_init(bool single_key)
{
    s_single_key = single_key;
    muse_input_set_edge_filter(key_roles_filter);
    ESP_LOGI(TAG, "key roles on (%s): double %d ms, aux long %d ms, vol hold %d ms (待标定)",
             single_key ? "single key" : "talk + aux + power", DOUBLE_MS, AUX_LONG_MS, VOL_HOLD_MS);
}

void muse_key_roles_set_hooks(const muse_key_roles_hooks_t *hooks)
{
    if (!hooks) {
        memset(&s_hooks_copy, 0, sizeof(s_hooks_copy));
    } else {
        /* Field-wise merge: a module registers only its own seams. */
        if (hooks->playback_pause) s_hooks_copy.playback_pause = hooks->playback_pause;
        if (hooks->replay)         s_hooks_copy.replay         = hooks->replay;
        if (hooks->playback_stop)  s_hooks_copy.playback_stop  = hooks->playback_stop;
        if (hooks->idle_single)    s_hooks_copy.idle_single    = hooks->idle_single;
        if (hooks->volume_window)  s_hooks_copy.volume_window  = hooks->volume_window;
    }
    s_hooks = &s_hooks_copy;
}

void muse_key_roles_set_idle_single(void (*fn)(void))
{
    s_idle_single = fn;
}

void muse_key_roles_set_control_overlay(bool (*shown)(void), void (*close)(void))
{
    s_overlay_shown = shown;
    s_overlay_close = close;
}

void muse_key_roles_note_timepoint(muse_key_timepoint_t tp)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_log_lock);
    switch (tp) {
    case MUSE_KEY_TP_READY_FEEDBACK: s_press_log.ready_feedback_us = now; break;
    case MUSE_KEY_TP_EARCON_END:     s_press_log.earcon_end_us = now;     break;
    case MUSE_KEY_TP_FIRST_SAMPLE:   s_press_log.first_sample_us = now;   break;
    }
    s_last_press = s_press_log;
    portEXIT_CRITICAL(&s_log_lock);
}

void muse_key_roles_last_press(muse_key_press_log_t *out)
{
    portENTER_CRITICAL(&s_log_lock);
    *out = s_last_press;
    portEXIT_CRITICAL(&s_log_lock);
}