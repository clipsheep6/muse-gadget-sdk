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
 * Offline audio / UX test harness (P1-T15/T16 implementation part). No
 * network: a mock cloud reply + a local stored MP3 exercise the screen-on UX
 * chain (key -> record -> mock reply -> local TTS play -> display -> feedback
 * -> replay), and aec_cal measures the echo path / reference delay locally.
 *
 * Audio bench ops run on the voice task (muse_voice_request_aec ->
 * muse_local_test_aec), which owns the audio bus, the way the upstream
 * chirp / loopback / mp3test benches do. Reply volume is capped during the
 * bench (CODING_STANDARDS: ~30%, never max). Calibration values are 待标定.
 */

#include "muse_local_test.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#include "muse_aec.h"
#include "muse_aec_cal.h"
#include "muse_audio.h"
#include "muse_chat.h"
#include "muse_key_roles.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_tts.h"
#include "muse_voice.h"
#if CONFIG_MUSE_DISPLAY_FSM
#include "muse_display_fsm.h"
#endif
#if CONFIG_MUSE_216_AEC_FRONTEND
#include "boards/s3_216_afe.h"
#endif

static const char *TAG = "muse_local_test";

/* The built-in MP3 (test_reply.mp3, embedded for muse_chat_mp3_selftest) is
 * the offline TTS source: ux_tts_local feeds it through the real provider
 * seam, so the reply decoder / speaker / caption chain runs with no Edge TTS. */
extern const uint8_t mp3_start[] asm("_binary_test_reply_mp3_start");
extern const uint8_t mp3_end[] asm("_binary_test_reply_mp3_end");

#define BENCH_VOLUME_CAP 30   /* CODING_STANDARDS: dev/test reply volume ~30% */
#define CAL_SAMPLES (MUSE_AUDIO_RATE / 2)   /* 0.5 s reference / capture */
#define CAL_TONE_HZ 1000

/* ---- Local TTS provider (offline stand-in for Edge TTS) ---- */

static struct {
    bool active;
    size_t pos;
} s_tts;

static bool lt_tts_start(const char *text)
{
    s_tts.pos = 0;
    s_tts.active = true;
    ESP_LOGI(TAG, "local TTS: speaking built-in MP3 for \"%s\"", text ? text : "");
    return true;
}

static size_t lt_tts_read(uint8_t *buf, size_t len)
{
    if (!s_tts.active) {
        return 0;
    }
    size_t total = (size_t)(mp3_end - mp3_start);
    size_t left = total - s_tts.pos;
    size_t n = len < left ? len : left;
    memcpy(buf, mp3_start + s_tts.pos, n);
    s_tts.pos += n;
    return n;
}

static muse_tts_state_t lt_tts_state(void)
{
    if (!s_tts.active) {
        return MUSE_TTS_IDLE;
    }
    return s_tts.pos >= (size_t)(mp3_end - mp3_start) ? MUSE_TTS_DONE : MUSE_TTS_RUNNING;
}

static void lt_tts_cancel(void)
{
    s_tts.active = false;
    s_tts.pos = 0;
}

static const muse_tts_provider_t s_local_tts = {
    .start = lt_tts_start,
    .read = lt_tts_read,
    .state = lt_tts_state,
    .cancel = lt_tts_cancel,
};

void muse_local_test_init(void)
{
    ESP_LOGI(TAG, "offline harness ready: aec_play / aec_rec / aec_cal / ux_mock / ux_tts_local / ux_state");
}

/* ---- Audio bench helpers (voice task) ---- */

static int bench_volume(void)
{
    int v = muse_settings_volume();
    return v > BENCH_VOLUME_CAP ? BENCH_VOLUME_CAP : v;
}

/* Generate a sine tone chunk at freq Hz (0: silence), advancing phase. */
static void tone_chunk(int16_t *out, size_t n, float freq, float *phase, float amp)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = freq > 0 ? (int16_t)(amp * sinf(*phase)) : 0;
        *phase += 2.0f * (float)M_PI * freq / MUSE_AUDIO_RATE;
        if (*phase > 2.0f * (float)M_PI) {
            *phase -= 2.0f * (float)M_PI;
        }
    }
}

/* Read one mono mic chunk: the raw main mic when the L1 front-end owns the
 * path (slot 0, pre-AEC), else muse_audio's mixed mic. */
