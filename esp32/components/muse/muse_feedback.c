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
 * Feedback contract engine (muse_feedback.h): the contract table of
 * docs/design/feedback-contract.md as code. Engine logic is shared; actuators are
 * the board's (muse_board_t.buzz for the motor, the display hooks for the
 * flash-frame, muse_audio_write for earcons on the voice task). CHGLED is
 * not a contract channel (its fit is unconfirmed, feedback-contract.md).
 *
 * Every numeric constant below is a calibration placeholder (待标定,
 * SPEC §11.2): bench-tune frequencies, durations, vibration lengths and the
 * flash brightness/duration before release.
 */

#include "muse_feedback.h"

#include <math.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_lang.h"

static const char *TAG = "muse_fb";

#define FB_EARCON_VOL_DEFAULT 30   /* 待标定: low dev default, not the product default */
#define FB_FLASH_MS           120  /* 待标定: brief frame, not a light-up */
#define FB_FLASH_PCT          8    /* 待标定: low brightness (C-09 floor applies) */
#define FB_VIB_SHORT_MS       100  /* 待标定: the talk threshold's default (muse_voice.c) */
#define FB_VIB_LONG_MS        400  /* 待标定 */
#define FB_VIB_DOUBLE_MS      80   /* 待标定: each of the double buzz */
#define FB_VIB_GAP_MS         120  /* 待标定: between the double buzz */
#define FB_VIB_PCT            80   /* 待标定: the talk threshold's default */

/* The longest earcon (error, 200 ms). Task-only scratch: muse_audio_write
 * copies into its own internal DMA staging, so PSRAM serves this (linker.lf,
 * muse_extram_bss, with CONFIG_MUSE_STATIC_BUFFERS_IN_PSRAM). */
#define FB_PCM_MAX (MUSE_AUDIO_RATE * 200 / 1000)
static int16_t s_pcm[FB_PCM_MAX];

/* The contract table, one row per event: tier, vibration pattern (0 none,
 * 1 short, 2 long, 3 double), an earcon of its own, and whether a missed
 * notification counts as unread. REPLY's audio is the TTS itself and
 * LOW_BATTERY's a voice announcement (the session's, phase 2): neither has
 * an earcon here. */
typedef struct {
    bool ambient;
    uint8_t vib;
    bool earcon;
    bool unreadable;
} fb_row_t;

static const fb_row_t ROWS[MUSE_FB_EVENT_COUNT] = {
    [MUSE_FB_LISTEN_START]  = { false, 1, true,  false },
    [MUSE_FB_THINKING]      = { false, 0, true,  false },
    [MUSE_FB_REPLY]         = { false, 0, false, false },
    [MUSE_FB_TURN_END]      = { false, 0, true,  false },
    [MUSE_FB_ERROR]         = { false, 2, true,  false },
    [MUSE_FB_REPLY_ARRIVED] = { true,  3, true,  true  },
    [MUSE_FB_NEEDS_INPUT]   = { true,  0, true,  true  },
    [MUSE_FB_LOW_BATTERY]   = { true,  2, false, false },
    [MUSE_FB_BOUND_TOP]     = { false, 1, true,  false },
    [MUSE_FB_BOUND_BOTTOM]  = { false, 1, true,  false },
};

static bool s_silent;
static bool s_dnd;
static int s_earcon_vol = FB_EARCON_VOL_DEFAULT;
static atomic_uint s_pending;          /* emit's queued earcon, event + 1; latest wins */
static uint32_t s_unread;
static void (*s_unread_cb)(uint32_t count);
static bool s_panel_fault;
static esp_timer_handle_t s_vib_timer;

/* ---- synthesis (pure; no playback here) ---- */

/* One swept tone with the SDK chirp's envelope: fast attack, quadratic
 * decay, a touch of the 3rd harmonic (muse_audio_chirp). */
