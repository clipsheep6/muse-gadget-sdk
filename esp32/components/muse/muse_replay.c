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
 * Local reply replay cache (P1-T7, SPEC §4.6, PRD FR-03). See muse_replay.h.
 *
 * Concurrency: the ring's data is written only by the voice task (record) and
 * read only by the voice task (play, on the idle pass after the reply loop
 * ended), so it needs no lock. The metadata the input task's key hooks read
 * (write cursor, wrapped, active) and the pause/stop/pending flags are atomics.
 * The subtitle's NVS write happens on the voice task after playback, never in
 * the PCM path.
 */

#include "muse_replay.h"

#if CONFIG_MUSE_REPLAY

#include <stdatomic.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "muse_audio.h"
#include "muse_chat.h"
#include "muse_feedback.h"
#include "muse_key_roles.h"
#include "muse_mem.h"
#include "muse_state.h"

static const char *TAG = "muse_replay";

/* 30 s of 16 kHz mono PCM (SPEC §4.6 proposal, 待标定; §9.4 PSRAM budget). */
#define REPLAY_RING_FRAMES (30u * MUSE_AUDIO_RATE)
/* NVS holds one string of at most ~4000 B; a 30 s reply's text is far below it
 * (≈130 CJK chars). Longer replies outrun the audio ring anyway. 待标定. */
#define REPLAY_TEXT_MAX 4000
#define REPLAY_NVS_NS "muse_replay"
#define REPLAY_NVS_KEY "text"

static int16_t *s_ring;                 /* PSRAM, REPLAY_RING_FRAMES frames */
static char *s_text;                    /* PSRAM, the persisted reply subtitle */
static _Atomic uint32_t s_wr;           /* frames written this reply (monotonic) */
static atomic_bool s_wrapped;           /* the ring covered the reply's start */
static atomic_bool s_active;            /* a reply playback loop is recording */
static atomic_bool s_paused;            /* first click paused playback */
static atomic_bool s_stop;              /* the paused reply must end now */
static atomic_bool s_pending;           /* a local replay is queued */
/* The subtitle buffer: the voice task writes it (end), the input task's Silent
 * branch reads it. A spinlock keeps a read from seeing a half-written copy. */
static portMUX_TYPE s_text_lock = portMUX_INITIALIZER_UNLOCKED;

/* ---- ring (voice task writes, voice task reads at play) ---- */

static void ring_write(const int16_t *pcm, size_t frames)
{
    uint32_t wr = atomic_load(&s_wr);
    size_t pos = wr % REPLAY_RING_FRAMES;
    size_t first = REPLAY_RING_FRAMES - pos;
    if (first > frames) first = frames;
    memcpy(s_ring + pos, pcm, first * sizeof(int16_t));
    if (frames > first) {
        memcpy(s_ring, pcm + first, (frames - first) * sizeof(int16_t));
    }
    uint32_t total = wr + (uint32_t)frames;
    atomic_store(&s_wr, total);
    if (total > REPLAY_RING_FRAMES) atomic_store(&s_wrapped, true);
}

/* ---- subtitle persistence (NVS, the SDK's settings pattern) ---- */