static void read_mic_mono(int16_t *out, size_t n)
{
#if CONFIG_MUSE_216_AEC_FRONTEND
    if (s3_216_afe_active()) {
        int16_t *ref = heap_caps_malloc(n * sizeof(int16_t), MUSE_BIG_CAPS);
        if (ref && s3_216_afe_read_raw(out, ref, n) == ESP_OK) {
            free(ref);
            return;
        }
        free(ref);
    }
#endif
    if (muse_audio_read(out, n) != ESP_OK) {
        memset(out, 0, n * sizeof(int16_t));
    }
}

static void aec_play(int freq)
{
    int saved = muse_settings_volume();
    muse_audio_set_volume(bench_volume());
    if (freq <= 0) {
        /* The built-in MP3 through the reply decoder (as the 'm' bench). */
        int16_t *pcm = NULL;
        size_t n = muse_chat_mp3_selftest(&pcm);
        for (size_t i = 0; i < n; i += MUSE_AUDIO_CHUNK) {
            muse_audio_write(pcm + i, n - i < MUSE_AUDIO_CHUNK ? n - i : MUSE_AUDIO_CHUNK);
        }
        free(pcm);
        printf("@aec_play mp3 frames=%u vol=%d\n", (unsigned)n, bench_volume());
    } else {
        float phase = 0, amp = 0.25f * 32767.0f;   /* -12 dBFS */
        int16_t chunk[MUSE_AUDIO_CHUNK];
        for (int ms = 0; ms < 500; ms += 20) {
            tone_chunk(chunk, MUSE_AUDIO_CHUNK, (float)freq, &phase, amp);
            muse_audio_write(chunk, MUSE_AUDIO_CHUNK);
        }
        printf("@aec_play tone_hz=%d ms=500 vol=%d\n", freq, bench_volume());
    }
    muse_audio_write_end();
    muse_audio_set_volume(saved);
    fflush(stdout);
}

static void aec_rec(int ms)
{
    if (ms <= 0) {
        ms = 500;
    }
    if (ms > 5000) {
        ms = 5000;
    }
    size_t frames = (size_t)ms * MUSE_AUDIO_RATE / 1000;
    int16_t *buf = heap_caps_malloc(frames * sizeof(int16_t), MUSE_BIG_CAPS);
    if (!buf) {
        printf("@aec_rec error=no_memory\n");
        fflush(stdout);
        return;
    }
    size_t got = 0;
    while (got < frames) {
        size_t n = frames - got < MUSE_AUDIO_CHUNK ? frames - got : MUSE_AUDIO_CHUNK;
        read_mic_mono(buf + got, n);
        got += n;
    }
    int peak = 0;
    for (size_t i = 0; i < frames; i++) {
        int a = buf[i] < 0 ? -buf[i] : buf[i];
        if (a > peak) {
            peak = a;
        }
    }
    printf("@aec_rec ms=%d frames=%u dbfs=%.1f peak=%d\n", ms, (unsigned)frames,
           muse_audio_dbfs(buf, frames), peak);
    fflush(stdout);
    free(buf);
}

/*
 * aec_cal: the local AEC measurement (SPEC §11.3). Plays a known tone, records
 * the mic, and reports:
 *  - L1 echo-path: MIC3 echo-ref level vs main mic, and their cross-correlation
 *    delay (only when the L1 front-end owns the mic path).
 *  - L2 reference delay: cross-correlation of the mic echo against the played
 *    reference -> suggested REF_DELAY_CHUNKS, then a software-AEC pass and its
 *    echo reduction (ERLE). The 4-step scaffold: play -> record -> correlate ->
 *    cancel-and-measure. Values are 待标定 (bench, quiet room, known source).
 */