static size_t tone_sweep(int16_t *out, size_t cap, float f0, float f1, int ms, float amp)
{
    size_t n = (size_t)MUSE_AUDIO_RATE * ms / 1000;
    if (n > cap) {
        n = cap;
    }
    float phase = 0;
    for (size_t i = 0; i < n; i++) {
        float x = (float)i / n;
        float f = f0 + (f1 - f0) * x;
        phase += 2.0f * (float)M_PI * f / MUSE_AUDIO_RATE;
        float env = (x < 0.1f ? x / 0.1f : 1.0f) * (1.0f - x) * (1.0f - x);
        float s = sinf(phase) + 0.3f * sinf(3.0f * phase);
        out[i] = (int16_t)(s * env * amp);
    }
    return n;
}

/* One bell-like note: soft attack, exponential decay (muse_audio_notify). */
static size_t tone_note(int16_t *out, size_t cap, float f, int ms, float amp)
{
    size_t n = (size_t)MUSE_AUDIO_RATE * ms / 1000;
    if (n > cap) {
        n = cap;
    }
    float phase = 0;
    for (size_t i = 0; i < n; i++) {
        float x = (float)i / n;
        phase += 2.0f * (float)M_PI * f / MUSE_AUDIO_RATE;
        float env = (x < 0.05f ? x / 0.05f : 1.0f) * expf(-4.0f * x);
        float s = sinf(phase) + 0.25f * sinf(2.0f * phase);
        out[i] = (int16_t)(s * env * amp);
    }
    return n;
}

size_t muse_feedback_render(muse_feedback_event_t ev, int16_t *out, size_t cap)
{
    if (!out || !cap || ev >= MUSE_FB_EVENT_COUNT) {
        return 0;
    }
    float g = (float)s_earcon_vol / 100.0f;
    switch (ev) {
    case MUSE_FB_LISTEN_START:   /* rising, ~120 ms, pre-roll (B2: <200 ms) */
        return tone_sweep(out, cap, 620.0f, 1180.0f, 120, 7000.0f * g);
    case MUSE_FB_THINKING:       /* soft pulse; a ~1 s repeat is the caller's choice */
        return tone_sweep(out, cap, 440.0f, 440.0f, 80, 3000.0f * g);
    case MUSE_FB_TURN_END:       /* falling, ~100 ms */
        return tone_sweep(out, cap, 980.0f, 560.0f, 100, 7000.0f * g);
    case MUSE_FB_ERROR:          /* low buzz, ~200 ms */
        return tone_sweep(out, cap, 220.0f, 180.0f, 200, 6000.0f * g);
    case MUSE_FB_REPLY_ARRIVED: {   /* gentle two-note chime, E6 then A6 */
        size_t n = tone_note(out, cap, 1318.5f, 90, 6000.0f * g);
        if (n < cap) {
            n += tone_note(out + n, cap - n, 1760.0f, 90, 6000.0f * g);
        }
        return n;
    }
    case MUSE_FB_NEEDS_INPUT: {     /* rising two-note chime pattern */
        size_t n = tone_note(out, cap, 880.0f, 90, 6000.0f * g);
        if (n < cap) {
            n += tone_note(out + n, cap - n, 1174.7f, 90, 6000.0f * g);
        }
        return n;
    }
    case MUSE_FB_BOUND_TOP:      /* boundary: top and bottom distinct in pitch (B2) */
        return tone_note(out, cap, 1560.0f, 80, 6000.0f * g);
    case MUSE_FB_BOUND_BOTTOM:
        return tone_note(out, cap, 520.0f, 80, 6000.0f * g);
    default:
        return 0;   /* REPLY: the TTS itself; LOW_BATTERY: a voice announcement */
    }
}

/* ---- policy ---- */

static bool motor_on(void)
{
    return muse_board && muse_board->buzz && muse_settings_haptics();
}

static bool screen_lit(void)
{
    return !muse_state_asleep();
}

bool muse_feedback_silent(void)
{
    /* Reply volume 0 is Silent, the same state (FR-16). */
    return s_silent || !muse_settings_speaker_on() || muse_settings_volume() == 0;
}