static void text_load(void)
{
    nvs_handle_t h;
    if (nvs_open(REPLAY_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n = REPLAY_TEXT_MAX - 1;
    if (nvs_get_str(h, REPLAY_NVS_KEY, s_text, &n) != ESP_OK) s_text[0] = '\0';
    nvs_close(h);
}

static void text_save(void)
{
    char buf[REPLAY_TEXT_MAX];
    if (!muse_chat_reply_text(buf, sizeof(buf) - 1) || !buf[0]) return;
    portENTER_CRITICAL(&s_text_lock);
    strlcpy(s_text, buf, REPLAY_TEXT_MAX);
    portEXIT_CRITICAL(&s_text_lock);
    nvs_handle_t h;
    if (nvs_open(REPLAY_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_str(h, REPLAY_NVS_KEY, s_text) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

/* The largest prefix of s up to cap-1 bytes ending on a whole UTF-8 character. */
static size_t page_cut(const char *s, size_t cap)
{
    size_t n = strlen(s);
    if (n > cap - 1) n = cap - 1;
    while (n && ((unsigned char)s[n] & 0xc0) == 0x80) n--;   /* back off a cut character */
    return n;
}

/* ---- key seams (input task) ---- */

static bool hook_pause(void)
{
    if (!atomic_load(&s_active)) return false;   /* no reply loop: L0 cancel stands */
    atomic_store(&s_paused, true);
    return true;
}

static void hook_stop(void)
{
    atomic_store(&s_stop, true);
    atomic_store(&s_paused, false);
}

static bool hook_replay(void)
{
    if (atomic_load(&s_active)) {
        /* Playback double click: stop the current turn and replay what it has
         * said so far from the start. The voice loop ends and commits, then the
         * idle pass plays; eligibility (empty/wrapped/Silent) is judged there. */
        atomic_store(&s_stop, true);
        atomic_store(&s_paused, false);
        muse_chat_turn_cancel();
        atomic_store(&s_pending, true);
        return true;
    }
    uint32_t wr = atomic_load(&s_wr);
    if (!wr) {
        muse_state_set_hint("Can't replay");   /* SPEC §4.6: no cache, no cloud request */
        return false;
    }
    if (atomic_load(&s_wrapped)) {
        muse_state_set_hint("Can't replay in full");   /* the ring covered the start */
        return false;
    }
    if (muse_feedback_silent()) {
        /* Silent: no sound; the reply's text still shows (SPEC §4.6). The
         * caption-sized scratch is static PSRAM, not on the 4 KB input-task
         * stack (A4); hook_replay runs only on that one task, so it's safe. */
        MUSE_CAPTION_BSS static char page[MUSE_CAPTION_MAX];
        portENTER_CRITICAL(&s_text_lock);
        strlcpy(page, s_text, sizeof(page));
        portEXIT_CRITICAL(&s_text_lock);
        if (page[0]) muse_state_set_caption("%s", page);
        return true;
    }
    atomic_store(&s_pending, true);
    return true;
}

/* ---- voice-task seams ---- */

void muse_replay_init(void)
{
    /* NVS may not be up yet (settings init runs inside muse_app_run); the same
     * recovery muse_settings_init uses, so the subtitle load is self-contained. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "NVS init failed (%s); subtitle won't persist", esp_err_to_name(err));

    s_ring = heap_caps_malloc(REPLAY_RING_FRAMES * sizeof(int16_t), MUSE_BIG_CAPS);
    s_text = heap_caps_malloc(REPLAY_TEXT_MAX, MUSE_BIG_CAPS);
    if (!s_ring || !s_text) {
        ESP_LOGW(TAG, "cache allocation failed (ring %u B, text %u B); replay off",
                 (unsigned)(REPLAY_RING_FRAMES * sizeof(int16_t)), (unsigned)REPLAY_TEXT_MAX);
        heap_caps_free(s_ring); s_ring = NULL;
        heap_caps_free(s_text); s_text = NULL;
        return;
    }
    s_text[0] = '\0';
    text_load();
    static const muse_key_roles_hooks_t hooks = {
        .playback_pause = hook_pause,
        .replay = hook_replay,
        .playback_stop = hook_stop,
    };
    muse_key_roles_set_hooks(&hooks);
    ESP_LOGI(TAG, "replay cache on: %u frames (%u B) in PSRAM, subtitle in NVS (待标定)",
             (unsigned)REPLAY_RING_FRAMES, (unsigned)(REPLAY_RING_FRAMES * sizeof(int16_t)));
}

void muse_replay_begin(void)
{
    if (!s_ring) return;
    atomic_store(&s_wr, 0);
    atomic_store(&s_wrapped, false);
    atomic_store(&s_paused, false);
    atomic_store(&s_stop, false);
    atomic_store(&s_active, true);
}

void muse_replay_record(const int16_t *pcm, size_t frames)
{
    if (!s_ring || !frames) return;
    ring_write(pcm, frames);
}

void muse_replay_end(void)
{
    if (!s_ring) return;
    atomic_store(&s_active, false);
    atomic_store(&s_paused, false);
    atomic_store(&s_stop, false);
    text_save();   /* the reply's subtitle persists for replay display */
}

/* P1-T10 clear-local-data (SPEC §6.3): the cached audio and the persisted
 * subtitle go; a double click then says "Can't replay". Any task: the flags
 * and the ring index are atomic, the subtitle under its spinlock. A reply
 * recording mid-clear keeps recording from the reset index (a partial cache,
 * never an old reply). */
void muse_replay_clear(void)
{
    atomic_store(&s_pending, false);
    atomic_store(&s_paused, false);
    atomic_store(&s_stop, false);
    atomic_store(&s_wr, 0);
    atomic_store(&s_wrapped, false);
    if (s_text) {
        portENTER_CRITICAL(&s_text_lock);
        s_text[0] = '\0';
        portEXIT_CRITICAL(&s_text_lock);
    }
    nvs_handle_t h;
    if (nvs_open(REPLAY_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, REPLAY_NVS_KEY);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool muse_replay_paused(void)
{
    return s_ring && atomic_load(&s_paused);
}

bool muse_replay_stopping(void)
{
    return s_ring && atomic_load(&s_stop);
}

bool muse_replay_pending(void)
{
    return s_ring && atomic_load(&s_pending);
}

void muse_replay_play(bool (*interrupted)(void))
{
    if (!s_ring || !atomic_load(&s_pending)) return;
    /* A press already waiting goes first; the replay keeps its place for the
     * next pass (the double click's own taps drain through the voice loop). */
    if (interrupted && interrupted()) return;
    atomic_store(&s_pending, false);
    uint32_t total = atomic_load(&s_wr);
    if (!total) {
        muse_state_set_hint("Can't replay");
        return;
    }
    if (atomic_load(&s_wrapped)) {
        muse_state_set_hint("Can't replay in full");
        return;
    }
    if (muse_feedback_silent()) {
        if (s_text[0]) muse_state_set_caption("%s", s_text);
        return;
    }

    /* Page the subtitle by the playback cursor (reading pace follows audio). */
    size_t offs[16];
    int npages = 0;
    size_t len = strlen(s_text);
    for (size_t at = 0; at < len && npages < 16; ) {
        offs[npages++] = at;
        size_t adv = page_cut(s_text + at, MUSE_CAPTION_MAX);
        at += adv ? adv : 1;   /* never stall on a zero-length cut */
    }
    if (!npages) { offs[0] = 0; npages = 1; }

    muse_state_set_mode(MUSE_MODE_SPEAKING);
    muse_state_set_progress(0);
    int shown = -1;
    uint32_t played = 0;
    while (played < total) {
        if (interrupted && interrupted()) break;
        size_t n = total - played;
        if (n > MUSE_AUDIO_CHUNK) n = MUSE_AUDIO_CHUNK;
        muse_audio_write(s_ring + played, n);
        played += (uint32_t)n;
        muse_state_set_level(muse_audio_level(s_ring + played - n, n));
        muse_state_set_progress((float)played / (float)total);
        int page = npages ? (int)((uint64_t)played * npages / total) : 0;
        if (page >= npages) page = npages - 1;
        if (page != shown && s_text[0]) {
            shown = page;
            muse_state_set_caption("%s", s_text + offs[page]);
        }
    }
    muse_audio_write_end();
    muse_state_set_level(0);
    muse_state_set_progress(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
    ESP_LOGI(TAG, "replayed %.2fs locally (zero cloud)%s", (double)played / MUSE_AUDIO_RATE,
             played < total ? " (interrupted)" : "");
}

#endif   /* CONFIG_MUSE_REPLAY */