static void aec_cal(void)
{
    int saved = muse_settings_volume();
    muse_audio_set_volume(bench_volume());

    int16_t *play = heap_caps_calloc(CAL_SAMPLES, sizeof(int16_t), MUSE_BIG_CAPS);
    int16_t *mic = heap_caps_calloc(CAL_SAMPLES, sizeof(int16_t), MUSE_BIG_CAPS);
    int16_t *hwref = heap_caps_calloc(CAL_SAMPLES, sizeof(int16_t), MUSE_BIG_CAPS);
    int16_t *clean = heap_caps_calloc(CAL_SAMPLES, sizeof(int16_t), MUSE_BIG_CAPS);
    if (!play || !mic || !hwref || !clean) {
        printf("@aec_cal error=no_memory\n");
        fflush(stdout);
        free(play);
        free(mic);
        free(hwref);
        free(clean);
        muse_audio_set_volume(saved);
        return;
    }

    /* Step 1+2: play the reference tone and record the mic, chunk by chunk.
     * The speaker DMA plays while the mic reads; the acoustic echo lags. With
     * the L1 front-end up, also capture the MIC3 hardware echo reference. */
    bool l1 = false;
#if CONFIG_MUSE_216_AEC_FRONTEND
    l1 = s3_216_afe_active();
#endif
    float phase = 0, amp = 0.25f * 32767.0f;
    size_t done = 0;
    while (done < CAL_SAMPLES) {
        size_t n = CAL_SAMPLES - done < MUSE_AUDIO_CHUNK ? CAL_SAMPLES - done : MUSE_AUDIO_CHUNK;
        tone_chunk(play + done, n, CAL_TONE_HZ, &phase, amp);
        muse_audio_write(play + done, n);
        if (l1) {
#if CONFIG_MUSE_216_AEC_FRONTEND
            if (s3_216_afe_read_raw(mic + done, hwref + done, n) != ESP_OK) {
                memset(mic + done, 0, n * sizeof(int16_t));
                memset(hwref + done, 0, n * sizeof(int16_t));
            }
#endif
        } else {
            read_mic_mono(mic + done, n);
        }
        done += n;
    }
    muse_audio_write_end();

    /* Step 3: cross-correlate the mic echo against the played reference ->
     * the L2 reference delay and a suggested REF_DELAY_CHUNKS. */
    float peak = 0;
    int lag = muse_aec_cal_delay(mic, play, CAL_SAMPLES, CAL_SAMPLES / 4, &peak);
    int chunks = muse_aec_cal_chunks(lag);
    float lag_ms = lag >= 0 ? (float)lag * 1000.0f / MUSE_AUDIO_RATE : -1.0f;
    float mic_dbfs = muse_audio_dbfs(mic, CAL_SAMPLES);

    /* L1 echo-path figures: the MIC3 hardware reference level and the delay
     * between it and the main mic (the acoustic path the AFE must cover). */
    float ref_dbfs = -100.0f, hw_lag_ms = -1.0f;
    int hw_lag = -1;
    if (l1) {
        ref_dbfs = muse_audio_dbfs(hwref, CAL_SAMPLES);
        float hw_peak = 0;
        hw_lag = muse_aec_cal_delay(mic, hwref, CAL_SAMPLES, CAL_SAMPLES / 4, &hw_peak);
        hw_lag_ms = hw_lag >= 0 ? (float)hw_lag * 1000.0f / MUSE_AUDIO_RATE : -1.0f;
    }

    /* Step 4: run the software AEC over the captured pair and measure ERLE.
     * muse_aec uses the compiled REF_DELAY_CHUNKS; the suggested chunks above
     * is what to set after this measurement (the calibration loop). */
    float erle = 0;
    muse_aec_t *aec = muse_aec_start();
    if (aec) {
        size_t cout = 0;
        for (size_t off = 0; off + MUSE_AUDIO_CHUNK <= CAL_SAMPLES; off += MUSE_AUDIO_CHUNK) {
            size_t cn = muse_aec_feed(aec, mic + off, play + off, MUSE_AUDIO_CHUNK);
            if (cn && cout + cn <= CAL_SAMPLES) {
                memcpy(clean + cout, muse_aec_output(aec), cn * sizeof(int16_t));
                cout += cn;
            }
        }
        erle = muse_aec_cal_erle(mic, clean, CAL_SAMPLES);
        muse_aec_stop(aec);
    }

    printf("@aec_cal tone_hz=%d lag_samples=%d lag_ms=%.1f peak=%.3f suggested_chunks=%d "
           "mic_dbfs=%.1f erle_db=%.1f aec=%s\n",
           CAL_TONE_HZ, lag, lag_ms, peak, chunks, mic_dbfs, erle, aec ? "ok" : "unavailable");
    if (l1) {
        printf("@aec_cal_l1 ref_dbfs=%.1f hw_lag_samples=%d hw_lag_ms=%.1f (MIC3 echo ref; gains 待标定)\n",
               ref_dbfs, hw_lag, hw_lag_ms);
    }
    fflush(stdout);
    ESP_LOGI(TAG, "aec_cal: lag %d samples (%.1f ms), peak %.3f, suggest REF_DELAY_CHUNKS=%d, ERLE %.1f dB (待标定)",
             lag, lag_ms, peak, chunks, erle);

    free(play);
    free(mic);
    free(hwref);
    free(clean);
    muse_audio_set_volume(saved);
}