bool muse_feedback_silent_switch(void)
{
    /* The user's own Silent flag only, for the settings switch. The effective
     * getter above also reads ON while volume is 0 / speaker muted, which made
     * the switch look stuck ON and unable to turn off (UX review S4). */
    return s_silent;
}

bool muse_feedback_dnd(void)
{
    return s_dnd;
}

void muse_feedback_set_silent(bool silent)
{
    s_silent = silent;
}

void muse_feedback_set_dnd(bool dnd)
{
    s_dnd = dnd;
}

void muse_feedback_set_earcon_volume(int pct)
{
    s_earcon_vol = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
}

int muse_feedback_earcon_volume(void)
{
    return s_earcon_vol;
}

/* Sound allowed for an event: Silent and earcon volume 0 mute both tiers;
 * DND mutes the ambient tier only (F1: an active PTT turn is never muted). */
static bool sound_ok(muse_feedback_event_t ev)
{
    if (muse_feedback_silent() || s_earcon_vol == 0) {
        return false;
    }
    return !(ROWS[ev].ambient && s_dnd);
}

unsigned muse_feedback_channels(muse_feedback_event_t ev)
{
    if (ev >= MUSE_FB_EVENT_COUNT) {
        return MUSE_FB_CH_TEXT;
    }
    const fb_row_t *r = &ROWS[ev];
    unsigned ch = 0;
    bool sound = sound_ok(ev);

    /* The table's vibration column: capability-gated, alongside sound. */
    if (r->vib && motor_on()) {
        ch |= MUSE_FB_CH_VIBRATE;
    }
    if (r->earcon && sound) {
        ch |= MUSE_FB_CH_EARCON;
    }
    if (ev == MUSE_FB_REPLY && !muse_feedback_silent()) {
        ch |= MUSE_FB_CH_TEXT;   /* the reply's own caption, session-owned */
    }
    /* Audio suppressed (or none of its own): down the ladder — vibration
     * already taken above, else a brief low-brightness flash-frame with the
     * screen off, else text. */
    if (!sound || !r->earcon) {
        if (!(ch & MUSE_FB_CH_VIBRATE)) {
            if (!screen_lit() && muse_feedback_flash_available()) {
                ch |= MUSE_FB_CH_FLASH;
            } else {
                ch |= MUSE_FB_CH_TEXT;
            }
        }
    }
    if (!ch) {
        ch = MUSE_FB_CH_TEXT;   /* hard rule: at least one perceivable channel */
    }
    return ch;
}

/* ---- actuators ---- */

static void vib_second_cb(void *arg)
{
    (void)arg;
    if (muse_board && muse_board->buzz) {
        muse_board->buzz(FB_VIB_DOUBLE_MS, FB_VIB_PCT);
    }
}

static void vib_start(uint8_t pattern)
{
    if (!muse_board || !muse_board->buzz) {
        return;
    }
    switch (pattern) {
    case 1:
        muse_board->buzz(FB_VIB_SHORT_MS, FB_VIB_PCT);
        break;
    case 2:
        muse_board->buzz(FB_VIB_LONG_MS, FB_VIB_PCT);
        break;
    case 3:   /* double: the second buzz from a one-shot timer (buzz never blocks) */
        muse_board->buzz(FB_VIB_DOUBLE_MS, FB_VIB_PCT);
        if (s_vib_timer) {
            esp_timer_start_once(s_vib_timer, (FB_VIB_DOUBLE_MS + FB_VIB_GAP_MS) * 1000LL);
        }
        break;
    default:
        break;
    }
}

/* The engine's own flash-frame on the board hooks: wake the panel at low
 * brightness for the brief frame, then restore the dark panel. Only reached
 * with the screen off (channels gates FLASH on it). P1-T8's display FSM
 * registers its own flash-frame over this (muse_feedback_set_flash). */
static void flash_default(int ms, int pct)
{
    const muse_board_t *b = muse_board;
    if (!b || !b->set_brightness) {
        return;
    }
    if (b->display_pause) {
        b->display_pause(false);
    }
    if (b->panel_sleep) {
        b->panel_sleep(false);
    }
    b->set_brightness(pct);
    vTaskDelay(pdMS_TO_TICKS(ms));
    b->set_brightness(0);
    if (b->panel_sleep) {
        b->panel_sleep(true);
    }
    if (b->display_pause) {
        b->display_pause(true);
    }
}

static muse_feedback_flash_fn s_flash = flash_default;

void muse_feedback_set_flash(muse_feedback_flash_fn fn)
{
    s_flash = fn ? fn : flash_default;
}

bool muse_feedback_flash_available(void)
{
#if CONFIG_MUSE_SETTINGS_PRODUCT
    /* Both current actuators expose the panel's previous frame. Never
     * light a retained reply or pairing code for a notification. */
    return false;
#else
    if (s_flash != flash_default) {
        return true;   /* the display FSM's own actuator answers for itself */
    }
    return muse_board && muse_board->set_brightness;
#endif
}

bool muse_feedback_panel_fault(void)
{
    return s_panel_fault;
}

void muse_feedback_panel_fault_clear(void)
{
    s_panel_fault = false;
}

/* ---- unread ---- */

uint32_t muse_feedback_unread(void)
{
    return s_unread;
}

void muse_feedback_unread_clear(void)
{
    s_unread = 0;
    if (s_unread_cb) {
        s_unread_cb(0);
    }
}

void muse_feedback_set_unread_observer(void (*cb)(uint32_t count))
{
    s_unread_cb = cb;
}

/* ---- dispatch ---- */

/* The hint a text fallback shows. REPLY's text is the reply's own caption
 * (the session writes it, silent path included): never overwritten here. */
static const char *text_for(muse_feedback_event_t ev)
{
#if CONFIG_MUSE_UI_LANG_ZH
    if (muse_lang_is_zh()) {
        static const char *const zh[MUSE_FB_EVENT_COUNT] = {
            [MUSE_FB_LISTEN_START] = "正在听", [MUSE_FB_THINKING] = "正在思考",
            [MUSE_FB_TURN_END] = "完成", [MUSE_FB_ERROR] = "请重试",
            [MUSE_FB_REPLY_ARRIVED] = "有新回复", [MUSE_FB_NEEDS_INPUT] = "请确认",
            [MUSE_FB_LOW_BATTERY] = "电量低", [MUSE_FB_BOUND_TOP] = "最大",
            [MUSE_FB_BOUND_BOTTOM] = "最小",
        };
        return zh[ev];
    }
#endif
    switch (ev) {
    case MUSE_FB_LISTEN_START:  return "Listening";
    case MUSE_FB_THINKING:      return "Thinking";
    case MUSE_FB_TURN_END:      return "Done";
    case MUSE_FB_ERROR:         return "Something went wrong";
    case MUSE_FB_REPLY_ARRIVED: return "New reply";
    case MUSE_FB_NEEDS_INPUT:   return "Input needed";
    case MUSE_FB_LOW_BATTERY:   return "Low battery";
    case MUSE_FB_BOUND_TOP:     return "Maximum";
    case MUSE_FB_BOUND_BOTTOM:  return "Minimum";
    default:                    return NULL;   /* REPLY */
    }
}