void muse_local_test_aec(int op, int arg)
{
    switch (op) {
    case MUSE_LT_AEC_PLAY:
        aec_play(arg);
        break;
    case MUSE_LT_AEC_REC:
        aec_rec(arg);
        break;
    case MUSE_LT_AEC_CAL:
        aec_cal();
        break;
    default:
        printf("@aec error=unknown_op_%d\n", op);
        fflush(stdout);
        break;
    }
}

/* ---- ux_state: display / key / feedback snapshot ---- */

static const char *mode_name(muse_mode_t m)
{
    switch (m) {
    case MUSE_MODE_BOOT: return "BOOT";
    case MUSE_MODE_IDLE: return "IDLE";
    case MUSE_MODE_LISTENING: return "LISTENING";
    case MUSE_MODE_THINKING: return "THINKING";
    case MUSE_MODE_SPEAKING: return "SPEAKING";
    case MUSE_MODE_ERROR: return "ERROR";
    case MUSE_MODE_OFF: return "OFF";
    default: return "?";
    }
}

static void ux_state(void)
{
    char caption[128] = "";
    uint32_t cap_ver = 0;   /* muse_state_caption derefs *version; NULL crashes */
    muse_state_caption(caption, sizeof(caption), &cap_ver);
    muse_key_press_log_t kp;
    muse_key_roles_last_press(&kp);
    printf("@ux_state mode=%s asleep=%d level=%.2f volume=%d speaker_on=%d mic_gain=%d caption=\"%s\"\n",
           mode_name(muse_state_mode(NULL)), muse_state_asleep(), muse_state_level(),
           muse_settings_volume(), muse_settings_speaker_on(), muse_settings_mic_gain(), caption);
    printf("@ux_state key last_press_us=%lld ready_us=%lld earcon_us=%lld first_sample_us=%lld confirm_us=%lld\n",
           (long long)kp.press_us, (long long)kp.ready_feedback_us, (long long)kp.earcon_end_us,
           (long long)kp.first_sample_us, (long long)kp.confirm_us);
#if CONFIG_MUSE_DISPLAY_FSM
    printf("@ux_state display_fsm=%d brightness=%d\n",
           (int)muse_display_fsm_state(), muse_display_fsm_brightness());
#endif
#if CONFIG_MUSE_216_AEC_FRONTEND
    printf("@ux_state aec_frontend=%d echo_cancelled=%d\n",
           s3_216_afe_active(), s3_216_afe_echo_cancelled());
#endif
    fflush(stdout);
}

/* ---- console dispatch ---- */

bool muse_local_test_console(const char *line)
{
    if (!strncmp(line, "aec_play", 8)) {
        int freq = line[8] == '=' ? atoi(line + 9) : (line[8] == ' ' ? atoi(line + 9) : 1000);
        muse_voice_request_aec(MUSE_LT_AEC_PLAY, freq);
        return true;
    }
    if (!strncmp(line, "aec_rec", 7)) {
        int ms = line[7] == '=' || line[7] == ' ' ? atoi(line + 8) : 500;
        muse_voice_request_aec(MUSE_LT_AEC_REC, ms);
        return true;
    }
    if (!strcmp(line, "aec_cal")) {
        muse_voice_request_aec(MUSE_LT_AEC_CAL, 0);
        return true;
    }
    if (!strncmp(line, "ux_mock ", 8) || !strncmp(line, "ux_mock=", 8)) {
        const char *text = line + 8;
        muse_state_set_asleep(false);
        muse_state_nudge();
        bool ok = muse_chat_mock_reply(text);
        printf("@ux_mock %s\n", ok ? "held" : "refused (turn running or no memory)");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "ux_tts_local")) {
        muse_tts_set_provider(&s_local_tts);
        printf("@ux_tts_local provider=local_mp3\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "ux_tts_off")) {
        muse_tts_set_provider(NULL);
        printf("@ux_tts_off provider=none\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "ux_state")) {
        ux_state();
        return true;
    }
    return false;
}