void muse_feedback_emit(muse_feedback_event_t ev)
{
    if (ev >= MUSE_FB_EVENT_COUNT) {
        return;
    }
    const fb_row_t *r = &ROWS[ev];
    unsigned ch = muse_feedback_channels(ev);

    if (ch & MUSE_FB_CH_VIBRATE) {
        vib_start(r->vib);
    }
    if (ch & MUSE_FB_CH_FLASH) {
        s_flash(FB_FLASH_MS, FB_FLASH_PCT);
    }
    if (ch & MUSE_FB_CH_TEXT) {
        const char *text = text_for(ev);
        muse_mode_t mode = muse_state_mode(NULL);
        if (text && !muse_state_caption_is_owned() && mode != MUSE_MODE_THINKING && mode != MUSE_MODE_SPEAKING) {
            muse_state_set_hint_for(text, 1600);
        }
    }
    /* 216 Silent + screen-off: no motor, flash disabled (privacy), so TEXT on a
     * dark panel is the only channel left — not perceivable. Briefly wake to
     * show the hint (the contract's one-perceivable-channel rule, A7); auto-sleep
     * returns the panel to dark. Capability-gated: only when nothing else fired.
     * An active-turn error gets the same wake: it is never an ambient miss. */
    if ((r->ambient || ev == MUSE_FB_ERROR) && ch == MUSE_FB_CH_TEXT && !screen_lit()) {
        muse_state_set_asleep(false);
    }
    if (ch & MUSE_FB_CH_EARCON) {
        atomic_store(&s_pending, (unsigned)ev + 1);
    }

    /* A notification missed with sound suppressed and no vibration: unread,
     * for the status-bar indicator and the notification list (P2-T7). */
    if (r->unreadable && !(ch & (MUSE_FB_CH_EARCON | MUSE_FB_CH_VIBRATE))) {
        s_unread++;
        if (s_unread_cb) {
            s_unread_cb(s_unread);
        }
    }

    /* Screen off with no sound, vibration or flash left: the flash-frame was
     * the perceivable channel and the panel can't show it — a panel fault
     * (FR-09), not a normal state. The reply's TTS and the low-battery
     * announcement are audible channels of their own when sound is on. */
    bool audible = (ch & MUSE_FB_CH_EARCON) != 0;
    if (ev == MUSE_FB_REPLY && !muse_feedback_silent()) {
        audible = true;
    }
    if (ev == MUSE_FB_LOW_BATTERY && sound_ok(ev)) {
        audible = true;
    }
    /* Intentional privacy suppression is not a hardware failure. */
#if CONFIG_MUSE_SETTINGS_PRODUCT
    (void)audible;
#else
    if (!screen_lit() && !audible && !(ch & (MUSE_FB_CH_VIBRATE | MUSE_FB_CH_FLASH))) {
        s_panel_fault = true;
        ESP_LOGW(TAG, "flash-frame needed but unavailable: panel fault (FR-09)");
    }
#endif
}

void muse_feedback_service(void)
{
    unsigned pending = atomic_exchange(&s_pending, 0);
    if (!pending) {
        return;
    }
    muse_feedback_event_t ev = (muse_feedback_event_t)(pending - 1);
    /* The policy may have changed since emit (Silent set, DND toggled). */
    if (!(muse_feedback_channels(ev) & MUSE_FB_CH_EARCON)) {
        return;
    }
    size_t n = muse_feedback_render(ev, s_pcm, FB_PCM_MAX);
    if (n) {
        muse_audio_write(s_pcm, n);
        muse_audio_write_end();
    }
}

bool muse_feedback_start_preroll(void)
{
    if (!(muse_feedback_channels(MUSE_FB_LISTEN_START) & MUSE_FB_CH_EARCON)) {
        return false;
    }
    size_t n = muse_feedback_render(MUSE_FB_LISTEN_START, s_pcm, FB_PCM_MAX);
    if (!n) {
        return false;
    }
    /* Blocking ~120 ms: the mic opens only after this returns (P1-T6). */
    muse_audio_write(s_pcm, n);
    muse_audio_write_end();
    return true;
}

void muse_feedback_init(void)
{
    s_silent = false;
    s_dnd = false;
    s_earcon_vol = FB_EARCON_VOL_DEFAULT;
    s_unread = 0;
    s_panel_fault = false;
    s_flash = flash_default;
    atomic_store(&s_pending, 0);
    const esp_timer_create_args_t args = {
        .callback = vib_second_cb,
        .name = "fb_vib",
    };
    esp_err_t err = esp_timer_create(&args, &s_vib_timer);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "double-buzz timer unavailable (%s): single buzz only", esp_err_to_name(err));
    }
}